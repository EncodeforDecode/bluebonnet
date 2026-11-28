/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
#include "input.h"

#define DEBOUNCE_MS 20
#define LONG_MS     700
#define REPEAT_MS   140

static uint32_t stable, candidate, cand_since, down_since[K_COUNT], next_repeat[K_COUNT];
static bool long_sent[K_COUNT];

void input_poll(key_handler_t handler)
{
    uint32_t now = hal_millis(), raw = hal_keys();
    if (raw != candidate) { candidate = raw; cand_since = now; }
    if (candidate != stable && now - cand_since >= DEBOUNCE_MS) {
        uint32_t changed = candidate ^ stable;
        stable = candidate;
        for (int k = 1; k < K_COUNT; k++) {
            if (!(changed & 1u << k)) continue;
            if (stable & 1u << k) {
                down_since[k] = now;
                long_sent[k] = false;
                handler((hal_key_t)k, EV_PRESS);
            } else {
                handler((hal_key_t)k, EV_RELEASE);
            }
        }
    }
    for (int k = 1; k < K_COUNT; k++) {
        if (!(stable & 1u << k)) continue;
        if (!long_sent[k] && now - down_since[k] >= LONG_MS) {
            long_sent[k] = true;
            next_repeat[k] = now + REPEAT_MS;
            handler((hal_key_t)k, EV_LONG);
        } else if (long_sent[k] && (int32_t)(now - next_repeat[k]) >= 0) {
            next_repeat[k] = now + REPEAT_MS;
            handler((hal_key_t)k, EV_REPEAT);
        }
    }
}
