/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* NOAA weather alert. Before a warning the weather service sends a 1050 Hz tone for about ten
 * seconds. With the setting on and a weather channel tuned, three unbroken seconds of that tone
 * raise the alert: orange bar, notice, alarm sound, and the squelch held open (monitor) so the
 * warning that follows is heard whatever the squelch thinks of it.
 *
 * A feature cannot see keys, so "acknowledged" means: the user turned monitor off (the side key
 * does that on release), the channel changed, or three minutes passed. */
#include <string.h>
#include "app.h"
#include "audio.h"
#include "console.h"
#include "feature.h"
#include "wxalert.h"

#define POLL_MS     50
#define TONE_MS     3000u           /* speech and music touch 1050 Hz for moments; the alarm holds it */
#define HOLD_MS     180000u         /* the squelch stays open this long unless acknowledged */
#define REARM_MS    300000u         /* one alarm per warning: the tone is often sent more than once */

static uint32_t next_poll, tone_since, raised_at, alert_hz, watch_hz;
static bool tone_on, rearm_wait, forced_monitor;

bool wxalert_is_noaa(uint32_t hz)
{
    return hz >= 162400000u && hz <= 162550000u && (hz - 162400000u) % 25000u == 0;
}

void wxalert_raise(void)
{
    raised_at = hal_millis();
    rearm_wait = true;
    tone_on = false;
    alert_hz = app.chan_rec.rx_hz;
    forced_monitor = !app.monitor;              /* monitor that was already on stays the user's */
    app.wx_alert_active = true;
    app_changed |= CH_STATUS;
    app_notice("WEATHER ALERT", 10000);
    audio_play(SND_EMERGENCY);
    app_set_monitor(true);
}

void wxalert_ack(void)
{
    if (!app.wx_alert_active) return;
    app.wx_alert_active = false;
    app_changed |= CH_STATUS;
    if (forced_monitor) app_set_monitor(false);
    forced_monitor = false;
}

static void tick(void)
{
    uint32_t now = hal_millis();
    if ((int32_t)(now - next_poll) < 0) return;
    next_poll = now + POLL_MS;

    if (rearm_wait && now - raised_at >= REARM_MS) rearm_wait = false;

    if (app.wx_alert_active) {
        if (!app.monitor) forced_monitor = false;   /* the user closed it: nothing left to undo */
        if (!app.monitor || app.chan_rec.rx_hz != alert_hz || now - raised_at >= HOLD_MS) wxalert_ack();
        return;
    }

    bool tone = app.wx_alert && !rearm_wait && app.tune_ok && wxalert_is_noaa(app.chan_rec.rx_hz) &&
                hal_radio_carrier() && hal_radio_wx_tone();
    if (!tone || app.chan_rec.rx_hz != watch_hz) {   /* a tone timed on one channel does not count on the next */
        watch_hz = app.chan_rec.rx_hz;
        tone_on = false;
    }
    if (!tone) return;
    if (!tone_on) { tone_on = true; tone_since = now; }
    if (now - tone_since >= TONE_MS) wxalert_raise();
}

static bool console(char *line)
{
    if (!strcmp(line, "wxalert test")) {
        wxalert_raise();
    } else if (strcmp(line, "wxalert")) {
        return false;
    }
    uint32_t now = hal_millis();
    console_printf("ok enabled=%d noaa=%d active=%d tone_ms=%lu hold_left=%lu rearm_left=%lu\r\n", app.wx_alert,
                   wxalert_is_noaa(app.chan_rec.rx_hz), app.wx_alert_active,
                   (unsigned long)(tone_on ? now - tone_since : 0),
                   (unsigned long)(app.wx_alert_active ? (HOLD_MS - (now - raised_at)) / 1000u : 0),
                   (unsigned long)(rearm_wait ? (REARM_MS - (now - raised_at)) / 1000u : 0));
    return true;
}

const feature_t feat_wxalert = { "wxalert", 0, tick, console };
