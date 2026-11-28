/* SPDX-License-Identifier: GPL-3.0-only */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* SPDX-FileCopyrightText: iradio_uv98_open_firmware contributors (github.com/macguyversmusic/iradio_uv98_open_firmware) */
/* Receiver: BK4819 #1 (the chip on the antenna). BK4819 #2 is reset and put to sleep.
 *
 * Register values and the calibration layout follow macguyversmusic/iradio_uv98_open_firmware
 * (GPL-3.0), which took them from the stock firmware; this file is GPL-3.0.
 *
 * RECEIVE ONLY: register 0x30 only ever gets the receive value 0xBFF1 (or 0 / 0x0200), the
 * amplifier bits 2 and 3 of register 0x33 are always written as 0, and PA power (0x36) is zeroed.
 */
#include <stdlib.h>
#include <string.h>
#include "board.h"
#include "console.h"
#include "hal.h"
#include "si4732.h"
#include "txband.h"

typedef struct {
    gpio_type *cs_port; uint16_t cs;
    gpio_type *ck_port; uint16_t ck;
    gpio_type *da_port; uint16_t da;
} bkbus_t;

static const bkbus_t bk[2] = {
    { GPIOA, GPIO_PINS_8, GPIOF, GPIO_PINS_6, GPIOC, GPIO_PINS_9 },   /* chip 1 */
    { GPIOC, GPIO_PINS_7, GPIOC, GPIO_PINS_8, GPIOC, GPIO_PINS_6 },   /* chip 2 */
};

static void bit_delay(void)
{
    for (volatile int i = 0; i < 20; i++) { }
}

static uint32_t freq10;
uint32_t radio_hw_freq10(void) { return freq10; }

static void bk_byte(const bkbus_t *b, uint8_t v)
{
    for (int i = 0; i < 8; i++) {
        gpio_bits_reset(b->ck_port, b->ck);
        if (v & 0x80) gpio_bits_set(b->da_port, b->da); else gpio_bits_reset(b->da_port, b->da);
        bit_delay();
        gpio_bits_set(b->ck_port, b->ck);
        bit_delay();
        v <<= 1;
    }
}

/* While a transmission is being set up, is on the air or is being taken down, chip 1 belongs to the
 * transmit code alone: any other write (squelch, tone scan, weather alert, experiments) is dropped. */
static volatile bool tx_lock;
static bool tx_own;

static void bk_write(int n, uint8_t reg, uint16_t val)
{
    const bkbus_t *b = &bk[n];
    if (n == 0 && tx_lock && !tx_own) return;
    gpio_bits_reset(b->ck_port, b->ck);
    gpio_bits_reset(b->cs_port, b->cs);
    bk_byte(b, reg & 0x7F);
    bk_byte(b, (uint8_t)(val >> 8));
    bk_byte(b, (uint8_t)val);
    gpio_bits_set(b->cs_port, b->cs);
}

static uint16_t bk_read(int n, uint8_t reg)
{
    const bkbus_t *b = &bk[n];
    gpio_bits_reset(b->ck_port, b->ck);
    gpio_bits_reset(b->cs_port, b->cs);
    bk_byte(b, reg | 0x80);
    bit_delay();
    pin_cfg(b->da_port, b->da, GPIO_MODE_INPUT, GPIO_PULL_NONE);
    gpio_bits_reset(b->ck_port, b->ck);
    uint16_t r = 0;
    for (int i = 0; i < 16; i++) {
        r <<= 1;
        gpio_bits_set(b->ck_port, b->ck);
        if (gpio_input_data_bit_read(b->da_port, b->da) == SET) r |= 1;
        bit_delay();
        gpio_bits_reset(b->ck_port, b->ck);
        bit_delay();
    }
    gpio_bits_set(b->cs_port, b->cs);
    gpio_bits_reset(b->da_port, b->da);
    pin_out(b->da_port, b->da);
    return r;
}
#define wr(reg, val) bk_write(0, reg, val)
#define rd(reg)      bk_read(0, reg)
void     bk1_write(uint8_t reg, uint16_t val) { bk_write(0, reg, val); }
uint16_t bk1_read(uint8_t reg) { return bk_read(0, reg); }

/* ---------------- bands (frequencies in 10 Hz units, as the stock firmware) ---------------- */
typedef struct { uint32_t lo, hi; uint8_t rx_path; } band_t;
static const band_t bands[] = {
    {   1800000,   3200000, 1 }, {   3200000,   4500000, 1 }, {   4500000,   6400000, 2 },
    {   6400000,  13600000, 3 }, {  13600000,  17400000, 3 }, {  17400000,  24000000, 3 },
    {  24000000,  26000000, 3 }, {  26000000,  32000000, 4 }, {  32000000,  40000000, 4 },
    {  40000000,  48000000, 4 }, {  48000000,  56000000, 4 }, {  56000000,  66000000, 4 },
    {  84000000, 130000000, 5 },
    /* Experiment (2026-11-25): 760-840 MHz, which the stock firmware refuses. Open firmwares for this chip
     * tune it down to 760 MHz; whether this board's 840 MHz+ input filter lets enough through is what is
     * being measured (many 700 MHz P25 control channels are at 769-775 MHz). Receive only, no calibration
     * data: the squelch falls back to the measured noise floor. Last in the table: band numbers index the
     * floor tables. */
    {  76000000,  84000000, 5 },
};

/* ---------------- per-radio calibration, read from the SPI flash (never written) ----------------
 * 0x20-byte header at 0x0000 and sixteen 0x70-byte blocks from 0x0020. Per block: +0 frequency
 * correction word; +0x30 / +0x40 squelch noise / RSSI thresholds (wide), +0x50 / +0x60 (narrow),
 * one entry per 5 MHz from the block's base. */
static uint8_t cal_hdr[0x20], cal_blk[16][0x70];
static bool cal_ok;
static const struct { uint32_t lo, hi, base; uint8_t blk; } cal_map[] = {
    {  13600000,  17400000,  13500000,  0 }, {  40000000,  48000000,  40000000,  1 },
    {   1800000,   6400000,   1500000,  2 }, {   6400000,  13600000,   6000000,  3 },
    {  17400000,  24000000,  17000000,  4 }, {  24000000,  32000000,  24000000,  5 },
    {  32000000,  40000000,  32000000,  6 }, {  48000000,  56000000,  48000000,  7 },
    {  56000000,  66000000,  56000000,  8 }, {  84000000,  92000000,  84000000,  9 },
    {  92000000, 100000000,  92000000, 10 }, { 100000000, 108000000, 100000000, 11 },
    { 108000000, 116000000, 108000000, 12 }, { 116000000, 124000000, 116000000, 13 },
    { 124000000, 130000000, 124000000, 13 },
};
#define NCALMAP ((int)(sizeof cal_map / sizeof cal_map[0]))
static const uint16_t af300[7][2] = { { 0x8BD7, 0x3507 }, { 0x8AED, 0x35E1 }, { 0x8A96, 0x3606 }, { 0x8908, 0x3779 },
                                      { 0x8DDE, 0x335A }, { 0x8EB3, 0x32BA }, { 0x8F88, 0x3201 } };
static const uint16_t af3k[5] = { 0xE61C, 0xDF22, 0xD42D, 0xCC35, 0xFA02 };

static uint16_t le16(const uint8_t *b) { return (uint16_t)(b[0] | b[1] << 8); }

static int cal_index(uint32_t f)
{
    if (!cal_ok) return -1;
    for (int i = 0; i < NCALMAP; i++) if (f >= cal_map[i].lo && f <= cal_map[i].hi) return i;
    return -1;
}

static void cal_load(void)
{
    cal_ok = false;
    uint32_t id = flash_id() >> 16;
    if (id == 0x00 || id == 0xFF) return;
    flash_read(0, cal_hdr, sizeof cal_hdr);
    flash_read(0x20, cal_blk, sizeof cal_blk);
    if (cal_hdr[8] > 6 || cal_hdr[9] > 4 || cal_hdr[10] > 6 || cal_hdr[11] > 4) return;
    for (int i = 0; i < NCALMAP; i++) {
        const uint8_t *b = cal_blk[cal_map[i].blk];
        uint16_t w = le16(b), d3 = le16(b + 3), d10 = le16(b + 10);
        if (w < 0x7E00 || w > 0x81FF || (d3 & 0xF000) != 0x3000 || (d10 & 0xF000) != 0x3000) return;
        for (int k = 0; k < 32; k++) if (b[0x10 + k] > 0x3F) return;
    }
    cal_ok = true;
}

/* ---------------- receiver state ---------------- */
static uint8_t mic_gain = 0x10;     /* stock setting 0xAD, 0-31 */
static uint8_t path_force;          /* console "rxpath 1-4": receive filter forced (0 = follow the band), an experiment */
static int8_t relay_force = -1;     /* -1 = follow the band (normal); 0 / 1 = antenna relay forced, from the console */
static hal_rx_t cur;
static bool sq_hw;                 /* chip squelch thresholds came from calibration */
static uint8_t sq_glitch_idx = 4;
static const uint8_t sq_glitch_tab[11] = { 20, 30, 40, 50, 60, 70, 100, 120, 160, 200, 255 };
static const uint8_t sq_noise_tab[11] = { 10, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1 };
static const uint8_t sq_rssi_tab[11] = { 0, 0, 2, 4, 6, 10, 16, 22, 28, 34, 38 };
static uint8_t gain_fm = 0x32, gain_fm_dac = 0xF, gain_am = 0x32, gain_am_dac = 0xC;   /* stock settings 0xAE-0xB1 */

/* AM: the stock firmware steps the front-end gain (register 0x13) down on strong signals so they do
 * not distort; this is the shortened table from the GPL reference firmware. AM squelch works on
 * signal level, measured against the level of the empty band rather than a fixed figure. */
static const uint16_t agc_steps[] = { 0x03BE, 0x03BD, 0x03BC, 0x03BB, 0x03BA, 0x03B9, 0x03B8, 0x0398, 0x0378, 0x0358, 0x0338 };
#define NAGC ((int)(sizeof agc_steps / sizeof agc_steps[0]))
static int agc_idx;
static uint32_t agc_next;
/* The level of the empty band changes with frequency (measured: -126 dBm at 263 MHz, -113 at 281),
 * so it is measured per megahertz, on four frequencies just off the channel, and remembered. */
#define AM_CACHE 20
static struct { uint16_t mhz; int8_t floor; uint32_t when; } am_cache[AM_CACHE];
static unsigned am_cache_next;
static int8_t am_floor_now;                    /* dBm, for the tuned channel */
static bool am_open;

/* ---------------- auto squelch ----------------
 * The chip's noise figure (register 0x65) is high on an empty channel and falls as a signal quiets
 * the receiver. How high "empty" reads depends on the band and on local interference: measured on
 * this radio, about 77 on VHF and 62 on UHF, while the calibrated stock threshold (about 46) only
 * passes nearly noise-free signals. So the empty-channel level of each band is measured, by
 * listening briefly on four nearby frequencies, and the squelch opens a level-dependent margin
 * below it. The measurement is repeated when it is more than ten minutes old. */
#define NBANDS      (sizeof bands / sizeof bands[0])
#define FLOOR_MAX_AGE_MS 600000u
/* one entry per band and filter width (narrow reads differently from wide); 0 = not measured yet */
#define FLOOR_SLOT(band) ((band) * 2 + (cur.mod == MOD_NFM))
static uint8_t  floor_noise[NBANDS * 2];
static uint32_t floor_time[NBANDS * 2];
static const uint8_t sq_margin[11] = { 0, 8, 10, 13, 16, 19, 22, 26, 30, 34, 38 };   /* below the floor, by level */

static void set_frequency(uint32_t f)
{
    int ci = cal_index(f);
    uint32_t v = f + (ci >= 0 ? le16(cal_blk[cal_map[ci].blk]) : 0x8000u) - 0x8000u;
    wr(0x38, (uint16_t)(v & 0xFFFF));
    wr(0x39, (uint16_t)(v >> 16));
    wr(0x37, 0x1F0F);
    delay_ms(10);
    wr(0x30, 0x0200);
    wr(0x30, 0xBFF1);                                          /* receive on */
}

static void floor_measure(unsigned band, uint32_t f)
{
    static const int32_t offset[4] = { 33750, -33750, 76250, -76250 };   /* 10 Hz units: off the channel grid */
    uint8_t spot[4] = { 0 };
    int n = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t g = (uint32_t)((int32_t)f + offset[i]);
        if (g < bands[band].lo || g >= bands[band].hi) continue;
        set_frequency(g);
        delay_ms(60);                                          /* the noise figure needs this long to settle */
        unsigned sum = 0;
        for (int k = 0; k < 4; k++) { sum += rd(0x65) & 0x7F; delay_ms(5); }
        spot[n++] = (uint8_t)(sum / 4);
    }
    if (n < 2) return;
    for (int i = 0; i < n; i++)                                /* sort, highest first */
        for (int j = i + 1; j < n; j++)
            if (spot[j] > spot[i]) { uint8_t t = spot[i]; spot[i] = spot[j]; spot[j] = t; }
    floor_noise[FLOOR_SLOT(band)] = spot[1];                   /* second highest: ignores one odd reading */
    floor_time[FLOOR_SLOT(band)] = board_ticks;
}

static unsigned cur_band;
static uint8_t  floor_applied;                 /* the floor the thresholds were last computed from */

static void am_floor_measure(unsigned band, uint32_t f)
{
    uint16_t mhz = (uint16_t)(f / 100000u);
    for (unsigned i = 0; i < AM_CACHE; i++)
        if (am_cache[i].mhz == mhz && am_cache[i].floor && board_ticks - am_cache[i].when < FLOOR_MAX_AGE_MS) {
            am_floor_now = am_cache[i].floor;
            return;
        }
    static const int32_t offset[4] = { 3750, -3750, 8750, -8750 };       /* 10 Hz units: 37.5 and 87.5 kHz away */
    int spot[4], n = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t g = (uint32_t)((int32_t)f + offset[i]);
        if (g < bands[band].lo || g >= bands[band].hi) continue;
        set_frequency(g);
        delay_ms(25);
        int sum = 0;
        for (int k = 0; k < 3; k++) { sum += (int)(rd(0x67) & 0x1FF) / 2 - 160; delay_ms(3); }
        spot[n++] = sum / 3;
    }
    if (n < 2) { am_floor_now = -95; return; }
    for (int i = 0; i < n; i++)                                /* sort, lowest first */
        for (int j = i + 1; j < n; j++)
            if (spot[j] < spot[i]) { int s = spot[i]; spot[i] = spot[j]; spot[j] = s; }
    am_floor_now = (int8_t)spot[1];                            /* second lowest: a neighbour in use reads high */
    am_cache[am_cache_next].mhz = mhz;
    am_cache[am_cache_next].floor = am_floor_now;
    am_cache[am_cache_next].when = board_ticks;
    am_cache_next = (am_cache_next + 1) % AM_CACHE;
}

static void squelch_setup(unsigned band)
{
    cur_band = band;
    floor_applied = floor_noise[FLOOR_SLOT(band)];
    int ci = cal_index(freq10);
    if (ci < 0) { sq_hw = false; return; }
    const uint8_t *b = cal_blk[cal_map[ci].blk];
    uint32_t idx = (freq10 - cal_map[ci].base) / 500000u;
    if (idx > 15) idx = 15;
    bool narrow = cur.mod == MOD_NFM;
    int nb = b[(narrow ? 0x50 : 0x30) + idx], rb = b[(narrow ? 0x60 : 0x40) + idx];
    int lv = cur.squelch > 10 ? 10 : cur.squelch;
    int g = sq_glitch_tab[sq_glitch_idx % 11];
    int open = nb - 4 + sq_noise_tab[lv];                      /* stock threshold, used until the floor is known */
    if (floor_noise[FLOOR_SLOT(band)]) {
        open = floor_noise[FLOOR_SLOT(band)] - sq_margin[lv];
        if (open < 12) open = 12;
    }
    wr(0x4D, (uint16_t)(0xA000 + g));
    wr(0x4E, (uint16_t)(0x6F00 + g));
    wr(0x4F, (uint16_t)(((open + 5) & 0x7F) << 8 | (open & 0x7F)));              /* noise: close above | open below */
    wr(0x78, (uint16_t)(((rb + 2 + sq_rssi_tab[lv]) & 0xFF) << 8 | ((rb - 4 + sq_rssi_tab[lv]) & 0xFF)));
    sq_hw = true;
}

static uint32_t dcs_codeword(uint32_t code)
{
    uint32_t x = code + 0x800u, g = 0, r, c = 0;
    for (int i = 0; i < 12; i++) { g = (g << 1) | (x & 1u); x >>= 1; }
    g <<= 11;
    r = g;
    for (int i = 0; i < 12; i++)
        if (r >> (22 - i)) r ^= 0xAE3u << (11 - i);
    r += g;
    for (int i = 0; i < 23; i++) { c = (c << 1) | (r & 1u); r >>= 1; }
    return c & 0x7FFFFFu;
}

static void tone_setup(void)
{
    int type = TONE_TYPE(cur.tone);
    uint16_t val = TONE_VALUE(cur.tone);
    if (cur.mod == MOD_AM) type = 0;
    if (type == 1) {
        wr(0x51, 0x9041);
        wr(0x07, (uint16_t)(((uint32_t)val * 0x19Du / 200u) & 0x1FFF));
    } else if (type == 2 || type == 3) {
        uint32_t cw = dcs_codeword(val);
        wr(0x51, type == 3 ? 0xA02C : 0x802C);
        wr(0x07, 0x0AD7);
        wr(0x08, (uint16_t)(cw & 0xFFFu));
        wr(0x08, (uint16_t)((cw >> 12) + 0x8000u));
    } else {
        wr(0x51, 0x0000);
    }
}

bool hal_radio_tune(const hal_rx_t *rx)
{
    uint32_t f = rx->freq_hz / 10;
    const band_t *b = 0;
    unsigned band = 0;
    for (unsigned i = 0; i < NBANDS; i++)
        if (f >= bands[i].lo && f < bands[i].hi) { b = &bands[i]; band = i; }
    if (!b || tx_lock) return false;
    cur = *rx;
    freq10 = f;

    wr(0x43, cur.mod == MOD_NFM ? 0x4048 : 0x3028);            /* filter bandwidth */
    wr(0x47, 0x6040);                                          /* audio muted until the squelch opens */

    uint16_t path = rd(0x33) & 0xFFC0;                         /* receive filter; TX amplifier bits stay 0 */
    switch (b->rx_path) {
    case 1: case 2: path |= 0x01; break;
    case 3: path |= 0x10; break;
    case 4: path |= 0x20; break;
    case 5: path |= 0x02; break;
    }
    if (path_force) path = (uint16_t)((path & 0xFFC0) | (uint16_t[]){ 0x01, 0x10, 0x20, 0x02 }[path_force - 1]);
    wr(0x33, path);
    bool relay = !(b->rx_path == 3 || b->rx_path == 4);        /* the stock choice for this band */
    if (relay_force >= 0) relay = relay_force;                 /* console "ant 0|1": an experiment */
    if (relay) gpio_bits_set(GPIOF, GPIO_PINS_0); else gpio_bits_reset(GPIOF, GPIO_PINS_0);

    if (cur.mod != MOD_AM && (!floor_noise[FLOOR_SLOT(band)] || board_ticks - floor_time[FLOOR_SLOT(band)] > FLOOR_MAX_AGE_MS))
        floor_measure(band, f);
    squelch_setup(band);
    cur_band = band;
    am_open = false;
    if (agc_idx) { agc_idx = 0; wr(0x13, agc_steps[0]); }      /* full gain again for the next channel */
    if (cur.mod == MOD_AM) am_floor_measure(band, f);
    set_frequency(f);
    tone_setup();
    return true;
}

/* PF0 drives the antenna relay: high for the bands below 64 MHz and above 840 MHz (receive paths
 * 1, 2 and 5 in hal_radio_tune), low for 64-660 MHz. */
int hal_radio_relay_side(uint32_t freq_hz)
{
    return freq_hz < 64000000u || freq_hz >= 760000000u;
}

int hal_radio_rssi(void)
{
    return (int)(rd(0x67) & 0x1FF) / 2 - 160;
}

/* Is there a carrier on the channel, tone or not? */
bool hal_radio_carrier(void)
{
    if (cur.squelch == 0) return true;                         /* squelch open */
    if (cur.mod == MOD_AM) {
        int rssi = hal_radio_rssi();
        if ((int32_t)(board_ticks - agc_next) >= 0) {          /* gain control, a step at most every 300 ms */
            int want = agc_idx;
            if (rssi > -60 && agc_idx < NAGC - 1) want++;
            else if (rssi < -80 && agc_idx > 0) want--;
            if (want != agc_idx) { agc_idx = want; wr(0x13, agc_steps[agc_idx]); agc_next = board_ticks + 300; }
        }
        int open_at = am_floor_now + 6 + 2 * cur.squelch;      /* dB above the empty band */
        if (agc_idx) am_open = true;                           /* gain already backed off: a strong signal */
        else if (rssi >= open_at) am_open = true;
        else if (rssi < open_at - 3) am_open = false;
        return am_open;
    }
    if (!sq_hw) return (rd(0x65) & 0x7F) <= 70 - 5 * cur.squelch;
    bool carrier = (rd(0x0C) >> 1) & 1;
    /* Keep learning the floor from the channel itself while it is closed: an idle channel is the
     * best measurement of "empty" there is. A slow average, so one odd reading changes little. */
    uint8_t *fl = &floor_noise[FLOOR_SLOT(cur_band)];
    if (!carrier && *fl) {
        int n = rd(0x65) & 0x7F, d = n - *fl;
        *fl = (uint8_t)(*fl + (d > 0 ? (d + 7) / 8 : -((-d + 7) / 8)));
        floor_time[FLOOR_SLOT(cur_band)] = board_ticks;
        int moved = *fl - floor_applied;
        if (moved >= 2 || moved <= -2) squelch_setup(cur_band);
    }
    return carrier;
}

/* Carrier, and the channel's tone if it has one. */
bool hal_radio_signal(void)
{
    if (!hal_radio_carrier()) return false;
    if (cur.squelch == 0 || cur.mod == MOD_AM) return true;
    uint16_t flags = rd(0x0C);                                 /* tone match: bit 10 CTCSS, 14 DCS, 15 DCS inverted */
    switch (TONE_TYPE(cur.tone)) {
    case 1: return (flags >> 10) & 1;
    case 2: return (flags >> 14) & 1;
    case 3: return (flags >> 15) & 1;
    default: return true;
    }
}

void hal_radio_audio(bool on)
{
    if (on) {
        wr(0x48, cur.mod == MOD_AM ? (uint16_t)(0xB000 | (gain_am & 0x3F) << 4 | (gain_am_dac & 0xF))
                                   : (uint16_t)(0xB000 | (gain_fm & 0x3F) << 4 | (gain_fm_dac & 0xF)));
        wr(0x47, (uint16_t)(0x6040 | (cur.mod == MOD_AM ? 7 : 1) << 8));
        delay_ms(10);
        speaker_request(SPK_RADIO, 1);
    } else {
        speaker_request(SPK_RADIO, 0);
        wr(0x47, 0x6040);
    }
}

void hal_radio_quality(int *noise, int *floor)
{
    *noise = rd(0x65) & 0x7F;
    *floor = floor_noise[FLOOR_SLOT(cur_band)];
}

/* ---------------- transmitter ----------------
 * The stock firmware's key-up and key-down, register for register and in its order (docs/TRANSMIT_STOCK.md,
 * sections 3.2 and 3.3), for the one case this firmware allows: FM voice from the microphone on a GMRS
 * frequency, chip 1, the 400-480 MHz amplifier (chip 1 GPIO, register 0x33 bit 2), power from this radio's
 * calibration (register 0x36). Left out on purpose: scrambler, start and roger beeps, DTMF, tail tone, the
 * test-mode power above the calibrated maximum, and chip 2.
 *
 * Nothing in the hardware ends a transmission: amplifier enable and drive are chip registers that survive
 * even a processor reset. So, besides the core's own rules:
 *   - radio_hw_safe() writes "amplifier off, drive off, chip idle" to both chips first thing at power-on;
 *   - the fault handlers call radio_tx_kill();
 *   - the 1 ms tick (radio_tx_guard) kills a transmission on its own when push-to-talk has been up for
 *     150 ms, when the main loop has not looked at the transmitter for a second, or after 185 s whatever
 *     anyone says. The bus is bit-banged and not re-entrant: the kill first ends whatever transfer the main
 *     loop was in (chip select high, data pin back to output), which may spoil that one transfer; the
 *     main loop then finds hal_tx_on() false and restores the receiver through hal_tx_stop(). */
#define TX_HARD_LIMIT_MS 185000u
#define TX_PTT_UP_MS     150u
#define TX_STALL_MS      1000u
static volatile bool tx_on;
static volatile uint32_t tx_began, tx_beat, tx_ptt_up;
static volatile uint8_t tx_kill_why;            /* 0 none, 1 key up, 2 main loop stalled, 3 hard limit, 4 fault */
static uint32_t tx_kills;
static uint16_t tx_power_reg;

static void tx_raw(int n, uint8_t reg, uint16_t val)       /* for the kill: a write that ignores the lock */
{
    bool own = tx_own;
    tx_own = true;
    bk_write(n, reg, val);
    tx_own = own;
}

static void tx_all_off(int n)                              /* amplifier enable off, drive off, chip idle */
{
    gpio_bits_set(bk[n].cs_port, bk[n].cs);                /* end a transfer that was under way */
    gpio_bits_reset(bk[n].da_port, bk[n].da);
    pin_out(bk[n].da_port, bk[n].da);
    tx_raw(n, 0x33, 0x0000);
    tx_raw(n, 0x36, 0x007F);
    tx_raw(n, 0x30, 0x0000);
}

void radio_hw_safe(void)
{
    gpio_bits_reset(GPIOC, GPIO_PINS_15);
    gpio_bits_reset(GPIOB, GPIO_PINS_11);
    for (int i = 0; i < 2; i++) {
        gpio_bits_set(bk[i].cs_port, bk[i].cs);
        gpio_bits_reset(bk[i].ck_port, bk[i].ck);
        pin_out(bk[i].cs_port, bk[i].cs);
        pin_out(bk[i].ck_port, bk[i].ck);
        tx_all_off(i);
    }
}

void radio_tx_kill(void)
{
    gpio_bits_reset(GPIOC, GPIO_PINS_15);
    gpio_bits_reset(GPIOB, GPIO_PINS_11);
    tx_all_off(0);
    tx_on = false;                                         /* tx_lock stays: hal_tx_stop() puts the receiver back */
}

void radio_tx_guard(void)                                  /* from the 1 ms tick interrupt */
{
    if (!tx_on) return;
    uint32_t now = board_ticks;
    uint8_t why = 0;
    if (gpio_input_data_bit_read(GPIOB, GPIO_PINS_6) == RESET) tx_ptt_up = now;       /* still held */
    else if (now - tx_ptt_up >= TX_PTT_UP_MS) why = 1;
    if (now - tx_beat >= TX_STALL_MS) why = 2;
    if (now - tx_began >= TX_HARD_LIMIT_MS) why = 3;
    if (!why) return;
    radio_tx_kill();
    tx_kill_why = why;
    tx_kills++;
}

bool hal_tx_start(const hal_tx_t *t)
{
    /* the port's own last check: the band table again, its power cap, and the calibration block */
    int band = txband_of(t->freq_hz);
    if (tx_lock || !cal_ok || band == TXB_NONE || t->power > txband_max_power(band)) return false;
    if (txband_narrow(band) && t->mod != MOD_NFM) return false;
    if (gpio_input_data_bit_read(GPIOB, GPIO_PINS_6) != RESET) return false;          /* the key itself */
    uint32_t f = t->freq_hz / 10;
    int ci = cal_index(f);
    if (ci < 0) return false;
    uint8_t blk = cal_map[ci].blk;                         /* 0: 136-174, 4: 174-240 (VHF amplifier); 1: 400-480 (UHF) */
    if (blk != 0 && blk != 1 && blk != 4) return false;
    uint16_t amp = blk == 1 ? 0x0004u : 0x0008u;           /* [stock] chip 1 0x33 bit 2 UHF, bit 3 VHF */
    const uint8_t *b = cal_blk[blk];
    uint32_t idx = (f - cal_map[ci].base) / 500000u;
    if (idx > 15) idx = 15;
    uint8_t hi = b[0x10 + idx], lo = b[0x20 + idx];
    uint8_t pw = t->power == 2 ? hi : t->power == 1 ? (uint8_t)((hi + lo) >> 1) : lo;
    if (pw > hi) pw = hi;                                  /* never above this radio's calibrated maximum */
    if (!pw || pw > 0x3F) return false;
    uint16_t dev = le16(b + (t->mod == MOD_NFM ? 10 : 3));

    tx_lock = true;                                        /* from here on chip 1 takes transmit writes only */
    tx_own = true;
    tx_kill_why = 0;
    speaker_request(SPK_RADIO, 0);                           /* [stock] receive audio's hold on the amplifier released */
    wr(0x43, t->mod == MOD_NFM ? 0x4048 : 0x3028);
    wr(0x31, rd(0x31) & ~0x0008u);                         /* compander off */
    wr(0x33, rd(0x33) & 0xFFCCu);                          /* receive path off; amplifier bits are 0 already */
    wr(0x47, 0x6140);
    uint32_t v = f + le16(b) - 0x8000u;                    /* frequency correction of this block */
    wr(0x38, (uint16_t)(v & 0xFFFF));
    wr(0x39, (uint16_t)(v >> 16));
    gpio_bits_reset(GPIOF, GPIO_PINS_0);                   /* [stock] PF0 low for TX selectors 3 and 4: VHF and UHF alike */
    int type = TONE_TYPE(t->tone);
    if (type == 1) {
        wr(0x51, 0x9041);
        wr(0x07, (uint16_t)(((uint32_t)TONE_VALUE(t->tone) * 0x19Du / 200u) & 0x1FFF));
    } else if (type == 2 || type == 3) {
        uint32_t cw = dcs_codeword(TONE_VALUE(t->tone));
        wr(0x51, type == 3 ? 0xA02C : 0x802C);
        wr(0x07, 0x0AD7);
        wr(0x08, (uint16_t)(cw & 0xFFFu));
        wr(0x08, (uint16_t)((cw >> 12) + 0x8000u));
    } else {
        wr(0x51, 0x0000);
    }
    wr(0x71, 0x68DC);                                      /* scrambler off */
    wr(0x31, rd(0x31) & ~0x0002u);
    wr(0x74, af3k[cal_hdr[9]]);
    wr(0x7D, (uint16_t)(0xE940u + mic_gain));
    wr(0x40, dev);
    wr(0x37, 0x1D0F);
    delay_ms(10);
    wr(0x52, 0x028F);
    wr(0x30, 0x0200);
    wr(0x30, 0xC1FE);
    gpio_bits_reset(GPIOC, GPIO_PINS_15);
    gpio_bits_reset(GPIOB, GPIO_PINS_11);
    if (gpio_input_data_bit_read(GPIOB, GPIO_PINS_6) != RESET) {      /* released meanwhile: no carrier at all */
        tx_own = false;
        hal_tx_stop();
        return false;
    }
    tx_power_reg = (uint16_t)((pw & 0x3Fu) << 10 | 0x00FFu);
    tx_began = tx_beat = tx_ptt_up = board_ticks;
    tx_on = true;                                          /* the guard watches from before the amplifier comes on */
    wr(0x33, (rd(0x33) & ~0x000Cu) | amp);                 /* amplifier enable */
    wr(0x36, tx_power_reg);                                /* drive: the last thing on */
    tx_own = false;
    return true;
}

void hal_tx_stop(void)
{
    if (!tx_lock) return;
    __disable_irq();                                       /* the guard must not run into the middle of this */
    tx_on = false;
    __enable_irq();
    tx_own = true;
    gpio_bits_reset(GPIOC, GPIO_PINS_15);
    gpio_bits_reset(GPIOB, GPIO_PINS_11);
    wr(0x33, rd(0x33) & ~0x000Cu);                         /* amplifier enable off first */
    wr(0x36, 0x007F);                                      /* then the drive */
    delay_ms(20);
    wr(0x37, 0x1F0F);
    delay_ms(10);
    wr(0x30, 0x0200);
    tx_own = false;
    tx_lock = false;
    hal_radio_tune(&cur);                                  /* receive registers, receive on, path bits, relay */
}

bool hal_tx_on(void)
{
    tx_beat = board_ticks;                                 /* the main loop is alive and looking */
    return tx_on;
}

static void tx_console(void)
{
    console_printf("ok txhw on=%d lock=%d kills=%lu why=%u secs=%lu power=%04x mic=%u | 30=%04x 33=%04x 36=%04x 40=%04x 7d=%04x 51=%04x 43=%04x 47=%04x 38=%04x 39=%04x\r\n",
                   tx_on, tx_lock, (unsigned long)tx_kills, tx_kill_why, tx_on ? (unsigned long)((board_ticks - tx_began) / 1000u) : 0ul,
                   tx_power_reg, mic_gain, rd(0x30), rd(0x33), rd(0x36), rd(0x40), rd(0x7D), rd(0x51), rd(0x43), rd(0x47), rd(0x38), rd(0x39));
}

/* Console, read-only: "rx" prints what the squelch decision is made from; "bk <hex reg>" reads one register. */
bool memwatch_console(char *line);   /* memwatch.c */

bool hal_console_ext(char *line)
{
    if (memwatch_console(line)) return true;
    if (!strcmp(line, "txhw")) {                               /* the transmitter's registers and its guard, read only */
        tx_console();
        return true;
    }
    if (!strcmp(line, "rx")) {
        uint16_t r0c = rd(0x0C);
        unsigned band = 0;
        for (unsigned i = 0; i < NBANDS; i++) if (freq10 >= bands[i].lo && freq10 < bands[i].hi) band = i;
        console_printf("ok rssi=%d noise=%d glitch=%d sq=%d tone=%d%d%d hw=%d floor=%d | thr noise=%04x rssi=%04x glitch=%04x/%04x | "
                       "bw=%04x af=%04x path=%04x cal=%d amfloor=%d agc=%d\r\n",
                       hal_radio_rssi(), rd(0x65) & 0x7F, rd(0x63) & 0xFF, (r0c >> 1) & 1, (r0c >> 10) & 1,
                       (r0c >> 14) & 1, (r0c >> 15) & 1, sq_hw, floor_noise[FLOOR_SLOT(band)], rd(0x4F), rd(0x78), rd(0x4D), rd(0x4E),
                       rd(0x43), rd(0x47), rd(0x33), cal_ok, am_floor_now, agc_idx);
        return true;
    }
    if (!strcmp(line, "rxpath") || !strncmp(line, "rxpath ", 7)) {   /* rxpath | rxpath 0 (auto) | rxpath 1-4: HF, VHF, UHF, 840+ filter */
        if (line[6] == ' ') {
            path_force = line[7] >= '1' && line[7] <= '4' ? (uint8_t)(line[7] - '0') : 0;
            hal_radio_tune(&cur);
            delay_ms(30);
        }
        console_printf("ok rxpath force=%d 33=%04x rssi=%d noise=%d\r\n", path_force, rd(0x33), hal_radio_rssi(), rd(0x65) & 0x7F);
        return true;
    }
    if (!strcmp(line, "ant") || !strncmp(line, "ant ", 4)) {   /* ant | ant auto | ant 0 | ant 1: the antenna relay */
        if (line[3] == ' ') {
            relay_force = line[4] == '0' ? 0 : line[4] == '1' ? 1 : -1;
            if (relay_force == 1) gpio_bits_set(GPIOF, GPIO_PINS_0);
            else if (relay_force == 0) gpio_bits_reset(GPIOF, GPIO_PINS_0);
            else hal_radio_tune(&cur);
            delay_ms(30);
        }
        console_printf("ok ant force=%d relay=%d rssi=%d noise=%d\r\n", relay_force,
                       gpio_output_data_bit_read(GPIOF, GPIO_PINS_0) == SET, hal_radio_rssi(), rd(0x65) & 0x7F);
        return true;
    }
    if (!strncmp(line, "bk ", 3)) {
        unsigned reg = (unsigned)strtoul(line + 3, 0, 16);
        if (reg > 0x7F) { console_printf("err register 00-7f\r\n"); return true; }
        console_printf("ok %02x=%04x\r\n", reg, rd((uint8_t)reg));
        return true;
    }
    return bk_features_console(line) || gps_console(line) || capture_console(line) || si4732_console(line);
}

void radio_hw_init(void)
{
    for (int i = 0; i < 2; i++) {
        gpio_bits_set(bk[i].cs_port, bk[i].cs);
        gpio_bits_reset(bk[i].ck_port, bk[i].ck);
        gpio_bits_reset(bk[i].da_port, bk[i].da);
        pin_out(bk[i].cs_port, bk[i].cs);
        pin_out(bk[i].ck_port, bk[i].ck);
        pin_out(bk[i].da_port, bk[i].da);
    }
    cal_load();
    uint8_t v;
    flash_read(0x2000u + 0xB2u, &v, 1);                        /* stock setting: squelch glitch index */
    if (v < 11) sq_glitch_idx = v;
    uint8_t gains[4];
    flash_read(0x2000u + 0xAEu, gains, sizeof gains);          /* stock settings: FM / AM speaker and DAC gain */
    if (gains[0] >= 16 && gains[0] <= 63 && gains[1] <= 15 && gains[2] >= 16 && gains[2] <= 63 && gains[3] <= 15) {
        gain_fm = gains[0]; gain_fm_dac = gains[1]; gain_am = gains[2]; gain_am_dac = gains[3];
    }

    flash_read(0x2000u + 0xADu, &v, 1);                        /* stock setting: microphone gain */
    if (v < 32) mic_gain = v;

    wr(0x00, 0x8000);
    delay_ms(10);
    wr(0x00, 0x0000);
    wr(0x36, 0x007F);                                          /* PA power 0 */
    wr(0x37, 0x1D0F);
    wr(0x13, 0x03BE);
    wr(0x12, 0x037B);
    wr(0x11, 0x027B);
    wr(0x10, 0x007A);
    wr(0x14, 0x0019);
    wr(0x49, 0x2A38);
    wr(0x7B, 0x8420);
    wr(0x33, 0x0000);
    wr(0x34, 0x0000);
    wr(0x35, 0x0000);
    wr(0x1E, 0x4C58);
    wr(0x1F, 0xA656);
    wr(0x3E, 0xA037);
    wr(0x7D, 0xE950);
    wr(0x26, 0x13A0);
    if (cal_ok) {                                              /* audio response from this radio's calibration */
        wr(0x54, af300[cal_hdr[10]][0]);
        wr(0x55, af300[cal_hdr[10]][1]);
        wr(0x75, af3k[cal_hdr[11]]);
        wr(0x74, af3k[cal_hdr[9]]);
        wr(0x44, af300[cal_hdr[8]][0]);
        wr(0x45, af300[cal_hdr[8]][1]);
    } else {
        wr(0x54, 0x8F88);
        wr(0x55, 0x3201);
        wr(0x75, 0xFA02);
        wr(0x74, 0xE61C);
        wr(0x44, 0x8F88);
        wr(0x45, 0x3201);
    }
    wr(0x71, 0x68DC);                                          /* scrambler off */
    wr(0x31, rd(0x31) & ~0x000Au);                             /* scrambler and compander off */
    wr(0x51, 0x0000);

    bk_write(1, 0x00, 0x8000);                                 /* chip 2: reset, then sleep */
    delay_ms(10);
    bk_write(1, 0x00, 0x0000);
    bk_write(1, 0x30, 0x0000);
    bk_write(1, 0x37, 0x1D00);
}
