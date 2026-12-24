/*
 * IR transmitter using the RMT peripheral (new driver API, driver/rmt_tx.h).
 *
 * Samsung32 and NEC share one encoder, adapted from ESP-IDF
 * examples/peripherals/rmt/ir_nec_transceiver (ir_nec_encoder.c, Apache-2.0,
 * Espressif Systems). They differ only in the header mark:
 *   [hdr mark][4500 space] 32 x ([560 mark][560 | 1690 space]) [560 mark] [46 ms gap]
 *   Samsung32: hdr mark 4500 us.  NEC (LG and many others): hdr mark 9000 us.
 * The 32-bit value is sent MSB first, the way LIRC/IRremote list the codes.
 *
 * Sony SIRC-12 (40 kHz) is pulse-width coded, so it is built as a plain symbol array:
 *   [2400 mark][600 space] 12 x ([1200 | 600 mark][600 space]), frames every 45 ms.
 * The 12-bit value (e.g. 0xA90 = power) is also sent MSB first as LIRC lists it.
 */
#include <stdlib.h>
#include "driver/rmt_tx.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "ir_tx.h"

static const char *TAG = "ir_tx";

#define IR_RESOLUTION_HZ   1000000   // 1 tick = 1 us
#define IR_CARRIER_DUTY    0.33f

// Samsung32 / NEC (pulse distance)
#define PD_HDR_SPACE_US    4500
#define PD_BIT_MARK_US     560
#define PD_ZERO_SPACE_US   560
#define PD_ONE_SPACE_US    1690
#define PD_STOP_MARK_US    560
#define PD_FRAME_GAP_US    46000     // > 15-bit RMT duration limit, so split over 2 symbols

// Sony SIRC-12 (pulse width)
#define SONY_BITS          12
#define SONY_HDR_MARK_US   2400
#define SONY_SPACE_US      600
#define SONY_ONE_MARK_US   1200
#define SONY_ZERO_MARK_US  600
#define SONY_PERIOD_US     45000     // start-to-start frame period
#define SONY_MIN_FRAMES    3         // Sony TVs want at least 3 identical frames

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
} pd_encoder_t;

static rmt_channel_handle_t s_tx_chan;
static rmt_encoder_handle_t s_samsung_enc;
static rmt_encoder_handle_t s_nec_enc;
static rmt_encoder_handle_t s_copy_enc;    // for Sony symbol arrays
static SemaphoreHandle_t s_lock;           // one sender at a time
static uint32_t s_carrier_hz;              // carrier currently applied

RMT_ENCODER_FUNC_ATTR
static size_t pd_encode(rmt_encoder_t *encoder, rmt_channel_handle_t channel,
                        const void *data, size_t data_size, rmt_encode_state_t *ret_state)
{
    pd_encoder_t *enc = __containerof(encoder, pd_encoder_t, base);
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
static esp_err_t pd_reset(rmt_encoder_t *encoder)
{
    pd_encoder_t *enc = __containerof(encoder, pd_encoder_t, base);
    rmt_encoder_reset(enc->copy_encoder);
    rmt_encoder_reset(enc->bytes_encoder);
    enc->state = RMT_ENCODING_RESET;
    return ESP_OK;
}

static esp_err_t pd_del(rmt_encoder_t *encoder)
{
    pd_encoder_t *enc = __containerof(encoder, pd_encoder_t, base);
    if (enc->copy_encoder) {
        rmt_del_encoder(enc->copy_encoder);
    }
    if (enc->bytes_encoder) {
        rmt_del_encoder(enc->bytes_encoder);
    }
    free(enc);
    return ESP_OK;
}

static esp_err_t new_pd_encoder(uint32_t hdr_mark_us, rmt_encoder_handle_t *ret)
{
    pd_encoder_t *enc = calloc(1, sizeof(*enc));
    ESP_RETURN_ON_FALSE(enc, ESP_ERR_NO_MEM, TAG, "no mem");
    enc->base.encode = pd_encode;
    enc->base.reset = pd_reset;
    enc->base.del = pd_del;

    enc->header = (rmt_symbol_word_t) {
        .level0 = 1, .duration0 = hdr_mark_us, .level1 = 0, .duration1 = PD_HDR_SPACE_US,
    };
    // Gap = tail[0].duration1 + tail[1].duration0 + tail[1].duration1 (each <= 32767 ticks).
    enc->tail[0] = (rmt_symbol_word_t) {
        .level0 = 1, .duration0 = PD_STOP_MARK_US, .level1 = 0, .duration1 = PD_FRAME_GAP_US / 2,
    };
    enc->tail[1] = (rmt_symbol_word_t) {
        .level0 = 0, .duration0 = PD_FRAME_GAP_US / 4, .level1 = 0, .duration1 = PD_FRAME_GAP_US / 4,
    };

    rmt_copy_encoder_config_t copy_cfg = {};
    rmt_bytes_encoder_config_t bytes_cfg = {
        .bit0 = { .level0 = 1, .duration0 = PD_BIT_MARK_US, .level1 = 0, .duration1 = PD_ZERO_SPACE_US },
        .bit1 = { .level0 = 1, .duration0 = PD_BIT_MARK_US, .level1 = 0, .duration1 = PD_ONE_SPACE_US },
        .flags.msb_first = 1,
    };
    esp_err_t err = rmt_new_copy_encoder(&copy_cfg, &enc->copy_encoder);
    if (err == ESP_OK) {
        err = rmt_new_bytes_encoder(&bytes_cfg, &enc->bytes_encoder);
    }
    if (err != ESP_OK) {
        pd_del(&enc->base);
        return err;
    }
    *ret = &enc->base;
    return ESP_OK;
}

static esp_err_t set_carrier(uint32_t hz)
{
    if (hz == s_carrier_hz) {
        return ESP_OK;
    }
    rmt_carrier_config_t cfg = { .frequency_hz = hz, .duty_cycle = IR_CARRIER_DUTY };
    ESP_RETURN_ON_ERROR(rmt_apply_carrier(s_tx_chan, &cfg), TAG, "carrier");
    s_carrier_hz = hz;
    return ESP_OK;
}

esp_err_t ir_tx_init(int gpio_num)
{
    rmt_tx_channel_config_t tx_cfg = {
        .gpio_num = gpio_num,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = IR_RESOLUTION_HZ,
        .mem_block_symbols = 64,     // one frame is at most 36 symbols
        .trans_queue_depth = 6,      // lets all repeat frames be queued at once
    };
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "no mem");
    ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&tx_cfg, &s_tx_chan), TAG, "tx channel");
    ESP_RETURN_ON_ERROR(set_carrier(38000), TAG, "carrier");

    rmt_copy_encoder_config_t copy_cfg = {};
    ESP_RETURN_ON_ERROR(rmt_new_copy_encoder(&copy_cfg, &s_copy_enc), TAG, "copy encoder");
    ESP_RETURN_ON_ERROR(new_pd_encoder(4500, &s_samsung_enc), TAG, "samsung encoder");
    ESP_RETURN_ON_ERROR(new_pd_encoder(9000, &s_nec_enc), TAG, "nec encoder");
    return rmt_enable(s_tx_chan);
}

// Build one Sony SIRC-12 frame, padded to the 45 ms frame period. Returns symbol count.
static size_t build_sony_frame(uint32_t code, rmt_symbol_word_t *sym)
{
    uint32_t t = SONY_HDR_MARK_US + SONY_SPACE_US;
    size_t n = 0;
    sym[n++] = (rmt_symbol_word_t) {
        .level0 = 1, .duration0 = SONY_HDR_MARK_US, .level1 = 0, .duration1 = SONY_SPACE_US,
    };
    for (int i = SONY_BITS - 1; i >= 0; i--) {
        uint32_t mark = ((code >> i) & 1) ? SONY_ONE_MARK_US : SONY_ZERO_MARK_US;
        sym[n++] = (rmt_symbol_word_t) {
            .level0 = 1, .duration0 = mark, .level1 = 0, .duration1 = SONY_SPACE_US,
        };
        t += mark + SONY_SPACE_US;
    }
    // Stretch the last space so the next frame starts 45 ms after this one (< 32767 us).
    sym[n - 1].duration1 = SONY_SPACE_US + (SONY_PERIOD_US - t);
    return n;
}

esp_err_t ir_tx_send(ir_proto_t proto, uint32_t code, int frames)
{
    // The RMT driver reads these buffers from its ISR, so they must outlive the transmission.
    static uint8_t pd_buf[4];
    static rmt_symbol_word_t sony_sym[1 + SONY_BITS];

    if (!s_lock || !s_tx_chan) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);

    rmt_transmit_config_t tx = { .loop_count = 0 };
    rmt_encoder_handle_t enc;
    const void *data;
    size_t size;
    esp_err_t err;

    if (proto == IR_PROTO_SONY12) {
        err = set_carrier(40000);
        enc = s_copy_enc;
        size = build_sony_frame(code, sony_sym) * sizeof(rmt_symbol_word_t);
        data = sony_sym;
        if (frames < SONY_MIN_FRAMES) {
            frames = SONY_MIN_FRAMES;
        }
    } else {
        err = set_carrier(38000);
        enc = (proto == IR_PROTO_NEC) ? s_nec_enc : s_samsung_enc;
        pd_buf[0] = code >> 24;
        pd_buf[1] = code >> 16;
        pd_buf[2] = code >> 8;
        pd_buf[3] = code;
        data = pd_buf;
        size = sizeof(pd_buf);
    }

    // Queue all frames back to back; the gap is part of each frame's tail.
    for (int i = 0; i < frames && err == ESP_OK; i++) {
        err = rmt_transmit(s_tx_chan, enc, data, size, &tx);
    }
    // Always wait, so the buffers are not rewritten while frames are still queued.
    esp_err_t wait_err = rmt_tx_wait_all_done(s_tx_chan, 3000);
    xSemaphoreGive(s_lock);
    return err != ESP_OK ? err : wait_err;
}
