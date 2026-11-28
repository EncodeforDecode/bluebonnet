/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* The disclaimer: shown after the start-up screen until it has been accepted on this radio (app.accepted,
 * kept with the settings once a codeplug is in flash). Four pages; the rocker or the green key pages on,
 * holding green on the last page accepts. Changing DISCLAIMER_VERSION shows it again on every radio. */
#include "audio.h"
#include "ui.h"

#define LINES 8

static const char *const pages[][LINES + 1] = {
    { "PLEASE READ 1/4",
      "Bluebonnet is free,", "unofficial firmware.", "It is not made or", "supported by Radtel.", "",
      "NO WARRANTY: it may", "misbehave or harm", "this radio." },
    { "TRANSMIT 2/4",
      "Transmit is OFF until", "you turn it on (Menu).", "Ham bands need an", "amateur license.",
      "GMRS needs a license,", "and GMRS/MURS radios", "must be FCC certified:", "this one is not." },
    { "LISTENING 3/4",
      "Trunked and P25", "channels never", "transmit.", "", "Encrypted calls are", "not decoded.",
      "Scanner laws vary:", "check yours." },
    { "ACCEPT 4/4",
      "You are responsible", "for how you use", "this radio.", "", "Hold GREEN to accept.", "", "RED: back a page.", "" },
};
#define PAGES ((int)(sizeof pages / sizeof pages[0]))

static int page;

static void draw(void)
{
    ui_line(UI_BODY_Y + 4, 28, &font_m, pages[page][0], ALIGN_CENTER, th->fg);
    for (int i = 0; i < LINES; i++)
        ui_line(UI_BODY_Y + 34 + i * 25, 25, &font_s, pages[page][i + 1], ALIGN_LEFT, th->fg);
    ui_softkeys(page == PAGES - 1 ? "Accept" : "Next", NULL, page ? "Back" : "", false);
}

static void enter(void)
{
    page = 0;
    draw();
}

static void turn(int to)
{
    if (to < 0 || to >= PAGES || to == page) { audio_play(SND_BONK); return; }
    page = to;
    audio_play(SND_SCROLL);
    draw();
}

static void key(hal_key_t key, key_ev_t ev)
{
    if (key == K_GREEN && ev == EV_LONG && page == PAGES - 1) {
        app.accepted = DISCLAIMER_VERSION;
        app_settings_changed();
        audio_play(SND_CONFIRM);
        ui_home();
        return;
    }
    if (ev != EV_PRESS) return;
    if (key == K_DOWN || (key == K_GREEN && page < PAGES - 1)) turn(page + 1);
    else if (key == K_UP || key == K_RED) turn(page - 1);
}

const screen_t scr_disclaimer = { "BLUEBONNET", enter, key, 0, 0, 0 };
