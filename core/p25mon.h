/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25 control-channel monitor: holds the receiver on a control channel and runs p25cc on its audio. */
#ifndef P25MON_H
#define P25MON_H
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool     on;
    bool     log;                   /* push every verified message to the console as "!p25 <hex>" */
    uint32_t freq_hz;
    uint32_t gaps;                  /* times samples were lost because the main loop was busy elsewhere */
    uint32_t voice_hz;              /* not 0: the receiver is on this voice channel for now and p25vc has the samples */
    bool     voice_p2;              /* ... or, the channel being a Phase 2 (TDMA) one, p25p2 has them */
} p25mon_t;
extern p25mon_t p25mon;

bool p25mon_start(uint32_t hz);     /* false: that frequency cannot be tuned, or this board cannot sample */
bool p25mon_keep(uint32_t hz);      /* start, or take the receiver back after a retune without forgetting the system */
void p25mon_stop(void);             /* back to the selected channel */
/* While the monitor runs: move the receiver to a voice channel and hand its samples to the voice decoder
 * (p25vc.c; false: that frequency cannot be tuned, the monitor is back on the control channel), and back
 * to the control channel, where the control decoder carries on with what it knew. */
bool p25mon_voice(uint32_t hz);
/* The same for a Phase 2 (TDMA) voice channel: its samples go to p25p2.c, which reads logical channel `slot`
 * (0 or 1) with the system's WACN, system ID and NAC as the control channel has given them. */
bool p25mon_voice_p2(uint32_t hz, unsigned slot);
bool p25mon_control(void);
#endif
