/*
 * c5node — DroneAware node firmware for the ESP32-C5 (prototype).
 *
 * Not enrolled: open a setup network with a captive portal (setup.c) that
 * takes the home Wi-Fi and a DroneAware enrollment token.
 * Enrolled: capture Remote ID and alternate with short upload phases
 * (capture.c, uplink.c).
 *
 * BOOT button: press 2-6 s to change Wi-Fi (keeps enrollment), hold 9 s to
 * factory-reset. Console "reset" also factory-resets.
 * Console: status, hb (heartbeat at next upload), hosts (TLS check),
 * ingest <prod|http://url|off>, uplinkband <auto|5g|2g>, link <off|a tx rx|b tx rx>, reset.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/temperature_sensor.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_chip_info.h"
#include "esp_event.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "soc/soc_caps.h"

#include "node.h"

#define BOOT_GPIO      28          /* the C5's boot strapping pin */
/* BOOT button, acting on release so a long Wi-Fi press can't slide into a
 * reset: 2-6 s opens the Wi-Fi change setup network, 6-9 s does nothing,
 * holding 9 s factory-resets (no need to let go). */
#define WIFI_PRESS_MIN_MS  2000
#define WIFI_PRESS_MAX_MS  6000
#define RESET_HOLD_MS      9000
#define RESET_WARN_MS      8000       /* the light warns for the last second */
/* Three quick presses toggle the status light. */
#define TAP_MAX_MS         800
#define TAP_WINDOW_US      3000000LL

/* Survives esp_restart(), not a power cut: the next boot opens the Wi-Fi
 * change setup network instead of joining the saved network. */
#define WIFI_SETUP_MAGIC   0x57494649u   /* by BOOT press */
#define WIFI_RETRY_MAGIC   0x57494652u   /* automatic fallback: also retry the saved network */
static RTC_NOINIT_ATTR uint32_t s_wifi_setup_flag;
static esp_reset_reason_t s_reset_reason;

char g_node_id[16];
char g_model[64];
char g_mac[18];

static node_cfg_t s_cfg;
static bool s_enrolled;
static link_cfg_t s_link;

/* ---- Persistent config --------------------------------------------------- */

#define NVS_NS "da"

const char *const SLOT_NAME[WIFI_SLOTS] = { "home", "mobile", "work" };
const uint8_t SLOT_ORDER[WIFI_SLOTS] = { SLOT_HOME, SLOT_WORK, SLOT_MOBILE };
/* Home keeps the keys the single network always had. */
static const char *const SSID_KEY[WIFI_SLOTS] = { "ssid", "ssid1", "ssid2" };
static const char *const PASS_KEY[WIFI_SLOTS] = { "pass", "pass1", "pass2" };

int cfg_saved_count(const node_cfg_t *c)
{
    int n = 0;
    for (int i = 0; i < WIFI_SLOTS; i++) n += c->net[i].ssid[0] != 0;
    return n;
}

int slot_from_name(const char *name)
{
    for (int i = 0; i < WIFI_SLOTS; i++)
        if (!strcmp(name, SLOT_NAME[i])) return i;
    return -1;
}

bool cfg_load(node_cfg_t *c)
{
    nvs_handle_t h;
    memset(c, 0, sizeof *c);
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    for (int i = 0; i < WIFI_SLOTS; i++) {
        size_t l = sizeof c->net[i].ssid;
        if (nvs_get_str(h, SSID_KEY[i], c->net[i].ssid, &l) != ESP_OK) c->net[i].ssid[0] = 0;
        l = sizeof c->net[i].pass;
        if (nvs_get_str(h, PASS_KEY[i], c->net[i].pass, &l) != ESP_OK) c->net[i].pass[0] = 0;
    }
    size_t l = sizeof c->cred;
    if (nvs_get_str(h, "cred", c->cred, &l) != ESP_OK) c->cred[0] = 0;
    nvs_close(h);
    return c->cred[0] && cfg_saved_count(c) > 0;
}

esp_err_t cfg_save(const node_cfg_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    for (int i = 0; i < WIFI_SLOTS && err == ESP_OK; i++) {
        if (c->net[i].ssid[0]) {
            if ((err = nvs_set_str(h, SSID_KEY[i], c->net[i].ssid)) == ESP_OK)
                err = nvs_set_str(h, PASS_KEY[i], c->net[i].pass);
        } else {
            nvs_erase_key(h, SSID_KEY[i]);     /* not there is fine */
            nvs_erase_key(h, PASS_KEY[i]);
        }
    }
    if (err == ESP_OK && (err = nvs_set_str(h, "cred", c->cred)) == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

void cfg_erase(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_all(h);
    nvs_commit(h);
    nvs_close(h);
}

bool boot_was_power_on(void)
{
    return s_reset_reason == ESP_RST_POWERON || s_reset_reason == ESP_RST_EXT;
}

void request_wifi_setup(const char *why, bool retry_old)
{
    ESP_LOGW(TAG, "opening the Wi-Fi change setup network (%s)", why);
    s_wifi_setup_flag = retry_old ? WIFI_RETRY_MAGIC : WIFI_SETUP_MAGIC;
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

static void factory_reset(const char *why)
{
    ESP_LOGW(TAG, "factory reset (%s): forgetting Wi-Fi and credential", why);
    cfg_erase();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

/* ---- Identity ------------------------------------------------------------ */

static void identity_init(void)
{
    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    snprintf(g_node_id, sizeof g_node_id, "c5-%02x%02x%02x", m[3], m[4], m[5]);
    snprintf(g_mac, sizeof g_mac, "%02x:%02x:%02x:%02x:%02x:%02x",
             m[0], m[1], m[2], m[3], m[4], m[5]);

    esp_chip_info_t ci;
    esp_chip_info(&ci);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    snprintf(g_model, sizeof g_model, "ESP32-C5 rev v%d.%d, %lu MB flash",
             ci.revision / 100, ci.revision % 100, (unsigned long)(flash >> 20));
}

/* ---- Console ------------------------------------------------------------- */

static void console_init(void)
{
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    usb_serial_jtag_driver_config_t cfg = { .tx_buffer_size = 4096, .rx_buffer_size = 512 };
    usb_serial_jtag_driver_install(&cfg);
    usb_serial_jtag_vfs_use_driver();
#else
    uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, 512, 4096, 0, NULL, 0);
    uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
#endif
}

static int console_getc(uint8_t *c)
{
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    return usb_serial_jtag_read_bytes(c, 1, portMAX_DELAY);
#else
    return uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, c, 1, portMAX_DELAY);
#endif
}

static void print_status(void)
{
    printf("node     %s  (%s)\n", g_node_id, g_mac);
    printf("firmware %s, IDF %s, slot %s, build %s\n", FW_VERSION, esp_get_idf_version(), fw_slot(), fw_build());
    printf("board    %s (%s)\n", board()->name, board()->led == BOARD_LED_RGB ? "color status light"
           : board()->led == BOARD_LED_SINGLE ? "single-LED status light" : "no status light");
    printf("hardware %s\n", g_model);
    if (s_link.role == LINK_B) {
        printf("state    board B of a two-board node (no network of its own)\n");
        link_print_status();
        return;
    }
    if (!s_enrolled) {
        printf("state    SETUP (join the DroneAware-Setup network)\n");
        link_print_status();
        return;
    }
    printf("state    enrolled, credential present (%u chars)\n", (unsigned)strlen(s_cfg.cred));
    uplink_print_status();
}

static void cmd_task(void *arg)
{
    char line[200];
    int n = 0;
    uint8_t c;
    for (;;) {
        if (console_getc(&c) != 1) continue;
        if (c != '\r' && c != '\n') {
            if (n < (int)sizeof line - 1) line[n++] = c;
            continue;
        }
        if (!n) continue;
        line[n] = 0;
        n = 0;
        if (!strcmp(line, "status")) print_status();
        else if (!strcmp(line, "ledtest")) led_test_start();
        else if (!strcmp(line, "led auto")) led_manual(false);
        else if (!strncmp(line, "led ", 4)) {
            int r = 0, g = 0, b = 0;
            if (sscanf(line + 4, "%d %d %d", &r, &g, &b) == 3) {
                led_manual(true);
                led_set(r, g, b);
            } else {
                printf("use: led <r> <g> <b> (0-255) | led auto\n");
            }
        }
        else if (!strcmp(line, "reset")) factory_reset("console");
        else if (!strcmp(line, "hb") && s_enrolled) uplink_force_heartbeat();
        else if (!strcmp(line, "hosts") && s_enrolled) api_check_hosts();
        else if (!strncmp(line, "ingest ", 7) && s_enrolled)
            printf(uplink_set_ingest(line + 7) ? "ingest set\n" : "use: ingest prod | ingest http://host:port/api | ingest off\n");
        else if (!strncmp(line, "wifi\t", 5) && s_enrolled) {
            /* "wifi<TAB>ssid<TAB>password[<TAB>home|mobile|work]": tabs
             * because SSIDs have spaces. Saves the network in that slot (home
             * if none) and keeps the node credential, so a node can move to a
             * new network without enrolling again. Sent by host/set_wifi.py,
             * which reads the password without echoing it. */
            char *ssid = line + 5, *pass = strchr(ssid, '\t'), *slot_s = NULL;
            if (pass) *pass++ = 0;
            if (pass && (slot_s = strchr(pass, '\t'))) *slot_s++ = 0;
            int slot = slot_s ? slot_from_name(slot_s) : SLOT_HOME;
            if (!pass || !ssid[0] || slot < 0 || strlen(ssid) >= sizeof s_cfg.net[0].ssid ||
                strlen(pass) >= sizeof s_cfg.net[0].pass) {
                printf("wifi: bad arguments\n");
            } else {
                strlcpy(s_cfg.net[slot].ssid, ssid, sizeof s_cfg.net[slot].ssid);
                strlcpy(s_cfg.net[slot].pass, pass, sizeof s_cfg.net[slot].pass);
                printf(cfg_save(&s_cfg) == ESP_OK ? "wifi set; restarting\n" : "wifi: couldn't save\n");
                vTaskDelay(pdMS_TO_TICKS(300));
                esp_restart();
            }
        }
        else if (!strcmp(line, "link ota")) link_ota_start();
        /* Internet updates: "update check" checks at the next upload; "update
         * test http://host:port/dir" uses a bench host instead, until restart. */
        else if (!strcmp(line, "update check")) { fwupdate_check_manual(); printf("checking at the next upload\n"); }
        else if (!strcmp(line, "update on") || !strcmp(line, "update off")) {
            fwupdate_set_auto(line[8] == 'n');
            printf("automatic updates %s\n", fwupdate_auto() ? "on" : "off");
        }
        else if (!strncmp(line, "update test ", 12)) { fwupdate_set_test_host(line + 12); printf("checking %s at the next upload\n", line + 12); }
        else if (!strncmp(line, "board ", 6)) {
            if (board_set(line + 6)) {
                printf("board set; restarting\n");
                vTaskDelay(pdMS_TO_TICKS(300));
                esp_restart();
            }
            printf("use: board");
            board_list();
            printf("\n");
        }
        else if (!strncmp(line, "link ", 5)) {
            if (link_cfg_set(line + 5)) {
                printf("link set; restarting\n");
                vTaskDelay(pdMS_TO_TICKS(300));
                esp_restart();
            }
            printf("use: link off | link a <tx> <rx> | link b <tx> <rx>  (GPIO numbers; not 2-5, 7, "
                   "11-14, 16-22, 25-28)\n");
        }
        else if (!strncmp(line, "uplinkband ", 11) && s_enrolled)
            printf(uplink_set_band(line + 11) ? "uplink band set\n" : "use: uplinkband auto | 5g | 2g\n");
        else printf("commands: status, hb, hosts, ingest <prod|url|off>, uplinkband <auto|5g|2g>, link <off|a tx rx|b tx rx|ota>, board <id>, update <on|off|check|test url>, reset\n");
    }
}

/* ---- BOOT button --------------------------------------------------------- */

/* Armed only after the pin has read high once, so a board that wires
 * GPIO28 differently can't sit at low and factory-reset itself every boot. */
static void button_task(void *arg)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOOT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    bool armed = false;
    int held_ms = 0, taps = 0;
    int64_t first_tap = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        bool down = gpio_get_level(BOOT_GPIO) == 0;
        if (down) {
            if (!armed) continue;
            held_ms += 50;
            if (held_ms >= RESET_HOLD_MS) factory_reset("BOOT held 9 s");
            /* Tell the holder what letting go would do now. Only an enrolled
             * board A or single board has Wi-Fi to change. */
            bool can_change = s_enrolled && s_link.role != LINK_B;
            led_button(held_ms >= RESET_WARN_MS ? LED_BTN_RESET
                       : held_ms > WIFI_PRESS_MAX_MS ? LED_BTN_DEAD
                       : held_ms >= WIFI_PRESS_MIN_MS && can_change ? LED_BTN_WIFI : LED_BTN_NONE);
            continue;
        }
        led_button(LED_BTN_NONE);
        if (armed && held_ms >= WIFI_PRESS_MIN_MS && held_ms <= WIFI_PRESS_MAX_MS) {
            if (s_link.role == LINK_B) ESP_LOGI(TAG, "board B has no Wi-Fi of its own; press BOOT on board A");
            else if (s_enrolled) request_wifi_setup("BOOT pressed", false);
        } else if (armed && held_ms > 0 && held_ms <= TAP_MAX_MS) {
            int64_t now = esp_timer_get_time();
            if (!taps || now - first_tap > TAP_WINDOW_US) {
                taps = 0;
                first_tap = now;
            }
            if (++taps == 3) {
                taps = 0;
                /* Board B follows board A, so the setting has one owner. */
                if (s_link.role == LINK_B) {
                    ESP_LOGI(TAG, "board B's light follows board A; press BOOT there");
                } else {
                    bool on = !led_enabled();
                    led_set_enabled(on, true);
                    if (s_link.role == LINK_A) link_send_led(on);
                }
            }
        }
        armed = true;
        held_ms = 0;
    }
}

/* ---- Boot ---------------------------------------------------------------- */

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    esp_log_level_set("*", ESP_LOG_WARN);
    esp_log_level_set(TAG, ESP_LOG_INFO);
    console_init();
    identity_init();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    xTaskCreate(cmd_task, "cmd", 4096, NULL, 3, NULL);
    xTaskCreate(button_task, "button", 2560, NULL, 3, NULL);

    ESP_LOGI(TAG, "%s  node %s  %s", FW_VERSION, g_node_id, g_model);
    s_enrolled = cfg_load(&s_cfg);
    link_role_from_installer();
    link_cfg_load(&s_link);
    s_reset_reason = esp_reset_reason();
    led_start(s_link.role);
    bool retry_old = s_wifi_setup_flag == WIFI_RETRY_MAGIC;
    bool wifi_setup = retry_old || s_wifi_setup_flag == WIFI_SETUP_MAGIC;
    s_wifi_setup_flag = 0;
    if (s_link.role == LINK_B) {
        /* Board B never joins a network or enrolls: its partner does both. */
        link_b_start(&s_link);
    } else if (s_enrolled && wifi_setup) {
        ESP_LOGI(TAG, "enrolled; opening the Wi-Fi change setup network");
        setup_mode_start(&s_cfg, retry_old);
    } else if (s_enrolled) {
        ESP_LOGI(TAG, "enrolled; %d saved Wi-Fi network%s", cfg_saved_count(&s_cfg),
                 cfg_saved_count(&s_cfg) == 1 ? "" : "s");
        uplink_start(&s_cfg, &s_link);
    } else {
        ESP_LOGI(TAG, "not enrolled; starting setup network");
        setup_mode_start(NULL, false);
    }
}
