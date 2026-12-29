#include "miller.h"
#include <string.h>
#include "esp_attr.h"

#define HALF_BIT_NS16 75516u      // 64/fc = 4719.764 ns, scaled x16

// IRAM, 32-bit only: also runs inside the reply deadline with interrupts off.
// shortcut: frames longer than ~260 ms overflow, far beyond any ISO14443 frame
int IRAM_ATTR miller_decode(const uint32_t *pause_ns, int n, uint8_t *bits, int max_bits) {
    if (n < 2) return -1;
    memset(bits, 0, max_bits);
    int last = 0, last_val = 0;
    for (int i = 1; i < n; i++) {
        uint32_t t = (pause_ns[i] - pause_ns[0]) * 16u;
        int h = (int)((t + HALF_BIT_NS16 / 2) / HALF_BIT_NS16);
        int32_t err = (int32_t)(t - (uint32_t)h * HALF_BIT_NS16);
        if (err < 0) err = -err;
        if (err > (int32_t)(HALF_BIT_NS16 * 3 / 10)) return -1;
        int idx = h / 2;                 // bit 0 is the start bit
        if (idx <= last || idx > max_bits) return -1;
        // Legal gaps between pauses are 2, 3 or 4 half-bits.
        if (h - (last * 2 + last_val) > 4) return -1;
        last = idx;
        last_val = h & 1;                // mid-bit pause = 1, start-of-bit = 0
        bits[idx - 1] = last_val;
    }
    // A trailing 0-pause is the end-of-frame bit, not data.
    return last_val ? last : last - 1;
}
