#include "StallMeter.h"

namespace StallMeter {
	volatile uint32_t maxMicros = 0;
	volatile uint32_t slowReads = 0;
	volatile uint32_t lastSlowMillis = 0;
}
