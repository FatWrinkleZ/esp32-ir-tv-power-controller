/*
 * SWTV: USB-serial controlled Samsung IR transmitter.
 *
 * UART0 @ 115200 8N1, one ASCII command per line (\n or \r\n), case-insensitive.
 * Every reply is one line beginning with "SWTV " so the PC can skip boot noise.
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
#include "sdkconfig.h"
#include "ir_samsung.h"

#define SWTV_PROTOCOL_VERSION 1
#define SWTV_UART             UART_NUM_0
#define SWTV_BAUD             115200
#define SWTV_LINE_MAX         64

// Command name -> Samsung32 code (LIRC/IRremote notation, sent MSB first).
typedef struct {
    const char *name;
    uint32_t code;
} ir_command_t;

static const ir_command_t k_commands[] = {
    { "on",     0xE0E09966 },  // POWER_ON  (discrete)
    { "off",    0xE0E019E6 },  // POWER_OFF (discrete)
    { "toggle", 0xE0E040BF },  // POWER     (toggle)
    { "hdmi1",  0xE0E09768 },
    { "hdmi2",  0xE0E07D82 },
    { "hdmi3",  0xE0E043BC },
    { "hdmi4",  0xE0E0A35C },
};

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
    if (ir_samsung_send(code, CONFIG_SWTV_IR_REPEATS) == ESP_OK) {
        reply("SWTV ok %s", ok_word);
    } else {
        reply("SWTV error ir");
    }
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
    for (size_t i = 0; i < sizeof(k_commands) / sizeof(k_commands[0]); i++) {
        if (strcmp(line, k_commands[i].name) == 0) {
            send_ir(k_commands[i].code, k_commands[i].name);
            return;
        }
    }
    uint32_t code;
    if (strncmp(line, "raw ", 4) == 0 && parse_hex32(line + 4, &code)) {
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
        esp_err_t err = ir_samsung_send(0xE0E09966, CONFIG_SWTV_IR_REPEATS);  // POWER_ON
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

    if (ir_samsung_init(CONFIG_SWTV_IR_GPIO) != ESP_OK) {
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
