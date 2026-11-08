/*
 * Remote ID capture, moved over from the c5probe test firmware: a Wi-Fi sweep
 * with camp-on-detection, plus BLE (legacy and BT5, both PHYs) in its own
 * slot. One radio does all of it, so the sweep only runs while the station
 * is disconnected; the run loop pauses it to upload.
 *
 * Events leave here already shaped the way the Pi feeders shape them, so the
 * payload bytes the server decodes are identical:
 *   wifi_beacon  a message pack is split into one event per message and a
 *                Location whose position is the "no fix yet" sentinel is
 *                dropped (wifi_feeder); a lone message keeps its counter
 *   wifi_nan     the whole action frame body
 *   ble          the service data after the 0xFFFA UUID; 25-27 byte legacy
 *                adverts use ble_feeder's strategies. A BT5 message pack
 *                (which the Pi can't receive) is one event with strategy "pack".
 */
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

#include "node.h"

#define RING_BYTES   (32 * 1024)
#define MAX_CH       178
#define BLE_MAX      255

typedef struct { uint8_t ch; uint16_t ms; } slot_t;   /* ch 0 = BLE */

/* BLE, ch6 (the 2.4 GHz social channel, 1 Hz beacons, so a long visit),
 * every 5 GHz channel the Pi plan covers including DFS, then the rest of
 * 2.4. About a 10.5 s rotation. */
static const slot_t PLAN[] = {
    { 0, 1000 }, { 6, 2000 },
    { 149, 300 }, { 153, 300 }, { 157, 300 }, { 161, 300 }, { 165, 300 },
    { 52, 300 }, { 56, 300 }, { 60, 300 }, { 64, 300 },
    { 100, 300 }, { 104, 300 }, { 108, 300 }, { 112, 300 }, { 116, 300 }, { 120, 300 },
    { 124, 300 }, { 128, 300 }, { 132, 300 }, { 136, 300 }, { 140, 300 }, { 144, 300 },
    { 1, 300 }, { 5, 300 }, { 9, 300 }, { 11, 300 },
};
#define PLAN_N (sizeof PLAN / sizeof PLAN[0])

#define CAMP_SIL_SOCIAL_US 6000000LL    /* 1 Hz social beacons need patience */
#define CAMP_SIL_OTHER_US  3000000LL    /* anything else beacons at >= 5 Hz */

static RingbufHandle_t s_ring;
static TaskHandle_t    s_task;
static EventGroupHandle_t s_flags;
#define PAUSED BIT0

static volatile bool    s_run;
static volatile uint8_t s_mode = CAPTURE_ALL;
static volatile uint8_t s_cur_ch;
static volatile int64_t s_tuned_us;
/* When each channel last carried a Wi-Fi Remote ID frame (written by the
 * Wi-Fi task, read by the scheduler). */
static int64_t s_rid_us[MAX_CH];
static bool s_promisc, s_ble_ready, s_ble_active;
static uint8_t s_own_addr_type;

static uint32_t s_events, s_dropped, s_ble_adv, s_mgmt, s_camps, s_unrecognised;
/* Bytes held in the ring. xRingbufferGetCurFreeSize() reports the largest
 * contiguous free block, which in a ring can be half the buffer when it is
 * empty, so it can't be used as a fill level. */
static int32_t s_used;
static int32_t s_queued;               /* events in the ring */

/* What one item really occupies: an 8-byte header, rounded to 4. */
static int32_t ring_cost(size_t n) { return (int32_t)(((n + 3) & ~3u) + 8); }

#define INC(x) __atomic_add_fetch(&(x), 1, __ATOMIC_RELAXED)

/* ---- Event ring ---------------------------------------------------------- */

static void push(const evt_hdr_t *h, const uint8_t *data)
{
    void capture_return(void *item, size_t len);
    uint8_t buf[sizeof(evt_hdr_t) + BLE_MAX];
    size_t n = h->len > BLE_MAX ? BLE_MAX : h->len;
    memcpy(buf, h, sizeof *h);
    ((evt_hdr_t *)buf)->len = n;
    memcpy(buf + sizeof *h, data, n);
    /* When the ring is full the OLDEST event makes room: if uploads are
     * failing, what the server will want first is what is happening now. */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (xRingbufferSend(s_ring, buf, sizeof *h + n, 0) == pdTRUE) {
            INC(s_events);
            led_note_detection();
            __atomic_add_fetch(&s_queued, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&s_used, ring_cost(sizeof *h + n), __ATOMIC_RELAXED);
            return;
        }
        size_t l;
        void *old = xRingbufferReceive(s_ring, &l, 0);
        if (!old) break;
        capture_return(old, l);
        INC(s_dropped);
    }
    INC(s_dropped);
}

void *capture_take(size_t *len) { return xRingbufferReceive(s_ring, len, 0); }
void capture_return(void *item, size_t len)
{
    vRingbufferReturnItem(s_ring, item);
    __atomic_sub_fetch(&s_used, ring_cost(len), __ATOMIC_RELAXED);
    __atomic_sub_fetch(&s_queued, 1, __ATOMIC_RELAXED);
}

int capture_fill_pct(void)
{
    return (int)(__atomic_load_n(&s_used, __ATOMIC_RELAXED) * 100 / RING_BYTES);
}

/* ---- Wi-Fi --------------------------------------------------------------- */

static const uint8_t ASTM_OUI[3] = { 0xFA, 0x0B, 0xBC };
static const uint8_t NAN_OUI[3]  = { 0x50, 0x6F, 0x9A };
static const uint8_t ODID_SVC[6] = { 0x88, 0x69, 0x19, 0x9D, 0x92, 0x09 };  /* sha256("org.opendroneid.remoteid")[:6] */

static void note_rid(uint8_t ch)
{
    if (ch < MAX_CH) __atomic_store_n(&s_rid_us[ch], esp_timer_get_time(), __ATOMIC_RELAXED);
}

/* wifi_feeder drops a Location/Vector its decoder returns nothing for: a
 * short message, or a position outside +-90/+-180 (the sentinel some
 * transmitters send until GPS locks). 0,0 is kept; it decodes to null. */
static bool keep_message(const uint8_t *m, int n)
{
    if (n < 2) return false;
    if ((m[0] >> 4) != 0x1) return true;
    if (n < 25) return false;
    int32_t lat, lon;
    memcpy(&lat, m + 5, 4);
    memcpy(&lon, m + 9, 4);
    return llabs((int64_t)lat) <= 900000000LL && llabs((int64_t)lon) <= 1800000000LL;
}

static void beacon_events(evt_hdr_t *h, const uint8_t *b, int n)
{
    const uint8_t *pack = NULL;
    int plen = 0;
    if (n >= 2 && (b[0] >> 4) != 0xF && (b[1] >> 4) == 0xF) { pack = b + 1; plen = n - 1; }  /* counter + pack */
    else if (n >= 1 && (b[0] >> 4) == 0xF)                  { pack = b;     plen = n;     }  /* pack, no counter */
    if (!pack) {
        /* A lone message: drop the counter byte and send the bare message.
         * The server only strips a counter that precedes a pack; left on, a
         * lone message decodes as the wrong type or with an empty ID. */
        const uint8_t *m = n >= 26 ? b + 1 : b;
        int ml = n >= 26 ? n - 1 : n;
        if (!keep_message(m, ml)) return;
        h->len = ml;
        push(h, m);
        return;
    }
    if (plen < 3) return;
    int size = pack[1], count = pack[2];
    for (int i = 0; i < count && size > 0; i++) {
        int off = 3 + i * size;
        if (off + size > plen) break;
        if (!keep_message(pack + off, size)) continue;
        h->len = size;
        push(h, pack + off);
    }
}

static void promisc_cb(void *buf, wifi_promiscuous_pkt_type_t type)
{
    if (type != WIFI_PKT_MGMT) return;
    const wifi_promiscuous_pkt_t *pkt = buf;
    const uint8_t *f = pkt->payload;
    int len = pkt->rx_ctrl.sig_len - 4;          /* FCS */
    uint8_t ch = s_cur_ch;
    INC(s_mgmt);
    if (len < 24) return;

    uint8_t subtype = (f[0] >> 4) & 0xF;
    const uint8_t *body = f + 24;
    int blen = len - 24;
    evt_hdr_t h = { .us = esp_timer_get_time(), .ch = ch, .rssi = pkt->rx_ctrl.rssi, .txp = 127 };
    memcpy(h.mac, f + 10, 6);

    if (subtype == 8) {
        for (int off = 12; off + 2 <= blen;) {
            uint8_t id = body[off], il = body[off + 1];
            if (off + 2 + il > blen) break;
            const uint8_t *info = body + off + 2;
            if (id == 221 && il >= 5 && memcmp(info, ASTM_OUI, 3) == 0 && info[3] == 0x0D) {
                h.radio = EV_BEACON;
                beacon_events(&h, info + 4, il - 4);
                note_rid(ch);
                return;
            }
            off += 2 + il;
        }
    } else if (subtype == 13 && blen >= 6 && body[0] == 4 &&
               memcmp(body + 2, NAN_OUI, 3) == 0 && body[5] == 0x13) {
        int lim = blen < 64 ? blen : 64;
        for (int i = 0; i + 6 <= lim; i++) {
            if (memcmp(body + i, ODID_SVC, 6) == 0) {
                h.radio = EV_NAN;
                h.len = blen;
                push(&h, body);
                note_rid(ch);
                return;
            }
        }
    }
}

static void tune(uint8_t ch)
{
    if (esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE) == ESP_OK) {
        s_cur_ch = ch;
        __atomic_store_n(&s_tuned_us, esp_timer_get_time(), __ATOMIC_RELAXED);
    }
}

static void set_promisc(bool on)
{
    if (s_promisc == on) return;
    esp_wifi_set_promiscuous(on);
    s_promisc = on;
    if (!on) s_cur_ch = 0;
}

/* ---- BLE ----------------------------------------------------------------- */

typedef struct { bool used; ble_addr_t addr; uint8_t sid; uint16_t len; uint8_t buf[BLE_MAX]; } frag_t;
static frag_t s_frag[4];

static void ble_parse(const struct ble_gap_ext_disc_desc *d, const uint8_t *data, int n)
{
    INC(s_ble_adv);
    for (int off = 0; off + 2 <= n;) {
        uint8_t l = data[off];
        if (l == 0 || off + 1 + l > n) break;
        const uint8_t *v = data + off + 2;
        int vl = l - 1;
        if (data[off + 1] == 0x16 && vl >= 3 && v[0] == 0xFA && v[1] == 0xFF) {
            const uint8_t *svc = v + 2;          /* what bleak calls the service data */
            int sl = vl - 2;
            evt_hdr_t h = { .us = esp_timer_get_time(), .radio = EV_BLE,
                            .rssi = d->rssi, .txp = d->tx_power, .len = sl,
                            .phy = (d->props & 0x10) ? 0 : d->prim_phy };
            for (int i = 0; i < 6; i++) h.mac[i] = d->addr.val[5 - i];
            if (sl == 27 && svc[0] == 0x0D)      { h.strat = STRAT_TAIL25_27; h.rid_off = 2; h.rid_len = 25; }
            else if (sl == 26 && svc[0] == 0x0D) { h.strat = STRAT_TAIL25_26; h.rid_off = 1; h.rid_len = 25; }
            else if (sl == 25)                   { h.strat = STRAT_RAW25;     h.rid_off = 0; h.rid_len = 25; }
            else if (sl >= 5 && svc[0] == 0x0D && (svc[2] >> 4) == 0xF) {
                h.strat = STRAT_PACK; h.rid_off = 2; h.rid_len = sl - 2;
            } else {
                INC(s_unrecognised);
                return;
            }
            push(&h, svc);
            return;
        }
        off += 1 + l;
    }
}

static int ble_gap_cb(struct ble_gap_event *ev, void *arg)
{
    if (ev->type != BLE_GAP_EVENT_EXT_DISC) return 0;
    const struct ble_gap_ext_disc_desc *d = &ev->ext_disc;

    /* data_status: 0 complete, 1 more to come, 2 truncated */
    frag_t *fr = NULL, *free_fr = NULL;
    for (int i = 0; i < 4; i++) {
        if (s_frag[i].used && s_frag[i].sid == d->sid && ble_addr_cmp(&s_frag[i].addr, &d->addr) == 0) {
            fr = &s_frag[i];
            break;
        }
        if (!s_frag[i].used && !free_fr) free_fr = &s_frag[i];
    }
    if (!fr) {
        if (d->data_status == 0) {
            ble_parse(d, d->data, d->length_data);
            return 0;
        }
        fr = free_fr ? free_fr : &s_frag[0];
        fr->used = true;
        fr->addr = d->addr;
        fr->sid = d->sid;
        fr->len = 0;
    }
    if (fr->len + d->length_data > BLE_MAX || d->data_status == 2) {
        fr->used = false;
        return 0;
    }
    memcpy(fr->buf + fr->len, d->data, d->length_data);
    fr->len += d->length_data;
    if (d->data_status == 0) {
        ble_parse(d, fr->buf, fr->len);
        fr->used = false;
    }
    return 0;
}

static void ble_start(void)
{
    if (!s_ble_ready || s_ble_active) return;
    /* Both PHYs, 60 ms interval and 30 ms window each: the controller
     * alternates, so the radio listens the whole slot. */
    struct ble_gap_ext_disc_params p = { .itvl = 96, .window = 48, .passive = 1 };
    if (ble_gap_ext_disc(s_own_addr_type, 0, 0, 0, 0, 0, &p, &p, ble_gap_cb, NULL) == 0)
        s_ble_active = true;
}

static void ble_stop(void)
{
    if (!s_ble_active) return;
    ble_gap_disc_cancel();
    s_ble_active = false;
}

static void ble_on_sync(void)
{
    ble_hs_id_infer_auto(0, &s_own_addr_type);
    s_ble_ready = true;
}

static void ble_host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ---- Scheduler ----------------------------------------------------------- */

/*
 * Sweep the plan until a Wi-Fi Remote ID frame turns up, then TRACK: keep a
 * short list of channels with live aircraft and give each one a turn, with
 * frequent peeks elsewhere so a newcomer is found quickly. The first version
 * camped on one channel until it went quiet; with two drones up at once
 * (2026-10-30) it caught 99% of one and none of the other. One radio has to
 * share. Finding an aircraft matters more than a high frame rate on one
 * already found, so about half the airtime goes to looking: a social channel
 * every 5 s, and all the others in about 24 s.
 */
#define MAX_ACTIVE       4
#define TRACK_MS         500          /* one turn on an active channel */
#define PEEK_EVERY_US    500000LL
#define SOCIAL_EVERY_US  5000000LL
#define PEEK_WIFI_MS     300          /* anything off-social beacons at >= 5 Hz */
#define PEEK_SOCIAL_MS   1000         /* ch6/149 may carry 1 Hz beacons */
#define PEEK_BLE_MS      600
#define BLE_EVERY_PEEKS  12

typedef struct { uint8_t ch; int64_t quiet_us; } active_t;

static active_t s_act[MAX_ACTIVE];
static volatile int s_n_act;

static bool social(uint8_t ch) { return ch == 6 || ch == 149; }

static bool is_active(uint8_t ch)
{
    for (int i = 0; i < s_n_act; i++)
        if (s_act[i].ch == ch) return true;
    return false;
}

static void activate(uint8_t ch)
{
    if (is_active(ch) || s_n_act >= MAX_ACTIVE) return;
    s_act[s_n_act++] = (active_t){ ch, 0 };
    INC(s_camps);
    ESP_LOGI(TAG, "tracking ch%u (%d active)", ch, s_n_act);
}

/* Listen on one channel (0 = BLE) for up to ms. True if a Wi-Fi Remote ID
 * frame arrived on it meanwhile. Stops early only when capture is paused. */
static bool listen(uint8_t ch, uint32_t ms)
{
    if (ch == 0) {
        set_promisc(false);
        ble_start();
    } else {
        ble_stop();
        set_promisc(true);
        if (s_cur_ch != ch) tune(ch);
    }
    int64_t start = esp_timer_get_time(), end = start + (int64_t)ms * 1000;
    while (s_run) {
        int64_t left = end - esp_timer_get_time();
        if (left <= 0) break;
        vTaskDelay(pdMS_TO_TICKS(left > 50000 ? 50 : (left + 999) / 1000));
    }
    if (ch == 0) return false;
    int64_t last = __atomic_load_n(&s_rid_us[ch], __ATOMIC_RELAXED);
    return last >= start && last >= __atomic_load_n(&s_tuned_us, __ATOMIC_RELAXED);
}

static void capture_task(void *arg)
{
    int idx = 0, turn = 0, peeks = 0;
    bool social_6 = false;
    int64_t next_peek = 0, next_social = 0;
    for (;;) {
        if (!s_run) {
            ble_stop();
            set_promisc(false);
            xEventGroupSetBits(s_flags, PAUSED);
            while (!s_run) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            xEventGroupClearBits(s_flags, PAUSED);
            /* The active list survives the pause: go straight back to the
             * aircraft being tracked rather than sweeping for them again. */
            next_peek = esp_timer_get_time() + PEEK_EVERY_US;
        }

        /* Board A of a two-board node: BLE all the time, alongside its
         * network connection; the partner does Wi-Fi. */
        if (s_mode == CAPTURE_BLE_ONLY) {
            set_promisc(false);
            ble_start();
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }

        if (s_n_act == 0) {
            slot_t sl = PLAN[idx];
            idx = (idx + 1) % PLAN_N;
            if (sl.ch == 0 && s_mode == CAPTURE_WIFI_ONLY) continue;
            if (listen(sl.ch, sl.ms)) activate(sl.ch);
            continue;
        }

        /* The social channels carry the most aircraft and may beacon at 1 Hz,
         * so they get their own long, frequent look. */
        if (esp_timer_get_time() >= next_social) {
            next_social = esp_timer_get_time() + SOCIAL_EVERY_US;
            social_6 = !social_6;
            uint8_t ch = social_6 ? 6 : 149;
            if (is_active(ch)) ch = social_6 ? 149 : 6;
            if (!is_active(ch)) {
                if (listen(ch, PEEK_SOCIAL_MS)) activate(ch);
                next_peek = esp_timer_get_time() + PEEK_EVERY_US;
                continue;
            }
        }

        if (esp_timer_get_time() >= next_peek) {
            uint8_t ch = 0;
            uint32_t ms = PEEK_BLE_MS;
            bool ble_peek = s_mode == CAPTURE_ALL && ++peeks % BLE_EVERY_PEEKS == 0;
            if (!ble_peek) {
                slot_t sl;
                do {
                    sl = PLAN[idx];
                    idx = (idx + 1) % PLAN_N;
                } while (sl.ch == 0 || social(sl.ch) || is_active(sl.ch));
                ch = sl.ch;
                ms = PEEK_WIFI_MS;
            }
            if (listen(ch, ms)) activate(ch);
            next_peek = esp_timer_get_time() + PEEK_EVERY_US;
            continue;
        }

        active_t *a = &s_act[turn++ % s_n_act];
        int64_t t0 = esp_timer_get_time();
        if (listen(a->ch, TRACK_MS)) {
            a->quiet_us = 0;
        } else if ((a->quiet_us += esp_timer_get_time() - t0) >=
                   (social(a->ch) ? CAMP_SIL_SOCIAL_US : CAMP_SIL_OTHER_US)) {
            /* Only time actually spent listening counts as silence. */
            ESP_LOGI(TAG, "stopped tracking ch%u (%d active)", a->ch, s_n_act - 1);
            *a = s_act[--s_n_act];
        }
    }
}

/* ---- Control ------------------------------------------------------------- */

void capture_init(void)
{
    s_ring = xRingbufferCreate(RING_BYTES, RINGBUF_TYPE_NOSPLIT);
    s_flags = xEventGroupCreate();
    xEventGroupSetBits(s_flags, PAUSED);

    wifi_promiscuous_filter_t filt = { .filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT };
    esp_wifi_set_promiscuous_filter(&filt);
    esp_wifi_set_promiscuous_rx_cb(promisc_cb);

    if (nimble_port_init() == ESP_OK) {
        ble_hs_cfg.sync_cb = ble_on_sync;
        nimble_port_freertos_init(ble_host_task);
    }
    xTaskCreate(capture_task, "capture", 4096, NULL, 6, &s_task);
}

/* Only while the station is disconnected: a connected station can't retune. */
void capture_run(void)
{
    s_run = true;
    xTaskNotifyGive(s_task);
}

/* Returns once the radio is released (BLE stopped, promiscuous off). */
void capture_pause(void)
{
    s_run = false;
    xTaskNotifyGive(s_task);
    xEventGroupWaitBits(s_flags, PAUSED, pdFALSE, pdTRUE, portMAX_DELAY);
}

bool capture_camping(void) { return s_n_act > 0; }

void capture_set_mode(int mode) { s_mode = mode; }

int capture_queued(void) { return __atomic_load_n(&s_queued, __ATOMIC_RELAXED); }

bool capture_ble_ready(void) { return s_ble_ready; }

void capture_inject(const evt_hdr_t *h, const uint8_t *data) { push(h, data); }

void capture_stats(capture_stats_t *s)
{
    s->events = s_events;
    s->dropped = s_dropped;
    s->ble_adv = s_ble_adv;
    s->mgmt = s_mgmt;
    s->camps = s_camps;
    s->unrecognised = s_unrecognised;
}
