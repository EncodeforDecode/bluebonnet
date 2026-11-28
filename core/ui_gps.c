/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* GPS: status, position, grid locator, altitude, speed, course, UTC time and date. */
#include <stdio.h>
#include <string.h>
#include "audio.h"
#include "gps.h"
#include "ui.h"

#define LABEL_W 62
#define BIG_Y   40                  /* three tall rows: status, latitude, longitude */
#define BIG_H   31
#define ROW_Y   136                 /* then six short ones */
#define ROW_H   22
enum { R_STATUS, R_LAT, R_LON, R_GRID, R_ALT, R_SPEED, R_COURSE, R_TIME, R_DATE, R_COUNT };

/* A row is repainted only when its text or colour changed, so the once-a-second refresh touches
 * the clock and whatever else really moved, and nothing flickers. */
static uint32_t shown[R_COUNT];
static uint32_t next_refresh;
static uint8_t  shown_seq;
static bool     shown_power;

static bool changed(int r, const char *text, uint16_t fg)
{
    uint32_t sum = 2166136261u ^ fg;            /* FNV-1a: 4 bytes a row instead of a copy of its text */
    for (const char *p = text; *p; p++) sum = (sum ^ (uint8_t)*p) * 16777619u;
    if (sum == shown[r]) return false;
    shown[r] = sum;
    return true;
}

static void row(int r, const char *label, const char *value, uint16_t fg)
{
    bool big = r <= R_LON, first = !shown[r];
    int y = big ? BIG_Y + r * BIG_H : ROW_Y + (r - R_GRID) * ROW_H, h = big ? BIG_H : ROW_H;
    if (!changed(r, value, fg)) return;
    if (first) gfx_text_box(UI_MARGIN, y, LABEL_W, h, &font_s, label, ALIGN_LEFT, th->dim, th->bg);
    gfx_text_box(UI_MARGIN + LABEL_W, y, UI_WIDTH - LABEL_W, h, big ? &font_m : &font_s, value, ALIGN_RIGHT, fg, th->bg);
}

static void angle(char *out, size_t size, int32_t e6, char pos, char neg)   /* "97.74300 W" */
{
    uint32_t a = ((e6 < 0 ? (uint32_t)-e6 : (uint32_t)e6) + 5) / 10;
    snprintf(out, size, "%lu.%05lu %c", (unsigned long)(a / 100000u), (unsigned long)(a % 100000u), e6 < 0 ? neg : pos);
}

static void draw(void)
{
    static const char *const month[] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };
    static const char *const point[] = { "N", "NE", "E", "SE", "S", "SW", "W", "NW" };
    const gps_fix_t *g = &gps_fix;
    bool on = gps_powered(), live = on && g->valid;
    uint16_t fg = live ? th->fg : th->dim;      /* an old position is shown, but dim */
    char v[28], grid[7];

    shown_seq = g->seq;
    next_refresh = hal_millis() + 1000;
    if (on != shown_power || !shown[R_STATUS]) {
        shown_power = on;
        ui_softkeys(on ? "Off" : "On", "", "Exit", false);
    }

    if (!on) strcpy(v, "OFF");
    else if (live) snprintf(v, sizeof v, "FIX  %d sats", g->sats);
    else snprintf(v, sizeof v, "SEARCHING  %d sats", g->sats);
    if (changed(R_STATUS, v, live ? th->rx : th->dim))      /* no label: the status takes the whole width */
        ui_line(BIG_Y, BIG_H, gfx_text_width(&font_m, v) <= UI_WIDTH ? &font_m : &font_s, v, ALIGN_LEFT, live ? th->rx : th->dim);

    if (g->has_pos) angle(v, sizeof v, g->lat_e6, 'N', 'S'); else strcpy(v, "--.-----");
    row(R_LAT, "LAT", v, fg);
    if (g->has_pos) angle(v, sizeof v, g->lon_e6, 'E', 'W'); else strcpy(v, "---.-----");
    row(R_LON, "LON", v, fg);
    gps_grid(grid);
    row(R_GRID, "GRID", grid, fg);

    if (g->has_alt) {
        int32_t a = g->alt_dm < 0 ? -g->alt_dm : g->alt_dm;        /* below 600000 (gps.c), so the products fit */
        const char *sign = g->alt_dm < 0 ? "-" : "";
        snprintf(v, sizeof v, "%s%ld m  %s%ld ft", sign, (long)((a + 5) / 10), sign, (long)((a * 3281 + 5000) / 10000));
    } else strcpy(v, "--");
    row(R_ALT, "ALT", v, fg);

    if (live) {
        unsigned mph = (unsigned)((g->speed_dkn * 115078u + 50000u) / 100000u);    /* still in tenths; speed_dkn <= 9999 */
        snprintf(v, sizeof v, "%u.%u mph  %u.%u kn", mph / 10, mph % 10, g->speed_dkn / 10, g->speed_dkn % 10);
    } else strcpy(v, "--");
    row(R_SPEED, "SPEED", v, fg);

    if (live && g->has_course)
        snprintf(v, sizeof v, "%03d.%d deg  %s", g->course_ddeg / 10, g->course_ddeg % 10, point[(g->course_ddeg + 225) / 450 % 8]);
    else strcpy(v, "--");
    row(R_COURSE, "COURSE", v, fg);

    /* Time comes from the satellites long before a position does: it is live whenever the receiver is on. */
    if (g->has_time) snprintf(v, sizeof v, "%02d:%02d:%02d UTC", g->hour, g->min, g->sec); else strcpy(v, "--:--:--");
    row(R_TIME, "TIME", v, on ? th->fg : th->dim);
    if (g->has_date) snprintf(v, sizeof v, "%d %s 20%02d", g->day, month[(g->month - 1) % 12], g->year); else strcpy(v, "--");
    row(R_DATE, "DATE", v, on ? th->fg : th->dim);
}

static void enter(void)
{
    gps_screen_opened();
    memset(shown, 0, sizeof shown);             /* the body was cleared: every row is due */
    draw();
}

static void tick(void)
{
    if (gps_fix.seq != shown_seq || (int32_t)(hal_millis() - next_refresh) >= 0) draw();
}

static void key(hal_key_t key, key_ev_t ev)
{
    if (ev != EV_PRESS) return;
    if (key == K_GREEN) {
        audio_play(SND_CONFIRM);
        gps_set_power(!gps_powered());
        app.gps_on = gps_powered();
        app_settings_changed();
        draw();
    } else if (key == K_RED || key == K_TOP) {
        audio_play(SND_SELECT);
        ui_home();
    }
}

const screen_t scr_gps = { "GPS", enter, key, 0, tick, 0 };
