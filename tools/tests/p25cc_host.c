/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Host harness for core/p25cc.c: run the firmware's control-channel decoder over recordings.
 *
 *   p25cc_host [-v] [-c CHUNK] [-b REPEATS] FILE.u16 ...
 *   p25cc_host --tables
 *
 * FILE.u16: little-endian unsigned 16-bit ADC codes at 19200 Hz (what the radio samples; p25live --save).
 * One summary line per file, then the identity, band plan and call table as "key=value" rows.
 * -v also prints every verified message block ("M <sample> <24 hex digits>"); -c feeds CHUNK samples at
 * a time (default 64, as the firmware does); -b decodes the file REPEATS times and reports the speed.
 * --tables prints the constants the Python test checks against tools/p25_tables.py and the equaliser file.
 * Built and run by tools/tests/test_p25cc.py, or: make test-p25cc */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "p25cc.h"

static bool verbose;

static void on_block(const uint8_t *b)
{
    if (!verbose) return;
    printf("M %lu ", (unsigned long)p25cc.samples);
    for (int i = 0; i < 12; i++) printf("%02X", b[i]);
    printf("\n");
}

static int16_t *load(const char *path, long *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 0; }
    fseek(f, 0, SEEK_END);
    *n = ftell(f) / 2;
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = malloc((size_t)*n * 2 + 2);
    int16_t *s = malloc((size_t)*n * sizeof *s + 2);
    if (fread(raw, 2, (size_t)*n, f) != (size_t)*n) { perror(path); exit(2); }
    fclose(f);
    for (long i = 0; i < *n; i++) s[i] = (int16_t)((raw[2 * i] | raw[2 * i + 1] << 8) - 2048);
    free(raw);
    return s;
}

static void run(const int16_t *s, long n, int chunk)
{
    p25cc_reset();
    for (long i = 0; i < n; i += chunk) p25cc_feed(s + i, (int)(n - i < chunk ? n - i : chunk));
}

int main(int argc, char **argv)
{
    int chunk = 64, bench = 0, files = 0;
    p25cc_on_block = on_block;
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "--tables")) {
            printf("taps");
            for (int i = 0; i < 16; i++) printf(" %d", p25fe_eq_taps[i]);
            printf("\nnid 137 7 %016llX\nnid 140 7 %016llX\nnid 0D6 7 %016llX\nnid 293 5 %016llX\n",
                   (unsigned long long)p25fe_nid_word(0x137, 7), (unsigned long long)p25fe_nid_word(0x140, 7),
                   (unsigned long long)p25fe_nid_word(0x0D6, 7), (unsigned long long)p25fe_nid_word(0x293, 5));
            return 0;
        }
        if (!strcmp(argv[a], "-v")) { verbose = true; continue; }
        if (!strcmp(argv[a], "-c") && a + 1 < argc) { chunk = atoi(argv[++a]); if (chunk < 1) chunk = 1; continue; }
        if (!strcmp(argv[a], "-b") && a + 1 < argc) { bench = atoi(argv[++a]); continue; }
        long n;
        int16_t *s = load(argv[a], &n);
        if (!s) return 2;
        files++;
        run(s, n, chunk);
        double secs = (double)n / P25CC_RATE;
        printf("file=%s seconds=%.1f syncs=%lu nids=%lu msgs=%lu crc_fail=%lu rate=%.2f nac=%03X have=%d wacn=%05lX sys=%03X "
               "rfss=%u site=%u cc=%lu period=%.5f level=%.1f\n",
               argv[a], secs, (unsigned long)p25cc.syncs, (unsigned long)p25cc.nids, (unsigned long)p25cc.msgs,
               (unsigned long)p25cc.crc_fail, (double)p25cc.msgs / secs, p25cc.nac, p25cc.have, (unsigned long)p25cc.wacn,
               p25cc.sysid, p25cc.rfss, p25cc.site, (unsigned long)p25cc_chan_hz(p25cc.cc_chan),
               p25cc.period / 65536.0, p25cc.level / 8.0);
        for (int i = 0; i < P25CC_IDENS; i++)
            if (p25cc.idens[i].known)
                printf("iden=%X base=%lu step=%u tdma=%u\n", i, (unsigned long)p25cc.idens[i].base_hz,
                       p25cc.idens[i].step_125 * 125u, p25cc.idens[i].tdma);
        for (int i = 0; i < p25cc.n_calls; i++) {
            const p25cc_call_t *c = &p25cc.calls[i];
            printf("call tg=%u chan=%04X hz=%lu flags=%u grants=%u age=%.1f\n", c->tg, c->chan, (unsigned long)p25cc_chan_hz(c->chan),
                   c->flags, c->grants, (double)(p25cc.samples - c->seen) / P25CC_RATE);
        }
        if (bench > 0) {
            verbose = false;
            clock_t t0 = clock();
            for (int r = 0; r < bench; r++) run(s, n, chunk);
            double cpu = (double)(clock() - t0) / CLOCKS_PER_SEC;
            printf("bench samples=%ld repeats=%d cpu=%.3f ns_per_sample=%.1f realtime=%.0fx\n", n, bench, cpu,
                   cpu * 1e9 / ((double)n * bench), (double)n * bench / P25CC_RATE / cpu);
        }
        free(s);
    }
    if (!files) { fprintf(stderr, "usage: p25cc_host [-v] [-c CHUNK] [-b REPEATS] FILE.u16 ... | --tables\n"); return 2; }
    return 0;
}
