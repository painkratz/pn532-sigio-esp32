// Minimal Crypto1 cipher — from Proxmark3 common/crapto1/crypto1.c (GPLv3).
#include "crypto1.h"
#include "esp_attr.h"   // IRAM: called with interrupts off in the tag emulator

#define LF_POLY_ODD   (0x29CE5CU)
#define LF_POLY_EVEN  (0x870804U)
#define BIT(x, n)     ((uint32_t)((x) >> (n)) & 1)
#define BEBIT(x, n)   BIT(x, (n) ^ 24)
#define evenparity32(x) ((uint32_t)__builtin_parity((unsigned)(x)))

uint32_t IRAM_ATTR filter(uint32_t const x) {
    uint32_t f;
    f  = 0xf22c0U >> (x       & 0xf) & 16;
    f |= 0x6c9c0U >> (x >>  4 & 0xf) &  8;
    f |= 0x3c8b0U >> (x >>  8 & 0xf) &  4;
    f |= 0x1e458U >> (x >> 12 & 0xf) &  2;
    f |= 0x0d938U >> (x >> 16 & 0xf) &  1;
    return BIT(0xEC57E80AU, f);
}

void IRAM_ATTR crypto1_init(struct Crypto1State *s, uint64_t key) {
    s->odd = 0;
    s->even = 0;
    for (int i = 47; i > 0; i -= 2) {
        s->odd  = s->odd  << 1 | BIT(key, (i - 1) ^ 7);
        s->even = s->even << 1 | BIT(key, i ^ 7);
    }
}

uint8_t IRAM_ATTR crypto1_bit(struct Crypto1State *s, uint8_t in, int is_encrypted) {
    uint32_t feedin, t;
    uint8_t ret = filter(s->odd);
    feedin  = ret & (!!is_encrypted);
    feedin ^= !!in;
    feedin ^= LF_POLY_ODD & s->odd;
    feedin ^= LF_POLY_EVEN & s->even;
    s->even = s->even << 1 | (evenparity32(feedin));
    t = s->odd; s->odd = s->even; s->even = t;
    return ret;
}

uint8_t IRAM_ATTR crypto1_byte(struct Crypto1State *s, uint8_t in, int is_encrypted) {
    uint8_t ret = 0;
    for (int i = 0; i < 8; i++)
        ret |= crypto1_bit(s, BIT(in, i), is_encrypted) << i;
    return ret;
}

uint32_t IRAM_ATTR crypto1_word(struct Crypto1State *s, uint32_t in, int is_encrypted) {
    uint32_t ret = 0;
    for (int i = 0; i < 32; i++)
        ret |= (uint32_t)crypto1_bit(s, BEBIT(in, i), is_encrypted) << (24 ^ i);
    return ret;
}

uint32_t IRAM_ATTR prng_successor(uint32_t x, uint32_t n) {
    x = (x >> 8 & 0xff00ff) | (x & 0xff00ff) << 8; x = x >> 16 | x << 16;
    while (n--)
        x = x >> 1 | (x >> 16 ^ x >> 18 ^ x >> 19 ^ x >> 21) << 31;
    x = (x >> 8 & 0xff00ff) | (x & 0xff00ff) << 8; x = x >> 16 | x << 16;
    return x;
}
