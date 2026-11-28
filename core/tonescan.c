/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Tone scan: find the CTCSS / DCS tone on the current frequency.
 *
 * Every answer from the receiver's decoder restarts it, so each answer is a fresh measurement: a
 * tone is believed only when the same word comes back TONESCAN_CONFIRM times in a row, because a
 * decoder listening to noise or to the start of a transmission will happily report a wrong tone. */
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "console.h"
#include "feature.h"
#include "tonescan.h"
#include "util.h"

#define POLL_MS 20

tonescan_t tonescan;
static uint32_t next_poll;

void tonescan_format(char *out, int size, uint16_t tone)
{
    unsigned v = TONE_VALUE(tone);
    switch (TONE_TYPE(tone)) {
    case 1:  snprintf(out, (size_t)size, "%u.%u Hz", v / 10, v % 10); break;
    case 2:
    case 3:  snprintf(out, (size_t)size, "D%03o %c", v & 0777, TONE_TYPE(tone) == 2 ? 'N' : 'I'); break;
    default: str_copy(out, "none", (size_t)size); break;
    }
}

void tonescan_start(void)
{
    tonescan.running = true;
    tonescan.carrier = false;
    tonescan.tone = 0;
    tonescan.hits = 0;
    tonescan.freq_hz = app.chan_rec.rx_hz;
    next_poll = hal_millis();
    hal_tonescan_start();
}

void tonescan_stop(void)
{
    if (!tonescan.running) return;
    tonescan.running = false;
    hal_tonescan_stop();
}

static void tick(void)
{
    uint16_t tone;
    uint32_t now = hal_millis();
    if (!tonescan.running || (int32_t)(now - next_poll) < 0) return;
    next_poll = now + POLL_MS;

    bool carrier = app.tune_ok && hal_radio_carrier();
    if (carrier != tonescan.carrier) {
        tonescan.carrier = carrier;
        /* A half-heard tone does not carry over to the next transmission; a found one stays, so it
         * can still be read (and used) after the signal has gone. */
        if (!tonescan_found()) { tonescan.tone = 0; tonescan.hits = 0; }
        if (carrier) hal_tonescan_start();
    }
    if (!carrier || !hal_tonescan_result(&tone)) return;
    if (TONE_TYPE(tone) == 0 || TONE_VALUE(tone) == 0) tone = 0;   /* "no tone" is not a result */
    if (tone && tone == tonescan.tone) {
        if (tonescan.hits < 99) tonescan.hits++;
    } else {
        tonescan.tone = tone;
        tonescan.hits = tone ? 1 : 0;
    }
    hal_tonescan_start();                       /* listen again: the next answer confirms or replaces this one */
}

static bool console(char *line)
{
    char text[12], f[12];
    if (strcmp(line, "tonescan")) return false;
    tonescan_format(text, sizeof text, tonescan.tone);
    fmt_freq(f, tonescan.freq_hz);
    console_printf("ok running=%d carrier=%d freq=%s tone=%04x hits=%d found=%d \"%s\"\r\n", tonescan.running,
                   tonescan.carrier, f, tonescan.tone, tonescan.hits, tonescan_found(), text);
    return true;
}

const feature_t feat_tonescan = { "tonescan", 0, tick, console };
