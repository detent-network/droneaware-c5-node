/*
 * The board's status light, whatever the board has (board.c):
 *   - an addressable RGB LED (WS2812-style, one data line), driven with the
 *     RMT peripheral: GPIO27 on the ESP32-C5 DevKitC and the KITC-A clone;
 *   - one plain LED on a GPIO (the XIAO's yellow LED, also GPIO27), where
 *     colors become blink patterns;
 *   - nothing, on a board we don't know: no pin is driven at all.
 * GPIO27 is a strapping pin, which only matters at reset, so it is left
 * alone until the light is first used.
 */
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "nvs.h"

#include "node.h"

#define LED_RES_HZ    10000000      /* 1 tick = 0.1 us */

static rmt_channel_handle_t s_chan;
static rmt_encoder_handle_t s_enc;
static bool s_plain_ready;

static bool single_led(void) { return board()->led == BOARD_LED_SINGLE; }

static bool led_init(void)
{
    const board_t *bd = board();
    if (bd->led == BOARD_LED_NONE || bd->led_gpio < 0) return false;
    if (bd->led == BOARD_LED_SINGLE) {
        if (!s_plain_ready) {
            gpio_set_level(bd->led_gpio, bd->led_active_low);   /* off before it becomes an output */
            gpio_config_t g = { .pin_bit_mask = 1ULL << bd->led_gpio, .mode = GPIO_MODE_OUTPUT };
            s_plain_ready = gpio_config(&g) == ESP_OK;
        }
        return s_plain_ready;
    }
    if (s_chan) return true;
    rmt_tx_channel_config_t c = {
        .gpio_num = bd->led_gpio,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = LED_RES_HZ,
        .mem_block_symbols = 48,
        .trans_queue_depth = 2,
    };
    if (rmt_new_tx_channel(&c, &s_chan) != ESP_OK) {
        s_chan = NULL;
        return false;
    }
    rmt_bytes_encoder_config_t e = {
        /* Center of the WS2812B datasheet windows. ESP-IDF's example uses
         * 0.3/0.9 us, at the edge of them: on the KITC-A's LED that misread
         * bits (25% showing as 100%, "off" showing as blue). */
        .bit0 = { .level0 = 1, .duration0 = 4, .level1 = 0, .duration1 = 8 },   /* 0.4 / 0.8 us */
        .bit1 = { .level0 = 1, .duration0 = 8, .level1 = 0, .duration1 = 4 },   /* 0.8 / 0.4 us */
        .flags.msb_first = 1,
    };
    rmt_new_bytes_encoder(&e, &s_enc);
    rmt_enable(s_chan);
    return true;
}

void led_set(uint8_t r, uint8_t g, uint8_t b)
{
    static uint8_t grb[3];          /* the LED wants green first */
    if (!led_init()) return;
    if (single_led()) {             /* any color is "on" */
        gpio_set_level(board()->led_gpio, (r || g || b) != board()->led_active_low);
        return;
    }
    grb[0] = g;
    grb[1] = r;
    grb[2] = b;
    rmt_transmit_config_t t = { .loop_count = 0 };
    /* Twice, with the >= 280 us low gap that latches a frame between them,
     * so one misread can't stick until the next update. */
    for (int i = 0; i < 2; i++) {
        rmt_transmit(s_chan, s_enc, grb, sizeof grb, &t);
        rmt_tx_wait_all_done(s_chan, 100);
        esp_rom_delay_us(400);
    }
}

/* ---- Status light ---------------------------------------------------------
 *
 * One state at a time, the highest that applies, so a fault is never hidden:
 *   1 button feedback    white solid (Wi-Fi window), off (dead zone), red fast (reset near)
 *   2 setup network open blue, 1 s on / 1 s off
 *   3 trouble            one flash every 5 s: red no Wi-Fi, orange no server,
 *                        magenta partner board gone, yellow BLE not running
 *   4 detecting          cyan, 2 pulses every 3 s, while Remote ID was heard in the last 6 s
 *   5 all well           green, one flash every 30 s
 * With one plain LED there are no colors, so: trouble is 1 to 4 flashes
 * every 5 s (1 no Wi-Fi, 2 no server, 3 partner board gone, 4 BLE not
 * running), and detecting is the light held on.
 * Board B shows only its own detections (and the reset warning): it can't
 * know about Wi-Fi or the server. "LEDs off" silences 3-5; button feedback and
 * the setup network stay visible, because someone is standing there using them.
 */
#define DETECT_WINDOW_US  6000000LL
#define C_LEVEL           64          /* 25%: visible, not a beacon */

static int      s_role;
static volatile int  s_button;        /* LED_BTN_* */
static volatile bool s_setup, s_no_wifi, s_no_server, s_no_partner, s_ble_fault;
static volatile bool s_enabled = true;
static volatile int64_t s_detect_us;
static volatile bool s_manual;        /* console "led"/"ledtest" own the LED */
static volatile int  s_confirm;       /* 1 = turned on, 2 = turned off */

void led_button(int stage)            { s_button = stage; }
void led_note_setup(bool open)        { s_setup = open; }
void led_note_wifi(bool ok)           { s_no_wifi = !ok; }
void led_note_server(bool ok)         { s_no_server = !ok; }
void led_note_partner(bool ok)        { s_no_partner = !ok; }
void led_note_ble(bool ok)            { s_ble_fault = !ok; }
void led_note_detection(void)         { s_detect_us = esp_timer_get_time(); }
bool led_enabled(void)                { return s_enabled; }
void led_manual(bool on)              { s_manual = on; }

/* Board A owns the setting; board B just follows what A tells it. */
void led_set_enabled(bool on, bool confirm)
{
    if (on != s_enabled) {
        nvs_handle_t h;
        if (nvs_open("da", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_u8(h, "ledoff", !on);
            nvs_commit(h);
            nvs_close(h);
        }
        ESP_LOGI(TAG, "status light %s", on ? "on" : "off");
    }
    s_enabled = on;
    if (confirm) s_confirm = on ? 1 : 2;
}

static bool flash(int64_t now, int64_t period, int64_t on_us)
{
    return now % period < on_us;
}

typedef struct { uint8_t r, g, b; } rgb_t;
static const rgb_t OFF = { 0, 0, 0 }, WHITE = { C_LEVEL, C_LEVEL, C_LEVEL }, RED = { C_LEVEL, 0, 0 },
                   GREEN = { 0, C_LEVEL, 0 }, BLUE = { 0, 0, C_LEVEL }, CYAN = { 0, C_LEVEL, C_LEVEL },
                   ORANGE = { C_LEVEL, C_LEVEL / 4, 0 }, MAGENTA = { C_LEVEL, 0, C_LEVEL },
                   YELLOW = { C_LEVEL, C_LEVEL, 0 };

static rgb_t status_color(int64_t now)
{
    if (s_button == LED_BTN_WIFI) return WHITE;
    if (s_button == LED_BTN_DEAD) return OFF;
    if (s_button == LED_BTN_RESET) return flash(now, 200000, 100000) ? RED : OFF;
    if (s_setup) return flash(now, 2000000, 1000000) ? BLUE : OFF;
    if (!s_enabled) return OFF;

    bool b_board = s_role == LINK_B;
    if (!b_board) {
        const rgb_t *t = s_no_wifi ? &RED : s_no_server ? &ORANGE : s_no_partner ? &MAGENTA
                       : s_ble_fault ? &YELLOW : NULL;
        if (t && single_led()) {
            int n = t == &RED ? 1 : t == &ORANGE ? 2 : t == &MAGENTA ? 3 : 4;
            int64_t p = now % 5000000;
            return p < n * 400000 && p % 400000 < 150000 ? WHITE : OFF;
        }
        if (t) return flash(now, 5000000, 150000) ? *t : OFF;
    }
    if (s_detect_us && now - s_detect_us < DETECT_WINDOW_US) {
        if (single_led()) return WHITE;
        int64_t p = now % 3000000;       /* two pulses */
        return (p < 120000 || (p >= 240000 && p < 360000)) ? CYAN : OFF;
    }
    if (!b_board) return flash(now, 30000000, 150000) ? GREEN : OFF;
    return OFF;
}

static void led_status_task(void *arg)
{
    rgb_t last = { 1, 1, 1 };            /* force the first frame: clears any color left over a reboot */
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(40));
        if (s_manual) {
            last = (rgb_t){ 1, 1, 1 };
            continue;
        }
        if (s_confirm) {
            /* Two quick blinks: green turned on, white turned off. */
            rgb_t c = s_confirm == 1 ? GREEN : WHITE;
            s_confirm = 0;
            for (int i = 0; i < 2; i++) {
                led_set(c.r, c.g, c.b);
                vTaskDelay(pdMS_TO_TICKS(150));
                led_set(0, 0, 0);
                vTaskDelay(pdMS_TO_TICKS(150));
            }
            last = OFF;
        }
        rgb_t c = status_color(esp_timer_get_time());
        if (c.r != last.r || c.g != last.g || c.b != last.b) {
            led_set(c.r, c.g, c.b);
            last = c;
        }
    }
}

void led_start(int role)
{
    s_role = role;
    nvs_handle_t h;
    if (nvs_open("da", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, "ledoff", &v) == ESP_OK) s_enabled = !v;
        nvs_close(h);
    }
    xTaskCreate(led_status_task, "led", 3072, NULL, 2, NULL);
}

/* ---- Console test --------------------------------------------------------- */

static void led_test_task(void *arg)
{
    static const uint8_t SEQ[4][3] = { { 64, 0, 0 }, { 0, 64, 0 }, { 0, 0, 64 }, { 64, 64, 64 } };
    static const char *NAME[4] = { "red", "green", "blue", "white" };
    led_manual(true);
    printf("led test: red, green, blue, white, 1 s each, for 1 minute\n");
    for (int i = 0; i < 60; i++) {
        const uint8_t *c = SEQ[i % 4];
        led_set(c[0], c[1], c[2]);
        if (i < 4) printf("led %s\n", NAME[i]);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    led_set(0, 0, 0);
    led_manual(false);
    printf("led test done, back to the status light\n");
    vTaskDelete(NULL);
}

void led_test_start(void)
{
    xTaskCreate(led_test_task, "led_test", 3072, NULL, 2, NULL);
}
