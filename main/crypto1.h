// Minimal Crypto1 cipher (encrypt/decrypt only) for MIFARE Classic software auth.
// Lifted from Proxmark3 common/crapto1/crypto1.c (bla <blapost@gmail.com>, GPLv3).
// Only the cipher is here; key *recovery* runs off-device (crapto1 in Kali).
#pragma once
#include <stdint.h>

struct Crypto1State { uint32_t odd, even; };

void     crypto1_init(struct Crypto1State *s, uint64_t key);
uint8_t  crypto1_bit(struct Crypto1State *s, uint8_t in, int is_encrypted);
uint8_t  crypto1_byte(struct Crypto1State *s, uint8_t in, int is_encrypted);
uint32_t crypto1_word(struct Crypto1State *s, uint32_t in, int is_encrypted);
uint32_t prng_successor(uint32_t x, uint32_t n);
uint32_t filter(uint32_t x);  // keystream-parity helper used during auth

// ISO14443A odd parity of a byte (1 if the data bits have an even popcount)
static inline uint8_t oddparity8(uint8_t b) { return 1 ^ (uint8_t)__builtin_parity(b); }
