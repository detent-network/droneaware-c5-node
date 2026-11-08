/*
 * Board-to-board link for a two-board node.
 *
 * One radio can't sweep Wi-Fi, listen to BLE and stay on the home network at
 * the same time (measured 2026-10-30), so a two-board node splits the work:
 *
 *   board A  joins the home network and stays on it, scans BLE, uploads
 *   board B  sweeps and tracks Wi-Fi Remote ID, never joins a network,
 *            and streams every event to A over a UART the moment it's captured
 *
 * Same firmware on both; the role and pins are set once from the console
 * ("link a <tx> <rx>", "link b <tx> <rx>", "link off") and kept in NVS.
 *
 * Frames: A5 5A | type | len (LE16) | payload | CRC-16/CCITT over type..payload.
 * A bad byte costs one frame and the parser resyncs on the next A5 5A.
 *
 * Timestamps: the two boards don't share a clock, and the server rebases
 * per boot_id, so everything A uploads must be on A's clock. B sends each
 * event with its capture time on B's clock, and A converts it (clock_sample).
 *
 * Updates: A copies its own running firmware into B's spare app slot, by
 * itself whenever B's build differs (or on "link ota"), one chunk at a time,
 * each acknowledged. B checks the image,
 * compares its hash with A's, and only then switches slots and restarts. The
 * new firmware runs on trial until A answers; if A doesn't within a minute,
 * the bootloader goes back to the old one. A board that can't do this can
 * never be updated through A, so the FR_OTA_* frames and ota_begin_t /
 * ota_ack_t must stay compatible from here on: add fields, never move them.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "driver/uart.h"
#include "esp_app_desc.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "soc/soc_caps.h"

#include "node.h"

#define LINK_UART           UART_NUM_1
#define LINK_BAUD           921600
#define SYNC0               0xA5
#define SYNC1               0x5A
#define FR_MAX              1040            /* an update chunk plus its offset */
#define EVT_MAX             320
#define STATUS_EVERY_US     2000000LL
#define PARTNER_TIMEOUT_US  10000000LL

enum { FR_EVENT = 1, FR_STATUS = 2, FR_LED = 3,     /* FR_LED: A to B, one byte */
       FR_OTA_BEGIN = 4, FR_OTA_DATA = 5, FR_OTA_END = 6, FR_OTA_ACK = 7, FR_OTA_ABORT = 8 };

/* ---- Update frames (fixed from 0.8.0; see the top of the file) ----------- */

#define OTA_CHUNK           1024
#define OTA_IDLE_US         15000000LL      /* B gives up on a silent update */
#define OTA_TRIAL_US        60000000LL      /* new firmware must hear A by then */

enum { OTA_OK, OTA_RESYNC, OTA_ERR_SIZE, OTA_ERR_BEGIN, OTA_ERR_WRITE, OTA_ERR_NOSESSION,
       OTA_ERR_INCOMPLETE, OTA_ERR_VERIFY, OTA_ERR_MISMATCH, OTA_ERR_BOOT };

static const char *OTA_CODE[] = {
    "ok", "out of step", "the image is too big for the partner's slot",
    "the partner couldn't start the update", "the partner couldn't write its flash",
    "the partner had no update in progress", "the partner's copy was incomplete",
    "the partner refused the image (its signature or check failed)", "the partner's copy doesn't match this board's",
    "the partner couldn't switch to the new slot",
};

typedef struct __attribute__((packed)) {    /* FR_OTA_BEGIN, A to B */
    uint32_t size;                          /* image bytes, appended hash included */
    uint8_t  sha[32];                       /* esp_partition_get_sha256 of A's slot */
    char     fw[24];
} ota_begin_t;

typedef struct __attribute__((packed)) {    /* FR_OTA_ACK, B to A */
    uint8_t  stage;                         /* the frame type answered */
    uint8_t  code;                          /* OTA_* */
    uint32_t next;                          /* next byte B expects */
} ota_ack_t;
/* FR_OTA_DATA: uint32 offset, then up to OTA_CHUNK bytes. END, ABORT: empty. */

_Static_assert(offsetof(link_status_t, slot) == LINK_STATUS_MIN, "status layout");

static link_cfg_t s_link;
static uint32_t s_tx_frames, s_rx_events, s_rx_status, s_crc_errors, s_oversize;
static link_status_t s_partner;
static volatile int64_t s_partner_us;     /* when the last status arrived, 0 = never */
static SemaphoreHandle_t s_tx_mux;          /* frames from several tasks must not interleave */

const char *fw_slot(void)
{
    const esp_partition_t *p = esp_ota_get_running_partition();
    return p ? p->label : "?";
}

const char *fw_build(void)
{
    static char b[9];
    if (!b[0]) esp_app_get_elf_sha256(b, sizeof b);
    return b;
}

/* ---- Config -------------------------------------------------------------- */

static const char *ROLE_NAME[] = { "off", "A (uplink + BLE)", "B (Wi-Fi sweeper)" };

/* Pins a link must not use on a C5: console (11/12, the ROM boot log comes
 * out of 11), USB (13/14), flash (16-22), JTAG (2-5), strapping (7, 25-28). */
static bool pin_ok(int p)
{
    if (p < 0 || p >= SOC_GPIO_PIN_COUNT) return false;
    if ((p >= 2 && p <= 5) || p == 7 || p == 11 || p == 12 || p == 13 || p == 14) return false;
    if ((p >= 16 && p <= 22) || p >= 25) return false;
    return true;
}

bool link_cfg_load(link_cfg_t *c)
{
    memset(c, 0, sizeof *c);
    nvs_handle_t h;
    if (nvs_open("da", NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t v;
    if (nvs_get_u8(h, "lrole", &v) == ESP_OK) c->role = v;
    if (nvs_get_u8(h, "ltx", &v) == ESP_OK) c->tx = v;
    if (nvs_get_u8(h, "lrx", &v) == ESP_OK) c->rx = v;
    nvs_close(h);
    if (c->role > LINK_B || !pin_ok(c->tx) || !pin_ok(c->rx) || c->tx == c->rx) c->role = LINK_OFF;
    return c->role != LINK_OFF;
}

/* Console: "off", or "a <tx> <rx>" / "b <tx> <rx>". Takes effect at reboot. */
bool link_cfg_set(const char *args)
{
    link_cfg_t c = { 0 };
    char r = 0;
    int tx = -1, rx = -1;
    if (!strcmp(args, "off")) {
        c.role = LINK_OFF;
    } else if (sscanf(args, "%c %d %d", &r, &tx, &rx) == 3 && (r == 'a' || r == 'b') &&
               pin_ok(tx) && pin_ok(rx) && tx != rx) {
        c.role = r == 'a' ? LINK_A : LINK_B;
        c.tx = tx;
        c.rx = rx;
    } else {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open("da", NVS_READWRITE, &h) != ESP_OK) return false;
    nvs_set_u8(h, "lrole", c.role);
    nvs_set_u8(h, "ltx", c.tx);
    nvs_set_u8(h, "lrx", c.rx);
    nvs_commit(h);
    nvs_close(h);
    return true;
}

/* The browser installer can't type console commands reliably (on some
 * computers the USB control lines leave the board in download mode after
 * flashing), so it writes the role into its own small partition instead:
 * "DAROLE1 <role args>\n", the rest 0xFF. Applied once, then erased, so the
 * NVS setting stays the one record. A board updated over the air keeps its
 * old partition table, has no such partition, and is left alone. */
void link_role_from_installer(void)
{
    const esp_partition_t *p = esp_partition_find_first(0x40, 0x00, "role");
    char b[64] = { 0 };
    if (!p || esp_partition_read(p, 0, b, sizeof b - 1) != ESP_OK) return;
    if (strncmp(b, "DAROLE1 ", 8)) return;   /* blank (0xFF) or not ours */
    char *nl = strchr(b, '\n');
    if (nl) *nl = 0;
    /* From 0.9.1 the record also names the board: "DAROLE1 a 23 24 board=xiao".
     * Firmware before that reads the role and ignores the rest. */
    char *bd = nl ? strstr(b, " board=") : NULL;
    if (bd) {
        *bd = 0;
        if (!board_set(bd + 7)) ESP_LOGW(TAG, "the installer named an unknown board \"%s\"", bd + 7);
    }
    if (nl && link_cfg_set(b + 8)) ESP_LOGI(TAG, "role from the installer: link %s", b + 8);
    else ESP_LOGW(TAG, "the installer's role record isn't valid; ignoring it");
    esp_partition_erase_range(p, 0, p->size);
}

/* ---- Framing ------------------------------------------------------------- */

static uint16_t crc16(uint16_t crc, const uint8_t *p, size_t n)
{
    while (n--) {
        crc ^= (uint16_t)*p++ << 8;
        for (int i = 0; i < 8; i++) crc = crc & 0x8000 ? (crc << 1) ^ 0x1021 : crc << 1;
    }
    return crc;
}

static void send_frame(uint8_t type, const void *payload, uint16_t len)
{
    uint8_t hdr[5] = { SYNC0, SYNC1, type, len & 0xFF, len >> 8 };
    uint16_t c = crc16(0xFFFF, hdr + 2, 3);
    c = crc16(c, payload, len);
    uint8_t tail[2] = { c & 0xFF, c >> 8 };
    xSemaphoreTake(s_tx_mux, portMAX_DELAY);
    uart_write_bytes(LINK_UART, hdr, sizeof hdr);
    if (len) uart_write_bytes(LINK_UART, payload, len);
    uart_write_bytes(LINK_UART, tail, sizeof tail);
    s_tx_frames++;
    xSemaphoreGive(s_tx_mux);
}

static void uart_init(void)
{
    uart_config_t u = {
        .baud_rate = LINK_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    s_tx_mux = xSemaphoreCreateMutex();
    /* A's TX buffer stays small (its RAM is needed for TLS): an update just
     * waits for the wire, which it does anyway between chunks. */
    uart_driver_install(LINK_UART, 4096, s_link.role == LINK_A ? 256 : 8192, 0, NULL, 0);
    uart_param_config(LINK_UART, &u);
    uart_set_pin(LINK_UART, s_link.tx, s_link.rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
}

/* ---- Board B: stream captures to the partner ----------------------------- */

static void rx_byte(uint8_t b);

/* Update, receiving side. Runs in b_task, which also parses the link. */
static esp_ota_handle_t s_oh;
static const esp_partition_t *s_opart;
static bool s_oactive, s_opaused;
static uint32_t s_osize, s_onext;
static uint8_t s_osha[32];
static int64_t s_olast_us, s_trial_until;

static void ota_ack(uint8_t stage, uint8_t code)
{
    ota_ack_t a = { .stage = stage, .code = code, .next = s_onext };
    send_frame(FR_OTA_ACK, &a, sizeof a);
}

static void ota_stop(const char *why)
{
    if (s_oactive) esp_ota_abort(s_oh);
    s_oactive = false;
    if (s_opaused) capture_run();
    s_opaused = false;
    ESP_LOGW(TAG, "update from board A stopped: %s; still running %s", why, FW_VERSION);
}

static void ota_rx(uint8_t type, const uint8_t *p, uint16_t len)
{
    s_olast_us = esp_timer_get_time();
    if (type == FR_OTA_BEGIN && len == sizeof(ota_begin_t)) {
        ota_begin_t b;
        memcpy(&b, p, sizeof b);
        if (s_oactive) esp_ota_abort(s_oh);   /* A started over */
        s_oactive = false;
        s_onext = 0;
        s_opart = esp_ota_get_next_update_partition(NULL);
        if (!s_opart || !b.size || b.size > s_opart->size) {
            ota_ack(FR_OTA_BEGIN, OTA_ERR_SIZE);
            return;
        }
        if (!s_opaused) capture_pause();      /* the link and the CPU are the update's now */
        s_opaused = true;
        if (esp_ota_begin(s_opart, OTA_WITH_SEQUENTIAL_WRITES, &s_oh) != ESP_OK) {
            ota_ack(FR_OTA_BEGIN, OTA_ERR_BEGIN);
            ota_stop("couldn't start writing the spare slot");
            return;
        }
        s_oactive = true;
        s_osize = b.size;
        memcpy(s_osha, b.sha, sizeof s_osha);
        ESP_LOGI(TAG, "update from board A: receiving %.24s, %lu bytes, into %s (Wi-Fi capture paused)",
                 b.fw, (unsigned long)b.size, s_opart->label);
        ota_ack(FR_OTA_BEGIN, OTA_OK);
    } else if (type == FR_OTA_DATA) {
        uint32_t off;
        if (!s_oactive || len <= 4) {
            ota_ack(FR_OTA_DATA, OTA_ERR_NOSESSION);
            return;
        }
        memcpy(&off, p, 4);
        uint16_t n = len - 4;
        if (off != s_onext) {                 /* a repeat (our answer was lost) or a gap */
            ota_ack(FR_OTA_DATA, off + n == s_onext ? OTA_OK : OTA_RESYNC);
            return;
        }
        if (off + n > s_osize || esp_ota_write(s_oh, p + 4, n) != ESP_OK) {
            ota_ack(FR_OTA_DATA, OTA_ERR_WRITE);
            ota_stop("couldn't write the spare slot");
            return;
        }
        s_onext += n;
        ota_ack(FR_OTA_DATA, OTA_OK);
    } else if (type == FR_OTA_END) {
        if (!s_oactive) {
            ota_ack(FR_OTA_END, OTA_ERR_NOSESSION);
            return;
        }
        if (s_onext != s_osize) {
            ota_ack(FR_OTA_END, OTA_ERR_INCOMPLETE);
            ota_stop("the image was incomplete");
            return;
        }
        s_oactive = false;                    /* esp_ota_end frees the handle either way */
        uint8_t sha[32];
        if (esp_ota_end(s_oh) != ESP_OK) {
            ota_ack(FR_OTA_END, OTA_ERR_VERIFY);
            /* From 0.9.3 this includes the signature: the image must be signed
             * with the same key as the firmware running here. */
            ota_stop("the image failed its check: unsigned, signed with a key this board doesn't trust, or damaged");
        } else if (esp_partition_get_sha256(s_opart, sha) != ESP_OK || memcmp(sha, s_osha, sizeof sha)) {
            ota_ack(FR_OTA_END, OTA_ERR_MISMATCH);
            ota_stop("the copy doesn't match board A's");
        } else if (esp_ota_set_boot_partition(s_opart) != ESP_OK) {
            ota_ack(FR_OTA_END, OTA_ERR_BOOT);
            ota_stop("couldn't switch slots");
        } else {
            ota_ack(FR_OTA_END, OTA_OK);
            ESP_LOGI(TAG, "update from board A checked and matches; restarting into %s", s_opart->label);
            uart_wait_tx_done(LINK_UART, pdMS_TO_TICKS(500));
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }
    } else if (type == FR_OTA_ABORT) {
        if (s_oactive || s_opaused) ota_stop("board A cancelled it");
    }
}

/* Everything B receives comes from A, so any good frame proves A is there. */
static void b_handle(uint8_t type, const uint8_t *p, uint16_t len)
{
    if (s_trial_until) {
        s_trial_until = 0;
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "board A answered: keeping %s in %s", FW_VERSION, fw_slot());
    }
    if (type == FR_LED && len == 1) led_set_enabled(p[0] != 0, false);
    else if (type >= FR_OTA_BEGIN && type <= FR_OTA_ABORT) ota_rx(type, p, len);
}

static void b_task(void *arg)
{
    static uint8_t buf[EVT_MAX];
    int64_t next_status = 0;
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    for (;;) {
        uint8_t in[128];
        int got;
        while ((got = uart_read_bytes(LINK_UART, in, sizeof in, 0)) > 0)
            for (int i = 0; i < got; i++) rx_byte(in[i]);
        size_t len;
        uint8_t *it = capture_take(&len);
        if (it) {
            if (len <= sizeof buf) {
                memcpy(buf, it, len);         /* capture time on this board's clock */
                capture_return(it, len);
                send_frame(FR_EVENT, buf, len);
            } else {
                capture_return(it, len);
            }
        } else {
            vTaskDelay(s_oactive ? 1 : pdMS_TO_TICKS(20));   /* answer chunks quickly */
        }
        int64_t now = esp_timer_get_time();
        if (s_oactive && now - s_olast_us > OTA_IDLE_US) ota_stop("board A went quiet");
        if (s_trial_until && now > s_trial_until) {
            ESP_LOGE(TAG, "board A never answered the new firmware; going back to the previous one");
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_ota_mark_app_invalid_rollback_and_reboot();
        }
        if (now >= next_status) {
            capture_stats_t cs;
            capture_stats(&cs);
            link_status_t st = {
                .now_us = now, .uptime_s = now / 1000000, .events = cs.events, .dropped = cs.dropped,
                .mgmt = cs.mgmt, .tracks = cs.camps, .tracking = capture_camping(),
            };
            memcpy(st.mac, mac, 6);
            strlcpy(st.fw, FW_VERSION, sizeof st.fw);
            strlcpy(st.slot, fw_slot(), sizeof st.slot);
            strlcpy(st.build, fw_build(), sizeof st.build);
            send_frame(FR_STATUS, &st, sizeof st);
            next_status = now + STATUS_EVERY_US;
        }
    }
}

void link_b_start(const link_cfg_t *c)
{
    s_link = *c;
    uart_init();
    /* No network to join: just the radio, for capture. */
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_mode(WIFI_MODE_NULL);
    ESP_ERROR_CHECK(esp_wifi_start());
#if SOC_WIFI_SUPPORT_5G
    esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
#endif
    capture_set_mode(CAPTURE_WIFI_ONLY);
    capture_init();
    capture_run();
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
        st == ESP_OTA_IMG_PENDING_VERIFY) {
        s_trial_until = esp_timer_get_time() + OTA_TRIAL_US;
        ESP_LOGW(TAG, "%s in %s is on trial: kept once board A answers, otherwise the previous "
                 "firmware comes back", FW_VERSION, fw_slot());
    }
    xTaskCreate(b_task, "link_tx", 6144, NULL, 5, NULL);   /* the update's flash calls need room */
    ESP_LOGI(TAG, "link role B: sweeping Wi-Fi, streaming to the partner on TX GPIO%u / RX GPIO%u",
             c->tx, c->rx);
}

/* ---- Board A: receive the partner's captures ----------------------------- */

/* The partner's clock on ours. Every message of a frame carries the same
 * capture time, so a frame keeps one stamp however the link groups its bytes.
 * The offset is the smallest "our time minus theirs" seen: that sample waited
 * least in the link. It creeps up slowly so clock drift can't leave it stale,
 * and a jump of more than a second means the partner restarted. */
#define CLOCK_CREEP_US_PER_S 50
static int64_t s_clock_off;
static int64_t s_clock_seen_us;

static void clock_sample(int64_t partner_us)
{
    int64_t now = esp_timer_get_time(), off = now - partner_us;
    if (!s_clock_seen_us || off - s_clock_off > 1000000LL) {
        s_clock_off = off;
    } else {
        s_clock_off += (now - s_clock_seen_us) * CLOCK_CREEP_US_PER_S / 1000000;
        if (off < s_clock_off) s_clock_off = off;
    }
    s_clock_seen_us = now;
}

static QueueHandle_t s_ota_q;               /* B's answers, for ota_task */

static void a_handle(uint8_t type, const uint8_t *p, uint16_t len)
{
    if (s_link.role == LINK_B) {
        b_handle(type, p, len);
    } else if (type == FR_OTA_ACK && len == sizeof(ota_ack_t)) {
        ota_ack_t a;
        memcpy(&a, p, sizeof a);
        if (s_ota_q) xQueueSend(s_ota_q, &a, 0);
    } else if (type == FR_EVENT && len >= sizeof(evt_hdr_t)) {
        evt_hdr_t h;
        memcpy(&h, p, sizeof h);
        if (h.len != len - sizeof h) return;
        clock_sample(h.us);
        h.us += s_clock_off;
        capture_inject(&h, p + sizeof h);
        s_rx_events++;
    } else if (type == FR_STATUS && len >= LINK_STATUS_MIN) {
        /* A partner on another version may send a shorter or longer status. */
        uint32_t was_up = s_partner.uptime_s;
        memset(&s_partner, 0, sizeof s_partner);
        memcpy(&s_partner, p, len < sizeof s_partner ? len : sizeof s_partner);
        s_partner.fw[sizeof s_partner.fw - 1] = 0;
        s_partner.slot[sizeof s_partner.slot - 1] = 0;
        s_partner.build[sizeof s_partner.build - 1] = 0;
        clock_sample(s_partner.now_us);
        if (!s_partner_us) ESP_LOGI(TAG, "partner board %02x:%02x:%02x:%02x:%02x:%02x online (%.24s)",
                                    s_partner.mac[0], s_partner.mac[1], s_partner.mac[2],
                                    s_partner.mac[3], s_partner.mac[4], s_partner.mac[5], s_partner.fw);
        else if (s_partner.uptime_s < was_up)
            ESP_LOGI(TAG, "partner restarted: %.24s, slot %s, build %s", s_partner.fw,
                     s_partner.slot[0] ? s_partner.slot : "?", s_partner.build[0] ? s_partner.build : "?");
        s_partner_us = esp_timer_get_time();
        s_rx_status++;
    }
}

/* Frame parser, one byte at a time; both boards receive now. */
static void rx_byte(uint8_t b)
{
    static enum { S_SYNC0, S_SYNC1, S_TYPE, S_LEN0, S_LEN1, S_PAY, S_CRC0, S_CRC1 } st = S_SYNC0;
    static uint8_t pay[FR_MAX], type, crc_lo;
    static uint16_t len, got;
    switch (st) {
    case S_SYNC0: if (b == SYNC0) st = S_SYNC1; break;
    case S_SYNC1: st = b == SYNC1 ? S_TYPE : (b == SYNC0 ? S_SYNC1 : S_SYNC0); break;
    case S_TYPE:  type = b; st = S_LEN0; break;
    case S_LEN0:  len = b; st = S_LEN1; break;
    case S_LEN1:
        len |= (uint16_t)b << 8;
        got = 0;
        if (len > FR_MAX) { s_oversize++; st = S_SYNC0; }
        else st = len ? S_PAY : S_CRC0;
        break;
    case S_PAY:
        pay[got++] = b;
        if (got == len) st = S_CRC0;
        break;
    case S_CRC0:  crc_lo = b; st = S_CRC1; break;
    case S_CRC1: {
        uint8_t hd[3] = { type, len & 0xFF, len >> 8 };
        uint16_t c = crc16(crc16(0xFFFF, hd, 3), pay, len);
        if (c == (uint16_t)(crc_lo | b << 8)) a_handle(type, pay, len);
        else s_crc_errors++;
        st = S_SYNC0;
        break;
    }
    }
}

void link_send_led(bool on)
{
    uint8_t v = on;
    send_frame(FR_LED, &v, 1);
}

/* ---- Board A: update the partner with this board's firmware -------------- */

static volatile bool s_ota_busy;
static volatile uint32_t s_ota_done, s_ota_total;
static char s_ota_result[120];

static bool ota_wait(uint8_t stage, ota_ack_t *a, int ms)
{
    int64_t end = esp_timer_get_time() + ms * 1000LL;
    for (;;) {
        int64_t left = end - esp_timer_get_time();
        if (left <= 0) return false;
        if (xQueueReceive(s_ota_q, a, pdMS_TO_TICKS(left / 1000) + 1) == pdTRUE && a->stage == stage)
            return true;
    }
}

/* From 0.9.3 releases are signed: after the image, padded to a 4 KB boundary,
 * comes a 4 KB signature sector. esp_image_get_metadata's length stops before
 * it, and the partner checks the signature, so send it too when it's there. */
static uint32_t image_len_with_sig(const esp_partition_t *p, uint32_t len)
{
    uint32_t sig = (len + 4095) & ~4095u;
    uint8_t magic = 0;
    if (sig + 4096 <= p->size && esp_partition_read(p, sig, &magic, 1) == ESP_OK && magic == 0xE7)
        return sig + 4096;
    return len;
}

/* Set when the partner refuses this firmware's signature. Trying again can't
 * help (it trusts another key) and each try stops its Wi-Fi capture, so
 * auto_update leaves it alone until this board restarts. */
static bool s_partner_refused;

static void ota_task(void *arg)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_partition_pos_t pos = { .offset = run->address, .size = run->size };
    esp_image_metadata_t md;
    ota_begin_t b = { 0 };
    ota_ack_t a;
    uint8_t *buf = NULL;
    const char *fail = NULL;
    char why[64];
    bool started = false;
    int64_t t0 = esp_timer_get_time();

    if (!link_partner_alive()) { fail = "the partner isn't answering"; goto out; }
    if (esp_image_get_metadata(&pos, &md) != ESP_OK || esp_partition_get_sha256(run, b.sha) != ESP_OK) {
        fail = "couldn't read this board's own firmware";
        goto out;
    }
    b.size = image_len_with_sig(run, md.image_len);
    strlcpy(b.fw, FW_VERSION, sizeof b.fw);
    s_ota_total = b.size;
    s_ota_done = 0;
    ESP_LOGI(TAG, "update: sending %s from %s (%lu bytes, build %s) to the partner",
             FW_VERSION, run->label, (unsigned long)b.size, fw_build());
    xQueueReset(s_ota_q);
    bool ok = false;
    for (int i = 0; i < 3 && !ok; i++) {
        send_frame(FR_OTA_BEGIN, &b, sizeof b);
        ok = ota_wait(FR_OTA_BEGIN, &a, 10000);
    }
    started = true;
    if (!ok) { fail = "the partner didn't answer the start"; goto out; }
    if (a.code != OTA_OK) { fail = a.code < sizeof OTA_CODE / sizeof *OTA_CODE ? OTA_CODE[a.code] : "?"; goto out; }
    if (!(buf = malloc(4 + OTA_CHUNK))) { fail = "out of memory"; goto out; }

    uint32_t off = 0;
    int misses = 0, tenth = 0;
    while (off < b.size) {
        uint16_t n = b.size - off < OTA_CHUNK ? b.size - off : OTA_CHUNK;
        memcpy(buf, &off, 4);
        if (esp_partition_read(run, off, buf + 4, n) != ESP_OK) { fail = "couldn't read this board's flash"; goto out; }
        send_frame(FR_OTA_DATA, buf, 4 + n);
        if (!ota_wait(FR_OTA_DATA, &a, 2000)) {
            if (++misses > 10) {
                snprintf(why, sizeof why, "the partner stopped answering at %lu of %lu bytes",
                         (unsigned long)off, (unsigned long)b.size);
                fail = why;
                goto out;
            }
            continue;                         /* send the same chunk again */
        }
        if (a.code != OTA_OK && a.code != OTA_RESYNC) {
            fail = a.code < sizeof OTA_CODE / sizeof *OTA_CODE ? OTA_CODE[a.code] : "?";
            goto out;
        }
        if (a.next > b.size) { fail = "out of step with the partner"; goto out; }
        misses = a.next == off + n ? 0 : misses + 1;
        if (misses > 10) { fail = "kept falling out of step with the partner"; goto out; }
        off = a.next;
        s_ota_done = off;
        if ((uint64_t)off * 10 / b.size > (uint64_t)tenth) {
            tenth = (uint64_t)off * 10 / b.size;
            ESP_LOGI(TAG, "update: %d%% (%lu of %lu bytes)", tenth * 10, (unsigned long)off, (unsigned long)b.size);
        }
    }
    send_frame(FR_OTA_END, NULL, 0);
    if (!ota_wait(FR_OTA_END, &a, 30000)) { fail = "the partner didn't confirm the finished image"; goto out; }
    if (a.code == OTA_ERR_VERIFY) s_partner_refused = true;
    if (a.code != OTA_OK) { fail = a.code < sizeof OTA_CODE / sizeof *OTA_CODE ? OTA_CODE[a.code] : "?"; goto out; }
    started = false;                          /* nothing left open on B */
out:
    if (fail) {
        if (started) send_frame(FR_OTA_ABORT, NULL, 0);
        snprintf(s_ota_result, sizeof s_ota_result, "failed: %s", fail);
        ESP_LOGE(TAG, "update: %s", s_ota_result);
    } else {
        snprintf(s_ota_result, sizeof s_ota_result, "partner checked %lu bytes in %.0f s and is restarting into them",
                 (unsigned long)b.size, (esp_timer_get_time() - t0) / 1e6);
        ESP_LOGI(TAG, "update: %s", s_ota_result);
    }
    free(buf);
    s_ota_busy = false;
    vTaskDelete(NULL);
}

bool link_ota_busy(void) { return s_ota_busy; }

void link_ota_start(void)
{
    if (s_link.role != LINK_A) {
        printf("link ota: only board A sends updates\n");
        return;
    }
    if (s_ota_busy) {
        printf("link ota: already sending\n");
        return;
    }
    if (!s_ota_q && !(s_ota_q = xQueueCreate(4, sizeof(ota_ack_t)))) {
        printf("link ota: out of memory\n");
        return;
    }
    s_ota_busy = true;
    s_ota_result[0] = 0;
    if (xTaskCreate(ota_task, "link_ota", 4608, NULL, 4, NULL) != pdPASS) {
        s_ota_busy = false;
        printf("link ota: out of memory\n");
    }
}

/* B always runs A's firmware: when its build differs, A sends its own. A
 * owner only ever installs board A; B follows by itself. The first try waits
 * for the pair to settle, and a failure waits before trying again, so a
 * partner that can't take an update isn't kept blind on Wi-Fi. */
#define AUTO_SETTLE_US  30000000LL
#define AUTO_RETRY_US   600000000LL

static void auto_update(int64_t now)
{
    static int64_t next_try;
    static bool told_old;
    if (s_ota_busy || !link_partner_alive()) return;
    if (!next_try) next_try = now + AUTO_SETTLE_US;
    if (now < next_try) return;
    if (!s_partner.build[0]) {               /* before 0.8.0: can't receive an update */
        if (!told_old) ESP_LOGW(TAG, "partner runs %.24s, too old to update over the link; "
                                "install it by USB once", s_partner.fw);
        told_old = true;
        return;
    }
    if (!strcmp(s_partner.build, fw_build())) return;
    if (fwupdate_on_trial()) return;          /* pass it on only once this board keeps it */
    if (s_partner_refused) {
        static bool told_refused;
        if (!told_refused) ESP_LOGW(TAG, "partner refused this firmware's signature; it trusts a different "
                                    "signing key. Install board B once by USB from the install page");
        told_refused = true;
        return;
    }
    ESP_LOGI(TAG, "partner runs %.24s build %s, this board %s build %s: updating it to match",
             s_partner.fw, s_partner.build, FW_VERSION, fw_build());
    next_try = now + AUTO_RETRY_US;
    link_ota_start();
}

static void a_task(void *arg)
{
    uint8_t chunk[256];
    int64_t next_led = 0;
    for (;;) {
        int n = uart_read_bytes(LINK_UART, chunk, sizeof chunk, pdMS_TO_TICKS(10));
        for (int i = 0; i < n; i++) rx_byte(chunk[i]);
        led_note_partner(link_partner_alive());
        /* Repeat it, so a partner that restarted catches up. */
        int64_t now = esp_timer_get_time();
        if (now >= next_led) {
            link_send_led(led_enabled());
            next_led = now + 10000000LL;
        }
        auto_update(now);
    }
}

void link_a_start(const link_cfg_t *c)
{
    s_link = *c;
    uart_init();
    xTaskCreate(a_task, "link_rx", 4096, NULL, 6, NULL);
    ESP_LOGI(TAG, "link role A: receiving the partner's Wi-Fi captures on RX GPIO%u (TX GPIO%u)",
             c->rx, c->tx);
}

bool link_partner(link_status_t *out, int64_t *age_us)
{
    if (!s_partner_us) return false;
    *out = s_partner;
    *age_us = esp_timer_get_time() - s_partner_us;
    return true;
}

bool link_partner_alive(void)
{
    return s_partner_us && esp_timer_get_time() - s_partner_us < PARTNER_TIMEOUT_US;
}

void link_print_status(void)
{
    if (s_link.role == LINK_OFF) {
        printf("link     off (single board)\n");
        return;
    }
    printf("link     role %s, TX GPIO%u, RX GPIO%u, %lu frames sent, %lu events + %lu status received, "
           "%lu bad CRC, %lu oversize\n", ROLE_NAME[s_link.role], s_link.tx, s_link.rx,
           (unsigned long)s_tx_frames, (unsigned long)s_rx_events, (unsigned long)s_rx_status,
           (unsigned long)s_crc_errors, (unsigned long)s_oversize);
    if (s_link.role == LINK_A) {
        if (!s_partner_us) {
            printf("partner  never heard from\n");
        } else {
            printf("partner  %02x:%02x:%02x:%02x:%02x:%02x %.24s (slot %s, build %s), last status %.1f s ago, "
                   "up %lu s, %lu events, %lu dropped, %s\n",
                   s_partner.mac[0], s_partner.mac[1], s_partner.mac[2], s_partner.mac[3],
                   s_partner.mac[4], s_partner.mac[5], s_partner.fw,
                   s_partner.slot[0] ? s_partner.slot : "?", s_partner.build[0] ? s_partner.build : "?",
                   (esp_timer_get_time() - s_partner_us) / 1e6, (unsigned long)s_partner.uptime_s,
                   (unsigned long)s_partner.events, (unsigned long)s_partner.dropped,
                   s_partner.tracking ? "TRACKING" : "sweeping");
        }
        if (s_ota_busy)
            printf("update   sending to the partner: %lu of %lu bytes\n",
                   (unsigned long)s_ota_done, (unsigned long)s_ota_total);
        else if (s_ota_result[0])
            printf("update   last: %s\n", s_ota_result);
    } else if (s_oactive) {
        printf("update   receiving from board A: %lu of %lu bytes into %s\n",
               (unsigned long)s_onext, (unsigned long)s_osize, s_opart->label);
    } else if (s_trial_until) {
        printf("update   on trial: waiting for board A to answer\n");
    }
}
