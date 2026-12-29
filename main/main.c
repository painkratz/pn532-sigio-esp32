// S3-DASH: MIFARE Classic 1K emulator on an ESP32-S3 + PN532.
// Wiring: PN532 in SPI mode (pins in pn532.c), SINOUT -> SIGOUT_GPIO, SIGIN -> SIGIN_GPIO.
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pn532.h"
#include "emulator.h"
#include "led.h"

#define SIGOUT_GPIO 4
#define SIGIN_GPIO  5

void app_main(void) {
    led_init();
    pn532_t dev;
    uint8_t v[4];
    bool found = false;
    for (int attempt = 0; attempt < 5 && !found; attempt++) {
        found = pn532_init(&dev) && pn532_get_firmware_version(&dev, v);
        if (!found) { pn532_deinit(&dev); vTaskDelay(pdMS_TO_TICKS(300)); }
    }
    if (!found) {
        printf("PN532 not found: check SPI wiring and the SET0=L / SET1=H mode switches\n");
        led_set(LED_ERROR);
        return;
    }
    printf("PN532 firmware %d.%d\n", v[1], v[2]);
    emulator_run(&dev, SIGOUT_GPIO, SIGIN_GPIO);
}
