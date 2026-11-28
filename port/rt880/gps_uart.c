/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* GPS receiver: NMEA bytes on USART2, receive only (PA3, pin mux 7), power switched by PB9.
 *
 * Everything here was read out of the stock firmware RT880G V1.14 (application at 0x08002800);
 * nothing has been seen working on a radio yet, so the console commands at the bottom exist to
 * check each fact over the serial cable.
 *
 * Baud rate. Stock setting "GPS Baudrate" (settings byte 0xD7, SPI flash 0x20D7) is an index into the
 *   switch at 0x8012E10: 0 = 4800, 1 = 9600, 2 = 14400, 3 = 19200, 4 = 38400, 5 = 56000, 6 = 57600,
 *   7 = 115200, 8 = 128000, 9 = 256000, anything else 9600. Start-up (0x8012434) and the menu
 *   (0x800F27A) both pass the result to the USART2 set-up at 0x8024514, which is
 *   usart_init(USART2, baud, 8 bits, 1 stop), transmitter off, receiver on, receive interrupt on.
 *   The owner's radio holds index 1, so 9600. We read the same byte once, the first time the GPS is
 *   switched on, and "gpsbaud" overrides it.
 *
 * Power. PB9 high = on. Three places in the stock firmware agree:
 *   - start-up 0x8012488: if "GPS On-off" (settings 0xD6) or the data-modem flag is set, write 0x200
 *     to GPIOB set (0x40020418) and start USART2; otherwise write 0x200 to GPIOB clear (0x40020428)
 *     and switch USART2 off;
 *   - the "GPS On-off" menu handler 0x800F1E0 / 0x800F20A does the same set / clear;
 *   - the power-off routine drives PB9 low together with the modem pins.
 *   So PB9 feeds the GPS and the APRS data modem together. It is not part of the transmit path
 *   (that is PC15 and PB11, which this file never touches), and board.c already drives it low as an
 *   output at start-up. Build with -DGPS_EN_NONE to leave the pin alone and only listen.
 *
 * PA3 is set up by the stock board init at 0x8011BC2 (mux mode, mux 7, no pull). We add the pull-up
 * so that a missing or unpowered module reads as an idle line instead of noise.
 */
#include <stdlib.h>
#include <string.h>
#include "board.h"
#include "console.h"
#include "hal.h"

#ifndef GPS_EN_NONE
#define GPS_EN_PORT GPIOB
#define GPS_EN_PIN  GPIO_PINS_9
#define GPS_EN_NAME "PB9"
#endif

#define GPS_SIZE 512u                       /* power of two */
static volatile uint8_t  gps_buf[GPS_SIZE];
static volatile uint16_t gps_head, gps_tail;
/* diagnostics for "gpsraw": bytes taken, bytes dropped because the ring was full, receiver overruns
 * (a byte arrived before the last was read), framing errors (the usual sign of a wrong baud rate) */
static volatile uint32_t gps_bytes, gps_dropped, gps_overruns, gps_framing;
static uint32_t gps_baud;                   /* 0 until first use */
static bool gps_on;

static const uint32_t stock_baud[10] = { 4800, 9600, 14400, 19200, 38400, 56000, 57600, 115200, 128000, 256000 };

void USART2_IRQHandler(void)
{
    uint32_t sts;
    /* bounded, so a line stuck in an error state cannot hold the processor in here */
    for (int i = 0; i < 16 && ((sts = USART2->sts) & (USART_RDBF_FLAG | USART_ROERR_FLAG | USART_FERR_FLAG | USART_NERR_FLAG)); i++) {
        uint8_t b = (uint8_t)usart_data_receive(USART2);       /* status then data clears the error flags */
        if (sts & USART_ROERR_FLAG) gps_overruns++;
        if (sts & USART_FERR_FLAG) gps_framing++;
        if (!(sts & USART_RDBF_FLAG)) continue;
        uint16_t next = (uint16_t)((gps_head + 1) & (GPS_SIZE - 1));
        if (next != gps_tail) {
            gps_buf[gps_head] = b;
            gps_head = next;
            gps_bytes++;
        } else {
            gps_dropped++;                  /* nobody is reading: keep what we have, lose the new byte */
        }
    }
}

static void gps_uart_start(void)
{
    crm_periph_clock_enable(CRM_USART2_PERIPH_CLOCK, TRUE);
    crm_periph_reset(CRM_USART2_PERIPH_RESET, TRUE);
    crm_periph_reset(CRM_USART2_PERIPH_RESET, FALSE);
    pin_cfg(GPIOA, GPIO_PINS_3, GPIO_MODE_MUX, GPIO_PULL_UP);
    gpio_pin_mux_config(GPIOA, GPIO_PINS_SOURCE3, GPIO_MUX_7);
    usart_init(USART2, gps_baud, USART_DATA_8BITS, USART_STOP_1_BIT);
    usart_receiver_enable(USART2, TRUE);    /* the transmitter stays off: its pin belongs to the modem */
    usart_enable(USART2, TRUE);
    usart_interrupt_enable(USART2, USART_RDBF_INT, TRUE);
    NVIC_EnableIRQ(USART2_IRQn);
}

static void gps_uart_stop(void)
{
    NVIC_DisableIRQ(USART2_IRQn);
    usart_interrupt_enable(USART2, USART_RDBF_INT, FALSE);
    usart_enable(USART2, FALSE);
    crm_periph_clock_enable(CRM_USART2_PERIPH_CLOCK, FALSE);
    pin_cfg(GPIOA, GPIO_PINS_3, GPIO_MODE_INPUT, GPIO_PULL_NONE);   /* nothing fed into an unpowered module */
}

static void gps_baud_default(void)
{
    if (gps_baud) return;
    uint8_t idx = 0xFF;                     /* the stock setting, as the owner left it */
    flash_read(0x20D7, &idx, 1);
    gps_baud = idx < 10 ? stock_baud[idx] : 9600;
}

void hal_gps_power(bool on)
{
    gps_baud_default();
    if (on == gps_on) return;
    gps_on = on;
    if (on) {
#ifdef GPS_EN_PORT
        gpio_bits_set(GPS_EN_PORT, GPS_EN_PIN);
        pin_out(GPS_EN_PORT, GPS_EN_PIN);
#endif
        gps_head = gps_tail = 0;
        gps_uart_start();
    } else {
        gps_uart_stop();
#ifdef GPS_EN_PORT
        gpio_bits_reset(GPS_EN_PORT, GPS_EN_PIN);
#endif
    }
}

int hal_gps_read(uint8_t *buf, int max)
{
    int n = 0;
    while (n < max && gps_tail != gps_head) {
        buf[n++] = gps_buf[gps_tail];
        gps_tail = (uint16_t)((gps_tail + 1) & (GPS_SIZE - 1));
    }
    return n;
}

/* The newest bytes still in the ring's memory, whether or not the GPS feature has consumed them:
 * looking does not take anything away from it. One row per NMEA sentence. */
static void gps_dump_recent(unsigned want)
{
    uint32_t have = gps_bytes < GPS_SIZE - 1 ? gps_bytes : GPS_SIZE - 1;
    if (want > have) want = have;
    unsigned pos = (gps_head - want) & (GPS_SIZE - 1);
    char row[100];
    int n = 0;
    while (want--) {
        uint8_t b = gps_buf[pos];
        pos = (pos + 1) & (GPS_SIZE - 1);
        if (!n) row[n++] = '=';
        if (b == '\r') { row[n++] = '\\'; row[n++] = 'r'; }
        else if (b == '\n') { row[n++] = '\\'; row[n++] = 'n'; }
        else if (b == '\\') { row[n++] = '\\'; row[n++] = '\\'; }
        else if (b >= 0x20 && b < 0x7F) row[n++] = (char)b;
        else {
            static const char hex[] = "0123456789abcdef";
            row[n++] = '\\'; row[n++] = 'x'; row[n++] = hex[b >> 4]; row[n++] = hex[b & 15];
        }
        if (b == '\n' || n > 90 || !want) {
            row[n++] = '\r'; row[n++] = '\n';
            hal_uart_write(row, n);
            n = 0;
        }
    }
}

/* Console:
 *   gpspower on|off   switch the receiver (the same call the GPS feature makes)
 *   gpsraw            the last 200 or so characters received, then the counters
 *   gpsbaud [n]       show or change the baud rate, restarting the port if it is on
 *   gpspin [0|1]      show the enable pin; 0 / 1 drives it by hand without touching the port */
bool gps_console(char *line)
{
    if (!strcmp(line, "gpspower on") || !strcmp(line, "gpspower off")) {
        hal_gps_power(line[10] == 'n');
        console_printf("ok gpspower %d baud=%lu\r\n", gps_on, (unsigned long)gps_baud);
        return true;
    }
    if (!strcmp(line, "gpsraw")) {
        gps_dump_recent(200);
        gps_baud_default();
        console_printf("ok gpsraw on=%d baud=%lu bytes=%lu unread=%u dropped=%lu overrun=%lu framing=%lu\r\n",
                       gps_on, (unsigned long)gps_baud, (unsigned long)gps_bytes,
                       (unsigned)((gps_head - gps_tail) & (GPS_SIZE - 1)), (unsigned long)gps_dropped,
                       (unsigned long)gps_overruns, (unsigned long)gps_framing);
        return true;
    }
    if (!strcmp(line, "gpsbaud") || !strncmp(line, "gpsbaud ", 8)) {
        if (line[7]) {
            uint32_t b = strtoul(line + 8, 0, 10);
            if (b < 1200 || b > 460800) { console_printf("err baud 1200-460800\r\n"); return true; }
            gps_baud = b;
            if (gps_on) {
                gps_uart_stop();
                gps_bytes = gps_dropped = gps_overruns = gps_framing = 0;
                gps_head = gps_tail = 0;
                gps_uart_start();
            }
        }
        gps_baud_default();
        console_printf("ok gpsbaud %lu\r\n", (unsigned long)gps_baud);
        return true;
    }
    if (!strcmp(line, "gpspin") || !strcmp(line, "gpspin 0") || !strcmp(line, "gpspin 1")) {
#ifdef GPS_EN_PORT
        if (line[6]) {
            if (line[7] == '1') gpio_bits_set(GPS_EN_PORT, GPS_EN_PIN); else gpio_bits_reset(GPS_EN_PORT, GPS_EN_PIN);
            pin_out(GPS_EN_PORT, GPS_EN_PIN);
        }
        console_printf("ok gpspin en=" GPS_EN_NAME " active=high level=%d rx=PA3 mux=7 usart2 on=%d\r\n",
                       gpio_output_data_bit_read(GPS_EN_PORT, GPS_EN_PIN) == SET, gps_on);
#else
        console_printf("ok gpspin en=none (built with GPS_EN_NONE; stock uses PB9 high) rx=PA3 mux=7 usart2 on=%d\r\n", gps_on);
#endif
        return true;
    }
    return false;
}
