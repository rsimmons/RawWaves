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

#include "SDPlayPCM.h"

#include "RawWaves.h"
#include "StallMeter.h" // DIAGNOSTIC

#ifdef DEBUG_PCM_PLAYER
#define D(x) x
#else
#define D(x)
#endif

// One ring per player (AudioEngine has two), in RAM2. Only the CPU touches them (the SPI reads
// are not DMA), so the data cache needs no maintenance.
static DMAMEM uint8_t ringMemory[2][READ_AHEAD_BYTES] __attribute__((aligned(32)));
static uint8_t ringsUsed = 0;

// What ReadAhead needs from a file.
struct SdReader {
	File& file;
	int read(void* buf, uint32_t n) {
		const uint32_t t = StallMeter::start(); // DIAGNOSTIC
		const int got = file.read(buf, n);
		StallMeter::stop(t, n); // DIAGNOSTIC
		return got;
	}
	bool seek(uint32_t pos) { return file.seek(pos); }
};

void SDPlayPCM::begin(void) {
	static_assert(READ_AHEAD_BYTES % ReadAhead::ALIGN == 0, "ring size must be a multiple of ReadAhead::ALIGN");
	if (ringsUsed < 2) {
		stream.init(ringMemory[ringsUsed++], READ_AHEAD_BYTES);
	}
	errors = 0;
	// Set a dummy filename so it doesn't match anything at startup.
	filename = "--------";
}

void SDPlayPCM::loopPlayback(bool loop) {
	stream.setLooping(loop);
}

// Seek within the current file and switch playback over. The old player's skipTo() and
// restart() also switched at the next audio block, but they froze the audio while the
// card was busy.
bool SDPlayPCM::start(uint32_t dataPosition) {
	SdReader reader{rawfile};
	const bool ok = stream.finishStart(reader, format, dataPosition, playbackSpeed);
	if (!ok) {
		D(Serial.print("SDP: start failed on player "); Serial.println(playerID););
		errors++;
	}
	return ok;
}

bool SDPlayPCM::skipTo(uint32_t dataPosition) {
	if (!rawfile) return false;
	stream.beginStart();
	return start(dataPosition);
}

void SDPlayPCM::restart() {
	stream.beginStart();
	start(0);
}

bool SDPlayPCM::playFrom(AudioFileInfo* info) {
	D(
		Serial.print("SDP: play ");
		Serial.print(info->name);
		Serial.print(" from ");
		Serial.println(info->startPlayFrom);
	);

	// Same file: just seek inside it.
	if (info->name.compareTo(filename) == 0) {
		return skipTo(info->startPlayFrom);
	}

	// The current audio keeps playing from the buffer while the new file opens.
	stream.beginStart();
	filename = info->name;
	rawfile.close();
	rawfile = SD.open(info->name.c_str());

	format.dataOffset = info->dataOffset;
	format.dataSize = info->size;
	format.bytesPerSample = info->getBytesPerSample();
	format.channels = info->getChannels();
	format.sampleRateSpeed = (float) info->getSampleRate() / 44100.0;

	start(info->startPlayFrom);
	return true;
}

void SDPlayPCM::stop(void) {
	stream.stop();
}

void SDPlayPCM::service(void) {
	if (errorWait && updates == errorAtUpdate) return;
	errorWait = false;
	SdReader reader{rawfile};
	const int32_t got = stream.service(reader);
	if (got < 0) {
		D(Serial.print("SDP: read error on player "); Serial.println(playerID););
		errors++;
		errorWait = true;
		errorAtUpdate = updates;
	} else if (got > 0) {
		bufferFills++;
	}
}

// Audio interrupt: no card access here.
void SDPlayPCM::update(void) {
	if (errors > 100) return;
	if (!stream.isLive()) return;

	audio_block_t* block = allocate();
	if (block == NULL) return;
	if (stream.render(block->data, playbackSpeed)) {
		transmit(block);
		updates++;
	}
	release(block);
}

// Progress in file scaled from 0 to 1
float SDPlayPCM::offset(void) {
	return stream.offset(playbackSpeed);
}
