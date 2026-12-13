#ifndef ReadAhead_h
#define ReadAhead_h

/*
 * SD read-ahead for one PCM stream.
 *
 * The player used to read the SD card inside the audio update interrupt, one audio block
 * (2.9 ms) at a time, so any card read slower than that was an audible glitch. Cards stall
 * for 30-100 ms now and then. Here the main loop (the producer) reads the file ahead, in
 * large chunks, into a big ring buffer. The audio interrupt (the consumer) only copies samples
 * out of the ring. A card stall now holds up the main loop, while the audio plays on from the ring.
 *
 * One producer (main loop: service(), beginStart(), finishStart(), stop()) and one consumer
 * (audio interrupt: render()). The producer owns `head` and the file. The consumer owns `tail`.
 * Both count bytes modulo 2 * size, so that a full ring and an empty one look different.
 * Everything else the consumer reads (the format, the play position) changes only inside a
 * ReadAheadLock, when the consumer can't be running.
 *
 * Starting or seeking (beginStart + finishStart) keeps the audio already in the ring playing
 * while the card opens, seeks and reads the first few blocks of the new position, then
 * switches over between two audio blocks. So a slow open is heard as a late start, not as a gap.
 *
 * No Arduino headers, so the host tests can include this file.
 */

#include <stdint.h>
#include <string.h>
#include <math.h>
#include <atomic>

#ifndef READAHEAD_BLOCK_SAMPLES
#define READAHEAD_BLOCK_SAMPLES 128 // AUDIO_BLOCK_SAMPLES
#endif

#ifndef READAHEAD_CUSTOM_LOCK
// Keeps the audio interrupt out (all interrupts, for a few instructions). Restores the
// previous mask on exit, so it nests and is safe inside AudioNoInterrupts().
struct ReadAheadLock {
	uint32_t primask;
	ReadAheadLock() { __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(primask) :: "memory"); }
	~ReadAheadLock() { __asm__ volatile("msr primask, %0" :: "r"(primask) : "memory"); }
};
#endif

class ReadAhead {
public:
	// The ring size must be a multiple of this: lcm(512, 12). Every frame size (2, 3, 4 or 6
	// bytes) divides it, so a frame never straddles the end of the ring.
	static const uint32_t ALIGN = 1536;
	// Largest read. The producer waits until this much room is free, so reads are multi-sector.
	static const uint32_t CHUNK = 8192;
	static const uint32_t SECTOR = 512;
	// A start or seek reads this many audio blocks before it switches over.
	static const uint32_t PRIME_BLOCKS = 4;
	// Room kept for that first read. The old audio keeps playing from the rest of the ring.
	static const uint32_t PRIME_ROOM = 16384;

	struct Format {
		uint32_t dataOffset = 0; // file position of the first byte of audio
		uint32_t dataSize = 0;   // bytes of audio
		uint8_t bytesPerSample = 2;
		uint8_t channels = 1;
		float sampleRateSpeed = 1.0f; // sample rate / 44100
	};

	// bytes: a multiple of ALIGN, at least 8 * CHUNK.
	void init(uint8_t* ring, uint32_t bytes) {
		buffer = ring;
		size = bytes;
		wrapAt = 2 * bytes;
		head.store(0);
		tail.store(0);
		wr = 0;
	}

	void setLooping(bool loop) { looping = loop; }

	// ---- main loop -------------------------------------------------------------------

	// Start or seek, part 1 of 2. Stops topping up the current audio, and trims it if needed so
	// the new audio has room. What is left keeps playing until finishStart() switches over.
	void beginStart() {
		if (!buffer) return;
		ReadAheadLock lock;
		const uint32_t t = tail.load(std::memory_order_relaxed);
		uint32_t h = head.load(std::memory_order_relaxed);
		if (!live.load(std::memory_order_relaxed)) h = t;
		const uint32_t keep = size - PRIME_ROOM - ALIGN;
		if (distance(t, h) > keep) {
			h = advance(t, keep);
			head.store(h, std::memory_order_relaxed);
		}
		// The new audio starts at the next aligned position, so its frames don't straddle the end.
		const uint32_t r = h % ALIGN;
		newStart = r ? advance(h, ALIGN - r) : h;
		wr = newStart;
		reading = false;
	}

	// Start or seek, part 2 of 2. Positions `file` at dataPos (bytes into the audio, a whole
	// frame), reads the first few blocks, and switches playback over to them.
	// Reader needs int read(void*, uint32_t) (-1 on error) and bool seek(uint32_t).
	// Returns false on a card error. Playback switches over anyway, and service() retries.
	template<class Reader>
	bool finishStart(Reader& file, const Format& f, uint32_t dataPos, float playbackSpeed) {
		if (!buffer) return false;
		fmt = f;
		filePos = f.dataSize ? dataPos % f.dataSize : 0;
		seekPending = true;
		dataEnd = (f.dataSize == 0);

		const uint32_t frameBytes = f.bytesPerSample * f.channels;
		uint32_t target = PRIME_BLOCKS * blockBytes(frameBytes, playbackSpeed * f.sampleRateSpeed);
		if (target > PRIME_ROOM - SECTOR) target = PRIME_ROOM - SECTOR;
		uint32_t primed = 0;
		bool ok = true;
		for (int i = 0; i < 16 && primed < target && !dataEnd; i++) {
			uint32_t want = target - primed;
			// Extend to a sector boundary, so the reads after this one are whole sectors.
			const uint32_t over = (fmt.dataOffset + filePos + want) % SECTOR;
			if (over) want += SECTOR - over;
			if (want > PRIME_ROOM - primed) want = PRIME_ROOM - primed;
			const int32_t got = readChunk(file, want);
			if (got < 0) {
				ok = false;
				break;
			}
			primed += got;
		}

		{
			ReadAheadLock lock;
			tail.store(newStart, std::memory_order_relaxed);
			head.store(wr, std::memory_order_relaxed);
			frameSize = frameBytes;
			bytesPerSample = f.bytesPerSample;
			sampleRateSpeed = f.sampleRateSpeed;
			playSize = f.dataSize;
			playPos.store(f.dataSize ? dataPos % f.dataSize : 0, std::memory_order_relaxed);
			finished.store(false, std::memory_order_relaxed);
			eof.store(dataEnd, std::memory_order_relaxed);
			live.store(true, std::memory_order_release);
		}
		reading = true;
		return ok;
	}

	// Call often from the main loop. Reads up to CHUNK bytes ahead once that much room is free.
	// Returns the bytes read, or -1 on a card error (call again to retry).
	template<class Reader>
	int32_t service(Reader& file) {
		if (!reading || dataEnd) return 0;
		if (size - distance(tail.load(std::memory_order_acquire), wr) < CHUNK) return 0;
		// Room only grows while we read (the consumer frees more), so CHUNK always fits.
		uint32_t total = 0;
		for (int i = 0; i < 4 && total < CHUNK && !dataEnd; i++) {
			const int32_t got = readChunk(file, CHUNK - total);
			if (got < 0) return -1;
			total += got;
			if (dataEnd) {
				// Publish the last data and the end together, or the consumer could count the
				// last partial block as an underrun instead of playing it out.
				ReadAheadLock lock;
				head.store(wr, std::memory_order_relaxed);
				eof.store(true, std::memory_order_relaxed);
			} else {
				head.store(wr, std::memory_order_release);
			}
		}
		return total;
	}

	void stop() {
		live.store(false, std::memory_order_release);
		reading = false;
	}

	bool isLive() const { return live.load(std::memory_order_acquire); }
	bool hasFinished() const { return finished.load(std::memory_order_acquire); }
	uint32_t underruns() const { return underrunCount.load(std::memory_order_relaxed); }
	// Audio bytes buffered ahead of the play position.
	uint32_t buffered() const {
		return distance(tail.load(std::memory_order_acquire), head.load(std::memory_order_acquire));
	}

	// Progress through the audio, 0 to 1, shifted forward by two blocks like the old player's.
	float offset(float playbackSpeed) const {
		const uint32_t total = playSize;
		if (total == 0) return 0;
		const uint32_t left = total - playPos.load(std::memory_order_relaxed);
		const uint32_t ahead = 2 * blockBytes(frameSize, playbackSpeed * sampleRateSpeed);
		const uint32_t bytes = left <= ahead ? left : left - ahead;
		return (float)(total - bytes) / total;
	}

	// ---- audio interrupt ---------------------------------------------------------------

	// Fills one audio block. Returns false if not playing (send nothing). On an underrun the
	// block is silent, nothing is consumed and the underrun is counted. At the end of a file
	// that doesn't loop, plays what is left then stops.
	bool render(int16_t* out, float playbackSpeed) {
		if (!live.load(std::memory_order_acquire)) return false;
		const float speed = playbackSpeed * sampleRateSpeed;
		const uint32_t fb = frameSize;
		const uint32_t need = blockBytes(fb, speed);

		const bool atEnd = eof.load(std::memory_order_acquire);
		const uint32_t t = tail.load(std::memory_order_relaxed);
		const uint32_t avail = distance(t, head.load(std::memory_order_acquire));
		uint32_t usable = need;
		if (avail < need) {
			if (!atEnd) {
				memset(out, 0, READAHEAD_BLOCK_SAMPLES * sizeof(int16_t));
				underrunCount.store(underrunCount.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
				return true;
			}
			usable = avail - avail % fb;
		}

		// Same sampling as the old player: no interpolation; each block starts on a whole frame
		// and uses ceil(128 * speed) frames. Takes the left channel of stereo files, and the top
		// 16 bits of 24-bit ones.
		const uint32_t base = t < size ? t : t - size;
		for (uint32_t i = 0; i < READAHEAD_BLOCK_SAMPLES; i++) {
			const uint32_t off = (uint32_t)(i * speed) * fb;
			if (off >= usable) {
				out[i] = 0;
				continue;
			}
			uint32_t p = base + off;
			if (p >= size) p -= size;
			if (bytesPerSample == 2) {
				out[i] = (int16_t)(buffer[p] | (buffer[p + 1] << 8));
			} else if (bytesPerSample == 3) {
				out[i] = (int16_t)(buffer[p + 1] | (buffer[p + 2] << 8));
			} else {
				out[i] = 0;
			}
		}

		tail.store(advance(t, usable), std::memory_order_release);
		if (playSize) {
			playPos.store((playPos.load(std::memory_order_relaxed) + usable) % playSize, std::memory_order_relaxed);
		}
		if (usable < need) {
			finished.store(true, std::memory_order_release);
			live.store(false, std::memory_order_release);
		}
		return true;
	}

private:
	// Bytes one audio block uses at this speed (speed includes the sample-rate factor).
	uint32_t blockBytes(uint32_t frameBytes, float speed) const {
		uint32_t frames = (uint32_t)ceilf(READAHEAD_BLOCK_SAMPLES * speed);
		const uint32_t maxFrames = frameBytes ? (size / 4) / frameBytes : 0;
		if (frames > maxFrames) frames = maxFrames;
		return frames * frameBytes;
	}

	uint32_t advance(uint32_t count, uint32_t n) const {
		count += n;
		return count >= wrapAt ? count - wrapAt : count;
	}

	uint32_t distance(uint32_t from, uint32_t to) const { return to >= from ? to - from : to + wrapAt - from; }

	// Reads up to maxBytes into the ring at `wr` (not yet visible to the consumer). Loops back to
	// the start of the audio at its end, or flags dataEnd if not looping. Returns the bytes read
	// (0 at a loop point or at the end), or -1 on a card error.
	template<class Reader>
	int32_t readChunk(Reader& file, uint32_t maxBytes) {
		if (dataEnd) return 0;
		if (filePos >= fmt.dataSize) {
			if (!looping || fmt.dataSize == 0) {
				dataEnd = true;
				return 0;
			}
			filePos = 0;
			seekPending = true;
		}
		if (seekPending) {
			if (!file.seek(fmt.dataOffset + filePos)) return -1;
			seekPending = false;
		}
		const uint32_t i = wr < size ? wr : wr - size;
		uint32_t n = maxBytes;
		bool trim = true;
		if (n >= size - i) { // up to the end of the ring
			n = size - i;
			trim = false;
		}
		if (n >= fmt.dataSize - filePos) { // up to the end of the audio
			n = fmt.dataSize - filePos;
			trim = false;
		}
		if (trim) {
			// End on a sector boundary, so the next read is whole sectors (one card command).
			const uint32_t over = (fmt.dataOffset + filePos + n) % SECTOR;
			if (n > over) n -= over;
		}
		if (n == 0) return 0;
		const int32_t got = file.read(buffer + i, n);
		if (got < 0) {
			seekPending = true; // the file position is unknown after an error
			return -1;
		}
		if (got == 0) {
			// The file is shorter than its header says: treat this as the end of the audio.
			if (!looping || filePos == 0) {
				dataEnd = true;
			} else {
				filePos = 0;
				seekPending = true;
			}
			return 0;
		}
		wr = advance(wr, got);
		filePos += got;
		if (filePos >= fmt.dataSize && !looping) dataEnd = true;
		return got;
	}

	uint8_t* buffer = nullptr;
	uint32_t size = 0;
	uint32_t wrapAt = 0;

	// Shared. head: written by the producer; tail: by the consumer (and by the producer inside
	// a ReadAheadLock when switching over).
	std::atomic<uint32_t> head{0};
	std::atomic<uint32_t> tail{0};
	std::atomic<bool> live{false};
	std::atomic<bool> eof{false};      // a non-looping file has been read to the end
	std::atomic<bool> finished{false};
	std::atomic<uint32_t> playPos{0};  // audio position of tail, in bytes
	std::atomic<uint32_t> underrunCount{0};

	// Consumer's format. Written only inside a ReadAheadLock.
	uint32_t frameSize = 2;
	uint8_t bytesPerSample = 2;
	float sampleRateSpeed = 1.0f;
	uint32_t playSize = 0;

	// Producer only.
	Format fmt;
	uint32_t wr = 0;        // write position (the head the consumer will see next)
	uint32_t newStart = 0;  // where the audio being started begins
	uint32_t filePos = 0;   // audio position of the next byte to read
	bool seekPending = false;
	bool dataEnd = false;
	bool reading = false;
	bool looping = false;
};

#endif
