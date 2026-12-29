// MIFARE Classic 1K emulator through the PN532's SIGIN/SIGOUT pins. Reads the
// card (or loads the copy saved in flash), then answers readers forever.
#pragma once
#include "pn532.h"

void emulator_run(pn532_t *dev, int sigout_gpio, int sigin_gpio);
