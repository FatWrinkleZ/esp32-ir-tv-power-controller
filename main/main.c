/*
 * SWTV: USB-serial controlled TV IR transmitter (Samsung, LG, Sony).
 *
 * UART0 @ 115200 8N1, one ASCII command per line (\n or \r\n), case-insensitive.
 * Every reply is one line beginning with "SWTV " so the PC can skip boot noise.
 * The selected TV brand ("settv") is stored in NVS and survives power cycles.
 * See README.md for the full protocol.
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/uart.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "ir_tx.h"

#define SWTV_PROTOCOL_VERSION 1
#define SWTV_UART             UART_NUM_0
#define SWTV_BAUD             115200
#define SWTV_LINE_MAX         64
#define SWTV_NVS_NS           "swtv"
#define SWTV_NVS_KEY_TV       "tv"

// Index into each TV profile's codes[] for the IR commands.
enum { CMD_ON, CMD_OFF, CMD_TOGGLE, CMD_HDMI1, CMD_HDMI2, CMD_HDMI3, CMD_HDMI4, CMD_COUNT };
static const char *const k_cmd_names[CMD_COUNT] = {
    "on", "off", "toggle", "hdmi1", "hdmi2", "hdmi3", "hdmi4",
};

// One profile per TV brand. Codes are in LIRC/IRremote notation, sent MSB first;
// 0 = not available for that brand (the command replies "SWTV error unsupported").
typedef struct {
    const char *name;
    ir_proto_t proto;
    uint32_t codes[CMD_COUNT];
} tv_profile_t;

static const tv_profile_t k_tvs[] = {
    // Samsung32. "on" is verified on a UN65MU6300; the rest are commonly cited.
    { "samsung", IR_PROTO_SAMSUNG32, {
        0xE0E09966, 0xE0E019E6, 0xE0E040BF,                // on, off, toggle
        0xE0E09768, 0xE0E07D82, 0xE0E043BC, 0xE0E0A35C }}, // hdmi1-4
    // NEC, address 0x04. Commonly cited LG codes, not yet verified on a TV.
    { "lg", IR_PROTO_NEC, {
        0x20DF23DC, 0x20DFA35C, 0x20DF10EF,                // on, off, toggle
        0x20DF738C, 0x20DF33CC, 0x20DF9768, 0x20DF5BA4 }}, // hdmi1-4
    // Sony SIRC-12, device 1 (TV). HDMI inputs need 15-bit codes: not supported yet.
    { "sony", IR_PROTO_SONY12, {
        0x750, 0xF50, 0xA90,                               // on, off, toggle
        0, 0, 0, 0 }},
};
#define TV_COUNT (sizeof(k_tvs) / sizeof(k_tvs[0]))

static volatile int s_tv = 0;  // index into k_tvs; default samsung

static void reply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void reply(const char *fmt, ...)
{
    char out[80];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(out, sizeof(out) - 1, fmt, ap);
    va_end(ap);
    if (len < 0) {
        return;
    }
    if (len > (int)sizeof(out) - 2) {
        len = sizeof(out) - 2;
    }
    out[len++] = '\n';
    uart_write_bytes(SWTV_UART, out, len);
}

static void send_ir(uint32_t code, const char *ok_word)
{
    if (ir_tx_send(k_tvs[s_tv].proto, code, CONFIG_SWTV_IR_REPEATS) == ESP_OK) {
        reply("SWTV ok %s", ok_word);
    } else {
        reply("SWTV error ir");
    }
}

// Load the saved TV brand from NVS (keeps the default if none or unknown).
static void load_tv(void)
{
    nvs_handle_t h;
    char name[16];
    size_t len = sizeof(name);
    if (nvs_open(SWTV_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;  // nothing saved yet
    }
    if (nvs_get_str(h, SWTV_NVS_KEY_TV, name, &len) == ESP_OK) {
        for (int i = 0; i < (int)TV_COUNT; i++) {
            if (strcmp(name, k_tvs[i].name) == 0) {
                s_tv = i;
            }
        }
    }
    nvs_close(h);
}

static esp_err_t save_tv(int idx)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(SWTV_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, SWTV_NVS_KEY_TV, k_tvs[idx].name);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void handle_settv(const char *name)
{
    for (int i = 0; i < (int)TV_COUNT; i++) {
        if (strcmp(name, k_tvs[i].name) == 0) {
            if (save_tv(i) != ESP_OK) {
                reply("SWTV error nvs");
                return;
            }
            s_tv = i;
            reply("SWTV ok settv %s", k_tvs[i].name);
            return;
        }
    }
    reply("SWTV error unknown tv");
}

static void handle_tvlist(void)
{
    char out[64] = "SWTV tvs";
    for (int i = 0; i < (int)TV_COUNT; i++) {
        strlcat(out, " ", sizeof(out));
        strlcat(out, k_tvs[i].name, sizeof(out));
    }
    reply("%s", out);
}

// Lowercase, trim, and collapse runs of whitespace into a single space (in place).
static void normalize(char *s)
{
    char *w = s;
    bool pending_space = false;
    for (char *r = s; *r; r++) {
        if (isspace((unsigned char)*r)) {
            pending_space = (w != s);
            continue;
        }
        if (pending_space) {
            *w++ = ' ';
            pending_space = false;
        }
        *w++ = (char)tolower((unsigned char)*r);
    }
    *w = '\0';
}

// Parse 1-8 hex digits, optional "0x" prefix.
static bool parse_hex32(const char *s, uint32_t *out)
{
    if (s[0] == '0' && s[1] == 'x') {
        s += 2;
    }
    size_t n = strlen(s);
    if (n == 0 || n > 8 || strspn(s, "0123456789abcdef") != n) {
        return false;
    }
    *out = (uint32_t)strtoul(s, NULL, 16);
    return true;
}

static void handle_line(char *line)
{
    normalize(line);
    if (line[0] == '\0') {
        return;  // ignore blank lines
    }

    if (strcmp(line, "ping") == 0) {
        reply("SWTV pong %d", SWTV_PROTOCOL_VERSION);
        return;
    }
    if (strncmp(line, "settv ", 6) == 0) {
        handle_settv(line + 6);
        return;
    }
    if (strcmp(line, "version") == 0) {
        // Firmware version: release tag without the "v" in CI builds (from version.txt),
        // or `git describe` output in local builds.
        reply("SWTV version %s", esp_app_get_description()->version);
        return;
    }
    if (strcmp(line, "gettv") == 0) {
        reply("SWTV tv %s", k_tvs[s_tv].name);
        return;
    }
    if (strcmp(line, "tvlist") == 0) {
        handle_tvlist();
        return;
    }
    for (int i = 0; i < CMD_COUNT; i++) {
        if (strcmp(line, k_cmd_names[i]) == 0) {
            uint32_t code = k_tvs[s_tv].codes[i];
            if (code == 0) {
                reply("SWTV error unsupported");
            } else {
                send_ir(code, k_cmd_names[i]);
            }
            return;
        }
    }
    // raw: any code in the current TV's protocol (Sony: 12-bit, max FFF).
    uint32_t code;
    if (strncmp(line, "raw ", 4) == 0 && parse_hex32(line + 4, &code) &&
            (k_tvs[s_tv].proto != IR_PROTO_SONY12 || code <= 0xFFF)) {
        send_ir(code, "raw");
        return;
    }
    reply("SWTV error unknown command");
}

#if CONFIG_SWTV_TEST_AUTOSEND
// Test mode: send POWER_ON on a timer so the board can be tried at the TV with no PC.
static void test_autosend_task(void *arg)
{
    const int led = CONFIG_SWTV_TEST_LED_GPIO;
    if (led >= 0) {
        gpio_reset_pin(led);
        gpio_set_direction(led, GPIO_MODE_OUTPUT);
    }
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(CONFIG_SWTV_TEST_INTERVAL_S * 1000));
        if (led >= 0) {
            gpio_set_level(led, 1);  // LED on while the IR frames go out
        }
        const tv_profile_t *tv = &k_tvs[s_tv];
        esp_err_t err = ir_tx_send(tv->proto, tv->codes[CMD_ON], CONFIG_SWTV_IR_REPEATS);
        if (led >= 0) {
            gpio_set_level(led, 0);
        }
        reply(err == ESP_OK ? "SWTV test sent on" : "SWTV error ir");
    }
}
#endif

void app_main(void)
{
    // Take over UART0 with the driver (the console uses the same port; logs are at WARN).
    uart_config_t cfg = {
        .baud_rate = SWTV_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(SWTV_UART, 512, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(SWTV_UART, &cfg));

    // NVS holds the selected TV brand. Reformat it if it is from an incompatible layout.
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err == ESP_OK) {
        load_tv();
    } else {
        reply("SWTV error nvs");
    }

    if (ir_tx_init(CONFIG_SWTV_IR_GPIO) != ESP_OK) {
        reply("SWTV error ir init");
    }

    // Leading newline separates us from any unterminated ROM boot text.
    uart_write_bytes(SWTV_UART, "\n", 1);
    reply("SWTV ready %d", SWTV_PROTOCOL_VERSION);
#if CONFIG_SWTV_TEST_AUTOSEND
    xTaskCreate(test_autosend_task, "swtv_test", 3072, NULL, 5, NULL);
#endif

    char line[SWTV_LINE_MAX];
    size_t len = 0;
    bool overflow = false;
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(SWTV_UART, &c, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (c == '\n') {
            if (overflow) {
                reply("SWTV error unknown command");
            } else {
                line[len] = '\0';
                handle_line(line);
            }
            len = 0;
            overflow = false;
        } else if (c == '\r') {
            // ignore; \n ends the line
        } else if (len < sizeof(line) - 1) {
            line[len++] = (char)c;
        } else {
            overflow = true;  // drop the rest of an over-long line
        }
    }
}
