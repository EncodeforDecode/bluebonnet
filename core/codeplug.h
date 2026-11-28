/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Codeplug: zones and channels, as one binary blob built by `bluebonnet codeplug build`.
 *
 *   header (36 bytes) | n_zones x zone (20 bytes) | n_chans x channel (32 bytes) | n_systems x system (64 bytes)
 *   [ site table: 8 bytes ("SITE", record count, record size) | n_sites x site (48 bytes) ]
 *
 * All little-endian. A zone owns the consecutive channels [first, first + count). The site table is
 * optional: a codeplug without one ends after the systems, as every codeplug did before there were sites.
 * The radio uses the copy in SPI flash when it is valid, otherwise the one compiled in. */
#ifndef CODEPLUG_H
#define CODEPLUG_H
#include <stdbool.h>
#include <stdint.h>

#define CP_MAGIC   0x31504352u   /* "RCP1" */
#define CP_VERSION 1
#define CP_NAME    16
#define CP_MAX_LEN 0x1F000u      /* store bytes reserved for the codeplug */

#define CP_FLAG_SCAN 0x01        /* channel takes part in zone scan */
#define CP_FLAG_ENC  0x02        /* trunked talkgroup that is sometimes encrypted */
#define CP_FLAG_TRUNK 0x80       /* a talkgroup on a trunked system: rx_hz = the control channel (tuned as wide
                                  * FM, never opened to the speaker), tx_hz = system index << 16 | talkgroup
                                  * (0 = any talkgroup of the zone); see trunk.h */
#define CP_FLAG_ROAM 0x40        /* with CP_FLAG_TRUNK: the roaming channel. Any clear talkgroup, on whichever site
                                  * of the site table is near (roam.h); rx_hz is only a frequency that tunes */
#define CP_TRUNK_TG(c)  ((uint16_t)((c)->tx_hz & 0xFFFFu))
#define CP_TRUNK_SYS(c) ((int)((c)->tx_hz >> 16))
#define CP_MAX_CC 9
#define CP_SITE_MAGIC 0x45544953u   /* "SITE" */
#define CP_SITE_CC 4

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version, n_zones, n_chans, n_systems;
    uint32_t length;             /* whole blob */
    uint32_t crc;                /* CRC-32 of everything after the header */
    char     alias[CP_NAME];     /* unit ID / callsign shown on screen */
} cp_header_t;

typedef struct __attribute__((packed)) {
    char     name[CP_NAME];
    uint16_t first, count;
} cp_zone_t;

typedef struct __attribute__((packed)) {
    char     name[CP_NAME];
    uint32_t rx_hz, tx_hz;       /* tx_hz is 0 except on GMRS channels; this firmware is receive-only anyway */
    uint16_t rx_tone, tx_tone;
    uint8_t  mod, flags, squelch, power;
} cp_chan_t;

typedef struct __attribute__((packed)) {
    char     name[CP_NAME];
    uint16_t nac, sysid;         /* 0 = not given */
    uint32_t wacn;
    uint8_t  n_cc, pad[3];
    uint32_t cc_hz[CP_MAX_CC];   /* control channels, the usual one first */
} cp_system_t;

/* A site of a trunked system: where it is and its control channels (only ones the radio can tune). */
typedef struct __attribute__((packed)) {
    char     name[CP_NAME];
    int32_t  lat_e5, lon_e5;     /* degrees x 1e5, north and east positive */
    uint16_t nac;                /* 0 = not given */
    uint8_t  system;             /* index of its system */
    uint8_t  rfss, site;         /* as the control channel announces them */
    uint8_t  n_cc;
    uint8_t  pad[2];
    uint32_t cc_hz[CP_SITE_CC];  /* control channels, as listed */
} cp_site_t;

bool cp_system(int index, cp_system_t *out);
int  cp_n_sites(void);                               /* 0: the codeplug has no site table */
bool cp_site(int index, cp_site_t *out);
bool cp_chan_at(int index, cp_chan_t *out);          /* by position in the whole codeplug, 0 .. n_chans - 1 */
bool cp_load(void);                                  /* (re)select the source; false = only the built-in is valid */
bool cp_from_store(void);
bool cp_read(uint32_t off, void *buf, uint32_t n);      /* the raw bytes of the codeplug in use (built-in or flash) */
const cp_header_t *cp_header(void);
bool cp_zone(int zone, cp_zone_t *out);
bool cp_chan(const cp_zone_t *zone, int index, cp_chan_t *out);

extern const uint8_t  cp_builtin[];                  /* core/gen/codeplug_default.c */
extern const uint32_t cp_builtin_len;
#endif
