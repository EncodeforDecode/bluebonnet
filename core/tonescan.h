/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Tone scan: find the CTCSS / DCS tone of the signal on the tuned frequency. The TONE SCAN screen
 * starts and stops it; the feature does the listening and keeps the last result for the console. */
#ifndef TONESCAN_H
#define TONESCAN_H
#include <stdbool.h>
#include <stdint.h>

#define TONESCAN_CONFIRM 2          /* matching results in a row before a tone counts as found */

typedef struct {
    bool     running;
    bool     carrier;               /* a signal is there to listen to */
    uint16_t tone;                  /* last result (hal tone word), 0 = none yet */
    uint8_t  hits;                  /* how many times in a row the decoder gave that result */
    uint32_t freq_hz;               /* where it was heard */
} tonescan_t;
extern tonescan_t tonescan;

void tonescan_start(void);          /* forgets the previous result */
void tonescan_stop(void);           /* the result stays readable */
static inline bool tonescan_found(void) { return tonescan.tone && tonescan.hits >= TONESCAN_CONFIRM; }
void tonescan_format(char *out, int size, uint16_t tone);   /* "156.7 Hz", "D023 N", "D023 I", "none" */
#endif
