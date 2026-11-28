/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Broadcast receiver: FM broadcast, medium wave and shortwave on the radio's second receiver chip
 * (an SI4732 on the RT-880G, fed from the second antenna socket). Band table, tuning, seek, presets. */
#ifndef BCAST_H
#define BCAST_H
#include <stdbool.h>
#include <stdint.h>
#include "feature.h"
#include "ui.h"

/* ---- hardware: these belong in core/hal.h (see the integration notes); every port implements them ---- */
enum { BCAST_FM, BCAST_AM };
enum { BCAST_OFF, BCAST_BUSY, BCAST_READY, BCAST_SEEKING, BCAST_FAULT };
/* Nothing here blocks for more than a few milliseconds: power-up, tuning and seeking are carried out
 * in steps by hal_bcast_state(), which must therefore be called on every main-loop pass. */
void hal_bcast_power(bool on);                  /* on: power the chip and route its audio to the speaker */
bool hal_bcast_tune(uint32_t hz, int mode);     /* false: the chip cannot tune that; otherwise BUSY, then READY */
/* Look for the next station in dir (+1 / -1) on the step raster between lo and hi, wrapping once.
 * The state is BCAST_SEEKING from this call until the chip has stopped, then BCAST_READY. */
bool hal_bcast_seek(int dir, uint32_t lo_hz, uint32_t hi_hz, uint32_t step_hz);
void hal_bcast_seek_stop(void);                 /* stay where the seek has got to */
int  hal_bcast_state(uint32_t *hz);             /* BCAST_*; *hz = where the chip is (it moves during a seek) */
/* Live signal figures; false (and nothing written) unless the state is BCAST_READY. */
bool hal_bcast_status(int *rssi_dbuv, int *snr_db, bool *valid, bool *stereo);
void hal_bcast_volume(int vol);                 /* 0 .. 63 */
const char *hal_bcast_fault(void);              /* a few words for the screen while the state is BCAST_FAULT */

/* ---- the feature ---- */
typedef struct {
    const char *name;                /* console name */
    const char *title;               /* on the screen */
    uint8_t  mode;                   /* BCAST_FM / BCAST_AM */
    uint32_t lo, hi, start;          /* kHz */
    uint16_t step, alt_step;         /* kHz; alt_step 0 = no second step */
} bcast_band_t;

#define BCAST_PRESETS 6

typedef struct {
    bool     on;
    uint8_t  band;
    uint8_t  state;                  /* BCAST_* as the port last reported it */
    int8_t   seek_dir;               /* +1 / -1 while seeking */
    int8_t   preset;                 /* preset holding the tuned frequency, or -1 */
    bool     valid, stereo;
    uint8_t  rssi, snr;              /* dBuV, dB */
    uint32_t khz;
    char     note[20];               /* a transient message for the screen */
    uint32_t note_until;
} bcast_t;
extern bcast_t bcast;

/* what changed since the screen last looked (it clears the bits it has drawn) */
enum { BC_FREQ = 1, BC_SIGNAL = 2, BC_STATE = 4, BC_BAND = 8, BC_NOTE = 16 };
extern uint32_t bcast_changed;

extern const bcast_band_t bcast_bands[];
extern const int bcast_n_bands;

void bcast_start(void);              /* power up, silence the main receiver, tune the last frequency */
void bcast_stop(void);               /* power down and give the speaker back to the main receiver */
void bcast_set_band(int band);
void bcast_step(int dir);            /* one step on the band's raster, wrapping at the edges */
bool bcast_tune(uint32_t khz);       /* any frequency of any band; false: out of range */
bool bcast_enter(const char *digits);/* keypad entry: FM "981" / "1011" (or "98"), otherwise kHz */
void bcast_seek(int dir);
void bcast_seek_stop(void);
bool bcast_toggle_step(void);        /* false: this band has one step only */
uint32_t bcast_step_khz(void);
int  bcast_preset_store(void);       /* returns the preset number, 1-based */
int  bcast_preset_next(void);        /* tune the next stored preset; 0 if there are none */
void bcast_note(const char *text);  /* show a message on the screen for two seconds */
void bcast_format(char *out, int size, uint32_t khz, int mode);   /* "101.1" or "1010" */

extern const feature_t feat_bcast;   /* belongs in feature.h */
extern const screen_t scr_bcast;     /* belongs in ui.h */
#endif
