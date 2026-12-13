// Host tests for ReadAhead.h (SD read-ahead). From repos/RawWaves/test:
//   c++ -std=c++17 -O2 -Wall -I../Software/RawWavesV2 read_ahead_test.cpp -o <out>/ra && <out>/ra
// Race check of the lock-free handoff (threaded test only, under ThreadSanitizer):
//   c++ -std=c++17 -O1 -g -fsanitize=thread -DTHREADED_ONLY -I../Software/RawWavesV2 read_ahead_test.cpp -o <out>/ra_tsan && <out>/ra_tsan
//
// The simulation runs the main loop against a fake SD card in simulated time. The audio interrupt
// fires every 2.9 ms, also in the middle of card operations, as it does on the Teensy. The card
// stalls in "busy windows": an operation that starts inside one waits until it ends. Every
// sample the player outputs is checked against a reference model of the old player's sampling.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <atomic>
#include <algorithm>
#include <chrono>

// The audio interrupt can't run inside a ReadAheadLock. Modelled with a mutex that the
// consumer holds while it renders.
static std::recursive_mutex isrMutex;
#define READAHEAD_CUSTOM_LOCK
struct ReadAheadLock {
	ReadAheadLock() { isrMutex.lock(); }
	~ReadAheadLock() { isrMutex.unlock(); }
};
#include "ReadAhead.h"

static const uint32_t RING = ReadAhead::ALIGN * 100; // as in SDPlayPCM.h
static const double BLOCK_US = 128.0 * 1e6 / 44100.0;
static int failures = 0;

#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// File contents: a different pseudo-random byte at every position of every file.
static uint8_t byteAt(uint32_t fileId, uint32_t pos) {
	uint32_t x = pos * 2654435761u ^ (fileId * 0x9E3779B9u + 0x7F4A7C15u);
	x ^= x >> 15;
	x *= 0x2C1B3C6Du;
	x ^= x >> 12;
	x *= 0x297A2D39u;
	x ^= x >> 15;
	return (uint8_t)(x >> 24);
}

struct Spec {
	const char* name;
	uint32_t sampleRate;
	uint8_t bytesPerSample;
	uint8_t channels;
	uint32_t fileId = 1;
	uint32_t dataOffset = 44;
	uint32_t dataSize = 6000000;
	uint32_t actualData = 0; // if nonzero, the file really holds only this much audio (truncated)

	ReadAhead::Format format() const {
		ReadAhead::Format f;
		f.dataOffset = dataOffset;
		f.dataSize = dataSize;
		f.bytesPerSample = bytesPerSample;
		f.channels = channels;
		f.sampleRateSpeed = (float)sampleRate / 44100.0;
		return f;
	}
	uint32_t frameBytes() const { return bytesPerSample * channels; }
	uint32_t fileLength() const { return dataOffset + (actualData ? actualData : dataSize); }
};

// ---- simulated time, card and file ----------------------------------------------------

struct Sim {
	double now = 0;
	double nextTick = BLOCK_US;
	std::function<void()> tick; // the audio interrupt
	void advance(double us) {
		const double end = now + us;
		while (nextTick <= end) {
			now = nextTick;
			nextTick += BLOCK_US;
			if (tick) tick();
		}
		now = end;
	}
};

struct Card {
	// Assumed timing (Teensy 4, SPI at 25 MHz): per command, per byte, per seek, per open.
	double commandUs = 300, usPerByte = 0.5, seekUs = 200, openUs = 2000;
	std::vector<std::pair<double, double>> busy; // [start, end) stall windows, sorted
	double maxOpUs = 0;
	// How long an operation starting at t waits for the card.
	double wait(double t) const {
		for (auto& w : busy) {
			if (w.first > t) break;
			if (t < w.second) return w.second - t;
		}
		return 0;
	}
	void addStall(double startUs, double lengthUs) { busy.push_back({startUs, startUs + lengthUs}); }
	// Stall windows of up to maxMs at random intervals (mean gapMs) from startMs to endMs.
	void randomStalls(std::mt19937& rng, double startMs, double endMs, double maxMs, double gapMs) {
		std::uniform_real_distribution<double> len(0.5 * maxMs, maxMs), gap(0.5 * gapMs, 1.5 * gapMs);
		for (double t = startMs + gap(rng); t < endMs; t += gap(rng)) addStall(t * 1000, len(rng) * 1000);
	}
};

struct FakeFile {
	Sim* sim;
	Card* card;
	Spec spec;
	uint64_t pos = 0;
	int failReads = 0; // the next N reads fail and leave the position somewhere wrong
	uint32_t reads = 0;

	void op(double us) {
		const double t = card->wait(sim->now) + us;
		if (t > card->maxOpUs) card->maxOpUs = t;
		sim->advance(t); // the audio interrupt runs while the card is busy
	}
	int read(void* buf, uint32_t n) {
		reads++;
		// The destination is garbage while the read is in progress (on the Teensy, SPI fills it
		// gradually), so any overlap with audio that is still playing shows up as wrong samples.
		memset(buf, 0xA5, n);
		op(card->commandUs + n * card->usPerByte);
		if (failReads > 0) {
			failReads--;
			pos = 777;
			return -1;
		}
		const uint32_t len = spec.fileLength();
		const uint32_t m = pos >= len ? 0 : (n < len - pos ? n : (uint32_t)(len - pos));
		uint8_t* b = (uint8_t*)buf;
		for (uint32_t k = 0; k < m; k++) b[k] = byteAt(spec.fileId, (uint32_t)pos + k);
		pos += m;
		return (int)m;
	}
	bool seek(uint32_t p) {
		op(card->seekUs);
		if (p > spec.fileLength()) return false;
		pos = p;
		return true;
	}
};

// ---- reference model: the old player's sampling, without stalls ------------------------

struct Ref {
	Spec spec;
	bool looping = true;
	uint32_t pos = 0; // audio position of the next block
	uint8_t data(uint32_t q) const {
		const uint32_t len = spec.actualData ? spec.actualData : spec.dataSize;
		return byteAt(spec.fileId, spec.dataOffset + q % len);
	}
	// Expected next block. Returns false if it is the last one (a non-looping file ends).
	bool next(int16_t* exp, float playbackSpeed) {
		const float speed = playbackSpeed * ((float)spec.sampleRate / 44100.0f);
		const uint32_t fb = spec.frameBytes();
		const uint32_t need = (uint32_t)ceilf(128 * speed) * fb;
		const uint32_t len = spec.actualData ? spec.actualData : spec.dataSize;
		uint32_t usable = need;
		bool last = false;
		if (!looping && len - pos < need) {
			usable = (len - pos) - (len - pos) % fb;
			last = true;
		}
		const uint32_t lo = spec.bytesPerSample == 3 ? 1 : 0;
		for (uint32_t i = 0; i < 128; i++) {
			const uint32_t off = (uint32_t)(i * speed) * fb;
			exp[i] = off >= usable ? 0 : (int16_t)(data(pos + off + lo) | (data(pos + off + lo + 1) << 8));
		}
		pos = looping ? (pos + usable) % len : pos + usable;
		return !last;
	}
};

// ---- one player: ReadAhead + its file + the checks ---------------------------------------

struct Player {
	std::vector<uint8_t> ring = std::vector<uint8_t>(RING);
	ReadAhead ra;
	FakeFile file;
	Ref ref;
	bool looping = true;
	bool expectLive = false;
	float speed = 1.0f;
	double liveSince = 0;
	uint64_t blocks = 0, underruns = 0, mismatches = 0, liveErrors = 0, readErrors = 0;
	double minHeadroomMs = 1e9; // least audio buffered, from 500 ms after a start
	double firstUnderrunMs = -1;
	double maxUnderrunAfterStartMs = 0; // latest underrun, counted from the start before it
	std::string label;

	Player(Sim* sim, Card* card, const Spec& s, const std::string& name) {
		ra.init(ring.data(), RING);
		file.sim = sim;
		file.card = card;
		file.spec = s;
		label = name;
	}
	void setLooping(bool loop) {
		looping = loop;
		ra.setLooping(loop);
	}
	double bytesPerMs() const {
		const Spec& s = ref.spec;
		const float sp = speed * ((float)s.sampleRate / 44100.0f);
		return ceilf(128 * sp) * s.frameBytes() / (BLOCK_US / 1000);
	}
	// What SDPlayPCM::playFrom / skipTo do. A new spec means a new file (an open costs time).
	bool start(const Spec& s, uint32_t dataPos) {
		ra.beginStart();
		if (s.fileId != file.spec.fileId || s.dataSize != file.spec.dataSize) {
			file.op(file.card->openUs);
			file.spec = s;
			file.pos = 0;
		}
		const bool ok = ra.finishStart(file, s.format(), dataPos, speed);
		ref.spec = s;
		ref.looping = looping;
		ref.pos = dataPos % s.dataSize;
		expectLive = true;
		liveSince = file.sim->now;
		return ok;
	}
	void service() {
		if (ra.service(file) < 0) readErrors++;
	}
	void tick(double now) {
		int16_t out[128], exp[128];
		const uint32_t u0 = ra.underruns();
		bool sent;
		{
			std::lock_guard<std::recursive_mutex> g(isrMutex);
			sent = ra.render(out, speed);
		}
		if (sent != expectLive) {
			if (liveErrors++ == 0) printf("  [%s] live=%d, expected %d at %.1f ms\n", label.c_str(), sent, expectLive, now / 1000);
		}
		if (!sent) return;
		blocks++;
		if (ra.underruns() != u0) {
			if (underruns++ == 0) firstUnderrunMs = now / 1000;
			if ((now - liveSince) / 1000 > maxUnderrunAfterStartMs) maxUnderrunAfterStartMs = (now - liveSince) / 1000;
			for (int i = 0; i < 128; i++) if (out[i] != 0) { mismatches++; break; }
			return;
		}
		const bool more = ref.next(exp, speed);
		if (memcmp(out, exp, sizeof(out)) != 0) {
			if (mismatches++ == 0) printf("  [%s] first wrong block at %.1f ms\n", label.c_str(), now / 1000);
		}
		if (!more) expectLive = false;
		if (now - liveSince > 500000) {
			const double ms = ra.buffered() / bytesPerMs();
			if (ms < minHeadroomMs) minHeadroomMs = ms;
		}
	}
};

// Runs the main loop until `untilMs`: service every player, then events, then other work (20 us).
struct Rig {
	Sim sim;
	Card card;
	std::vector<Player*> players;
	std::vector<std::pair<double, std::function<void()>>> events; // (ms, action), sorted
	size_t nextEvent = 0;
	Rig() {
		sim.tick = [this]() {
			for (auto* p : players) p->tick(sim.now);
		};
	}
	~Rig() {
		for (auto* p : players) delete p;
	}
	Player* add(const Spec& s, const std::string& name) {
		players.push_back(new Player(&sim, &card, s, name));
		return players.back();
	}
	void at(double ms, std::function<void()> f) { events.push_back({ms, f}); }
	void run(double untilMs) {
		std::stable_sort(events.begin() + nextEvent, events.end(),
			[](const auto& a, const auto& b) { return a.first < b.first; });
		while (sim.now < untilMs * 1000) {
			for (auto* p : players) p->service();
			while (nextEvent < events.size() && events[nextEvent].first * 1000 <= sim.now) events[nextEvent++].second();
			sim.advance(20);
		}
	}
};

static float maxSpeed(const Spec& s) {
	// AudioEngine::setPlaybackSpeed: 4.4898 for the native format, 3.5636 with anyAudioFiles.
	return (s.sampleRate == 44100 && s.bytesPerSample == 2 && s.channels == 1) ? 4.4898f : 3.563595f;
}

static void report(const Player* p, double maxOpMs) {
	char headroom[32] = "-";
	if (p->minHeadroomMs < 1e9) snprintf(headroom, sizeof(headroom), "%.1f ms", p->minHeadroomMs);
	printf("  %-34s blocks %6llu  underruns %3llu  wrong %llu  worst card op %5.1f ms  min headroom %s\n",
		p->label.c_str(), (unsigned long long)p->blocks, (unsigned long long)p->underruns,
		(unsigned long long)p->mismatches, maxOpMs, headroom);
}

static void expectClean(const Player* p) {
	CHECK(p->mismatches == 0, "[%s] %llu wrong blocks", p->label.c_str(), (unsigned long long)p->mismatches);
	CHECK(p->liveErrors == 0, "[%s] %llu blocks with the wrong live state", p->label.c_str(), (unsigned long long)p->liveErrors);
	CHECK(p->blocks > 0, "[%s] played nothing", p->label.c_str());
}

static const Spec FORMATS[] = {
	{"44.1k 16-bit mono", 44100, 2, 1},
	{"44.1k 16-bit stereo", 44100, 2, 2},
	{"44.1k 24-bit mono", 44100, 3, 1},
	{"44.1k 24-bit stereo", 44100, 3, 2},
	{"48k 16-bit stereo", 48000, 2, 2},
	{"48k 24-bit stereo", 48000, 3, 2},
	{"96k 24-bit mono", 96000, 3, 1},
	{"96k 16-bit stereo", 96000, 2, 2},
	{"22.05k 16-bit mono", 22050, 2, 1},
};

// 1. Every format at several speeds, with 100 ms stalls every ~1.5 s: no underruns, every sample right.
static void testFormatsWithStalls() {
	printf("== Formats x speeds, 100 ms stalls every ~1.5 s, 20 s each\n");
	uint32_t seed = 1;
	for (const Spec& s : FORMATS) {
		for (float speed : {0.5f, 1.0f, 2.0f, maxSpeed(s)}) {
			Rig rig;
			std::mt19937 rng(seed++);
			rig.card.randomStalls(rng, 300, 20000, 100, 1500);
			Player* p = rig.add(s, std::string(s.name) + " x" + std::to_string(speed).substr(0, 4));
			p->speed = speed;
			p->setLooping(true);
			rig.at(0, [p, s]() { p->start(s, 1000 * s.frameBytes()); });
			rig.run(20000);
			report(p, rig.card.maxOpUs / 1000);
			expectClean(p);
			CHECK(p->underruns == 0, "[%s] %llu underruns", p->label.c_str(), (unsigned long long)p->underruns);
		}
	}
}

// 2. Longer stalls: 150 ms at 1x for every format.
static void testLongStalls() {
	printf("== 150 ms stalls every ~1 s, 1x, 20 s each\n");
	uint32_t seed = 100;
	for (const Spec& s : FORMATS) {
		Rig rig;
		std::mt19937 rng(seed++);
		rig.card.randomStalls(rng, 300, 20000, 150, 1000);
		Player* p = rig.add(s, s.name);
		p->setLooping(true);
		rig.at(0, [p, s]() { p->start(s, 0); });
		rig.run(20000);
		report(p, rig.card.maxOpUs / 1000);
		expectClean(p);
		CHECK(p->underruns == 0, "[%s] %llu underruns", p->label.c_str(), (unsigned long long)p->underruns);
	}
}

// 3. Two players at once (crossfade), sharing the card, with 100 ms stalls.
static void testTwoPlayers() {
	printf("== Two players at once (crossfade), 100 ms stalls\n");
	const Spec pairs[][2] = {
		{{"44.1k 16-bit mono", 44100, 2, 1, 1}, {"44.1k 16-bit mono", 44100, 2, 1, 2}},
		{{"48k 24-bit stereo", 48000, 3, 2, 3}, {"96k 24-bit mono", 96000, 3, 1, 4}},
		{{"96k 16-bit stereo", 96000, 2, 2, 5}, {"96k 16-bit stereo", 96000, 2, 2, 6}},
	};
	uint32_t seed = 200;
	for (auto& pr : pairs) {
		Rig rig;
		std::mt19937 rng(seed++);
		rig.card.randomStalls(rng, 300, 20000, 100, 1000);
		Player* a = rig.add(pr[0], std::string("A: ") + pr[0].name);
		Player* b = rig.add(pr[1], std::string("B: ") + pr[1].name);
		a->setLooping(true);
		b->setLooping(true);
		rig.at(0, [a, &pr]() { a->start(pr[0], 0); });
		rig.at(1, [b, &pr]() { b->start(pr[1], 0); });
		rig.run(20000);
		report(a, rig.card.maxOpUs / 1000);
		report(b, rig.card.maxOpUs / 1000);
		for (Player* p : {a, b}) {
			expectClean(p);
			CHECK(p->underruns == 0, "[%s] %llu underruns", p->label.c_str(), (unsigned long long)p->underruns);
		}
	}
}

// 4. Short looping files: the loop point comes round many times per read, in mid-frame
//    when the audio isn't a whole number of frames.
static void testShortLoops() {
	printf("== Short looping files (seamless loop point), with stalls\n");
	const Spec specs[] = {
		{"3000 B 16-bit mono", 44100, 2, 1, 7, 44, 3000},
		{"3102 B 24-bit stereo", 48000, 3, 2, 8, 58, 3102},
		{"511 B 16-bit mono (odd size)", 44100, 2, 1, 9, 44, 511},
		{"70001 B 16-bit stereo", 44100, 2, 2, 10, 44, 70001},
	};
	uint32_t seed = 300;
	for (const Spec& s : specs) {
		for (float speed : {1.0f, 1.37f}) {
			Rig rig;
			std::mt19937 rng(seed++);
			rig.card.randomStalls(rng, 300, 10000, 100, 1500);
			Player* p = rig.add(s, std::string(s.name) + " x" + std::to_string(speed).substr(0, 4));
			p->speed = speed;
			p->setLooping(true);
			rig.at(0, [p, s]() { p->start(s, s.dataSize / 2 - (s.dataSize / 2) % s.frameBytes()); });
			rig.run(10000);
			report(p, rig.card.maxOpUs / 1000);
			expectClean(p);
			CHECK(p->underruns == 0, "[%s] %llu underruns", p->label.c_str(), (unsigned long long)p->underruns);
		}
	}
}

// 5. Non-looping files play to the end, then stop: the last partial block is padded with
//    silence, hasFinished() is set, nothing more is sent, and no underrun is counted.
static void testEndOfFile() {
	printf("== Non-looping files end cleanly\n");
	const Spec specs[] = {
		{"200 KB 16-bit mono", 44100, 2, 1, 11, 44, 200000},
		{"1000 B 24-bit stereo", 48000, 3, 2, 12, 58, 1002},
		{"100000 B 16-bit stereo", 44100, 2, 2, 13, 44, 100000},
	};
	for (const Spec& s : specs) {
		Rig rig;
		Player* p = rig.add(s, s.name);
		p->speed = 1.3f;
		p->setLooping(false);
		rig.at(0, [p, s]() { p->start(s, 0); });
		rig.run(3000);
		report(p, rig.card.maxOpUs / 1000);
		expectClean(p);
		CHECK(p->underruns == 0, "[%s] %llu underruns", p->label.c_str(), (unsigned long long)p->underruns);
		CHECK(p->ra.hasFinished() && !p->ra.isLive(), "[%s] didn't finish", p->label.c_str());
		CHECK(!p->expectLive, "[%s] reference didn't reach the end", p->label.c_str());
		// Starting again after the end works (RESET on a finished file).
		const uint64_t before = p->blocks;
		rig.at(3000, [p, s]() { p->start(s, 0); });
		rig.run(3100);
		CHECK(p->blocks > before, "[%s] didn't restart", p->label.c_str());
		expectClean(p);
	}
}

// 6. Frequent seeks and file changes (RESET, station changes), with and without stalls.
//    Without stalls: no underruns. With stalls: every sample still right.
static void testSeeks() {
	printf("== Seeks and file changes every 40-400 ms\n");
	const Spec files[] = {
		{"44.1k 16-bit mono", 44100, 2, 1, 21, 44, 2000000},
		{"48k 24-bit stereo", 48000, 3, 2, 22, 70, 3000000},
		{"96k 24-bit mono", 96000, 3, 1, 23, 44, 4000000},
		{"44.1k 16-bit stereo", 44100, 2, 2, 24, 1000, 1500000},
	};
	for (int withStalls = 0; withStalls < 2; withStalls++) {
		Rig rig;
		std::mt19937 rng(400 + withStalls);
		if (withStalls) rig.card.randomStalls(rng, 300, 30000, 100, 1500);
		Player* p = rig.add(files[0], withStalls ? "seeks, 100 ms stalls" : "seeks, no stalls");
		p->setLooping(true);
		std::uniform_real_distribution<double> gap(40, 400);
		std::uniform_int_distribution<int> which(0, 3), coin(0, 2);
		int starts = 0;
		for (double t = 0; t < 30000; t += gap(rng)) {
			const Spec next = files[which(rng)];
			const bool sameFile = t > 0 && coin(rng) != 0; // RESET (seek) or a station change
			const uint32_t r = rng();
			rig.at(t, [p, next, sameFile, r]() {
				const Spec s = sameFile ? p->file.spec : next;
				p->start(s, (r % (s.dataSize / s.frameBytes())) * s.frameBytes());
			});
			starts++;
		}
		rig.run(30000);
		report(p, rig.card.maxOpUs / 1000);
		printf("    %d starts\n", starts);
		expectClean(p);
		if (!withStalls) {
			CHECK(p->underruns == 0, "[%s] %llu underruns", p->label.c_str(), (unsigned long long)p->underruns);
		} else {
			// Only a stall that begins in the first few ms after a start (see the next test) can
			// underrun, so every underrun must end within about the stall length of a start.
			printf("    underruns all within %.1f ms of a start\n", p->maxUnderrunAfterStartMs);
			CHECK(p->maxUnderrunAfterStartMs < 120, "underrun %.1f ms after a start", p->maxUnderrunAfterStartMs);
		}
	}
}

// 7. Right after a start only the first few blocks are buffered. How soon can a 100 ms stall
//    come without an underrun? (Design downside 3: thin protection right after a change.)
static void testThinWindow() {
	printf("== 100 ms stall shortly after a start: earliest stall with no underrun\n");
	const Spec specs[] = {{"44.1k 16-bit mono", 44100, 2, 1, 31}, {"96k 24-bit mono", 96000, 3, 1, 32}};
	for (const Spec& s : specs) {
		double earliest = -1;
		for (double delayMs : {0.0, 2.0, 5.0, 10.0, 15.0, 20.0, 30.0, 50.0, 80.0, 120.0, 200.0, 300.0}) {
			Rig rig;
			Player* p = rig.add(s, s.name);
			p->setLooping(true);
			rig.at(0, [p, s]() { p->start(s, 0); });
			rig.at(1000, [p, s, &rig, delayMs]() {
				p->start(s, 100000 * s.frameBytes());
				rig.card.addStall(rig.sim.now + delayMs * 1000, 100000);
			});
			rig.run(2000);
			expectClean(p);
			if (p->underruns == 0 && earliest < 0) earliest = delayMs;
			if (p->underruns != 0) earliest = -1;
		}
		printf("  %-20s no underrun once the stall starts >= %.0f ms after the start\n", s.name, earliest);
		CHECK(earliest >= 0 && earliest <= (s.sampleRate == 44100 ? 20 : 120), "[%s] thin window too long: %.0f ms", s.name, earliest);
	}
}

// 8. A stall while the new file opens: the old audio keeps playing, and the new one starts late.
static void testStallDuringStart() {
	printf("== 100 ms stall during a station change: the old audio plays on, no gap\n");
	Spec a = {"old station", 44100, 2, 1, 41}, b = {"new station", 48000, 3, 2, 42};
	Rig rig;
	Player* p = rig.add(a, "stall during open");
	p->setLooping(true);
	double switchedMs = 0;
	rig.at(0, [p, a]() { p->start(a, 0); });
	rig.at(2000, [p, b, &rig, &switchedMs]() {
		rig.card.addStall(rig.sim.now, 100000);
		p->start(b, 6000);
		switchedMs = rig.sim.now / 1000;
	});
	rig.run(3000);
	report(p, rig.card.maxOpUs / 1000);
	printf("  new audio started after %.1f ms\n", switchedMs - 2000);
	expectClean(p);
	CHECK(p->underruns == 0, "%llu underruns", (unsigned long long)p->underruns);
	CHECK(switchedMs - 2000 >= 100 && switchedMs - 2000 < 110, "switched after %.1f ms", switchedMs - 2000);
}

// 9. A stall longer than the buffer does underrun (so the detector works), and playback
//    then carries on exactly where it stopped.
static void testOverlongStall() {
	printf("== 3 s stall (longer than the 1.74 s buffer): underruns, then seamless resume\n");
	Spec s = {"44.1k 16-bit mono", 44100, 2, 1, 51};
	Rig rig;
	rig.card.addStall(4000 * 1000, 3000 * 1000);
	Player* p = rig.add(s, "3 s stall");
	p->setLooping(true);
	rig.at(0, [p, s]() { p->start(s, 0); });
	rig.run(10000);
	report(p, rig.card.maxOpUs / 1000);
	expectClean(p);
	// Buffer at the stall: about 1.74 s. Expect (3 - 1.74) s of underruns, about 435 blocks.
	CHECK(p->underruns > 400 && p->underruns < 520, "%llu underruns", (unsigned long long)p->underruns);
	CHECK(p->firstUnderrunMs > 5500 && p->firstUnderrunMs < 5800, "first underrun at %.0f ms", p->firstUnderrunMs);
}

// 10. Card errors: reads fail (and leave the file position wrong). service() reports each one,
//     then reseeks and carries on; no sample is wrong.
static void testReadErrors() {
	printf("== Read errors are reported and recovered from\n");
	Spec s = {"44.1k 24-bit stereo", 44100, 3, 2, 61};
	Rig rig;
	Player* p = rig.add(s, "read errors");
	p->setLooping(true);
	rig.at(0, [p, s]() { p->start(s, 0); });
	for (int i = 1; i <= 5; i++) rig.at(1000.0 * i, [p, i]() { p->file.failReads = i; });
	rig.run(7000);
	report(p, rig.card.maxOpUs / 1000);
	expectClean(p);
	CHECK(p->readErrors == 15, "%llu read errors reported, expected 15", (unsigned long long)p->readErrors);
	CHECK(p->underruns == 0, "%llu underruns", (unsigned long long)p->underruns);
}

// 11. A file shorter than its header says loops (or ends) where the audio really ends.
static void testTruncatedFile() {
	printf("== Truncated file (header claims more audio than there is)\n");
	for (int loop = 0; loop < 2; loop++) {
		Spec s = {"truncated", 44100, 2, 1, 71, 44, 500000};
		s.actualData = 123456;
		Rig rig;
		Player* p = rig.add(s, loop ? "truncated, looping" : "truncated, not looping");
		p->setLooping(loop);
		rig.at(0, [p, s]() { p->start(s, 0); });
		rig.run(5000);
		report(p, rig.card.maxOpUs / 1000);
		expectClean(p);
		CHECK(p->underruns == 0, "[%s] %llu underruns", p->label.c_str(), (unsigned long long)p->underruns);
	}
}

// 12. offset() follows the play position (with the old player's two-block lead), and stop() stops
//     both playback and card reads.
static void testOffsetAndStop() {
	printf("== offset() and stop()\n");
	Spec s = {"44.1k 16-bit stereo", 44100, 2, 2, 81, 44, 1000000};
	Rig rig;
	Player* p = rig.add(s, "offset/stop");
	p->speed = 1.5f;
	p->setLooping(true);
	rig.at(0, [p, s]() { p->start(s, 40000); });
	int checked = 0;
	for (int i = 1; i < 40; i++) {
		rig.at(100.0 * i, [p, &checked]() {
			const uint32_t need = (uint32_t)ceilf(128 * p->speed) * p->ref.spec.frameBytes();
			const uint32_t left = p->ref.spec.dataSize - p->ref.pos;
			const uint32_t bytes = left <= 2 * need ? left : left - 2 * need;
			const float expected = (float)(p->ref.spec.dataSize - bytes) / p->ref.spec.dataSize;
			const float got = p->ra.offset(p->speed);
			if (fabsf(got - expected) > 1e-6f) printf("  offset %f, expected %f\n", got, expected);
			CHECK(fabsf(got - expected) <= 1e-6f, "offset mismatch");
			checked++;
		});
	}
	uint32_t readsAtStop = 0;
	rig.at(4000, [p, &readsAtStop]() {
		p->ra.stop();
		p->expectLive = false;
		readsAtStop = p->file.reads;
	});
	rig.run(5000);
	expectClean(p);
	CHECK(checked == 39, "checked %d offsets", checked);
	CHECK(p->file.reads == readsAtStop, "%u card reads after stop()", p->file.reads - readsAtStop);
	CHECK(!p->ra.isLive(), "still live after stop()");
}

// ---- threaded test: real concurrency, for ThreadSanitizer --------------------------------
// Producer and consumer on two threads (the consumer holds isrMutex while it renders, as the
// interrupt can't be interrupted by a ReadAheadLock). File: 16-bit mono where frame k holds k.
// Every block must be one consistent stretch of the file; consecutive blocks must follow on,
// unless a start happened in between.

struct MemFile {
	uint32_t frames;
	uint64_t pos = 0;
	int read(void* buf, uint32_t n) {
		const uint32_t len = 44 + frames * 2;
		const uint32_t m = pos >= len ? 0 : (n < len - pos ? n : (uint32_t)(len - pos));
		uint8_t* b = (uint8_t*)buf;
		for (uint32_t k = 0; k < m; k++) {
			const uint32_t q = (uint32_t)pos + k;
			b[k] = q < 44 ? 0xEE : (uint8_t)(((q - 44) / 2) >> (((q - 44) & 1) * 8));
		}
		pos += m;
		return (int)m;
	}
	bool seek(uint32_t p) {
		pos = p;
		return true;
	}
};

static void testThreaded() {
	printf("== Threaded producer/consumer (run under -fsanitize=thread to check for races)\n");
	const uint32_t frames = 40000;
	for (float speed : {1.0f, 1.37f}) {
		std::vector<uint8_t> ring(RING);
		ReadAhead ra;
		ra.init(ring.data(), RING);
		ra.setLooping(true);
		MemFile file{frames};
		ReadAhead::Format f;
		f.dataOffset = 44;
		f.dataSize = frames * 2;
		std::atomic<bool> done{false};
		// begun: starts begun (before beginStart); completed: after finishStart returned.
		std::atomic<uint32_t> begun{0}, completed{0};
		ra.beginStart();
		ra.finishStart(file, f, 0, speed);

		uint64_t blocks = 0, bad = 0, underruns = 0;
		std::thread consumer([&]() {
			int16_t out[128];
			bool havePrev = false;
			uint32_t prevCompleted = 0, expectNext = 0;
			const uint32_t perBlock = (uint32_t)ceilf(128 * speed);
			while (!done.load()) {
				// A switch between blocks A and B means a start began before B was rendered
				// and had not completed before A was rendered.
				const uint32_t completedBefore = completed.load();
				const uint32_t u0 = ra.underruns();
				bool sent;
				{
					std::lock_guard<std::recursive_mutex> g(isrMutex);
					sent = ra.render(out, speed);
				}
				if (!sent) continue;
				blocks++;
				if (ra.underruns() != u0) {
					underruns++;
					havePrev = false;
					continue;
				}
				const uint32_t p0 = (uint16_t)out[0];
				for (uint32_t i = 0; i < 128; i++) {
					if ((uint16_t)out[i] != (p0 + (uint32_t)(i * speed)) % frames) {
						bad++;
						break;
					}
				}
				const bool mayJump = !havePrev || begun.load() > prevCompleted;
				if (!mayJump && p0 != expectNext) bad++;
				havePrev = true;
				prevCompleted = completedBefore;
				expectNext = (p0 + perBlock) % frames;
				std::this_thread::sleep_for(std::chrono::microseconds(20));
			}
		});
		std::mt19937 rng(7);
		const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
		int n = 0;
		while (std::chrono::steady_clock::now() < end) {
			ra.service(file);
			if (++n % 50 == 0) {
				begun.fetch_add(1);
				ra.beginStart();
				ra.finishStart(file, f, (rng() % frames) * 2, speed);
				completed.fetch_add(1);
			}
			std::this_thread::sleep_for(std::chrono::microseconds(10));
		}
		done.store(true);
		consumer.join();
		printf("  x%.2f: %llu blocks, %d starts, %llu underruns (allowed here), %llu bad\n", speed,
			(unsigned long long)blocks, n / 50, (unsigned long long)underruns, (unsigned long long)bad);
		CHECK(bad == 0, "%llu inconsistent blocks", (unsigned long long)bad);
		CHECK(blocks > 1000, "only %llu blocks", (unsigned long long)blocks);
	}
}

int main() {
#ifndef THREADED_ONLY
	testFormatsWithStalls();
	testLongStalls();
	testTwoPlayers();
	testShortLoops();
	testEndOfFile();
	testSeeks();
	testThinWindow();
	testStallDuringStart();
	testOverlongStall();
	testReadErrors();
	testTruncatedFile();
	testOffsetAndStop();
#endif
	testThreaded();
	printf(failures ? "\n%d FAILURES\n" : "\nAll read-ahead tests passed.\n", failures);
	return failures ? 1 : 0;
}
