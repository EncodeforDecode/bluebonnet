/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Trunked talkgroup channels.
 *
 * A codeplug channel flagged CP_FLAG_TRUNK is a talkgroup on a trunked P25 system: its rx_hz is the
 * system's control channel and CP_TRUNK_TG() the talkgroup (0 = any talkgroup of its zone: the
 * "<zone> ALL" channel that `bluebonnet` puts first in a trunked zone). While one is selected this module
 * keeps the control-channel monitor (p25mon) running there and says whether a talkgroup of interest
 * has a call up, and where. A call granted in the clear is followed to its voice channel and played
 * (trunkrx.c), unless following is switched off ("trunk follow off").
 * A channel that also carries CP_FLAG_ROAM is the roaming channel: any talkgroup, on the site that roam.c
 * picks from the GPS position. */
#ifndef TRUNK_H
#define TRUNK_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { TRUNK_OFF, TRUNK_SEARCH, TRUNK_IDLE, TRUNK_ACTIVE };

typedef struct {
    uint8_t  state;                 /* TRUNK_* */
    uint16_t want_tg;               /* the selected talkgroup; 0 = any of the zone's */
    uint16_t tg;                    /* TRUNK_ACTIVE: the talkgroup with a call up */
    uint32_t hz;                    /* ... its voice channel (0: band plan not heard yet) */
    bool     encrypted, enc_known;
    bool     tdma;                  /* ... is on a TDMA (Phase 2) channel */
    char     name[16];              /* ... its name from the codeplug */
    uint16_t calls;                 /* calls of interest seen since the channel was selected */
    uint32_t tdma_skipped;          /* since power-on: clear calls not followed because their channel is TDMA and
                                     * Phase 2 following is off, or the network's identity was not known yet */
} trunk_t;
extern trunk_t trunk;

/* Is this talkgroup one the selected channel asks for? Its name from the codeplug goes to name[]. */
bool trunk_wants(uint16_t tg, char *name, size_t size);
#endif
