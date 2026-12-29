#pragma once
#include <stdint.h>
// EdgeHax ESP32-S3 onboard LEDs, as 0xRRGGBB: R = orange, G = green, B = white.
// Temporary status display until the screen is added.
#define LED_OFF        0x000000
#define LED_CARD_WAIT  0xFF0000   // orange: waiting for the card at boot
#define LED_CARD_OK    0x00FF00   // green: card read and saved
#define LED_LISTEN     0x0000FF   // white: emulating, no reader heard
#define LED_FRAMES     0x00FF00   // green: reader frames decoding
#define LED_NOISE      0xFF0000   // orange: field heard but only noise (move the board)
#define LED_ERROR      0xFFFFFF   // all on: setup failed, see serial log
void led_init(void);
void led_set(uint32_t rgb);
