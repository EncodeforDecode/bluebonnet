/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Home: zone, channel, frequency, one notice line, and the paged softkeys. */
#include <stdio.h>
#include <string.h>
#include "audio.h"
#include "bcast.h"
#include "tx.h"
#include "ui.h"
#include "trunk.h"
#include "trunkrx.h"
#include "p25cc.h"
#include "roam.h"
#include "codeplug.h"
#include "util.h"

#define ZONE_Y 50
#define CHAN_Y 88
#define FREQ_Y 148
#define NOTE_Y 190

/* Softkey pages: the left label belongs to the green bar, the right one to the red bar. */
typedef struct { const char *label; const screen_t *screen; void (*action)(void); } soft_t;
static void do_scan(void) { app_set_scan(!app.scanning); }
static void do_monitor(void) { app_set_monitor(!app.monitor); }
static const soft_t soft[][2] = {
    { { "Zone", &scr_zones, 0 },   { "Scan", 0, do_scan } },
    { { "Mon", 0, do_monitor },    { "Menu", &scr_menu, 0 } },
    { { "VFO", &scr_vfo, 0 },      { "Scope", &scr_scope, 0 } },
    { { "Rcnt", &scr_recent, 0 },  { "Tone", &scr_tonescan, 0 } },
    { { "GPS", &scr_gps, 0 },      { "Radio", &scr_bcast, 0 } },
    { { "P25", &scr_p25, 0 },      { "Info", &scr_info, 0 } },     /* Info is also "About" in the menu */
};
#define SOFT_PAGES (int)(sizeof soft / sizeof soft[0])
static int soft_page;

static void softkeys(void)
{
    ui_softkeys(soft[soft_page][0].label, "Chan", soft[soft_page][1].label, true);
}

static bool roaming(void) { return !app.direct && (app.chan_rec.flags & CP_FLAG_ROAM) && roam.on; }

/* The line under the channel name: the frequency, the talkgroup, or (roaming) the site. */
static void draw_tuned(void)
{
    char f[12], line[40];
    const font_t *font = &font_m;
    if (roaming()) {
        if (!roam.have) strcpy(line, cp_n_sites() ? "FINDING SITES" : "NO SITE TABLE");
        else if (!roam.locked) snprintf(line, sizeof line, "SEARCHING %s", roam.rec.name);
        else if (roam.dist_hm == ROAM_FAR) snprintf(line, sizeof line, "%s", roam.rec.name);
        else snprintf(line, sizeof line, "%s  %u km", roam.rec.name, (roam.dist_hm + 5u) / 10u);
        if (gfx_text_width(font, line) > UI_WIDTH) font = &font_s;
    } else if (!app.direct && (app.chan_rec.flags & CP_FLAG_TRUNK)) {
        if (CP_TRUNK_TG(&app.chan_rec)) snprintf(line, sizeof line, "P25  TG %u", CP_TRUNK_TG(&app.chan_rec));
        else strcpy(line, "P25  ANY TALKGROUP");
    } else if (app.tune_ok) {
        static const char *const mod[] = { "FM", "NFM", "AM" };
        fmt_freq(f, app.chan_rec.rx_hz);
        snprintf(line, sizeof line, "%s  %s", f, mod[app.chan_rec.mod % 3]);
    } else {
        strcpy(line, "OUT OF RANGE");
    }
    ui_line(FREQ_Y, 32, font, line, ALIGN_CENTER, roaming() && roam.locked ? th->fg : th->dim);
}

static void draw_channel(void)
{
    const font_t *cf = gfx_text_width(&font_l, app.chan_rec.name) <= UI_WIDTH ? &font_l : &font_m;
    ui_line(ZONE_Y, 34, &font_m, app.zone_rec.name, ALIGN_CENTER, th->fg);
    ui_line(CHAN_Y, 50, cf, app.chan_rec.name, ALIGN_CENTER, th->fg);
    draw_tuned();
}

static void draw_notice(void)
{
    char line[32];
    if (app.notice[0]) {
        ui_line(NOTE_Y, 28, &font_s, app.notice, ALIGN_CENTER, th->fg);
        return;
    }
    if (trunk.state != TRUNK_OFF) {
        char f[12];
        uint16_t color = th->dim;
        if (trunkrx.state >= TRUNKRX_HOLD && trunkrx.state <= TRUNKRX_PLAY) {
            /* on the voice channel and hearing the call: CLR once the call itself has said so, which is
             * when it is played */
            const char *mark = trunkrx.state == TRUNKRX_PLAY ? " CLR" : "";
            fmt_freq(f, trunkrx.hz);
            if (trunk.want_tg) snprintf(line, sizeof line, "REC  %s%s", f, mark);
            else snprintf(line, sizeof line, "REC %s%s", trunkrx.name, mark);
            color = th->rx;
        } else if (trunkrx.state == TRUNKRX_TAIL) {
            /* playing what was recorded: nothing is received meanwhile */
            snprintf(line, sizeof line, "PLAY  %s", trunkrx.name);
            color = th->fg;
        } else if (trunk.state == TRUNK_ACTIVE) {
            fmt_freq(f, trunk.hz);
            const char *mark = trunk.tdma ? " TDMA" : !trunk.enc_known ? "" : trunk.encrypted ? " ENC" : " CLR";
            if (trunk.want_tg) snprintf(line, sizeof line, "ACTIVE  %s%s", trunk.hz ? f : "", mark);
            else snprintf(line, sizeof line, "%s%s", trunk.name, mark);
            color = th->fg;
        } else if (trunk.state == TRUNK_IDLE) {
            snprintf(line, sizeof line, "LISTENING  %u/s", p25cc.rate);
        } else if (roaming()) {                             /* the site line says what is being tried */
            if (roam.fix) snprintf(line, sizeof line, "NEAREST %u SITES", roam.n);
            else snprintf(line, sizeof line, "NO GPS FIX  %u/%d", roam.have ? roam.site + 1u : 0u, cp_n_sites());
        } else {
            strcpy(line, "NO CONTROL CHANNEL");
        }
        ui_line(NOTE_Y, 28, &font_s, line, ALIGN_CENTER, color);
        return;
    }
    if (tx_active()) {
        static const char *const pw[] = { "LOW", "MID", "HIGH" };
        char f[12];
        fmt_freq(f, tx.freq_hz);
        snprintf(line, sizeof line, "TX  %s  %s", f, pw[tx.power % 3]);
        ui_line(NOTE_Y, 28, &font_s, line, ALIGN_CENTER, COL_RED);
        return;
    }
    if (app.direct) strcpy(line, "DIRECT FREQUENCY");
    else snprintf(line, sizeof line, "CH %d / %d", app.chan + 1, app.zone_rec.count);
    ui_line(NOTE_Y, 28, &font_s, line, ALIGN_CENTER, th->dim);
}

static void enter(void)
{
    draw_channel();
    draw_notice();
    softkeys();
}

static void update(uint32_t what)
{
    if (what & CH_CHANNEL) draw_channel();
    else if ((what & CH_NOTICE) && !app.direct && (app.chan_rec.flags & CP_FLAG_ROAM)) draw_tuned();    /* the site, its distance */
    if (what & (CH_NOTICE | CH_CHANNEL)) draw_notice();
}

static void press_soft(const soft_t *s)
{
    audio_play(SND_SELECT);
    if (s->action) s->action();
    if (s->screen) ui_show(s->screen);
}

static void key(hal_key_t key, key_ev_t ev)
{
    static bool top_long, side2_long;
    if (key == K_SIDE1) {                       /* momentary monitor */
        if (ev == EV_PRESS) app_set_monitor(true);
        if (ev == EV_RELEASE) app_set_monitor(false);
        return;
    }
    if (key == K_TOP) {                         /* orange button: tap = home, hold = emergency tone (local only) */
        if (ev == EV_PRESS) top_long = false;
        if (ev == EV_LONG) {
            top_long = true;
            audio_play(SND_EMERGENCY);
            app.emergency_until = hal_millis() + 3000;
            if (!app.emergency_until) app.emergency_until = 1;
            app_notice("EMERGENCY", 3000);
        }
        if (ev == EV_RELEASE && !top_long) {
            audio_play(SND_KEY);
            app_set_scan(false);
            app_set_monitor(false);
            soft_page = 0;
            softkeys();
        }
        return;
    }
    if (key == K_SIDE2) {                       /* tap = scan on / off; hold while scanning = skip this channel */
        if (ev == EV_PRESS) side2_long = false;
        if (ev == EV_LONG) {
            side2_long = true;
            if (app.scanning && app.chan < 256) {
                char text[24];
                app.scan_skip[app.chan >> 3] |= (uint8_t)(1u << (app.chan & 7));
                snprintf(text, sizeof text, "SKIP %s", app.chan_rec.name);
                audio_play(SND_CONFIRM);
                app_step_channel(1);            /* move on; the scan carries on from there */
                app_notice(text, 2000);
            } else {
                audio_play(SND_BONK);
            }
        }
        if (ev == EV_RELEASE && !side2_long) app_set_scan(!app.scanning);
        return;
    }
    if ((key == K_UP || key == K_DOWN) && (ev == EV_PRESS || ev == EV_REPEAT)) {
        audio_play(SND_SCROLL);
        app_step_channel(key == K_UP ? 1 : -1);
        return;
    }
    if (ev != EV_PRESS) return;
    switch (key) {
    case K_GREEN: press_soft(&soft[soft_page][0]); break;
    case K_RED:   press_soft(&soft[soft_page][1]); break;
    case K_STAR:
    case K_HASH:
        audio_play(SND_KEY);
        soft_page = (soft_page + (key == K_HASH ? 1 : SOFT_PAGES - 1)) % SOFT_PAGES;
        softkeys();
        break;
    case K_PTT: break;                               /* push-to-talk is read from the key itself, in tx.c */
    default:
        if (key >= K_1 && key <= K_9 && !app.direct) {   /* direct channel entry within the zone */
            if (app_select(app.zone, key - K_1)) audio_play(SND_KEY);
            else audio_play(SND_BONK);
        }
        break;
    }
}

const screen_t scr_home = { 0, enter, key, update, 0, 0 };
