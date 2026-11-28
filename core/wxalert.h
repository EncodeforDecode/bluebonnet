/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* NOAA weather alert: watches for the 1050 Hz warning alarm tone on the weather channels. */
#ifndef WXALERT_H
#define WXALERT_H
#include <stdbool.h>
#include <stdint.h>
bool wxalert_is_noaa(uint32_t hz);  /* one of the seven weather frequencies */
void wxalert_raise(void);           /* what the tone does: orange bar, notice, alarm, squelch open */
void wxalert_ack(void);
#endif
