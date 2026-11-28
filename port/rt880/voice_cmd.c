/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Speaking while sampling: the console side, and the experiment that says whether it works.
 * NOTHING HERE HAS RUN ON A RADIO YET.
 *
 * The question: with the P25 monitor on a control channel, the receiver turned down to a faint noise and
 * decoded speech playing from the speaker through the same wire the decoder listens on, does the decoder
 * still read the channel? capture.c has the machinery (hal_p25_voice, the DAC written from the sampler's
 * interrupt, the echo canceller); this file drives it from the console.
 *
 *   p25 echo [level] [vol] [nocancel] [sq<Hz>]
 *       needs "p25 on <MHz>" on a control channel first. level: BK4819 register 0x48 while speaking, hex
 *       (b3a1 about -24 dB, b02f -29, b3a0 -34; 0 = leave it); vol: 0..1024, 256 = full scale; both default
 *       to "p25 voicecfg". nocancel: the decoder gets the samples as the ADC read them (the canceller still
 *       learns and measures). sq<Hz>: play a square wave of that frequency for 2 s instead of the speech
 *       (for looking at the echo path with "p25 dump").
 *       Replies "ok p25 echo started ..." at once and nothing else blocks: the radio goes on working. Then
 *       2 s as it is (the rate "before"), 2 s in voice mode with nothing playing ("quiet": receiver turned
 *       down, DAC and amplifier on the wire), then the 5 s of built-in voice frames (core/imbe/imbe_vec.c)
 *       decoded frame by frame in the main loop and queued with hal_p25_pcm_write, as a real call would be
 *       ("play"); then voice mode is left and one line is pushed:
 *         !echo level=b02f vol=128 cancel=1 before=28.4 quiet=22.6 play=21.9 erle=31.5 first=18.2 in=44.1
 *               res=5.3 rxq=5.0 taps=16 solves=92 under=0 clip=0 isr=421/633 aux=912 drop=0 ovr=0 gaps=0 frames=250
 *       before / quiet / play   verified control-channel messages per second in the three phases. The
 *                               experiment has worked if play is close to quiet.
 *       erle                    dB: what was on the wire while we played, over what was left of it after
 *                               the canceller, from the second second of playing on. The receiver is in
 *                               both, so this cannot exceed the ratio of our sound to the receiver.
 *       first                   the same over the first second, where the canceller was still learning
 *       in, res, rxq            ADC counts rms: the wire while playing; what was left while playing; what
 *                               was left in the pauses (the receiver alone). res = rxq: no echo left that
 *                               matters. res well above rxq: that much of our speech is still there.
 *       taps, solves            filter length; lessons the canceller has applied since power-on
 *       under                   times the 8 kHz queue ran dry before the last frame was queued
 *       clip                    DAC codes held back at the limit
 *       isr=avg/max             processor cycles in the sampler's interrupt in voice mode (5000 = the whole
 *                               sample period); aux = the worst of those that also read the side keys
 *       drop, ovr, gaps         ring full / ADC results overwritten / gaps the decoder was told of, in all
 *       "p25 echo stat" repeats the last result as "ok echo ...", "p25 echo stop" abandons a run.
 *   p25 taps        the canceller's model: "=w <first tap index> <eight taps, 1/10000>" rows, then
 *                   "ok taps n=.. solves=.. skipped=.. dc=.. rx=.." (dc: resting level in counts from
 *                   mid-scale; rx: the receiver alone, counts rms x10). The taps say what the wire does
 *                   to a DAC code: tap k is the part of a code step still arriving k + 1 samples later.
 *   p25 dump [count] [every] [trigger] [at_ms]
 *                   with numbers: what to record during the next "p25 echo": count samples (up to 256),
 *                   every every-th one, starting at the first DAC code at least trigger from mid-scale
 *                   (0: at once) from at_ms after playing begins. Without: print the record,
 *                     =dump n=256 every=1 fmt=dac,adc,out+800 (3 hex digits each, 8 samples a row)
 *                     =t 8007f3801...
 *                     ok dump 256
 *                   dac: the code written just after that row's adc was read (so it shows from the next
 *                   adc on); adc: the code read; out: the cancelled sample plus 0x800.
 *   p25 voicecfg [name value]...
 *                   settings, kept until power-off: level <hex> vol <n> limit <codes> hold <ms>
 *                   cancel 0|1 sync 0|1 (capture.c)  taps <1-32> block <8-13> step <0-4> ridge <n>
 *                   prior <n> thin <0-3> dc <n> adapt 0|1 (core/echo.h)  clear 1 (forget the model).
 *                   Replies with all of them and, in voice mode, the interrupt's times. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board.h"
#include "console.h"
#include "hal.h"
#include "imbe/imbe_dec.h"
#include "imbe/imbe_vec.h"
#include "p25cc.h"
#include "p25mon.h"
#include "pcmup.h"
#include "voice.h"

enum { EX_IDLE, EX_BEFORE, EX_QUIET, EX_PLAY, EX_DRAIN };
#define BEFORE_MS 2000u
#define QUIET_MS  2000u
#define PLAY_MAX_MS 9000u               /* the frames last 5 s: past this something is stuck and the run is ended */
#define DRAIN_MS  400u
#define SQ_FRAMES 100                   /* a square wave plays for 2 s */

typedef struct { imbe_t dec; int16_t pcm[IMBE_SAMPLES]; } work_t;

static struct {
    uint8_t  phase;
    bool     square;
    uint16_t sq_hz;
    uint32_t sq_pos;
    uint32_t t0;                        /* hal_millis() when the phase began */
    uint32_t msgs0, samples0;           /* the decoder's counters then */
    uint32_t before10, quiet10;         /* messages per second, x10 */
    int      frame, frames;
    uint32_t under;
    bool     second_taken;
    voice_meas_t second;                /* the canceller's counters one second into playing */
    voice_cfg_t saved;
    work_t  *work;
} ex;
static struct { uint16_t count, every, trigger, at_ms; bool armed; } dump_cfg = { VOICE_DUMP_MAX, 1, 64, 2000, false };
static char result[260];

static uint32_t isqrt64(uint64_t v)
{
    uint64_t r = 0, bit = 1ull << 62;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return (uint32_t)r;
}

/* rms in tenths of a count from a sum of squares of counts x16 */
static uint32_t rms10(uint64_t sum, uint32_t n)
{
    return n ? isqrt64(sum / n * 100u) / 16u : 0;
}

static uint32_t rate10(void)            /* verified messages per second since the phase began, x10 */
{
    uint32_t samples = p25cc.samples - ex.samples0;
    return samples ? (uint32_t)((uint64_t)(p25cc.msgs - ex.msgs0) * HAL_P25_RATE * 10u / samples) : 0;
}

static void phase(uint8_t next)
{
    ex.phase = next;
    ex.t0 = hal_millis();
    ex.msgs0 = p25cc.msgs;
    ex.samples0 = p25cc.samples;
}

static void finish(const char *why)
{
    voice_stat_t st;
    voice_meas_t m;
    voice_stat(&st);
    voice_meas(&m);
    uint32_t play10 = rate10();
    hal_p25_voice(false);
    uint16_t level = voice_cfg.level48, vol = voice_cfg.vol;
    uint8_t cancel = voice_cfg.cancel;
    voice_cfg = ex.saved;
    ex.phase = EX_IDLE;
    if (why) {
        snprintf(result, sizeof result, "echo failed: %s", why);
    } else {
        if (!ex.second_taken) memset(&ex.second, 0, sizeof ex.second);
        uint32_t n = m.n_active - ex.second.n_active;
        uint64_t in = m.in_active - ex.second.in_active, out = m.out_active - ex.second.out_active;
        int erle = echo_db10(in, out), first = echo_db10(ex.second.in_active, ex.second.out_active);
        uint32_t in10 = rms10(in, n), res10 = rms10(out, n), rxq10 = rms10(m.out_quiet, m.n_quiet);
        snprintf(result, sizeof result,
                 "echo level=%04x vol=%u cancel=%u before=%lu.%lu quiet=%lu.%lu play=%lu.%lu erle=%s%d.%d first=%s%d.%d in=%lu.%lu "
                 "res=%lu.%lu rxq=%lu.%lu taps=%u solves=%lu under=%lu clip=%lu isr=%lu/%lu aux=%lu drop=%lu ovr=%lu gaps=%lu frames=%d",
                 level, vol, cancel, (unsigned long)(ex.before10 / 10), (unsigned long)(ex.before10 % 10),
                 (unsigned long)(ex.quiet10 / 10), (unsigned long)(ex.quiet10 % 10), (unsigned long)(play10 / 10),
                 (unsigned long)(play10 % 10), erle < 0 ? "-" : "", abs(erle) / 10, abs(erle) % 10,
                 first < 0 ? "-" : "", abs(first) / 10, abs(first) % 10,
                 (unsigned long)(in10 / 10), (unsigned long)(in10 % 10), (unsigned long)(res10 / 10), (unsigned long)(res10 % 10),
                 (unsigned long)(rxq10 / 10), (unsigned long)(rxq10 % 10), voice_echo.taps, (unsigned long)voice_echo.solves,
                 (unsigned long)ex.under, (unsigned long)st.clipped, (unsigned long)st.isr_avg, (unsigned long)st.isr_max,
                 (unsigned long)st.isr_aux_max, (unsigned long)st.drops, (unsigned long)st.overflow,
                 (unsigned long)p25mon.gaps, ex.frames);
    }
    console_printf("!%s\r\n", result);
}

/* One frame of 8 kHz sound into the queue, if there is room. False when there is nothing left to queue. */
static bool feed(void)
{
    int total = ex.square ? SQ_FRAMES : imbe_vec_count;
    if (ex.frame >= total) return false;
    if (hal_p25_pcm_space() < IMBE_SAMPLES) return true;
    int16_t *pcm = ex.work->pcm;
    if (ex.square) {
        uint32_t half = 4000u / ex.sq_hz ? 4000u / ex.sq_hz : 1;
        for (int i = 0; i < IMBE_SAMPLES; i++, ex.sq_pos++) pcm[i] = (ex.sq_pos / half) & 1 ? 8000 : -8000;
    } else {
        imbe_decode(&ex.work->dec, imbe_vec[ex.frame], imbe_vec[ex.frame][11], pcm);
    }
    hal_p25_pcm_write(pcm, IMBE_SAMPLES);
    ex.frame++;
    ex.frames++;
    return true;
}

void voice_tick(void)
{
    if (ex.phase == EX_IDLE) return;
    uint32_t ms = hal_millis() - ex.t0;
    if (!voice_sampler_running()) { finish("the P25 monitor stopped"); return; }
    switch (ex.phase) {
    case EX_BEFORE:
        if (ms < BEFORE_MS) break;
        ex.before10 = rate10();
        if (!hal_p25_voice(true)) { finish("voice mode refused"); break; }
        phase(EX_QUIET);
        break;
    case EX_QUIET:
        if (ms < QUIET_MS) break;
        ex.quiet10 = rate10();
        imbe_init(&ex.work->dec);
        phase(EX_PLAY);
        break;
    case EX_PLAY: {
        voice_stat_t st;
        if (!ex.second_taken && ms >= 1000) { voice_meas(&ex.second); ex.second_taken = true; }
        if (dump_cfg.armed && ms >= dump_cfg.at_ms) {
            dump_cfg.armed = false;
            voice_dump_arm(dump_cfg.count, dump_cfg.every, dump_cfg.trigger);
        }
        if (feed() && ms < PLAY_MAX_MS) break;
        voice_stat(&st);
        ex.under = st.underruns;                               /* running dry after the last frame is no fault */
        uint32_t keep_msgs = ex.msgs0, keep_samples = ex.samples0;
        phase(EX_DRAIN);
        ex.msgs0 = keep_msgs;                                  /* "play" is counted to the end of the sound */
        ex.samples0 = keep_samples;
        break;
    }
    case EX_DRAIN:
        if (hal_p25_pcm_space() >= PCMUP_QUEUE - 1 || ms >= DRAIN_MS) finish(0);
        break;
    }
}

static bool word(const char **p, char *out, size_t size)
{
    const char *s = *p;
    size_t n = 0;
    while (*s == ' ') s++;
    if (!*s) return false;
    while (*s && *s != ' ') { if (n + 1 < size) out[n++] = *s; s++; }
    out[n] = 0;
    *p = s;
    return true;
}

static void cmd_echo(const char *a)
{
    char w[16];
    if (!strcmp(a, " stat")) { console_printf(result[0] ? "ok %s\r\n" : "err no run yet%s\r\n", result); return; }
    if (!strcmp(a, " stop")) {
        if (ex.phase != EX_IDLE) finish("stopped");
        console_printf("ok\r\n");
        return;
    }
    if (ex.phase != EX_IDLE) { console_printf("err a run is in progress (p25 echo stop)\r\n"); return; }
    if (!voice_sampler_running() || !p25mon.on) { console_printf("err the P25 monitor is not running (p25 on <MHz>)\r\n"); return; }
    size_t size;
    void *ram = voice_spare(&size);
    if (size < sizeof(work_t)) { console_printf("err needs %u bytes, there are %u\r\n", (unsigned)sizeof(work_t), (unsigned)size); return; }
    ex.saved = voice_cfg;
    ex.square = false;
    for (int i = 0; word(&a, w, sizeof w); ) {
        if (!strcmp(w, "nocancel")) voice_cfg.cancel = 0;
        else if (!strncmp(w, "sq", 2)) { ex.square = true; ex.sq_hz = (uint16_t)atoi(w + 2); if (ex.sq_hz < 1) ex.sq_hz = 1; }
        else if (i == 0) { voice_cfg.level48 = (uint16_t)strtoul(w, 0, 16); i++; }
        else if (i == 1) { unsigned v = (unsigned)atoi(w); voice_cfg.vol = (uint16_t)(v > 1024 ? 1024 : v); i++; }
        else { voice_cfg = ex.saved; console_printf("err p25 echo [level-hex48] [vol] [nocancel] [sq<Hz>]\r\n"); return; }
    }
    ex.work = ram;
    ex.frame = ex.frames = 0;
    ex.sq_pos = 0;
    ex.under = 0;
    ex.second_taken = false;
    ex.before10 = ex.quiet10 = 0;
    dump_cfg.armed = true;
    phase(EX_BEFORE);
    console_printf("ok p25 echo started level=%04x vol=%u cancel=%u %s: the result follows as \"!echo ...\" in about %u s\r\n",
                   voice_cfg.level48, voice_cfg.vol, voice_cfg.cancel, ex.square ? "square wave" : "speech", ex.square ? 6u : 10u);
}

static void cmd_taps(void)
{
    const echo_t *e = &voice_echo;
    char row[120];
    for (int k = 0; k < e->taps; k += 8) {
        int n = snprintf(row, sizeof row, "=w %d", k);
        for (int i = k; i < k + 8 && i < e->taps; i++) {
            int v = (int)(((int64_t)e->w[i] * 10000 + (e->w[i] < 0 ? -(1 << 23) : 1 << 23)) >> ECHO_Q);
            n += snprintf(row + n, sizeof row - (size_t)n, " %d", v);
        }
        console_printf("%s\r\n", row);
    }
    console_printf("ok taps n=%u solves=%lu skipped=%lu dc=%ld rx=%lu\r\n", e->taps, (unsigned long)e->solves,
                   (unsigned long)e->skipped, (long)(e->dc / 256), (unsigned long)(isqrt64((uint64_t)e->noise * 100u) / 16u));
}

static void cmd_dump(const char *a)
{
    static const char hex[] = "0123456789abcdef";
    char w[16];
    if (word(&a, w, sizeof w)) {
        unsigned v = (unsigned)atoi(w);
        dump_cfg.count = (uint16_t)(v < 1 ? 1 : v > VOICE_DUMP_MAX ? VOICE_DUMP_MAX : v);
        if (word(&a, w, sizeof w)) dump_cfg.every = (uint16_t)(atoi(w) < 1 ? 1 : atoi(w));
        if (word(&a, w, sizeof w)) dump_cfg.trigger = (uint16_t)atoi(w);
        if (word(&a, w, sizeof w)) dump_cfg.at_ms = (uint16_t)atoi(w);
        console_printf("ok dump set count=%u every=%u trigger=%u at_ms=%u\r\n", dump_cfg.count, dump_cfg.every, dump_cfg.trigger, dump_cfg.at_ms);
        return;
    }
    const voice_triple_t *t;
    unsigned every;
    bool done;
    int n = voice_dump_get(&t, &every, &done);
    if (ex.phase != EX_IDLE) { console_printf("err a run is in progress\r\n"); return; }
    if (!voice_sampler_running()) { console_printf("err the record is gone: the P25 monitor has stopped and other commands use that memory\r\n"); return; }
    if (n <= 0) { console_printf("err nothing recorded (p25 echo first; the record starts at_ms into the playing, at the first code past the trigger)\r\n"); return; }
    console_printf("=dump n=%d every=%u fmt=dac,adc,out+800 (3 hex digits each, 8 samples a row)\r\n", n, every);
    char row[84];
    for (int i = 0; i < n; ) {
        int k = 0;
        row[k++] = '='; row[k++] = 't'; row[k++] = ' ';
        for (int j = 0; j < 8 && i < n; j++, i++) {
            int out = t[i].out + 2048;
            unsigned v[3] = { t[i].dac & 0xFFFu, t[i].adc & 0xFFFu, (unsigned)(out < 0 ? 0 : out > 4095 ? 4095 : out) };
            for (int f = 0; f < 3; f++) {
                row[k++] = hex[v[f] >> 8];
                row[k++] = hex[v[f] >> 4 & 15];
                row[k++] = hex[v[f] & 15];
            }
        }
        row[k++] = '\r'; row[k++] = '\n';
        hal_uart_write(row, k);
    }
    console_printf("ok dump %d\r\n", n);
}

static void cmd_cfg(const char *a)
{
    char name[12], val[12];
    voice_stat_t st;
    voice_stat(&st);
    echo_t *e = &voice_echo;
    if (!e->taps) echo_init(e);                                /* never used yet: show (and change) the defaults */
    while (word(&a, name, sizeof name)) {
        if (!word(&a, val, sizeof val)) { console_printf("err %s needs a value\r\n", name); return; }
        if (st.on || ex.phase != EX_IDLE) { console_printf("err not while speaking\r\n"); return; }
        unsigned v = (unsigned)strtoul(val, 0, 10);
        if (!strcmp(name, "level")) voice_cfg.level48 = (uint16_t)strtoul(val, 0, 16);
        else if (!strcmp(name, "vol")) voice_cfg.vol = (uint16_t)(v > 1024 ? 1024 : v);
        else if (!strcmp(name, "limit")) voice_cfg.limit = (uint16_t)(v > 2047 ? 2047 : v);
        else if (!strcmp(name, "hold")) voice_cfg.hold_ms = (uint16_t)(v < 20 ? 20 : v > 1000 ? 1000 : v);
        else if (!strcmp(name, "cancel")) voice_cfg.cancel = v != 0;
        else if (!strcmp(name, "sync")) voice_cfg.sync = v != 0;
        else if (!strcmp(name, "deaf")) voice_cfg.deaf = v != 0;
        else if (!strcmp(name, "buf")) voice_cfg.buf = v != 0;
        else if (!strcmp(name, "aux")) { extern uint32_t p25_aux_mask; uint32_t m = 127; while (m + 1 < v && m < 0xFFFF) m = m * 2 + 1; p25_aux_mask = m; }
        else if (!strcmp(name, "chop")) voice_cfg.chop = (uint16_t)(v > 2000 ? 2000 : v);
        else if (!strcmp(name, "st")) voice_cfg.chop_st = (uint8_t)(v > 5 ? 5 : v);
        else if (!strcmp(name, "taps")) e->taps = (uint8_t)(v < 1 ? 1 : v > ECHO_TAPS_MAX ? ECHO_TAPS_MAX : v);
        else if (!strcmp(name, "block")) e->block_log2 = (uint8_t)(v < 8 ? 8 : v > 13 ? 13 : v);
        else if (!strcmp(name, "step")) e->step_shift = (uint8_t)(v > 4 ? 4 : v);
        else if (!strcmp(name, "ridge")) e->ridge_shift = (uint8_t)(v > 24 ? 24 : v);
        else if (!strcmp(name, "prior")) e->prior_shift = (uint8_t)(v > 12 ? 12 : v);
        else if (!strcmp(name, "thin")) e->thin = (uint8_t)(v > 3 ? 3 : v);
        else if (!strcmp(name, "dc")) e->dc_shift = (uint8_t)(v < 4 ? 4 : v > 14 ? 14 : v);
        else if (!strcmp(name, "adapt")) e->adapt = v != 0;
        else if (!strcmp(name, "clear")) { memset(e->w, 0, sizeof e->w); memset(e->rl, 0, sizeof e->rl); e->solves = e->skipped = 0; }
        else { console_printf("err unknown setting %s\r\n", name); return; }
    }
    console_printf("ok voicecfg deaf=%u buf=%u chop=%u st=%u ", voice_cfg.deaf, voice_cfg.buf, voice_cfg.chop, voice_cfg.chop_st);
    console_printf("level=%04x vol=%u limit=%u hold=%u cancel=%u sync=%u taps=%u block=%u step=%u ridge=%u prior=%u thin=%u dc=%u "
                   "adapt=%u | on=%d solves=%lu isr=%lu/%lu aux=%lu under=%lu played=%lu clip=%lu\r\n",
                   voice_cfg.level48, voice_cfg.vol, voice_cfg.limit, voice_cfg.hold_ms, voice_cfg.cancel, voice_cfg.sync,
                   e->taps, e->block_log2, e->step_shift, e->ridge_shift, e->prior_shift, e->thin, e->dc_shift, e->adapt, st.on,
                   (unsigned long)e->solves, (unsigned long)st.isr_avg, (unsigned long)st.isr_max, (unsigned long)st.isr_aux_max,
                   (unsigned long)st.underruns, (unsigned long)st.played, (unsigned long)st.clipped);
}

bool voice_console(char *line)
{
    static const struct { const char *name; int n; } cmds[] = { { "p25 echo", 8 }, { "p25 taps", 8 }, { "p25 dump", 8 }, { "p25 voicecfg", 12 } };
    for (unsigned i = 0; i < sizeof cmds / sizeof cmds[0]; i++) {
        const char *a = line + cmds[i].n;
        if (strncmp(line, cmds[i].name, (size_t)cmds[i].n) || (*a && *a != ' ')) continue;
        if (i == 0) cmd_echo(a);
        else if (i == 1) cmd_taps();
        else if (i == 2) cmd_dump(a);
        else cmd_cfg(a);
        return true;
    }
    return false;
}
