/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25 control-channel monitor: the receiver is held on a control channel and its audio, sampled by
 * the port in the background, is fed to the decoder (p25cc.c) from the main loop.
 *
 * Holding the receiver. A control channel is a continuous carrier of data: the squelch would open on
 * it and put the noise in the speaker, and the scan or the dual watch would tune away from it. radio.c
 * has a state for "the receiver is busy elsewhere, audio closed": a sample (radio_sample_begin), which
 * the broadcast receiver uses the same way. This feature starts one on the control channel and never
 * ends it; the selected channel stays what it was and comes back on p25mon_stop(). Anyone who retunes
 * meanwhile (a channel change, the console, the scope) has taken the receiver for something else: the
 * monitor then simply stops. The dual watch stays away while it runs (watch.c).
 *
 * Time. p25cc_feed() costs 500 to 900 processor cycles a sample on the radio (10 to 18 % of it at
 * 19200 samples a second) and the port buffers a fifth of a second, so each main-loop pass takes at
 * most 256 samples (13 ms of audio, about 2 ms of work) and catches up over the next passes after a
 * slow screen redraw. Nothing here blocks.
 *
 * Voice. p25mon_voice() moves the receiver to a voice channel and gives the samples to the voice decoder
 * (p25vc.c) instead; p25mon_control() comes back. Both decoders share the front end (p25fe.c), so the
 * symbol clock and the NAC go along and the control decoder forgets nothing. trunkrx.c decides when.
 * p25mon_voice_p2() does the same for a Phase 2 (TDMA) voice channel with p25p2.c, which uses the front
 * end's sample ring and clock and is given the network's identity for the scrambling.
 *
 * Console:  p25 p2               the Phase 2 decoder's counters for its last (or present) visit
 *
 * Console:  p25                  the state on one line, after "=iden" and "=call" rows
 *           p25 on [MHz]         start on that frequency (default: the tuned one)
 *           p25 off
 *           p25 log on|off       push each verified message as "!p25 <24 hex digits>" */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "console.h"
#include "feature.h"
#include "p25cc.h"
#include "p25mon.h"
#include "p25p2.h"
#include "p25vc.h"
#include "radio.h"
#include "util.h"

#define CHUNK       64
#define PASS_CHUNKS 4

p25mon_t p25mon;

static void log_block(const uint8_t *b)
{
    char hex[25];
    for (int i = 0; i < 12; i++) snprintf(hex + 2 * i, 3, "%02X", b[i]);
    console_printf("!p25 %s\r\n", hex);
}

bool p25mon_start(uint32_t hz)
{
    cp_chan_t c;
    if (p25mon.on) p25mon_stop();
    app_set_scan(false);
    if (radio_away() == RADIO_VISITING) radio_visit_end();
    memset(&c, 0, sizeof c);
    c.rx_hz = hz;
    c.mod = MOD_FM;                 /* the wide filter: C4FM deviates 1.8 kHz and the narrow one distorts it */
    if (!radio_sample_begin(&c)) return false;
    p25cc_reset();
    if (!hal_p25_start()) { radio_sample_end(); return false; }
    p25mon.on = true;
    p25mon.freq_hz = hz;
    p25mon.gaps = 0;
    p25mon.voice_hz = 0;
    return true;
}

/* The port's buffer holds up to a fifth of a second sampled before the retune: not this channel's. */
static void drain(void)
{
    int16_t buf[CHUNK];
    bool lost;
    for (int i = 0; i < 128 && hal_p25_read(buf, CHUNK, &lost) > 0; i++) { }
}

static bool retune(uint32_t hz)
{
    cp_chan_t c;
    memset(&c, 0, sizeof c);
    c.rx_hz = hz;
    c.mod = MOD_FM;
    if (!radio_sample_begin(&c) || !hal_p25_start()) return false;
    drain();
    return true;
}

bool p25mon_control(void)
{
    if (!p25mon.on) return false;
    p25mon.voice_hz = 0;
    if (!retune(p25mon.freq_hz)) {
        p25mon.on = false;
        hal_p25_stop();
        if (radio_away() == RADIO_SAMPLING) radio_sample_end();
        return false;
    }
    p25cc_gap();
    return true;
}

bool p25mon_voice(uint32_t hz)
{
    if (!p25mon.on || radio_away() != RADIO_SAMPLING) return false;
    if (!retune(hz)) {                              /* radio_sample_begin() has put the selected channel back */
        p25mon_control();
        return false;
    }
    p25mon.voice_hz = hz;
    p25mon.voice_p2 = false;
    p25vc_start();
    return true;
}

bool p25mon_voice_p2(uint32_t hz, unsigned slot)
{
    if (!p25mon.on || radio_away() != RADIO_SAMPLING) return false;
    if (!retune(hz)) {
        p25mon_control();
        return false;
    }
    p25mon.voice_hz = hz;
    p25mon.voice_p2 = true;
    p25p2_start(p25cc.wacn, p25cc.sysid, p25fe.nac, slot);
    return true;
}

bool p25mon_keep(uint32_t hz)
{
    cp_chan_t c;
    if (!p25mon.on || p25mon.freq_hz != hz) return p25mon_start(hz);
    if (radio_away() == RADIO_SAMPLING && !p25mon.voice_hz) return true;
    p25mon.voice_hz = 0;
    memset(&c, 0, sizeof c);
    c.rx_hz = hz;
    c.mod = MOD_FM;
    if (!radio_sample_begin(&c) || !hal_p25_start()) {
        p25mon.on = false;
        hal_p25_stop();
        if (radio_away() == RADIO_SAMPLING) radio_sample_end();
        return false;
    }
    p25cc_gap();
    return true;
}

void p25mon_stop(void)
{
    if (!p25mon.on) return;
    p25mon.on = false;
    p25mon.voice_hz = 0;
    hal_p25_stop();
    if (radio_away() == RADIO_SAMPLING) radio_sample_end();
}

static void tick(void)
{
    int16_t buf[CHUNK];
    if (!p25mon.on) return;
    if (radio_away() != RADIO_SAMPLING) {           /* someone else has tuned the receiver: it is theirs */
        p25mon.on = false;
        p25mon.voice_hz = 0;
        hal_p25_stop();
        return;
    }
    p25cc_on_block = p25mon.log ? log_block : 0;
    for (int pass = 0; pass < PASS_CHUNKS; pass++) {
        bool lost = false;
        int n = hal_p25_read(buf, CHUNK, &lost);
        bool p2 = p25mon.voice_hz && p25mon.voice_p2;
        if (lost) {
            if (p2) p25p2_gap(); else if (p25mon.voice_hz) p25vc_gap(); else p25cc_gap();
            p25mon.gaps++;
        }
        if (n <= 0) break;
        if (p2) p25p2_feed(buf, n); else if (p25mon.voice_hz) p25vc_feed(buf, n); else p25cc_feed(buf, n);
    }
}

static void print_hz(char *out, size_t size, uint32_t hz)      /* MHz to the hertz, without floating point */
{
    snprintf(out, size, "%lu.%06lu", (unsigned long)(hz / 1000000u), (unsigned long)(hz % 1000000u));
}

static void stat(void)
{
    char f[16], cc[16];
    for (int i = 0; i < P25CC_IDENS; i++) {
        const p25cc_iden_t *e = &p25cc.idens[i];
        if (!e->known) continue;
        print_hz(f, sizeof f, e->base_hz);
        console_printf("=iden %X base=%s step=%lu slots=%u\r\n", i, f, (unsigned long)e->step_125 * 125ul, e->tdma);
    }
    for (int i = 0; i < p25cc.n_calls; i++) {
        const p25cc_call_t *c = &p25cc.calls[i];
        print_hz(f, sizeof f, p25cc_chan_hz(c->chan));
        console_printf("=call tg=%u chan=%04X freq=%s %s%s%s grants=%u age=%lu\r\n", c->tg, c->chan, f,
                       !(c->flags & P25CC_OPTS) ? "unknown" : c->flags & P25CC_ENC ? "encrypted" : "clear",
                       c->flags & P25CC_EMERG ? " emergency" : "", c->flags & P25CC_PATCH ? " patch" : "", c->grants,
                       (unsigned long)((p25cc.samples - c->seen) / P25CC_RATE));
    }
    print_hz(f, sizeof f, p25mon.freq_hz);
    print_hz(cc, sizeof cc, p25cc_chan_hz(p25cc.cc_chan));
    console_printf("ok p25 on=%d freq=%s nac=%03X wacn=%05lX sys=%03X rfss=%u site=%u cc=%s have=%u rate=%u good=%u level=%u "
                   "syncs=%lu nids=%lu msgs=%lu crc=%lu rescued=%lu gaps=%lu seconds=%lu period=%lu eqfits=%u eqback=%u eqbuiltin=%d\r\n",
                   p25mon.on, f, p25cc.nac, (unsigned long)p25cc.wacn, p25cc.sysid, p25cc.rfss, p25cc.site, cc, p25cc.have,
                   p25cc.rate, p25cc.good_pct, p25cc.level / 8u, (unsigned long)p25cc.syncs, (unsigned long)p25cc.nids,
                   (unsigned long)p25cc.msgs, (unsigned long)p25cc.crc_fail, (unsigned long)p25cc.rescued,
                   (unsigned long)p25mon.gaps, (unsigned long)(p25cc.samples / P25CC_RATE), (unsigned long)p25cc.period,
                   p25fe.eq_fits, p25fe.eq_back, p25fe_eq_builtin());
}

static bool console(char *line)
{
    if (strncmp(line, "p25", 3) || (line[3] && line[3] != ' ')) return false;
    const char *a = line + 3;
    while (*a == ' ') a++;
    if (!*a || !strcmp(a, "stat")) {
        stat();
    } else if (!strcmp(a, "p2")) {
        /* the Phase 2 decoder's last (or present) visit to a voice channel: p25p2.h says what each count is */
        console_printf("ok p25p2 on=%d lch=%u slot=%u locked=%d bursts=%lu syncs=%lu ischs=%lu ours=%lu duidbad=%lu macok=%u macbad=%u "
                       "esok=%u esbad=%u frames=%lu bad=%lu lost=%lu period=%lu level=%u eqfits=%u eqback=%u eqbuiltin=%d\r\n",
                       p25mon.voice_hz && p25mon.voice_p2, p25p2.lch, p25p2.slot, p25p2.locked, (unsigned long)p25p2.bursts,
                       (unsigned long)p25p2.syncs, (unsigned long)p25p2.ischs, (unsigned long)p25p2.ours, (unsigned long)p25p2.duid_bad,
                       p25vc.lc_ok, p25vc.lc_bad, p25vc.es_ok, p25vc.es_bad, (unsigned long)p25vc.frames, (unsigned long)p25vc.bad,
                       (unsigned long)p25vc.lost, (unsigned long)p25p2.period, p25p2.level / 8u, p25p2.eq_fits, p25p2.eq_back,
                       p25p2_eq_builtin());
    } else if (!strcmp(a, "off")) {
        p25mon_stop();
        console_printf("ok\r\n");
    } else if (!strncmp(a, "on", 2) && (!a[2] || a[2] == ' ')) {
        uint32_t hz = 0, scale = 100000;
        for (a += 2; *a == ' '; a++) { }
        if (!*a) hz = app.chan_rec.rx_hz;
        else {
            while (*a >= '0' && *a <= '9') hz = hz * 10 + (uint32_t)(*a++ - '0');
            hz = hz < 4000 ? hz * 1000000u : 0;
            if (*a == '.') for (a++; *a >= '0' && *a <= '9'; a++, scale /= 10) hz += (uint32_t)(*a - '0') * scale;
        }
        console_printf(p25mon_start(hz) ? "ok\r\n" : "err cannot monitor that frequency\r\n");
    } else if (!strcmp(a, "log on") || !strcmp(a, "log off")) {
        p25mon.log = a[5] == 'n';
        console_printf("ok\r\n");
    } else {
        console_printf("err p25 [on [MHz]|off|stat|p2|log on|log off]\r\n");
    }
    return true;
}

const feature_t feat_p25 = { "p25", 0, tick, console };
