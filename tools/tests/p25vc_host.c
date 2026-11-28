/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Host harness for core/p25vc.c: run the firmware's voice-channel decoder (and its IMBE decoder) over
 * recordings of a voice channel.
 *
 *   p25vc_host [-c CHUNK] [-w CONTROL.u16] [-o OUT.pcm] FILE.u16 ...
 *
 * FILE.u16: little-endian unsigned 16-bit ADC codes at 19200 Hz (tools/p25trunk.py --raw).
 * -w first runs the control-channel decoder over CONTROL.u16, as the radio does before it follows a call:
 *    the voice decoder then starts with that recording's NAC and symbol clock.
 * -o writes the sound of the last file: signed 16-bit 8 kHz, 160 samples for every "F" row, in order.
 * -c feeds CHUNK samples at a time (default 64, as the firmware does).
 * Rows, then one summary line of key=value per file:
 *   U <duid> <sample> <ok>             a frame the decoder used: its type, where its sync began, and whether
 *                                      its header / link control / encryption sync decoded
 *   F <sample> <k> <22 hex | lost> <corrected> <errs> <first>
 *                                      a voice frame: its LDU's first sample, its place in the LDU (0..8; -1
 *                                      and sample 0 for a frame bridged), the 88 bits, bits corrected (of 144),
 *                                      the error figure handed to the IMBE decoder, and 1 if a call starts here
 * Built and run by tools/tests/test_p25vc.py, or: make test-p25vc */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "imbe_dec.h"
#include "p25cc.h"
#include "p25vc.h"

static imbe_t dec;
static FILE *pcm_out;
static uint32_t ldu_at, fec_seen;
static int ldu_k;

static void on_unit(int duid, uint32_t sample, bool ok)
{
    printf("U %d %lu %d\n", duid, (unsigned long)sample, ok);
}

static void on_frame(const uint8_t *bits, int errs, bool first)
{
    static const uint8_t none[P25VC_BYTES];
    int16_t pcm[IMBE_SAMPLES];
    if (first) imbe_init(&dec);
    if (!bits) {
        printf("F 0 -1 lost 0 %d 0\n", errs);
    } else {
        if (p25fe.frame_at != ldu_at) { ldu_at = p25fe.frame_at; ldu_k = 0; }
        printf("F %lu %d ", (unsigned long)ldu_at, ldu_k++);
        for (int i = 0; i < P25VC_BYTES; i++) printf("%02X", bits[i]);
        printf(" %lu %d %d\n", (unsigned long)(p25vc.fec - fec_seen), errs, first);
        fec_seen = p25vc.fec;
    }
    imbe_decode(&dec, bits ? bits : none, errs, pcm);
    if (pcm_out) fwrite(pcm, sizeof pcm[0], IMBE_SAMPLES, pcm_out);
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

int main(int argc, char **argv)
{
    int chunk = 64, files = 0;
    const char *warm = 0, *out = 0;
    p25vc_on_frame = on_frame;
    p25vc_on_unit = on_unit;
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "-c") && a + 1 < argc) { chunk = atoi(argv[++a]); if (chunk < 1) chunk = 1; continue; }
        if (!strcmp(argv[a], "-w") && a + 1 < argc) { warm = argv[++a]; continue; }
        if (!strcmp(argv[a], "-o") && a + 1 < argc) { out = argv[++a]; continue; }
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
        if (out && !(pcm_out = fopen(out, "wb"))) { perror(out); return 2; }
        imbe_init(&dec);
        p25vc_start();
        uint32_t t0 = p25fe.samples;
        ldu_at = 0xFFFFFFFFu;
        fec_seen = 0;
        for (long i = 0; i < n; i += chunk) p25vc_feed(s + i, (int)(n - i < chunk ? n - i : chunk));
        if (pcm_out) { fclose(pcm_out); pcm_out = 0; }
        printf("file=%s seconds=%.2f t0=%lu frames=%lu bad=%lu fill=%lu lost=%lu fec=%lu calls=%u ends=%u hdus=%u ldus=%u lc_ok=%u lc_bad=%u "
               "es_ok=%u es_bad=%u have=%u tg=%u src=%lu opts=%u algid=%02X keyid=%04X nac=%03X period=%.5f locked=%d\n",
               argv[a], (double)n / P25FE_RATE, (unsigned long)t0, (unsigned long)p25vc.frames, (unsigned long)p25vc.bad, (unsigned long)p25vc.fill,
               (unsigned long)p25vc.lost, (unsigned long)p25vc.fec, p25vc.calls, p25vc.ends, p25vc.hdus, p25vc.ldus, p25vc.lc_ok,
               p25vc.lc_bad, p25vc.es_ok, p25vc.es_bad, p25vc.have, p25vc.tg, (unsigned long)p25vc.src, p25vc.opts, p25vc.algid,
               p25vc.keyid, p25fe.nac, p25fe.period / 65536.0, p25fe.locked);
        free(s);
    }
    if (!files) { fprintf(stderr, "usage: p25vc_host [-c CHUNK] [-w CONTROL.u16] [-o OUT.pcm] FILE.u16 ...\n"); return 2; }
    return 0;
}
