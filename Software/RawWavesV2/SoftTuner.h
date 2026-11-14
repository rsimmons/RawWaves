#ifndef SoftTuner_h
#define SoftTuner_h

// Pure logic for soft tuner mode, kept free of Teensy dependencies so it can be
// unit tested on a computer (see test/soft_tuner_test.cpp).

#include <math.h>
#include <stdint.h>

#define FADE_MODE_CONSTANT_POWER 0
#define FADE_MODE_LINEAR 1

// How far (in stations) the position must move past the current pair before
// a new pair is chosen. Stops a voice reloading files repeatedly when the knob
// rests exactly on a station.
#define SOFT_PAIR_HYSTERESIS 0.02f

namespace SoftTuner {

// Map the fraction between two stations (0 - 1) through the dead band.
// deadBandPercent is the share of the distance between stations where one
// station plays alone, split evenly either side of each station.
inline float shapeFraction(float f, uint8_t deadBandPercent) {
	float d = deadBandPercent / 100.0f;
	float half = d * 0.5f;
	if(f <= half) return 0.0f;
	if(f >= 1.0f - half) return 1.0f;
	return (f - half) / (1.0f - d);
}

// Work out which stations should sound, and how loud.
// pairLo is state carried between calls (start with -1).
// Returns how many entries of need[]/gain[] are used (1 or 2).
inline int mix(float position, uint16_t count, uint8_t deadBandPercent, uint8_t fadeMode,
		int16_t& pairLo, int16_t need[2], float gain[2]) {
	if(count <= 1) {
		pairLo = 0;
		need[0] = 0;
		gain[0] = 1.0f;
		return 1;
	}
	float maxPos = count - 1;
	if(position < 0.0f) position = 0.0f;
	if(position > maxPos) position = maxPos;

	if(pairLo < 0 || position < pairLo - SOFT_PAIR_HYSTERESIS
			|| position > pairLo + 1 + SOFT_PAIR_HYSTERESIS) {
		pairLo = (int16_t) floorf(position);
		if(pairLo > count - 2) pairLo = count - 2;
		if(pairLo < 0) pairLo = 0;
	}

	float f = position - pairLo;
	if(f < 0.0f) f = 0.0f;
	if(f > 1.0f) f = 1.0f;
	f = shapeFraction(f, deadBandPercent);
	need[0] = pairLo;
	need[1] = pairLo + 1;
	if(fadeMode == FADE_MODE_LINEAR) {
		gain[0] = 1.0f - f;
		gain[1] = f;
	} else {
		gain[0] = cosf(f * (float)M_PI_2);
		gain[1] = sinf(f * (float)M_PI_2);
	}
	return 2;
}

// Give each voice a needed station: voices keep a station they already hold,
// remaining stations go to remaining voices. held[v] is the station voice v
// holds (-1 = none, or a stale value for a voice that must reload anyway).
// assigned[v] receives an index into need[], or -1 if voice v is not needed.
inline void assign(const int16_t held[2], const int16_t need[2], int nNeed, int assigned[2]) {
	assigned[0] = assigned[1] = -1;
	bool satisfied[2] = { false, false };
	for(int j = 0; j < nNeed; j++) {
		for(int v = 0; v < 2; v++) {
			if(assigned[v] < 0 && held[v] == need[j]) {
				assigned[v] = j;
				satisfied[j] = true;
				break;
			}
		}
	}
	for(int j = 0; j < nNeed; j++) {
		if(satisfied[j]) continue;
		for(int v = 0; v < 2; v++) {
			if(assigned[v] < 0) {
				assigned[v] = j;
				satisfied[j] = true;
				break;
			}
		}
	}
}

} // namespace SoftTuner

#endif
