/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* See roam.h.
 *
 * Candidates. With a position, the ROAM_CANDS sites of the table nearest to it, nearest first; the walk
 * goes through all control channels of the first, then the second, and so on. "Nearest" is the distance
 * as roaming has found the site (roamstat.c remembers, in RAM): one that failed in the last five minutes
 * counts FAIL_HM farther, so it is tried after the sites not tried at much the same distance, and when
 * everything within that distance has failed the walk reaches for the next sites out instead of going
 * round the dead ones again; one that decoded in the last quarter of an hour (and has not failed since)
 * counts BONUS_HM nearer. They are ranked again when we have moved MOVED_HM since the last time, every
 * RERANK_MS regardless, after a round of the candidates in which none decoded, and when the site that
 * decoded goes dead (the walk then starts again from the first). A site that decodes is kept for as long
 * as it is among the first ROAM_HOLD candidates, wherever it stands among them; one that has dropped out is
 * left for the first as soon as no call is being received or played. While nothing decodes, the walk
 * carries on where it was unless the first site is now another one (or this is the first position we have
 * had): then it starts again with the first.
 * Without a position (GPS off, no fix yet, or none for FIX_MAX_MS) every site of the table takes its turn,
 * starting from the last one that decoded, which the settings keep across power-off (app.roam_site).
 *
 * Distance is an equirectangular approximation in integers: the difference in latitude, and the difference
 * in longitude shortened by the cosine of the middle latitude (a table every five degrees, interpolated),
 * both in units of 100 m. Good to a fraction of a percent over the few hundred kilometres that matter;
 * anything more than SPAN_E5 away in either direction just counts as that far.
 *
 * Nothing here copies the table: the ranking reads SCAN_PER_PASS records per main-loop pass straight from
 * the codeplug, and the talkgroup names are looked up the same way, NAME_PER_PASS channels per pass.
 *
 * Console:  roam        "=cand" rows, nearest first (rank, site, system, distance, control channels, and
 *                       "was=ok" / "was=fail" when it decoded / failed lately), then the state on one line
 *           roam sites  what each site met since power-on did (roamstat.c) */
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "console.h"
#include "feature.h"
#include "gps.h"
#include "p25cc.h"
#include "roam.h"
#include "roamstat.h"
#include "util.h"

#define ROAM_CANDS    8
#define ROAM_HOLD     4             /* a site that decodes is kept while it is among this many first candidates */
#define FAIL_HM       400           /* a site that failed lately counts 40 km farther ... */
#define BONUS_HM      100           /* ... one that decoded lately 10 km nearer */
#define SCAN_PER_PASS 16            /* site records read per pass while ranking (48 bytes each) */
#define NAME_PER_PASS 24            /* channel records read per pass while looking for a talkgroup's name */
#define FIX_MAX_MS    120000u       /* a position older than this is no position (a tunnel is shorter) */
#define MOVED_HM      10            /* 1 km */
#define RERANK_MS     60000u
#define CHECK_MS      1000u         /* how often the position is looked at */
#define SPAN_E5       2000000       /* 20 degrees */
#define NAMES         4
#define GPS_OFF_MS    10000u        /* after the roam channel was left: it may only be a moment (the P25 screen, a visit) */

roam_t roam;

typedef struct { uint16_t site, dist; } cand_t;
static cand_t   rank[ROAM_CANDS], fresh[ROAM_CANDS];    /* in use / being made */
static uint8_t  n_fresh, cur_rank, cur_cc;
static bool     scanning, move_due, gps_ours;
static bool     restart;            /* the ranking under way is to start the walk again from the first */
static bool     had_lock;           /* the site we are on has decoded since we came to it */
static uint16_t scan_at;
static uint16_t last_good;          /* the site that decoded last: where a walk without a position starts */
static int32_t  rank_lat, rank_lon, scan_lat, scan_lon;     /* degrees x 1e5 */
static uint32_t t_check, t_rank, t_stop;

enum { NAME_FREE, NAME_QUEUED, NAME_FOUND, NAME_NONE };
static struct { uint16_t tg, chan; uint8_t sys, state; } names[NAMES];
static uint8_t  name_put;
static int8_t   name_job = -1, name_new = -1;
static uint16_t name_at;

/* ---------------- distance ---------------- */
static uint32_t isqrt(uint32_t v)
{
    uint32_t r = 0;
    for (uint32_t bit = 1u << 30; bit; bit >>= 2) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
    }
    return r;
}

static uint16_t dist_hm(int32_t lat1, int32_t lon1, int32_t lat2, int32_t lon2)
{
    static const uint16_t cos_q10[20] = { 1024, 1020, 1008, 989, 962, 928, 887, 839, 784, 724, 658, 587, 512, 433, 350, 265,
                                          178, 89, 0, 0 };  /* cos of 0, 5 ... 90 degrees x 1024 */
    uint32_t y = (uint32_t)(lat1 > lat2 ? lat1 - lat2 : lat2 - lat1), x = (uint32_t)(lon1 > lon2 ? lon1 - lon2 : lon2 - lon1);
    int32_t mid = (lat1 + lat2) / 2;
    if (x > 18000000u) x = x < 36000000u ? 36000000u - x : 0;   /* the short way round */
    if (x > SPAN_E5) x = SPAN_E5;
    if (y > SPAN_E5) y = SPAN_E5;
    uint32_t m = (uint32_t)(mid < 0 ? -mid : mid);
    if (m > 9000000u) m = 9000000u;
    uint32_t i = m / 500000u, f = m % 500000u;
    x = x * (cos_q10[i] - (cos_q10[i] - cos_q10[i + 1]) * f / 500000u) >> 10;
    x = x * 1112u / 100000u;                                /* 1e-5 degree of a great circle is 1.112 m */
    y = y * 1112u / 100000u;
    return (uint16_t)isqrt(x * x + y * y);                  /* 31 500 at most */
}

static bool position(int32_t *lat, int32_t *lon)
{
    if (!gps_fix.has_pos || gps_age_ms() > FIX_MAX_MS) return false;
    *lat = gps_fix.lat_e6 / 10;
    *lon = gps_fix.lon_e6 / 10;
    return true;
}

/* ---------------- the site we are on ---------------- */
/* The distance the walk goes by: what roaming has found there moves a site back or forward. */
static uint16_t walk_hm(uint16_t site, uint16_t dist)
{
    int was = roamstat_recent(site);
    if (was < 0) return (uint16_t)(dist + FAIL_HM);         /* (31 500 at most: no overflow) */
    if (was > 0) return dist > BONUS_HM ? (uint16_t)(dist - BONUS_HM) : 0;
    return dist;
}

static void use_site(uint16_t index, uint8_t cc)
{
    int32_t lat, lon;
    if (roam.locked) roamstat_unlocked();
    if (!roam.have || index != roam.site) had_lock = false;
    roam.locked = false;
    roam.have = cp_site(index, &roam.rec) && roam.rec.n_cc;
    roam.site = index;
    cur_cc = roam.have ? (uint8_t)(cc % roam.rec.n_cc) : 0;
    roam.hz = roam.have ? roam.rec.cc_hz[cur_cc] : 0;
    roam.dist_hm = roam.have && position(&lat, &lon) ? dist_hm(lat, lon, roam.rec.lat_e5, roam.rec.lon_e5) : ROAM_FAR;
    app_changed |= CH_NOTICE;
}

static void use_nearest(void)
{
    move_due = false;
    cur_rank = 0;
    use_site(rank[0].site, 0);
}

static void rank_begin(int32_t lat, int32_t lon, uint32_t now);

void roam_next(void)
{
    int sites = cp_n_sites();
    if (!roam.on || !sites || (scanning && !roam.have)) return;     /* the first ranking is not done: it picks */
    roam.hops++;
    if (move_due) {                                         /* it was no longer a candidate anyway */
        if (roam.have && had_lock) roamstat_failed(roam.site);
        use_nearest();
        return;
    }
    if (roam.have && cur_cc + 1 < roam.rec.n_cc) { use_site(roam.site, (uint8_t)(cur_cc + 1)); return; }
    if (roam.have) roamstat_failed(roam.site);              /* none of its channels decoded, or the one that did went dead */
    if (roam.n) {
        int32_t lat, lon;
        cur_rank = (uint8_t)((cur_rank + 1) % roam.n);
        if (had_lock || !cur_rank) {
            /* the site we had went dead, or a whole round found nothing: rank again with what this taught
             * us, and meanwhile start from the first (not the dead one) */
            cur_rank = rank[0].site == roam.site && roam.n > 1;
            if (position(&lat, &lon)) {
                rank_begin(lat, lon, hal_millis());
                restart = true;
            }
        }
        use_site(rank[cur_rank].site, 0);
    } else {
        use_site((uint16_t)((roam.have ? roam.site + 1 : last_good) % sites), 0);
    }
}

bool roam_decoding(void)
{
    if (!roam.have) return true;
    if (roam.rec.nac && (p25cc.have & P25CC_HAVE_NAC) && p25cc.nac != roam.rec.nac) {
        roam.nac_bad++;
        return false;
    }
    if (!roam.locked) {
        roam.locked = had_lock = true;
        last_good = roam.site;
        roamstat_locked();
        if (app.roam_site != last_good + 1u) {              /* where to start after power-off */
            app.roam_site = (uint16_t)(last_good + 1u);
            app_settings_changed();
        }
        app_changed |= CH_NOTICE;
    }
    return true;
}

void roam_lost(void)
{
    if (!roam.locked) return;
    roam.locked = false;
    roamstat_unlocked();
    app_changed |= CH_NOTICE;
}

/* ---------------- ranking ---------------- */
static void rank_begin(int32_t lat, int32_t lon, uint32_t now)
{
    scanning = true;
    scan_at = 0;
    n_fresh = 0;
    scan_lat = lat;
    scan_lon = lon;
    t_rank = now + RERANK_MS;
}

static void rank_done(void)
{
    int at = -1;
    bool same_nearest = roam.fix && roam.n && n_fresh && rank[0].site == fresh[0].site && !restart;
    scanning = restart = false;
    memcpy(rank, fresh, sizeof rank);
    roam.n = n_fresh;
    roam.fix = true;
    roam.ranks++;
    rank_lat = scan_lat;
    rank_lon = scan_lon;
    app_changed |= CH_NOTICE;
    if (!roam.n) return;
    for (int i = 0; i < roam.n; i++)
        if (roam.have && rank[i].site == roam.site) at = i;
    /* A site that decodes is held by its place alone. The same nearest as before only keeps the walk where
     * it was: it used to keep a decoding site too, however far down it had fallen, as long as the nearest
     * stayed the same (the drive home: a site sixth and 40 km off, the five nearer sites never tried). */
    if (at >= 0 && (roam.locked ? at < ROAM_HOLD : (at == 0 || same_nearest))) { cur_rank = (uint8_t)at; move_due = false; }
    else if (!roam.have) use_nearest();
    else move_due = true;                                   /* when no call is in the way */
}

static void rank_some(void)
{
    cp_site_t s;
    int sites = cp_n_sites();
    for (int k = 0; k < SCAN_PER_PASS && scan_at < sites; k++, scan_at++) {
        if (!cp_site(scan_at, &s) || !s.n_cc) continue;
        uint16_t d = dist_hm(scan_lat, scan_lon, s.lat_e5, s.lon_e5), w = walk_hm(scan_at, d);
        int i = n_fresh;
        if (n_fresh < ROAM_CANDS) n_fresh++;
        else if (w >= walk_hm(fresh[ROAM_CANDS - 1].site, fresh[ROAM_CANDS - 1].dist)) continue;
        else i = ROAM_CANDS - 1;
        for (; i > 0 && walk_hm(fresh[i - 1].site, fresh[i - 1].dist) > w; i--) fresh[i] = fresh[i - 1];
        fresh[i].site = scan_at;
        fresh[i].dist = d;
    }
    if (scan_at >= sites) rank_done();
}

/* ---------------- talkgroup names ---------------- */
bool roam_tg_name(uint16_t tg, char *out, size_t size)
{
    cp_chan_t c;
    int i;
    if (!roam.have) return false;
    for (i = 0; i < NAMES; i++) {
        if (names[i].state == NAME_FREE || names[i].tg != tg || names[i].sys != roam.rec.system) continue;
        if (names[i].state != NAME_FOUND || !cp_chan_at(names[i].chan, &c)) return false;
        str_copy(out, c.name, size);
        return true;
    }
    i = name_put == name_job ? (name_put + 1) % NAMES : name_put;   /* the oldest, but not the one being looked for */
    name_put = (uint8_t)((i + 1) % NAMES);
    names[i].tg = tg;
    names[i].sys = roam.rec.system;
    names[i].state = NAME_QUEUED;
    return false;
}

bool roam_named(uint16_t *tg, char *out, size_t size)
{
    cp_chan_t c;
    int i = name_new;
    name_new = -1;
    if (i < 0 || names[i].state != NAME_FOUND || !cp_chan_at(names[i].chan, &c)) return false;
    *tg = names[i].tg;
    str_copy(out, c.name, size);
    return true;
}

static void name_some(void)
{
    cp_chan_t c;
    if (name_job < 0) {
        for (int i = 0; i < NAMES && name_job < 0; i++)
            if (names[i].state == NAME_QUEUED) name_job = (int8_t)i;
        if (name_job < 0) return;
        name_at = 0;
    }
    for (int k = 0; k < NAME_PER_PASS; k++, name_at++) {
        if (!cp_chan_at(name_at, &c)) {                     /* the end: the codeplug does not have it */
            names[name_job].state = NAME_NONE;
            name_job = -1;
            return;
        }
        if ((c.flags & (CP_FLAG_TRUNK | CP_FLAG_ROAM)) != CP_FLAG_TRUNK || CP_TRUNK_TG(&c) != names[name_job].tg
            || CP_TRUNK_SYS(&c) != names[name_job].sys) continue;
        names[name_job].chan = name_at;
        names[name_job].state = NAME_FOUND;
        name_new = name_job;
        name_job = -1;
        return;
    }
}

/* ---------------- interface ---------------- */
void roam_start(void)
{
    int32_t lat, lon;
    uint32_t now = hal_millis();
    memset(&roam, 0, sizeof roam);
    memset(names, 0, sizeof names);
    name_job = name_new = -1;
    scanning = move_due = false;
    roam.on = true;
    roam.dist_hm = ROAM_FAR;
    if (app.roam_site) last_good = app.roam_site - 1u;     /* (kept across power-off) */
    if (last_good >= cp_n_sites()) last_good = 0;
    if (!gps_powered()) {                                   /* ours to switch off again, unless the GPS screen has claimed it */
        gps_set_power(true);
        gps_ours = true;
    }
    t_check = now + CHECK_MS;
    if (position(&lat, &lon)) rank_begin(lat, lon, now);
    else roam_next();
    roam.hops = 0;
    app_changed |= CH_NOTICE;
}

void roam_stop(void)
{
    if (!roam.on) return;
    roamstat_unlocked();
    roam.on = roam.have = roam.locked = false;
    roam.hz = 0;
    t_stop = hal_millis();
}

/* The GPS receiver we switched on goes off again a while after the roam channel was left. */
static void tick(void)
{
    if (roam.on || !gps_ours || hal_millis() - t_stop < GPS_OFF_MS) return;
    if (!app.gps_on && gps_powered()) gps_set_power(false);
    gps_ours = false;
}

bool roam_tick(uint32_t now, bool idle)
{
    int32_t lat, lon;
    uint32_t hz = roam.hz;
    if (!roam.on) return false;
    name_some();
    roamstat_tick(now);
    if (scanning) {
        rank_some();
    } else if ((int32_t)(now - t_check) >= 0) {
        t_check = now + CHECK_MS;
        if (position(&lat, &lon)) {
            if (roam.have) {
                uint16_t d = dist_hm(lat, lon, roam.rec.lat_e5, roam.rec.lon_e5);
                if ((d + 5) / 10 != (roam.dist_hm + 5) / 10) app_changed |= CH_NOTICE;      /* shown in whole kilometres */
                roam.dist_hm = d;
            }
            if (!roam.fix || dist_hm(lat, lon, rank_lat, rank_lon) >= MOVED_HM || (int32_t)(now - t_rank) >= 0)
                rank_begin(lat, lon, now);
        } else if (roam.fix) {                              /* the position is gone: carry on from here, site by site */
            roam.fix = move_due = false;
            roam.n = 0;
            roam.dist_hm = ROAM_FAR;
            app_changed |= CH_NOTICE;
        }
    }
    if (move_due && idle) use_nearest();
    return roam.hz != hz;
}

static void print_km(uint16_t hm)
{
    if (hm == ROAM_FAR) console_printf(" dist=-");
    else console_printf(" dist=%u.%u", hm / 10, hm % 10);
}

static void print_site(const cp_site_t *s)
{
    cp_system_t sys;
    char f[12];
    console_printf(" site=\"%s\" sys=\"%s\" id=%u-%u nac=%03X", s->name, cp_system(s->system, &sys) ? sys.name : "?", s->rfss, s->site, s->nac);
    for (int i = 0; i < s->n_cc; i++) {
        fmt_freq(f, s->cc_hz[i]);
        console_printf("%s%s", i ? "," : " cc=", f);
    }
}

static bool console(char *line)
{
    cp_site_t s;
    char f[12];
    if (!strcmp(line, "roam sites")) {
        roamstat_print();
        console_printf("ok roam sites\r\n");
        return true;
    }
    if (strcmp(line, "roam")) return false;
    for (int i = 0; roam.on && i < roam.n; i++) {
        if (!cp_site(rank[i].site, &s)) continue;
        int was = roamstat_recent(rank[i].site);
        console_printf("=cand %d index=%u", i, rank[i].site);
        print_km(rank[i].dist);
        print_site(&s);
        console_printf("%s\r\n", was > 0 ? " was=ok" : was < 0 ? " was=fail" : "");
    }
    console_printf("ok roam on=%d sites=%d fix=%d cands=%u locked=%d", roam.on, cp_n_sites(), roam.fix, roam.n, roam.locked);
    if (roam.have) {
        fmt_freq(f, roam.hz);
        console_printf(" index=%u freq=%s", roam.site, f);
        print_km(roam.dist_hm);
        print_site(&roam.rec);
    }
    console_printf(" moving=%d hops=%u nacbad=%u ranks=%u gps=%d\r\n", move_due, roam.hops, roam.nac_bad, roam.ranks, gps_powered());
    return true;
}

const feature_t feat_roam = { "roam", 0, tick, console };
