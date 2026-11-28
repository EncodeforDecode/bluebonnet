/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Info: version, codeplug, battery, and the receiver's live signal and noise figures. */
#include <stdio.h>
#include "audio.h"
#include "ui.h"

static uint32_t next_refresh;

static void draw(void)
{
    char line[40];
    const cp_header_t *h = cp_header();
    int y = 44, noise, floor;
    hal_radio_quality(&noise, &floor);
    #define ROW(...) do { snprintf(line, sizeof line, __VA_ARGS__); ui_line(y, 26, &font_s, line, ALIGN_LEFT, th->fg); y += 27; } while (0)
    ROW("%s %s", FW_NAME, FW_VERSION);
    ROW("Unit ID: %s", h->alias);
    ROW("Codeplug: %s", cp_from_store() ? "flash" : "built-in");
    ROW("Zones %d  Channels %d", h->n_zones, h->n_chans);
    ROW("Battery: %d%%", hal_battery_pct());
    ROW("Signal: %d dBm", app.rssi);
    ROW("Noise %d  (empty: %d)", noise, floor);
    ROW("Board: %s", hal_name());
    #undef ROW
}

static void enter(void)
{
    draw();
    ui_softkeys("", "", "Exit", false);
    next_refresh = hal_millis() + 1000;
}

static void tick(void)                          /* the live figures refresh once a second */
{
    if ((int32_t)(hal_millis() - next_refresh) < 0) return;
    next_refresh = hal_millis() + 1000;
    draw();
}

static void key(hal_key_t key, key_ev_t ev)
{
    if (ev == EV_PRESS && (key == K_RED || key == K_TOP || key == K_GREEN)) { audio_play(SND_SELECT); ui_home(); }
}

const screen_t scr_info = { "INFO", enter, key, 0, tick, 0 };
