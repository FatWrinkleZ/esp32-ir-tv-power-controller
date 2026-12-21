#pragma once
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Set up an RMT TX channel with a 38 kHz / 33% carrier on the given GPIO. */
esp_err_t ir_samsung_init(int gpio_num);

/**
 * Send a Samsung32 code (as listed by LIRC/IRremote, e.g. 0xE0E040BF),
 * MSB first, as `frames` full frames ~46 ms apart. Blocks until done.
 */
esp_err_t ir_samsung_send(uint32_t code, int frames);

#ifdef __cplusplus
}
#endif
