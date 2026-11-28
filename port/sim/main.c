/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Mac simulator: the portable core running against a window (SDL2), the keyboard, a file-backed
 * storage region and a pseudo-terminal that stands in for the programming cable.
 *
 *   sim [--headless] [--store FILE] [--wav FILE]
 *
 * Keys: 0-9, "," = *, "." = #, Return/G = green bar, Backspace/R = red bar, arrows = rocker,
 *       M = side key 1 (monitor), S = side key 2 (scan), T = top button, Space = PTT.
 * Extra console commands: shot FILE.bmp | rx MHZ [DBM] | rx off | batt PCT | quit
 */
#define _XOPEN_SOURCE 600
#define _DARWIN_C_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>
#ifndef SIM_NO_SDL
#include <SDL.h>
#endif
#include "app.h"
#include "audio.h"
#include "console.h"
#include "txband.h"

static uint16_t fb[LCD_W * LCD_H];
static bool fb_dirty = true, headless, running = true;
static uint8_t store[HAL_STORE_SIZE];
static const char *store_path = "build/sim_store.bin";
static FILE *wav;
static uint32_t wav_samples;
static int pty_fd = -1, pty_slave = -1;
static uint32_t keys_down;
static hal_rx_t tuned;
static double carrier_hz;
static int carrier_dbm = -80, battery = 82, battery_dv = 80;
static bool audio_clock, sdl_audio;
void sim_p25_pcm_mix(int16_t *out, int n);   /* sim_stream.c */
void sim_p25_pcm_pump(void);
uint32_t sim_tuned_hz(void);
static uint32_t audio_last_ms;
static int backlight = 255;

/* ---------------- display ---------------- */
void hal_lcd_fill(int x, int y, int w, int h, uint16_t c)
{
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++) fb[yy * LCD_W + xx] = c;
    fb_dirty = true;
}

void hal_lcd_blit(int x, int y, int w, int h, const uint16_t *px)
{
    for (int yy = 0; yy < h; yy++) memcpy(&fb[(y + yy) * LCD_W + x], px + yy * w, (size_t)w * 2);
    fb_dirty = true;
}

void hal_backlight(uint8_t level) { backlight = level; fb_dirty = true; }
static bool led_g, led_r;
void hal_led(bool green, bool red) { led_g = green; led_r = red; fb_dirty = true; }

static bool save_bmp(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    uint32_t size = 54 + LCD_W * LCD_H * 3;
    uint8_t h[54] = { 'B', 'M', (uint8_t)size, (uint8_t)(size >> 8), (uint8_t)(size >> 16), 0, 0, 0, 0, 0, 54, 0, 0, 0,
                      40, 0, 0, 0, LCD_W, 0, 0, 0, (uint8_t)LCD_H, (uint8_t)(LCD_H >> 8), 0, 0, 1, 0, 24, 0 };
    fwrite(h, 1, 54, f);
    for (int y = LCD_H - 1; y >= 0; y--)
        for (int x = 0; x < LCD_W; x++) {
            uint16_t p = fb[y * LCD_W + x];
            uint8_t bgr[3] = { (uint8_t)((p & 31) << 3), (uint8_t)(((p >> 5) & 63) << 2), (uint8_t)((p >> 11) << 3) };
            fwrite(bgr, 1, 3, f);
        }
    fclose(f);
    return true;
}

/* ---------------- time ---------------- */
uint32_t hal_millis(void)
{
    struct timeval tv;
    gettimeofday(&tv, 0);
    return (uint32_t)(tv.tv_sec * 1000 + tv.tv_usec / 1000);
}

/* ---------------- keys ---------------- */
uint32_t hal_keys(void) { return keys_down; }

/* ---------------- transmitter (simulated: it only records what was asked) ---------------- */
static hal_tx_t sim_tx;
static bool sim_tx_on;
static uint32_t sim_tx_count;
bool hal_tx_start(const hal_tx_t *t)
{
    int band = txband_of(t->freq_hz);                                       /* the port's own check, as on the radio */
    if (band == TXB_NONE || t->power > txband_max_power(band) || (txband_narrow(band) && t->mod != MOD_NFM)) return false;
    if (!(keys_down >> K_PTT & 1)) return false;                             /* ... and the key itself */
    sim_tx = *t;
    sim_tx_on = true;
    sim_tx_count++;
    return true;
}
void hal_tx_stop(void) { sim_tx_on = false; }
bool hal_tx_on(void) { return sim_tx_on; }

/* ---------------- receiver (simulated carrier) ---------------- */
bool hal_radio_tune(const hal_rx_t *rx)
{
    if (sim_tx_on) return false;
    tuned = *rx;
    return (rx->freq_hz >= 18000000u && rx->freq_hz < 660000000u) || (rx->freq_hz >= 760000000u && rx->freq_hz < 1300000000u);
}

static bool on_carrier(void)
{
    double d = carrier_hz - tuned.freq_hz;
    return carrier_hz > 0 && d > -3000 && d < 3000;
}

uint32_t sim_tuned_hz(void) { return tuned.freq_hz; }
int  hal_radio_relay_side(uint32_t freq_hz) { return freq_hz < 64000000u || freq_hz >= 760000000u; }
void hal_radio_quality(int *noise, int *floor) { *noise = on_carrier() ? 30 : 74; *floor = 74; }
bool hal_radio_carrier(void) { return on_carrier(); }
bool hal_radio_signal(void) { return on_carrier(); }
int  hal_radio_rssi(void) { return on_carrier() ? carrier_dbm : -124; }
void hal_radio_audio(bool on) { (void)on; }

/* ---------------- sound ---------------- */
void hal_audio_clock(bool on)
{
    audio_clock = on;
    audio_last_ms = hal_millis();
}

static void wav_header(void)
{
    uint32_t bytes = wav_samples * 2, rate = SOUND_RATE, byte_rate = rate * 2, riff = 36 + bytes;
    uint8_t h[44] = "RIFF";
    memcpy(h + 4, &riff, 4); memcpy(h + 8, "WAVEfmt ", 8);
    uint32_t sixteen = 16; uint16_t pcm = 1, ch = 1, align = 2, bits = 16;
    memcpy(h + 16, &sixteen, 4); memcpy(h + 20, &pcm, 2); memcpy(h + 22, &ch, 2); memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &byte_rate, 4); memcpy(h + 32, &align, 2); memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &bytes, 4);
    fseek(wav, 0, SEEK_SET);
    fwrite(h, 1, 44, wav);
    fseek(wav, 0, SEEK_END);
}

/* Without an SDL audio device the main loop plays the part of the sample clock. */
static void audio_pump(void)
{
    if (sdl_audio || !audio_clock) return;
    uint32_t now = hal_millis(), n = (now - audio_last_ms) * SOUND_RATE / 1000;
    if (!n) return;
    audio_last_ms = now;
    while (n--) {
        int16_t s = audio_next_sample();
        if (wav) { fwrite(&s, 2, 1, wav); wav_samples++; }
    }
}

#ifndef SIM_NO_SDL
static void sdl_audio_cb(void *user, Uint8 *stream, int len)
{
    (void)user;
    int16_t *out = (int16_t *)stream;
    for (int i = 0; i < len / 2; i++) out[i] = audio_clock ? audio_next_sample() : 0;
    sim_p25_pcm_mix(out, len / 2);                         /* decoded P25 voice: the same 8 kHz */
}
#endif

/* ---------------- storage ---------------- */
static void store_save(void)
{
    FILE *f = fopen(store_path, "wb");
    if (f) { fwrite(store, 1, sizeof store, f); fclose(f); }
}

bool hal_store_read(uint32_t off, void *buf, size_t n)
{
    if (off + n > sizeof store) return false;
    memcpy(buf, store + off, n);
    return true;
}

/* The simulated SPI flash: erased everywhere but our region, which is the store, where it is on the radio;
 * the first bytes carry a calibration header's magic (0x9A) so that a backup of it looks like a radio's. */
bool hal_flash_read(uint32_t addr, void *buf, size_t n)
{
    if (addr > HAL_FLASH_SIZE || n > HAL_FLASH_SIZE - addr) return false;
    uint8_t *out = buf;
    for (size_t i = 0; i < n; i++) {
        uint32_t a = addr + (uint32_t)i;
        out[i] = a >= HAL_STORE_BASE && a < HAL_STORE_BASE + sizeof store ? store[a - HAL_STORE_BASE] : a == 0 ? 0x9A : 0xFF;
    }
    return true;
}

bool hal_store_erase(uint32_t off, size_t n)
{
    if (off % HAL_STORE_SECTOR || n % HAL_STORE_SECTOR || off + n > sizeof store) return false;
    memset(store + off, 0xFF, n);
    store_save();
    return true;
}

bool hal_store_write(uint32_t off, const void *buf, size_t n)
{
    if (off + n > sizeof store) return false;
    for (size_t i = 0; i < n; i++) store[off + i] &= ((const uint8_t *)buf)[i];   /* NOR flash: bits only clear */
    store_save();
    return true;
}

/* ---------------- console transport: pty (+ stdin/stdout when headless) ---------------- */
/* SIM_LOOPBACK=1: what the radio sends also comes back to it, as with a USB charger on the socket (it joins
 * the two data pins). A 512-byte ring, as on the radio; what does not fit is lost. */
static uint8_t  loop_buf[512];
static unsigned loop_head, loop_tail;
static int      loopback = -1;

static bool loop_on(void)
{
    if (loopback < 0) { const char *e = getenv("SIM_LOOPBACK"); loopback = e && *e == '1'; }
    return loopback;
}

int hal_uart_read(uint8_t *buf, int max)
{
    if (loop_on() && loop_tail != loop_head) {
        int k = 0;
        while (k < max && loop_tail != loop_head) { buf[k++] = loop_buf[loop_tail]; loop_tail = (loop_tail + 1) % sizeof loop_buf; }
        return k;
    }
    ssize_t n = read(pty_fd, buf, (size_t)max);
    if (n > 0) return (int)n;
    if (headless) {
        n = read(STDIN_FILENO, buf, (size_t)max);
        if (n > 0) return (int)n;
    }
    return 0;
}

void hal_uart_write(const void *buf, int n)
{
    if (loop_on())
        for (int i = 0; i < n; i++) {
            unsigned next = (loop_head + 1) % sizeof loop_buf;
            if (next != loop_tail) { loop_buf[loop_head] = ((const uint8_t *)buf)[i]; loop_head = next; }
        }
    if (write(pty_fd, buf, (size_t)n) < 0) { /* nobody is listening */ }
    if (headless) { fwrite(buf, 1, (size_t)n, stdout); fflush(stdout); }
}

static void pty_open(void)
{
    struct termios t;
    pty_fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (pty_fd < 0 || grantpt(pty_fd) || unlockpt(pty_fd)) { perror("pty"); exit(1); }
    pty_slave = open(ptsname(pty_fd), O_RDWR | O_NOCTTY);      /* held open so the master never sees a hang-up */
    tcgetattr(pty_slave, &t);
    cfmakeraw(&t);
    tcsetattr(pty_slave, TCSANOW, &t);
    fcntl(pty_fd, F_SETFL, O_NONBLOCK);
    if (headless) fcntl(STDIN_FILENO, F_SETFL, O_NONBLOCK);
    fprintf(stderr, "console port: %s\n", ptsname(pty_fd));
    FILE *f = fopen("build/sim_port", "w");
    if (f) { fprintf(f, "%s\n", ptsname(pty_fd)); fclose(f); }
}

/* ---------------- misc ---------------- */
int hal_battery_pct(void) { return battery; }
int hal_battery_dv(void) { return battery_dv; }
const char *hal_name(void) { return "sim"; }

bool sim_hw_console(char *line);              /* sim_hw.c */
bool sim_bcast_console(char *line);           /* sim_bcast.c */
bool sim_stream_console(char *line);          /* sim_stream.c */

bool hal_console_ext(char *line)
{
    if (sim_hw_console(line) || sim_bcast_console(line)) return true;
    if (sim_stream_console(line)) return true;
    if (!strncmp(line, "shot ", 5)) {
        console_printf(save_bmp(line + 5) ? "ok\r\n" : "err cannot write\r\n");
    } else if (!strcmp(line, "rx off")) {
        carrier_hz = 0;
        console_printf("ok\r\n");
    } else if (!strncmp(line, "rx ", 3)) {
        char *p;
        carrier_hz = strtod(line + 3, &p) * 1e6;
        if (*p) carrier_dbm = atoi(p);
        console_printf("ok\r\n");
    } else if (!strcmp(line, "ptt 1") || !strcmp(line, "ptt 0")) {   /* the push-to-talk key itself (tx.c reads hal_keys) */
        if (line[4] == '1') keys_down |= 1u << K_PTT; else keys_down &= ~(1u << K_PTT);
        console_printf("ok\r\n");
    } else if (!strcmp(line, "simtx") || !strcmp(line, "simtx drop")) {   /* what the transmitter was asked to do */
        if (line[5]) sim_tx_on = false;                                  /* "drop": the port's guard ends it */
        console_printf("ok simtx on=%d freq=%lu tone=%04x mod=%u power=%u count=%lu\r\n", sim_tx_on, (unsigned long)sim_tx.freq_hz,
                       sim_tx.tone, sim_tx.mod, sim_tx.power, (unsigned long)sim_tx_count);
    } else if (!strncmp(line, "battv ", 6)) {                      /* the pack's voltage, tenths of a volt */
        battery_dv = atoi(line + 6);
        battery = (battery_dv - 64) * 100 / 20;
        battery = battery < 0 ? 0 : battery > 100 ? 100 : battery;
        app_changed |= CH_STATUS;
        console_printf("ok\r\n");
    } else if (!strncmp(line, "batt ", 5)) {
        battery = atoi(line + 5);
        battery_dv = 64 + battery / 5;
        app_changed |= CH_STATUS;
        console_printf("ok\r\n");
    } else if (!strcmp(line, "light")) {          /* report the backlight level */
        console_printf("ok backlight=%d\r\n", backlight);
    } else if (!strcmp(line, "quit")) {
        running = false;
        console_printf("ok\r\n");
    } else {
        return false;
    }
    return true;
}

/* ---------------- window ---------------- */
#ifndef SIM_NO_SDL
#define SCALE 2
static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static uint32_t last_present;

static hal_key_t map_key(SDL_Keycode k)
{
    if (k >= SDLK_0 && k <= SDLK_9) return (hal_key_t)(K_0 + (k - SDLK_0));
    switch (k) {
    case SDLK_COMMA: return K_STAR;
    case SDLK_PERIOD: return K_HASH;
    case SDLK_RETURN: case SDLK_g: return K_GREEN;
    case SDLK_BACKSPACE: case SDLK_r: return K_RED;
    case SDLK_UP: return K_UP;
    case SDLK_DOWN: return K_DOWN;
    case SDLK_m: return K_SIDE1;
    case SDLK_s: return K_SIDE2;
    case SDLK_t: return K_TOP;
    case SDLK_SPACE: return K_PTT;
    default: return K_NONE;
    }
}

static void window_pump(void)
{
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) running = false;
        if ((e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) && !e.key.repeat) {
            hal_key_t k = map_key(e.key.keysym.sym);
            if (e.key.keysym.sym == SDLK_ESCAPE) running = false;
            if (k && e.type == SDL_KEYDOWN) keys_down |= 1u << k;
            if (k && e.type == SDL_KEYUP) keys_down &= ~(1u << k);
        }
    }
    uint32_t now = hal_millis();
    if (!fb_dirty || now - last_present < 16) return;
    last_present = now;
    fb_dirty = false;
    SDL_UpdateTexture(tex, 0, fb, LCD_W * 2);
    SDL_SetRenderDrawColor(ren, 24, 24, 26, 255);
    SDL_RenderClear(ren);
    SDL_Rect dst = { 20, 44, LCD_W * SCALE, LCD_H * SCALE };
    SDL_SetTextureColorMod(tex, (Uint8)backlight, (Uint8)backlight, (Uint8)backlight);
    SDL_RenderCopy(ren, tex, 0, &dst);
    SDL_Rect led = { 20, 14, 36, 14 };                     /* the radio's top LED */
    SDL_SetRenderDrawColor(ren, led_r ? 230 : 40, led_g ? 210 : 40, 40, 255);
    SDL_RenderFillRect(ren, &led);
    SDL_RenderPresent(ren);
}

static void window_open(void)
{
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO)) { fprintf(stderr, "SDL: %s\n", SDL_GetError()); exit(1); }
    win = SDL_CreateWindow("Bluebonnet simulator", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                           LCD_W * SCALE + 40, LCD_H * SCALE + 64, 0);
    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING, LCD_W, LCD_H);
    SDL_AudioSpec want = { .freq = SOUND_RATE, .format = AUDIO_S16SYS, .channels = 1, .samples = 256, .callback = sdl_audio_cb };
    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(0, 0, &want, 0, 0);
    if (dev) { sdl_audio = true; SDL_PauseAudioDevice(dev, 0); }
}
#endif

void hal_idle(void)
{
    audio_pump();
    if (!sdl_audio) sim_p25_pcm_pump();
#ifndef SIM_NO_SDL
    if (!headless) window_pump();
#endif
    usleep(1000);
}

int main(int argc, char **argv)
{
    const char *wav_path = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--headless")) headless = true;
        else if (!strcmp(argv[i], "--store") && i + 1 < argc) store_path = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav_path = argv[++i];
        else { fprintf(stderr, "usage: sim [--headless] [--store FILE] [--wav FILE]\n"); return 2; }
    }
#ifdef SIM_NO_SDL
    headless = true;
#endif
    memset(store, 0xFF, sizeof store);
    FILE *f = fopen(store_path, "rb");
    if (f) { if (fread(store, 1, sizeof store, f) != sizeof store) memset(store, 0xFF, sizeof store); fclose(f); }
    if (wav_path && (wav = fopen(wav_path, "wb"))) wav_header();
    pty_open();
#ifndef SIM_NO_SDL
    if (!headless) window_open();
#endif
    app_init();
    { const char *e = getenv("SIM_ACCEPTED"); if (e && *e == '1') app.accepted = DISCLAIMER_VERSION; }   /* tests: past the disclaimer */
    while (running) app_run_once();
    if (wav) { wav_header(); fclose(wav); }
    return 0;
}
