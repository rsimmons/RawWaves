#ifndef GainRamp_h
#define GainRamp_h

#include <Arduino.h>
#include <AudioStream.h>

// A gain stage whose gain glides linearly across each audio block from the
// previous target to the new one, so that gain changes made from the main loop
// (e.g. while turning the STATION knob in soft tuner mode) are free of zipper
// noise. A full-scale change completes within one block (~2.9ms at 44.1kHz).
//
// Used by the soft tuner mode. In sharp mode the target stays at 1.0 and blocks
// pass through untouched.
class AudioGainRamp : public AudioStream {
public:
	AudioGainRamp() : AudioStream(1, inputQueueArray) {}

	// Gain, 0.0 - 1.0
	void setTarget(float gain) {
		if (gain < 0.0f) gain = 0.0f;
		if (gain > 1.0f) gain = 1.0f;
		target = gain;
	}

	// Gain applied at the end of the most recent block.
	float current() const { return currentGain; }

	virtual void update(void) {
		const float t = target;
		const float g0 = currentGain;

		// Unity, no change: pass through without copying.
		if (g0 >= 1.0f && t >= 1.0f) {
			audio_block_t *block = receiveReadOnly();
			if (block) {
				transmit(block);
				release(block);
			}
			return;
		}

		audio_block_t *block = receiveWritable();
		if (!block) {
			// Input not playing; nothing to ramp, so just adopt the target.
			currentGain = t;
			return;
		}

		// Silent and staying silent: send nothing (the mixer treats it as zero).
		if (g0 <= 0.0f && t <= 0.0f) {
			release(block);
			currentGain = 0.0f;
			return;
		}

		float g = g0;
		const float step = (t - g0) / AUDIO_BLOCK_SAMPLES;
		for (int i = 0; i < AUDIO_BLOCK_SAMPLES; i++) {
			g += step;
			int32_t s = (int32_t)(block->data[i] * g);
			if (s > 32767) s = 32767;
			if (s < -32768) s = -32768;
			block->data[i] = (int16_t)s;
		}
		currentGain = t;
		transmit(block);
		release(block);
	}

private:
	audio_block_t *inputQueueArray[1];
	volatile float target = 1.0f;
	volatile float currentGain = 1.0f;
};

#endif
