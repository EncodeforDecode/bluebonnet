/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Activity log: which channels opened, when, for how long and how strong. RAM only: 24 entries of
 * 36 bytes. It follows radio_squelch_open(), not app.rx_open, so holding the monitor key on an
 * empty channel logs nothing. A channel that reopens within MERGE_MS (a dropout, or the next over
 * of the same conversation) extends its entry instead of starting a new one. */
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "console.h"
#include "feature.h"
#include "radio.h"
#include "recent.h"
#include "util.h"

#define MERGE_MS 3000

static recent_t entries[RECENT_MAX];
static uint8_t head, count;     /* head: where the next entry goes */
static uint16_t serial;

int recent_count(void) { return count; }
uint16_t recent_serial(void) { return serial; }

static recent_t *newest(int i)
{
    if (i < 0 || i >= count) return 0;
    return &entries[(head + RECENT_MAX - 1 - i) % RECENT_MAX];
}

const recent_t *recent_get(int i) { return newest(i); }

uint32_t recent_age_s(const recent_t *e)
{
    return e->flags & RECENT_LIVE ? 0 : (hal_millis() - e->end_ms) / 1000u;
}

void recent_clear(void)
{
    head = count = 0;           /* what is being received right now is logged afresh on the next pass */
    serial++;
}

void recent_set_unit(uint16_t unit_id, bool emergency)
{
    recent_t *e = newest(0);
    if (!e || !(e->flags & RECENT_LIVE)) return;
    e->unit_id = unit_id;
    e->flags |= RECENT_ID;
    if (emergency) e->flags |= RECENT_EMERGENCY;
}

static void tick(void)
{
    uint32_t now = hal_millis();
    recent_t *e = newest(0);
    bool live = e && (e->flags & RECENT_LIVE);

    if (!radio_squelch_open()) {
        if (live) { e->flags &= (uint8_t)~RECENT_LIVE; e->end_ms = now; }
        return;
    }
    if (!live) {
        /* During a dual-watch visit the channel being heard is the watch channel, not the selected one. */
        bool visit = radio_away() == RADIO_VISITING;
        int zone = visit ? app.watch_zone : app.direct ? RECENT_DIRECT : app.zone;
        int chan = visit ? app.watch_chan : app.direct ? 0 : app.chan;
        if (zone > RECENT_DIRECT) zone = RECENT_DIRECT;         /* more than a byte holds: go back by frequency */
        if (e && e->hz == app.chan_rec.rx_hz && e->zone == zone && e->chan == chan && now - e->end_ms <= MERGE_MS) {
            e->flags |= RECENT_LIVE;
        } else {
            e = &entries[head];
            head = (uint8_t)((head + 1) % RECENT_MAX);
            if (count < RECENT_MAX) count++;
            serial++;
            memset(e, 0, sizeof *e);
            e->hz = app.chan_rec.rx_hz;
            e->start_ms = now;
            e->zone = (uint8_t)zone;
            e->chan = (uint16_t)chan;
            e->peak = -128;
            e->flags = (uint8_t)(RECENT_LIVE | (app.chan_rec.mod % 3) << RECENT_MOD_SHIFT);
            str_copy(e->name, app.chan_rec.name, sizeof e->name);
        }
    }
    e->end_ms = now;
    int r = app.rssi < -128 ? -128 : app.rssi > 127 ? 127 : app.rssi;
    if (r > e->peak) e->peak = (int8_t)r;
}

/* recent | recent clear
 * Rows: = index zone chan freq age_s duration_ms peak_dbm unit-id "name"   (zone -1: direct frequency;
 * unit-id "-" if none, "!" appended for an emergency; age 0 and " live" after the id while still open) */
static bool console(char *line)
{
    if (!strcmp(line, "recent clear")) {
        recent_clear();
        console_printf("ok\r\n");
        return true;
    }
    if (strcmp(line, "recent")) return false;
    for (int i = 0; i < count; i++) {
        const recent_t *e = recent_get(i);
        char f[12], id[8] = "-";
        fmt_freq(f, e->hz);
        if (e->flags & RECENT_ID) snprintf(id, sizeof id, "%04X%s", e->unit_id, e->flags & RECENT_EMERGENCY ? "!" : "");
        console_printf("= %d %d %u %s %lu %lu %d %s%s \"%s\"\r\n", i, e->zone == RECENT_DIRECT ? -1 : e->zone, e->chan, f,
                       (unsigned long)recent_age_s(e), (unsigned long)(e->end_ms - e->start_ms), e->peak, id,
                       e->flags & RECENT_LIVE ? " live" : "", e->name);
    }
    console_printf("ok %d\r\n", count);
    return true;
}

const feature_t feat_recent = { "recent", 0, tick, console };
