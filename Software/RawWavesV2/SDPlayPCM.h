/* Audio Library for Teensy 3.X
 * Copyright (c) 2014, Paul Stoffregen, paul@pjrc.com
 *
 * Development of this audio library was funded by PJRC.COM, LLC by sales of
 * Teensy and Audio Adaptor boards.  Please support PJRC's efforts to develop
 * open source software by purchasing Teensy or other PJRC products.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice, development funding notice, and this permission
 * notice shall be included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#ifndef RMPlaySDraw_h_
#define RMPlaySDraw_h_

#include <Arduino.h>
#include <AudioStream.h>
#include <SD.h>
#include "AudioFileInfo.h"
#include "ReadAhead.h"

// Read-ahead ring per player, in RAM2 (DMAMEM). A multiple of ReadAhead::ALIGN.
// Holds 1.74 s of 44.1k 16-bit mono, 0.53 s of 48k 24-bit stereo or 96k 24-bit mono, and
// 0.11 s at the fastest rate the player can be asked for (96k 16-bit stereo at 3.56x pitch).
#define READ_AHEAD_BYTES (ReadAhead::ALIGN * 100)

// Plays a raw or WAV file from the SD card. The card is read only from the main loop
// (service(), and the start/seek calls); the audio interrupt (update()) only takes samples
// from a read-ahead buffer, so a slow card read no longer interrupts the audio. See ReadAhead.h.
// reference: https://www.pjrc.com/teensy/td_libs_AudioNewObjects.html
class SDPlayPCM: public AudioStream {
public:
	SDPlayPCM(void) : AudioStream(0, NULL) { begin(); }
	void begin(void);
	// Start, seek and restart read the first few blocks before they return, while whatever
	// this player was playing carries on. Playback then switches over between two blocks.
	bool playFrom(AudioFileInfo* info);
	bool hasFinished(void) { return stream.hasFinished(); }
	void restart();
	bool isPlaying(void) { return stream.isLive(); }
	void stop(void);
	void loopPlayback(bool loop);

	bool skipTo(uint32_t dataOffset);
	float offset(void);

	// Call from the main loop as often as possible: keeps the read-ahead buffer topped up.
	void service(void);
	// Audio blocks played as silence because the buffer ran dry (the card was too slow for too long).
	uint32_t underruns(void) { return stream.underruns(); }

	virtual void update(void);

	uint8_t playerID = 0;

	volatile float playbackSpeed = 1.0;

	volatile uint16_t bufferFills = 0; // card reads
	volatile uint16_t updates = 0;     // audio blocks played
	volatile uint16_t errors = 0;      // card errors

	File rawfile;

private:
	bool start(uint32_t dataPosition);

	ReadAhead stream;
	ReadAhead::Format format;
	String filename;

	// After a card error, retry once per audio block, as the old player did.
	bool errorWait = false;
	uint16_t errorAtUpdate = 0;
};

#endif
