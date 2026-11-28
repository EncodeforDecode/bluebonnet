/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Activity log: the last channels the squelch opened on. */
#ifndef RECENT_H
#define RECENT_H
#include <stdbool.h>
#include <stdint.h>
#include "codeplug.h"

#define RECENT_MAX    24
#define RECENT_DIRECT 0xFF      /* zone: a directly tuned frequency, not a codeplug channel */
enum { RECENT_LIVE = 1, RECENT_ID = 2, RECENT_EMERGENCY = 4, RECENT_MOD_SHIFT = 4 };

typedef struct {                /* 36 bytes */
    uint32_t hz;
    uint32_t start_ms, end_ms;  /* hal_millis() */
    uint16_t unit_id;           /* MDC1200 caller, if RECENT_ID */
    uint16_t chan;
    uint8_t  zone;
    int8_t   peak;              /* dBm */
    uint8_t  flags;             /* RECENT_*, modulation in bits 4-5 */
    char     name[CP_NAME];
} recent_t;

int  recent_count(void);
const recent_t *recent_get(int i);              /* 0 = newest; NULL past the end */
uint16_t recent_serial(void);                   /* goes up by one for every new entry */
uint32_t recent_age_s(const recent_t *e);       /* seconds since it was last heard; 0 while it is being heard */
void recent_set_unit(uint16_t unit_id, bool emergency);   /* tag what is being received now */
void recent_clear(void);
#endif
