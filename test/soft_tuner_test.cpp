// Host-side tests for soft tuner mode logic.
// Build & run:  c++ -std=c++17 -I../Software/RawWavesV2 soft_tuner_test.cpp -o /tmp/st && /tmp/st
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <initializer_list>
#include "SoftTuner.h"

static int failures = 0;
#define CHECK(cond, ...) do { if(!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while(0)

// Minimal model of the engine: two voices, each holding a station and a gain.
struct Model {
	int16_t held[2] = { -1, -1 };
	float gain[2] = { 0, 0 };
	int16_t pairLo = -1;
	int reloads = 0;
	float worstGainAtSwap = 0; // loudest a voice was when it had to change file

	void step(float pos, uint16_t count, uint8_t dead, uint8_t mode) {
		int16_t need[2]; float g[2];
		int n = SoftTuner::mix(pos, count, dead, mode, pairLo, need, g);
		int assigned[2];
		SoftTuner::assign(held, need, n, assigned);
		for(int v = 0; v < 2; v++) {
			if(assigned[v] < 0) { held[v] = -1; gain[v] = 0; continue; }
			int16_t s = need[assigned[v]];
			if(held[v] != s) {
				if(held[v] >= 0) {
					reloads++;
					if(gain[v] > worstGainAtSwap) worstGainAtSwap = gain[v];
				}
				held[v] = s;
			}
			gain[v] = g[assigned[v]];
		}
	}
	float gainOf(int16_t station) const {
		float t = 0;
		for(int v = 0; v < 2; v++) if(held[v] == station) t += gain[v];
		return t;
	}
};

int main() {
	const uint16_t N = 8;

	// 1. Slow sweeps up and down: swaps only happen on silent voices, and each
	//    station boundary costs exactly one reload.
	for(uint8_t mode = 0; mode <= 1; mode++) {
		for(uint8_t dead : { 0, 20, 50, 90 }) {
			Model m;
			for(float p = 0; p <= N - 1; p += 0.0005f) m.step(p, N, dead, mode);
			for(float p = N - 1; p >= 0; p -= 0.0005f) m.step(p, N, dead, mode);
			CHECK(m.worstGainAtSwap < 1e-3f, "mode %d dead %d: swapped a voice at gain %f", mode, dead, m.worstGainAtSwap);
			// Up: stations 2..7 each loaded once (0,1 initially). Down: 5..0.
			CHECK(m.reloads == 2 * (N - 2), "mode %d dead %d: %d reloads, expected %d", mode, dead, m.reloads, 2 * (N - 2));
		}
	}

	// 2. Gains: station alone at its centre; complementary in between.
	for(uint8_t mode = 0; mode <= 1; mode++) {
		Model m;
		for(int s = 0; s < N; s++) {
			m.step(s, N, 0, mode);
			CHECK(fabsf(m.gainOf(s) - 1.0f) < 1e-5f, "mode %d: station %d gain %f at its centre", mode, s, m.gainOf(s));
		}
		for(float p = 0; p <= N - 1; p += 0.01f) {
			m.step(p, N, 0, mode);
			int lo = m.pairLo;
			float a = m.gainOf(lo), b = m.gainOf(lo + 1);
			float sum = mode == FADE_MODE_LINEAR ? a + b : a * a + b * b;
			CHECK(fabsf(sum - 1.0f) < 1e-4f, "mode %d at %f: gains %f %f", mode, p, a, b);
		}
		Model h;
		h.step(2.5f, N, 0, mode);
		float expect = mode == FADE_MODE_LINEAR ? 0.5f : sqrtf(0.5f);
		CHECK(fabsf(h.gainOf(2) - expect) < 1e-4f && fabsf(h.gainOf(3) - expect) < 1e-4f, "mode %d midpoint", mode);
	}

	// 3. Dead band: with 40%, a station plays alone within +-0.2 of its centre.
	{
		Model m;
		for(float p : { 3.0f, 3.15f, 3.199f, 2.81f }) {
			m.step(p, N, 40, 0);
			CHECK(fabsf(m.gainOf(3) - 1.0f) < 1e-5f, "dead band: station 3 gain %f at %f", m.gainOf(3), p);
		}
		m.step(3.25f, N, 40, 0);
		CHECK(m.gainOf(3) < 1.0f && m.gainOf(4) > 0.0f, "dead band: should be fading at 3.25");
		m.step(3.5f, N, 40, 0);
		CHECK(fabsf(m.gainOf(3) - m.gainOf(4)) < 1e-5f, "dead band: midpoint still symmetric");
	}

	// 4. Knob resting on a station with noise: no reload chatter.
	{
		Model m;
		m.step(4.0f, N, 0, 0);
		srand(1);
		int before = m.reloads;
		for(int i = 0; i < 100000; i++) {
			float noise = ((rand() / (float)RAND_MAX) - 0.5f) * 0.03f; // +-0.015 stations
			m.step(4.0f + noise, N, 0, 0);
		}
		CHECK(m.reloads - before <= 1, "noise at a station caused %d reloads", m.reloads - before);
		CHECK(m.gainOf(4) > 0.99f, "station 4 should dominate, gain %f", m.gainOf(4));
	}

	// 5. Jumps (e.g. stepped CV): both needed stations end up loaded.
	{
		Model m;
		m.step(1.3f, N, 0, 0);
		m.step(5.6f, N, 0, 0);
		CHECK((m.held[0] == 5 && m.held[1] == 6) || (m.held[0] == 6 && m.held[1] == 5), "after jump held %d %d", m.held[0], m.held[1]);
		m.step(6.0f, N, 0, 0);
		m.step(7.0f, N, 0, 0);
		CHECK(fabsf(m.gainOf(7) - 1.0f) < 1e-5f, "top station full at the end of travel");
		m.step(0.0f, N, 0, 0);
		CHECK(fabsf(m.gainOf(0) - 1.0f) < 1e-5f, "bottom station full at the start of travel");
	}

	// 6. Edge cases: one and two file banks, out of range positions.
	{
		Model m;
		m.step(0.7f, 1, 0, 0);
		CHECK(fabsf(m.gainOf(0) - 1.0f) < 1e-5f && (m.held[0] == -1 || m.held[1] == -1), "single file bank");
		Model t;
		t.step(-3.0f, 2, 0, 0);
		CHECK(fabsf(t.gainOf(0) - 1.0f) < 1e-5f, "negative position clamps");
		t.step(9.0f, 2, 0, 0);
		CHECK(fabsf(t.gainOf(1) - 1.0f) < 1e-5f, "large position clamps");
	}

	if(failures == 0) printf("All soft tuner tests passed.\n");
	return failures ? 1 : 0;
}
