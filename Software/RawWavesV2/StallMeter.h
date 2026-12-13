#ifndef StallMeter_h
#define StallMeter_h

#include <Arduino.h>

/*
 * DIAGNOSTIC BUILD ONLY (not for upstream).
 * Measures how long each SD card read in SDPlayPCM::update() takes. Those reads run inside the
 * audio interrupt, so a read longer than one audio block (~2.9 ms) is an audible glitch.
 *
 * Display (replaces the peak meter):
 *   Bank LEDs, latched since power-on, left to right: a read took longer than 3 / 10 / 30 / 100 ms.
 *   RESET LED: lit for 250 ms after every read longer than 3 ms.
 */
namespace StallMeter {
	extern volatile uint32_t maxMicros;     // longest read since power-on
	extern volatile uint32_t slowReads;     // reads longer than SLOW_MICROS
	extern volatile uint32_t lastSlowMillis;
	const uint32_t SLOW_MICROS = 3000;

	inline uint32_t start() { return ARM_DWT_CYCCNT; }

	inline void stop(uint32_t startCycles) {
		uint32_t us = (ARM_DWT_CYCCNT - startCycles) / (F_CPU_ACTUAL / 1000000);
		if(us > maxMicros) maxMicros = us;
		if(us > SLOW_MICROS) {
			slowReads++;
			lastSlowMillis = millis();
		}
	}

	// Bank LED bits: bit 0 (leftmost) >3 ms, bit 1 >10 ms, bit 2 >30 ms, bit 3 >100 ms.
	inline uint8_t ledBits() {
		uint32_t m = maxMicros;
		return (m > 3000 ? 1 : 0) | (m > 10000 ? 2 : 0) | (m > 30000 ? 4 : 0) | (m > 100000 ? 8 : 0);
	}

	inline bool recentSlowRead() {
		return slowReads > 0 && (millis() - lastSlowMillis) < 250;
	}
}

#endif
