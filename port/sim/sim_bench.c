/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* The simulator's side of "imbe bench": ordinary memory, the Mac's clock in nanoseconds. The times say
 * nothing about the radio; the checksum of the decoded audio must be the radio's. */
#include <time.h>
#include "hal.h"

static uint32_t scratch[3072];              /* 12 KB, as the radio lends */

bool hal_bench_begin(void **ram, size_t *size)
{
    *ram = scratch;
    *size = sizeof scratch;
    return true;
}

void hal_bench_end(void) { }

uint32_t hal_bench_now(void)
{
#ifdef __APPLE__
    return (uint32_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);  /* CLOCK_MONOTONIC steps in microseconds here */
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)((uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec);
#endif
}

uint32_t hal_bench_hz(void) { return 1000000000u; }
const char *hal_bench_timer(void) { return "host-ns"; }
void hal_stack_paint(void) { }
uint32_t hal_stack_used(void) { return 0; }
