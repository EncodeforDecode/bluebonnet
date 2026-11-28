/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Hardware abstraction: everything the portable core needs from a board.
 * Implemented by port/sim (Mac simulator) and port/rt880 (the radio). */
#ifndef HAL_H
#define HAL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- display: 240 x 320 portrait, RGB565 ---- */
#define LCD_W 240
#define LCD_H 320
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
void hal_lcd_fill(int x, int y, int w, int h, uint16_t color);
void hal_lcd_blit(int x, int y, int w, int h, const uint16_t *px);   /* px is row-major, w*h */
void hal_backlight(uint8_t level);                                   /* 0 off .. 255 full */
void hal_led(bool green, bool red);

/* ---- time ---- */
uint32_t hal_millis(void);
void hal_idle(void);                 /* called once per main-loop pass; may sleep briefly */

/* ---- keys ---- */
typedef enum {
    K_NONE, K_0, K_1, K_2, K_3, K_4, K_5, K_6, K_7, K_8, K_9, K_STAR, K_HASH,
    K_GREEN, K_RED, K_UP, K_DOWN,    /* the row under the screen: green bar, rocker, red bar */
    K_SIDE1, K_SIDE2, K_TOP, K_PTT,  /* side keys, orange top button, push-to-talk */
    K_COUNT
} hal_key_t;
uint32_t hal_keys(void);             /* bit (1 << key) set while that key is held */

/* ---- receiver ---- */
enum { MOD_FM, MOD_NFM, MOD_AM };
/* Tone word, same coding as the stock channel memory: bits 13-12 type (0 none, 1 CTCSS, 2 DCS,
 * 3 DCS inverted), bits 11-0 value (CTCSS in 0.1 Hz; DCS code read as an octal number). */
#define TONE_TYPE(t)  (((t) >> 12) & 3)
#define TONE_VALUE(t) ((t) & 0x0FFF)
typedef struct {
    uint32_t freq_hz;
    uint16_t tone;
    uint8_t  mod;
    uint8_t  squelch;                /* 0 open .. 9 tight */
} hal_rx_t;
bool hal_radio_tune(const hal_rx_t *rx);   /* false: frequency not receivable */
bool hal_radio_carrier(void);              /* a carrier is present, whatever its tone */
bool hal_radio_signal(void);               /* carrier (and tone, if set) present */
int  hal_radio_rssi(void);                 /* dBm */
void hal_radio_audio(bool on);             /* route receiver audio to the speaker */
void hal_radio_quality(int *noise, int *floor);   /* noise figure now, and the measured empty-channel figure */
int  hal_radio_relay_side(uint32_t freq_hz);   /* which position of the antenna relay this frequency needs */

/* ---- transmitter ----
 * start() keys the transmitter: frequency, CTCSS / DCS tone (hal_rx_t coding), MOD_FM (20 kHz) or MOD_NFM
 * (12.5 kHz), and a power level 0 low, 1 medium, 2 high. The port checks the request itself (GMRS channel
 * centres only, push-to-talk actually held) and refuses with false; it also ends a transmission on its own
 * if the key comes up or its hard time limit passes, whatever the core does: hal_tx_on() then reads false.
 * While it transmits hal_radio_tune() refuses. stop() returns to receive on the last tuned frequency
 * (the core retunes afterwards anyway). */
typedef struct {
    uint32_t freq_hz;
    uint16_t tone;
    uint8_t  mod;
    uint8_t  power;
} hal_tx_t;
bool hal_tx_start(const hal_tx_t *tx);
void hal_tx_stop(void);
bool hal_tx_on(void);

/* ---- receiver extras (a port may implement any of these as "not available") ---- */
/* Tone scan: find the CTCSS / DCS tone of the signal on the tuned frequency. start(), then poll
 * result() until it returns true and fills *tone (same coding as hal_rx_t.tone); stop() restores
 * normal tone squelch. */
void hal_tonescan_start(void);
bool hal_tonescan_result(uint16_t *tone);
void hal_tonescan_stop(void);
bool hal_radio_wx_tone(void);              /* the NOAA 1050 Hz alert tone is present in the received audio */
/* MDC1200: true when a complete packet has been decoded since the last call. */
bool hal_mdc_poll(uint8_t *op, uint8_t *arg, uint16_t *unit_id);
/* Raw receive audio from the discriminator, for experiments: blocks while it samples. Returns the
 * number of samples written (0 = not available). Samples are unsigned 12-bit ADC codes. */
int  hal_capture(uint16_t *buf, int samples, uint32_t rate_hz);

/* ---- receive audio as a stream, for the P25 control-channel decoder (core/p25cc.c) ----
 * start() switches the receiver's audio on the tuned frequency to flat (no voice filters) and samples
 * it in the background at HAL_P25_RATE, whatever the squelch does; call it again after a retune.
 * read() never blocks: it hands over what has been sampled since the last call, as ADC codes less
 * mid-scale (-2048 .. 2047), and sets *lost when samples were dropped in between (the caller was away
 * for longer than the port's buffer holds). stop() puts the receiver's audio settings back. */
#define HAL_P25_RATE 19200u
bool hal_p25_start(void);            /* false: this port cannot do it */
void hal_p25_stop(void);
int  hal_p25_read(int16_t *buf, int max, bool *lost);

/* ---- speaking while sampling: a P25 call played from the speaker while its channel is still read ----
 * On the radio the speaker is fed from the same wire the sampler listens on. voice(true) turns the
 * running sampler (hal_p25_start) into a player as well: the speaker amplifier on, the receiver's own
 * level turned down until it is only a faint noise in the speaker, the output made by the sampler's own
 * sample clock, and what is played taken out of what is sampled (an echo canceller), so that read() goes
 * on delivering the receiver's signal alone, a few tens of times smaller than before. It returns false
 * when that is not possible (no sampler running; a port that cannot). voice(false) puts everything back;
 * so does hal_p25_stop(). The first 60 ms after voice(true) are silent whatever is queued.
 * pcm_write() queues 8000 Hz signed 16-bit mono samples and returns how many it took (0 .. n; never
 * blocks; 0 outside voice mode); pcm_space() is how many it would take now. The queue holds 64 ms, and
 * once dry it waits for 40 ms of sound before it plays again: write whole voice frames (160 samples) as
 * they are decoded, whenever pcm_space() has room for one. A dry queue plays silence.
 * A retune and the hal_p25_start() that follows it do not leave voice mode; voice(false) is harmless at any
 * time, also after hal_p25_stop(). The caller (core/trunkrx.c) writes one 20 ms frame at a time. */
bool hal_p25_voice(bool on);
int  hal_p25_pcm_write(const int16_t *pcm, int n);
int  hal_p25_pcm_space(void);

/* ---- GPS receiver: NMEA bytes ---- */
void hal_gps_power(bool on);
int  hal_gps_read(uint8_t *buf, int max);  /* non-blocking */

/* ---- sound clips: the port runs a SOUND_RATE sample clock and pulls from audio_next_sample() ---- */
void hal_audio_clock(bool on);

/* ---- measurements ("imbe bench"): scratch memory, a fast clock, how deep the stack went ---- */
bool        hal_bench_begin(void **ram, size_t *size);   /* false: the memory is in use. On the radio: the capture buffer */
void        hal_bench_end(void);
uint32_t    hal_bench_now(void);                          /* free-running, wraps */
uint32_t    hal_bench_hz(void);                           /* its ticks per second */
const char *hal_bench_timer(void);                        /* its name, for the report */
void        hal_stack_paint(void);                        /* marks the unused stack below the caller */
uint32_t    hal_stack_used(void);                         /* bytes written below the painter since; 0: cannot tell */

/* ---- our own storage region in the SPI flash (codeplug + settings) ---- */
#define HAL_FLASH_SIZE   0x400000u                              /* the whole SPI flash */
#define HAL_STORE_BASE   0x3E0000u                              /* where our region starts in it (tools/bluebonnet.py STORE_BASE) */
#define HAL_STORE_SIZE   0x20000u
#define HAL_STORE_SECTOR 0x1000u
bool hal_flash_read(uint32_t addr, void *buf, size_t n);        /* anywhere in the SPI flash, read only: backups */
bool hal_store_read(uint32_t off, void *buf, size_t n);
bool hal_store_erase(uint32_t off, size_t n);                    /* sector aligned */
bool hal_store_write(uint32_t off, const void *buf, size_t n);   /* into erased space */

/* ---- serial console ---- */
int  hal_uart_read(uint8_t *buf, int max);     /* non-blocking, returns bytes read */
void hal_uart_write(const void *buf, int n);

/* ---- misc ---- */
int  hal_battery_pct(void);
int  hal_battery_dv(void);                    /* the pack's voltage in tenths of a volt (two cells: 8.4 full, 6.4 empty) */
bool hal_console_ext(char *line);    /* port-specific console commands; true if handled */
const char *hal_name(void);

#endif
