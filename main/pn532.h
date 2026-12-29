#pragma once
#include <stdint.h>
#include <stdbool.h>

// PN532 commands
#define PN532_CMD_GETFIRMWAREVERSION  0x02
#define PN532_CMD_SAMCONFIGURATION    0x14
#define PN532_CMD_INLISTPASSIVETARGET 0x4A
#define PN532_CMD_INDATAEXCHANGE      0x40
#define PN532_CMD_READREGISTER        0x06
#define PN532_CMD_WRITEREGISTER       0x08
#define PN532_CMD_RFCONFIGURATION     0x32

// MIFARE commands
#define MIFARE_CMD_AUTH_A    0x60
#define MIFARE_CMD_READ      0x30

typedef struct { int unused; } pn532_t;

bool pn532_init(pn532_t *dev);
void pn532_deinit(pn532_t *dev);
bool pn532_get_firmware_version(pn532_t *dev, uint8_t version[4]);
bool pn532_sam_config(pn532_t *dev);
bool pn532_set_passive_retries(uint8_t n);   // finite card polling
int  pn532_read_passive_target(pn532_t *dev, uint8_t *uid, uint8_t *uid_len);
bool pn532_mifare_auth(pn532_t *dev, uint8_t block, uint8_t key_type, const uint8_t key[6], const uint8_t uid[4]);
bool pn532_mifare_read_block(pn532_t *dev, uint8_t block, uint8_t data[16]);

// SIGIN/SIGOUT front end: setup, force SIGOUT (1 = low, 2 = high; wire test), arm.
bool pn532_sigout_setup(void);
bool pn532_sigout_select(uint8_t source);
bool pn532_sigout_arm(void);
