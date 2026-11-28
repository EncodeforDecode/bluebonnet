/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* GPS: the position and time decoded from the receiver's NMEA sentences. Integers only. */
#ifndef GPS_H
#define GPS_H
#include <stdbool.h>
#include <stdint.h>

#define GPS_STALE_MS 5000u          /* a fix not repeated for this long is no longer a fix */

typedef struct {
    bool     valid;                 /* the receiver has a fix, and said so within GPS_STALE_MS */
    bool     has_pos;               /* lat / lon hold a position (the last known one when !valid) */
    bool     has_time, has_date, has_alt, has_course;
    uint8_t  quality;               /* GGA fix quality: 0 none, 1 GPS, 2 differential... */
    uint8_t  sats;                  /* satellites in use */
    uint8_t  hour, min, sec;        /* UTC */
    uint8_t  day, month, year;      /* year is two digits */
    uint8_t  seq;                   /* changes whenever a sentence updated anything */
    int32_t  lat_e6, lon_e6;        /* degrees x 1e6, north and east positive */
    int32_t  alt_dm;                /* 0.1 m above mean sea level */
    uint16_t speed_dkn;             /* 0.1 knot */
    uint16_t course_ddeg;           /* 0.1 degree true */
    uint32_t fix_ms;                /* hal_millis() when the position was last reported */
} gps_fix_t;
extern gps_fix_t gps_fix;

bool     gps_powered(void);
void     gps_set_power(bool on);
void     gps_screen_opened(void);   /* the first time the GPS screen opens, the receiver is switched on */
uint32_t gps_age_ms(void);          /* since the position was reported; UINT32_MAX if there never was one */
bool     gps_grid(char out[7]);     /* Maidenhead locator, e.g. "EM10dg"; false (and "------") without a position */
#endif
