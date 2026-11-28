/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Key debouncing and press / long-press / repeat detection. */
#ifndef INPUT_H
#define INPUT_H
#include "hal.h"
typedef enum { EV_PRESS, EV_LONG, EV_REPEAT, EV_RELEASE } key_ev_t;
typedef void (*key_handler_t)(hal_key_t key, key_ev_t ev);
void input_poll(key_handler_t handler);     /* call every main-loop pass */
#endif
