/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* SI4732 broadcast receiver: FM and AM (long, medium, short wave). Receive only: the chip has no
 * transmitter and this file touches no pin of the transmit path.
 *
 * NOT YET RUN ON A RADIO. Every hardware fact below says where it comes from and how sure it is.
 * "stock" = disassembly of stock/RT880G_V1.14.bin (addresses are in that image); "fagci" = the
 * pin table of the fagci rt880-fw project (read for facts only, no code taken); "AN332" = Silicon
 * Labs AN332 "Si47xx Programming Guide", command and response layouts cross-checked against the
 * tables in the stock image and the public pu2clr/SI4735 header.
 *
 * Power     PC5 high = chip supply on ("FM-POWER-EN", fagci). stock 0x801DEB0 (broadcast receiver
 *           start): speaker user 0x10, PC5 set, 100 ms, then the chip's power-up; stock 0x80117D8
 *           (stop): POWER_DOWN, 100 ms, PC5 clear, speaker user released. Sure.
 * Reset     No reset line is driven: neither stock routine touches any other pin, so the chip's
 *           RST follows its supply. (fagci's driver names PB9 "adjust to your board"; on this radio
 *           PB9 is the GPS / modem supply, see gps_uart.c.) Fairly sure.
 * Bus       I2C on PC0 = SCL, PC1 = SDA (fagci; stock 0x801E840 muxes exactly those two pins to
 *           I2C1). Bit-banged here, open drain with the pull-ups on, about 80 kHz. Sure.
 * Address   0x11: stock writes with address byte 0x22 (0x801EDC0) and reads with 0x23 (0x801E818).
 *           0x63 (SEN high) is tried as well if 0x11 does not answer. Sure.
 * Clock     Crystal: every stock POWER_UP has XOSCEN set (table 0x802E0FD "01 10 05" for FM,
 *           0x802E132 "01 11 05" for AM) and stock never writes REFCLK_FREQ / REFCLK_PRESCALE. Sure.
 * Audio     Analogue output (POWER_UP argument 2 = 0x05). It reaches the speaker with the pins
 *           the stock start-up leaves them at - PC3 low, PC4 low - and the amplifier on (PF8
 *           high): the stock start / stop routines change nothing but PC5 and the speaker-user
 *           mask. The BK4819 is not switched away, it is muted by its own register 0x47, which
 *           hal_radio_audio(false) does. Fairly sure; "si path <0-3>" drives PC3 / PC4 for an
 *           experiment if nothing is heard.
 * GPO1      stock's FM start (0x801E674) sends GPIO_CTL 0x80 0x02 and GPIO_SET 0x81 0x02 (GPO1
 *           driven high) and its AM start does not. What GPO1 switches on the board is unknown
 *           (an FM input stage?); repeated here because stock does it. Fact sure, purpose unknown.
 * Antenna   The chip's inputs come from the second ("HF") socket (fagci README). NOT verified:
 *           this is what "si rsq" with and without an antenna on that socket is for.
 *
 * Sequences (source, confidence):
 *   POWER_UP 0x01 {0x10 | func, 0x05}, CTS polled (AN332: up to 110 ms)        stock + AN332, sure
 *   GET_REV 0x10, 9 reply bytes                                                AN332, sure
 *   property 0xFF00 = 0 after every power-up                                   stock 0x801E470, sure it is sent
 *   FM: GPO1 high (above)                                                      stock
 *   AM: AM_SOFT_MUTE_MAX_ATTENUATION 0x3302 = 0, AM_AVC_MAX_GAIN 0x3103 = 0x7800   stock 0x801EA70 / 0x801EB50
 *   AM: AM_CHANNEL_FILTER 0x3102 = 1 (4 kHz)                                   AN332 only (stock leaves 2 kHz), medium
 *   RX_VOLUME 0x4000 = 63                                                      stock 0x801ED8C
 *   FM_DEEMPHASIS 0x1100 is left at the chip default, 75 us (Americas), as stock does; Europe
 *     wants "si prop 1100 1"
 *   FM_TUNE_FREQ 0x20 {0, hi, lo, 0} in 10 kHz units                           AN332 (stock sends arg 0x03 = fast tune)
 *   AM_TUNE_FREQ 0x40 {0, hi, lo, cap hi, cap lo} in kHz, capacitor 1          stock table 0x802E136 has 0x0001; AN332
 *     asks for 1 on shortwave and allows 0 (automatic) below; "si cap <n>" changes it
 *   tune complete = STCINT in GET_INT_STATUS 0x14, then xx_TUNE_STATUS 0x22 / 0x42 with INTACK   AN332, sure
 *   seek: xx_SEEK_BAND_BOTTOM / TOP / FREQ_SPACING (0x1400.. / 0x3400..), xx_SEEK_START 0x21 / 0x41
 *     with SEEKUP 0x08 | WRAP 0x04; cancel = xx_TUNE_STATUS with 0x02          AN332; numbers match stock tables
 *   xx_RSQ_STATUS 0x23 / 0x43 {0x01}: RESP2 bit 0 valid, bit 1 AFC rail, bit 3 soft mute; RESP3 bit 7
 *     pilot, bits 6-0 blend; RESP4 RSSI dBuV; RESP5 SNR dB; RESP6 multipath; RESP7 offset kHz   AN332, sure
 *   changing between FM and AM = POWER_DOWN 0x11, 100 ms, POWER_UP             stock 0x801E544, sure
 * Not done: SSB (stock loads a patch from the SPI flash at 0x126000 for it), RDS.
 *
 * Nothing waits: a transfer is at most nine bytes (about 1 ms) and a command waits for CTS for
 * at most 2 ms more; power-up, tune and seek completion are polled from hal_bcast_state(), which
 * the feature calls on every main-loop pass. RAM: about 110 bytes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bcast.h"
#include "board.h"
#include "console.h"
#include "hal.h"
#include "si4732.h"

#define SI_PORT   GPIOC
#define SCL_PIN   GPIO_PINS_0
#define SDA_PIN   GPIO_PINS_1
#define PATH_PINS (GPIO_PINS_3 | GPIO_PINS_4)
#define PWR_PIN   GPIO_PINS_5

#define RAIL_MS    100          /* supply on to first command (stock) */
#define BOOT_MS    600          /* POWER_UP to CTS: 110 ms by the book */
#define SETTLE_MS  300          /* POWER_UP to first tune: the crystal oscillator has to be running */
#define SWITCH_MS  100          /* POWER_DOWN to POWER_UP when changing between FM and AM (stock) */
#define TUNE_MS    2000         /* a tune takes 60-80 ms */
#define SEEK_MS    30000
#define PROP_MS    10           /* a property takes this long to take effect */

enum { ST_OFF, ST_RAIL, ST_BOOT, ST_CONFIG, ST_SETTLE, ST_IDLE, ST_TUNE, ST_SEEKCFG, ST_SEEK, ST_SWITCH, ST_DOWN,
       ST_MANUAL, ST_FAULT };
static const char *const st_name[] = { "off", "rail", "power-up", "config", "settle", "idle", "tuning", "seek-setup",
                                       "seeking", "mode-switch", "power-down", "manual", "FAULT" };
enum { E_NONE, E_BUS, E_ADDR, E_DATA, E_CTS, E_ERRBIT, E_STC };
static const char *const err_name[] = { "none", "bus-stuck", "no-ack-address", "no-ack-data", "cts-timeout", "err-bit",
                                        "stc-timeout" };

static struct {
    uint8_t  state, fail_state;
    uint8_t  addr;                  /* 7-bit address that answered; 0 = not found yet */
    uint8_t  func, want_mode;       /* BCAST_FM / BCAST_AM: what the chip is powered up as, and what is wanted */
    bool     want_on, retune, seek_stop, seek_active, ready, report, repowered;
    int8_t   seek_dir;
    uint8_t  step;                  /* position in the configuration or seek set-up list */
    uint8_t  err, last_cmd, last_status;
    uint8_t  volume;
    uint8_t  rssi, snr, flags;      /* from the last xx_TUNE_STATUS */
    uint8_t  rev[9];
    uint16_t i2c_errors;
    uint16_t want_f, cur_f;         /* chip units: 10 kHz on FM, 1 kHz on AM */
    uint16_t seek_lo, seek_hi, seek_step;
    uint16_t antcap, antcap_read;
    uint32_t t_poll, t_next, t_deadline, t_up;
} si = { .volume = 63, .antcap = 1 };

#define SCAN_TOP 6
static struct {
    bool     active, done;
    uint8_t  mode, back_mode, floor;
    uint16_t lo, hi, step, next, count, valid, back_f;
    struct { uint16_t f; uint8_t rssi, snr; } top[SCAN_TOP];    /* f bit 15: the chip called it a valid station */
} scan;

/* ---------------- I2C, bit-banged ---------------- */
static void half_bit(void)
{
    for (volatile int i = 0; i < 50; i++) { }           /* about 5 us at 96 MHz */
}

static bool sda_in(void) { return gpio_input_data_bit_read(SI_PORT, SDA_PIN) == SET; }
static bool scl_in(void) { return gpio_input_data_bit_read(SI_PORT, SCL_PIN) == SET; }

static void scl_high(void)                              /* release the clock and let a weak pull-up get it there */
{
    gpio_bits_set(SI_PORT, SCL_PIN);
    for (int i = 0; i < 100 && !scl_in(); i++) { }
    half_bit();
}

static void scl_low(void) { gpio_bits_reset(SI_PORT, SCL_PIN); }

static bool i2c_start(void)
{
    gpio_bits_set(SI_PORT, SDA_PIN);
    scl_high();
    for (int i = 0; i < 9 && !sda_in(); i++) {          /* a chip caught mid-byte: clock it out */
        scl_low();
        half_bit();
        scl_high();
    }
    if (!sda_in() || !scl_in()) return false;
    gpio_bits_reset(SI_PORT, SDA_PIN);
    half_bit();
    scl_low();
    half_bit();
    return true;
}

static void i2c_stop(void)
{
    gpio_bits_reset(SI_PORT, SDA_PIN);
    half_bit();
    scl_high();
    gpio_bits_set(SI_PORT, SDA_PIN);
    half_bit();
}

static bool i2c_tx(uint8_t b)
{
    for (int i = 0; i < 8; i++, b <<= 1) {
        if (b & 0x80) gpio_bits_set(SI_PORT, SDA_PIN); else gpio_bits_reset(SI_PORT, SDA_PIN);
        half_bit();
        scl_high();
        scl_low();
    }
    gpio_bits_set(SI_PORT, SDA_PIN);
    half_bit();
    scl_high();
    bool ack = !sda_in();
    scl_low();
    half_bit();
    return ack;
}

static uint8_t i2c_rx(bool ack)
{
    uint8_t b = 0;
    gpio_bits_set(SI_PORT, SDA_PIN);
    for (int i = 0; i < 8; i++) {
        half_bit();
        scl_high();
        b = (uint8_t)(b << 1 | sda_in());
        scl_low();
    }
    if (ack) gpio_bits_reset(SI_PORT, SDA_PIN);
    half_bit();
    scl_high();
    scl_low();
    gpio_bits_set(SI_PORT, SDA_PIN);
    return b;
}

static bool bus_write(uint8_t addr, const uint8_t *b, int n)
{
    bool ok = false;
    if (!i2c_start()) si.err = E_BUS;
    else if (!i2c_tx((uint8_t)(addr << 1))) si.err = E_ADDR;
    else {
        ok = true;
        for (int i = 0; ok && i < n; i++) if (!i2c_tx(b[i])) { si.err = E_DATA; ok = false; }
    }
    i2c_stop();
    if (!ok) si.i2c_errors++;
    return ok;
}

static bool bus_read(uint8_t addr, uint8_t *b, int n)
{
    bool ok = false;
    if (!i2c_start()) si.err = E_BUS;
    else if (!i2c_tx((uint8_t)(addr << 1 | 1))) si.err = E_ADDR;
    else {
        ok = true;
        for (int i = 0; i < n; i++) b[i] = i2c_rx(i < n - 1);
    }
    i2c_stop();
    if (!ok) si.i2c_errors++;
    return ok;
}

/* Send a command, wait up to about 2 ms for CTS (300 us by the book for everything but POWER_UP),
 * and read rn reply bytes, the status byte first. False with si.err set if anything went wrong. */
static bool cmd(const uint8_t *c, int n, uint8_t *reply, int rn)
{
    uint8_t st = 0;
    si.last_cmd = c[0];
    if (!bus_write(si.addr, c, n)) return false;
    for (int i = 0; i < 10; i++) {
        for (int k = 0; k < 10; k++) half_bit();
        if (!bus_read(si.addr, &st, 1)) return false;
        si.last_status = st;
        if (!(st & 0x80)) continue;
        if (st & 0x40) { si.err = E_ERRBIT; return false; }
        if (rn > 1 && !bus_read(si.addr, reply, rn)) return false;
        if (rn == 1) reply[0] = st;
        return true;
    }
    si.err = E_CTS;
    return false;
}

static bool set_prop(uint16_t prop, uint16_t value)
{
    uint8_t c[6] = { 0x12, 0, (uint8_t)(prop >> 8), (uint8_t)prop, (uint8_t)(value >> 8), (uint8_t)value }, st;
    return cmd(c, 6, &st, 1);
}

/* ---------------- pins ---------------- */
static void rail(bool on)
{
    gpio_init_type g;
    gpio_default_para_init(&g);
    g.gpio_pins = SCL_PIN | SDA_PIN;
    g.gpio_out_type = GPIO_OUTPUT_OPEN_DRAIN;
    g.gpio_drive_strength = GPIO_DRIVE_STRENGTH_STRONGER;
    if (on) {
        gpio_bits_reset(SI_PORT, PATH_PINS);            /* the stock audio path: both low */
        gpio_bits_set(SI_PORT, PWR_PIN);
        gpio_bits_set(SI_PORT, SCL_PIN | SDA_PIN);
        g.gpio_mode = GPIO_MODE_OUTPUT;
        g.gpio_pull = GPIO_PULL_UP;
        gpio_init(SI_PORT, &g);
    } else {
        g.gpio_mode = GPIO_MODE_INPUT;                  /* as before: nothing feeds the unpowered chip */
        g.gpio_pull = GPIO_PULL_NONE;
        gpio_init(SI_PORT, &g);
        gpio_bits_reset(SI_PORT, PWR_PIN | PATH_PINS);
    }
}

static void speaker(bool on) { speaker_request(SPK_BCAST, on); }

/* ---------------- text ---------------- */
static void fmt_f(char *out, size_t size, uint16_t f, int mode)
{
    if (mode == BCAST_FM) snprintf(out, size, "%u.%02u", f / 100u, f % 100u);
    else snprintf(out, size, "%u", f);
}

static void fault_text(char *out, size_t size)
{
    static const char *const step[] = { "", "address probe", "POWER_UP 0x01", "configuration", "settle", "command",
                                        "tune", "seek set-up", "seek", "POWER_DOWN / POWER_UP", "POWER_DOWN", "", "" };
    static const char *const why[] = {
        "?", "bus stuck, a line is held low (see scl= sda=)", "no ACK at I2C address 0x11 or 0x63",
        "address ACKed but a data byte was not", "CTS timeout, chip stayed busy", "chip set ERR, command refused",
        "no STC, the tune never completed (reference clock? the driver assumes the crystal)" };
    if (si.err == E_ADDR && si.addr) snprintf(out, size, "%s failed: chip stopped answering at 0x%02x", step[si.fail_state], si.addr);
    else snprintf(out, size, "%s failed: %s", step[si.fail_state], why[si.err]);
}

static void fail(void)
{
    char text[140];
    si.fail_state = si.state;
    si.state = ST_FAULT;                                /* the supply stays on so "si raw" can still probe */
    si.ready = false;
    si.seek_dir = 0;
    si.seek_active = si.seek_stop = false;
    scan.active = false;
    speaker(false);
    fault_text(text, sizeof text);
    console_printf("# si: FAULT %s (status %02x after command %02x)\r\n", text, si.last_status, si.last_cmd);
}

/* ---------------- scan (console) ---------------- */
static void scan_report(const char *lead)
{
    char line[160], f[10];
    size_t n = 0;
    line[0] = 0;
    for (int i = 0; i < SCAN_TOP && scan.top[i].f && n < sizeof line - 1; i++) {
        fmt_f(f, sizeof f, scan.top[i].f & 0x7FFF, scan.mode);
        n += (size_t)snprintf(line + n, sizeof line - n, " %s/%u/%u%s", f, scan.top[i].rssi, scan.top[i].snr,
                              scan.top[i].f & 0x8000 ? "*" : "");
    }
    console_printf("%s scan %s %s channels=%u of %u valid=%u floor=%u dBuV strongest (freq/rssi/snr, * = valid):%s\r\n", lead,
                   scan.mode == BCAST_FM ? "fm" : "am", scan.active ? "running" : scan.done ? "done" : "none", scan.count,
                   scan.step ? (unsigned)((scan.hi - scan.lo) / scan.step + 1) : 0, scan.valid, scan.floor == 255 ? 0 : scan.floor, line);
}

static void scan_record(void)
{
    uint16_t f = (uint16_t)(si.cur_f | (si.flags & 1 ? 0x8000 : 0));
    int i = SCAN_TOP;
    scan.count++;
    if (si.flags & 1) scan.valid++;
    if (si.rssi < scan.floor) scan.floor = si.rssi;
    while (i > 0 && (!scan.top[i - 1].f || scan.top[i - 1].rssi < si.rssi)) i--;
    if (i >= SCAN_TOP) return;
    memmove(&scan.top[i + 1], &scan.top[i], (size_t)(SCAN_TOP - 1 - i) * sizeof scan.top[0]);
    scan.top[i].f = f;
    scan.top[i].rssi = si.rssi;
    scan.top[i].snr = si.snr;
}

static void scan_next(void)
{
    if (scan.next > scan.hi) {                          /* finished: back to where the receiver was */
        scan.active = false;
        scan.done = true;
        if (scan.back_f) { si.want_mode = scan.back_mode; si.want_f = scan.back_f; si.retune = true; }
        scan_report("# si:");
        return;
    }
    si.want_mode = scan.mode;
    si.want_f = scan.next;
    si.retune = true;
    scan.next = (uint16_t)(scan.next + scan.step);
}

/* ---------------- the state machine ---------------- */
typedef struct { uint8_t func, n, b[6]; } cfg_t;        /* func 2 = both */
static const cfg_t cfg[] = {
    { BCAST_FM, 6, { 0x12, 0, 0xFF, 0x00, 0x00, 0x00 } },   /* stock: property 0xFF00 = 0. FM only: the chip
                                                              * refuses it in AM (status C0, seen on the radio) */
    { BCAST_FM, 2, { 0x80, 0x02 } },                        /* stock: GPO1 an output... */
    { BCAST_FM, 2, { 0x81, 0x02 } },                        /* ...and high, on FM only */
    { BCAST_AM, 6, { 0x12, 0, 0x33, 0x02, 0x00, 0x00 } },   /* stock: no soft mute on AM */
    { BCAST_AM, 6, { 0x12, 0, 0x31, 0x03, 0x78, 0x00 } },   /* stock: automatic volume control, full gain */
    { BCAST_AM, 6, { 0x12, 0, 0x31, 0x02, 0x00, 0x01 } },   /* 4 kHz channel filter: broadcast audio */
};
#define NCFG (int)(sizeof cfg / sizeof cfg[0])

static bool probe(void)
{
    static const uint8_t addrs[2] = { 0x11, 0x63 };
    uint8_t st;
    si.addr = 0;
    for (int i = 0; i < 2; i++) {
        if (!bus_read(addrs[i], &st, 1)) continue;
        si.addr = addrs[i];
        si.last_status = st;
        si.err = E_NONE;
        return true;
    }
    return false;
}

static void power_up(uint32_t now)
{
    uint8_t c[3] = { 0x01, (uint8_t)(0x10 | (si.want_mode == BCAST_AM ? 1 : 0)), 0x05 };   /* crystal, analogue audio */
    si.func = si.want_mode;
    si.last_cmd = c[0];
    si.ready = false;
    si.state = ST_BOOT;
    if (!bus_write(si.addr, c, 3)) { fail(); return; }
    si.t_next = now + 10;
    si.t_deadline = now + BOOT_MS;
}

static bool tune_status(uint8_t arg)                    /* arg: 1 = acknowledge STC, 2 = cancel a seek */
{
    uint8_t c[2] = { si.func == BCAST_FM ? 0x22 : 0x42, arg }, r[8];
    if (!cmd(c, 2, r, 8)) return false;
    si.flags = r[1];
    si.cur_f = (uint16_t)(r[2] << 8 | r[3]);
    si.rssi = r[4];
    si.snr = r[5];
    si.antcap_read = si.func == BCAST_FM ? r[7] : (uint16_t)(r[6] << 8 | r[7]);
    return true;
}

static void start_tune(uint32_t now)
{
    uint8_t c[6] = { si.func == BCAST_FM ? 0x20 : 0x40, 0, (uint8_t)(si.want_f >> 8), (uint8_t)si.want_f,
                     (uint8_t)(si.antcap >> 8), (uint8_t)si.antcap }, st;
    si.retune = false;
    if (si.func == BCAST_FM) c[4] = 0;                  /* FM: one byte, 0 = the chip tunes its own capacitor */
    if (!cmd(c, si.func == BCAST_FM ? 5 : 6, &st, 1)) {
        if (si.err == E_ERRBIT) return;                 /* a frequency the chip will not take: stay where it is */
        fail();
        return;
    }
    si.state = ST_TUNE;
    si.t_next = now + 20;
    si.t_deadline = now + TUNE_MS;
}

static void poll(void)
{
    uint32_t now = board_ticks;
    uint8_t st;
    bool ok;
    if (now == si.t_poll) return;                       /* at most one bus transaction per millisecond */
    si.t_poll = now;

    switch (si.state) {
    case ST_OFF:
        if (!si.want_on) return;
        rail(true);
        si.err = E_NONE;
        si.repowered = false;
        si.t_next = now + RAIL_MS;
        si.state = ST_RAIL;
        return;

    case ST_MANUAL:
        return;

    case ST_FAULT:
        if (!si.want_on) { rail(false); si.state = ST_OFF; }
        return;

    case ST_RAIL:
        if (!si.want_on) { rail(false); si.state = ST_OFF; return; }
        if ((int32_t)(now - si.t_next) < 0) return;
        if (!probe()) { fail(); return; }
        power_up(now);
        return;

    case ST_BOOT:
        if ((int32_t)(now - si.t_next) < 0) return;
        si.t_next = now + 5;
        if (!bus_read(si.addr, &st, 1)) { fail(); return; }
        si.last_status = st;
        if (!(st & 0x80)) {
            if ((int32_t)(now - si.t_deadline) >= 0) { si.err = E_CTS; fail(); }
            return;
        }
        if (st & 0x40) {                                /* refused: it was already up. Down, and once more. */
            static const uint8_t down[1] = { 0x11 };
            if (si.repowered) { si.err = E_ERRBIT; fail(); return; }
            si.repowered = true;
            bus_write(si.addr, down, 1);
            si.state = ST_SWITCH;
            si.t_next = now + SWITCH_MS;
            return;
        }
        si.t_up = now;
        si.state = ST_CONFIG;
        si.step = 0;
        st = 0x10;
        if (!cmd(&st, 1, si.rev, 9)) { fail(); return; }
        si.t_next = now + 1;
        return;

    case ST_CONFIG:
        if ((int32_t)(now - si.t_next) < 0) return;
        while (si.step < NCFG && cfg[si.step].func != 2 && cfg[si.step].func != si.func) si.step++;
        if (si.step < NCFG) ok = cmd(cfg[si.step].b, cfg[si.step].n, &st, 1);
        else if (si.step == NCFG) ok = set_prop(0x4000, si.volume);
        else { si.state = ST_SETTLE; return; }
        if (!ok) { fail(); return; }
        si.step++;
        si.t_next = now + PROP_MS;
        return;

    case ST_SETTLE:
        if (now - si.t_up < SETTLE_MS) return;
        si.state = ST_IDLE;
        if (si.want_f) si.retune = true;
        console_printf("# si: up at 0x%02x as %s, part Si47%02u firmware %c.%c chip rev %c\r\n", si.addr,
                       si.func == BCAST_FM ? "FM" : "AM", si.rev[1], si.rev[2] >= ' ' ? si.rev[2] : '?',
                       si.rev[3] >= ' ' ? si.rev[3] : '?', si.rev[8] >= ' ' ? si.rev[8] : '?');
        return;

    case ST_IDLE:
        if (!si.want_on || si.want_mode != si.func) {
            static const uint8_t down[1] = { 0x11 };
            if (!si.want_on) speaker(false);
            si.ready = false;
            si.seek_dir = 0;
            si.seek_active = si.seek_stop = false;
            ok = cmd(down, 1, &st, 1);
            si.state = si.want_on ? ST_SWITCH : ST_DOWN;
            if (!ok && si.want_on) { fail(); return; }
            si.t_next = now + SWITCH_MS;
            return;
        }
        if (si.retune) { start_tune(now); return; }
        if (si.seek_dir) { si.state = ST_SEEKCFG; si.step = 0; si.seek_active = true; si.t_next = now; return; }
        if (scan.active) scan_next();
        return;

    case ST_TUNE:
        if ((int32_t)(now - si.t_next) < 0) return;
        si.t_next = now + 5;
        st = 0x14;                                      /* GET_INT_STATUS: bit 0 of the status = tune complete */
        if (!cmd(&st, 1, &st, 1)) { fail(); return; }
        if (!(st & 0x01)) {
            if ((int32_t)(now - si.t_deadline) < 0) return;
            if (!si.seek_active) { si.err = E_STC; fail(); return; }
            /* a cancelled seek: wherever the chip stopped will do */
        }
        if (!tune_status(1)) { fail(); return; }
        si.state = ST_IDLE;
        si.ready = true;
        if (si.seek_active) {                           /* (a seek asked for during a plain tune still stands) */
            si.seek_active = false;
            si.seek_dir = 0;
            if (!si.retune) si.want_f = si.cur_f;       /* the seek chose the frequency */
        }
        if (scan.active) scan_record();
        else if (si.want_on) speaker(true);
        if (si.report && !si.retune) {
            char f[10];
            si.report = false;
            fmt_f(f, sizeof f, si.cur_f, si.func);
            console_printf("# si: tuned %s %s rssi=%u dBuV snr=%u dB valid=%d\r\n", si.func == BCAST_FM ? "fm" : "am", f,
                           si.rssi, si.snr, si.flags & 1);
        }
        return;

    case ST_SEEKCFG: {
        uint16_t base = si.func == BCAST_FM ? 0x1400 : 0x3400;
        if ((int32_t)(now - si.t_next) < 0) return;
        if (si.step < 3) {                              /* band bottom, band top, channel spacing */
            ok = set_prop((uint16_t)(base + si.step), si.step == 0 ? si.seek_lo : si.step == 1 ? si.seek_hi : si.seek_step);
            si.t_next = now + PROP_MS;
            si.step++;
        } else {
            uint8_t c[6] = { si.func == BCAST_FM ? 0x21 : 0x41, (uint8_t)((si.seek_dir > 0 ? 0x08 : 0) | 0x04), 0, 0,
                             (uint8_t)(si.antcap >> 8), (uint8_t)si.antcap };
            ok = cmd(c, si.func == BCAST_FM ? 2 : 6, &st, 1);
            si.state = ST_SEEK;
            si.t_next = now + 50;
            si.t_deadline = now + SEEK_MS;
        }
        if (!ok) fail();
        return;
    }

    case ST_SEEK:
        if (si.seek_stop || si.retune || !si.want_on || (int32_t)(now - si.t_deadline) >= 0) {
            if (!tune_status(2)) { fail(); return; }    /* cancel; the chip then reports the tune complete */
            si.seek_stop = false;
            si.state = ST_TUNE;
            si.t_next = now + 5;
            si.t_deadline = now + 300;
            return;
        }
        if ((int32_t)(now - si.t_next) < 0) return;
        si.t_next = now + 50;
        if (!tune_status(0)) { fail(); return; }        /* where it has got to */
        if (si.last_status & 0x01) { si.state = ST_TUNE; si.t_next = now; si.t_deadline = now + TUNE_MS; }
        return;

    case ST_SWITCH:
        if ((int32_t)(now - si.t_next) < 0) return;
        if (!si.want_on) { si.state = ST_DOWN; si.t_next = now; return; }
        power_up(now);
        return;

    case ST_DOWN:
        if ((int32_t)(now - si.t_next) < 0) return;
        rail(false);
        si.state = ST_OFF;
        return;
    }
}

/* ---------------- HAL ---------------- */
void hal_bcast_power(bool on)
{
    si.want_on = on;
    if (!on) {
        scan.active = false;
        si.seek_dir = 0;
        si.report = false;
        speaker(false);
        if (si.state == ST_MANUAL) { rail(false); si.state = ST_OFF; }
    } else if (si.state == ST_FAULT || si.state == ST_MANUAL) {     /* try again from the address probe */
        si.repowered = false;
        si.state = ST_RAIL;
        si.t_next = board_ticks;
    }
}

bool hal_bcast_tune(uint32_t hz, int mode)
{
    uint32_t f = mode == BCAST_FM ? hz / 10000u : hz / 1000u;
    if (mode == BCAST_FM ? f < 6400 || f > 10800 : f < 149 || f > 30000) return false;
    si.want_mode = (uint8_t)(mode == BCAST_FM ? BCAST_FM : BCAST_AM);
    si.want_f = (uint16_t)f;
    si.retune = true;
    si.seek_dir = 0;
    return true;
}

bool hal_bcast_seek(int dir, uint32_t lo_hz, uint32_t hi_hz, uint32_t step_hz)
{
    uint32_t unit = si.want_mode == BCAST_FM ? 10000u : 1000u;
    if (!si.want_on || si.state == ST_FAULT || si.state == ST_MANUAL || step_hz < unit) return false;
    si.seek_lo = (uint16_t)(lo_hz / unit);
    si.seek_hi = (uint16_t)(hi_hz / unit);
    si.seek_step = (uint16_t)(step_hz / unit);
    si.seek_stop = false;
    si.seek_dir = (int8_t)(dir > 0 ? 1 : -1);
    return true;
}

void hal_bcast_seek_stop(void)
{
    if (si.seek_active) si.seek_stop = true;
    else si.seek_dir = 0;                               /* not started yet */
}

int hal_bcast_state(uint32_t *hz)
{
    poll();
    bool pending = si.retune || si.want_mode != si.func;
    bool seeking = si.seek_dir && !pending;
    bool settled = si.state == ST_IDLE && si.ready && !pending;
    /* where the chip is while it seeks or sits still; where it is going while it tunes */
    if (hz) *hz = seeking || settled ? si.cur_f * (si.func == BCAST_FM ? 10000u : 1000u)
                                     : si.want_f * (si.want_mode == BCAST_FM ? 10000u : 1000u);
    if (si.state == ST_FAULT) return BCAST_FAULT;
    if (!si.want_on && (si.state == ST_OFF || si.state == ST_MANUAL)) return BCAST_OFF;
    if (seeking) return BCAST_SEEKING;
    return settled && !scan.active && si.want_on ? BCAST_READY : BCAST_BUSY;
}

bool hal_bcast_status(int *rssi_dbuv, int *snr_db, bool *valid, bool *stereo)
{
    uint8_t c[2] = { si.func == BCAST_FM ? 0x23 : 0x43, 0x01 }, r[8];
    if (si.state != ST_IDLE || !si.ready) return false;
    if (!cmd(c, 2, r, si.func == BCAST_FM ? 8 : 6)) {
        if (si.err == E_ADDR || si.err == E_BUS) fail();    /* the chip has gone */
        return false;
    }
    *valid = r[2] & 1;
    *stereo = si.func == BCAST_FM && (r[3] & 0x80);
    *rssi_dbuv = r[4];
    *snr_db = r[5];
    return true;
}

void hal_bcast_volume(int vol)
{
    si.volume = (uint8_t)(vol < 0 ? 0 : vol > 63 ? 63 : vol);
    if (si.state == ST_IDLE) set_prop(0x4000, si.volume);
}

const char *hal_bcast_fault(void)
{
    static const char *const text[] = { "", "CHIP BUS STUCK", "NO ANSWER FROM CHIP", "CHIP BUS ERROR", "CHIP NOT READY",
                                        "CHIP REFUSED COMMAND", "CHIP WILL NOT TUNE" };
    return si.state == ST_FAULT ? text[si.err] : "";
}

/* ---------------- console ----------------
 * si                      state, chip revision, last status byte, I2C error count, pins
 * si on | off             power the chip up (as FM unless told otherwise) / down
 * si fm <MHz>             tune FM: 101.1, 1011 or 10110 all mean 101.1 MHz
 * si am <kHz>             tune AM / shortwave
 * si rsq                  live signal: RSSI dBuV, SNR dB, valid, AFC rail, pilot / blend, capacitor
 * si scan fm | mw         step across the band and list the strongest channels (takes 10-20 s;
 *                         "si scan" alone shows progress and the last result)
 * si seek up | down | stop
 * si raw [hex bytes]      send a raw command and print the reply ("si raw" alone: read the reply again)
 * si rail on | off        supply and bus only, no commands: for probing with "si raw"
 * si prop <hex> [<hex>]   read or write a property
 * si cap <n>              AM antenna capacitor (0 = automatic, 1 = shortwave setting, up to 6143)
 * si vol <0-63>
 * si path <0-3>           experiment: bit 0 = PC3, bit 1 = PC4 (stock has both low while it plays)
 * Power-up, tune and scan results arrive a moment later as "# si: ..." lines. */
static int hex_bytes(const char *p, uint8_t *out, int max)
{
    int n = 0;
    for (;;) {
        char *end;
        while (*p == ' ') p++;
        if (!*p) return n;
        unsigned long v = strtoul(p, &end, 16);
        if (end == p || v > 0xFF || n >= max) return -1;
        out[n++] = (uint8_t)v;
        p = end;
    }
}

static const char *why_not_idle(void)
{
    return si.state == ST_OFF ? "err chip is off: si on\r\n" : si.state == ST_FAULT ? "err chip fault: see si\r\n"
                                                             : "err busy, try again (see si)\r\n";
}

static void want_tune(int mode, uint32_t f)
{
    si.want_on = true;
    if (si.state == ST_FAULT || si.state == ST_MANUAL) hal_bcast_power(true);
    si.want_mode = (uint8_t)mode;
    si.want_f = (uint16_t)f;
    si.retune = true;
    si.seek_dir = 0;
    si.report = true;
}

bool si4732_console(char *line)
{
    const char *a = line + 2;
    char f[10], text[140];
    uint8_t b[9], r[9];
    if (strncmp(line, "si", 2) || (line[2] && line[2] != ' ')) return false;
    while (*a == ' ') a++;

    if (!*a) {
        bool up = si.rev[0] & 0x80;
        fmt_f(f, sizeof f, si.cur_f, si.func);
        text[0] = 0;
        if (si.state == ST_FAULT) fault_text(text, sizeof text);
        console_printf("ok state=%s want_on=%d addr=%02x mode=%s freq=%s part=Si47%02u fw=%c.%c patch=%02x%02x chiprev=%c "
                       "status=%02x lastcmd=%02x i2cerr=%u err=%s | pc5=%d pc4=%d pc3=%d pf8=%d scl=%d sda=%d%s%s\r\n",
                       st_name[si.state], si.want_on, si.addr, si.func == BCAST_FM ? "fm" : "am", f, si.rev[1],
                       up && si.rev[2] >= ' ' ? si.rev[2] : '?', up && si.rev[3] >= ' ' ? si.rev[3] : '?', si.rev[4], si.rev[5],
                       up && si.rev[8] >= ' ' ? si.rev[8] : '?', si.last_status, si.last_cmd, si.i2c_errors, err_name[si.err],
                       gpio_output_data_bit_read(SI_PORT, PWR_PIN) == SET, gpio_output_data_bit_read(SI_PORT, GPIO_PINS_4) == SET,
                       gpio_output_data_bit_read(SI_PORT, GPIO_PINS_3) == SET, gpio_output_data_bit_read(GPIOF, GPIO_PINS_8) == SET,
                       scl_in(), sda_in(), text[0] ? " | " : "", text);
    } else if (!strcmp(a, "on")) {
        hal_bcast_power(true);
        console_printf("ok powering up: PC5 high, 100 ms, POWER_UP; result follows as '# si: up ...' or '# si: FAULT ...'\r\n");
    } else if (!strcmp(a, "off")) {
        hal_bcast_power(false);
        console_printf("ok powering down\r\n");
    } else if (!strncmp(a, "fm ", 3)) {
        char *end;
        uint32_t v = (uint32_t)strtoul(a + 3, &end, 10), frac = 0;
        if (*end == '.') {                              /* MHz with up to two decimals */
            if (end[1] >= '0' && end[1] <= '9') frac = (uint32_t)(end[1] - '0') * 10u;
            if (frac <= 90 && end[1] && end[2] >= '0' && end[2] <= '9') frac += (uint32_t)(end[2] - '0');
            v = v * 100u + frac;
        } else if (v <= 108) v *= 100u;                 /* whole MHz */
        else if (v <= 1080) v *= 10u;                   /* tenths */
        if (v < 6400 || v > 10800) { console_printf("err fm 64-108 MHz: si fm 101.1\r\n"); return true; }
        want_tune(BCAST_FM, v);
        console_printf("ok tuning fm %lu.%02lu MHz; result follows as '# si: tuned ...'\r\n", (unsigned long)(v / 100), (unsigned long)(v % 100));
    } else if (!strncmp(a, "am ", 3)) {
        uint32_t v = (uint32_t)strtoul(a + 3, 0, 10);
        if (v < 149 || v > 30000) { console_printf("err am 149-30000 kHz: si am 1010\r\n"); return true; }
        want_tune(BCAST_AM, v);
        console_printf("ok tuning am %lu kHz; result follows as '# si: tuned ...'\r\n", (unsigned long)v);
    } else if (!strcmp(a, "rsq")) {
        uint8_t c[2] = { si.func == BCAST_FM ? 0x23 : 0x43, 0x01 };
        if (si.state != ST_IDLE || !si.ready) { console_printf("%s", si.state == ST_IDLE ? "err not tuned: si fm 101.1\r\n" : why_not_idle()); return true; }
        memset(r, 0, sizeof r);
        if (!cmd(c, 2, r, si.func == BCAST_FM ? 8 : 6) || !tune_status(0)) {
            console_printf("err rsq: %s (status %02x)\r\n", err_name[si.err], si.last_status);
            return true;
        }
        fmt_f(f, sizeof f, si.cur_f, si.func);
        if (si.func == BCAST_FM)
            console_printf("ok fm %s MHz rssi=%u dBuV snr=%u dB valid=%d afcrail=%d softmute=%d pilot=%d blend=%u%% multipath=%u "
                           "offset=%d kHz antcap=%u\r\n", f, r[4], r[5], r[2] & 1, (r[2] >> 1) & 1, (r[2] >> 3) & 1, r[3] >> 7,
                           r[3] & 0x7F, r[6], (int8_t)r[7], si.antcap_read);
        else
            console_printf("ok am %s kHz rssi=%u dBuV snr=%u dB valid=%d afcrail=%d softmute=%d antcap=%u (set %u)\r\n", f, r[4],
                           r[5], r[2] & 1, (r[2] >> 1) & 1, (r[2] >> 3) & 1, si.antcap_read, si.antcap);
    } else if (!strcmp(a, "scan")) {
        scan_report("ok");
    } else if (!strcmp(a, "scan fm") || !strcmp(a, "scan mw")) {
        bool fm = a[5] == 'f';
        if (scan.active) { console_printf("err scan already running: si scan\r\n"); return true; }
        memset(&scan, 0, sizeof scan);
        scan.mode = fm ? BCAST_FM : BCAST_AM;
        scan.lo = fm ? 8750 : 530;
        scan.hi = fm ? 10800 : 1710;
        scan.step = 10;
        scan.next = scan.lo;
        scan.floor = 255;
        if (si.ready) { scan.back_f = si.cur_f; scan.back_mode = si.func; }
        scan.active = true;
        si.want_on = true;
        if (si.state == ST_FAULT || si.state == ST_MANUAL) hal_bcast_power(true);
        speaker(false);                                 /* 200 channels of half a syllable each */
        console_printf("ok scanning %s, %u channels, about %u s; result follows as '# si: scan ...' (progress: si scan)\r\n",
                       fm ? "fm 87.5-108.0 MHz" : "mw 530-1710 kHz", (unsigned)((scan.hi - scan.lo) / scan.step + 1), fm ? 20 : 12);
    } else if (!strncmp(a, "seek ", 5)) {
        bool fm = si.func == BCAST_FM;
        if (!strcmp(a + 5, "stop")) hal_bcast_seek_stop();
        else if (si.state != ST_IDLE || !si.ready) { console_printf("%s", why_not_idle()); return true; }
        else if (fm) hal_bcast_seek(a[5] == 'u' ? 1 : -1, 87500000u, 108000000u, 100000u);
        else if (si.cur_f < 1800) hal_bcast_seek(a[5] == 'u' ? 1 : -1, 530000u, 1710000u, 10000u);
        else hal_bcast_seek(a[5] == 'u' ? 1 : -1, 2300000u, 26100000u, 5000u);
        si.report = true;
        console_printf("ok seek; result follows as '# si: tuned ...'\r\n");
    } else if (!strncmp(a, "raw", 3) && (!a[3] || a[3] == ' ')) {
        int n = hex_bytes(a + 3, b, 8);
        uint8_t st = 0;
        if (n < 0) { console_printf("err si raw <up to 8 hex bytes>\r\n"); return true; }
        if (si.state == ST_OFF) { console_printf("err supply is off: 'si rail on' (supply and bus only) or 'si on'\r\n"); return true; }
        if (si.state != ST_IDLE && si.state != ST_MANUAL && si.state != ST_FAULT) { console_printf("%s", why_not_idle()); return true; }
        if (!si.addr && !probe()) {
            console_printf("err no ACK at I2C address 0x11 or 0x63 (pc5=%d scl=%d sda=%d)\r\n",
                           gpio_output_data_bit_read(SI_PORT, PWR_PIN) == SET, scl_in(), sda_in());
            return true;
        }
        if (n && !bus_write(si.addr, b, n)) { console_printf("err write to 0x%02x: %s\r\n", si.addr, err_name[si.err]); return true; }
        if (n) si.last_cmd = b[0];
        memset(r, 0, sizeof r);
        for (int i = 0; i < 12 && !(st & 0x80); i++) {
            for (int k = 0; k < 10; k++) half_bit();
            if (!bus_read(si.addr, &st, 1)) { console_printf("err read from 0x%02x: %s\r\n", si.addr, err_name[si.err]); return true; }
        }
        si.last_status = st;
        if (!bus_read(si.addr, r, 9)) { console_printf("err read from 0x%02x: %s\r\n", si.addr, err_name[si.err]); return true; }
        console_printf("ok addr=%02x sent=%d cts=%d err=%d reply=%02x %02x %02x %02x %02x %02x %02x %02x %02x%s\r\n", si.addr, n,
                       r[0] >> 7, (r[0] >> 6) & 1, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8],
                       r[0] & 0x80 ? "" : " (still busy: 'si raw' alone reads again; POWER_UP takes 110 ms)");
    } else if (!strcmp(a, "rail on") || !strcmp(a, "rail off")) {
        bool on = a[6] == 'n';
        if (si.state != ST_OFF && si.state != ST_MANUAL && si.state != ST_FAULT) { console_printf("err chip is running: si off first\r\n"); return true; }
        si.want_on = false;
        rail(on);
        si.addr = 0;
        si.state = on ? ST_MANUAL : ST_OFF;
        console_printf("ok pc5=%d scl=%d sda=%d (%s)\r\n", on, scl_in(), sda_in(),
                       on ? "wait 100 ms, then e.g. 'si raw' to read the status byte" : "supply off");
    } else if (!strncmp(a, "prop ", 5)) {
        int n = 0;
        char *end;
        unsigned long prop = strtoul(a + 5, &end, 16), value = 0;
        while (*end == ' ') end++;
        if (*end) { value = strtoul(end, 0, 16); n = 1; }
        if (si.state != ST_IDLE) { console_printf("%s", why_not_idle()); return true; }
        b[0] = 0x13; b[1] = 0; b[2] = (uint8_t)(prop >> 8); b[3] = (uint8_t)prop;
        if ((n && !set_prop((uint16_t)prop, (uint16_t)value)) || (!n && !cmd(b, 4, r, 4))) {
            console_printf("err property %04lx: %s (status %02x)\r\n", prop, err_name[si.err], si.last_status);
            return true;
        }
        if (n) console_printf("ok %04lx set to %04lx\r\n", prop, value);
        else console_printf("ok %04lx=%02x%02x\r\n", prop, r[2], r[3]);
    } else if (!strncmp(a, "cap ", 4)) {
        unsigned long v = strtoul(a + 4, 0, 10);
        if (v > 6143) { console_printf("err cap 0-6143\r\n"); return true; }
        si.antcap = (uint16_t)v;
        if (si.ready && si.func == BCAST_AM) { si.want_f = si.cur_f; si.retune = true; si.report = true; }
        console_printf("ok am antenna capacitor %lu%s\r\n", v, v ? "" : " (automatic)");
    } else if (!strncmp(a, "vol ", 4)) {
        hal_bcast_volume(atoi(a + 4));
        console_printf("ok volume %u\r\n", si.volume);
    } else if (!strncmp(a, "path ", 5)) {
        int v = atoi(a + 5) & 3;
        if (si.state == ST_OFF) { console_printf("%s", why_not_idle()); return true; }
        gpio_bits_reset(SI_PORT, PATH_PINS);
        if (v & 1) gpio_bits_set(SI_PORT, GPIO_PINS_3);
        if (v & 2) gpio_bits_set(SI_PORT, GPIO_PINS_4);
        console_printf("ok pc3=%d pc4=%d (both go low again at si off)\r\n", v & 1, v >> 1);
    } else {
        console_printf("err si [on|off|fm <MHz>|am <kHz>|rsq|scan [fm|mw]|seek up|down|stop|raw <hex..>|rail on|off|"
                       "prop <hex> [<hex>]|cap <n>|vol <n>|path <0-3>]\r\n");
    }
    return true;
}
