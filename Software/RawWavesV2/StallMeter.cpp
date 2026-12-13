#include "StallMeter.h"

namespace StallMeter {
	volatile uint32_t maxStallMicros = 0;
	volatile uint32_t slowReads = 0;
	uint32_t bestNsPerByte = 1000;
}
