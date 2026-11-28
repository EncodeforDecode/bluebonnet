/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* SI4732 broadcast receiver (FM 64-108 MHz, AM 149 kHz - 26.1 MHz) on the second antenna socket.
 * The driver implements the hal_bcast_* calls declared in core/bcast.h. */
#ifndef SI4732_H
#define SI4732_H
#include <stdbool.h>

/* "si ..." console commands; true if the line was one. To be called from hal_console_ext(). */
bool si4732_console(char *line);

/* speaker_request() user bit for this chip's audio; belongs in the enum in board.h next to
 * SPK_RADIO = 1 and SPK_CLIPS = 2 (the stock firmware's own speaker-user mask gives it 0x10). */
#define SPK_BCAST 4
#endif
