/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* What roaming met on the way: per-site counters since power-on, in RAM, for a drive. Every site of the
 * table that roaming has tried has a row (ROAMSTAT_SITES at most; the least used makes room): times its
 * control channel locked and for how long, its messages and their rate per second (best and worst), the
 * calls followed there, their voice frames and the unusable ones by phase, the calls not followed because
 * they were TDMA or encrypted, when it was first and last met (uptime seconds), how far it was when last
 * locked, and when it last failed. roam.c uses the last two facts to order its candidates (roamstat_recent).
 * Console: "roam sites". */
#ifndef ROAMSTAT_H
#define ROAMSTAT_H
#include <stdbool.h>
#include <stdint.h>

#define ROAMSTAT_SITES 14           /* 36 bytes each: with the rest of what the drive needed, 600 bytes of RAM */

void roamstat_locked(void);             /* roam.site's control channel decodes now: a lock begins */
void roamstat_unlocked(void);           /* ... and has ended (lost, or another site chosen) */
void roamstat_failed(uint16_t site);    /* none of its control channels decoded, or the one that did went dead */
void roamstat_tick(uint32_t now);       /* every main-loop pass while roaming */
/* +1: the site decoded lately and has not failed since; -1: it failed lately; 0: neither, or not met. */
int roamstat_recent(uint16_t site);
/* The roaming site's share of the following (nothing when not roaming). */
void roamstat_call(void);               /* a call was followed */
void roamstat_skip(void);               /* a call was not, being TDMA (Phase 2 off, network unknown) or encrypted */
void roamstat_visit(bool p2, uint32_t frames, uint32_t unusable);   /* a visit's voice frames and the unusable ones */
void roamstat_print(void);              /* the "=site" rows, in the order the sites were first met */
#endif
