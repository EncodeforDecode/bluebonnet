/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Roaming: which site of a trunked P25 system to listen to, from where we are.
 *
 * A codeplug channel flagged CP_FLAG_TRUNK | CP_FLAG_ROAM ("P25 NEARBY") belongs to no one system: the
 * codeplug's site table (codeplug.h, every system's sites together) says where each site is and what its
 * control channels are, the GPS says where we are, and this module says which control channel trunk.c
 * should be on. trunk.c still does everything else, exactly as on a talkgroup channel: it holds the
 * control channel, tells this module when it decodes and when it has been dead too long, and follows the
 * calls. See roam.c for the rules. */
#ifndef ROAM_H
#define ROAM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "codeplug.h"

#define ROAM_FAR 0xFFFFu            /* a distance that is not known */

typedef struct {
    bool     on;                    /* the roam channel is selected */
    bool     have;                  /* rec / site / hz name a site */
    bool     locked;                /* ... and its control channel decodes (and carries the site's NAC) */
    bool     fix;                   /* the candidates are the sites nearest to the GPS position; false: no
                                     * position, every site of the table takes its turn */
    uint8_t  n;                     /* ranked candidates (0 without a position) */
    uint16_t site;                  /* index in the site table */
    uint16_t dist_hm;               /* how far it is, in units of 100 m; ROAM_FAR without a position */
    uint32_t hz;                    /* the control channel to be on; 0 = none (no site table) */
    cp_site_t rec;                  /* the site's record: name, system, NAC, control channels */
    /* since the channel was selected */
    uint16_t hops;                  /* control channels given up */
    uint16_t nac_bad;               /* ... because they decoded with another NAC than the site's */
    uint16_t ranks;                 /* times the candidates were ranked */
} roam_t;
extern roam_t roam;

void roam_start(void);              /* the roam channel was selected: GPS on, rank, pick the first site */
void roam_stop(void);
/* Every main-loop pass while on. idle: no call is being received or played, so the receiver may be moved.
 * true: roam.hz has changed. */
bool roam_tick(uint32_t now, bool idle);
void roam_next(void);               /* this control channel is dead: the site's next one, then the next site */
/* The control channel we are on decodes. false: with a NAC that is not this site's (someone else's
 * channel on the same frequency); the caller moves on. */
bool roam_decoding(void);
void roam_lost(void);               /* ... and no longer does */
/* The name the codeplug gives a talkgroup of the locked site's system, in any zone. false: not known
 * (yet): the codeplug is searched a little per pass, and roam_named() reports a name found later. */
bool roam_tg_name(uint16_t tg, char *out, size_t size);
bool roam_named(uint16_t *tg, char *out, size_t size);
#endif
