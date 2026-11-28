/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Speaking while sampling (core/hal.h: hal_p25_voice, hal_p25_pcm_write, hal_p25_pcm_space): placeholders.
 *
 * Weak definitions, so that the firmware links before the radio can do this: the real ones (the sampler's
 * owner, capture.c, switching the speaker amplifier and driving the audio output between ADC conversions)
 * replace them simply by being linked in. Until then hal_p25_voice() says no, and core/trunkrx.c follows
 * calls and shows them without sound. Nothing here touches the hardware. */
#include "hal.h"

__attribute__((weak)) bool hal_p25_voice(bool on)
{
    (void)on;
    return false;
}

__attribute__((weak)) int hal_p25_pcm_write(const int16_t *pcm, int n)
{
    (void)pcm;
    (void)n;
    return 0;
}

__attribute__((weak)) int hal_p25_pcm_space(void)
{
    return 0;
}
