/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Raw receive-audio capture: ADC1 channel 5 (PA5, the audio line) sampled on a hardware clock.
 *
 * An experiment, not a feature: does P25 (C4FM, 4800 symbols/s, four levels) survive in this radio's
 * received audio? `tools/p25scope.py` runs "cap" and analyses the result on the Mac. Nothing here
 * has run on a radio yet.
 *
 * How it samples. TMR3 overflows at the sample rate and its trigger output starts each ADC
 *   conversion in hardware, so the sampling instants do not depend on what the processor is doing.
 *   A loop collects each result before the next conversion ends; interrupts stay on (the tick, the two
 *   serial ports) because they only delay the collecting, not the sampling. Jitter is therefore the
 *   timer's: at most one ADC clock (HCLK / 4, 42 ns) of trigger synchronisation, and none when the
 *   divider is a multiple of 4 (48000, 24000, 16000, 9600 and 8000 Hz all are). The absolute rate
 *   comes from the chip's internal RC oscillator (there is no crystal in this clock tree), so expect
 *   it to be off by up to a percent or so; the header gives clk and div, the real rate is clk / div
 *   times that unknown error, and the Mac tool searches for the symbol clock instead of assuming it.
 *   DMA would allow the loop to go away, but its driver is not in the build and it is not needed:
 *   one conversion takes 4.4 us (92.5 + 12.5 ADC clocks at 24 MHz) and the loop a fraction of that,
 *   against 20.8 us between samples at 48 kHz. Limit: 100 kHz.
 *   Lost samples would show as: the ADC overflow flag ("ovr"), and the cycle counter between the
 *   first and last sample not matching the count ("lost"). "lat" is the worst delay, in tenths of a
 *   microsecond, between a trigger and the loop taking its result (the conversion itself is 44 of it).
 *
 * What it borrows and gives back: PA5 (also the DAC2 output for sound clips: DAC2 is switched off
 *   and the pin made analog for the duration), ADC1's trigger, channel and sample-time settings
 *   (board.c polls ADC1 for the side keys and the battery), TMR3 (unused elsewhere).
 *
 * Receiver settings for a P25 test ("capflat"). The BK4819 shapes voice audio after its FM
 *   demodulator: 300 Hz high-pass, 3 kHz low-pass and de-emphasis. C4FM needs a flat response from
 *   near DC to about 3 kHz, so each of them damages it (the high-pass most: it removes the average
 *   level that tells the four symbols apart). Register 0x2B switches them off one by one:
 *     bit 10 = RX 300 Hz high-pass off, bit 9 = RX 3 kHz low-pass off, bit 8 = RX de-emphasis off
 *     (bits 2..0 are the transmit filters, bits 15 and 14 DC cancellation after the demodulator).
 *   Source: the register notes in the UV-K5 open firmwares (OneOfEleven/uv-k5-firmware-custom,
 *   driver/bk4819.c, "REG_2B"; the same list is in the Beken BK4819 register document they quote).
 *   The stock RT-880 firmware never writes 0x2B (FINDINGS.md), so the filters are all on by default.
 *   Register 0x47 bits 11..8 choose what reaches the audio output: 0 mute, 1 FM, 4 "baseband 1"
 *   (commented RAW), 5 "baseband 2", 7 AM, 9 "bypass" (egzumer/uv-k5-firmware-custom,
 *   driver/bk4819.h, BK4819_AF_Type_t). Mode 1 with the three filters off is the well-understood
 *   choice and the default here; 4 and 9 can be tried with "capflat on 4".
 *   "capflat on" only arms it: the registers are changed just before each capture and put back
 *   straight after, because the squelch code rewrites 0x47 whenever the squelch moves. While armed,
 *   a capture therefore records the demodulator even when the squelch is closed.
 *   Also needed, outside this file: tune with the wide filter (`tune <MHz> FM`; a 12.5 kHz P25
 *   signal deviates up to about 3 kHz and the narrow filter adds distortion) and no tone.
 *   Not known until measured: whether the path from the BK4819 to PA5 passes low frequencies
 *   (a small coupling capacitor would do the same harm as the 300 Hz filter).
 */
#include <stdlib.h>
#include <string.h>
#include "board.h"
#include "console.h"
#include "echo.h"
#include "hal.h"
#include "pcmup.h"
#include "voice.h"

#define CAP_MAX      6144                   /* samples in the console buffer: the 12 KB of RAM above the stack */
#define CAP_RATE_MIN 100u
#define CAP_RATE_MAX 100000u
#define CAP_SKIP     4                      /* conversions thrown away while the input settles on the new channel */

static uint16_t cap_buf[CAP_MAX] __attribute__((section(".hiram")));   /* see app.ld; not zeroed at start-up */

static struct {
    uint32_t clk, div;                      /* real rate = clk / div */
    int32_t  lost;                          /* by the cycle counter; -1 = counter not running */
    uint32_t overflow;                      /* ADC overflow flags seen */
    uint32_t latency;                       /* worst trigger-to-read delay, 0.1 us */
} cap_info;

static bool    flat_armed;
static uint8_t flat_af = 1;

/* Streaming: instead of filling a buffer, every sample goes straight out of the serial port as one
 * signed byte ((code - 2048) / 4, clamped to +-127), until any byte arrives. After every 256 samples
 * a marker follows: 0x80 (a value no sample takes) and a block counter, so the Mac can see lost bytes.
 * The serial port must be fast enough for two bytes per sample period: 460800 baud carries 19.2 kHz. */
/* Experiment ("capdac"): PA5 is both the ADC input we listen on and the DAC2 output the speaker is
 * fed from. To find out whether the two can work at once, a capture can run with DAC2 driving the pin:
 * a steady level, or a 1 kHz square wave of a known size, with the output buffer on or off, and with the
 * speaker amplifier on so a person can say what is audible. */
static int  dac_test;               /* 0 off, 1 steady level, 2 square wave */
static int  dac_level = 2048, dac_amp, dac_buffer, dac_speaker;

static bool     streaming;
static uint32_t stream_count;

static void stream_byte(uint8_t b)
{
    while (usart_flag_get(USART6, USART_TDBE_FLAG) == RESET) { }
    usart_data_transmit(USART6, b);
}

static int cap_core(uint16_t *buf, int samples, uint32_t rate_hz);

static bool p25_busy(void);

int hal_capture(uint16_t *buf, int samples, uint32_t rate_hz)
{
    if (p25_busy()) return 0;                                  /* the P25 monitor has the ADC and the timer */
    if (!buf || samples <= 0 || rate_hz < CAP_RATE_MIN || rate_hz > CAP_RATE_MAX) return 0;
    if ((uint32_t)samples / rate_hz >= 30) return 0;           /* the cycle counter wraps at 44 s */
    streaming = false;
    return cap_core(buf, samples, rate_hz);
}

static int cap_core(uint16_t *buf, int samples, uint32_t rate_hz)
{

    /* APB1 is sysclk / 2, so its timers run at sysclk (as TMR6 in board.c) */
    uint32_t clk = system_core_clock;
    uint32_t div = (clk + rate_hz / 2) / rate_hz;
    uint32_t psc = div >> 16;                                  /* TMR3 counts 16 bits */
    uint32_t period = div / (psc + 1);
    div = period * (psc + 1);

    /* ---- borrow ---- */
    uint32_t adc_ctrl1 = ADC1->ctrl1, adc_ctrl2 = ADC1->ctrl2, adc_spt2 = ADC1->spt2, adc_osq3 = ADC1->osq3;
    uint32_t pa_cfgr = GPIOA->cfgr, pa_pull = GPIOA->pull, pa_omode = GPIOA->omode, pa_odrvr = GPIOA->odrvr;
    uint32_t tmr3_clock = CRM->apb1en & (1u << 1);
    bool dac_clock = (CRM->apb1en & (1u << 29)) != 0;          /* without its clock the DAC cannot be on */
    bool dac2_on = dac_clock && DAC->ctrl_bit.d2en;
    if (dac2_on) dac_enable(DAC2_SELECT, FALSE);
    pin_cfg(GPIOA, GPIO_PINS_5, GPIO_MODE_ANALOG, GPIO_PULL_NONE);
    if (dac_test) {
        crm_periph_clock_enable(CRM_DAC_PERIPH_CLOCK, TRUE);
        dac_2_data_set(DAC2_12BIT_RIGHT, (uint16_t)dac_level);
        dac_output_buffer_enable(DAC2_SELECT, dac_buffer ? TRUE : FALSE);
        dac_enable(DAC2_SELECT, TRUE);
        if (dac_speaker) speaker_request(SPK_CLIPS, 1);
    }

    crm_periph_clock_enable(CRM_TMR3_PERIPH_CLOCK, TRUE);
    crm_periph_reset(CRM_TMR3_PERIPH_RESET, TRUE);
    crm_periph_reset(CRM_TMR3_PERIPH_RESET, FALSE);
    tmr_base_init(TMR3, period - 1, psc);                      /* this fires one overflow: before the ADC listens */
    tmr_cnt_dir_set(TMR3, TMR_COUNT_UP);
    tmr_primary_mode_select(TMR3, TMR_PRIMARY_SEL_OVERFLOW);

    adc_ordinary_channel_set(ADC1, ADC_CHANNEL_5, 1, ADC_SAMPLETIME_92_5);
    adc_occe_each_conversion_enable(ADC1, TRUE);               /* arms the overflow flag */
    adc_ordinary_conversion_trigger_set(ADC1, ADC_ORDINARY_TRIG_TMR3TRGOUT, ADC_ORDINARY_TRIG_EDGE_RISING);
    (void)ADC1->odt;
    ADC1->sts = ~(uint32_t)(ADC_OCCE_FLAG | ADC_OCCO_FLAG | ADC_OCCS_FLAG);

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;            /* cycle counter, to count what we missed */
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    /* ---- sample ---- */
    uint32_t limit = (uint32_t)(((uint64_t)(samples + CAP_SKIP) * 1000u) / rate_hz) + 100;
    uint32_t t0 = board_ticks, c_first = 0, c_last = 0, overflow = 0, late = 0;
    int n = -CAP_SKIP;
    tmr_counter_enable(TMR3, TRUE);
    while (streaming || n < samples) {
        uint32_t st;
        while (!((st = ADC1->sts) & (ADC_OCCE_FLAG | ADC_OCCO_FLAG)))
            if (!streaming && board_ticks - t0 > limit) goto done;   /* no conversions: give back what we have */
        uint32_t waited = TMR3->cval;
        uint32_t now = DWT->CYCCNT;
        if (st & ADC_OCCO_FLAG) {                              /* a result was overwritten; clearing lets it go on */
            ADC1->sts = ~(uint32_t)ADC_OCCO_FLAG;
            overflow++;
            if (!(st & ADC_OCCE_FLAG)) continue;
        }
        ADC1->sts = ~(uint32_t)ADC_OCCE_FLAG;
        uint16_t v = (uint16_t)(ADC1->odt & 0x0FFF);
        if (streaming) {
            if (n < 0) { n++; continue; }
            int d = ((int)v - 2048) / 4;
            stream_byte((uint8_t)(int8_t)(d > 127 ? 127 : d < -127 ? -127 : d));
            if ((++stream_count & 255) == 0) {
                uint8_t stop;
                stream_byte(0x80);
                stream_byte((uint8_t)(stream_count >> 8));
                if (hal_uart_read(&stop, 1) > 0) goto done;    /* any byte from the Mac ends the stream */
            }
            continue;
        }
        if (dac_test == 2) {                                   /* 1 kHz square wave around the level */
            uint32_t half = rate_hz / 2000u ? rate_hz / 2000u : 1;
            int d = dac_level + ((((uint32_t)(n + CAP_SKIP) / half) & 1) ? dac_amp : -dac_amp);
            dac_2_data_set(DAC2_12BIT_RIGHT, (uint16_t)(d < 0 ? 0 : d > 4095 ? 4095 : d));
        }
        if (n >= 0) {
            buf[n] = v;
            if (n == 0) c_first = now;
            c_last = now;
            if (waited > late) late = waited;
        }
        n++;
    }
done:
    tmr_counter_enable(TMR3, FALSE);
    if (n < 0) n = 0;

    /* ---- give back ---- */
    crm_periph_reset(CRM_TMR3_PERIPH_RESET, TRUE);
    crm_periph_reset(CRM_TMR3_PERIPH_RESET, FALSE);
    if (!tmr3_clock) crm_periph_clock_enable(CRM_TMR3_PERIPH_CLOCK, FALSE);
    ADC1->ctrl2 = adc_ctrl2;                                   /* software trigger again, read while idle */
    ADC1->ctrl1 = adc_ctrl1;
    ADC1->spt2 = adc_spt2;
    ADC1->osq3 = adc_osq3;
    (void)ADC1->odt;
    ADC1->sts = ~(uint32_t)(ADC_OCCE_FLAG | ADC_OCCO_FLAG | ADC_OCCS_FLAG);
    GPIOA->pull  = (GPIOA->pull  & ~(3u << 10)) | (pa_pull  & (3u << 10));
    GPIOA->omode = (GPIOA->omode & ~(1u << 5))  | (pa_omode & (1u << 5));
    GPIOA->odrvr = (GPIOA->odrvr & ~(3u << 10)) | (pa_odrvr & (3u << 10));
    GPIOA->cfgr  = (GPIOA->cfgr  & ~(3u << 10)) | (pa_cfgr  & (3u << 10));
    if (dac_test) {
        if (dac_speaker) speaker_request(SPK_CLIPS, 0);
        dac_enable(DAC2_SELECT, FALSE);
        dac_output_buffer_enable(DAC2_SELECT, TRUE);           /* as the sound-clip code expects it */
        if (!dac_clock) crm_periph_clock_enable(CRM_DAC_PERIPH_CLOCK, FALSE);
    }
    if (dac2_on) dac_enable(DAC2_SELECT, TRUE);

    cap_info.clk = clk;
    cap_info.div = div;
    cap_info.overflow = overflow;
    cap_info.latency = (uint32_t)((uint64_t)late * (psc + 1) * 10000000u / clk);
    if (n < 2 || c_last == c_first) cap_info.lost = n < 2 ? 0 : -1;
    else cap_info.lost = (int32_t)((c_last - c_first + div / 2) / div) - (n - 1);
    return n;
}

/* The flat receive path, for the length of one capture. */
/* Experiment ("capgain <hex>"): the receiver's audio output level (register 0x48) while a flat capture
 * or stream runs. The speaker hears the same pin we sample, so the question is how quiet the receiver
 * can be made there before the decoder stops working. 0 = leave the register alone. */
static uint16_t gain_test, gain_saved;

static void reg_apply(void), reg_restore(void);               /* "p25reg", further down */
static uint16_t p25_gain13(void)                              /* front-end gain for a P25 signal on the tuned frequency */
{
    uint32_t f10 = radio_hw_freq10();
    return f10 >= 76000000u && f10 < 84000000u ? 0x03FF : 0x03BE;
}

static void flat_apply(uint16_t *r2b, uint16_t *r47)
{
    if (gain_test) { gain_saved = bk1_read(0x48); bk1_write(0x48, gain_test); }
    *r2b = bk1_read(0x2B);
    *r47 = bk1_read(0x47);
    bk1_write(0x2B, (uint16_t)(*r2b | 0x0700));                /* RX high-pass, low-pass, de-emphasis off */
    bk1_write(0x47, (uint16_t)((*r47 & ~0x0F00u) | (uint16_t)(flat_af << 8)));
    bk1_write(0x13, p25_gain13());                             /* a capture or stream sees what the P25 monitor sees */
    reg_apply();
    delay_ms(50);                                              /* let the level settle without the high-pass */
}

static void flat_restore(uint16_t r2b, uint16_t r47)
{
    reg_restore();
    bk1_write(0x13, 0x03BE);
    bk1_write(0x2B, r2b);
    bk1_write(0x47, r47);
    if (gain_test) bk1_write(0x48, gain_saved);
}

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

typedef struct { unsigned min, max, mean, rms, clipped, crossings; uint32_t ck; } cap_stats_t;

static void cap_stats(const uint16_t *s, int n, cap_stats_t *o)
{
    uint64_t sum = 0, sq = 0;
    memset(o, 0, sizeof *o);
    o->min = 4095;
    for (int i = 0; i < n; i++) {
        unsigned v = s[i];
        if (v < o->min) o->min = v;
        if (v > o->max) o->max = v;
        if (v <= 8 || v >= 4087) o->clipped++;
        sum += v;
        sq += (uint64_t)v * v;
        o->ck = o->ck * 31u + v;                               /* order-sensitive; p25scope.py repeats it */
    }
    if (!n) { o->min = 0; return; }
    o->mean = (unsigned)(sum / (unsigned)n);
    uint64_t var = sq / (unsigned)n - (uint64_t)o->mean * o->mean;   /* about the truncated mean: good to a count */
    o->rms = isqrt64(var);
    for (int i = 1; i < n; i++) if ((s[i - 1] >= o->mean) != (s[i] >= o->mean)) o->crossings++;
}

/* "cap 8192 48000" -> samples and rate, with defaults; false and a reply if out of range */
static bool cap_args(const char *arg, int *samples, uint32_t *rate, int def_samples, uint32_t def_rate)
{
    char *end;
    *samples = def_samples;
    *rate = def_rate;
    while (*arg == ' ') arg++;
    if (*arg) {
        *samples = (int)strtoul(arg, &end, 10);
        while (*end == ' ') end++;
        if (*end) *rate = strtoul(end, 0, 10);
    }
    if (*samples < 16 || *samples > CAP_MAX || *rate < CAP_RATE_MIN || *rate > CAP_RATE_MAX
        || (uint32_t)*samples / *rate >= 30) {
        console_printf("err samples 16-%d rate %u-%u\r\n", CAP_MAX, CAP_RATE_MIN, CAP_RATE_MAX);
        return false;
    }
    return true;
}

static int cap_run(int samples, uint32_t rate, cap_stats_t *st, uint16_t *r2b, uint16_t *r47)
{
    *r2b = *r47 = 0;
    if (flat_armed) flat_apply(r2b, r47);
    int n = hal_capture(cap_buf, samples, rate);
    if (flat_armed) flat_restore(*r2b, *r47);
    cap_stats(cap_buf, n, st);
    return n;
}

/* Console (these block for the length of the capture and of the dump: a deliberate measurement):
 *   cap [samples] [rate]       capture and dump. A header row, then rows of 48 samples, two characters
 *                              each (the 12-bit code as two base-64 digits, high six bits first):
 *                                =cap n=8192 rate=48000 clk=96000000 div=2000 min= max= mean= rms=
 *                                     clip= ck=<hex> lost= ovr= lat= flat=<0|af mode> r2b= r47=
 *                                =<96 characters> ...
 *                                ok cap 8192
 *                              8192 samples are 17 KB: about 1.5 s at 115200 baud.
 *   capstat [samples] [rate]   the header figures only, plus zero crossings and the tone they imply
 *   capflat [on [af]|off]      arm or disarm the flat receive path; alone, show it and the registers */
/* stream [rate] [baud]: live receive audio to the Mac (tools/p25live.py). Blocks everything else until
 * the Mac sends a byte. The reply line goes out at the normal speed, then the port changes speed. */
static void stream_run(uint32_t rate, uint32_t baud)
{
    uint16_t r2b = 0, r47 = 0;
    console_printf("ok stream rate=%lu baud=%lu clk=%lu\r\n", (unsigned long)rate, (unsigned long)baud,
                   (unsigned long)system_core_clock);
    delay_ms(40);                                              /* let the reply leave at the old speed */
    usart_enable(USART6, FALSE);
    usart_init(USART6, baud, USART_DATA_8BITS, USART_STOP_1_BIT);
    usart_enable(USART6, TRUE);
    delay_ms(60);                                              /* and the Mac change its own */
    uint8_t junk;
    while (hal_uart_read(&junk, 1) > 0) { }
    if (flat_armed) flat_apply(&r2b, &r47);
    delay_ms(50);
    streaming = true;
    stream_count = 0;
    cap_core(0, 0, rate);
    streaming = false;
    if (flat_armed) flat_restore(r2b, r47);
    while (usart_flag_get(USART6, USART_TDC_FLAG) == RESET) { }
    delay_ms(20);
    usart_enable(USART6, FALSE);
    usart_init(USART6, 115200, USART_DATA_8BITS, USART_STOP_1_BIT);
    usart_enable(USART6, TRUE);
    delay_ms(80);
    while (hal_uart_read(&junk, 1) > 0) { }
    console_printf("ok stream end samples=%lu ovr=%lu\r\n", (unsigned long)stream_count, (unsigned long)cap_info.overflow);
}

/* ---------------- P25 monitor: the same sampler, running in the background ----------------
 * The decoder in core/p25cc.c wants every sample of the control channel for as long as its screen is
 * open, and the main loop has to keep running: the keys, the display, the console. So here the loop
 * of cap_core() is replaced by an interrupt. TMR3 still starts every conversion in hardware (the
 * sampling instants do not depend on the processor), the ADC's end-of-conversion interrupt takes the
 * result into a ring buffer, and the main loop empties the ring with hal_p25_read() when it comes by.
 *
 *   Ring: cap_buf, the 12 KB above the stack that "cap" uses (the two cannot run at once; "cap",
 *     "capstat" and "stream" are refused while the monitor is on). 4096 samples = 213 ms at 19200 Hz:
 *     the main loop may stay away that long (a full-screen redraw is the longest thing it does) before
 *     samples are dropped, which hal_p25_read() reports so the decoder abandons the frame it was in.
 *   Interrupt: about 70 cycles, 19200 times a second: 1.4 % of the processor. It must be served before
 *     the next conversion ends (52 us): the other interrupts (tick, serial ports, the sound-clip timer)
 *     are a few microseconds each and nothing in the firmware masks interrupts. A result that is
 *     overwritten all the same sets the ADC's overflow flag, counted in "p25hw" (ovr).
 *   The ADC has other customers: board.c reads the side-key ladder (PC2, channel 12) every 5 ms and
 *     the battery (PA7, channel 7) every 2 s with software-triggered conversions, which would both
 *     wait on a flag the interrupt has already cleared and leave the wrong channel selected. While the
 *     monitor runs those readings are made here instead: every 128th sample, right after the audio
 *     conversion (so 45 us before the next one is due), the interrupt selects the other channel,
 *     starts one conversion by software, waits the 2.5 us it takes and selects the audio channel again;
 *     board.c's adc_read() asks capture_adc() first. If the software start does not work with the
 *     timer trigger armed (not tried on a radio yet), the wait times out, the reading stays "none" and
 *     the side keys and the top button are dead while the monitor runs: the keypad is not affected.
 *   Sound clips (key tones) are played by DAC2 on this same pin. A clip that plays while the monitor
 *     runs drives the line, and the decoder loses the frames under it; nothing else happens. DAC2 is
 *     not touched here: board.c switches it on and off around each clip. (Voice mode, below, is the
 *     exception: there the clips are mixed into what this file plays.)
 *   Receiver: flat audio as for a capture (flat_set), put back by hal_p25_stop(). The squelch code
 *     rewrites register 0x47 on every tune, so hal_p25_start() is called again after one, and the
 *     register is checked once a second in case something else rewrote it.
 * Registers written: ADC1 ctrl1 / ctrl2 / spt2 / osq3 / sts, TMR3, GPIOA pin 5 mode, the TMR3 clock
 * enable, BK4819 0x2B / 0x47 (and 0x48 under "capgain") - as cap_core() and flat_apply() - plus the
 * interrupt controller's enable bit for ADC1. */
#define P25_RING 4096u
#define P25_AUX_EVERY 128u                  /* samples between side-key readings: 6.7 ms */
uint32_t p25_aux_mask = P25_AUX_EVERY - 1;  /* experiment ("p25 voicecfg aux <n>"): read them every n samples instead */
#define P25_AUX_NONE 0xFFFFu

static struct {
    bool     running;
    uint16_t r2b, r47;                      /* receiver registers to put back */
    uint32_t adc_ctrl1, adc_ctrl2, adc_spt2, adc_osq3, pa_cfgr, pa_pull, pa_omode, pa_odrvr, tmr3_clock;
    uint32_t period;                        /* TMR3 counts per sample */
    volatile uint16_t head;                 /* next slot the interrupt writes */
    uint16_t tail;                          /* next slot the main loop reads */
    volatile uint8_t dropped;               /* the ring was full: samples lost since the last read */
    uint8_t  skip;                          /* first conversions, thrown away while the input settles */
    volatile uint16_t aux_side, aux_batt;   /* the other customers' channels, or P25_AUX_NONE */
    uint32_t count, overflow, drops, aux_timeouts, checked;
} p25;

static bool p25_busy(void) { return p25.running; }

/* "p25reg": receiver registers to set differently while the P25 monitor runs, to measure other settings on
 * live traffic (the chip vendor's own digital-mode values, for one: AFC off, another filter). Receive side
 * only: the list below has no register that keys or shapes the transmitter. Each is written after every
 * retune (the tune code rewrites 0x43 and 0x47) and put back to what it held when the monitor stops or on
 * "p25reg off"; 0x2B and 0x47 are then put back by flat_restore(), 0x43 by the next tune. */
static const uint8_t reg_ok[] = { 0x13, 0x27, 0x2A, 0x2B, 0x43, 0x47, 0x52, 0x73, 0x7E };   /* 0x13: front-end gain */
static struct { bool on, held; uint16_t val, was; } reg_ov[sizeof reg_ok];

static void reg_apply(void)
{
    for (unsigned i = 0; i < sizeof reg_ok; i++) {
        if (!reg_ov[i].on) continue;
        if (!reg_ov[i].held) { reg_ov[i].was = bk1_read(reg_ok[i]); reg_ov[i].held = true; }
        bk1_write(reg_ok[i], reg_ov[i].val);
    }
}

static void reg_restore(void)
{
    for (unsigned i = 0; i < sizeof reg_ok; i++)
        if (reg_ov[i].held) { bk1_write(reg_ok[i], reg_ov[i].was); reg_ov[i].held = false; }
}

static void flat_set(uint16_t r2b, uint16_t r47)
{
    bk1_write(0x2B, (uint16_t)(r2b | 0x0700));                 /* RX high-pass, low-pass, de-emphasis off */
    bk1_write(0x47, (uint16_t)((r47 & ~0x0F00u) | (uint16_t)(flat_af << 8)));
    /* Front-end gain at its maximum for P25. The stock firmware (and so our voice receiver) rests at
     * 0x03BE, which its own gain table rates 7 dB below 0x03FF. Measured 2026-11-25, verified control
     * messages in 10 s: 769.21875 MHz (through the 840 MHz+ input filter) 0 and 0 at 0x03BE, 278 and 285
     * at 0x03FF; 859.7125 MHz 129-138 against 142-179; the strong home site 851.3875 MHz 211 and 173
     * against 183 and 168 in 8 s. So only where it is needed, below 840 MHz: the 800 MHz band stays as it
     * has been tested all along. hal_p25_stop() puts 0x03BE back. */
    bk1_write(0x13, p25_gain13());
    reg_apply();
}

/* One software-started conversion of another channel, between two audio conversions. */
static uint16_t p25_aux(uint32_t channel)
{
    uint16_t v = P25_AUX_NONE;
    ADC1->osq3 = (ADC1->osq3 & ~0x1Fu) | channel;
    ADC1->ctrl2_bit.ocswtrg = 1;
    for (int i = 0; i < 400; i++)                              /* 2.5 us of conversion; give up after about 20 */
        if (ADC1->sts & ADC_OCCE_FLAG) { v = (uint16_t)(ADC1->odt & 0x0FFF); break; }
    if (v == P25_AUX_NONE) p25.aux_timeouts++;
    ADC1->sts = ~(uint32_t)ADC_OCCE_FLAG;
    ADC1->osq3 = (ADC1->osq3 & ~0x1Fu) | ADC_CHANNEL_5;
    return v;
}

/* ---------------- voice mode: speaking on the wire we are listening to ----------------
 * hal_p25_voice(true) turns the running sampler into a player as well. The decoded call (8 kHz samples
 * queued with hal_p25_pcm_write) goes to DAC2, which sits on the very pin the ADC samples; the speaker
 * amplifier is switched on; the receiver is turned down (register 0x48) so that its raw signal is only a
 * faint noise in the speaker; and an echo canceller (core/echo.c) takes our own sound out of the samples
 * before the decoder gets them. What was measured on the radio before this was written:
 *   - DAC2 with its output buffer on swamps the wire (nothing decodes). With the buffer off the
 *     receiver's signal survives at about 60 % and a DAC step of 400 codes reads back as 312.
 *   - the decoder still works with the receiver 24 to 34 dB down (0xB3A1, 0xB02F, 0xB3A0), not below.
 *
 * One DAC code per ADC sample, from the same interrupt. The canceller needs the way from a code written
 *   to a code read to be one fixed filter. So the 8 kHz speech is brought to the sampler's 19200 Hz
 *   (core/pcmup.c) and the interrupt that takes sample n writes, first thing, the code it prepared while
 *   taking sample n - 1; then it cancels, stores, and prepares the next code. The conversion of sample n
 *   started on the timer edge, 4.4 us before the interrupt, so a code is on the wire for 47 us before the
 *   first sample that sees it. What still varies is when in the sample period the write happens: by the
 *   time the processor takes to enter the interrupt (12 to 30 cycles), and by any other interrupt that was
 *   being served (a few microseconds; none of them lasts 47). If the wire has not settled by then, that
 *   variation is noise the canceller cannot remove. "p25 voicecfg sync 1" removes it: DAC2 then takes
 *   each code from its holding register on the TMR3 edge itself (the DAC's trigger input 1), the edge
 *   that starts the conversion, so every code changes at the same instant of the period, one sample
 *   later. NOT TRIED ON A RADIO, either way.
 *   Running dry plays silence (mid-scale) and counts (pcmup.c). Level: code = sample * vol / 4096, held
 *   within +-limit of mid-scale.
 * Where the canceller runs: in the interrupt, on each sample as it is taken. The alternative (pairs of
 *   ADC and DAC codes in the ring, cancelled in the main loop) costs the same processor time in total and
 *   needs 16 KB for the same 213 ms of ring, which the 12 KB above the stack does not have; it would also
 *   pile the work up behind every slow screen redraw, when the main loop is already late. In the
 *   interrupt the cost is even, the code that was written is at hand without any bookkeeping, and the
 *   ring keeps holding finished samples in the same 8 KB. The price is a longer interrupt. Counted from
 *   the compiled code with 16 taps: the canceller 210 cycles, or 500 on the samples it also learns from
 *   (echo.c: every sample at the start of a call, every second block of 1024 after that), the
 *   interpolator 70, the rest of the handler 110: 390 to 680 cycles, about 540 on average, which is 5.6 us
 *   of the 52 us (5000 cycle) sample period at 96 MHz and 11 % of the processor; with 8 taps about 400,
 *   8 %. Waiting for the flash (4 wait states) comes on top of a count like this. The serial ports'
 *   interrupts wait that much longer (a byte at 115200 baud lasts 87 us). What it really takes is
 *   measured with the cycle counter: "p25 echo" and "p25 voicecfg" print the average and the worst
 *   handler time. The solving (echo_solve, about 0.3 ms a time) is done in the main loop, from
 *   hal_p25_read().
 * Sound clips: board.c plays them with TMR6 through this DAC, with the buffer on, and switches the DAC
 *   off afterwards: all three would break voice mode. While it is on, board.c hands each clip sample to
 *   capture_voice_clip() instead, and it is added to the speech here (held from one 8 kHz clip sample to
 *   the next, which is rough but they are beeps). So key tones are still heard during a call, and the
 *   canceller takes them out of the samples like everything else we play.
 * Memory: the ring stays cap_buf[0 .. 4095]. cap_buf[4096 ..] (4 KB, unused while the monitor runs) holds
 *   the record for "p25 dump" (1.5 KB) and lends the rest to the "p25 echo" experiment for its voice
 *   decoder. Ordinary RAM: the 8 kHz queue 1 KB, the canceller 1 KB.
 * Registers written in addition: DAC2's enable, buffer, trigger and data; PF8 (the amplifier, through
 *   speaker_request); BK4819 0x48. */
/* Defaults from the radio (2026-11-24): with the receiver chopped onto the wire 96 cycles before each sample
 * and left at its normal level, the control channel still gave 23-27 verified messages a second while speech
 * played (30 without), and the speaker hears the receiver for about a tenth of the time. */
voice_cfg_t voice_cfg = { .level48 = 0, .vol = 448, .limit = 2000, .hold_ms = 60, .cancel = 1, .sync = 0,
                          .chop = 96, .chop_st = 3, .deaf = 1, .buf = 1 };
static bool deafened;

/* Chopping. The speaker amplifier hears the receiver whatever the DAC does on PA5 (measured: the buzz is as
 * loud with the DAC driving hard), but PC4 high takes the receiver off the wire altogether: the speaker is
 * then silent and still plays the DAC (both heard on the radio). So in voice mode the receiver is connected
 * only for the few microseconds in which the ADC samples it: TMR3's channel 1 compare, a little before the
 * overflow that starts the conversion, puts PC4 low; the ADC interrupt puts it high again. The speaker hears
 * the receiver for that fraction of the time only, the decoder sees it whole. */
#define CHOP_PORT GPIOC
#define CHOP_PIN  GPIO_PINS_4
static bool chopping;

void TMR3_GLOBAL_IRQHandler(void)
{
    TMR3->ists = ~(uint32_t)TMR_C1_FLAG;
    if (chopping) CHOP_PORT->clr = CHOP_PIN;                   /* receiver onto the wire */
}

static void chop_set(bool on)
{
    if (on && voice_cfg.deaf) {                                /* the receiver off the wire for the whole session */
        pin_cfg(CHOP_PORT, CHOP_PIN, GPIO_MODE_OUTPUT, GPIO_PULL_NONE);
        CHOP_PORT->scr = CHOP_PIN;
        deafened = true;
        return;
    }
    if (!on && deafened) {
        deafened = false;
        CHOP_PORT->clr = CHOP_PIN;                             /* the stock audio path */
        return;
    }
    if (on && voice_cfg.chop && voice_cfg.chop < p25.period / 2) {
        pin_cfg(CHOP_PORT, CHOP_PIN, GPIO_MODE_OUTPUT, GPIO_PULL_NONE);
        adc_ordinary_channel_set(ADC1, ADC_CHANNEL_5, 1, (adc_sampletime_select_type)(voice_cfg.chop_st > 5 ? 5 : voice_cfg.chop_st));
        tmr_channel_value_set(TMR3, TMR_SELECT_CHANNEL_1, p25.period - voice_cfg.chop);
        TMR3->ists = ~(uint32_t)TMR_C1_FLAG;
        chopping = true;
        CHOP_PORT->scr = CHOP_PIN;                             /* off the wire until the first window */
        NVIC_SetPriority(ADC1_IRQn, 1);                        /* the switch must not wait behind the sample handler */
        NVIC_SetPriority(TMR3_GLOBAL_IRQn, 0);
        tmr_interrupt_enable(TMR3, TMR_C1_INT, TRUE);
        NVIC_EnableIRQ(TMR3_GLOBAL_IRQn);
        return;
    }
    if (!chopping) return;
    tmr_interrupt_enable(TMR3, TMR_C1_INT, FALSE);
    NVIC_DisableIRQ(TMR3_GLOBAL_IRQn);
    chopping = false;
    NVIC_SetPriority(ADC1_IRQn, 0);
    CHOP_PORT->clr = CHOP_PIN;                                 /* the stock audio path */
    adc_ordinary_channel_set(ADC1, ADC_CHANNEL_5, 1, ADC_SAMPLETIME_92_5);
}
echo_t voice_echo;
static pcmup_t voice_up;

enum { DUMP_IDLE, DUMP_ARMED, DUMP_RUN, DUMP_DONE };
static struct {
    volatile bool on;
    uint16_t r48;                           /* the receiver's level to put back */
    int16_t  next;                          /* the code, less mid-scale, that the next interrupt writes */
    volatile int16_t clip;                  /* a sound clip's current sample, in codes (board.c) */
    uint16_t limit, vol;
    uint8_t  cancel;
    uint32_t samples, isr_max, isr_aux_max, clipped;
    uint64_t isr_sum;
    volatile uint8_t dump_state;
    uint16_t dump_n, dump_want, dump_every, dump_phase, dump_trigger;
} vo;
#define voice_dump ((voice_triple_t *)(void *)&cap_buf[P25_RING])
_Static_assert(sizeof(voice_triple_t) * VOICE_DUMP_MAX <= (CAP_MAX - P25_RING) * sizeof(uint16_t), "dump record does not fit");

/* The voice part of one sample: write the prepared code, cancel, prepare the next. Returns the code to store. */
__attribute__((always_inline)) static inline uint16_t voice_sample(uint16_t v)
{
    int code = vo.next;
    DAC->d2dth12r = (uint32_t)(2048 + code);
    int out = echo_step(&voice_echo, (int)v - 2048, code);
    if (vo.dump_state >= DUMP_ARMED && vo.dump_state <= DUMP_RUN) {
        if (vo.dump_state == DUMP_ARMED && (code >= (int)vo.dump_trigger || -code >= (int)vo.dump_trigger)) vo.dump_state = DUMP_RUN;
        if (vo.dump_state == DUMP_RUN && ++vo.dump_phase >= vo.dump_every) {
            voice_triple_t *t = &voice_dump[vo.dump_n];
            vo.dump_phase = 0;
            t->dac = (uint16_t)(2048 + code);
            t->adc = v;
            t->out = (int16_t)out;
            if (++vo.dump_n >= vo.dump_want) vo.dump_state = DUMP_DONE;
        }
    }
    if (vo.cancel) {
        out += 2048;
        v = (uint16_t)(out < 0 ? 0 : out > 4095 ? 4095 : out);
    }
    int y = vo.clip;
    if (!voice_echo.hold) y += (pcmup_next(&voice_up) * (int)vo.vol) >> 12;
    int limit = vo.limit;
    if (y > limit) { y = limit; vo.clipped++; }
    else if (y < -limit) { y = -limit; vo.clipped++; }
    vo.next = (int16_t)y;
    return v;
}

__attribute__((optimize("O2"))) void ADC1_IRQHandler(void)
{
    uint32_t t0 = DWT->CYCCNT;
    uint32_t st = ADC1->sts;
    if (st & ADC_OCCO_FLAG) {                                  /* a result was overwritten before we came */
        ADC1->sts = ~(uint32_t)ADC_OCCO_FLAG;
        p25.overflow++;
    }
    if (!(st & ADC_OCCE_FLAG)) return;
    ADC1->sts = ~(uint32_t)ADC_OCCE_FLAG;
    if (chopping) CHOP_PORT->scr = CHOP_PIN;                   /* sampled: the receiver off the wire again */
    uint16_t v = (uint16_t)(ADC1->odt & 0x0FFF);
    if (p25.skip) { p25.skip--; return; }
    bool voice = vo.on, aux = false;
    if (voice) v = voice_sample(v);
    uint16_t head = p25.head, next = (uint16_t)((head + 1) & (P25_RING - 1));
    if (next == p25.tail) { p25.dropped = 1; p25.drops++; }    /* full: the main loop has been away too long */
    else { cap_buf[head] = v; p25.head = next; }
    uint32_t n = ++p25.count;
    /* the other channels, only with most of the sample period still ahead of us */
    if ((n & p25_aux_mask) == 0 && TMR3->cval < p25.period / 2) {
        p25.aux_side = p25_aux(ADC_CHANNEL_12);
        aux = true;
    } else if ((n & 0x7FFF) == 64 && TMR3->cval < p25.period / 2) {
        p25.aux_batt = p25_aux(ADC_CHANNEL_7);
        aux = true;
    }
    if (voice) {
        uint32_t dt = DWT->CYCCNT - t0;
        vo.samples++;
        if (aux) { if (dt > vo.isr_aux_max) vo.isr_aux_max = dt; }
        else {
            vo.isr_sum += dt;
            if (dt > vo.isr_max) vo.isr_max = dt;
        }
    }
}

/* board.c's adc_read() asks here first: true = the monitor has the converter, *v is its last reading
 * of that channel (0xFFFF, which board.c takes as "no reading", if there is none). */
bool capture_adc(uint32_t channel, uint16_t *v)
{
    if (!p25.running) return false;
    *v = channel == ADC_CHANNEL_12 ? p25.aux_side : channel == ADC_CHANNEL_7 ? p25.aux_batt : P25_AUX_NONE;
    return true;
}

void *capture_ram(size_t *size)
{
    if (p25.running) return 0;
    *size = sizeof cap_buf;
    return cap_buf;
}

bool hal_p25_start(void)
{
    if (p25.running) {                                         /* after a retune: only the receiver needs doing again */
        flat_set(p25.r2b, bk1_read(0x47));
        if (vo.on && voice_cfg.level48) {                      /* ... which has also set its own level again */
            vo.r48 = bk1_read(0x48);
            bk1_write(0x48, voice_cfg.level48);
        }
        return true;
    }
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;            /* the cycle counter: the interrupt times itself */
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    /* ---- receiver ---- */
    p25.r2b = bk1_read(0x2B);
    p25.r47 = bk1_read(0x47);
    if (gain_test) { gain_saved = bk1_read(0x48); bk1_write(0x48, gain_test); }
    flat_set(p25.r2b, p25.r47);

    /* ---- borrow (as cap_core) ---- */
    uint32_t clk = system_core_clock;
    uint32_t period = (clk + HAL_P25_RATE / 2) / HAL_P25_RATE;                 /* 5000 at 96 MHz: fits TMR3's 16 bits */
    p25.adc_ctrl1 = ADC1->ctrl1; p25.adc_ctrl2 = ADC1->ctrl2; p25.adc_spt2 = ADC1->spt2; p25.adc_osq3 = ADC1->osq3;
    p25.pa_cfgr = GPIOA->cfgr; p25.pa_pull = GPIOA->pull; p25.pa_omode = GPIOA->omode; p25.pa_odrvr = GPIOA->odrvr;
    p25.tmr3_clock = CRM->apb1en & (1u << 1);
    pin_cfg(GPIOA, GPIO_PINS_5, GPIO_MODE_ANALOG, GPIO_PULL_NONE);

    crm_periph_clock_enable(CRM_TMR3_PERIPH_CLOCK, TRUE);
    crm_periph_reset(CRM_TMR3_PERIPH_RESET, TRUE);
    crm_periph_reset(CRM_TMR3_PERIPH_RESET, FALSE);
    tmr_base_init(TMR3, period - 1, 0);
    tmr_cnt_dir_set(TMR3, TMR_COUNT_UP);
    tmr_primary_mode_select(TMR3, TMR_PRIMARY_SEL_OVERFLOW);

    adc_ordinary_channel_set(ADC1, ADC_CHANNEL_5, 1, ADC_SAMPLETIME_92_5);
    adc_occe_each_conversion_enable(ADC1, TRUE);               /* arms the overflow flag */
    adc_ordinary_conversion_trigger_set(ADC1, ADC_ORDINARY_TRIG_TMR3TRGOUT, ADC_ORDINARY_TRIG_EDGE_RISING);
    (void)ADC1->odt;
    ADC1->sts = ~(uint32_t)(ADC_OCCE_FLAG | ADC_OCCO_FLAG | ADC_OCCS_FLAG);

    p25.period = period;
    p25.head = p25.tail = 0;
    p25.dropped = 0;
    p25.skip = CAP_SKIP;
    p25.aux_side = p25.aux_batt = P25_AUX_NONE;
    p25.count = p25.overflow = p25.drops = p25.aux_timeouts = p25.checked = 0;
    p25.running = true;
    adc_interrupt_enable(ADC1, ADC_OCCE_INT, TRUE);
    NVIC_EnableIRQ(ADC1_IRQn);
    tmr_counter_enable(TMR3, TRUE);
    return true;
}

void hal_p25_stop(void)
{
    if (!p25.running) return;
    hal_p25_voice(false);
    tmr_counter_enable(TMR3, FALSE);
    NVIC_DisableIRQ(ADC1_IRQn);
    p25.running = false;

    /* ---- give back (as cap_core) ---- */
    crm_periph_reset(CRM_TMR3_PERIPH_RESET, TRUE);
    crm_periph_reset(CRM_TMR3_PERIPH_RESET, FALSE);
    if (!p25.tmr3_clock) crm_periph_clock_enable(CRM_TMR3_PERIPH_CLOCK, FALSE);
    ADC1->ctrl2 = p25.adc_ctrl2;                               /* software trigger again, read while idle */
    ADC1->ctrl1 = p25.adc_ctrl1;                               /* ... and no interrupt */
    ADC1->spt2 = p25.adc_spt2;
    ADC1->osq3 = p25.adc_osq3;
    (void)ADC1->odt;
    ADC1->sts = ~(uint32_t)(ADC_OCCE_FLAG | ADC_OCCO_FLAG | ADC_OCCS_FLAG);
    NVIC_ClearPendingIRQ(ADC1_IRQn);
    GPIOA->pull  = (GPIOA->pull  & ~(3u << 10)) | (p25.pa_pull  & (3u << 10));
    GPIOA->omode = (GPIOA->omode & ~(1u << 5))  | (p25.pa_omode & (1u << 5));
    GPIOA->odrvr = (GPIOA->odrvr & ~(3u << 10)) | (p25.pa_odrvr & (3u << 10));
    GPIOA->cfgr  = (GPIOA->cfgr  & ~(3u << 10)) | (p25.pa_cfgr  & (3u << 10));

    flat_restore(p25.r2b, p25.r47);                            /* also the gain and the "p25reg" registers */
}

int hal_p25_read(int16_t *buf, int max, bool *lost)
{
    if (!p25.running) return 0;
    uint16_t head = p25.head, tail = p25.tail;
    int n = 0;
    for (; n < max && tail != head; n++, tail = (uint16_t)((tail + 1) & (P25_RING - 1)))
        buf[n] = (int16_t)((int)cap_buf[tail] - 2048);
    p25.tail = tail;
    if (p25.dropped) { p25.dropped = 0; *lost = true; }
    if (p25.count - p25.checked >= HAL_P25_RATE) {             /* once a second: is the receiver still set flat? */
        p25.checked = p25.count;
        uint16_t r47 = bk1_read(0x47);
        if ((r47 & 0x0F00u) != (uint16_t)(flat_af << 8)) flat_set(p25.r2b, r47);
        if (vo.on && voice_cfg.level48) {                      /* ... and still turned down? */
            uint16_t r48 = bk1_read(0x48);
            if (r48 != voice_cfg.level48) { vo.r48 = r48; bk1_write(0x48, voice_cfg.level48); }
        }
    }
    if (voice_echo.ready) echo_solve(&voice_echo);             /* a block of samples to learn the echo path from */
    return n;
}

/* ---- voice mode: on, off, the queue ---- */
static bool clip_clock_running(void)        /* board.c's sound-clip timer */
{
    return (CRM->apb1en & (1u << 4)) && TMR6->ctrl1_bit.tmren;
}

bool hal_p25_voice(bool on)
{
    if (on) {
        if (!p25.running) return false;
        if (vo.on) return true;
        if (!voice_echo.taps) echo_init(&voice_echo);          /* the first time (voice_cmd.c may have been before us) */
        if ((SCB->CPACR & (0xFu << 20)) != (0xFu << 20)) {     /* echo_solve() uses the floating-point unit */
            SCB->CPACR |= 0xFu << 20;
            __DSB();
            __ISB();
        }
        pcmup_reset(&voice_up);
        echo_start(&voice_echo, (unsigned)voice_cfg.hold_ms * HAL_P25_RATE / 1000u);
        vo.next = 0;
        vo.clip = 0;
        vo.limit = voice_cfg.limit > 2047 ? 2047 : voice_cfg.limit;
        vo.vol = voice_cfg.vol;
        vo.cancel = voice_cfg.cancel && !voice_cfg.deaf;       /* nothing to protect when nothing is received */
        vo.samples = vo.isr_max = vo.isr_aux_max = vo.clipped = 0;
        vo.isr_sum = 0;
        vo.dump_state = DUMP_IDLE;
        vo.dump_n = 0;
        /* the receiver down, so that it is only a faint noise in the speaker */
        vo.r48 = bk1_read(0x48);
        if (voice_cfg.level48) bk1_write(0x48, voice_cfg.level48);
        /* DAC2 on the pin with its buffer off (the recipe "capdac" measured), resting at mid-scale */
        crm_periph_clock_enable(CRM_DAC_PERIPH_CLOCK, TRUE);
        dac_enable(DAC2_SELECT, FALSE);
        dac_trigger_enable(DAC2_SELECT, FALSE);
        dac_2_data_set(DAC2_12BIT_RIGHT, 2048);
        dac_output_buffer_enable(DAC2_SELECT, voice_cfg.deaf && voice_cfg.buf ? TRUE : FALSE);
        if (voice_cfg.sync) {
            dac_trigger_select(DAC2_SELECT, DAC_TMR3_TRGOUT_EVENT);
            dac_trigger_enable(DAC2_SELECT, TRUE);
        }
        dac_enable(DAC2_SELECT, TRUE);
        chop_set(true);
        speaker_request(SPK_VOICE, 1);
        vo.on = true;                                          /* from the next sample on, the interrupt plays */
        return true;
    }
    if (!vo.on) return true;
    vo.on = false;
    speaker_request(SPK_VOICE, 0);
    chop_set(false);
    /* the DAC as board.c's clip player expects to find it: buffer on, written directly; off unless a clip is
     * playing this very moment (its samples went into our mix until now) */
    dac_enable(DAC2_SELECT, FALSE);
    dac_trigger_enable(DAC2_SELECT, FALSE);
    dac_output_buffer_enable(DAC2_SELECT, TRUE);
    dac_2_data_set(DAC2_12BIT_RIGHT, 2048);
    if (clip_clock_running()) {
        dac_enable(DAC2_SELECT, TRUE);
        speaker_request(SPK_CLIPS, 1);
    }
    if (voice_cfg.level48) bk1_write(0x48, vo.r48);
    return true;
}

int hal_p25_pcm_write(const int16_t *pcm, int n)
{
    return vo.on ? pcmup_write(&voice_up, pcm, n) : 0;
}

int hal_p25_pcm_space(void)
{
    return vo.on ? pcmup_space(&voice_up) : 0;
}

/* board.c, for every sample of a sound clip and when its clock starts or stops (s = 0):
 * true = voice mode has the DAC and the amplifier; the sample has been taken into its mix. */
bool capture_voice_clip(int16_t s)
{
    if (!vo.on) return false;
    vo.clip = (int16_t)(s >> 5);                               /* the size board.c plays clips at */
    return true;
}

bool voice_sampler_running(void) { return p25.running; }

void voice_stat(voice_stat_t *st)
{
    uint32_t plain = vo.samples - vo.samples / P25_AUX_EVERY;
    st->on = vo.on;
    st->samples = vo.samples;
    st->isr_avg = plain ? (uint32_t)(vo.isr_sum / plain) : 0;
    st->isr_max = vo.isr_max;
    st->isr_aux_max = vo.isr_aux_max;
    st->underruns = voice_up.underruns;
    st->played = voice_up.taken;
    st->drops = p25.drops;
    st->overflow = p25.overflow;
    st->clipped = vo.clipped;
}

void voice_meas(voice_meas_t *m)
{
    bool masked = p25.running;
    if (masked) NVIC_DisableIRQ(ADC1_IRQn);                    /* a few dozen cycles: the conversion waits in the ADC */
    m->n_active = voice_echo.n_active;
    m->n_quiet = voice_echo.n_quiet;
    m->in_active = voice_echo.in_active;
    m->out_active = voice_echo.out_active;
    m->out_quiet = voice_echo.out_quiet;
    if (masked) NVIC_EnableIRQ(ADC1_IRQn);
}

void voice_dump_arm(unsigned count, unsigned every, unsigned trigger)
{
    vo.dump_state = DUMP_IDLE;
    vo.dump_n = 0;
    vo.dump_phase = 0;
    vo.dump_want = (uint16_t)(count < 1 ? 1 : count > VOICE_DUMP_MAX ? VOICE_DUMP_MAX : count);
    vo.dump_every = (uint16_t)(every < 1 ? 1 : every);
    vo.dump_trigger = (uint16_t)trigger;
    if (vo.on) vo.dump_state = DUMP_ARMED;
}

int voice_dump_get(const voice_triple_t **rows, unsigned *every, bool *done)
{
    *rows = voice_dump;
    *every = vo.dump_every;
    *done = vo.dump_state == DUMP_DONE;
    return vo.dump_state == DUMP_IDLE ? 0 : vo.dump_n;
}

void *voice_spare(size_t *size)
{
    *size = (CAP_MAX - P25_RING) * sizeof(uint16_t) - sizeof(voice_triple_t) * VOICE_DUMP_MAX;
    return (uint8_t *)&cap_buf[P25_RING] + sizeof(voice_triple_t) * VOICE_DUMP_MAX;
}

bool capture_console(char *line)
{
    if (voice_console(line)) return true;                      /* "p25 echo", "p25 voicecfg", "p25 taps", "p25 dump" */
    if (!strcmp(line, "p25hw")) {                              /* the sampler's own figures, for bring-up */
        console_printf("ok p25hw running=%d samples=%lu fill=%u ovr=%lu drops=%lu side=%04x batt=%04x auxfail=%lu now 2b=%04x 47=%04x\r\n",
                       p25.running, (unsigned long)p25.count, (unsigned)((p25.head - p25.tail) & (P25_RING - 1)),
                       (unsigned long)p25.overflow, (unsigned long)p25.drops, p25.aux_side, p25.aux_batt,
                       (unsigned long)p25.aux_timeouts, bk1_read(0x2B), bk1_read(0x47));
        return true;
    }
    if (!strcmp(line, "p25reg") || !strncmp(line, "p25reg ", 7)) {
        /* p25reg | p25reg off | p25reg <reg hex> <value hex> | p25reg <reg hex> off */
        const char *arg = line[6] ? line + 7 : "";
        if (!strcmp(arg, "off")) {
            reg_restore();
            memset(reg_ov, 0, sizeof reg_ov);
            if (p25.running) flat_set(p25.r2b, bk1_read(0x47));
        } else if (*arg) {
            char *p;
            unsigned reg = (unsigned)strtoul(arg, &p, 16), i = 0;
            while (i < sizeof reg_ok && reg_ok[i] != reg) i++;
            if (i == sizeof reg_ok) { console_printf("err p25reg: not a receive register on the list\r\n"); return true; }
            while (*p == ' ') p++;
            if (!strcmp(p, "off")) {
                if (reg_ov[i].held) { bk1_write(reg_ok[i], reg_ov[i].was); reg_ov[i].held = false; }
                reg_ov[i].on = false;
                if (p25.running) flat_set(p25.r2b, bk1_read(0x47));
            } else if (*p) {
                reg_ov[i].val = (uint16_t)strtoul(p, 0, 16);
                reg_ov[i].on = true;
                if (p25.running) reg_apply();
            }
        }
        console_printf("ok p25reg");
        for (unsigned i = 0; i < sizeof reg_ok; i++) {
            console_printf(" %02x=%04x", reg_ok[i], bk1_read(reg_ok[i]));
            if (reg_ov[i].on) console_printf("*");
        }
        console_printf("\r\n");
        return true;
    }
    /* every other command here borrows the sampler or changes what hal_p25_stop() will put back */
    if (p25.running && (!strncmp(line, "cap", 3) || !strncmp(line, "stream", 6))) {
        console_printf("err the P25 monitor has the sampler (p25 off)\r\n");
        return true;
    }
    if (!strcmp(line, "capgain") || !strncmp(line, "capgain ", 8)) {
        if (line[7]) gain_test = (uint16_t)strtoul(line + 8, 0, 16);
        console_printf("ok capgain test=%04x now 48=%04x\r\n", gain_test, bk1_read(0x48));
        return true;
    }
    if (!strcmp(line, "capdac") || !strncmp(line, "capdac ", 7)) {
        /* capdac off | capdac <level 0-4095> <buffer 0|1> [square-wave size] [speaker 0|1] */
        if (!strcmp(line, "capdac off")) dac_test = 0;
        else if (line[6]) {
            char *p;
            dac_level = (int)strtol(line + 7, &p, 10);
            dac_buffer = (int)strtol(p, &p, 10);
            dac_amp = (int)strtol(p, &p, 10);
            dac_speaker = (int)strtol(p, &p, 10);
            dac_test = dac_amp ? 2 : 1;
        }
        console_printf("ok capdac mode=%d level=%d buffer=%d amp=%d speaker=%d\r\n", dac_test, dac_level, dac_buffer, dac_amp, dac_speaker);
        return true;
    }
    if (!strcmp(line, "stream") || !strncmp(line, "stream ", 7)) {
        uint32_t rate = 19200, baud = 460800;
        if (line[6]) {
            char *p;
            uint32_t v = strtoul(line + 7, &p, 10);
            if (v) rate = v;
            v = strtoul(p, 0, 10);
            if (v) baud = v;
        }
        if (rate < 4800 || rate > 48000 || baud < rate * 24) { console_printf("err stream <rate 4800-48000> <baud at least 24 x rate>\r\n"); return true; }
        stream_run(rate, baud);
        return true;
    }
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    cap_stats_t st;
    uint16_t r2b, r47;
    int samples;
    uint32_t rate;

    if (!strcmp(line, "capflat") || !strncmp(line, "capflat ", 8)) {
        const char *arg = line + 7;
        while (*arg == ' ') arg++;
        if (!strncmp(arg, "on", 2) && (!arg[2] || arg[2] == ' ')) {
            unsigned af = arg[2] ? (unsigned)strtoul(arg + 3, 0, 10) : 1;
            if (af < 1 || af > 15) { console_printf("err af 1-15 (1 FM, 4 baseband, 9 bypass)\r\n"); return true; }
            flat_af = (uint8_t)af;
            flat_armed = true;
        } else if (!strcmp(arg, "off")) {
            flat_armed = false;
        } else if (*arg) {
            console_printf("err capflat [on [af]|off]\r\n");
            return true;
        }
        console_printf("ok capflat armed=%d af=%u now 2b=%04x 47=%04x 43=%04x 48=%04x\r\n",
                       flat_armed, flat_af, bk1_read(0x2B), bk1_read(0x47), bk1_read(0x43), bk1_read(0x48));
        return true;
    }
    if (!strcmp(line, "capstat") || !strncmp(line, "capstat ", 8)) {
        if (!cap_args(line + 7, &samples, &rate, 2048, 8000)) return true;
        int n = cap_run(samples, rate, &st, &r2b, &r47);
        if (!n) { console_printf("err no conversions\r\n"); return true; }
        /* a steady tone crosses its mean twice per cycle */
        uint32_t tone = (uint32_t)((uint64_t)st.crossings * cap_info.clk / cap_info.div / (2u * (unsigned)n));
        console_printf("ok capstat n=%d rate=%lu clk=%lu div=%lu min=%u max=%u mean=%u rms=%u clip=%u cross=%u tone=%lu "
                       "lost=%ld ovr=%lu lat=%lu flat=%u r2b=%04x r47=%04x\r\n",
                       n, (unsigned long)rate, (unsigned long)cap_info.clk, (unsigned long)cap_info.div,
                       st.min, st.max, st.mean, st.rms, st.clipped, st.crossings, (unsigned long)tone,
                       (long)cap_info.lost, (unsigned long)cap_info.overflow, (unsigned long)cap_info.latency,
                       flat_armed ? flat_af : 0u, r2b, r47);
        return true;
    }
    if (!strcmp(line, "cap") || !strncmp(line, "cap ", 4)) {
        if (!cap_args(line + 3, &samples, &rate, CAP_MAX, 48000)) return true;
        int n = cap_run(samples, rate, &st, &r2b, &r47);
        if (!n) { console_printf("err no conversions\r\n"); return true; }
        console_printf("=cap n=%d rate=%lu clk=%lu div=%lu min=%u max=%u mean=%u rms=%u clip=%u ck=%08lx "
                       "lost=%ld ovr=%lu lat=%lu flat=%u r2b=%04x r47=%04x\r\n",
                       n, (unsigned long)rate, (unsigned long)cap_info.clk, (unsigned long)cap_info.div,
                       st.min, st.max, st.mean, st.rms, st.clipped, (unsigned long)st.ck,
                       (long)cap_info.lost, (unsigned long)cap_info.overflow, (unsigned long)cap_info.latency,
                       flat_armed ? flat_af : 0u, r2b, r47);
        char row[104];
        for (int i = 0; i < n; ) {
            int k = 0;
            row[k++] = '=';
            for (int j = 0; j < 48 && i < n; j++, i++) {
                row[k++] = b64[cap_buf[i] >> 6 & 63];
                row[k++] = b64[cap_buf[i] & 63];
            }
            row[k++] = '\r'; row[k++] = '\n';
            hal_uart_write(row, k);
        }
        console_printf("ok cap %d\r\n", n);
        return true;
    }
    return false;
}
