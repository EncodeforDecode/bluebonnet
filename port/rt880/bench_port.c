/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* The radio's side of "imbe bench" (core/imbe/imbe_bench.c): memory, a cycle counter, the stack's depth.
 * Nothing here has run on a radio yet.
 *
 * Memory: the capture buffer (capture.c, the 12 KB above the stack), which is free unless the P25 monitor
 *   is running.
 * Clock: the processor's cycle counter (DWT CYCCNT), which counts core clock cycles and costs nothing while
 *   it runs; capture.c already uses it. Should it not count on this chip (it is an optional part of the
 *   core), the tick timer is read instead: SysTick counts the same core clock down within each
 *   millisecond and board_ticks counts the milliseconds, so the resolution is the same and only the
 *   reading is a little slower. "timer=" in the report says which was used.
 *   Either way one tick is one core clock cycle, not one instruction: code in flash also waits for the
 *   flash (see hal_bench_timer).
 * Floating point: the firmware has had none so far. The start-up code switches the unit on (SystemInit,
 *   because the build uses it); should it be off, it is switched on here rather than letting the first
 *   instruction fault. Using it makes the processor reserve 72 more bytes of stack on every interrupt
 *   from then on (CONTROL.FPCA); that is undone at the end, so the radio is left as it was.
 * Stack: the unused part, from 512 bytes above the end of .bss (newlib's heap, should anything use it) up
 *   to just below the stack pointer, is filled with a pattern; afterwards the lowest word that changed
 *   tells how deep the stack went. Interrupts use the same stack, so their frames are in the figure. */
#include "board.h"
#include "hal.h"

#define PATTERN 0xA5C3A5C3u            /* the same paint as memwatch.c, so `mem` still reads true after a bench */

extern uint32_t _ebss;                      /* app.ld */
static uint32_t *paint_low, *paint_top;
static bool use_dwt, fpca_was_set;

bool hal_bench_begin(void **ram, size_t *size)
{
    *ram = capture_ram(size);
    if (!*ram) return false;

    if ((SCB->CPACR & (0xFu << 20)) != (0xFu << 20)) {         /* coprocessors 10 and 11: full access */
        SCB->CPACR |= 0xFu << 20;
        __DSB();
        __ISB();
    }
    fpca_was_set = (__get_CONTROL() & CONTROL_FPCA_Msk) != 0;

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    uint32_t a = DWT->CYCCNT;
    __NOP(); __NOP(); __NOP(); __NOP();
    use_dwt = DWT->CYCCNT != a;
    return true;
}

void hal_bench_end(void)
{
    if (!fpca_was_set) {
        __set_CONTROL(__get_CONTROL() & ~CONTROL_FPCA_Msk);
        __ISB();
    }
}

uint32_t hal_bench_now(void)
{
    if (use_dwt) return DWT->CYCCNT;
    uint32_t ms, left, reload = SysTick->LOAD;
    do {
        ms = board_ticks;
        left = SysTick->VAL;
    } while (ms != board_ticks);
    return ms * (reload + 1) + (reload - left);
}

uint32_t hal_bench_hz(void) { return system_core_clock; }
/* ... and, for the report, how the flash is being read: its wait-state register (low 3 bits = wait
 * cycles; the chip's header says 1 is enough up to 64 MHz, board.c sets 4) */
const char *hal_bench_timer(void)
{
    static char name[24];
    static const char hex[] = "0123456789abcdef";
    const char *base = use_dwt ? "dwt flash_psr=" : "systick flash_psr=";
    uint32_t psr = FLASH->psr;
    int n = 0;
    while (*base) name[n++] = *base++;
    for (int shift = 8; shift >= 0; shift -= 4) name[n++] = hex[psr >> shift & 15];
    name[n] = 0;
    return name;
}

void hal_stack_paint(void)
{
    uint32_t *top = (uint32_t *)__get_MSP() - 8;              /* below this function's own frame */
    uint32_t *low = (uint32_t *)((uintptr_t)&_ebss + 0x200);
    if (top - low > 2048) low = top - 2048;                    /* 8 KB is far more than anything uses */
    paint_low = low;
    paint_top = top;
    for (uint32_t *p = low; p < top; p++) *p = PATTERN;
}

uint32_t hal_stack_used(void)
{
    uint32_t *p = paint_low;
    if (!p) return 0;
    while (p < paint_top && *p == PATTERN) p++;
    return (uint32_t)(paint_top - p) * 4u;
}
