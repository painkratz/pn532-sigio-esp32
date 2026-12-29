// MIFARE Classic tag-side authentication (Crypto1), same conventions as
// Proxmark's mifaresim.c. Pure logic: no radio, so it can be self-tested.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "crypto1.h"

// Reader sent AUTH: load the sector key and mix in UID ^ Nt. Send Nt in clear.
void mfc_tag_auth_start(struct Crypto1State *cs, uint64_t key, uint32_t uid, uint32_t nt);

// Reader sent {Nr}{Ar} (8 bytes, parity ignored). Returns false if Ar is wrong
// (wrong key). Otherwise fills the encrypted At bytes and their parity bits.
bool mfc_tag_auth_finish(struct Crypto1State *cs, uint32_t nt, const uint8_t enc[8],
                         uint8_t at[4], uint8_t at_par[4]);

// Decrypt an encrypted reader command, advancing the cipher.
void mfc_tag_decrypt(struct Crypto1State *cs, const uint8_t *enc, int n, uint8_t *out);

// Encrypt a reply (data or CRC), with the parity bit for each byte.
void mfc_tag_encrypt(struct Crypto1State *cs, const uint8_t *plain, int n, uint8_t *out, uint8_t *par);

// Nested AUTH (reader is already logged in): restart the cipher with the new
// key and send Nt encrypted. Then use mfc_tag_auth_finish as usual.
void mfc_tag_nested_start(struct Crypto1State *cs, uint64_t key, uint32_t uid, uint32_t nt,
                          uint8_t out[4], uint8_t par[4]);

// Run the tag against a simulated reader. Returns true if every check passes.
bool mfc_tag_selftest(void);
