#ifndef StallMeter_h
#define StallMeter_h

#include <Arduino.h>

/*
 * DIAGNOSTIC BUILD ONLY (not for upstream). Read-ahead version of the SD stall meter.
 *
 * Card reads now happen in the main loop, in chunks of up to 8 KB, and the audio plays from a
 * read-ahead buffer. This measures each read's stall: the time it took beyond its data transfer.
 * The transfer time is estimated from the fastest read seen so far (per byte, reads of 2 KB or
 * more), so a normal 8 KB read counts as no stall. That keeps the bins comparable with the
 * first stall meter, whose reads were only 256 bytes. It also counts underruns: audio blocks
 * played as silence because the buffer ran dry.
 *
 * Display (replaces the peak meter):
 *   Bank LEDs, latched since power-on, left to right: a read stalled for more than 3 / 10 / 30 / 100 ms.
 *   RESET LED: dark = no underrun yet. Lights at the first underrun and stays lit; each later
 *   underrun blinks it off for a quarter of a second.
 */
namespace StallMeter {
	extern volatile uint32_t maxStallMicros; // longest stall since power-on
	extern volatile uint32_t slowReads;      // reads that stalled for more than 3 ms
	extern uint32_t bestNsPerByte;           // fastest read so far (starts at 1 MB/s)

	inline uint32_t start() { return ARM_DWT_CYCCNT; }

	inline void stop(uint32_t startCycles, uint32_t bytes) {
		const uint32_t us = (ARM_DWT_CYCCNT - startCycles) / (F_CPU_ACTUAL / 1000000);
		if(bytes >= 2048) {
			const uint32_t nsPerByte = (uint32_t)((uint64_t)us * 1000 / bytes);
			if(nsPerByte < bestNsPerByte) bestNsPerByte = nsPerByte;
		}
		const uint32_t transferUs = (uint32_t)((uint64_t)bytes * bestNsPerByte / 1000);
		const uint32_t stall = us > transferUs ? us - transferUs : 0;
		if(stall > maxStallMicros) maxStallMicros = stall;
		if(stall > 3000) slowReads++;
	}

	// Bank LED bits: bit 0 (leftmost) >3 ms, bit 1 >10 ms, bit 2 >30 ms, bit 3 >100 ms.
	inline uint8_t ledBits() {
		const uint32_t m = maxStallMicros;
		return (m > 3000 ? 1 : 0) | (m > 10000 ? 2 : 0) | (m > 30000 ? 4 : 0) | (m > 100000 ? 8 : 0);
	}

	// RESET LED state for this underrun total (both players). Call from the main loop.
	inline bool underrunLed(uint32_t underruns) {
		static uint32_t seen = 0;
		static uint32_t blinkStart = 0;
		if(underruns != seen) {
			if(seen > 0) blinkStart = millis();
			seen = underruns;
		}
		if(seen == 0) return false;
		return blinkStart == 0 || millis() - blinkStart >= 250;
	}
}

#endif
