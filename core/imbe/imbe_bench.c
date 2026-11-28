/* SPDX-License-Identifier: GPL-3.0-or-later AND ISC */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* SPDX-FileCopyrightText: 2010 mbelib Author (github.com/szechyjs/mbelib; ISC licence, COPYRIGHT in this directory) */
/* "imbe bench" and "imbe play": can this processor run the P25 voice decoder in real time?
 *
 * A measurement, not a feature. The decoder (imbe_dec.c) is run over the 5 s of real voice frames in
 * imbe_vec.c and every call is timed with the port's cycle counter, interrupts as they normally are.
 *
 *   imbe                   what is built in
 *   imbe bench [n]         decode the frames n times over (default 1, at most 50). Replies
 *                            =imbe frames=250 used=.. repeated=.. muted=.. clock=<Hz> timer=<which>
 *                            =imbe code=asbuilt ticks min=.. avg=.. max=.. us min=.. avg=.. max=.. realtime=..%
 *                                  worst56 unvoiced=.. us voiced=.. us crc=same
 *                            =imbe code=hot-in-ram(<bytes>) ...          (the radio only)
 *                            =imbe code=all-in-ram(<bytes>) ...          (the radio only)
 *                            =imbe stack=<bytes> ram=<bytes>
 *                            ok imbe bench crc=<CRC-32 of all the PCM made, as 16-bit little-endian>
 *                          ticks: of the port's timer, per frame (processor clock cycles on the radio); us: the
 *                          same in microseconds; realtime: the average as a percentage of the 20 ms a frame lasts.
 *                          worst56: made-up frames with the longest pitch period (56 harmonics), every band
 *                          unvoiced (three oscillators per band and half, plus noise) or every band voiced;
 *                          the slowest of five in a row. Not in the CRC.
 *                          code=: where the decoder's code ran. asbuilt = in flash, as a decoder linked into
 *                          the firmware would. hot-in-ram = its oscillator loop and cosine copied to RAM;
 *                          all-in-ram = all of it (imbe_code_to_ram). Flash is read with wait states and RAM
 *                          is not, so the three together say how much of the time is the arithmetic and how
 *                          much is waiting for the flash. "crc=same": that run made the same audio.
 *                          The CRC of the same run on the Mac comes from tools/tests/imbe_host crc [n] and
 *                          from the simulator; tools/tests/test_imbe.py holds the values for n = 1 and 2.
 *                          stack: the deepest the stack went below this command during the first run
 *                          (interrupts that arrived meanwhile included); 0 where the port cannot tell.
 *                          ram: the decoder's state and work space plus one frame of PCM.
 *   imbe play              the same frames through the sound-clip output, decoded as they are needed, so
 *                          that the radio's own decoding can be heard. "late" counts samples that were
 *                          not ready in time.
 *
 * Both block until they are done (a few seconds on the radio for bench, 5 s for play): nothing else runs
 * meanwhile, as with "cap". The memory is borrowed from the port (on the radio: the capture buffer above
 * the stack), so both refuse while the P25 monitor is on. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "audio.h"
#include "console.h"
#include "feature.h"
#include "hal.h"
#include "imbe_dec.h"
#include "imbe_tab.h"
#include "imbe_vec.h"
#include "p25mon.h"

#define RING 1024                           /* samples decoded ahead when playing: 128 ms */

typedef struct {
    imbe_t  dec;
    int16_t pcm[IMBE_SAMPLES];
    int16_t ring[RING];
    uint32_t code[IMBE_CODE_MAX / 4];       /* the decoder's code, when it is run from RAM */
} work_t;

static work_t *work;
static volatile uint16_t ring_head, ring_tail;
static volatile uint32_t ring_late;

typedef struct { uint32_t min, max, n; uint64_t sum; } span_t;

static void span_add(span_t *s, uint32_t t)
{
    if (!s->n || t < s->min) s->min = t;
    if (t > s->max) s->max = t;
    s->sum += t;
    s->n++;
}

static uint32_t to_us(uint64_t ticks, uint32_t hz) { return (uint32_t)(ticks * 1000000u / hz); }

static uint32_t crc32_pcm(uint32_t crc, const int16_t *pcm, int n)
{
    crc = ~crc;
    for (int i = 0; i < n; i++) {
        uint16_t v = (uint16_t)pcm[i];
        for (int k = 0; k < 2; k++, v >>= 8) {
            crc ^= v & 255u;
            for (int b = 0; b < 8; b++) crc = crc >> 1 ^ (0xEDB88320u & (0u - (crc & 1)));
        }
    }
    return ~crc;
}

/* A frame with 56 harmonics (the pitch field's last valid value), all voiced or all unvoiced, the rest zero. */
static void worst_frame(uint8_t fr[IMBE_BYTES], bool voiced)
{
    int b0 = 207;
    memset(fr, 0, IMBE_BYTES);
    for (int i = 0; i < 6; i++) if (b0 >> (7 - i) & 1) fr[i >> 3] |= (uint8_t)(0x80 >> (i & 7));
    if (b0 & 2) fr[85 >> 3] |= (uint8_t)(0x80 >> (85 & 7));
    if (b0 & 1) fr[86 >> 3] |= (uint8_t)(0x80 >> (86 & 7));
    if (voiced)
        for (int i = 6; i < 85; i++)
            if (imbe_bit_order[56 - 9][i - 6] == 1) fr[i >> 3] |= (uint8_t)(0x80 >> (i & 7));
}

/* where the decoder's code runs: as linked, or copied to RAM (imbe_code_to_ram) */
enum { CODE_FLASH, CODE_HOT_RAM, CODE_ALL_RAM };

static unsigned start(work_t *w, int code)
{
    imbe_init(&w->dec);
    if (code == CODE_FLASH) return 1;
    return imbe_code_to_ram(&w->dec, code == CODE_ALL_RAM ? IMBE_RAM_ALL : IMBE_RAM_HOT, w->code, sizeof w->code);
}

static uint32_t worst_ticks(work_t *w, bool voiced, int code)
{
    uint8_t fr[IMBE_BYTES];
    uint32_t most = 0;
    worst_frame(fr, voiced);
    start(w, code);
    for (int i = 0; i < 6; i++) {
        uint32_t t0 = hal_bench_now();
        imbe_decode(&w->dec, fr, 0, w->pcm);
        uint32_t t = hal_bench_now() - t0;
        if (i && t > most) most = t;                           /* the first one follows silence: half the work */
    }
    return most;
}

static bool borrow(void)
{
    void *ram;
    size_t size;
    if (p25mon.on || !hal_bench_begin(&ram, &size)) {
        console_printf("err the P25 monitor has that memory (p25 off)\r\n");
        return false;
    }
    if (size < sizeof(work_t)) {
        hal_bench_end();
        console_printf("err needs %u bytes, the port lends %u\r\n", (unsigned)sizeof(work_t), (unsigned)size);
        return false;
    }
    work = ram;
    return true;
}

typedef struct {
    unsigned bytes;                         /* of code in RAM; 0 = this variant cannot be had */
    span_t   span;
    uint32_t crc, unvoiced, voiced;
} run_t;

/* The built-in frames reps times over, each call timed; then the two made-up worst cases. */
static void run(work_t *w, int code, int reps, run_t *r, int results[3])
{
    memset(r, 0, sizeof *r);
    r->bytes = start(w, code);
    if (!r->bytes) return;
    for (int n = 0; n < reps; n++) {
        for (int i = 0; i < imbe_vec_count; i++) {
            uint32_t t0 = hal_bench_now();
            int how = imbe_decode(&w->dec, imbe_vec[i], imbe_vec[i][11], w->pcm);
            span_add(&r->span, hal_bench_now() - t0);
            if (results) results[how]++;
            r->crc = crc32_pcm(r->crc, w->pcm, IMBE_SAMPLES);
        }
    }
    r->unvoiced = worst_ticks(w, false, code);
    r->voiced = worst_ticks(w, true, code);
}

static void report(const char *code, const run_t *r, uint32_t hz, uint32_t crc)
{
    const span_t *s = &r->span;
    uint32_t avg_us10 = (uint32_t)(s->sum * 10000000u / s->n / hz);        /* tenths of a microsecond */
    console_printf("=imbe code=%s ticks min=%lu avg=%lu max=%lu us min=%lu avg=%lu max=%lu realtime=%lu.%02lu%% "
                   "worst56 unvoiced=%lu us voiced=%lu us crc=%s\r\n", code,
                   (unsigned long)s->min, (unsigned long)(s->sum / s->n), (unsigned long)s->max,
                   (unsigned long)to_us(s->min, hz), (unsigned long)(avg_us10 / 10), (unsigned long)to_us(s->max, hz),
                   (unsigned long)(avg_us10 / 2000), (unsigned long)(avg_us10 / 20 % 100),
                   (unsigned long)to_us(r->unvoiced, hz), (unsigned long)to_us(r->voiced, hz), r->crc == crc ? "same" : "DIFFERENT");
}

static void bench(int reps)
{
    if (!borrow()) return;
    work_t *w = work;
    uint32_t hz = hal_bench_hz();
    int results[3] = { 0, 0, 0 };
    run_t flash, hot, all;

    hal_stack_paint();
    run(w, CODE_FLASH, reps, &flash, results);
    uint32_t stack = hal_stack_used();
    run(w, CODE_HOT_RAM, reps, &hot, 0);
    run(w, CODE_ALL_RAM, reps, &all, 0);
    const char *timer = hal_bench_timer();
    hal_bench_end();
    work = 0;

    console_printf("=imbe frames=%lu used=%d repeated=%d muted=%d clock=%lu timer=%s\r\n", (unsigned long)flash.span.n, results[0],
                   results[1], results[2], (unsigned long)hz, timer);
    report("asbuilt", &flash, hz, flash.crc);
    if (hot.bytes) {
        char name[24];
        snprintf(name, sizeof name, "hot-in-ram(%u)", hot.bytes);
        report(name, &hot, hz, flash.crc);
    }
    if (all.bytes) {
        char name[24];
        snprintf(name, sizeof name, "all-in-ram(%u)", all.bytes);
        report(name, &all, hz, flash.crc);
    }
    console_printf("=imbe stack=%lu ram=%u\r\n", (unsigned long)stack, (unsigned)(sizeof(imbe_t) + sizeof w->pcm));
    console_printf("ok imbe bench crc=%08lx\r\n", (unsigned long)flash.crc);
}

/* ---------------- play ---------------- */
static int16_t ring_next(void)              /* the sample clock: interrupt context on the radio */
{
    uint16_t tail = ring_tail;
    if (tail == ring_head) { ring_late++; return 0; }
    int16_t v = work->ring[tail];
    ring_tail = (uint16_t)((tail + 1) & (RING - 1));
    return v;
}

static bool ring_wait(unsigned room)        /* until that many samples fit; false: nobody is taking any */
{
    uint32_t t0 = hal_millis();
    uint16_t seen = ring_tail;
    while ((unsigned)((ring_tail - ring_head - 1) & (RING - 1)) < room) {
        if (ring_tail != seen) { seen = ring_tail; t0 = hal_millis(); }
        else if (hal_millis() - t0 > 500) return false;
    }
    return true;
}

static void play(void)
{
    if (!borrow()) return;
    work_t *w = work;
    bool running = true;
    int frames = 0;
    ring_head = ring_tail = 0;
    imbe_init(&w->dec);
    /* 100 ms of silence first: the speaker amplifier needs 60 to come up */
    for (int i = 0; i < 800; i++) w->ring[i] = 0;
    ring_head = 800;
    ring_late = 0;
    audio_stream(ring_next);
    for (int i = 0; i < imbe_vec_count && running; i++, frames++) {
        imbe_decode(&w->dec, imbe_vec[i], imbe_vec[i][11], w->pcm);
        running = ring_wait(IMBE_SAMPLES);
        for (int n = 0; n < IMBE_SAMPLES && running; n++) {
            w->ring[ring_head] = w->pcm[n];
            ring_head = (uint16_t)((ring_head + 1) & (RING - 1));
        }
    }
    uint32_t late = ring_late;                                 /* before the end: running dry then is no fault */
    if (running) ring_wait(RING - 1);
    audio_stream(0);
    hal_bench_end();
    work = 0;
    if (!running) console_printf("err no sample clock: nothing took the sound (a simulator without a sound device?)\r\n");
    else console_printf("ok imbe play frames=%d late=%lu\r\n", frames, (unsigned long)late);
}

static bool console(char *line)
{
    if (strncmp(line, "imbe", 4) || (line[4] && line[4] != ' ')) return false;
    const char *a = line + 4;
    while (*a == ' ') a++;
    if (!*a) {
        console_printf("ok imbe frames=%d seconds=%d.%d state=%u\r\n", imbe_vec_count, imbe_vec_count / 50,
                       imbe_vec_count % 50 / 5, (unsigned)sizeof(imbe_t));
    } else if (!strncmp(a, "bench", 5) && (!a[5] || a[5] == ' ')) {
        int reps = a[5] ? atoi(a + 6) : 1;
        bench(reps < 1 ? 1 : reps > 50 ? 50 : reps);
    } else if (!strcmp(a, "play")) {
        play();
    } else {
        console_printf("err imbe [bench [n]|play]\r\n");
    }
    return true;
}

const feature_t feat_imbe = { "imbe", 0, 0, console };
