/*
 * Which board this firmware is on. One image runs on every supported board,
 * because board A updates board B with A's own image and a pair may be two
 * different models. What differs between boards (today only the status
 * light) comes from this table, keyed by a board id kept in NVS, so it
 * survives updates.
 *
 * The id is chosen in the browser installer and written with the role record
 * (link_role_from_installer); the console "board <id>" sets it too. A board
 * with no id is a KITC-A: every board installed before 0.9.1 was one.
 *
 * host/make_web.py reads this table to build the installer's board list:
 * keep one entry per line in the { "id", "name", ... } form.
 */
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

#include "node.h"

static const board_t BOARDS[] = {
    { "kitc-a", "ESP32-C5-KITC-A",            BOARD_LED_RGB,    27, false },
    { "xiao",   "Seeed Studio XIAO ESP32-C5", BOARD_LED_SINGLE, 27, true  },
    { "other",  "another ESP32-C5 board",     BOARD_LED_NONE,   -1, false },
};
#define DEFAULT_BOARD 0

static const board_t *s_board;

static const board_t *find(const char *id)
{
    for (size_t i = 0; i < sizeof BOARDS / sizeof BOARDS[0]; i++)
        if (!strcmp(id, BOARDS[i].id)) return &BOARDS[i];
    return NULL;
}

const board_t *board(void)
{
    if (s_board) return s_board;
    char id[16] = "";
    nvs_handle_t h;
    if (nvs_open("da", NVS_READONLY, &h) == ESP_OK) {
        size_t l = sizeof id;
        if (nvs_get_str(h, "board", id, &l) != ESP_OK) id[0] = 0;
        nvs_close(h);
    }
    s_board = id[0] ? find(id) : NULL;
    if (!s_board) s_board = &BOARDS[DEFAULT_BOARD];
    return s_board;
}

bool board_set(const char *id)
{
    const board_t *b = find(id);
    if (!b) return false;
    nvs_handle_t h;
    if (nvs_open("da", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_str(h, "board", b->id) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    if (ok) {
        s_board = b;
        ESP_LOGI(TAG, "board set to %s", b->name);
    }
    return ok;
}

void board_list(void)
{
    for (size_t i = 0; i < sizeof BOARDS / sizeof BOARDS[0]; i++)
        printf(" %s", BOARDS[i].id);
}
