#include "pn532.h"
#include "esp_log.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "PN532";

#define PN532_READY     0x01
#define PIN_RST         7   // RSTPDN, open-drain reset
// SPI pins. PN532 mode switches for SPI: SET0 = L, SET1 = H.
#define PIN_SCK   12
#define PIN_MOSI  11
#define PIN_MISO  13
#define PIN_CS    10

// PN532 SPI framing bytes (LSB-first on the wire; the driver reverses bytes for us).
#define SPI_STATREAD  0x02
#define SPI_DATAWRITE 0x01
#define SPI_DATAREAD  0x03

static spi_device_handle_t spi_dev = NULL;

// Open-drain reset: drive LOW to assert, release (input+pullup) to let it float high.
// Matches the sequence that worked on the previous NFC module.
static void pn532_hw_reset(void) {
    gpio_config_t low = {
        .pin_bit_mask = (1ULL << PIN_RST),
        .mode = GPIO_MODE_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&low);
    gpio_set_level(PIN_RST, 0);        // assert reset
    vTaskDelay(pdMS_TO_TICKS(400));
    // release: switch to input with pullup so it floats high gently
    gpio_config_t rel = {
        .pin_bit_mask = (1ULL << PIN_RST),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&rel);
    vTaskDelay(pdMS_TO_TICKS(500));   // PN532 SPI mode needs longer settle than I²C
}

bool pn532_init(pn532_t *dev) {
    pn532_hw_reset();

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_MOSI,
        .miso_io_num = PIN_MISO,
        .sclk_io_num = PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 128,
    };
    esp_err_t ret = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(ret)); return false; }

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = 1 * 1000 * 1000,   // 1 MHz, well below PN532's 5 MHz max
        .mode = 0,                           // CPOL=0, CPHA=0
        .spics_io_num = -1,                  // manual CS: PN532 wakes on NSS low, needs 2ms dwell
        .queue_size = 1,
        .flags = 0,                          // MSB-first; we bit-reverse bytes in software
    };
    ret = spi_bus_add_device(SPI2_HOST, &devcfg, &spi_dev);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "SPI add device failed: %s", esp_err_to_name(ret)); return false; }

    gpio_config_t cs_cfg = { .pin_bit_mask = (1ULL << PIN_CS), .mode = GPIO_MODE_OUTPUT };
    gpio_config(&cs_cfg);
    gpio_set_level(PIN_CS, 1);               // idle high
    vTaskDelay(pdMS_TO_TICKS(50));
    // Wake pulse: PN532 wakes while NSS is low; hold ≥2ms per NXP UM.
    gpio_set_level(PIN_CS, 0);
    vTaskDelay(pdMS_TO_TICKS(5));
    gpio_set_level(PIN_CS, 1);
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_LOGI(TAG, "SPI initialized (SCK=%d MOSI=%d MISO=%d CS=%d, manual CS + wake)", PIN_SCK, PIN_MOSI, PIN_MISO, PIN_CS);
    return true;
}

void pn532_deinit(pn532_t *dev) {
    if (spi_dev) { spi_bus_remove_device(spi_dev); spi_dev = NULL; }
    spi_bus_free(SPI2_HOST);
}

// The PN532 SPI interface is LSB-first; the ESP32 sends MSB-first.
static uint8_t rev8(uint8_t b) {
    b = ((b & 0xF0) >> 4) | ((b & 0x0F) << 4);
    b = ((b & 0xCC) >> 2) | ((b & 0x33) << 2);
    b = ((b & 0xAA) >> 1) | ((b & 0x55) << 1);
    return b;
}

// Write one framing byte then read N data bytes in a single CS-low transaction.
static bool spi_cmd_read(uint8_t cmd, uint8_t *rx, int n) {
    uint8_t tx[1 + 64], rxbuf[1 + 64] = {0};
    if (n > 64) n = 64;
    tx[0] = rev8(cmd);
    for (int i = 0; i < n; i++) tx[1 + i] = 0;
    spi_transaction_t t = {
        .length = (1 + n) * 8,
        .tx_buffer = tx,
        .rx_buffer = rxbuf,
    };
    gpio_set_level(PIN_CS, 0);
    esp_rom_delay_us(2);
    esp_err_t r = spi_device_polling_transmit(spi_dev, &t);
    esp_rom_delay_us(2);
    gpio_set_level(PIN_CS, 1);
    if (r != ESP_OK) return false;
    for (int i = 0; i < n; i++) rx[i] = rev8(rxbuf[1 + i]);
    return true;
}

// Write one framing byte followed by TX bytes, ignoring MISO.
static bool spi_cmd_write(uint8_t cmd, const uint8_t *tx, int n) {
    uint8_t buf[1 + 64];
    if (n > 64) n = 64;
    buf[0] = rev8(cmd);
    for (int i = 0; i < n; i++) buf[1 + i] = rev8(tx[i]);
    spi_transaction_t t = {
        .length = (1 + n) * 8,
        .tx_buffer = buf,
    };
    gpio_set_level(PIN_CS, 0);
    esp_rom_delay_us(2);
    esp_err_t r = spi_device_polling_transmit(spi_dev, &t);
    esp_rom_delay_us(2);
    gpio_set_level(PIN_CS, 1);
    return r == ESP_OK;
}

static bool pn532_wait_ready(int timeout_ms) {
    uint8_t s = 0xAA;
    // These log lines on the first polls also pace the PN532 at boot: without
    // them it is not detected (bisected 2026-12-30). Keep them.
    static int diag_count = 0;
    for (int i = 0; i < timeout_ms; i += 10) {
        bool ok = spi_cmd_read(SPI_STATREAD, &s, 1);
        if (diag_count < 3 && (i == 0 || i == 100)) {
            ESP_LOGW(TAG, "wait_ready poll i=%d ok=%d status=0x%02X", i, ok, s);
            diag_count++;
        }
        if (ok && (s & 0x01)) return true;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

// Find subsequence 00 FF (frame start code) in buf; returns index of 0xFF, or -1
static int find_startcode(const uint8_t *buf, int n) {
    for (int i = 1; i < n; i++) {
        if (buf[i] == 0xFF && buf[i - 1] == 0x00) return i;
    }
    return -1;
}

bool pn532_send_command(const uint8_t *cmd, uint8_t cmd_len) {
    uint8_t frame[64];
    uint8_t len = cmd_len + 1;
    uint8_t lcs = (~len + 1) & 0xFF;
    int idx = 0;
    frame[idx++] = 0x00;
    frame[idx++] = 0x00;
    frame[idx++] = 0xFF;
    frame[idx++] = len;
    frame[idx++] = lcs;
    frame[idx++] = 0xD4;
    uint8_t dcs = 0xD4;
    for (int i = 0; i < cmd_len; i++) { frame[idx++] = cmd[i]; dcs += cmd[i]; }
    frame[idx++] = (~dcs + 1) & 0xFF;
    frame[idx++] = 0x00;

    if (!spi_cmd_write(SPI_DATAWRITE, frame, idx)) {
        ESP_LOGE(TAG, "SPI transmit failed");
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(1));

    if (!pn532_wait_ready(1000)) return false;
    // ACK is 00 00 FF 00 FF 00; read with margin and scan
    uint8_t ack[10];
    if (!spi_cmd_read(SPI_DATAREAD, ack, sizeof(ack))) return false;
    int sc = find_startcode(ack, sizeof(ack));
    if (sc < 0 || sc + 3 >= (int)sizeof(ack) ||
        ack[sc + 1] != 0x00 || ack[sc + 2] != 0xFF || ack[sc + 3] != 0x00) {
        ESP_LOGE(TAG, "Bad ACK: %02X %02X %02X %02X %02X %02X",
                 ack[0], ack[1], ack[2], ack[3], ack[4], ack[5]);
        return false;
    }
    return true;
}

int pn532_read_response(uint8_t *resp, int resp_max, int timeout_ms) {
    if (!pn532_wait_ready(timeout_ms)) return -1;
    uint8_t buf[64];
    if (!spi_cmd_read(SPI_DATAREAD, buf, sizeof(buf))) return -1;

    int sc = find_startcode(buf, sizeof(buf));
    if (sc < 0) { ESP_LOGE(TAG, "No start code in response"); return -1; }
    // After 0xFF at sc: len, lcs, tfi, payload..., dcs, postamble
    if (sc + 3 >= (int)sizeof(buf)) return -1;
    uint8_t data_len = buf[sc + 1];
    uint8_t lcs = buf[sc + 2];
    if (((data_len + lcs) & 0xFF) != 0) { ESP_LOGE(TAG, "Bad LCS"); return -1; }
    uint8_t tfi = buf[sc + 3];
    if (tfi != 0xD5) { ESP_LOGE(TAG, "Bad TFI: %02X", tfi); return -1; }

    int payload_len = data_len - 1;
    int payload_start = sc + 4;
    if (payload_start + payload_len > (int)sizeof(buf)) payload_len = sizeof(buf) - payload_start;
    if (payload_len > resp_max) payload_len = resp_max;
    memcpy(resp, buf + payload_start, payload_len);
    return payload_len;
}

bool pn532_get_firmware_version(pn532_t *dev, uint8_t version[4]) {
    uint8_t cmd[] = { PN532_CMD_GETFIRMWAREVERSION };
    if (!pn532_send_command(cmd, 1)) return false;
    uint8_t resp[5];
    int len = pn532_read_response(resp, 5, 1000);
    if (len < 4 || resp[0] != 0x03) return false;
    memcpy(version, resp + 1, 4);
    return true;
}

bool pn532_sam_config(pn532_t *dev) {
    uint8_t cmd[] = { PN532_CMD_SAMCONFIGURATION, 0x01, 0x14, 0x01 };
    if (!pn532_send_command(cmd, 4)) return false;
    uint8_t resp[1];
    return pn532_read_response(resp, 1, 1000) >= 0;
}

// Default MxRtyPassiveActivation is 0xFF: InListPassiveTarget polls forever
// with no card, and the still-running poll leaves SIGOUT deaf afterwards.
bool pn532_set_passive_retries(uint8_t n) {
    uint8_t cmd[] = { PN532_CMD_RFCONFIGURATION, 0x05, 0xFF, 0x01, n };
    if (!pn532_send_command(cmd, 5)) return false;
    uint8_t resp[1];
    return pn532_read_response(resp, 1, 1000) >= 1 && resp[0] == 0x33;
}

int pn532_read_passive_target(pn532_t *dev, uint8_t *uid, uint8_t *uid_len) {
    uint8_t cmd[] = { PN532_CMD_INLISTPASSIVETARGET, 0x01, 0x00 };
    if (!pn532_send_command(cmd, 3)) return 0;
    uint8_t resp[20];
    int len = pn532_read_response(resp, 20, 2000);
    if (len < 1 || resp[0] != 0x4B || resp[1] < 1) return 0;
    *uid_len = resp[6];
    if (*uid_len > 10) *uid_len = 10;
    memcpy(uid, resp + 7, *uid_len);
    return 1;
}

bool pn532_mifare_auth(pn532_t *dev, uint8_t block, uint8_t key_type,
                       const uint8_t key[6], const uint8_t uid[4]) {
    uint8_t cmd[14];
    cmd[0] = PN532_CMD_INDATAEXCHANGE;
    cmd[1] = 0x01;
    cmd[2] = key_type;
    cmd[3] = block;
    memcpy(cmd + 4, key, 6);
    memcpy(cmd + 10, uid, 4);
    if (!pn532_send_command(cmd, 14)) return false;
    uint8_t resp[2];
    int len = pn532_read_response(resp, 2, 1000);
    if (len < 1) return false;
    return (resp[0] == 0x41 && (len < 2 || resp[1] == 0x00));
}

bool pn532_mifare_read_block(pn532_t *dev, uint8_t block, uint8_t data[16]) {
    uint8_t cmd[] = { PN532_CMD_INDATAEXCHANGE, 0x01, MIFARE_CMD_READ, block };
    if (!pn532_send_command(cmd, 4)) return false;
    uint8_t resp[18];
    int len = pn532_read_response(resp, 18, 1000);
    if (len < 17 || resp[0] != 0x41 || resp[1] != 0x00) return false;
    memcpy(data, resp + 2, 16);
    return true;
}

// --- Register access ---

static bool pn532_read_register(uint16_t addr, uint8_t *val) {
    uint8_t cmd[3] = { PN532_CMD_READREGISTER, addr >> 8, addr & 0xFF };
    if (!pn532_send_command(cmd, 3)) return false;
    uint8_t resp[2];
    int len = pn532_read_response(resp, 2, 1000);
    if (len < 2 || resp[0] != 0x07) return false;  // 0x06+1
    *val = resp[1];
    return true;
}

static bool pn532_write_register(uint16_t addr, uint8_t val) {
    uint8_t cmd[4] = { PN532_CMD_WRITEREGISTER, addr >> 8, addr & 0xFF, val };
    if (!pn532_send_command(cmd, 4)) return false;
    uint8_t resp[1];
    return pn532_read_response(resp, 1, 1000) >= 0;  // echoes 0x09
}

#define CIU_TXMODE     0x6302  // bit7 TxCRCEn
#define CIU_RXMODE     0x6303  // bit7 RxCRCEn
#define CIU_MANUALRCV  0x630D  // bit4 (0x10) ParityDisable
#define CIU_CONTROL    0x633C  // bits0-2 RxLastBits
#define CIU_BITFRAMING 0x633D  // bits0-2 TxLastBits

static bool reg_rmw(uint16_t addr, uint8_t mask, uint8_t val) {
    uint8_t cur;
    if (!pn532_read_register(addr, &cur)) return false;
    return pn532_write_register(addr, (cur & ~mask) | (val & mask));
}

// --- SIGOUT routing (register sequence from SecLabz/pn532-unleashed-lib) ---

#define PN532_SWITCH_RNG 0x6106  // bit4 SVDD on, bit5 overload, bit6 hide SIGIN
#define PN532_NFC_WI     0x610E
#define CIU_MODE_REG     0x6301
#define CIU_TXCONTROL    0x6304
#define CIU_TXAUTO       0x6305
#define CIU_TXSEL        0x6306  // bits0-3 SigOutSel, bits4-5 DriverSel
#define CIU_SICCLKEN     0x6330
#define CIU_COMMAND_REG  0x6331

bool pn532_sigout_select(uint8_t source) {
    return reg_rmw(CIU_TXSEL, 0x3F, source & 0x0F);
}

// Passive card front end, own field off. SVDD powers the SIGOUT pad.
// SIGIN stays masked because nothing is wired to it yet.
bool pn532_sigout_setup(void) {
    static const struct { uint16_t reg; uint8_t mask, val; } steps[] = {
        {CIU_TXAUTO, 0xEB, 0x00}, {CIU_TXCONTROL, 0x3B, 0x00}, {PN532_NFC_WI, 0x03, 0x00},
        {CIU_TXMODE, 0x0C, 0x00}, {CIU_MODE_REG, 0x3C, 0x1C}, {CIU_MANUALRCV, 0x20, 0x00},
        {CIU_SICCLKEN, 0x80, 0x00}, {CIU_COMMAND_REG, 0x30, 0x00}, {PN532_SWITCH_RNG, 0x50, 0x50},
    };
    for (int i = 0; i < (int)(sizeof(steps) / sizeof(steps[0])); i++)
        if (!reg_rmw(steps[i].reg, steps[i].mask, steps[i].val)) {
            printf("SIGOUT setup: register 0x%04X step %d failed\n", steps[i].reg, i);
            return false;
        }
    uint8_t sw;
    if (!pn532_read_register(PN532_SWITCH_RNG, &sw)) return false;
    printf("SVDD switch reg=0x%02X%s\n", sw, (sw & 0x20) ? " OVERLOAD (short on SVDD/SINOUT?)" : "");
    return (sw & 0x10) && !(sw & 0x20);
}

#define CIU_GSNOFF       0x6313  // load conductance while modulating

// Start receiving. With tx, SIGIN drives load modulation (high = load on).
bool pn532_sigout_arm(void) {
    const bool tx = true;
    uint8_t sel;
    if (tx && (!pn532_write_register(CIU_GSNOFF, 0x08) ||
               !reg_rmw(PN532_SWITCH_RNG, 0x50, 0x10))) return false;
    if (!reg_rmw(CIU_TXSEL, 0x3F, tx ? 0x2F : 0x0F) ||
        !pn532_read_register(CIU_TXSEL, &sel)) return false;
    printf("TxSel=0x%02X (want %s)\n", sel, tx ? "2F" : "0F");
    return (sel & 0x3F) == (tx ? 0x2F : 0x0F) && pn532_write_register(CIU_COMMAND_REG, 0x08);
}
