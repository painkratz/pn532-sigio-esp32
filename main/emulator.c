// MIFARE Classic 1K emulator on a PN532 driven through its SIGIN/SIGOUT pins
// (approach from SecLabz/pn532-unleashed-lib, ported to the ESP32-S3).
// The PN532 only provides the analog front end: SIGOUT carries the reader's
// envelope, SIGIN switches the load. This file decodes reader frames, runs the
// tag side of Crypto1 (including encrypted parity) and bit-bangs the replies
// with CPU-cycle timing.
#include "emulator.h"
#include "miller.h"
#include "mfc_tag.h"
#include "led.h"
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_random.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "soc/gpio_reg.h"
#include "soc/soc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define CYC_PER_US     240u
#define WINDOW_US      200000u   // interrupts are off while listening
#define MAX_WINDOW_US  600000u   // hard cap, well under the 800 ms interrupt watchdog
#define SESSION_GAP_US 5000u     // silence that ends a reader session
#define MAX_BITS       200
#define LIST_MAX       96        // pauses in the longest frame we answer (SELECT)

// Reply timing in 240 MHz CPU cycles. ISO14443-3 frame delay is measured from
// the end of the reader's last pause to our first load-on edge.
#define SLOT_Q10   144992u                // 8/fc = 141.59 cycles, x1024
#define FDT1_CYC   21876u                 // 1236/fc, reader's last bit was 1
#define FDT0_CYC   20743u                 // 1172/fc, reader's last bit was 0
#define TUNE_CYC   ((uint32_t)-240)       // reply 1 us early: what readers accepted best
#define GRID_CYC   2265u                  // 128/fc: a late reply moves to the next bit slot
#define EOF_CYC    (21u * CYC_PER_US)     // > 4 half-bits of silence: frame is over

// Sector keys of the card: copy card_keys.example.h to card_keys.h (git-ignored).
// The same key serves as Key A and Key B.
#if __has_include("card_keys.h")
#include "card_keys.h"
#else
#warning "main/card_keys.h missing: using card_keys.example.h (all keys FFFFFFFFFFFF)"
#include "card_keys.example.h"
#endif

static uint8_t uid[4];
static uint8_t dump[64][16];
static uint32_t uid_be;
static uint8_t bcc;

// One entry per 8/fc slot (1 = load on); up to 16 data + 2 CRC bytes.
typedef struct { uint8_t st[(1 + 18 * 9 + 1) * 16]; int n; } wave_t;
typedef struct { uint32_t t[LIST_MAX]; int n; } edge_list_t;
static wave_t w_atqa, w_uid, w_sak, w_dyn;

// Tag state, kept across frames of one listening window.
enum { AUTH_IDLE, AUTH_WAIT_NRAR, AUTH_DONE };
static int auth_state, nt_next;
static struct Crypto1State cs;
static uint32_t auth_nt, nt_pool[8];
static uint8_t auth_cmd, auth_blk;

// Events are logged after the window: printing is impossible with interrupts off.
enum { EV_AUTH, EV_AUTH_BAD, EV_READ, EV_HALT, EV_OTHER };
typedef struct { uint8_t kind, cmd, blk; uint32_t nt; uint8_t b[8]; } event_t;
static event_t events[64];
static int nevents;

static void IRAM_ATTR log_event(int kind, uint8_t cmd, uint8_t blk, uint32_t nt, const uint8_t *b, int n) {
    if (nevents >= (int)(sizeof events / sizeof events[0])) return;
    event_t *e = &events[nevents++];
    e->kind = kind; e->cmd = cmd; e->blk = blk; e->nt = nt;
    memset(e->b, 0, sizeof e->b);
    if (b) memcpy(e->b, b, n);
}

static uint16_t IRAM_ATTR crc_a(const uint8_t *d, int n) {
    uint32_t c = 0x6363;
    for (int i = 0; i < n; i++) {
        uint8_t b = d[i] ^ (uint8_t)c;
        b ^= b << 4;
        c = (c >> 8) ^ ((uint32_t)b << 8) ^ ((uint32_t)b << 3) ^ (b >> 4);
    }
    return (uint16_t)c;
}

// Manchester on an 847 kHz subcarrier: bit 1 modulates the first half, bit 0
// the second; SOF is a 1, EOF is idle. par = parity per byte, or NULL for
// plain odd parity (encrypted replies bring their own).
static void IRAM_ATTR build_wave(wave_t *w, const uint8_t *bytes, const uint8_t *par, int nbytes) {
    int k = 0;
    #define PUT_BIT(b) for (int s = 0; s < 16; s++) \
        w->st[k++] = ((b) ? s < 8 : s >= 8) && !(s & 1)
    PUT_BIT(1);
    for (int i = 0; i < nbytes; i++) {
        int ones = 0;
        for (int j = 0; j < 8; j++) { int b = (bytes[i] >> j) & 1; ones += b; PUT_BIT(b); }
        PUT_BIT(par ? par[i] : !(ones & 1));
    }
    #undef PUT_BIT
    for (int s = 0; s < 16; s++) w->st[k++] = 0;
    w->n = k;
}

static void build_replies(void) {
    bcc = uid[0] ^ uid[1] ^ uid[2] ^ uid[3];
    uid_be = (uint32_t)uid[0] << 24 | (uint32_t)uid[1] << 16 | (uint32_t)uid[2] << 8 | uid[3];
    const uint8_t atqa[2] = {0x04, 0x00};                  // MIFARE Classic 1K, 4-byte UID
    const uint8_t anticoll[5] = {uid[0], uid[1], uid[2], uid[3], bcc};
    uint8_t sak[3] = {0x08};                              // MIFARE Classic 1K
    uint16_t c = crc_a(sak, 1);
    sak[1] = (uint8_t)c; sak[2] = (uint8_t)(c >> 8);
    build_wave(&w_atqa, atqa, NULL, 2);
    build_wave(&w_uid, anticoll, NULL, 5);
    build_wave(&w_sak, sak, NULL, 3);
}

// Send a prepared waveform starting at CPU cycle t0 (SIGIN high = load on).
static void IRAM_ATTR transmit(const wave_t *w, uint32_t t0, uint32_t txmask) {
    for (int k = 0; k < w->n; k++) {
        uint32_t target = t0 + (((uint32_t)k * SLOT_Q10) >> 10);
        while ((int32_t)(esp_cpu_get_cycle_count() - target) < 0) {}
        REG_WRITE(w->st[k] ? GPIO_OUT_W1TS_REG : GPIO_OUT_W1TC_REG, txmask);
    }
    REG_WRITE(GPIO_OUT_W1TC_REG, txmask);
}

// Decode one level's edges into on-air bits (data and parity interleaved).
static int IRAM_ATTR frame_bits(const edge_list_t *l, uint8_t *bits) {
    static uint32_t t_ns[LIST_MAX];
    if (l->n < 3 || l->n > LIST_MAX) return -1;
    for (int i = 0; i < l->n; i++) t_ns[i] = (l->t[i] - l->t[0]) * 25u / 6u;
    return miller_decode(t_ns, l->n, bits, MAX_BITS);
}

// Bytes of a frame, ignoring parity (encrypted frames carry encrypted parity).
static void IRAM_ATTR raw_bytes(const uint8_t *bits, int nbytes, uint8_t *b) {
    for (int k = 0; k < nbytes; k++) {
        b[k] = 0;
        for (int i = 0; i < 8; i++) b[k] |= bits[k * 9 + i] << i;
    }
}

// Plain (unencrypted) frames: REQA/WUPA, anticollision, select, first AUTH.
static const wave_t *IRAM_ATTR plain_reply(const uint8_t *bits, int nb) {
    if (nb == 7) {
        uint8_t cmd = 0;
        for (int i = 0; i < 7; i++) cmd |= bits[i] << i;
        return (cmd == 0x26 || cmd == 0x52) ? &w_atqa : NULL;
    }
    if (nb < 9 || nb % 9 || nb / 9 > 9) return NULL;
    uint8_t b[9];
    int nbytes = nb / 9;
    for (int k = 0; k < nbytes; k++) {
        int ones = bits[k * 9 + 8];
        b[k] = 0;
        for (int i = 0; i < 8; i++) { b[k] |= bits[k * 9 + i] << i; ones += bits[k * 9 + i]; }
        if (!(ones & 1)) return NULL;                     // odd parity broken
    }
    if (nbytes == 2 && b[0] == 0x93 && b[1] == 0x20) return &w_uid;
    if (nbytes == 9 && b[0] == 0x93 && b[1] == 0x70 && !memcmp(b + 2, uid, 4) && b[6] == bcc &&
        crc_a(b, 7) == (b[7] | (b[8] << 8))) return &w_sak;
    if (nbytes == 4 && (b[0] == 0x60 || b[0] == 0x61) && b[1] < 64 &&
        crc_a(b, 2) == (b[2] | (b[3] << 8))) {
        auth_nt = nt_pool[nt_next++ & 7];
        auth_cmd = b[0]; auth_blk = b[1];
        mfc_tag_auth_start(&cs, sector_key(b[1] / 4), uid_be, auth_nt);
        const uint8_t ntb[4] = {auth_nt >> 24, auth_nt >> 16, auth_nt >> 8, auth_nt};
        build_wave(&w_dyn, ntb, NULL, 4);
        auth_state = AUTH_WAIT_NRAR;
        return &w_dyn;
    }
    return NULL;
}

// MIFARE Classic tag state machine on top of the plain replies.
static const wave_t *IRAM_ATTR handle_frame(const uint8_t *bits, int nb) {
    if (auth_state == AUTH_WAIT_NRAR && nb == 72) {          // {Nr}{Ar}
        uint8_t enc[8], at[4], par[4];
        raw_bytes(bits, 8, enc);
        auth_state = AUTH_IDLE;
        if (!mfc_tag_auth_finish(&cs, auth_nt, enc, at, par)) {
            log_event(EV_AUTH_BAD, auth_cmd, auth_blk, auth_nt, enc, 8);
            return NULL;
        }
        log_event(EV_AUTH, auth_cmd, auth_blk, 0, NULL, 0);
        build_wave(&w_dyn, at, par, 4);
        auth_state = AUTH_DONE;
        return &w_dyn;
    }
    if (auth_state == AUTH_DONE && nb == 36) {               // encrypted 4-byte command
        uint8_t enc[4], d[4];
        raw_bytes(bits, 4, enc);
        mfc_tag_decrypt(&cs, enc, 4, d);
        bool crc_ok = crc_a(d, 2) == (d[2] | d[3] << 8);
        if (crc_ok && d[0] == 0x30 && d[1] < 64) {           // READ
            uint8_t plain[18], out[18], par[18];
            memcpy(plain, dump[d[1]], 16);
            uint16_t c = crc_a(plain, 16);
            plain[16] = (uint8_t)c; plain[17] = (uint8_t)(c >> 8);
            mfc_tag_encrypt(&cs, plain, 18, out, par);
            build_wave(&w_dyn, out, par, 18);
            log_event(EV_READ, d[0], d[1], 0, NULL, 0);
            return &w_dyn;
        }
        if (crc_ok && (d[0] == 0x60 || d[0] == 0x61) && d[1] < 64) {   // nested AUTH
            uint8_t out[4], par[4];
            auth_nt = nt_pool[nt_next++ & 7];
            auth_cmd = d[0]; auth_blk = d[1];
            mfc_tag_nested_start(&cs, sector_key(d[1] / 4), uid_be, auth_nt, out, par);
            build_wave(&w_dyn, out, par, 4);
            auth_state = AUTH_WAIT_NRAR;
            return &w_dyn;
        }
        log_event(crc_ok && d[0] == 0x50 ? EV_HALT : EV_OTHER, d[0], d[1], 0, d, 4);
        auth_state = AUTH_IDLE;          // HALT, or an unsupported command such as WRITE
        return NULL;
    }
    auth_state = AUTH_IDLE;
    return plain_reply(bits, nb);
}

// Listen on SIGOUT and answer through SIGIN for one window. Returns the number
// of reader frames decoded; *edges gets the raw edge count (noise indicator).
// shortcut: polls GPIO0-31 only, use GPIO_IN1_REG/GPIO_OUT1 for higher pins
static int IRAM_ATTR listen_window(int rx, int tx, int *edges) {
    static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    static edge_list_t lists[2];     // one level marks pause starts, the other pause ends
    static uint8_t bits[MAX_BITS];
    const uint32_t txmask = 1u << tx;
    int n = 0, frames = 0;
    uint32_t last_edge = 0;
    bool in_frame = false;
    lists[0].n = lists[1].n = 0;
    nevents = 0;
    auth_state = AUTH_IDLE;
    for (int i = 0; i < 8; i++) nt_pool[i] = esp_random();
    portENTER_CRITICAL(&mux);
    uint32_t last = (REG_READ(GPIO_IN_REG) >> rx) & 1;
    uint32_t start = esp_cpu_get_cycle_count(), now;
    do {
        uint32_t lvl = (REG_READ(GPIO_IN_REG) >> rx) & 1;
        now = esp_cpu_get_cycle_count();
        if (lvl != last) {
            edge_list_t *l = &lists[lvl];
            if (l->n < LIST_MAX) l->t[l->n] = now;
            l->n++;
            n++;
            last_edge = now;
            in_frame = true;
            last = lvl;
        } else if (in_frame && now - last_edge > EOF_CYC) {
            // The frame's last edge ends the reader's last pause: the frame delay starts there.
            int nb = frame_bits(&lists[1], bits);            // pause = low on SIGOUT
            if (nb <= 0) nb = frame_bits(&lists[0], bits);
            const wave_t *w = nb > 0 ? handle_frame(bits, nb) : NULL;
            if (nb > 0) frames++;
            if (w) {
                uint32_t t0 = last_edge + (bits[nb - 1] ? FDT1_CYC : FDT0_CYC) + TUNE_CYC;
                // Too slow for this slot: take the next legal one (readers accept it).
                for (int late = 0; (int32_t)(t0 - esp_cpu_get_cycle_count()) < (int32_t)(2 * CYC_PER_US)
                                   && late < 1000; late++)
                    t0 += GRID_CYC;
                transmit(w, t0, txmask);
                last = (REG_READ(GPIO_IN_REG) >> rx) & 1;
            }
            lists[0].n = lists[1].n = 0;
            in_frame = false;
        }
    // Never cut a reader session: keep going while it is still talking.
    } while (now - start < WINDOW_US * CYC_PER_US ||
             (now - last_edge < SESSION_GAP_US * CYC_PER_US && now - start < MAX_WINDOW_US * CYC_PER_US));
    portEXIT_CRITICAL(&mux);
    *edges = n;
    return frames;
}

static void print_event(const event_t *e) {
    char key = e->cmd == 0x60 ? 'A' : 'B';
    switch (e->kind) {
    case EV_AUTH:
        printf("auth key %c sector %d ok\n", key, e->blk / 4);
        break;
    case EV_AUTH_BAD:      // the reader uses a key we do not know: enough to recover it
        printf("auth key %c sector %d FAILED (unknown key), mfkey32: uid %08lX nt %08lX "
               "nr %02X%02X%02X%02X ar %02X%02X%02X%02X\n", key, e->blk / 4,
               (unsigned long)uid_be, (unsigned long)e->nt, e->b[0], e->b[1], e->b[2], e->b[3],
               e->b[4], e->b[5], e->b[6], e->b[7]);
        break;
    case EV_READ:
        printf("read block %d\n", e->blk);
        break;
    case EV_HALT:
        printf("halt\n");
        break;
    case EV_OTHER:
        printf("unsupported command %02X %02X%s\n", e->b[0], e->b[1], e->b[0] == 0xA0 ? " (WRITE)" : "");
        break;
    }
}

// Read the card through the PN532 and keep it in flash; without a card, use
// the saved copy. Returns false if neither is available.
static bool load_card(pn532_t *dev) {
    nvs_handle_t h;
    if (nvs_flash_init() != ESP_OK) { nvs_flash_erase(); nvs_flash_init(); }
    size_t lu = sizeof uid, ld = sizeof dump;
    bool have = nvs_open("card", NVS_READONLY, &h) == ESP_OK &&
                nvs_get_blob(h, "uid", uid, &lu) == ESP_OK && nvs_get_blob(h, "dump", dump, &ld) == ESP_OK;
    if (have) nvs_close(h);

    int window_s = have ? 9 : 120;
    printf("Hold the card on the antenna to read it (%d s)%s\n", window_s,
           have ? ", or wait to use the saved copy" : "");
    led_set(LED_CARD_WAIT);
    if (!pn532_set_passive_retries(0x10)) printf("PN532 retry setting failed\n");
    uint8_t u[10], ul = 0;
    bool seen = false;
    TickType_t t0 = xTaskGetTickCount();
    while (!seen && xTaskGetTickCount() - t0 < pdMS_TO_TICKS(window_s * 1000)) {
        seen = pn532_read_passive_target(dev, u, &ul) && ul == 4 && u[0] != 0x08;   // 08..: a phone
        if (!seen) vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (seen) {
        static uint8_t d[64][16];
        int ok = 0;
        memset(d, 0, sizeof d);
        for (int s = 0; s < 16; s++) {
            uint8_t key[6], tu[10], tl = 0;
            for (int i = 0; i < 6; i++) key[i] = (uint8_t)(sector_key(s) >> (40 - 8 * i));
            if (!pn532_read_passive_target(dev, tu, &tl)) continue;
            if (!pn532_mifare_auth(dev, s * 4 + 3, MIFARE_CMD_AUTH_A, key, tu)) continue;
            for (int b = 0; b < 4; b++) ok += pn532_mifare_read_block(dev, s * 4 + b, d[s * 4 + b]);
        }
        printf("Card %02X%02X%02X%02X: %d/64 blocks read\n", u[0], u[1], u[2], u[3], ok);
        if (ok == 64) {
            memcpy(uid, u, sizeof uid);
            memcpy(dump, d, sizeof dump);
            bool saved = nvs_open("card", NVS_READWRITE, &h) == ESP_OK;
            if (saved) {
                saved = nvs_set_blob(h, "uid", uid, sizeof uid) == ESP_OK &&
                        nvs_set_blob(h, "dump", dump, sizeof dump) == ESP_OK && nvs_commit(h) == ESP_OK;
                nvs_close(h);
            }
            printf("Saved to flash: %s. Remove the card.\n", saved ? "yes" : "FAILED");
            led_set(LED_CARD_OK);
            vTaskDelay(pdMS_TO_TICKS(4000));
            return true;
        }
        printf("Incomplete read, not saved\n");
    }
    printf("Saved copy: %s\n", have ? "loaded" : "none");
    return have;
}

void emulator_run(pn532_t *dev, int sigout, int sigin) {
    // SAM first, before the SIGIN/SIGOUT GPIOs are touched; the PN532 sometimes
    // drops it, so reset and retry.
    bool sam = false;
    for (int attempt = 0; attempt < 3 && !sam; attempt++) {
        sam = pn532_sam_config(dev);
        if (!sam) {
            uint8_t v[4];
            pn532_deinit(dev);
            vTaskDelay(pdMS_TO_TICKS(200));
            pn532_init(dev);
            pn532_get_firmware_version(dev, v);
        }
    }
    if (!sam) { printf("PN532 rejects SAM configuration: check the SPI wiring\n"); led_set(LED_ERROR); return; }
    if (!load_card(dev)) { printf("No card data: reset and hold the card on the antenna\n"); led_set(LED_ERROR); return; }

    gpio_config_t in = { .pin_bit_mask = 1ULL << sigout, .mode = GPIO_MODE_INPUT };
    gpio_config(&in);
    gpio_set_level(sigin, 0);                      // no load before the PN532 listens
    gpio_config_t out = { .pin_bit_mask = 1ULL << sigin, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&out);
    gpio_set_level(sigin, 0);
    build_replies();

    if (!mfc_tag_selftest()) { printf("Crypto1 self-test FAILED\n"); led_set(LED_ERROR); return; }
    if (!pn532_sigout_setup()) {
        printf("PN532 SIGOUT setup failed, restarting\n");
        led_set(LED_ERROR);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    // Force SIGOUT low/high to check the wire without a reader.
    bool wired = true;
    for (int i = 0; i < 4; i++) {
        pn532_sigout_select(i & 1 ? 0x02 : 0x01);
        esp_rom_delay_us(100);
        wired &= gpio_get_level(sigout) == (i & 1);
    }
    if (!wired) printf("WARNING: SIGOUT (GPIO%d) does not follow the PN532: check the wire\n", sigout);
    if (!pn532_sigout_arm()) { printf("PN532 receive arm failed\n"); led_set(LED_ERROR); return; }

    printf("Emulating card %02X%02X%02X%02X\n", uid[0], uid[1], uid[2], uid[3]);
    led_set(LED_LISTEN);
    while (1) {
        int edges;
        int frames = listen_window(sigout, sigin, &edges);
        for (int i = 0; i < nevents; i++) print_event(&events[i]);
        // Placement feedback: green = reader frames decode, orange = only noise.
        led_set(frames ? LED_FRAMES : edges ? LED_NOISE : LED_LISTEN);
        vTaskDelay(1);      // let the idle task feed the watchdog
    }
}
