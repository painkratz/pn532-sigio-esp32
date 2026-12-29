// Sector keys of the card to emulate. Copy this file to card_keys.h (git-ignored)
// and put your card's keys there; this example uses the factory default key.
#pragma once
#include <stdint.h>

static uint64_t sector_key(int sector) {
    (void)sector;
    return 0xFFFFFFFFFFFFull;
}
