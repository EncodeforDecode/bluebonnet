/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Host harness for core/p25p2.c: run the firmware's Phase 2 voice-channel decoder (and the AMBE+2 voice
 * decoder behind it) over recordings of a Phase 2 voice channel, so that it can be held against
 * tools/p25p2.py burst by burst and frame by frame (tools/tests/test_p25p2c.py does).
 *
 *   p25p2_host -n WACN SYSID NAC [-l LCH] [-c CHUNK] [-w CONTROL.u16] [-p PASSES] [-o OUT.pcm] [-f OUT.ambe]
 *              [-taps] [-q] FILE.u16 ...
 *   p25p2_host -time REPS FILE.u16       nanoseconds per sample of p25p2_feed, and of p25vc_feed on the same
 *                                        samples read as Phase 1 (which a Phase 2 file is not: see -time1)
 *   p25p2_host -time1 REPS FILE.u16      nanoseconds per sample of p25vc_feed on a Phase 1 voice recording
 *
 * FILE.u16: little-endian unsigned 16-bit ADC codes at 19200 Hz.
 * -n   the system (hex), which seeds the scrambling; -l the logical channel wanted (default 0)
 * -w   first runs the control-channel decoder over CONTROL.u16, as the radio does before it follows a call:
 *      the decoder then starts with that recording's symbol clock
 * -p   reads each file PASSES times and reports the last: the equaliser keeps what it has learned, as the
 *      radio does from one visit of a site's voice channels to the next (default 1: taps as built in)
 * -o   the sound of the last file: signed 16-bit 8 kHz, 160 samples for every "F" row, in order
 * -f   the voice frames of the last file as tools/p25p2.py --frames writes them (8 bytes: 49 bits, errors)
 * -taps  one more line per file: the equaliser as it is at the end, for core/p25p2.c's built-in taps
 * -q   no rows, only the summary lines
 * Rows, then one summary line of key=value per file:
 *   F <14 hex | lost> <errs> <first>    a voice frame as handed over: 49 bits, the error figure (8: not to
 *                                       be believed), and 1 if a call starts here
 *   B <sample> <slot> <S|I|-> <duid> [pdu hex]   a burst, after its frames: where it began, its timeslot
 *                                       (-1 unknown), its ISCH, its DUID (-1: not decoded, or not ours),
 *                                       the MAC PDU if one passed its checks */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "imbe_dec.h"
#include "p25cc.h"
#include "p25p2.h"

static imbe_t dec;
static FILE *pcm_out, *frames_out;
static int quiet;

static void on_frame(const uint8_t *bits, int errs, bool first)
{
    static const uint8_t none[P25VC_BYTES];
    int16_t pcm[IMBE_SAMPLES];
    if (first) ambe_init(&dec);
    if (!quiet) {
        if (!bits) printf("F lost %d 0\n", errs);
        else {
            printf("F ");
            for (int i = 0; i < P25P2_BYTES; i++) printf("%02x", bits[i]);
            printf(" %d %d\n", errs, first);
        }
    }
    if (frames_out) {
        fwrite(bits ? bits : none, 1, P25P2_BYTES, frames_out);
        fputc(errs, frames_out);
    }
    if (pcm_out) {
        imbe_decode(&dec, bits ? bits : none, errs, pcm);
        fwrite(pcm, sizeof pcm[0], IMBE_SAMPLES, pcm_out);
    }
}

static void on_burst(int slot, int isch, int duid, uint32_t sample, const uint8_t *pdu, int octets)
{
    if (quiet) return;
    printf("B %lu %d %c %d", (unsigned long)sample, slot, isch == 1 ? 'S' : isch == 2 ? 'I' : '-', duid);
    if (pdu) {
        printf(" ");
        for (int i = 0; i < octets; i++) printf("%02x", pdu[i]);
    }
    printf("\n");
}

static int16_t *load(const char *path, long *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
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

static double now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

int main(int argc, char **argv)
{
    int chunk = 64, files = 0, lch = 0, passes = 1, taps = 0;
    unsigned long wacn = 0, sysid = 0, nac = 0;
    const char *warm = 0, *out = 0, *fout = 0;
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "-c") && a + 1 < argc) { chunk = atoi(argv[++a]); if (chunk < 1) chunk = 1; continue; }
        if (!strcmp(argv[a], "-w") && a + 1 < argc) { warm = argv[++a]; continue; }
        if (!strcmp(argv[a], "-o") && a + 1 < argc) { out = argv[++a]; continue; }
        if (!strcmp(argv[a], "-f") && a + 1 < argc) { fout = argv[++a]; continue; }
        if (!strcmp(argv[a], "-l") && a + 1 < argc) { lch = atoi(argv[++a]); continue; }
        if (!strcmp(argv[a], "-p") && a + 1 < argc) { passes = atoi(argv[++a]); continue; }
        if (!strcmp(argv[a], "-taps")) { taps = 1; continue; }
        if (!strcmp(argv[a], "-q")) { quiet = 1; continue; }
        if (!strcmp(argv[a], "-n") && a + 3 < argc) {
            wacn = strtoul(argv[++a], 0, 16);
            sysid = strtoul(argv[++a], 0, 16);
            nac = strtoul(argv[++a], 0, 16);
            continue;
        }
        if ((!strcmp(argv[a], "-time") || !strcmp(argv[a], "-time1")) && a + 2 < argc) {
            int one = argv[a][5] == '1', reps = atoi(argv[a + 1]);
            long n;
            int16_t *s = load(argv[a + 2], &n);
            double t[2] = { 0, 0 };
            for (int which = one; which < 2; which++) {
                double t0 = now_ns();
                for (int r = 0; r < reps; r++) {
                    p25cc_reset();
                    if (which) p25vc_start(); else p25p2_start((uint32_t)wacn, (unsigned)sysid, (unsigned)nac, (unsigned)lch);
                    for (long i = 0; i < n; i += chunk) {
                        int c = (int)(n - i < chunk ? n - i : chunk);
                        if (which) p25vc_feed(s + i, c); else p25p2_feed(s + i, c);
                    }
                }
                t[which] = (now_ns() - t0) / reps / (double)n;
                if (which) printf("p25vc ns_per_sample=%.1f frames=%lu ldus=%u\n", t[1], (unsigned long)p25vc.frames, p25vc.ldus);
                else printf("p25p2 ns_per_sample=%.1f frames=%lu bursts=%lu\n", t[0], (unsigned long)p25vc.frames, (unsigned long)p25p2.bursts);
            }
            return 0;
        }
        long n;
        int16_t *s;
        p25cc_reset();
        if (warm) {
            s = load(warm, &n);
            for (long i = 0; i < n; i += chunk) p25cc_feed(s + i, (int)(n - i < chunk ? n - i : chunk));
            free(s);
        }
        s = load(argv[a], &n);
        files++;
        p25vc_on_frame = on_frame;
        for (int pass = 1; pass <= passes; pass++) {
            bool last = pass == passes;
            int was_quiet = quiet;
            if (!last) quiet = 1;
            if (last && out && !(pcm_out = fopen(out, "wb"))) { perror(out); return 2; }
            if (last && fout && !(frames_out = fopen(fout, "wb"))) { perror(fout); return 2; }
            p25p2_on_burst = on_burst;
            ambe_init(&dec);
            p25p2_start((uint32_t)wacn, (unsigned)sysid, (unsigned)nac, (unsigned)lch);
            for (long i = 0; i < n; i += chunk) p25p2_feed(s + i, (int)(n - i < chunk ? n - i : chunk));
            quiet = was_quiet;
        }
        if (pcm_out) { fclose(pcm_out); pcm_out = 0; }
        if (frames_out) { fclose(frames_out); frames_out = 0; }
        printf("file=%s seconds=%.2f frames=%lu bad=%lu lost=%lu fec=%lu calls=%u ends=%u ptts=%u voice_bursts=%u mac_ok=%u mac_bad=%u "
               "es_ok=%u es_bad=%u have=%u tg=%u src=%lu opts=%u algid=%02X keyid=%04X bursts=%lu syncs=%lu ischs=%lu ours=%lu duid_bad=%lu "
               "period=%.5f level=%.1f locked=%d eq_fits=%u eq_back=%u builtin=%d\n",
               argv[a], (double)n / P25FE_RATE, (unsigned long)p25vc.frames, (unsigned long)p25vc.bad, (unsigned long)p25vc.lost,
               (unsigned long)p25vc.fec, p25vc.calls, p25vc.ends, p25vc.hdus, p25vc.ldus, p25vc.lc_ok, p25vc.lc_bad, p25vc.es_ok,
               p25vc.es_bad, p25vc.have, p25vc.tg, (unsigned long)p25vc.src, p25vc.opts, p25vc.algid, p25vc.keyid,
               (unsigned long)p25p2.bursts, (unsigned long)p25p2.syncs, (unsigned long)p25p2.ischs, (unsigned long)p25p2.ours,
               (unsigned long)p25p2.duid_bad, p25p2.period / 65536.0, p25p2.level / 8.0, p25p2.locked, p25p2.eq_fits, p25p2.eq_back,
               p25p2_eq_builtin());
        if (taps) {
            printf("taps");
            for (int i = 0; i < 16; i++) printf(" %d", p25p2_eq_taps[i]);
            printf(" dc %lld\n", (long long)p25p2_eq_dc());
        }
        free(s);
    }
    if (!files) { fprintf(stderr, "usage: p25p2_host -n WACN SYSID NAC [-l LCH] [-c CHUNK] [-w CONTROL.u16] [-p PASSES] [-o OUT.pcm] [-f OUT.ambe] [-taps] [-q] FILE.u16 ...\n"); return 2; }
    return 0;
}
