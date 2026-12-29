// EdgeHax ESP32-S3 N16R8 onboard LEDs: Orange (GPIO40), White (GPIO41),
// Green (GPIO42).  The led_set() interface in led.h is an 0xRRGGBB value;
// here R→Orange, G→Green, B→White, thresholded at 0x40.

#include "led.h"
#include "driver/gpio.h"

#define LED_ORANGE_GPIO  40
#define LED_WHITE_GPIO   41
#define LED_GREEN_GPIO   42

// Active-high per the EdgeHax silk/schematic.  If LEDs all glow at boot
// before anything is written, the board is common-anode: flip this to 0.
#define PIN_ON   1
#define PIN_OFF  0

void led_init(void) {
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << LED_ORANGE_GPIO) |
                        (1ULL << LED_WHITE_GPIO)  |
                        (1ULL << LED_GREEN_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
    led_set(LED_OFF);
}

void led_set(uint32_t rgb) {
    uint8_t r = (rgb >> 16) & 0xFF;   // → Orange
    uint8_t g = (rgb >> 8)  & 0xFF;   // → Green
    uint8_t b =  rgb        & 0xFF;   // → White
    gpio_set_level(LED_ORANGE_GPIO, (r >= 0x40) ? PIN_ON : PIN_OFF);
    gpio_set_level(LED_GREEN_GPIO,  (g >= 0x40) ? PIN_ON : PIN_OFF);
    gpio_set_level(LED_WHITE_GPIO,  (b >= 0x40) ? PIN_ON : PIN_OFF);
}
