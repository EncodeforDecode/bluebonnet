/* SPDX-License-Identifier: GPL-3.0-only */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* SPDX-FileCopyrightText: iradio_uv98_open_firmware contributors (github.com/macguyversmusic/iradio_uv98_open_firmware) */
/* RT-880G board support (AT32F423RCT7). Pin assignments and register sequences follow the
 * hardware notes in macguyversmusic/iradio_uv98_open_firmware (GPL-3.0), FINDINGS.md. */
#ifndef BOARD_H
#define BOARD_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "at32f423.h"

#define APP_BASE 0x08002800u

extern volatile uint32_t board_ticks;
void board_init(void);
void delay_ms(uint32_t ms);
void pin_cfg(gpio_type *port, uint16_t pins, gpio_mode_type mode, gpio_pull_type pull);
#define pin_out(p, n) pin_cfg(p, n, GPIO_MODE_OUTPUT, GPIO_PULL_NONE)

/* SPI flash (W25Q32, 4 MB). Reads may touch anything; writes are confined to our region in board.c. */
void     flash_read(uint32_t addr, void *buf, uint32_t n);
uint32_t flash_id(void);

/* speaker amplifier: shared by receiver audio and sound clips */
enum { SPK_RADIO = 1, SPK_CLIPS = 2, SPK_VOICE = 4 };   /* SPK_VOICE: a P25 call played by capture.c */
void speaker_request(int who, int on);

void radio_hw_init(void);
uint32_t radio_hw_freq10(void);      /* the tuned receive frequency, in 10 Hz units */
void radio_hw_safe(void);            /* both chips: amplifier off, drive off, idle; first thing at power-on */
void radio_tx_guard(void);           /* 1 ms tick: ends a transmission the main loop has lost hold of */
void radio_tx_kill(void);            /* carrier off now, from any context */

/* BK4819 register access for the receiver chip (#1), for the files that add receiver features */
void     bk1_write(uint8_t reg, uint16_t val);
uint16_t bk1_read(uint8_t reg);

/* console commands of the other port files; each returns true if the line was its own */
bool bk_features_console(char *line);
bool gps_console(char *line);
bool capture_console(char *line);

/* capture.c borrows ADC1 while the P25 monitor runs: true = it has, and *v is its own latest reading of
 * that channel (0xFFFF: none) */
bool capture_adc(uint32_t channel, uint16_t *v);

/* capture.c plays P25 voice through the sound clips' DAC: true = it has the DAC and the amplifier now, and
 * has taken this clip sample into what it plays (board.c then leaves both alone) */
bool capture_voice_clip(int16_t s);

/* the capture buffer, lent to a measurement (bench_port.c); 0 while the P25 monitor is using it */
void *capture_ram(size_t *size);
#endif
