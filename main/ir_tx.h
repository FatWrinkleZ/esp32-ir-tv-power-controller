#pragma once
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    IR_PROTO_SAMSUNG32,  // 38 kHz, 4.5 ms header, 32 bits (Samsung)
    IR_PROTO_NEC,        // 38 kHz, 9 ms header, 32 bits (LG and many others)
    IR_PROTO_SONY12,     // 40 kHz, Sony SIRC 12-bit
} ir_proto_t;

/** Set up an RMT TX channel (33% duty carrier) on the given GPIO. */
esp_err_t ir_tx_init(int gpio_num);

/**
 * Send a code (as listed by LIRC/IRremote, e.g. Samsung 0xE0E040BF, Sony 0xA90),
 * MSB first, as `frames` full frames. Blocks until done. Thread-safe.
 */
esp_err_t ir_tx_send(ir_proto_t proto, uint32_t code, int frames);

#ifdef __cplusplus
}
#endif
