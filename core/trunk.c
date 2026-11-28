/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* See trunk.h. Runs before the P25 monitor's own tick (order in features.c): a channel change retunes
 * the receiver, which the monitor takes as "someone else has it" and stops; coming first, this module
 * hands the receiver back to the monitor without losing what it has learned about the system.
 *
 * Which call to follow (tools/p25trunk.py's rules): a talkgroup the channel asks for, with a grant or an
 * update no older than FOLLOW_FRESH, whose last full grant said "not encrypted" (an update alone does not
 * say), on a channel whose frequency is known, and not one we have just come back from (trunkrx.c keeps
 * that list). trunkrx.c then has the receiver until the visit is over; the control channel is not read
 * meanwhile, and the calls it listed have aged by that much when we are back.
 * A channel whose band plan says TDMA (two slots: Phase 2) is gone to like any other, with the slot the
 * channel number names (p25cc_chan_slot): trunkrx.c reads it with the Phase 2 decoder (p25p2.c). That needs
 * the network's WACN and system ID, so until the control channel has said them, and when Phase 2 following
 * is switched off (the default: app.p2_voice, "trunk p2 on|off", which the web tool sets after its patent
 * notice), such calls are shown and counted only.
 *
 * The roam channel (CP_FLAG_ROAM, roam.h) differs in two things only: the control channel is the one
 * roam.c names (the sites near the GPS position, in turn) instead of the system's list, and every talkgroup
 * is wanted. A control channel that has shown no P25 frame at all after ROAM_QUIET_MS is given up sooner
 * than one that has gone quiet, so that a round of the candidates does not take minutes.
 *
 * Console:  trunk                     state, the call, the roam fields (on the roam channel) and the
 *                                     following counters, on one line
 *           trunk follow on|off|any   follow calls (default on) / only show them / follow every clear call
 *                                     on the system, whatever the channel asks for (for testing)
 *           trunk p2 on|off           follow calls on TDMA (Phase 2) channels too / only count them (default) */
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "codeplug.h"
#include "console.h"
#include "feature.h"
#include "hal.h"
#include "p25cc.h"
#include "p25mon.h"
#include "p25vc.h"
#include "radio.h"
#include "roam.h"
#include "roamstat.h"
#include "trunk.h"
#include "trunkrx.h"
#include "ui.h"
#include "util.h"

#define ZONE_TGS    160             /* the codeplug builder keeps trunked zones to this many channels */
#define CALL_FRESH  (P25CC_RATE * 2u)   /* a call is up while its grants are this recent: they repeat about every second */
#define FOLLOW_FRESH (P25CC_RATE * 6u / 5u)     /* ... and worth going to while they are this recent */
#define DEAD_MS     6000            /* no verified message for this long: try the system's next control channel */
#define RETRY_MS    1000
#define ROAM_QUIET_MS 3000          /* roaming: not one frame with a network ID in this long: nothing is there */
#define ROAM_LOST_MS  2000          /* roaming: no message for this long: the site is shown as being searched for */

trunk_t trunk;
static int      key_zone = -1, key_chan = -1;
static uint16_t ztg[ZONE_TGS];      /* the zone's talkgroups by channel index (ALL mode) */
static int      n_ztg;
static uint16_t seen_serial;
static uint32_t next_look, last_alive, next_try;
static uint32_t key_crc;            /* of the codeplug the selection was read from */
static uint8_t  cc_index;
static bool     mine;               /* the monitor is running because of us */
static bool     follow = true, follow_any;

static void set_state(uint8_t s)
{
    if (s == trunk.state) return;
    trunk.state = s;
    hal_led(s == TRUNK_ACTIVE, false);
    app_changed |= CH_NOTICE;
}

static void load_zone(void)
{
    cp_chan_t c;
    n_ztg = 0;
    for (int i = 0; i < app.zone_rec.count && i < ZONE_TGS; i++)
        ztg[n_ztg++] = cp_chan(&app.zone_rec, i, &c) && (c.flags & CP_FLAG_TRUNK) ? CP_TRUNK_TG(&c) : 0;
}

static int zone_index(uint16_t tg)
{
    for (int i = 0; i < n_ztg; i++)
        if (ztg[i] == tg && tg) return i;
    return -1;
}

static uint32_t control_hz(void)
{
    cp_system_t s;
    if (roam.on) return roam.hz;
    if (cc_index && cp_system(CP_TRUNK_SYS(&app.chan_rec), &s) && s.n_cc) return s.cc_hz[cc_index % s.n_cc];
    return app.chan_rec.rx_hz;
}

static bool wanted(uint16_t tg)
{
    if (follow_any || roam.on) return tg != 0;
    return trunk.want_tg ? tg == trunk.want_tg : zone_index(tg) >= 0;
}

static void call_name(uint16_t tg, char *out, size_t size)
{
    cp_chan_t c;
    int index = zone_index(tg);
    if (roam.on) {                                          /* any zone of that system may have it; "TG n" until found */
        if (!roam_tg_name(tg, out, size)) snprintf(out, size, "TG %u", tg);
        return;
    }
    if (index >= 0 && cp_chan(&app.zone_rec, index, &c)) str_copy(out, c.name, size);
    else if (tg == trunk.want_tg) str_copy(out, app.chan_rec.name, size);
    else snprintf(out, size, "TG %u", tg);
}

bool trunk_wants(uint16_t tg, char *name, size_t size)
{
    if (trunk.state == TRUNK_OFF || !wanted(tg)) return false;
    call_name(tg, name, size);
    return true;
}

/* A call that would have been followed, were it not on a TDMA channel (or encrypted): counted once, however
 * long it lasts. */
static void count_skip(int row, bool tdma)
{
    if (p25cc.calls[row].flags & P25CC_MARK) return;
    p25cc.calls[row].flags |= P25CC_MARK;
    if (tdma) trunk.tdma_skipped++;
    roamstat_skip();
}

static void look(void)
{
    const p25cc_call_t *hit = 0, *go = 0;
    /* With several calls up at once, stay with the one already shown until it ends. */
    for (int pass = trunk.state == TRUNK_ACTIVE ? 0 : 1; pass < 2; pass++)
        for (int i = 0; i < p25cc.n_calls; i++) {
            const p25cc_call_t *c = &p25cc.calls[i];
            if (p25cc.samples - c->seen > CALL_FRESH) continue;
            if (pass == 0 && c->tg != trunk.tg) continue;
            if (!wanted(c->tg)) continue;
            if ((c->flags & (P25CC_OPTS | P25CC_ENC)) == (P25CC_OPTS | P25CC_ENC)) {
                count_skip(i, false);
                if (!app.show_enc) continue;                /* nothing to hear */
            }
            if (!hit) hit = c;
            if (!go && follow && !trunkrx_away() && trunkrx.state != TRUNKRX_TAIL && p25cc.samples - c->seen <= FOLLOW_FRESH
                && (c->flags & (P25CC_OPTS | P25CC_ENC)) == P25CC_OPTS && p25cc_chan_hz(c->chan)
                && !trunkrx_avoiding(c->tg, c->chan, c->granted, c->seen)) {
                /* a TDMA channel: followed with the Phase 2 decoder, which needs the network's WACN and system
                 * ID to unscramble it (they come round every few seconds); or, switched off, counted */
                if (p25cc_chan_tdma(c->chan) && (!P2_VOICE_ON() || !(p25cc.have & P25CC_HAVE_NET))) count_skip(i, true);
                else go = c;
            }
        }
    if (go) hit = go;                                       /* show the call we go to */
    if (!hit) {
        set_state(p25cc.rate ? TRUNK_IDLE : TRUNK_SEARCH);
        return;
    }
    uint32_t hz = p25cc_chan_hz(hit->chan);
    bool enc = (hit->flags & P25CC_ENC) != 0, known = (hit->flags & P25CC_OPTS) != 0, tdma = p25cc_chan_tdma(hit->chan);
    if (trunk.state != TRUNK_ACTIVE || trunk.tg != hit->tg || trunk.hz != hz || trunk.encrypted != enc || trunk.enc_known != known
        || trunk.tdma != tdma) {
        if (trunk.state != TRUNK_ACTIVE || trunk.tg != hit->tg) {
            trunk.calls++;
            call_name(hit->tg, trunk.name, sizeof trunk.name);
        }
        trunk.tg = hit->tg;
        trunk.hz = hz;
        trunk.encrypted = enc;
        trunk.enc_known = known;
        trunk.tdma = tdma;
        app_changed |= CH_NOTICE;
    }
    set_state(TRUNK_ACTIVE);
    if (go)                                                 /* (the log line says what sent us, and how long ago) */
        trunkrx_follow(go->tg, hz, trunk.name, tdma ? (int)p25cc_chan_slot(go->chan) : -1, go->chan,
                       (uint16_t)((p25cc.samples - go->seen) * 1000u / P25CC_RATE), go->granted && go->granted == go->seen);
}

/* Roaming, once per pass: let roam.c rank and decide, and take the talkgroup names it has found. */
static void roam_pass(uint32_t now)
{
    char name[sizeof trunk.name];
    uint16_t tg;
    bool idle = !trunkrx_away() && trunkrx.state != TRUNKRX_TAIL && !trunkrx_stored();
    if (roam_tick(now, idle)) {                             /* another site: nothing is known about it yet */
        last_alive = now;
        next_try = now;
    }
    if (!roam_named(&tg, name, sizeof name)) return;
    if (trunk.state == TRUNK_ACTIVE && trunk.tg == tg) str_copy(trunk.name, name, sizeof trunk.name);
    trunkrx_rename(tg, name);
    app_changed |= CH_NOTICE;
}

static void tick(void)
{
    uint32_t now = hal_millis();
    bool want = !app.direct && (app.chan_rec.flags & CP_FLAG_TRUNK) && radio_away() != RADIO_VISITING
                && ui_current() != &scr_p25;            /* that screen drives the monitor itself */
    if (!want) {
        if (trunk.state != TRUNK_OFF) {
            trunkrx_stop();
            if (mine && p25mon.on && ui_current() != &scr_p25) p25mon_stop();
            mine = false;
            roam_stop();
            key_zone = key_chan = -1;
            set_state(TRUNK_OFF);
        }
        return;
    }
    if (app.zone != key_zone || app.chan != key_chan || cp_header()->crc != key_crc) {
        /* (another codeplug was pushed: the same numbers are no longer the same zone, talkgroups or sites) */
        bool zone_changed = app.zone != key_zone || cp_header()->crc != key_crc;
        key_crc = cp_header()->crc;
        trunkrx_stop();
        trunkrx_forget();
        key_zone = app.zone;
        key_chan = app.chan;
        trunk.want_tg = CP_TRUNK_TG(&app.chan_rec);
        trunk.calls = 0;
        if (zone_changed || !n_ztg) load_zone();
        if (zone_changed) cc_index = 0;
        if (app.chan_rec.flags & CP_FLAG_ROAM) roam_start(); else roam_stop();
        seen_serial = (uint16_t)~p25cc.serial;
        last_alive = now;
        next_try = now;
        trunk.state = TRUNK_SEARCH;
        app_changed |= CH_NOTICE;
    }
    if (roam.on) roam_pass(now);
    if (trunkrx_away()) {
        /* the receiver is on a voice channel: trunkrx has it until it comes back by itself */
        trunkrx_tick();
        if (trunkrx_away()) return;
        if (trunkrx.state == TRUNKRX_OFF && trunkrx.why == TRUNKRX_STOPPED) next_try = now;     /* the receiver was taken */
        last_alive = now;
        seen_serial = p25cc.serial;                         /* nothing new has been read: look again when something has */
        next_look = now + 500;
        app_changed |= CH_NOTICE;
        return;
    }
    trunkrx_tick();                                         /* the last of a call's sound playing out */
    if (!control_hz()) {                                    /* roaming without a site to try (no site table) */
        if ((int32_t)(now - next_try) >= 0) { next_try = now + RETRY_MS; roam_next(); }
        if (mine && p25mon.on) p25mon_stop();
        mine = false;
        set_state(TRUNK_SEARCH);
        return;
    }
    if (!p25mon.on || radio_away() != RADIO_SAMPLING || p25mon.freq_hz != control_hz()) {
        if ((int32_t)(now - next_try) < 0) return;
        next_try = now + RETRY_MS;
        mine = p25mon_keep(control_hz());
        if (!mine) {
            if (roam.on) roam_next();                       /* not a frequency this radio tunes: not a site to wait on */
            set_state(TRUNK_SEARCH);
            return;
        }
        last_alive = now;
    }
    if (roam.on && p25cc.rate) {
        bool was = roam.locked;
        if (!roam_decoding()) {                             /* a control channel, but not that site's */
            roam_next();
            last_alive = now;
            next_try = now;
            set_state(TRUNK_SEARCH);
            return;
        }
        if (!was) next_look = now;                          /* the site is ours: say "listening" in the same breath */
    }
    if (p25cc.rate || trunkrx.state == TRUNKRX_TAIL) last_alive = now;      /* playing back: deaf on purpose */
    else if ((int32_t)(now - last_alive) > (roam.on && !p25cc.nids ? ROAM_QUIET_MS : DEAD_MS)) {
        /* nothing here: the system may have moved its control channel (or, roaming, we have left the site) */
        if (roam.on) roam_next(); else cc_index++;
        last_alive = now;
        next_try = now;
        return;
    } else if (roam.on && (int32_t)(now - last_alive) > ROAM_LOST_MS) roam_lost();
    if (p25cc.serial != seen_serial || (int32_t)(now - next_look) >= 0) {
        seen_serial = p25cc.serial;
        next_look = now + 500;
        look();
    }
}

static bool console(char *line)
{
    static const char *const st[] = { "off", "search", "idle", "active" };
    static const char *const rx[] = { "off", "wait", "hold", "play", "tail" };
    char f[16];
    if (strncmp(line, "trunk", 5) || (line[5] && line[5] != ' ')) return false;
    const char *a = line + 5;
    while (*a == ' ') a++;
    if (!strcmp(a, "log on") || !strcmp(a, "log off")) {       /* a "!visit ..." line as each voice visit ends */
        trunkrx_log = a[5] == 'n';
        console_printf("ok trunk log %d\r\n", trunkrx_log);
        return true;
    }
    if (!strcmp(a, "follow on") || !strcmp(a, "follow off") || !strcmp(a, "follow any")) {
        follow = a[8] != 'f';
        follow_any = a[7] == 'a';
        if (!follow && trunkrx_away()) { trunkrx_stop(); p25mon_control(); }
        seen_serial = (uint16_t)~p25cc.serial;
        console_printf("ok\r\n");
        return true;
    }
    if (!strcmp(a, "p2 on") || !strcmp(a, "p2 off")) {         /* follow calls on TDMA (Phase 2) channels, or only count them */
        if (!PHASE2_VOICE && a[4] == 'n') {
            console_printf("err phase 2 voice is not in this build: make fw PHASE2_VOICE=1 (README, Phase 2 voice)\r\n");
            return true;
        }
        app.p2_voice = a[4] == 'n';
        app_settings_changed();
        if (!P2_VOICE_ON() && trunkrx_away() && p25mon.voice_p2) { trunkrx_stop(); p25mon_control(); }
        seen_serial = (uint16_t)~p25cc.serial;
        console_printf("ok trunk p2 %d\r\n", P2_VOICE_ON());
        return true;
    }
    if (*a) { console_printf("err trunk [follow on|off|any] [p2 on|off] [log on|off]\r\n"); return true; }
    fmt_freq(f, trunk.hz);
    console_printf("ok trunk state=%s want=%u zone_tgs=%d cc=%lu calls=%u show_enc=%d", st[trunk.state & 3], trunk.want_tg, n_ztg,
                   (unsigned long)control_hz(), trunk.calls, app.show_enc);
    if (trunk.state == TRUNK_ACTIVE)
        console_printf(" tg=%u name=\"%s\" freq=%s %s%s", trunk.tg, trunk.name, f,
                       !trunk.enc_known ? "unknown" : trunk.encrypted ? "encrypted" : "clear", trunk.tdma ? " slots=2" : "");
    /* roaming: the site being tried or held, how far it is (km; "-" without a position), how many
     * candidates are ranked (0: no position, the whole table takes its turn). "roam" lists them */
    console_printf(" roam=%d", roam.on);
    if (roam.on) {
        console_printf(" site=\"%s\" locked=%d cands=%u fix=%d", roam.have ? roam.rec.name : "", roam.locked, roam.n, roam.fix);
        if (roam.dist_hm == ROAM_FAR) console_printf(" dist=-");
        else console_printf(" dist=%u.%u", roam.dist_hm / 10, roam.dist_hm % 10);
    }
    /* following: where the receiver is, the call (alg: the algorithm ID the voice channel gave, 80 = clear,
     * -- = none yet), then the counters since power-on */
    console_printf(" follow=%s p2=%d p2built=%d rx=%s audio=%d", follow_any ? "any" : follow ? "on" : "off", P2_VOICE_ON(), PHASE2_VOICE,
                   rx[trunkrx.state % 5], trunkrx.audio);
    if (trunkrx.state != TRUNKRX_OFF) {
        fmt_freq(f, trunkrx.hz);
        console_printf(" rxtg=%u rxname=\"%s\" rxfreq=%s src=%lu", trunkrx.tg, trunkrx.name, f, (unsigned long)trunkrx.src);
        if (trunkrx.slot >= 0) console_printf(" rxslot=%d", trunkrx.slot);
        if (trunkrx_away() && (p25vc.have & P25VC_ALG)) console_printf(" alg=%02X", p25vc.algid);
        else console_printf(" alg=--");
    }
    console_printf(" stored=%u trimmed=%lu tdma=%lu", trunkrx_stored(), (unsigned long)trunkrx.trimmed, (unsigned long)trunk.tdma_skipped);
    console_printf(" followed=%lu voiced=%lu frames=%lu bad=%lu underruns=%lu dropped=%lu encrypted=%lu novoice=%lu last=%s\r\n",
                   (unsigned long)trunkrx.followed, (unsigned long)trunkrx.voiced, (unsigned long)trunkrx.frames,
                   (unsigned long)trunkrx.frames_bad, (unsigned long)trunkrx.underruns, (unsigned long)trunkrx.dropped,
                   (unsigned long)trunkrx.encrypted, (unsigned long)trunkrx.no_voice, trunkrx_why());
    return true;
}

const feature_t feat_trunk = { "trunk", 0, tick, console };
