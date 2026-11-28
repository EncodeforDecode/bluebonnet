/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Memory watch: proof, on the radio, that nothing grows.
 *
 * The firmware has no heap: every buffer is static and sized at build time. Two things could still eat
 * memory while it runs, and both are watched here:
 *   - the C library's allocator, which printf's core links in but never needs for our fixed buffers.
 *     _sbrk() below gives it nothing and counts the attempts, so an allocation fails loudly instead of
 *     quietly growing into the stack;
 *   - the stack. The free RAM between the end of the static data and the stack is painted at start-up;
 *     `mem` reports how far the stack has ever reached into it.
 * Console: `mem`. Everything should read the same after a day as after a minute. */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "console.h"
#include "hal.h"
#include "memwatch.h"

#define PAINT 0xA5C3A5C3u
extern uint32_t end;                /* linker: first word after .bss */
extern uint32_t _estack;            /* linker: top of the stack */
static uint32_t sbrk_calls;

void *_sbrk(ptrdiff_t incr)
{
    (void)incr;
    sbrk_calls++;
    errno = ENOMEM;
    return (void *)-1;
}

void memwatch_init(void)
{
    uint32_t *sp = (uint32_t *)__builtin_frame_address(0);
    for (uint32_t *p = &end; p < sp - 16; p++) *p = PAINT;
}

bool memwatch_console(char *line)
{
    if (strcmp(line, "mem")) return false;
    const uint32_t *p = &end;
    while (p < &_estack && *p == PAINT) p++;
    uint32_t total = (uint32_t)((const uint8_t *)&_estack - (const uint8_t *)&end);
    uint32_t used = (uint32_t)((const uint8_t *)&_estack - (const uint8_t *)p);
    uint32_t now = (uint32_t)((const uint8_t *)&_estack - (const uint8_t *)__builtin_frame_address(0));
    console_printf("ok mem static=%lu stack_room=%lu stack_peak=%lu stack_now=%lu never_touched=%lu heap_requests=%lu uptime_s=%lu\r\n",
                   (unsigned long)((const uint8_t *)&end - (const uint8_t *)0x20000000), (unsigned long)total, (unsigned long)used,
                   (unsigned long)now, (unsigned long)(total - used), (unsigned long)sbrk_calls, (unsigned long)(hal_millis() / 1000u));
    return true;
}
