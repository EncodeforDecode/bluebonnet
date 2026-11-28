/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* MDC1200: show the caller's unit ID when a packet is decoded on the channel being received, and
 * tag the activity-log entry with it. A packet decoded while nothing is being received is noise
 * (the decoder runs on whatever the discriminator gives it) and is dropped. */
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "console.h"
#include "feature.h"
#include "radio.h"
#include "recent.h"

#define OP_EMERGENCY 0x00
#define OP_PTT_ID    0x01
#define ID_SHOW_MS   5000
#define EMERG_MS     10000      /* orange bar and notice for a received emergency */

static struct { uint16_t unit_id; uint8_t op, arg; bool seen; char name[CP_NAME]; } last;

static void tick(void)
{
    uint8_t op, arg;
    uint16_t id;
    char text[sizeof app.notice];
    if (!app.mdc_on) return;                            /* off by default: see app.h */
    if (!hal_mdc_poll(&op, &arg, &id)) return;          /* polled every pass, so a stale packet never waits */
    if (!radio_squelch_open() && !app.rx_open) return;
    last.unit_id = id;
    last.op = op;
    last.arg = arg;
    last.seen = true;
    memcpy(last.name, app.chan_rec.name, sizeof last.name);
    /* Other opcodes (radio check, status, selective call) carry the unit being called, not the
     * caller: they are kept for the console only. */
    if (op == OP_EMERGENCY) {
        snprintf(text, sizeof text, "EMERGENCY %04X", id);
        app_notice(text, EMERG_MS);
        app.emergency_until = hal_millis() + EMERG_MS;
        if (!app.emergency_until) app.emergency_until = 1;
        app_changed |= CH_STATUS;
        recent_set_unit(id, true);
    } else if (op == OP_PTT_ID) {
        snprintf(text, sizeof text, "ID %04X", id);
        app_notice(text, ID_SHOW_MS);
        recent_set_unit(id, false);
    }
}

/* mdc: the last packet seen while receiving. (The simulator's "mdc <op> <arg> <id>" injects one.) */
static bool console(char *line)
{
    if (strcmp(line, "mdc")) return false;
    if (!last.seen) console_printf("ok none\r\n");
    else console_printf("ok id=%04X op=%02X arg=%02X chan=\"%s\"\r\n", last.unit_id, last.op, last.arg, last.name);
    return true;
}

const feature_t feat_mdc = { "mdc", 0, tick, console };
