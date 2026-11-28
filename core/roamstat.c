/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* See roamstat.h.
 *
 * 36 bytes a site. Times are kept in units of T_UNIT seconds since the first use in 16 bits (printed as
 * uptime, which hal_millis() is on the radio; 36 hours, then they stay
 * at the last value and say nothing about "lately" any more); frame and message counts in 32 bits, the
 * other counts in 16 (8 for locks), each stopping at its largest value. The message rate is taken once a
 * second while the control channel has been read without a break for RATE_AFTER_MS, so that a second cut
 * short by a visit or the playing of one is not counted as a poor one.
 *
 * Console:  roam sites   "=site" rows: index in the site table, name, locks, secs (locked), msgs, rate
 *                        (best-worst per second, "-" never measured), calls, p1 / p2 (voice frames/unusable),
 *                        skip (TDMA or encrypted calls not followed), first, last (uptime s: first met, last
 *                        locked or tried), dist (km when last locked, "-" without a position), fail (uptime s
 *                        of the last failure, "-" none); then "ok roam sites n=<rows>" */
#include <string.h>
#include "codeplug.h"
#include "console.h"
#include "hal.h"
#include "p25cc.h"
#include "roam.h"
#include "roamstat.h"
#include "trunkrx.h"

#define T_UNIT        2u            /* seconds */
#define FAIL_S        300u          /* a failure this recent puts a site behind those not tried */
#define LOCK_S        900u          /* a lock this recent, with no failure since, puts it ahead */
#define RATE_AFTER_MS 2000u

typedef struct {
    uint16_t site;
    uint16_t calls, skipped, secs, dist, far;   /* dist / far: nearest and farthest km x 10 while it decoded */
    uint16_t first, last, fail;     /* T_UNIT */
    uint16_t bad1, bad2;
    uint32_t msgs, f1, f2;
    uint8_t  locks, best, worst, failed;    /* worst 255: never measured; failed: since its last lock */
} site_t;

static site_t   e[ROAMSTAT_SITES];
static uint8_t  used;
static int8_t   cur = -1;           /* the row of the site locked now */
static uint32_t t_lock, t_sec, t_listen, msgs_seen;

static uint32_t base;               /* hal_millis() at the first use: the times are kept from there */
static bool     based;

static uint16_t now_t(void)
{
    if (!based) { base = hal_millis(); based = true; }
    uint32_t t = (hal_millis() - base) / 1000u / T_UNIT;
    return t > 0xFFFE ? 0xFFFF : (uint16_t)t;
}

static unsigned long uptime_s(uint16_t t) { return base / 1000u + (unsigned long)t * T_UNIT; }   /* (hal_millis() is uptime on the radio) */

static uint16_t add16(uint16_t a, uint32_t b) { return a + b > 0xFFFF ? 0xFFFF : (uint16_t)(a + b); }

static site_t *find(uint16_t site, bool make)
{
    int i, victim = cur == 0 ? 1 : 0;
    for (i = 0; i < used; i++)
        if (e[i].site == site) return &e[i];
    if (!make) return 0;
    if (used < ROAMSTAT_SITES) {
        i = used++;
    } else {                                                /* the least used: fewest locks, then met longest ago */
        for (i = 0; i < ROAMSTAT_SITES; i++)
            if (i != cur && (e[i].locks < e[victim].locks || (e[i].locks == e[victim].locks && e[i].last < e[victim].last))) victim = i;
        i = victim;
    }
    memset(&e[i], 0, sizeof e[i]);
    e[i].site = site;
    e[i].first = e[i].last = now_t();
    e[i].worst = 255;
    e[i].dist = e[i].far = ROAM_FAR;
    return &e[i];
}

static site_t *here(void) { return roam.on && roam.have ? find(roam.site, true) : 0; }

void roamstat_locked(void)
{
    site_t *x = here();
    if (!x) return;
    if (x->locks < 255) x->locks++;
    x->failed = 0;
    if (roam.dist_hm != ROAM_FAR && (x->dist == ROAM_FAR || roam.dist_hm < x->dist)) x->dist = roam.dist_hm;
    x->last = now_t();
    cur = (int8_t)(x - e);
    t_lock = t_listen = t_sec = hal_millis();
    msgs_seen = p25cc.msgs;
}

void roamstat_unlocked(void)
{
    if (cur < 0) return;
    e[cur].secs = add16(e[cur].secs, (hal_millis() - t_lock + 500u) / 1000u);
    e[cur].last = now_t();
    cur = -1;
}

void roamstat_failed(uint16_t site)
{
    site_t *x = find(site, true);
    x->failed = 1;
    x->fail = now_t();
    if (!x->locks) x->last = x->fail;
}

void roamstat_tick(uint32_t now)
{
    if (trunkrx.state != TRUNKRX_OFF) t_listen = now;       /* on a voice channel, or playing: not reading the control channel */
    if (cur < 0 || (int32_t)(now - t_sec) < 1000) return;
    site_t *x = &e[cur];
    uint32_t got, span = now - t_sec;
    if (p25cc.msgs < msgs_seen) msgs_seen = 0;              /* the decoder was started again */
    got = p25cc.msgs - msgs_seen;
    x->msgs += got;
    msgs_seen = p25cc.msgs;
    x->last = now_t();
    /* nearest and farthest point at which this site was being decoded (the position may come after the lock;
     * a second with no message says nothing about reach) */
    if (roam.dist_hm != ROAM_FAR && got) {
        if (x->dist == ROAM_FAR || roam.dist_hm < x->dist) x->dist = roam.dist_hm;
        if (x->far == ROAM_FAR || roam.dist_hm > x->far) x->far = roam.dist_hm;
    }
    /* the rate over the second just gone, if the control channel was read all through it and before */
    if ((int32_t)(t_sec - t_listen) >= (int32_t)(RATE_AFTER_MS - 1000u) && (int32_t)(t_sec - t_lock) >= 0 && span < 1500u) {
        uint32_t r = got * 1000u / span;
        if (r > 255) r = 255;
        if (r > x->best) x->best = (uint8_t)r;
        if (r < x->worst) x->worst = (uint8_t)r;
    }
    t_sec = now;
}

int roamstat_recent(uint16_t site)
{
    const site_t *x = find(site, false);
    uint16_t t = now_t();
    if (!x || t == 0xFFFF) return 0;
    if (x->failed) return (uint16_t)(t - x->fail) < FAIL_S / T_UNIT ? -1 : 0;
    return x->locks && (uint16_t)(t - x->last) < LOCK_S / T_UNIT ? 1 : 0;
}

void roamstat_call(void)
{
    site_t *x = here();
    if (x) x->calls = add16(x->calls, 1);
}

void roamstat_skip(void)
{
    site_t *x = here();
    if (x) x->skipped = add16(x->skipped, 1);
}

void roamstat_visit(bool p2, uint32_t frames, uint32_t unusable)
{
    site_t *x = here();
    if (!x) return;
    if (p2) { x->f2 += frames; x->bad2 = add16(x->bad2, unusable); }
    else { x->f1 += frames; x->bad1 = add16(x->bad1, unusable); }
}

void roamstat_print(void)
{
    cp_site_t s;
    uint8_t done[ROAMSTAT_SITES] = { 0 };
    for (int n = 0; n < used; n++) {
        int k = -1;
        for (int i = 0; i < used; i++)                      /* the next by when it was first met */
            if (!done[i] && (k < 0 || e[i].first < e[k].first)) k = i;
        done[k] = 1;
        const site_t *x = &e[k];
        uint32_t secs = x->secs + (k == cur ? (hal_millis() - t_lock) / 1000u : 0);
        console_printf("=site %u name=\"%s\" locks=%u secs=%lu msgs=%lu", x->site, cp_site(x->site, &s) ? s.name : "?", x->locks,
                       (unsigned long)secs, (unsigned long)x->msgs);
        if (x->worst == 255) console_printf(" rate=-");
        else console_printf(" rate=%u-%u", x->best, x->worst);
        console_printf(" calls=%u p1=%lu/%u p2=%lu/%u skip=%u first=%lu last=%lu", x->calls, (unsigned long)x->f1, x->bad1,
                       (unsigned long)x->f2, x->bad2, x->skipped, uptime_s(x->first), uptime_s(x->last));
        if (!x->locks || x->dist == ROAM_FAR) console_printf(" dist=-");
        else console_printf(" dist=%u.%u", x->dist / 10, x->dist % 10);
        if (!x->locks || x->far == ROAM_FAR) console_printf(" far=-");
        else console_printf(" far=%u.%u", x->far / 10, x->far % 10);
        if (x->failed || x->fail) console_printf(" fail=%lu\r\n", uptime_s(x->fail));
        else console_printf(" fail=-\r\n");
    }
}
