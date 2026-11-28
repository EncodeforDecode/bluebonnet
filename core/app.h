/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Application state shared by the receiver logic, the screens and the console. */
#ifndef APP_H
#define APP_H
#include "codeplug.h"
#include "hal.h"

#define FW_NAME    "Bluebonnet"
#define FW_ID      "bluebonnet"         /* first word of the console's "ping" reply: how the tools know us */
#define FW_VERSION "1.0.2"
#define DISCLAIMER_VERSION 1
/* PHASE2_VOICE: the AMBE+2 decoder (P25 Phase 2 voice) is built in. The published binaries are built without
 * it (make fw, tools/mkrelease.py: parts of AMBE+2 may still be patented), so they show and count Phase 2 calls
 * but do not play them; "make fw PHASE2_VOICE=1" builds it in. The simulator and the tests always have it. */
#ifndef PHASE2_VOICE
#define PHASE2_VOICE 1
#endif
#define P2_VOICE_ON() (PHASE2_VOICE && app.p2_voice)         /* raise it to show the disclaimer again on every radio (ui_disclaimer.c) */

typedef struct {
    /* selection */
    int       zone, chan;            /* indexes into the codeplug; chan is zone-relative */
    cp_zone_t zone_rec;
    cp_chan_t chan_rec;
    /* receiver */
    bool rx_open;                    /* audio is open on the current channel */
    bool monitor;                    /* squelch forced open */
    bool scanning;
    bool tune_ok;
    int  rssi;                       /* dBm */
    int  bars;                       /* signal bars shown, 0-4; 0 unless receiving */
    /* settings (persisted) */
    bool night;
    bool muted;
    uint8_t light;                   /* display timer: index into app_light_secs[] */
    uint8_t squelch;                 /* SQL_PER_CHANNEL, or 0-9 applied to every channel */
    uint8_t bright;                  /* backlight step 0-4 (4 = full) */
    uint8_t scan_hang;               /* seconds a scan stays on a channel after the signal drops */
    bool    watch_on;                /* dual watch: sample the watch channel in the background */
    uint16_t watch_zone, watch_chan;
    bool    wx_alert;                /* listen for the NOAA 1050 Hz alert tone on weather channels */
    bool    gps_on;                  /* GPS receiver powered */
    bool    show_enc;                /* trunked zones: also show calls known to be encrypted (default: ignore them) */
    bool    mdc_on;                  /* MDC1200 caller-ID decoding (programs the chip's data modem) */
    bool    tx_enable;               /* transmit allowed at all (core/txband.h; off until switched on in the menu) */
    bool    voice_soft;              /* levelled but not boosted (default: boosted, the loudest setting) */
    bool    voice_raw;               /* decoded speech as the talker sent it (default: levelled to one loudness, loud.c) */
    uint8_t tx_tot;                  /* time-out timer: index into tx_tot_secs[] */
    bool    busy_lock;               /* no transmitting while the channel's squelch is open (default on) */
    uint16_t roam_site;              /* roaming: the site that decoded last, + 1 (0: none), where the next walk starts */
    uint8_t  accepted;               /* the disclaimer version accepted on this radio (ui_disclaimer.c), 0: none */
    bool    p2_voice;                /* follow and play P25 Phase 2 (AMBE+2) calls: off unless switched on ("trunk p2 on") */
    /* not persisted */
    bool    locked;                  /* key lock (hold "*") */
    bool    direct;                  /* tuned to a directly entered frequency, not a codeplug channel */
    uint32_t step_hz;                /* rocker step in direct mode */
    bool    wx_alert_active;         /* an alert tone was heard: orange bar until acknowledged */
    uint8_t scan_skip[32];           /* channels of this zone locked out of scan until the zone changes */
    /* local emergency indication (orange bar) */
    uint32_t emergency_until;
    /* transient text line (PTT-ID / talkgroup pushed over the console, or notices) */
    char     notice[24];
    uint32_t notice_until;
} app_t;
extern app_t app;
#define SQL_PER_CHANNEL 0xFF
#define APP_LIGHT_STEPS 5
extern const uint8_t app_light_secs[APP_LIGHT_STEPS];   /* 0 = always on */

/* change bits: the screens redraw only what changed */
enum { CH_CHANNEL = 1, CH_RX = 2, CH_STATUS = 4, CH_NOTICE = 8, CH_THEME = 16, CH_ALL = 0xFF };
extern uint32_t app_changed;

void app_init(void);
void app_run_once(void);                       /* one main-loop pass */

bool app_select(int zone, int chan);           /* tunes; false if that entry does not exist */
bool app_tune_direct(uint32_t hz, uint8_t mod, uint16_t tone);   /* leave the codeplug and tune a frequency */
void app_step_channel(int dir);
void app_notice(const char *text, uint32_t ms);
void app_set_scan(bool on);
void app_set_monitor(bool on);
void app_reload_codeplug(void);
void app_settings_changed(void);               /* schedule a save */
#endif
