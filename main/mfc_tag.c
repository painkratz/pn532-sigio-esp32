#include "mfc_tag.h"
#include "esp_attr.h"

static inline uint32_t be32(const uint8_t *b) {
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

void IRAM_ATTR mfc_tag_auth_start(struct Crypto1State *cs, uint64_t key, uint32_t uid, uint32_t nt) {
    crypto1_init(cs, key);
    crypto1_word(cs, uid ^ nt, 0);
}

bool IRAM_ATTR mfc_tag_auth_finish(struct Crypto1State *cs, uint32_t nt, const uint8_t enc[8],
                                   uint8_t at[4], uint8_t at_par[4]) {
    crypto1_word(cs, be32(enc), 1);                       // absorb the reader's nonce
    uint32_t ar = be32(enc + 4) ^ crypto1_word(cs, 0, 0);
    if (ar != prng_successor(nt, 64)) return false;
    uint32_t a = prng_successor(nt, 96);
    for (int i = 0; i < 4; i++) {
        uint8_t b = (uint8_t)(a >> (24 - 8 * i));
        at[i] = crypto1_byte(cs, 0, 0) ^ b;
        at_par[i] = filter(cs->odd) ^ oddparity8(b);       // parity is encrypted too
    }
    return true;
}

void IRAM_ATTR mfc_tag_decrypt(struct Crypto1State *cs, const uint8_t *enc, int n, uint8_t *out) {
    for (int i = 0; i < n; i++) out[i] = enc[i] ^ crypto1_byte(cs, 0, 0);
}

void IRAM_ATTR mfc_tag_encrypt(struct Crypto1State *cs, const uint8_t *plain, int n,
                               uint8_t *out, uint8_t *par) {
    for (int i = 0; i < n; i++) {
        out[i] = plain[i] ^ crypto1_byte(cs, 0, 0);
        par[i] = filter(cs->odd) ^ oddparity8(plain[i]);
    }
}

void IRAM_ATTR mfc_tag_nested_start(struct Crypto1State *cs, uint64_t key, uint32_t uid, uint32_t nt,
                                    uint8_t out[4], uint8_t par[4]) {
    crypto1_init(cs, key);
    uint32_t x = uid ^ nt;
    for (int i = 0; i < 4; i++) {
        uint8_t b = (uint8_t)(nt >> (24 - 8 * i));
        out[i] = b ^ crypto1_byte(cs, (uint8_t)(x >> (24 - 8 * i)), 0);
        par[i] = filter(cs->odd) ^ oddparity8(b);
    }
}

// Reader side of the protocol, to check the tag side against.
static bool run(uint64_t tag_key, uint64_t reader_key) {
    const uint32_t uid = 0x01020304, nt = 0x8A3F21C5;
    const uint8_t nr[4] = {0x11, 0x22, 0x33, 0x44};
    struct Crypto1State tag, rd;
    uint8_t enc[8], at[4], par[4];

    mfc_tag_auth_start(&tag, tag_key, uid, nt);
    crypto1_init(&rd, reader_key);
    crypto1_word(&rd, uid ^ nt, 0);
    for (int i = 0; i < 4; i++) enc[i] = crypto1_byte(&rd, nr[i], 0) ^ nr[i];
    uint32_t ar = prng_successor(nt, 64);
    for (int i = 0; i < 4; i++) enc[4 + i] = crypto1_byte(&rd, 0, 0) ^ (uint8_t)(ar >> (24 - 8 * i));

    if (!mfc_tag_auth_finish(&tag, nt, enc, at, par)) return false;
    uint32_t want = prng_successor(nt, 96);
    for (int i = 0; i < 4; i++) {
        uint8_t b = at[i] ^ crypto1_byte(&rd, 0, 0);
        if (b != (uint8_t)(want >> (24 - 8 * i))) return false;
        if (par[i] != (filter(rd.odd) ^ oddparity8(b))) return false;
    }
    // Both sides must now share the stream: an encrypted READ 30 04 decrypts.
    uint8_t cmd[2] = {0x30, 0x04}, e[2], d[2];
    for (int i = 0; i < 2; i++) e[i] = cmd[i] ^ crypto1_byte(&rd, 0, 0);
    mfc_tag_decrypt(&tag, e, 2, d);
    if (d[0] != 0x30 || d[1] != 0x04) return false;
    // Tag answers with an encrypted block; the reader must decrypt it and its parity.
    uint8_t blk[18], eb[18], ep[18];
    for (int i = 0; i < 18; i++) blk[i] = (uint8_t)(i * 37 + 5);
    mfc_tag_encrypt(&tag, blk, 18, eb, ep);
    for (int i = 0; i < 18; i++) {
        uint8_t b = eb[i] ^ crypto1_byte(&rd, 0, 0);
        if (b != blk[i] || ep[i] != (filter(rd.odd) ^ oddparity8(b))) return false;
    }
    // Nested AUTH to another sector: the reader decodes Nt as nested.c does.
    const uint64_t key2 = 0xA0A1A2A3A4A5ull;
    const uint32_t nt2 = 0x1234ABCD;
    uint8_t ent[4], enp[4];
    mfc_tag_nested_start(&tag, key2, uid, nt2, ent, enp);
    crypto1_init(&rd, key2);
    for (int i = 0; i < 4; i++) {
        uint8_t b = ent[i] ^ crypto1_byte(&rd, ent[i] ^ (uint8_t)(uid >> (24 - 8 * i)), 1);
        if (b != (uint8_t)(nt2 >> (24 - 8 * i)) || enp[i] != (filter(rd.odd) ^ oddparity8(b))) return false;
    }
    for (int i = 0; i < 4; i++) enc[i] = crypto1_byte(&rd, nr[i], 0) ^ nr[i];
    ar = prng_successor(nt2, 64);
    for (int i = 0; i < 4; i++) enc[4 + i] = crypto1_byte(&rd, 0, 0) ^ (uint8_t)(ar >> (24 - 8 * i));
    return mfc_tag_auth_finish(&tag, nt2, enc, at, par);
}

bool mfc_tag_selftest(void) {
    const uint64_t ff = 0xFFFFFFFFFFFFull, other = 0xA0A1A2A3A4A5ull;
    return run(ff, ff) && run(other, other) && !run(ff, other);   // wrong key must fail
}
