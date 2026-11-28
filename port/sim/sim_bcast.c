/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Simulated broadcast receiver: a handful of fake stations so the Radio screen, tuning, seek and the
 * meters can be tested without the radio. Timing is roughly the real chip's: half a second to power
 * up, 60 ms to tune, 25 ms per channel while seeking.
 *   bcsim                 what the fake chip is doing
 *   bcsim fault on|off    behave like a chip that does not answer
 */
#include <stdlib.h>
#include <string.h>
#include "bcast.h"
#include "console.h"
#include "hal.h"

typedef struct { uint32_t khz; uint8_t mode, rssi, snr; bool stereo; } station_t;
static const station_t stations[] = {
    {  88500, BCAST_FM, 38, 24, true  }, {  91100, BCAST_FM, 52, 33, true  }, {  94700, BCAST_FM, 61, 38, true },
    {  98100, BCAST_FM, 24, 11, false }, { 101100, BCAST_FM, 47, 30, true  }, { 104300, BCAST_FM, 33, 19, true },
    { 107900, BCAST_FM, 28, 14, false },
    {    540, BCAST_AM, 44, 21, false }, {    680, BCAST_AM, 58, 27, false }, {    810, BCAST_AM, 36, 15, false },
    {   1010, BCAST_AM, 49, 23, false }, {   1260, BCAST_AM, 31, 12, false }, {   1520, BCAST_AM, 40, 18, false },
    {   5000, BCAST_AM, 35, 14, false }, {  10000, BCAST_AM, 46, 22, false }, {  15000, BCAST_AM, 29, 10, false },
    {   6070, BCAST_AM, 42, 20, false }, {   7325, BCAST_AM, 38, 17, false }, {   9580, BCAST_AM, 51, 25, false },
    {  11780, BCAST_AM, 33, 13, false }, {  15300, BCAST_AM, 37, 16, false },
};
#define NSTATIONS (int)(sizeof stations / sizeof stations[0])

static bool powered, fault, seeking;
static int mode, seek_dir, volume = 63;
static uint32_t khz, ready_at, seek_lo, seek_hi, seek_step, seek_start, seek_next;

static const station_t *station_at(uint32_t f, int m)
{
    for (int i = 0; i < NSTATIONS; i++) if (stations[i].khz == f && stations[i].mode == m) return &stations[i];
    return 0;
}

void hal_bcast_power(bool on)
{
    if (on && !powered) ready_at = hal_millis() + 500;
    powered = on;
    if (!on) seeking = false;
}

bool hal_bcast_tune(uint32_t hz, int m)
{
    uint32_t f = hz / 1000u;
    if (m == BCAST_FM ? f < 64000 || f > 108000 : f < 149 || f > 26100) return false;
    uint32_t t = hal_millis() + (m != mode ? 250 : 60);      /* the real chip restarts to change between FM and AM */
    seeking = false;
    khz = f;
    mode = m;
    if ((int32_t)(t - ready_at) > 0) ready_at = t;
    return true;
}

bool hal_bcast_seek(int dir, uint32_t lo_hz, uint32_t hi_hz, uint32_t step_hz)
{
    if (!powered || fault || !step_hz) return false;
    seeking = true;
    seek_dir = dir > 0 ? 1 : -1;
    seek_lo = lo_hz / 1000u;
    seek_hi = hi_hz / 1000u;
    seek_step = step_hz / 1000u;
    seek_start = khz;
    seek_next = hal_millis() + 25;
    return true;
}

void hal_bcast_seek_stop(void)
{
    seeking = false;
    ready_at = hal_millis() + 20;
}

int hal_bcast_state(uint32_t *hz)
{
    uint32_t now = hal_millis();
    if (hz) *hz = khz * 1000u;
    if (!powered) return BCAST_OFF;
    if (fault) return BCAST_FAULT;
    if ((int32_t)(now - ready_at) < 0) return seeking ? BCAST_SEEKING : BCAST_BUSY;
    if (!seeking) return BCAST_READY;
    while (seeking && (int32_t)(now - seek_next) >= 0) {
        seek_next += 25;
        if (seek_dir > 0) khz = khz + seek_step > seek_hi ? seek_lo : khz + seek_step;
        else khz = khz < seek_lo + seek_step ? seek_hi : khz - seek_step;
        if (station_at(khz, mode) || khz == seek_start) seeking = false;    /* found one, or been all the way round */
    }
    if (hz) *hz = khz * 1000u;
    return seeking ? BCAST_SEEKING : BCAST_READY;
}

bool hal_bcast_status(int *rssi_dbuv, int *snr_db, bool *valid, bool *stereo)
{
    uint32_t now = hal_millis();
    if (!powered || fault || seeking || (int32_t)(now - ready_at) < 0) return false;
    const station_t *s = station_at(khz, mode);
    int wobble = (int)(now / 700u % 3u) - 1;                 /* a live meter is never perfectly still */
    *rssi_dbuv = (s ? s->rssi : 6) + wobble;
    *snr_db = s ? s->snr + wobble : 0;
    *valid = s != 0;
    *stereo = s && s->stereo;
    return true;
}

void hal_bcast_volume(int vol) { volume = vol < 0 ? 0 : vol > 63 ? 63 : vol; }
const char *hal_bcast_fault(void) { return fault ? "NO ANSWER FROM CHIP" : ""; }

bool sim_bcast_console(char *line)
{
    if (!strcmp(line, "bcsim fault on") || !strcmp(line, "bcsim fault off")) fault = line[13] == 'n';
    else if (strcmp(line, "bcsim")) return false;
    console_printf("ok powered=%d fault=%d mode=%s khz=%lu seeking=%d volume=%d\r\n", powered, fault,
                   mode == BCAST_FM ? "fm" : "am", (unsigned long)khz, seeking, volume);
    return true;
}
