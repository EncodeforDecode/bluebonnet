/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Screen framework. A screen is one file that fills in a screen_t; the framework owns the status
 * row, the alert bar, the softkey strip, the display timer, the key lock and screen switching.
 *
 *   status row   y 0..29     antenna + bars, icons or a title, battery          (framework)
 *   alert bar    y 30..37    green receiving / orange emergency / red critical  (framework)
 *   body         y 38..271   the screen's own area (UI_BODY_Y .. UI_SOFT_Y)
 *   softkeys     y 272..319  [green bar] [rocker] [red bar]                     (ui_softkeys)
 */
#ifndef UI_H
#define UI_H
#include "app.h"
#include "gfx.h"
#include "input.h"

/* ---- theme ---- */
enum { C_BG, C_FG, C_DIM, C_BAR, C_BAR_FG, C_SEL_BG, C_SEL_FG, C_RX, C_COUNT };
typedef union {
    struct { uint16_t bg, fg, dim, bar, bar_fg, sel_bg, sel_fg, rx; };
    uint16_t slot[C_COUNT];
} theme_t;
extern const theme_t *th;                      /* the active theme: always draw with these colours */
#define COL_ORANGE RGB565(255, 130, 0)
#define COL_RED    RGB565(225, 25, 25)

/* ---- layout ---- */
#define UI_MARGIN   10
#define UI_STATUS_H 30
#define UI_ALERT_Y  30
#define UI_ALERT_H  8
#define UI_BODY_Y   38
#define UI_SOFT_Y   272
#define UI_SOFT_H   (LCD_H - UI_SOFT_Y)
#define UI_BODY_H   (UI_SOFT_Y - UI_BODY_Y)
#define UI_WIDTH    (LCD_W - 2 * UI_MARGIN)

/* ---- screens ---- */
typedef struct screen {
    const char *title;                         /* shown in the status row; NULL = scan/monitor/mute icons */
    void (*enter)(void);                       /* draw the body and the softkeys (the frame is already drawn) */
    void (*key)(hal_key_t key, key_ev_t ev);
    void (*update)(uint32_t changed);          /* optional: app_changed bits (CH_*) since the last call */
    void (*tick)(void);                        /* optional: every main-loop pass while this screen shows */
    void (*leave)(void);                       /* optional */
} screen_t;

void ui_init(void);
void ui_key(hal_key_t key, key_ev_t ev);
void ui_tick(void);
void ui_show(const screen_t *s);               /* switch screen: draws the frame, then calls s->enter() */
void ui_home(void);                            /* back to the home screen */
const screen_t *ui_current(void);
bool ui_set_color(int slot, uint16_t color);   /* 0 bg, 1 text, 2 dim text, 3 bar, 4 bar text, 5 select bg, 6 select text, 7 receive */

/* ---- widgets ---- */
/* mid: text, or NULL for an up/down pair meaning "the rocker scrolls". paged: draw the < > marks. */
void ui_softkeys(const char *left, const char *mid, const char *right, bool paged);
/* One body line across the width (margins applied): fills its box, text vertically centred. */
void ui_line(int y, int h, const font_t *f, const char *text, int align, uint16_t fg);
void ui_clear_body(void);
/* Icon from rows of '#' and '.', each art pixel drawn 2 x 2. The caller clears the box first. */
void ui_icon(int x, int y, const char *const *rows, int n, uint16_t color);
void ui_triangle(int cx, int cy, int size, int dir, uint16_t color);   /* dir: 0 up, 1 down, 2 left, 3 right */

/* Scrolling list: up to UI_LIST_ROWS rows; label() writes row text, value() (optional) right-aligned text. */
#define UI_LIST_Y     44
#define UI_LIST_ROW_H 38
#define UI_LIST_ROWS  6
typedef struct {
    int count, sel, top;
    void (*label)(int index, char *buf, int size);
    void (*value)(int index, char *buf, int size);   /* may be NULL */
} ui_list_t;
void ui_list_draw(ui_list_t *l);               /* all rows */
void ui_list_draw_row(ui_list_t *l, int index);
bool ui_list_key(ui_list_t *l, hal_key_t key, key_ev_t ev);   /* handles the rocker (with sound); true if it did */

/* ---- the screens ---- */
extern const screen_t scr_home, scr_zones, scr_info;
void ui_scope_print(void);                     /* console "scope" */
extern const screen_t scr_menu, scr_vfo, scr_scope, scr_recent, scr_gps, scr_tonescan, scr_p25, scr_disclaimer;
#endif
