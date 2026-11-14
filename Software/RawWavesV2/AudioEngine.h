#ifndef AudioEngine_h
#define AudioEngine_h

#include <Audio.h>

#include "SDPlayPCM.h"
#include "Settings.h"
#include "GainRamp.h"

#define MAX_ERRORS 10

class AudioEngine {
	public:
		void test(AudioFileInfo& info1, AudioFileInfo& info2);
		void testSwap();

		SDPlayPCM *currentPlayer;
		SDPlayPCM *previousPlayer;
		AudioEffectFade *pFadeOut;
		AudioEffectFade *pFadeIn;

		// Audio engine definitions.
		SDPlayPCM playRaw1;
		SDPlayPCM playRaw2;
		AudioEffectFade fade1;
		AudioEffectFade fade2;
		AudioGainRamp ramp1; // Gain stages used by soft tuner mode (unity otherwise)
		AudioGainRamp ramp2;
		AudioMixer4 mixer;
		AudioAnalyzePeak peak1;
	    AudioOutputPT8211 dac1;
		AudioConnection patchCord1;
		AudioConnection patchCord2;
		AudioConnection patchCord3;
		AudioConnection patchCord4;
		AudioConnection patchCord5;
		AudioConnection patchCord6;
		AudioConnection patchCord7;
		AudioConnection patchCord8;

		elapsedMillis prevAudioElapsed;
		boolean eof = false;

		AudioEngine() : // Constructor definition for AudioEngine class
			patchCord1(playRaw1, fade1), 
			patchCord2(playRaw2, fade2),
			patchCord3(fade1, ramp1),
			patchCord4(fade2, ramp2),
			patchCord5(mixer, 0, dac1, 0),
			patchCord6(mixer, 0, peak1, 0),
			patchCord7(ramp1, 0, mixer, 0),
			patchCord8(ramp2, 0, mixer, 1){
				// Constructor body for AudioEngine class

				playRaw1.playerID = 1;
				playRaw2.playerID = 2;
				currentPlayer = &playRaw1;

				previousPlayer = &playRaw2;
				pFadeOut = &fade1;
				pFadeIn = &fade2;
			}

		void init(Settings& settings);
		boolean update();
		void swap();
		void changeTo(AudioFileInfo* audioFileInfo, unsigned long start);
		void skipTo(uint32_t time);
		void setPlaybackSpeed(float speed);
		void measure();
		float getPeak();
		AudioFileInfo* currentFileInfo;
		boolean error = false;

		// Time elapsed since last switch / skip
		elapsedMillis elapsed = 0;

		// ---- Soft tuner mode ----
		// The STATION position is continuous (e.g. 3.4 = between stations 3 and 4).
		// Two voices play the two adjacent stations with complementary gains.
		boolean softMode = false;
		// Point the engine at a bank's files. Both voices reload.
		void softSetBank(AudioFileInfo* infos, uint16_t count);
		// Restart the virtual radio clock; start is 0 - ADC_MAX_VALUE (START control).
		void softReset(uint32_t start);
		// Call every loop with the smoothed station position (0 - count-1).
		void softUpdate(float position);

	private:
		uint16_t waitCount = 0;
		boolean updateRequired = false;
		AudioFileInfo* nextInfo;
		Settings* settings;

		struct SoftVoice {
			SDPlayPCM* player;
			AudioGainRamp* ramp;
			int16_t station;     // station loaded in this voice, -1 = none
			boolean reposition;  // must reload/seek before it can be heard again
		};
		SoftVoice voices[2];
		AudioFileInfo* softInfos = NULL;
		uint16_t softCount = 0;
		int16_t pairLo = -1;          // lower station of the pair currently fading
		uint32_t clockOrigin = 0;     // millis() when the virtual radio started
		uint32_t softStart = 0;       // START offset at last reset, 0 - ADC_MAX_VALUE
		uint32_t softPositionFor(AudioFileInfo* info);

//		boolean hardSwap = false;
//		boolean looping = false;
//		boolean mute = false;
//		uint16_t declick = 0;

};

#endif
