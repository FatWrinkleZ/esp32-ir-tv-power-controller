/*
 * Samsung32 IR transmitter using the RMT peripheral (new driver API, driver/rmt_tx.h).
 *
 * Encoder adapted from ESP-IDF examples/peripherals/rmt/ir_nec_transceiver
 * (ir_nec_encoder.c, Apache-2.0, Espressif Systems). Changes: Samsung header
 * timing (4500/4500 us), 32 data bits sent MSB first, and a stop mark followed
 * by the inter-frame gap so back-to-back frames are spaced by the hardware.
 *
 * Frame: [4500 mark][4500 space] 32 x ([560 mark][560 | 1690 space]) [560 mark] [gap]
 */
#include <stdlib.h>
#include "driver/rmt_tx.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "ir_samsung.h"

static const char *TAG = "ir_samsung";

#define IR_RESOLUTION_HZ   1000000   // 1 tick = 1 us
#define IR_CARRIER_HZ      38000
#define IR_CARRIER_DUTY    0.33f
#define IR_HDR_MARK_US     4500
#define IR_HDR_SPACE_US    4500
#define IR_BIT_MARK_US     560
#define IR_ZERO_SPACE_US   560
#define IR_ONE_SPACE_US    1690
#define IR_STOP_MARK_US    560
#define IR_FRAME_GAP_US    46000     // > 15-bit RMT duration limit, so split over 2 symbols

#ifndef RMT_ENCODER_FUNC_ATTR        // only defined in newer IDF releases
#define RMT_ENCODER_FUNC_ATTR
#endif

typedef struct {
    rmt_encoder_t base;
    rmt_encoder_t *copy_encoder;     // header and stop/gap symbols
    rmt_encoder_t *bytes_encoder;    // the 32 data bits
    rmt_symbol_word_t header;
    rmt_symbol_word_t tail[2];       // stop mark + gap (gap split across both symbols)
    int state;
} samsung_encoder_t;

static rmt_channel_handle_t s_tx_chan;
static rmt_encoder_handle_t s_encoder;
static SemaphoreHandle_t s_lock;     // one sender at a time (serial loop vs. test task)

RMT_ENCODER_FUNC_ATTR
static size_t samsung_encode(rmt_encoder_t *encoder, rmt_channel_handle_t channel,
                             const void *data, size_t data_size, rmt_encode_state_t *ret_state)
{
    samsung_encoder_t *enc = __containerof(encoder, samsung_encoder_t, base);
    rmt_encode_state_t session = RMT_ENCODING_RESET;
    rmt_encode_state_t state = RMT_ENCODING_RESET;
    size_t n = 0;

    switch (enc->state) {
    case 0: // header
        n += enc->copy_encoder->encode(enc->copy_encoder, channel, &enc->header, sizeof(enc->header), &session);
        if (session & RMT_ENCODING_COMPLETE) {
            enc->state = 1;
        }
        if (session & RMT_ENCODING_MEM_FULL) {
            state |= RMT_ENCODING_MEM_FULL;
            goto out;
        }
    // fall-through
    case 1: // 4 data bytes, big-endian, each MSB first
        n += enc->bytes_encoder->encode(enc->bytes_encoder, channel, data, data_size, &session);
        if (session & RMT_ENCODING_COMPLETE) {
            enc->state = 2;
        }
        if (session & RMT_ENCODING_MEM_FULL) {
            state |= RMT_ENCODING_MEM_FULL;
            goto out;
        }
    // fall-through
    case 2: // stop mark + inter-frame gap
        n += enc->copy_encoder->encode(enc->copy_encoder, channel, enc->tail, sizeof(enc->tail), &session);
        if (session & RMT_ENCODING_COMPLETE) {
            enc->state = RMT_ENCODING_RESET;
            state |= RMT_ENCODING_COMPLETE;
        }
        if (session & RMT_ENCODING_MEM_FULL) {
            state |= RMT_ENCODING_MEM_FULL;
            goto out;
        }
    }
out:
    *ret_state = state;
    return n;
}

RMT_ENCODER_FUNC_ATTR
static esp_err_t samsung_reset(rmt_encoder_t *encoder)
{
    samsung_encoder_t *enc = __containerof(encoder, samsung_encoder_t, base);
    rmt_encoder_reset(enc->copy_encoder);
    rmt_encoder_reset(enc->bytes_encoder);
    enc->state = RMT_ENCODING_RESET;
    return ESP_OK;
}

static esp_err_t samsung_del(rmt_encoder_t *encoder)
{
    samsung_encoder_t *enc = __containerof(encoder, samsung_encoder_t, base);
    if (enc->copy_encoder) {
        rmt_del_encoder(enc->copy_encoder);
    }
    if (enc->bytes_encoder) {
        rmt_del_encoder(enc->bytes_encoder);
    }
    free(enc);
    return ESP_OK;
}

static esp_err_t new_samsung_encoder(rmt_encoder_handle_t *ret)
{
    samsung_encoder_t *enc = calloc(1, sizeof(*enc));
    ESP_RETURN_ON_FALSE(enc, ESP_ERR_NO_MEM, TAG, "no mem");
    enc->base.encode = samsung_encode;
    enc->base.reset = samsung_reset;
    enc->base.del = samsung_del;

    enc->header = (rmt_symbol_word_t) {
        .level0 = 1, .duration0 = IR_HDR_MARK_US, .level1 = 0, .duration1 = IR_HDR_SPACE_US,
    };
    // Gap = tail[0].duration1 + tail[1].duration0 + tail[1].duration1 (each <= 32767 ticks).
    enc->tail[0] = (rmt_symbol_word_t) {
        .level0 = 1, .duration0 = IR_STOP_MARK_US, .level1 = 0, .duration1 = IR_FRAME_GAP_US / 2,
    };
    enc->tail[1] = (rmt_symbol_word_t) {
        .level0 = 0, .duration0 = IR_FRAME_GAP_US / 4, .level1 = 0, .duration1 = IR_FRAME_GAP_US / 4,
    };

    rmt_copy_encoder_config_t copy_cfg = {};
    rmt_bytes_encoder_config_t bytes_cfg = {
        .bit0 = { .level0 = 1, .duration0 = IR_BIT_MARK_US, .level1 = 0, .duration1 = IR_ZERO_SPACE_US },
        .bit1 = { .level0 = 1, .duration0 = IR_BIT_MARK_US, .level1 = 0, .duration1 = IR_ONE_SPACE_US },
        .flags.msb_first = 1,
    };
    esp_err_t err = rmt_new_copy_encoder(&copy_cfg, &enc->copy_encoder);
    if (err == ESP_OK) {
        err = rmt_new_bytes_encoder(&bytes_cfg, &enc->bytes_encoder);
    }
    if (err != ESP_OK) {
        samsung_del(&enc->base);
        return err;
    }
    *ret = &enc->base;
    return ESP_OK;
}

esp_err_t ir_samsung_init(int gpio_num)
{
    rmt_tx_channel_config_t tx_cfg = {
        .gpio_num = gpio_num,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = IR_RESOLUTION_HZ,
        .mem_block_symbols = 64,     // one frame is 36 symbols
        .trans_queue_depth = 4,      // lets all repeat frames be queued at once
    };
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "no mem");
    ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&tx_cfg, &s_tx_chan), TAG, "tx channel");

    rmt_carrier_config_t carrier_cfg = {
        .frequency_hz = IR_CARRIER_HZ,
        .duty_cycle = IR_CARRIER_DUTY,
    };
    ESP_RETURN_ON_ERROR(rmt_apply_carrier(s_tx_chan, &carrier_cfg), TAG, "carrier");
    ESP_RETURN_ON_ERROR(new_samsung_encoder(&s_encoder), TAG, "encoder");
    return rmt_enable(s_tx_chan);
}

esp_err_t ir_samsung_send(uint32_t code, int frames)
{
    // The RMT driver reads this buffer from its ISR, so it must outlive the transmission.
    static uint8_t buf[4];
    if (!s_lock || !s_encoder) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    buf[0] = code >> 24;
    buf[1] = code >> 16;
    buf[2] = code >> 8;
    buf[3] = code;

    // Queue all frames back to back; the gap is part of each frame's tail.
    rmt_transmit_config_t tx = { .loop_count = 0 };
    esp_err_t err = ESP_OK;
    for (int i = 0; i < frames && err == ESP_OK; i++) {
        err = rmt_transmit(s_tx_chan, s_encoder, buf, sizeof(buf), &tx);
    }
    // Always wait, so buf is not rewritten while frames are still queued.
    esp_err_t wait_err = rmt_tx_wait_all_done(s_tx_chan, 2000);
    xSemaphoreGive(s_lock);
    return err != ESP_OK ? err : wait_err;
}
