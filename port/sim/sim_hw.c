/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Simulated hardware for the receiver extras and the GPS, driven from the console so features can be
 * tested without a radio:
 *   gps <NMEA sentence>     feed one sentence to the GPS port (the line ending is added)
 *   tone <hex word>|off     what a tone scan will find: "tone 161f" = CTCSS 156.7 (type 1, 1567 = 0x61F),
 *                           "tone 2013" = DCS 023 (type 2, octal 023 = 0x013), "tone 3013" = DCS 023 inverted
 *   wxtone on|off           NOAA 1050 Hz alert tone present
 *   mdc <op> <arg> <id>     deliver one MDC1200 packet (hex), e.g. "mdc 01 80 1234"
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "console.h"
#include "hal.h"

static uint8_t gps_buf[1024];
static int gps_head, gps_tail;
static bool gps_on, wx_tone, mdc_ready, tonescan_running;
static uint16_t tone_word, mdc_id;
static uint8_t mdc_op, mdc_arg;
static uint32_t tonescan_since;

void hal_gps_power(bool on) { gps_on = on; }

int hal_gps_read(uint8_t *buf, int max)
{
    int n = 0;
    while (gps_on && n < max && gps_tail != gps_head) {
        buf[n++] = gps_buf[gps_tail];
        gps_tail = (gps_tail + 1) % (int)sizeof gps_buf;
    }
    return n;
}

void hal_tonescan_start(void) { tonescan_running = true; tonescan_since = hal_millis(); }
void hal_tonescan_stop(void) { tonescan_running = false; }

bool hal_tonescan_result(uint16_t *tone)       /* a real decoder needs a moment: answer after 400 ms */
{
    if (!tonescan_running || !tone_word || !hal_radio_carrier() || hal_millis() - tonescan_since < 400) return false;
    *tone = tone_word;
    return true;
}

bool hal_radio_wx_tone(void) { return wx_tone && hal_radio_carrier(); }

bool hal_mdc_poll(uint8_t *op, uint8_t *arg, uint16_t *unit_id)
{
    if (!mdc_ready) return false;
    mdc_ready = false;
    *op = mdc_op; *arg = mdc_arg; *unit_id = mdc_id;
    return true;
}

int hal_capture(uint16_t *buf, int samples, uint32_t rate_hz)   /* a 1200 Hz tone around mid-scale */
{
    for (int i = 0; i < samples; i++)
        buf[i] = (uint16_t)(2048 + ((i * 1200u * 4 / rate_hz) % 4 < 2 ? 600 : -600));
    return samples;
}

bool sim_hw_console(char *line)
{
    if (!strncmp(line, "gps ", 4)) {
        for (const char *p = line + 4; *p; p++) { gps_buf[gps_head] = (uint8_t)*p; gps_head = (gps_head + 1) % (int)sizeof gps_buf; }
        gps_buf[gps_head] = '\r'; gps_head = (gps_head + 1) % (int)sizeof gps_buf;
        gps_buf[gps_head] = '\n'; gps_head = (gps_head + 1) % (int)sizeof gps_buf;
    } else if (!strcmp(line, "tone off")) {
        tone_word = 0;
    } else if (!strncmp(line, "tone ", 5)) {
        tone_word = (uint16_t)strtoul(line + 5, 0, 16);
    } else if (!strcmp(line, "wxtone on") || !strcmp(line, "wxtone off")) {
        wx_tone = line[8] == 'n';
    } else if (!strncmp(line, "mdc ", 4)) {
        unsigned a, b, c;
        if (sscanf(line + 4, "%x %x %x", &a, &b, &c) != 3) { console_printf("err mdc <op> <arg> <id>\r\n"); return true; }
        mdc_op = (uint8_t)a; mdc_arg = (uint8_t)b; mdc_id = (uint16_t)c; mdc_ready = true;
    } else {
        return false;
    }
    console_printf("ok\r\n");
    return true;
}
