/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* GPS: NMEA 0183 parser, position and time.
 *
 * Bytes from the receiver are collected into one line buffer. A sentence is used only if it starts
 * with '$', is printable, fits the buffer and carries a correct "*hh" checksum; anything else is
 * dropped whole, so line noise and half sentences at power-up cannot produce a position. RMC and
 * GGA are decoded from any talker ($GP, $GN, $BD...). No floating point: see gps.h for the units. */
#include <string.h>
#include "console.h"
#include "feature.h"
#include "app.h"
#include "gps.h"
#include "hal.h"

#define LINE_MAX   96               /* NMEA allows 82; longer lines are dropped, not truncated */
#define FIELDS     12               /* RMC and GGA need fields 0..9 */
#define TICK_BYTES 64               /* per main-loop pass, so a burst never holds up the loop */

gps_fix_t gps_fix;
static char     line[LINE_MAX];
static uint8_t  len;
static bool     in_line, powered, opened;
static uint16_t n_good, n_bad;      /* sentences accepted / rejected, for the console */

/* ---------------- numbers ---------------- */
/* "123.456" with `decimals` = 1 gives 1234: a decimal number scaled by 10^decimals, further digits
 * dropped. False for an empty field, a stray character, or a value too big to hold. */
static bool parse_fixed(const char *s, int decimals, int32_t *out)
{
    bool neg = false;
    uint32_t v = 0;
    int digits = 0, frac = -1;
    if (*s == '-') { neg = true; s++; }
    for (; *s; s++) {
        if (*s == '.') {
            if (frac >= 0) return false;
            frac = 0;
            continue;
        }
        if (*s < '0' || *s > '9') return false;
        digits++;
        if (frac >= 0 && frac++ >= decimals) continue;
        if (v > 200000000u) return false;
        v = v * 10 + (uint32_t)(*s - '0');
    }
    if (!digits) return false;
    for (int i = frac < 0 ? 0 : frac; i < decimals; i++) {
        if (v > 200000000u) return false;
        v *= 10;
    }
    *out = neg ? -(int32_t)v : (int32_t)v;
    return true;
}

static int two(const char *s)       /* two digits, or -1 */
{
    if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9') return -1;
    return (s[0] - '0') * 10 + (s[1] - '0');
}

static bool three_pairs(const char *s, int *a, int *b, int *c)   /* hhmmss[.sss] or ddmmyy */
{
    if (strlen(s) < 6) return false;
    *a = two(s); *b = two(s + 2); *c = two(s + 4);
    return *a >= 0 && *b >= 0 && *c >= 0;
}

static void parse_time(const char *s)
{
    int h, m, sec;
    if (!three_pairs(s, &h, &m, &sec) || h > 23 || m > 59 || sec > 60) return;
    gps_fix.hour = (uint8_t)h; gps_fix.min = (uint8_t)m; gps_fix.sec = (uint8_t)sec;
    gps_fix.has_time = true;
}

static void parse_date(const char *s)
{
    int d, m, y;
    if (!three_pairs(s, &d, &m, &y) || d < 1 || d > 31 || m < 1 || m > 12) return;
    gps_fix.day = (uint8_t)d; gps_fix.month = (uint8_t)m; gps_fix.year = (uint8_t)y;
    gps_fix.has_date = true;
}

/* "ddmm.mmmm" + hemisphere to degrees x 1e6. */
static bool parse_angle(const char *s, const char *hemi, char pos, char neg, int max_deg, int32_t *out)
{
    int32_t v;
    if ((hemi[0] != pos && hemi[0] != neg) || hemi[1]) return false;
    if (!parse_fixed(s, 5, &v) || v < 0) return false;
    int32_t deg = v / 10000000, min_e5 = v % 10000000;      /* v is ddmm.mmmmm x 1e5 */
    if (min_e5 >= 6000000 || deg > max_deg || (deg == max_deg && min_e5)) return false;
    v = deg * 1000000 + (min_e5 + 3) / 6;                   /* minutes x 1e5 / 60 = degrees x 1e6 / 6 */
    *out = hemi[0] == neg ? -v : v;
    return true;
}

/* Both coordinates or neither: half a position is worse than the old one. */
static bool parse_position(const char *lat, const char *ns, const char *lon, const char *ew)
{
    int32_t la, lo;
    if (!parse_angle(lat, ns, 'N', 'S', 90, &la) || !parse_angle(lon, ew, 'E', 'W', 180, &lo)) return false;
    gps_fix.lat_e6 = la;
    gps_fix.lon_e6 = lo;
    gps_fix.has_pos = gps_fix.valid = true;
    gps_fix.fix_ms = hal_millis();
    return true;
}

/* ---------------- sentences ---------------- */
static void rmc(const char *const *f)
{
    int32_t v;
    parse_time(f[1]);
    parse_date(f[9]);
    if (f[2][0] != 'A' || !parse_position(f[3], f[4], f[5], f[6])) { gps_fix.valid = false; return; }
    gps_fix.speed_dkn = parse_fixed(f[7], 1, &v) && v >= 0 ? (uint16_t)(v > 9999 ? 9999 : v) : 0;
    gps_fix.has_course = parse_fixed(f[8], 1, &v) && v >= 0 && v <= 3600;
    gps_fix.course_ddeg = gps_fix.has_course ? (uint16_t)v : 0;
}

static void gga(const char *const *f)
{
    int32_t v;
    parse_time(f[1]);
    gps_fix.quality = parse_fixed(f[6], 0, &v) && v >= 0 && v <= 9 ? (uint8_t)v : 0;
    gps_fix.sats = parse_fixed(f[7], 0, &v) && v >= 0 && v <= 99 ? (uint8_t)v : 0;
    if (!gps_fix.quality || !parse_position(f[2], f[3], f[4], f[5])) { gps_fix.valid = false; return; }
    gps_fix.has_alt = parse_fixed(f[9], 1, &v) && v > -100000 && v < 600000;
    if (gps_fix.has_alt) gps_fix.alt_dm = v;
}

static int hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c |= 0x20;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* s is the text between '$' and the line end. */
static bool sentence(char *s, int n)
{
    const char *f[FIELDS];
    uint8_t sum = 0;
    int nf = 1;
    if (n < 9 || s[n - 3] != '*' || hex(s[n - 2]) < 0 || hex(s[n - 1]) < 0) return false;
    for (int i = 0; i < n - 3; i++) sum ^= (uint8_t)s[i];
    if (sum != (hex(s[n - 2]) << 4 | hex(s[n - 1]))) return false;
    s[n - 3] = 0;

    for (int i = 0; i < FIELDS; i++) f[i] = "";             /* fields the sentence does not have read as empty */
    f[0] = s;
    for (char *p = s; *p; p++) {
        if (*p != ',') continue;
        *p = 0;
        if (nf < FIELDS) f[nf++] = p + 1;
    }
    if (strlen(f[0]) != 5) return true;                     /* proprietary and odd sentences: valid, not ours */
    if (!strcmp(f[0] + 2, "RMC")) rmc(f);
    else if (!strcmp(f[0] + 2, "GGA")) gga(f);
    else return true;
    gps_fix.seq++;
    return true;
}

static void feed(uint8_t c)
{
    if (c == '$') { in_line = true; len = 0; return; }     /* a '$' always starts over: garbage before it is forgotten */
    if (!in_line) return;
    if (c == '\r' || c == '\n') {
        in_line = false;
        line[len] = 0;
        if (sentence(line, len)) n_good++; else n_bad++;
        return;
    }
    if (c < 0x20 || c > 0x7E || len >= LINE_MAX - 1) { in_line = false; n_bad++; return; }
    line[len++] = (char)c;
}

/* ---------------- interface ---------------- */
bool gps_powered(void) { return powered; }

void gps_set_power(bool on)
{
    uint8_t old[16];
    powered = on;
    hal_gps_power(on);
    /* Whatever sat in the port's buffer since the receiver last ran is history, not a position. */
    for (int i = 0; on && i < 128 && hal_gps_read(old, sizeof old) > 0; i++) { }
    in_line = false;
    gps_fix.valid = false;                      /* the last position stays, marked as old */
    gps_fix.quality = gps_fix.sats = 0;
    gps_fix.seq++;
}

void gps_screen_opened(void)
{
    if (opened) return;
    opened = true;
    gps_set_power(true);
    app.gps_on = true;
    app_settings_changed();
}

uint32_t gps_age_ms(void) { return gps_fix.has_pos ? hal_millis() - gps_fix.fix_ms : UINT32_MAX; }

bool gps_grid(char out[7])
{
    if (!gps_fix.has_pos) { memcpy(out, "------", 7); return false; }
    uint32_t lon = (uint32_t)(gps_fix.lon_e6 + 180000000), lat = (uint32_t)(gps_fix.lat_e6 + 90000000);
    if (lon >= 360000000u) lon = 359999999u;    /* the date line and the north pole belong to the last square */
    if (lat >= 180000000u) lat = 179999999u;
    out[0] = (char)('A' + lon / 20000000u);  lon %= 20000000u;    /* fields: 20 x 10 degrees */
    out[1] = (char)('A' + lat / 10000000u);  lat %= 10000000u;
    out[2] = (char)('0' + lon / 2000000u);   lon %= 2000000u;     /* squares: 2 x 1 degrees */
    out[3] = (char)('0' + lat / 1000000u);   lat %= 1000000u;
    out[4] = (char)('a' + lon * 12u / 1000000u);                  /* subsquares: 5 x 2.5 minutes */
    out[5] = (char)('a' + lat * 24u / 1000000u);
    out[6] = 0;
    return true;
}

static void init(void)
{
    /* No persisted setting yet: the receiver starts switched off (it draws about as much as the
     * rest of the radio on standby) until the GPS screen is opened. */
    powered = opened = false;
    hal_gps_power(false);
    if (app.gps_on) { opened = true; gps_set_power(true); }   /* it was on when the radio was switched off */
}

static void tick(void)
{
    uint8_t buf[16];
    if (!powered) return;
    for (int total = 0, n; total < TICK_BYTES && (n = hal_gps_read(buf, sizeof buf)) > 0; total += n)
        for (int i = 0; i < n; i++) feed(buf[i]);
    if (gps_fix.valid && hal_millis() - gps_fix.fix_ms > GPS_STALE_MS) { gps_fix.valid = false; gps_fix.seq++; }
}

static void print_e6(const char *name, int32_t v)
{
    uint32_t a = v < 0 ? (uint32_t)-v : (uint32_t)v;
    console_printf(" %s=%s%lu.%06lu", name, v < 0 ? "-" : "", (unsigned long)(a / 1000000u), (unsigned long)(a % 1000000u));
}

static bool console(char *s)
{
    const gps_fix_t *g = &gps_fix;
    char grid[7];
    if (strcmp(s, "gps")) return false;         /* "gps <sentence>" belongs to the simulator */
    gps_grid(grid);
    console_printf("ok power=%d valid=%d age=%ld q=%d sats=%d", powered, g->valid,
                   g->has_pos ? (long)gps_age_ms() : -1L, g->quality, g->sats);
    print_e6("lat", g->lat_e6);
    print_e6("lon", g->lon_e6);
    console_printf(" alt=%s%ld.%ld kn=%d.%d crs=%d.%d utc=%02d:%02d:%02d date=20%02d-%02d-%02d grid=%s good=%u bad=%u\r\n",
                   g->alt_dm < 0 ? "-" : "", (long)(g->alt_dm < 0 ? -g->alt_dm : g->alt_dm) / 10,
                   (long)(g->alt_dm < 0 ? -g->alt_dm : g->alt_dm) % 10, g->speed_dkn / 10, g->speed_dkn % 10,
                   g->course_ddeg / 10, g->course_ddeg % 10, g->hour, g->min, g->sec, g->year, g->month, g->day,
                   grid, n_good, n_bad);
    return true;
}

const feature_t feat_gps = { "gps", init, tick, console };
