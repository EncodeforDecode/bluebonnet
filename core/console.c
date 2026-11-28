/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "audio.h"
#include "console.h"
#include "feature.h"
#include "radio.h"
#include "ui.h"
#include "util.h"

static char line[200];
static int  len;
static uint32_t cp_len;      /* length announced by "cp begin" */

/* Our own output coming back. The console is on the USB-C socket's data pins, and a USB charger joins
 * those two pins (or the charging cable does): everything printed is then received again. A line run as
 * a command answers "err ...", which comes back and is run in turn, without end; the radio then stayed
 * on its start-up screen. So each line printed leaves a hash of what the receiving side would hold of it
 * (the first sizeof line - 1 characters), and a line received that matches one of the last ECHO_LINES is
 * dropped unanswered. A host never sends one of our replies, so nothing real is lost. */
#define ECHO_LINES 8
static uint32_t echo_hash[ECHO_LINES], out_hash = 2166136261u;
static uint8_t  echo_next;
static int      out_len;
#define POLL_READS 4

static uint32_t fnv(uint32_t h, char c) { return (h ^ (uint8_t)c) * 16777619u; }

static void note_output(const char *p, int n)
{
    while (n--) {
        char c = *p++;
        if (c == '\r' || c == '\n') {
            if (out_len) { echo_hash[echo_next] = out_hash; echo_next = (uint8_t)((echo_next + 1) % ECHO_LINES); }
            out_hash = 2166136261u;
            out_len = 0;
        } else if (out_len < (int)sizeof line - 1) {
            out_hash = fnv(out_hash, c);
            out_len++;
        }
    }
}

static bool is_echo(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) h = fnv(h, *s++);
    for (int i = 0; i < ECHO_LINES; i++)
        if (echo_hash[i] == h) return true;
    return false;
}

void console_printf(const char *fmt, ...)
{
    char buf[420];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof buf - 1) n = sizeof buf - 1;
    note_output(buf, n);
    hal_uart_write(buf, n);
}

static const struct { const char *name; hal_key_t key; } key_names[] = {
    { "0", K_0 }, { "1", K_1 }, { "2", K_2 }, { "3", K_3 }, { "4", K_4 }, { "5", K_5 }, { "6", K_6 },
    { "7", K_7 }, { "8", K_8 }, { "9", K_9 }, { "star", K_STAR }, { "hash", K_HASH }, { "green", K_GREEN },
    { "red", K_RED }, { "up", K_UP }, { "down", K_DOWN }, { "side1", K_SIDE1 }, { "side2", K_SIDE2 },
    { "top", K_TOP }, { "ptt", K_PTT },
};

static int hex_nibble(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* "ok " and the bytes as hex, one line (codeplug and flash reads), written 32 bytes at a time: the line
 * is longer than console_printf's buffer */
static void hex_reply(const uint8_t *buf, uint32_t n)
{
    static const char digits[] = "0123456789abcdef";
    char part[65];
    console_printf("ok ");
    for (uint32_t i = 0; i < n; i += 32) {
        uint32_t k = n - i < 32 ? n - i : 32;
        for (uint32_t j = 0; j < k; j++) {
            part[2 * j] = digits[buf[i + j] >> 4];
            part[2 * j + 1] = digits[buf[i + j] & 15];
        }
        part[2 * k] = 0;
        console_printf("%s", part);
    }
    console_printf("\r\n");
}

/* spi read <addr> <n <= 256>: any part of the SPI flash (calibration, the stock channels, our region),
 * read only, for a backup from a radio already running this firmware. */
static void cmd_spi(char *arg)
{
    static uint8_t buf[256];
    char *p;
    uint32_t addr = strtoul(arg, &p, 0), n = strtoul(p, 0, 0);
    if (!n || n > sizeof buf || !hal_flash_read(addr, buf, n)) { console_printf("err spi read <addr> <1-256>\r\n"); return; }
    hex_reply(buf, n);
}

static void cmd_cp(char *arg)
{
    if (!strncmp(arg, "begin ", 6)) {
        cp_len = strtoul(arg + 6, 0, 0);
        if (!cp_len || cp_len > CP_MAX_LEN) { cp_len = 0; console_printf("err length\r\n"); return; }
        uint32_t span = (cp_len + HAL_STORE_SECTOR - 1) & ~(HAL_STORE_SECTOR - 1);
        console_printf(hal_store_erase(0, span) ? "ok\r\n" : "err erase\r\n");
    } else if (!strncmp(arg, "data ", 5)) {
        char *p;
        uint32_t off = strtoul(arg + 5, &p, 0);
        uint8_t buf[80];
        uint32_t n = 0;
        while (*p == ' ') p++;
        while (n < sizeof buf && hex_nibble(p[0]) >= 0 && hex_nibble(p[1]) >= 0) {
            buf[n++] = (uint8_t)(hex_nibble(p[0]) << 4 | hex_nibble(p[1]));
            p += 2;
        }
        if (!n || *p || !cp_len || off + n > cp_len) { console_printf("err data\r\n"); return; }
        console_printf(hal_store_write(off, buf, n) ? "ok\r\n" : "err write\r\n");
    } else if (!strcmp(arg, "end")) {
        cp_len = 0;
        app_reload_codeplug();
        console_printf(cp_from_store() ? "ok\r\n" : "err invalid codeplug, using built-in\r\n");
    } else if (!strncmp(arg, "read ", 5)) {    /* read <off> <n <= 64>: the codeplug in use, back as hex */
        char *p;
        uint32_t off = strtoul(arg + 5, &p, 10), n = strtoul(p, 0, 10);
        uint8_t buf[64];
        if (!n || n > sizeof buf || !cp_read(off, buf, n)) { console_printf("err read <off> <1-64> inside the codeplug\r\n"); return; }
        hex_reply(buf, n);
    } else if (!strcmp(arg, "info")) {
        const cp_header_t *h = cp_header();
        console_printf("ok source=%s zones=%d chans=%d sites=%d len=%lu crc=%08lx alias=%s\r\n",
                       cp_from_store() ? "flash" : "builtin", h->n_zones, h->n_chans, cp_n_sites(),
                       (unsigned long)h->length, (unsigned long)h->crc, h->alias);
    } else {
        console_printf("err cp begin <len> | data <off> <hex> | end | read <off> <n> | info\r\n");
    }
}

static bool events;                           /* "events on": push a "! ..." line whenever the state changes */
static const char *const mod_name[] = { "FM", "NFM", "AM" };

static void print_status(const char *prefix)
{
    char f[12];
    int noise, floor;
    fmt_freq(f, app.chan_rec.rx_hz);
    hal_radio_quality(&noise, &floor);
    console_printf("%s zone=%d chan=%d direct=%d freq=%s mode=%s tone=%04x rx=%d bars=%d rssi=%d noise=%d floor=%d "
                   "scan=%d mon=%d lock=%d watch=%d wx=%d night=%d muted=%d sql=%d light=%d bright=%d hang=%d batt=%d "
                   "step=%lu wxalert=%d mdc=%d gps=%d wzone=%d wchan=%d zones=%d chans=%d cpcrc=%08lx "
                   "zname=\"%s\" cname=\"%s\" notice=\"%s\" screen=\"%s\" accepted=%d\r\n",
                   prefix, app.zone, app.chan, app.direct, f, mod_name[app.chan_rec.mod % 3], app.chan_rec.rx_tone,
                   app.rx_open, app.bars, app.rssi, noise, floor, app.scanning, app.monitor, app.locked, app.watch_on,
                   app.wx_alert_active, app.night, app.muted, app.squelch == SQL_PER_CHANNEL ? -1 : app.squelch,
                   app.light, app.bright, app.scan_hang, hal_battery_pct(), (unsigned long)app.step_hz, app.wx_alert, app.mdc_on, app.gps_on,
                   app.watch_zone, app.watch_chan, cp_header()->n_zones, cp_header()->n_chans,
                   (unsigned long)cp_header()->crc, app.zone_rec.name, app.chan_rec.name, app.notice,
                   !ui_current() ? "BOOT" : ui_current()->title ? ui_current()->title : "HOME", app.accepted == DISCLAIMER_VERSION);
}

/* set <name> <value>: the settings and switches the screens also change */
static bool cmd_set(char *arg)
{
    char *val = strchr(arg, ' ');
    if (!val) return false;
    *val++ = 0;
    int v = atoi(val);
    if (!strcmp(arg, "scan")) app_set_scan(v != 0);
    else if (!strcmp(arg, "mon")) app_set_monitor(v != 0);
    else if (!strcmp(arg, "lock")) { app.locked = v != 0; app_changed |= CH_STATUS; }
    else if (!strcmp(arg, "night")) { app.night = v != 0; app_changed |= CH_THEME; }
    else if (!strcmp(arg, "muted")) { app.muted = v != 0; audio_set_muted(app.muted); app_changed |= CH_STATUS; }
    else if (!strcmp(arg, "light") && v >= 0 && v < APP_LIGHT_STEPS) app.light = (uint8_t)v;
    else if (!strcmp(arg, "bright") && v >= 0 && v <= 4) { app.bright = (uint8_t)v; app_changed |= CH_THEME; }
    else if (!strcmp(arg, "hang") && v >= 1 && v <= 30) app.scan_hang = (uint8_t)v;
    else if (!strcmp(arg, "watch")) { app.watch_on = v != 0; app_changed |= CH_STATUS; }
    else if (!strcmp(arg, "wxalert")) app.wx_alert = v != 0;
    else if (!strcmp(arg, "mdc")) app.mdc_on = v != 0;
    else if (!strcmp(arg, "enc")) app.show_enc = v != 0;
    else if (!strcmp(arg, "level") && v >= 0 && v <= 2) { app.voice_raw = v == 0; app.voice_soft = v == 1; }    /* 0 raw, 1 even, 2 loud */
    else if (!strcmp(arg, "txenable")) { app.tx_enable = v != 0; app_changed |= CH_STATUS; }
    else if (!strcmp(arg, "busylock")) app.busy_lock = v != 0;
    else if (!strcmp(arg, "tot") && v >= 0 && v < 4) app.tx_tot = (uint8_t)v;
    else if (!strcmp(arg, "sql") && v >= -1 && v <= 9) {
        app.squelch = v < 0 ? SQL_PER_CHANNEL : (uint8_t)v;
        if (app.direct) app_tune_direct(app.chan_rec.rx_hz, app.chan_rec.mod, app.chan_rec.rx_tone);
        else app_select(app.zone, app.chan);
    }
    else return false;
    app_settings_changed();
    return true;
}

static void cmd_ls(char *arg)                  /* "ls": zones.  "ls <zone>": its channels.  Rows start with "=". */
{
    cp_zone_t z;
    cp_chan_t c;
    char f[12];
    if (!*arg) {
        for (int i = 0; cp_zone(i, &z); i++) console_printf("= %d %d \"%s\"\r\n", i, z.count, z.name);
        console_printf("ok %d\r\n", cp_header()->n_zones);
        return;
    }
    if (!cp_zone(atoi(arg), &z)) { console_printf("err no such zone\r\n"); return; }
    for (int i = 0; cp_chan(&z, i, &c); i++) {
        fmt_freq(f, c.rx_hz);
        console_printf("= %d %s %s %04x %d \"%s\"\r\n", i, f, mod_name[c.mod % 3], c.rx_tone, c.flags & CP_FLAG_SCAN, c.name);
    }
    console_printf("ok %d\r\n", z.count);
}

static void run(char *s)
{
    if (!*s) return;
    for (int i = 0; i < n_features; i++)
        if (features[i]->console && features[i]->console(s)) return;
    if (!strcmp(s, "get")) { print_status("ok"); return; }
    if (!strncmp(s, "set ", 4)) { console_printf(cmd_set(s + 4) ? "ok\r\n" : "err set <scan|mon|lock|night|muted|light|bright|hang|watch|wxalert|mdc|sql> <value>\r\n"); return; }
    if (!strcmp(s, "ls") || !strncmp(s, "ls ", 3)) { cmd_ls(s + 2 + (s[2] == ' ')); return; }
    if (!strcmp(s, "events on") || !strcmp(s, "events off")) { events = s[8] == 'n'; console_printf("ok\r\n"); return; }
    if (!strncmp(s, "tune ", 5)) {              /* tune <MHz> [FM|NFM|AM] [tone word, hex] */
        char *p = s + 5;                        /* integer arithmetic: no floating-point library in the firmware */
        uint32_t hz = 0, scale = 100000;
        while (*p >= '0' && *p <= '9') hz = hz * 10 + (uint32_t)(*p++ - '0');
        hz *= 1000000u;
        if (*p == '.') for (p++; *p >= '0' && *p <= '9'; p++, scale /= 10) hz += (uint32_t)(*p - '0') * scale;
        uint8_t mod = MOD_NFM;
        while (*p == ' ') p++;
        for (int m = 0; m < 3; m++) {
            size_t n = strlen(mod_name[m]);
            if (!strncmp(p, mod_name[m], n) && (p[n] == ' ' || !p[n])) { mod = (uint8_t)m; p += n; break; }
        }
        uint16_t tone = (uint16_t)strtoul(p, 0, 16);
        console_printf(app_tune_direct(hz, mod, tone) ? "ok\r\n" : "err cannot tune that frequency\r\n");
        return;
    }
    if (!strcmp(s, "ping")) {
        console_printf("ok %s %s %s\r\n", FW_ID, FW_VERSION, hal_name());
    } else if (!strcmp(s, "state")) {
        char f[12];
        fmt_freq(f, app.chan_rec.rx_hz);
        console_printf("ok zone=%d chan=%d zname=\"%s\" cname=\"%s\" freq=%s rx=%d rssi=%d scan=%d mon=%d night=%d\r\n",
                       app.zone, app.chan, app.zone_rec.name, app.chan_rec.name, f, app.rx_open, app.rssi,
                       app.scanning, app.monitor, app.night);
    } else if (!strncmp(s, "key ", 4)) {
        char *name = s + 4, *opt = strchr(name, ' ');
        if (opt) *opt++ = 0;
        for (unsigned i = 0; i < sizeof key_names / sizeof key_names[0]; i++) {
            if (strcmp(name, key_names[i].name)) continue;
            /* plain = a tap; "long" = a hold then release; "down" (or "hold") / "up" = the two halves */
            if (opt && !strcmp(opt, "up")) { ui_key(key_names[i].key, EV_RELEASE); console_printf("ok\r\n"); return; }
            ui_key(key_names[i].key, EV_PRESS);
            if (opt && !strcmp(opt, "long")) ui_key(key_names[i].key, EV_LONG);
            if (!opt || (strcmp(opt, "hold") && strcmp(opt, "down"))) ui_key(key_names[i].key, EV_RELEASE);
            console_printf("ok\r\n");
            return;
        }
        console_printf("err unknown key\r\n");
    } else if (!strncmp(s, "sel ", 4)) {
        char *p;
        int z = (int)strtol(s + 4, &p, 10), c = (int)strtol(p, 0, 10);
        console_printf(app_select(z, c) ? "ok\r\n" : "err no such channel\r\n");
    } else if (!strncmp(s, "alias ", 6)) {       /* show a caller ID / talkgroup line for 5 s */
        app_notice(s + 6, 5000);
        console_printf("ok\r\n");
    } else if (!strncmp(s, "play ", 5)) {
        audio_play((sound_id_t)atoi(s + 5));
        console_printf("ok\r\n");
    } else if (!strncmp(s, "color ", 6)) {      /* color <slot 0-7> <rrggbb>: try a theme colour live */
        char *p;
        int slot = (int)strtol(s + 6, &p, 10);
        unsigned long rgb = strtoul(p, 0, 16);
        console_printf(ui_set_color(slot, RGB565((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255)) ? "ok\r\n" : "err slot 0-7\r\n");
    } else if (!strncmp(s, "bl ", 3)) {         /* bl <0-255>: backlight level */
        hal_backlight((uint8_t)atoi(s + 3));
        console_printf("ok\r\n");
    } else if (!strncmp(s, "cp ", 3)) {
        cmd_cp(s + 3);
    } else if (!strcmp(s, "scope")) {
        ui_scope_print();
    } else if (!strncmp(s, "scope settle ", 13)) {     /* scope settle <1-30 ms>: radio_probe's wait after a retune */
        int ms = atoi(s + 13);
        if (ms < 1 || ms > 30) { console_printf("err scope settle <1-30>\r\n"); return; }
        radio_probe_settle_ms = (uint8_t)ms;
        console_printf("ok scope settle %d\r\n", ms);
    } else if (!strncmp(s, "spi read ", 9)) {
        cmd_spi(s + 9);
    } else if (!hal_console_ext(s)) {
        console_printf("err unknown command (ping get set ls tune sel key events alias play color bl cp spi watch recent mdc tonescan wxalert gps p25 imbe; radio: rx bk bkf cap capstat capflat gpsraw gpspower)\r\n");
    }
}

/* With "events on", report every change of what "get" shows, at most ten times a second. */
static void push_events(void)
{
    static uint32_t last_sig, next;
    if (!events || (int32_t)(hal_millis() - next) < 0) return;
    uint32_t sig = crc32_update(0, &app.chan_rec, sizeof app.chan_rec);
    uint32_t flags = (uint32_t)app.zone << 20 | (uint32_t)app.chan << 8 | app.rx_open << 7 | app.scanning << 6 | app.monitor << 5 |
                     app.locked << 4 | app.night << 3 | app.muted << 2 | app.watch_on << 1 | app.wx_alert_active;
    sig = crc32_update(sig, &flags, sizeof flags);
    sig = crc32_update(sig, app.notice, sizeof app.notice);
    sig += (uint32_t)app.bars;
    if (sig == last_sig) return;
    last_sig = sig;
    next = hal_millis() + 100;
    print_status("!");
}

void console_poll(void)
{
    push_events();
    uint8_t buf[64];
    int n;
    /* At most POLL_READS reads a pass: whatever arrives, the rest of the main loop runs (a codeplug sent
     * at 115200 is 11.5 bytes a millisecond, and the 512-byte receive ring holds the rest meanwhile). */
    for (int reads = 0; reads < POLL_READS && (n = hal_uart_read(buf, sizeof buf)) > 0; reads++) {
        for (int i = 0; i < n; i++) {
            char c = (char)buf[i];
            if (c == '\r' || c == '\n') {
                line[len] = 0;
                len = 0;
                if (line[0] && is_echo(line)) continue;
                run(line);
            } else if (len < (int)sizeof line - 1) {
                line[len++] = c;
            }
        }
    }
}
