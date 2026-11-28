/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Screen framework: theme, status row, alert bar, softkey strip, list widget, display timer, key lock
 * and screen switching. The screens themselves live in ui_*.c. Status icons, softkey wording and the
 * coloured alert bar are in the style of a public-safety radio's front display;
 * the layout follows this radio's own controls. */
#include <stdio.h>
#include <string.h>
#include "audio.h"
#include "tx.h"
#include "ui.h"
#include "wxalert.h"
#include "util.h"

/* ---------------- theme ---------------- */
/* The LCD is a TN panel: pastel and mid-grey fills wash out and pick up a blue cast, so both themes
 * use pure white / black fields and dark bars. Colours can be tried live over the console
 * ("color <slot> <rrggbb>") before being baked in here. */
static theme_t day = { {
    RGB565(255, 255, 255), RGB565(0, 0, 0), RGB565(70, 80, 76), RGB565(36, 52, 60), RGB565(255, 255, 255),
    RGB565(36, 52, 60), RGB565(255, 255, 255), RGB565(0, 150, 50) } };
static theme_t night = { {
    RGB565(0, 0, 0), RGB565(235, 240, 236), RGB565(150, 160, 155), RGB565(48, 64, 72), RGB565(255, 255, 255),
    RGB565(235, 240, 236), RGB565(0, 0, 0), RGB565(40, 220, 90) } };
const theme_t *th = &day;

static const screen_t *screen;
static bool booting;
static uint32_t boot_until;

/* ---------------- display timer ---------------- */
static const uint8_t bright_level[5] = { 60, 65, 70, 76, 255 };   /* the stock firmware's five steps */
static uint32_t last_activity;
static bool dark;
static hal_key_t swallowed;          /* the key that woke the display: ignored until released */

static void wake(void)
{
    last_activity = hal_millis();
    if (dark) { dark = false; hal_backlight(bright_level[app.bright % 5]); }
}

/* ---------------- drawing helpers ---------------- */
void ui_icon(int x, int y, const char *const *rows, int n, uint16_t color)
{
    for (int r = 0; r < n; r++)
        for (int c = 0; rows[r][c]; c++) {
            if (rows[r][c] != '#') continue;
            int run = 1;
            while (rows[r][c + run] == '#') run++;
            gfx_fill(x + c * 2, y + r * 2, run * 2, 2, color);
            c += run - 1;
        }
}

void ui_triangle(int cx, int cy, int size, int dir, uint16_t color)
{
    for (int i = 0; i < size; i++) {
        int span = 2 * i + 1;
        if (dir == 0) gfx_fill(cx - i, cy - size / 2 + i, span, 1, color);
        else if (dir == 1) gfx_fill(cx - i, cy + size / 2 - i, span, 1, color);
        else if (dir == 2) gfx_fill(cx - size / 2 + i, cy - i, 1, span, color);
        else gfx_fill(cx + size / 2 - i, cy - i, 1, span, color);
    }
}

void ui_line(int y, int h, const font_t *f, const char *text, int align, uint16_t fg)
{
    gfx_text_box(UI_MARGIN, y, UI_WIDTH, h, f, text, align, fg, th->bg);
}

void ui_clear_body(void)
{
    gfx_fill(0, UI_BODY_Y, LCD_W, UI_BODY_H, th->bg);
}

static const char *const ic_antenna[] = { "#..#..#", ".#.#.#.", "..###..", "...#...", "...#...", "...#...", "...#...",
                                          "...#...", "...#..." };
static const char *const ic_scan[] = { "#######...", ".....##...", "....##....", "...##.....", "..##...#..",
                                       ".##.....#.", "##########", "........#.", ".......#.." };
static const char *const ic_monitor[] = { "....#...", "...##...", "#####.#.", "#####..#", "#####..#", "#####.#.",
                                          "...##...", "....#..." };
static const char *const ic_mute[] = { "....#.....", "...##.....", "#####.#..#", "#####..##.", "#####..##.",
                                       "#####.#..#", "...##.....", "....#....." };
static const char *const ic_lock[] = { "..####..", ".#....#.", ".#....#.", "########", "########", "###..###",
                                       "########", "########" };
static const char *const ic_watch[] = { "########", "#......#", "#.####.#", "#.#..#.#", "#.####.#", "#......#",
                                        "########" };   /* dual watch: a channel inside a channel */
#define ROWS(a) (int)(sizeof(a) / sizeof(a)[0])

/* ---------------- status row ---------------- */
/* Each part repaints only when its own content changed (or on force). */
static void status_bar(const char *title, bool force)
{
    static int shown_bars = -1, shown_seg = -1, shown_flags = -1;
    static char shown_title[24];

    if (force || app.bars != shown_bars) {              /* antenna, with green bars while receiving */
        shown_bars = app.bars;
        gfx_fill(0, 0, 58, UI_STATUS_H, th->bg);
        ui_icon(6, 6, ic_antenna, ROWS(ic_antenna), th->fg);
        for (int i = 0; i < 4; i++) {
            int h = 6 + i * 4, x = 24 + i * 8;
            gfx_fill(x, 24 - h, 6, h, i < app.bars ? th->rx : th->dim);
            if (i >= app.bars) gfx_fill(x + 1, 25 - h, 4, h - 2, th->bg);      /* not lit: outline only */
        }
    }

    int flags = app.scanning | app.monitor << 1 | app.muted << 2 | app.locked << 3 | app.watch_on << 4;
    if (title) {                                        /* centre: a screen title... */
        if (force || strcmp(title, shown_title) || flags != shown_flags) {
            shown_flags = flags;
            str_copy(shown_title, title, sizeof shown_title);
            gfx_text_box(58, 0, 144, UI_STATUS_H, &font_s, title, ALIGN_CENTER, th->fg, th->bg);
            if (app.locked) ui_icon(180, 7, ic_lock, ROWS(ic_lock), th->fg);
        }
    } else if (force || flags != shown_flags || shown_title[0]) {   /* ...or the state icons */
        shown_flags = flags;
        shown_title[0] = 0;
        gfx_fill(58, 0, 144, UI_STATUS_H, th->bg);
        int x = 64;
        if (app.scanning) { ui_icon(x, 6, ic_scan, ROWS(ic_scan), th->fg); x += 30; }
        if (app.monitor) { ui_icon(x, 7, ic_monitor, ROWS(ic_monitor), th->fg); x += 26; }
        if (app.muted) { ui_icon(x, 7, ic_mute, ROWS(ic_mute), th->fg); x += 30; }
        if (app.watch_on) { ui_icon(x, 8, ic_watch, ROWS(ic_watch), th->fg); x += 26; }
        if (app.locked) ui_icon(x, 7, ic_lock, ROWS(ic_lock), th->fg);
    }

    int pct = hal_battery_pct();                        /* battery: four segments, red when nearly flat */
    int seg = pct > 75 ? 4 : pct > 50 ? 3 : pct > 25 ? 2 : pct > 10 ? 1 : 0;
    if (force || seg != shown_seg) {
        shown_seg = seg;
        gfx_fill(202, 0, 38, UI_STATUS_H, th->bg);
        gfx_fill(216, 3, 6, 3, th->fg);                 /* terminal */
        gfx_fill(212, 6, 14, 21, th->fg);
        gfx_fill(214, 8, 10, 17, th->bg);
        for (int i = 0; i < 4; i++)
            if (i < seg || (seg == 0 && i == 0))
                gfx_fill(215, 21 - i * 4, 8, 3, seg == 0 ? COL_RED : th->rx);
    }
}

/* Coloured bar under the status row: orange emergency, red critical, green while receiving. */
static void alert_bar(bool force)
{
    static uint16_t shown;
    uint16_t c = th->bg;
    if (tx_active()) c = COL_RED;
    else if (app.emergency_until || app.wx_alert_active) c = COL_ORANGE;
    else if (!app.tune_ok || hal_battery_pct() <= 10) c = COL_RED;
    else if (app.rx_open) c = th->rx;
    if (!force && c == shown) return;
    shown = c;
    gfx_fill(0, UI_ALERT_Y, LCD_W, UI_ALERT_H, c);
}

/* ---------------- softkey strip: [green bar] [rocker] [red bar] ---------------- */
void ui_softkeys(const char *left, const char *mid, const char *right, bool paged)
{
    int cy = UI_SOFT_Y + UI_SOFT_H / 2 + 1;
    gfx_fill(0, UI_SOFT_Y, LCD_W, 2, th->fg);
    gfx_text_box(0, UI_SOFT_Y + 2, 79, UI_SOFT_H - 2, &font_s, left, ALIGN_CENTER, th->bar_fg, th->bar);
    gfx_text_box(81, UI_SOFT_Y + 2, 78, UI_SOFT_H - 2, &font_s, mid ? mid : "", ALIGN_CENTER, th->bar_fg, th->bar);
    gfx_text_box(161, UI_SOFT_Y + 2, 79, UI_SOFT_H - 2, &font_s, right, ALIGN_CENTER, th->bar_fg, th->bar);
    gfx_fill(79, UI_SOFT_Y + 2, 2, UI_SOFT_H - 2, th->bar_fg);
    gfx_fill(159, UI_SOFT_Y + 2, 2, UI_SOFT_H - 2, th->bar_fg);
    if (!mid) {
        ui_triangle(112, cy, 7, 0, th->bar_fg);
        ui_triangle(128, cy, 7, 1, th->bar_fg);
    }
    if (paged) {                                        /* "*" and "#" turn the softkey pages */
        ui_triangle(8, cy, 6, 2, th->bar_fg);
        ui_triangle(LCD_W - 9, cy, 6, 3, th->bar_fg);
    }
}

/* ---------------- list widget ---------------- */
void ui_list_draw_row(ui_list_t *l, int index)
{
    int row = index - l->top;
    if (row < 0 || row >= UI_LIST_ROWS) return;
    char label[28] = "", value[16] = "";
    bool sel = index == l->sel && index < l->count;
    uint16_t fg = sel ? th->sel_fg : th->fg, bg = sel ? th->sel_bg : th->bg;
    int y = UI_LIST_Y + row * UI_LIST_ROW_H;
    if (index < l->count) {
        l->label(index, label, sizeof label);
        if (l->value) l->value(index, value, sizeof value);
    }
    int vw = value[0] ? gfx_text_width(&font_s, value) + 12 : 0;
    gfx_fill(0, y, UI_MARGIN, UI_LIST_ROW_H, bg);
    gfx_text_box(UI_MARGIN, y, LCD_W - UI_MARGIN - vw, UI_LIST_ROW_H, &font_m, label, ALIGN_LEFT, fg, bg);
    if (vw) gfx_text_box(LCD_W - vw, y, vw, UI_LIST_ROW_H, &font_s, value, ALIGN_LEFT, sel ? th->sel_fg : th->dim, bg);
}

void ui_list_draw(ui_list_t *l)
{
    if (l->sel >= l->count) l->sel = l->count ? l->count - 1 : 0;
    if (l->sel < l->top) l->top = l->sel;
    if (l->sel >= l->top + UI_LIST_ROWS) l->top = l->sel - UI_LIST_ROWS + 1;
    for (int r = 0; r < UI_LIST_ROWS; r++) ui_list_draw_row(l, l->top + r);
}

bool ui_list_key(ui_list_t *l, hal_key_t key, key_ev_t ev)
{
    if ((key != K_UP && key != K_DOWN) || (ev != EV_PRESS && ev != EV_REPEAT)) return false;
    if (!l->count) return true;
    audio_play(SND_SCROLL);
    int old = l->sel, top = l->top;
    l->sel = (l->sel + (key == K_DOWN ? 1 : l->count - 1)) % l->count;
    if (l->sel < l->top) l->top = l->sel;
    if (l->sel >= l->top + UI_LIST_ROWS) l->top = l->sel - UI_LIST_ROWS + 1;
    if (top != l->top) ui_list_draw(l);
    else { ui_list_draw_row(l, old); ui_list_draw_row(l, l->sel); }
    return true;
}

/* ---------------- boot splash ---------------- */
static void boot_draw(void)
{
    uint16_t bg = RGB565(0, 0, 0), fg = RGB565(230, 236, 232);
    gfx_fill(0, 0, LCD_W, LCD_H, bg);
    gfx_text_box(0, 92, LCD_W, 50, &font_l, FW_NAME, ALIGN_CENTER, RGB565(90, 140, 255), bg);
    gfx_text_box(0, 142, LCD_W, 26, &font_s, "for the Radtel RT-880G", ALIGN_CENTER, fg, bg);
    gfx_text_box(0, 186, LCD_W, 34, &font_m, cp_header()->alias, ALIGN_CENTER, RGB565(120, 190, 140), bg);
    gfx_text_box(0, 280, LCD_W, 26, &font_s, "v" FW_VERSION, ALIGN_CENTER, RGB565(120, 130, 125), bg);
}

/* After the start-up screen: the disclaimer until it has been accepted on this radio, then home. */
static void leave_boot(void)
{
    if (app.accepted != DISCLAIMER_VERSION) ui_show(&scr_disclaimer);
    else ui_home();
}

/* ---------------- screen switching ---------------- */
void ui_show(const screen_t *s)
{
    if (screen && screen != s && screen->leave) screen->leave();
    screen = s;
    booting = false;
    th = app.night ? &night : &day;
    ui_clear_body();
    status_bar(s->title, true);
    alert_bar(true);
    s->enter();
    app_changed = 0;
}

void ui_home(void) { ui_show(&scr_home); }
const screen_t *ui_current(void) { return screen; }

bool ui_set_color(int slot, uint16_t color)
{
    if (slot < 0 || slot >= C_COUNT) return false;
    (app.night ? &night : &day)->slot[slot] = color;
    if (!booting) ui_show(screen);
    return true;
}

void ui_init(void)
{
    boot_until = hal_millis() + 2500;
    last_activity = hal_millis();
    hal_backlight(bright_level[app.bright % 5]);
    screen = &scr_home;
    booting = true;
    boot_draw();
}

void ui_key(hal_key_t key, key_ev_t ev)
{
    /* A dark display only wakes on the first press; that key does nothing else until released.
     * The monitor side key is the exception: it wakes the display and opens the squelch at once. */
    if (key == swallowed) {
        if (ev == EV_RELEASE) swallowed = K_NONE;
        return;
    }
    if (dark && ev == EV_PRESS && key != K_SIDE1) {
        swallowed = key;
        wake();
        return;
    }
    wake();
    if (booting) {
        if (ev == EV_PRESS) { swallowed = key; leave_boot(); }     /* that key does nothing else until released */
        return;
    }
    if (app.wx_alert_active && ev == EV_PRESS) {        /* any key acknowledges a weather alert */
        wxalert_ack();
        return;
    }
    /* Key lock: hold "*" (the key with the padlock) to lock or unlock. While locked only the
     * monitor key, PTT and the orange button get through. */
    if (key == K_STAR) {                                /* a tap of "*" reaches the screen only on release */
        static bool pending;
        if (ev == EV_PRESS) { pending = true; return; }
        if (ev == EV_LONG) {
            pending = false;
            app.locked = !app.locked;
            audio_play(SND_CONFIRM);
            app_notice(app.locked ? "KEYS LOCKED" : "KEYS UNLOCKED", 1500);
            app_changed |= CH_STATUS;
            return;
        }
        if (ev == EV_RELEASE && pending) {
            pending = false;
            if (app.locked) { audio_play(SND_BONK); app_notice("LOCKED - HOLD *", 1500); return; }
            screen->key(K_STAR, EV_PRESS);
            screen->key(K_STAR, EV_RELEASE);
        }
        return;
    }
    if (app.locked && key != K_SIDE1 && key != K_PTT && key != K_TOP) {
        if (ev == EV_PRESS) { audio_play(SND_BONK); app_notice("LOCKED - HOLD *", 1500); }
        return;
    }
    screen->key(key, ev);
}

void ui_tick(void)
{
    uint32_t now = hal_millis();
    if (booting) {
        if ((int32_t)(now - boot_until) >= 0) leave_boot();
        return;
    }
    if (app.emergency_until && (int32_t)(now - app.emergency_until) >= 0) {
        app.emergency_until = 0;
        app_changed |= CH_STATUS;
    }

    /* display timer: a call, a notice or an emergency keeps the display lit (and lights it) */
    if (app.rx_open || app.notice[0] || app.emergency_until || app.wx_alert_active) wake();
    uint32_t secs = app_light_secs[app.light % APP_LIGHT_STEPS];
    if (!dark && secs && now - last_activity >= secs * 1000u) {
        dark = true;
        hal_backlight(0);
    }

    if (screen->tick) screen->tick();
    uint32_t what = app_changed;
    if (!what) return;
    app_changed = 0;
    if (what & CH_THEME) {
        if (!dark) hal_backlight(bright_level[app.bright % 5]);
        ui_show(screen);
        return;
    }
    if (what & (CH_STATUS | CH_RX)) status_bar(screen->title, false);
    alert_bar(false);
    if (screen->update) screen->update(what);
}
