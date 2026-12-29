// ISO14443-A modified Miller (reader -> tag, 106 kbit/s) decoder. Pure C.
#pragma once
#include <stdint.h>

// pause_ns: start time of each carrier pause, relative to the first one.
// Writes data bits (one per byte, LSB-first on air, parity included).
// Returns the bit count, or -1 if the timing is not a Miller frame.
int miller_decode(const uint32_t *pause_ns, int n, uint8_t *bits, int max_bits);
