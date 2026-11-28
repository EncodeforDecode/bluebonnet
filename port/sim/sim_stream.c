/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Simulated live receive-audio stream, so the Mac side of P25 following (tools/p25live.py, the control
 * panel's P25 tab) can be tested without the radio. Same console commands as port/rt880/capture.c:
 *   stream [rate] [baud]    reply "ok stream rate=... baud=...", then one signed byte per sample
 *                           ((ADC code - 2048) / 4, clamped to +-127) and the marker 0x80 <block counter>
 *                           after every 256 samples, in real time, until any byte arrives; then
 *                           "ok stream end samples=... ovr=0". Nothing else runs meanwhile, as on the radio.
 *   capflat [on [af]|off]   accepted and remembered; there is no receive path to flatten here
 * The samples are replayed from the file named by the environment variable SIM_STREAM_FILE (little-endian
 * uint16 ADC codes, recorded at the rate asked for; it loops). Without one the stream is low-level noise.
 *
 * For the firmware's own decoders (hal_p25_*, further down) the same file is the control channel, and
 * SIM_VOICE_DIR names a folder of recordings of voice channels: see there. */
#define _XOPEN_SOURCE 600
#define _DARWIN_C_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "console.h"
#include "hal.h"

static uint16_t *clip;              /* the recording, loaded on first use */
static long clip_len, clip_pos;
static bool clip_tried, flat_armed;
static unsigned flat_af = 1;
static uint32_t noise_state = 0x1234567u;

static void clip_load(void)
{
    const char *path = getenv("SIM_STREAM_FILE");
    clip_tried = true;
    if (!path || !*path) return;
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "sim stream: cannot open %s: noise instead\n", path); return; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f) / 2;
    fseek(f, 0, SEEK_SET);
    if (n > 0 && (clip = malloc((size_t)n * 2)) != 0) clip_len = (long)fread(clip, 2, (size_t)n, f);
    fclose(f);
    fprintf(stderr, "sim stream: %ld samples from %s\n", clip_len, path);
}

static int next_code(void)          /* one 12-bit ADC code */
{
    if (clip_len > 0) {
        const uint8_t *p = (const uint8_t *)&clip[clip_pos];
        if (++clip_pos >= clip_len) clip_pos = 0;
        return p[0] | p[1] << 8;
    }
    noise_state = noise_state * 1664525u + 1013904223u;
    return 2048 + (int)(noise_state >> 24 & 31) - 16;
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void drain(void)
{
    uint8_t junk[64];
    while (hal_uart_read(junk, sizeof junk) > 0) { }
}

/* The stream goes to the pty alone (not to the headless stdout copy of the console), and what the pty
 * will not take yet is held back rather than lost: its buffer is about 1 KB, a real serial driver's is
 * far larger. main.c keeps the descriptor to itself, so find it: the one that has a slave name. */
static int pty_master(void)
{
    static int fd = -2;
    if (fd == -2) {
        fd = -1;
        for (int i = 3; i < 256 && fd < 0; i++)
            if (ptsname(i)) fd = i;
    }
    return fd;
}

#define BACKLOG (64 * 1024)         /* about 3 s: past that the reader has gone and bytes are dropped, as on the radio */
static uint8_t backlog[BACKLOG];
static int backlog_len;

static void stream_send(const uint8_t *buf, int n)
{
    int fd = pty_master();
    if (fd < 0) { hal_uart_write(buf, n); return; }
    if (n > BACKLOG - backlog_len) n = BACKLOG - backlog_len;
    memcpy(backlog + backlog_len, buf, (size_t)n);
    backlog_len += n;
    while (backlog_len > 0) {
        ssize_t w = write(fd, backlog, (size_t)backlog_len);
        if (w <= 0) break;                                 /* full: try again on the next burst */
        backlog_len -= (int)w;
        memmove(backlog, backlog + w, (size_t)backlog_len);
    }
}

static void stream_run(unsigned long rate, unsigned long baud)
{
    uint8_t out[1024], stop;
    unsigned long count = 0;
    if (!clip_tried) clip_load();
    console_printf("ok stream rate=%lu baud=%lu clk=0\r\n", rate, baud);
    usleep(100000);                 /* where the radio changes speed; a pty has none, the pauses stay */
    drain();
    usleep(50000);
    backlog_len = 0;
    double t0 = now_s();
    for (;;) {
        if (hal_uart_read(&stop, 1) > 0) break;            /* any byte from the Mac ends the stream */
        unsigned long due = (unsigned long)((now_s() - t0) * (double)rate);
        if (due - count > rate / 4) {                      /* we were suspended: do not burst to catch up */
            t0 += (double)(due - count - rate / 50) / (double)rate;
            due = count + rate / 50;
        }
        int n = 0;
        while (count < due && n < (int)sizeof out - 3) {
            int d = (next_code() - 2048) / 4;
            out[n++] = (uint8_t)(int8_t)(d > 127 ? 127 : d < -127 ? -127 : d);
            if ((++count & 255) == 0) {
                out[n++] = 0x80;
                out[n++] = (uint8_t)(count >> 8);
            }
        }
        stream_send(out, n);
        usleep(2000);
    }
    usleep(100000);
    drain();
    console_printf("ok stream end samples=%lu ovr=0\r\n", count);
}

/* ---------------- the same recording for the firmware's own decoder (core/p25cc.c via hal_p25_*) ----------------
 * In real time, like the radio: read() hands over the samples that have become due since the last call,
 * and when the caller stays away for longer than the radio's buffer holds (4096 samples) the excess is
 * dropped and reported. SIM_P25_SPEED=8 in the environment plays the file that many times faster, for
 * tests that should not take a minute.
 *
 * Voice channels. With SIM_VOICE_DIR=<folder of .u16 files> the frequency the sampler was started on is
 * the control channel and plays SIM_STREAM_FILE; whenever the receiver is then retuned to any other
 * frequency (and hal_p25_start() called again, as after every retune) the next file of the folder, in
 * name order, plays from its start, and noise once it has ended: what arriving on a voice channel in the
 * middle of a call is like. Back on the first frequency the control recording carries on, further along
 * by the time spent away. So core/trunk.c and core/trunkrx.c run their whole loop here.
 *
 * Voice out (hal_p25_voice / hal_p25_pcm_write): a queue of PCM_QUEUE samples played at 8000 a second,
 * through the SDL sound device when the window is open, by the clock otherwise. SIM_P25_WAV=<file> also
 * writes every sample accepted, in order, as a WAV file (8 kHz, 16 bit, mono), finished whenever voice
 * mode is left. The console command "p25pcm" reports: ok p25pcm on=<voice mode> written=<samples
 * accepted> played=<samples played> starved=<times the queue ran empty in voice mode after sound>
 * voice_files=<n> voice_plays=<files started>. SIM_P25_NO_VOICE=1 makes hal_p25_voice() refuse, as a
 * port without the hardware for it does.
 *
 * Several sites. SIM_CC_HZ=<Hz>[,<Hz>...] puts the control recording on those frequencies only: a sampler
 * started anywhere else hears noise, as on a control channel that is out of reach (core/roam.c's tests).
 * The console command "simcc <Hz>[,<Hz>...]" changes the list while running, "simcc any" drops it. */
#define P25_BUFFER 4096
static bool p25_on;
static double p25_t0, p25_speed = 1.0;
static unsigned long p25_count;

#define VOICE_FILES 64
static char *voice_path[VOICE_FILES];
static int voice_n = -1, voice_next;
static unsigned long voice_plays;
static uint16_t *voice;             /* the voice recording playing, or 0 */
static long voice_len, voice_pos;
static uint32_t control_hz;
static bool on_voice;
#define CC_LIST 8
static uint32_t cc_list[CC_LIST];
static int cc_n = -1;               /* -1: SIM_CC_HZ not read yet; 0: the recording is on every frequency */
uint32_t sim_tuned_hz(void);        /* main.c */

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void voice_list(void)
{
    const char *dir = getenv("SIM_VOICE_DIR");
    voice_n = 0;
    if (!dir || !*dir) return;
    DIR *d = opendir(dir);
    if (!d) { fprintf(stderr, "sim voice: cannot open %s\n", dir); return; }
    for (struct dirent *e; (e = readdir(d)) != 0 && voice_n < VOICE_FILES; ) {
        size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 4, ".u16")) continue;
        char *p = malloc(strlen(dir) + n + 2);
        if (!p) break;
        sprintf(p, "%s/%s", dir, e->d_name);
        voice_path[voice_n++] = p;
    }
    closedir(d);
    qsort(voice_path, (size_t)voice_n, sizeof voice_path[0], by_name);
    fprintf(stderr, "sim voice: %d recordings in %s\n", voice_n, dir);
}

static void voice_open(void)
{
    free(voice);
    voice = 0;
    voice_len = voice_pos = 0;
    if (voice_n <= 0) return;
    const char *path = voice_path[voice_next];
    voice_next = (voice_next + 1) % voice_n;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f) / 2;
    fseek(f, 0, SEEK_SET);
    if (n > 0 && (voice = malloc((size_t)n * 2)) != 0) voice_len = (long)fread(voice, 2, (size_t)n, f);
    fclose(f);
    voice_plays++;
    fprintf(stderr, "sim voice: %ld samples from %s\n", voice_len, path);
}

static void cc_parse(const char *text)
{
    cc_n = 0;
    while (text && *text && cc_n < CC_LIST) {
        char *end;
        unsigned long hz = strtoul(text, &end, 10);
        if (end == text) break;
        if (hz) cc_list[cc_n++] = (uint32_t)hz;
        text = *end == ',' ? end + 1 : end;
    }
}

static bool cc_on_air(void)         /* is there a control channel where the sampler was started? */
{
    if (cc_n <= 0) return true;
    for (int i = 0; i < cc_n; i++)
        if (cc_list[i] == control_hz) return true;
    return false;
}

static int p25_code(void)           /* the sample the receiver hears now */
{
    int control = next_code();      /* the control channel goes on whether we listen or not */
    if (!on_voice && cc_on_air()) return control;
    if (on_voice && voice_pos < voice_len) {
        const uint8_t *p = (const uint8_t *)&voice[voice_pos++];
        return p[0] | p[1] << 8;
    }
    noise_state = noise_state * 1664525u + 1013904223u;
    return 2048 + (int)(noise_state >> 24 & 31) - 16;
}

static void pcm_close(void);

bool hal_p25_start(void)
{
    if (!clip_tried) clip_load();
    if (voice_n < 0) voice_list();
    if (cc_n < 0) cc_parse(getenv("SIM_CC_HZ"));
    if (!p25_on) {
        const char *speed = getenv("SIM_P25_SPEED");
        p25_speed = speed && atof(speed) > 0 ? atof(speed) : 1.0;
        p25_on = true;
        p25_t0 = now_s();
        p25_count = 0;
        control_hz = sim_tuned_hz();
        on_voice = false;
    } else if (voice_n > 0) {       /* after a retune */
        bool was = on_voice;
        on_voice = sim_tuned_hz() != control_hz;
        if (on_voice && !was) voice_open();
    }
    return true;
}

void hal_p25_stop(void)
{
    p25_on = on_voice = false;
    hal_p25_voice(false);
}

int hal_p25_read(int16_t *buf, int max, bool *lost)
{
    if (!p25_on) return 0;
    unsigned long due = (unsigned long)((now_s() - p25_t0) * (double)HAL_P25_RATE * p25_speed);
    if (due - p25_count > P25_BUFFER) {
        for (unsigned long skip = due - p25_count - P25_BUFFER; skip; skip--, p25_count++) p25_code();
        *lost = true;
    }
    int n = 0;
    for (; n < max && p25_count < due; n++, p25_count++) buf[n] = (int16_t)(p25_code() - 2048);
    return n;
}

/* ---------------- decoded voice out ---------------- */
#define PCM_QUEUE 2048              /* samples; a power of two. The radio's is smaller: hal.h asks for 640 or more */
static int16_t pcm_q[PCM_QUEUE];
static volatile unsigned pcm_head, pcm_tail;    /* written by the core / read by the sound device */
static bool pcm_on, pcm_sounded;
static double pcm_t;                /* when the clock last took samples */
static unsigned long pcm_written, pcm_played, pcm_starved;
static FILE *pcm_wav;
static unsigned long pcm_wav_samples;

static void pcm_wav_header(void)
{
    uint32_t bytes = (uint32_t)pcm_wav_samples * 2, rate = 8000, byte_rate = 16000, riff = 36 + bytes, sixteen = 16;
    uint16_t pcm = 1, ch = 1, align = 2, bits = 16;
    uint8_t h[44] = "RIFF";
    memcpy(h + 4, &riff, 4); memcpy(h + 8, "WAVEfmt ", 8);
    memcpy(h + 16, &sixteen, 4); memcpy(h + 20, &pcm, 2); memcpy(h + 22, &ch, 2); memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &byte_rate, 4); memcpy(h + 32, &align, 2); memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &bytes, 4);
    fseek(pcm_wav, 0, SEEK_SET);
    fwrite(h, 1, 44, pcm_wav);
    fseek(pcm_wav, 0, SEEK_END);
    fflush(pcm_wav);
}

static void pcm_close(void)
{
    if (pcm_wav) pcm_wav_header();
}

/* The sound device takes n samples (its own thread): mixed into what the sound clips put there. */
void sim_p25_pcm_mix(int16_t *out, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned tail = pcm_tail;
        if (tail == pcm_head) {
            if (pcm_on && pcm_sounded) { pcm_starved++; pcm_sounded = false; }
            break;
        }
        int v = out[i] + pcm_q[tail & (PCM_QUEUE - 1)];
        out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        pcm_tail = tail + 1;
        pcm_played++;
        pcm_sounded = true;
    }
}

/* No sound device: the clock plays the queue. */
void sim_p25_pcm_pump(void)
{
    double now = now_s();
    long due = (long)((now - pcm_t) * 8000.0);
    if (due <= 0) return;
    pcm_t += (double)due / 8000.0;
    if (due > PCM_QUEUE) due = PCM_QUEUE;
    for (; due > 0; due--) {
        if (pcm_tail == pcm_head) {
            if (pcm_on && pcm_sounded) { pcm_starved++; pcm_sounded = false; }
            break;
        }
        pcm_tail = pcm_tail + 1;
        pcm_played++;
        pcm_sounded = true;
    }
}

bool hal_p25_voice(bool on)
{
    if (on && (!p25_on || getenv("SIM_P25_NO_VOICE"))) return false;    /* the latter: a port that cannot, for the tests */
    if (on && !pcm_on) {
        const char *path = getenv("SIM_P25_WAV");
        if (!pcm_wav && path && *path && (pcm_wav = fopen(path, "wb")) != 0) { pcm_wav_header(); atexit(pcm_close); }
        pcm_tail = pcm_head;
        pcm_sounded = false;
        pcm_t = now_s();
    }
    if (!on && pcm_on) pcm_close();
    pcm_on = on;
    return on;
}

int hal_p25_pcm_space(void)
{
    return pcm_on ? (int)(PCM_QUEUE - (pcm_head - pcm_tail)) : 0;
}

int hal_p25_pcm_write(const int16_t *pcm, int n)
{
    int space = hal_p25_pcm_space();
    if (n > space) n = space;
    for (int i = 0; i < n; i++) pcm_q[(pcm_head + (unsigned)i) & (PCM_QUEUE - 1)] = pcm[i];
    pcm_head += (unsigned)n;
    pcm_written += (unsigned long)n;
    if (pcm_wav && n > 0) { fwrite(pcm, 2, (size_t)n, pcm_wav); pcm_wav_samples += (unsigned long)n; }
    return n;
}

bool sim_stream_console(char *line)
{
    if (!strcmp(line, "p25pcm")) {
        console_printf("ok p25pcm on=%d written=%lu played=%lu starved=%lu voice_files=%d voice_plays=%lu\r\n", pcm_on, pcm_written,
                       pcm_played, pcm_starved, voice_n < 0 ? 0 : voice_n, voice_plays);
        return true;
    }
    if (!strncmp(line, "simcc ", 6)) {
        cc_parse(strcmp(line + 6, "any") ? line + 6 : "");
        console_printf("ok simcc %d\r\n", cc_n);
        return true;
    }
    if (!strcmp(line, "stream") || !strncmp(line, "stream ", 7)) {
        unsigned long rate = 19200, baud = 460800;
        if (line[6]) {
            char *p;
            unsigned long v = strtoul(line + 7, &p, 10);
            if (v) rate = v;
            v = strtoul(p, 0, 10);
            if (v) baud = v;
        }
        if (rate < 4800 || rate > 48000 || baud < rate * 24) { console_printf("err stream <rate 4800-48000> <baud at least 24 x rate>\r\n"); return true; }
        stream_run(rate, baud);
        return true;
    }
    if (!strcmp(line, "capflat") || !strncmp(line, "capflat ", 8)) {
        const char *arg = line + 7;
        while (*arg == ' ') arg++;
        if (!strncmp(arg, "on", 2) && (!arg[2] || arg[2] == ' ')) {
            unsigned af = arg[2] ? (unsigned)strtoul(arg + 3, 0, 10) : 1;
            if (af < 1 || af > 15) { console_printf("err af 1-15 (1 FM, 4 baseband, 9 bypass)\r\n"); return true; }
            flat_af = af;
            flat_armed = true;
        } else if (!strcmp(arg, "off")) {
            flat_armed = false;
        } else if (*arg) {
            console_printf("err capflat [on [af]|off]\r\n");
            return true;
        }
        console_printf("ok capflat armed=%d af=%u sim\r\n", flat_armed, flat_af);
        return true;
    }
    return false;
}
