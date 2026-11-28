/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* The battery, as the stock firmware looks after it [stock 0x08021BA4]: at 6.4 V and below a warning
 * every minute; below 6.1 V no transmitting (tx.c refuses at 5 % and below, which is 6.5 V); below 5.9 V,
 * for ten seconds running, the radio stops: the receiver holds still, scan and the trunk follower have
 * nothing to do, and a screen says to charge. It carries on by itself once the pack is back above 6.2 V
 * (on the charger). The stock firmware ends in an endless loop there; switching the radio off is the
 * owner's, as the knob is the power switch.
 *
 * Console: power     the voltage, the state and the warnings given */
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "audio.h"
#include "console.h"
#include "feature.h"
#include "radio.h"
#include "ui.h"

#define LOW_DV      64              /* 6.4 V: the warning */
#define EMPTY_DV    59              /* 5.9 V: stop ... */
#define BACK_DV     62              /* ... until 6.2 V */
#define EMPTY_MS    10000u          /* below EMPTY_DV this long (a transmission's sag is shorter) */
#define WARN_MS     60000u

static struct { bool empty; uint32_t below_since, next_warn, warnings, stops; } pw;

static void draw(void)
{
    char line[32];
    ui_line(UI_BODY_Y + 40, 40, &font_l, "BATTERY", ALIGN_CENTER, COL_RED);
    ui_line(UI_BODY_Y + 80, 40, &font_l, "EMPTY", ALIGN_CENTER, COL_RED);
    ui_line(UI_BODY_Y + 140, 26, &font_s, "Charge the radio,", ALIGN_CENTER, th->fg);
    ui_line(UI_BODY_Y + 166, 26, &font_s, "or switch it off.", ALIGN_CENTER, th->fg);
    snprintf(line, sizeof line, "%d.%d V", hal_battery_dv() / 10, hal_battery_dv() % 10);
    ui_line(UI_BODY_Y + 200, 26, &font_s, line, ALIGN_CENTER, th->dim);
    ui_softkeys("", "", "", false);
}

static void key(hal_key_t key, key_ev_t ev) { (void)key; (void)ev; }     /* nothing to do until it charges */

const screen_t scr_battery = { "BATTERY", draw, key, 0, 0, 0 };

static void stop(void)
{
    pw.empty = true;
    pw.stops++;
    app_set_scan(false);
    radio_hold(true);
    audio_play(SND_DENIED);
    ui_show(&scr_battery);
}

static void resume(void)
{
    pw.empty = false;
    radio_hold(false);
    radio_retune();
    ui_home();
    app_notice("BATTERY OK", 2000);
}

static void tick(void)
{
    uint32_t now = hal_millis();
    int dv = hal_battery_dv();
    if (pw.empty) {
        if (dv >= BACK_DV) resume();
        return;
    }
    if (dv < EMPTY_DV) {
        if (!pw.below_since) pw.below_since = now ? now : 1;
        else if (now - pw.below_since >= EMPTY_MS) { stop(); return; }
    } else {
        pw.below_since = 0;
    }
    if (dv <= LOW_DV && (int32_t)(now - pw.next_warn) >= 0 && ui_current() == &scr_home) {
        pw.next_warn = now + WARN_MS;
        pw.warnings++;
        audio_play(SND_BONK);
        app_notice("BATTERY LOW - CHARGE", 4000);
    }
}

static bool console(char *s)
{
    if (strcmp(s, "power")) return false;
    int dv = hal_battery_dv();
    console_printf("ok power dv=%d pct=%d state=%s warnings=%lu stops=%lu\r\n", dv, hal_battery_pct(),
                   pw.empty ? "empty" : dv <= LOW_DV ? "low" : "ok", (unsigned long)pw.warnings, (unsigned long)pw.stops);
    return true;
}

const feature_t feat_power = { "power", 0, tick, console };
