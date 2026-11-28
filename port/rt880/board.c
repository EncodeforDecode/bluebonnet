/* SPDX-License-Identifier: GPL-3.0-only */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* SPDX-FileCopyrightText: iradio_uv98_open_firmware contributors (github.com/macguyversmusic/iradio_uv98_open_firmware) */
/* RT-880G board support: clock, tick, serial, display, keys, ADC, SPI flash storage, sound clips.
 *
 * Derived from the hardware bring-up in macguyversmusic/iradio_uv98_open_firmware (GPL-3.0);
 * this file is therefore GPL-3.0 as well.
 *
 * RECEIVE ONLY: the transmit amplifier pins are driven low at start-up and nothing here or in
 * bk4819.c ever writes a transmit value to the radio chips.
 */
#include <string.h>
#include "audio.h"
#include "board.h"
#include "hal.h"

/* Our storage region inside the 4 MB SPI flash. The stock firmware keeps calibration, settings,
 * channels and voice data lower down; `bluebonnet backup` checks that this region is blank on the
 * actual radio before the first codeplug push. Must match STORE_BASE in tools/bluebonnet.py. */
#define STORE_BASE HAL_STORE_BASE

#ifndef AUDIO_DAC
#define AUDIO_DAC 1          /* sound clips through DAC2 on PA5 - not yet verified on hardware */
#endif

volatile uint32_t board_ticks;
void SysTick_Handler(void) { board_ticks++; radio_tx_guard(); }
uint32_t hal_millis(void) { return board_ticks; }
void voice_tick(void);                  /* voice_cmd.c: the "p25 echo" experiment, one step per main-loop pass */
void hal_idle(void) { voice_tick(); __WFI(); }
const char *hal_name(void) { return "rt880"; }

void delay_ms(uint32_t ms)
{
    uint32_t t = board_ticks;
    while (board_ticks - t < ms) { }
}

static void delay_short(void)
{
    for (volatile int i = 0; i < 20; i++) { }
}

void pin_cfg(gpio_type *port, uint16_t pins, gpio_mode_type mode, gpio_pull_type pull)
{
    gpio_init_type g;
    gpio_default_para_init(&g);
    g.gpio_pins = pins;
    g.gpio_mode = mode;
    g.gpio_out_type = GPIO_OUTPUT_PUSH_PULL;
    g.gpio_pull = pull;
    g.gpio_drive_strength = GPIO_DRIVE_STRENGTH_STRONGER;
    gpio_init(port, &g);
}

/* ---------------- clock: HICK 8 MHz -> PLL -> 96 MHz, APB1 48 MHz (as the stock firmware) ---------------- */
static void clock_config(void)
{
    crm_reset();
    flash_psr_set(4);
    crm_periph_clock_enable(CRM_PWC_PERIPH_CLOCK, TRUE);
    volatile uint32_t *ldo = (volatile uint32_t *)(0x40007000u + 0x10u);
    *ldo = (*ldo & ~3u) | 3u;
    crm_clock_source_enable(CRM_CLOCK_SOURCE_LICK, TRUE);
    while (crm_flag_get(CRM_LICK_STABLE_FLAG) != SET) { }
    crm_clock_source_enable(CRM_CLOCK_SOURCE_HICK, TRUE);
    while (crm_flag_get(CRM_HICK_STABLE_FLAG) != SET) { }
    crm_pll_config(CRM_PLL_SOURCE_HICK, 96, 1, CRM_PLL_FR_8);
    crm_clock_source_enable(CRM_CLOCK_SOURCE_PLL, TRUE);
    while (crm_flag_get(CRM_PLL_STABLE_FLAG) != SET) { }
    crm_ahb_div_set(CRM_AHB_DIV_1);
    crm_apb2_div_set(CRM_APB2_DIV_1);
    crm_apb1_div_set(CRM_APB1_DIV_2);
    crm_auto_step_mode_enable(TRUE);
    crm_sysclk_switch(CRM_SCLK_PLL);
    while (crm_sysclk_switch_status_get() != CRM_SCLK_PLL) { }
    crm_auto_step_mode_enable(FALSE);
    system_core_clock_update();
}

/* The bootloader leaves USART6 and its interrupt enabled, and the vector table pointing at itself. */
static void bootloader_cleanup(void)
{
    __disable_irq();
    SysTick->CTRL = 0;
    for (int i = 0; i < 8; i++) {
        NVIC->ICER[i] = 0xFFFFFFFFu;
        NVIC->ICPR[i] = 0xFFFFFFFFu;
    }
    SCB->VTOR = APP_BASE;
    crm_periph_reset(CRM_USART6_PERIPH_RESET, TRUE);
    crm_periph_reset(CRM_USART6_PERIPH_RESET, FALSE);
    __DSB();
    __ISB();
    __enable_irq();
}

/* Any fault: the carrier is taken down first (amplifier enable and drive live in the receiver chip and
 * would stay as they are), then the red LED (PA14) flashes fast. */
static void fault_blink(void)
{
    __disable_irq();
    radio_tx_kill();
    for (;;) {
        GPIOA->odt ^= GPIO_PINS_14;
        for (volatile uint32_t i = 0; i < 100000; i++) { }
    }
}
void HardFault_Handler(void)  { fault_blink(); }
void MemManage_Handler(void)  { fault_blink(); }
void BusFault_Handler(void)   { fault_blink(); }
void UsageFault_Handler(void) { fault_blink(); }

/* ---------------- serial: USART6 on the USB-C socket (PA11 TX, PA12 RX), 115200 8N1 ---------------- */
#define RX_SIZE 512u
static volatile uint8_t rx_buf[RX_SIZE];
static volatile uint16_t rx_head, rx_tail;

static void uart_init(void)
{
    crm_periph_clock_enable(CRM_USART6_PERIPH_CLOCK, TRUE);
    pin_cfg(GPIOA, GPIO_PINS_11, GPIO_MODE_MUX, GPIO_PULL_NONE);
    pin_cfg(GPIOA, GPIO_PINS_12, GPIO_MODE_MUX, GPIO_PULL_UP);
    gpio_pin_mux_config(GPIOA, GPIO_PINS_SOURCE11, GPIO_MUX_8);
    gpio_pin_mux_config(GPIOA, GPIO_PINS_SOURCE12, GPIO_MUX_8);
    usart_init(USART6, 115200, USART_DATA_8BITS, USART_STOP_1_BIT);
    usart_transmitter_enable(USART6, TRUE);
    usart_receiver_enable(USART6, TRUE);
    usart_enable(USART6, TRUE);
    usart_interrupt_enable(USART6, USART_RDBF_INT, TRUE);
    NVIC_EnableIRQ(USART6_IRQn);
}

void USART6_IRQHandler(void)
{
    while (usart_flag_get(USART6, USART_RDBF_FLAG) == SET || usart_flag_get(USART6, USART_ROERR_FLAG) == SET) {
        uint8_t b = (uint8_t)usart_data_receive(USART6);
        uint16_t next = (uint16_t)((rx_head + 1) & (RX_SIZE - 1));
        if (next != rx_tail) {
            rx_buf[rx_head] = b;
            rx_head = next;
        }
    }
}

int hal_uart_read(uint8_t *buf, int max)
{
    int n = 0;
    while (n < max && rx_tail != rx_head) {
        buf[n++] = rx_buf[rx_tail];
        rx_tail = (uint16_t)((rx_tail + 1) & (RX_SIZE - 1));
    }
    return n;
}

void hal_uart_write(const void *buf, int n)
{
    const uint8_t *p = buf;
    while (n--) {
        while (usart_flag_get(USART6, USART_TDBE_FLAG) == RESET) { }
        usart_data_transmit(USART6, *p++);
    }
}

/* ---------------- display: ST7789 on SPI3 (PB3 SCK, PB5 MOSI, PA15 CS), PC13 D/C, PC14 reset ---------------- */
#define DC_PIN  GPIO_PINS_13
#define RST_PIN GPIO_PINS_14

static void spi_wait_idle(void)
{
    while (spi_i2s_flag_get(SPI3, SPI_I2S_TDBE_FLAG) == RESET) { }
    while (spi_i2s_flag_get(SPI3, SPI_I2S_BF_FLAG) == SET) { }
}

static void spi_send(uint8_t b)
{
    while (spi_i2s_flag_get(SPI3, SPI_I2S_TDBE_FLAG) == RESET) { }
    spi_i2s_data_transmit(SPI3, b);
}

static void lcd_cmd(uint8_t c)
{
    spi_wait_idle();
    gpio_bits_reset(GPIOC, DC_PIN);
    spi_send(c);
    spi_wait_idle();
    gpio_bits_set(GPIOC, DC_PIN);
}

static void lcd_data(const uint8_t *d, int n)
{
    while (n--) spi_send(*d++);
}

#define LCD_SEQ(cmd, ...) do { static const uint8_t a_[] = { __VA_ARGS__ }; lcd_cmd(cmd); lcd_data(a_, sizeof a_); } while (0)

static void lcd_init(void)
{
    crm_periph_clock_enable(CRM_SPI3_PERIPH_CLOCK, TRUE);
    pin_cfg(GPIOA, GPIO_PINS_15, GPIO_MODE_MUX, GPIO_PULL_NONE);
    gpio_pin_mux_config(GPIOA, GPIO_PINS_SOURCE15, GPIO_MUX_6);
    pin_cfg(GPIOB, GPIO_PINS_3 | GPIO_PINS_5, GPIO_MODE_MUX, GPIO_PULL_NONE);
    gpio_pin_mux_config(GPIOB, GPIO_PINS_SOURCE3, GPIO_MUX_6);
    gpio_pin_mux_config(GPIOB, GPIO_PINS_SOURCE5, GPIO_MUX_6);
    gpio_bits_reset(GPIOC, DC_PIN | RST_PIN);
    pin_out(GPIOC, DC_PIN | RST_PIN);

    spi_init_type s;
    spi_default_para_init(&s);
    s.transmission_mode = SPI_TRANSMIT_HALF_DUPLEX_TX;
    s.master_slave_mode = SPI_MODE_MASTER;
    s.mclk_freq_division = SPI_MCLK_DIV_2;
    s.first_bit_transmission = SPI_FIRST_BIT_MSB;
    s.frame_bit_num = SPI_FRAME_8BIT;
    s.clock_polarity = SPI_CLOCK_POLARITY_HIGH;
    s.clock_phase = SPI_CLOCK_PHASE_1EDGE;
    s.cs_mode_selection = SPI_CS_HARDWARE_MODE;
    spi_init(SPI3, &s);
    spi_hardware_cs_output_enable(SPI3, TRUE);
    spi_enable(SPI3, TRUE);

    /* the stock firmware's sequence */
    gpio_bits_set(GPIOC, RST_PIN);   delay_ms(1);
    gpio_bits_reset(GPIOC, RST_PIN); delay_ms(1);
    gpio_bits_set(GPIOC, RST_PIN);   delay_ms(120);
    lcd_cmd(0x11);                   delay_ms(120);
    LCD_SEQ(0x36, 0xA8);
    LCD_SEQ(0x3A, 0x05);
    LCD_SEQ(0xB2, 0x0C, 0x0C, 0x00, 0x33, 0x33);
    LCD_SEQ(0xB7, 0x35);
    LCD_SEQ(0xBB, 0x2B);
    LCD_SEQ(0xC0, 0x2C);
    LCD_SEQ(0xC2, 0x01);
    LCD_SEQ(0xC3, 0x23);
    LCD_SEQ(0xC4, 0x20);
    LCD_SEQ(0xC6, 0x0F);
    LCD_SEQ(0xD0, 0xA4, 0xA1);
    LCD_SEQ(0xE0, 0xD0, 0x00, 0x05, 0x0E, 0x15, 0x0D, 0x37, 0x43, 0x47, 0x09, 0x15, 0x12, 0x16, 0x19);
    LCD_SEQ(0xE1, 0xD0, 0x00, 0x05, 0x0D, 0x0C, 0x06, 0x2D, 0x44, 0x40, 0x0E, 0x1C, 0x18, 0x16, 0x19);
    LCD_SEQ(0xE7, 0x10);
    lcd_cmd(0x29);
}

/* With the stock orientation the controller's column is 319 - y and its row is x, so pixels
 * stream one screen column at a time, each from the bottom up. */
static void lcd_window(int x, int y, int w, int h)
{
    int c0 = LCD_H - (y + h), c1 = LCD_H - 1 - y, r1 = x + w - 1;
    uint8_t c[4] = { (uint8_t)(c0 >> 8), (uint8_t)c0, (uint8_t)(c1 >> 8), (uint8_t)c1 };
    uint8_t r[4] = { (uint8_t)(x >> 8), (uint8_t)x, (uint8_t)(r1 >> 8), (uint8_t)r1 };
    lcd_cmd(0x2A); lcd_data(c, 4);
    lcd_cmd(0x2B); lcd_data(r, 4);
    lcd_cmd(0x2C);
}

/* The core works in RGB565 (red in the top bits). With the stock orientation byte this panel wants
 * blue there, confirmed on the radio with pure test colours, so red and blue swap on the way out. */
static inline uint16_t panel_color(uint16_t c)
{
    return (uint16_t)((c >> 11) | (c & 0x07E0) | (c << 11));
}

void hal_lcd_fill(int x, int y, int w, int h, uint16_t col)
{
    col = panel_color(col);
    lcd_window(x, y, w, h);
    for (int32_t n = (int32_t)w * h; n > 0; n--) {
        spi_send((uint8_t)(col >> 8));
        spi_send((uint8_t)col);
    }
}

void hal_lcd_blit(int x, int y, int w, int h, const uint16_t *px)
{
    lcd_window(x, y, w, h);
    for (int xx = 0; xx < w; xx++)
        for (int yy = h - 1; yy >= 0; yy--) {
            uint16_t p = panel_color(px[yy * w + xx]);
            spi_send((uint8_t)(p >> 8));
            spi_send((uint8_t)p);
        }
}

/* Backlight: DAC1 on PA4. Keypad light PA9 follows it. */
void hal_backlight(uint8_t level)
{
    crm_periph_clock_enable(CRM_DAC_PERIPH_CLOCK, TRUE);
    if (level == 255) {                     /* full: the pin itself, which reaches the supply rail */
        dac_enable(DAC1_SELECT, FALSE);
        gpio_bits_set(GPIOA, GPIO_PINS_4);
        pin_out(GPIOA, GPIO_PINS_4);
    } else {                                /* dimmed: DAC1, as the stock firmware */
        pin_cfg(GPIOA, GPIO_PINS_4, GPIO_MODE_ANALOG, GPIO_PULL_NONE);
        dac_output_buffer_enable(DAC1_SELECT, TRUE);
        dac_enable(DAC1_SELECT, TRUE);
        dac_1_data_set(DAC1_8BIT_RIGHT, level);
    }
    if (level) gpio_bits_set(GPIOA, GPIO_PINS_9); else gpio_bits_reset(GPIOA, GPIO_PINS_9);
}

/* LEDs: PA13 green, PA14 red (these are the SWD pins; the stock firmware uses them the same way). */
void hal_led(bool green, bool red)
{
    if (green) gpio_bits_set(GPIOA, GPIO_PINS_13); else gpio_bits_reset(GPIOA, GPIO_PINS_13);
    if (red) gpio_bits_set(GPIOA, GPIO_PINS_14); else gpio_bits_reset(GPIOA, GPIO_PINS_14);
}

/* ---------------- ADC1: PC2 side-key ladder (channel 12), PA7 battery (channel 7) ---------------- */
static void adc_setup(void)
{
    crm_periph_clock_enable(CRM_ADC1_PERIPH_CLOCK, TRUE);
    pin_cfg(GPIOA, GPIO_PINS_7, GPIO_MODE_ANALOG, GPIO_PULL_NONE);
    pin_cfg(GPIOC, GPIO_PINS_2, GPIO_MODE_ANALOG, GPIO_PULL_NONE);
    adc_common_config_type c;
    adc_common_default_para_init(&c);
    c.div = ADC_HCLK_DIV_4;
    adc_common_config(&c);
    adc_base_config_type b;
    adc_base_default_para_init(&b);
    b.sequence_mode = FALSE;
    b.repeat_mode = FALSE;
    b.data_align = ADC_RIGHT_ALIGNMENT;
    b.ordinary_channel_length = 1;
    adc_base_config(ADC1, &b);
    adc_resolution_set(ADC1, ADC_RESOLUTION_12B);
    adc_ordinary_conversion_trigger_set(ADC1, ADC_ORDINARY_TRIG_SOFTWARE, ADC_ORDINARY_TRIG_EDGE_NONE);
    adc_enable(ADC1, TRUE);
    uint32_t t = board_ticks;
    while (adc_flag_get(ADC1, ADC_RDY_FLAG) == RESET && board_ticks - t < 10) { }
    adc_calibration_init(ADC1);
    while (adc_calibration_init_status_get(ADC1) == SET && board_ticks - t < 20) { }
    adc_calibration_start(ADC1);
    while (adc_calibration_status_get(ADC1) == SET && board_ticks - t < 30) { }
}

static uint16_t adc_read(adc_channel_select_type ch)
{
    uint16_t held;
    if (capture_adc(ch, &held)) return held;    /* the P25 monitor has the converter and reads these channels itself */
    adc_ordinary_channel_set(ADC1, ch, 1, ADC_SAMPLETIME_47_5);
    adc_ordinary_software_trigger_enable(ADC1, TRUE);
    uint32_t t = board_ticks;
    while (adc_flag_get(ADC1, ADC_OCCE_FLAG) == RESET) if (board_ticks - t > 2) return 0xFFFF;
    return adc_ordinary_conversion_data_get(ADC1);
}

/* 2-cell pack: the stock firmware turns the reading into tenths of a volt as adc * 3 / 51 + 2. */
/* The pack's voltage, read every two seconds: [stock] tenths of a volt = raw * 3 / 51 + 2. */
int hal_battery_dv(void)
{
    static uint32_t next;
    static int dv = 84;
    if ((int32_t)(board_ticks - next) >= 0) {
        next = board_ticks + 2000;
        uint16_t v = adc_read(ADC_CHANNEL_7);
        if (v != 0xFFFF) dv = v * 3 / 51 + 2;
    }
    return dv;
}

int hal_battery_pct(void)
{
    int pct = (hal_battery_dv() - 64) * 100 / (84 - 64);
    return pct < 0 ? 0 : pct > 100 ? 100 : pct;
}

/* ---------------- keys ---------------- */
/* Matrix: columns PB0 PB1 PB2 PB10 driven low in turn; rows PC10 PC11 PC12 PD2. PTT on PB6.
 * Side key 1, side key 2 and the top button share a resistor ladder on PC2. */
static const uint16_t col_pin[4] = { GPIO_PINS_0, GPIO_PINS_1, GPIO_PINS_2, GPIO_PINS_10 };
#define COLS_ALL (GPIO_PINS_0 | GPIO_PINS_1 | GPIO_PINS_2 | GPIO_PINS_10)
static const uint8_t key_map[16] = {
    K_GREEN, K_UP, K_DOWN, K_RED,     /* column 0, rows 0-3 */
    K_3, K_6, K_9, K_HASH,
    K_2, K_5, K_8, K_0,
    K_1, K_4, K_7, K_STAR,
};

static void keys_init(void)
{
    gpio_bits_set(GPIOB, COLS_ALL);
    pin_out(GPIOB, COLS_ALL);
    pin_cfg(GPIOC, GPIO_PINS_10 | GPIO_PINS_11 | GPIO_PINS_12, GPIO_MODE_INPUT, GPIO_PULL_UP);
    pin_cfg(GPIOD, GPIO_PINS_2, GPIO_MODE_INPUT, GPIO_PULL_UP);
    pin_cfg(GPIOB, GPIO_PINS_6, GPIO_MODE_INPUT, GPIO_PULL_UP);
}

uint32_t hal_keys(void)
{
    static uint32_t cached, next;
    if ((int32_t)(board_ticks - next) < 0) return cached;
    next = board_ticks + 5;
    uint32_t k = 0;
    for (int c = 0; c < 4; c++) {
        gpio_bits_set(GPIOB, COLS_ALL);
        gpio_bits_reset(GPIOB, col_pin[c]);
        delay_short();
        if (gpio_input_data_bit_read(GPIOC, GPIO_PINS_10) == RESET) k |= 1u << key_map[c * 4 + 0];
        if (gpio_input_data_bit_read(GPIOC, GPIO_PINS_11) == RESET) k |= 1u << key_map[c * 4 + 1];
        if (gpio_input_data_bit_read(GPIOC, GPIO_PINS_12) == RESET) k |= 1u << key_map[c * 4 + 2];
        if (gpio_input_data_bit_read(GPIOD, GPIO_PINS_2)  == RESET) k |= 1u << key_map[c * 4 + 3];
    }
    gpio_bits_set(GPIOB, COLS_ALL);
    if (gpio_input_data_bit_read(GPIOB, GPIO_PINS_6) == RESET) k |= 1u << K_PTT;
    uint16_t v = adc_read(ADC_CHANNEL_12);
    if (v < 1885) k |= 1u << K_SIDE2;
    else if (v < 2717) k |= 1u << K_SIDE1;
    else if (v < 3542) k |= 1u << K_TOP;
    cached = k;
    return k;
}

/* ---------------- SPI flash: SPI2 (PB13 SCK, PB14 MISO, PB15 MOSI), PB12 chip select ---------------- */
static void flash_init(void)
{
    crm_periph_clock_enable(CRM_SPI2_PERIPH_CLOCK, TRUE);
    gpio_bits_set(GPIOB, GPIO_PINS_12);
    pin_out(GPIOB, GPIO_PINS_12);
    pin_cfg(GPIOB, GPIO_PINS_13 | GPIO_PINS_14 | GPIO_PINS_15, GPIO_MODE_MUX, GPIO_PULL_NONE);
    gpio_pin_mux_config(GPIOB, GPIO_PINS_SOURCE13, GPIO_MUX_5);
    gpio_pin_mux_config(GPIOB, GPIO_PINS_SOURCE14, GPIO_MUX_5);
    gpio_pin_mux_config(GPIOB, GPIO_PINS_SOURCE15, GPIO_MUX_5);
    spi_init_type s;
    spi_default_para_init(&s);
    s.transmission_mode = SPI_TRANSMIT_FULL_DUPLEX;
    s.master_slave_mode = SPI_MODE_MASTER;
    s.mclk_freq_division = SPI_MCLK_DIV_8;
    s.first_bit_transmission = SPI_FIRST_BIT_MSB;
    s.frame_bit_num = SPI_FRAME_8BIT;
    s.clock_polarity = SPI_CLOCK_POLARITY_LOW;
    s.clock_phase = SPI_CLOCK_PHASE_1EDGE;
    s.cs_mode_selection = SPI_CS_SOFTWARE_MODE;
    spi_init(SPI2, &s);
    spi_software_cs_internal_level_set(SPI2, SPI_SWCS_INTERNAL_LEVEL_HIGHT);
    spi_enable(SPI2, TRUE);
}

static uint8_t flash_xfer(uint8_t b)
{
    while (spi_i2s_flag_get(SPI2, SPI_I2S_TDBE_FLAG) == RESET) { }
    spi_i2s_data_transmit(SPI2, b);
    while (spi_i2s_flag_get(SPI2, SPI_I2S_RDBF_FLAG) == RESET) { }
    return (uint8_t)spi_i2s_data_receive(SPI2);
}

static void flash_select(uint8_t cmd)
{
    gpio_bits_reset(GPIOB, GPIO_PINS_12);
    flash_xfer(cmd);
}
static void flash_release(void) { gpio_bits_set(GPIOB, GPIO_PINS_12); }

static void flash_addr(uint8_t cmd, uint32_t addr)
{
    flash_select(cmd);
    flash_xfer((uint8_t)(addr >> 16));
    flash_xfer((uint8_t)(addr >> 8));
    flash_xfer((uint8_t)addr);
}

void flash_read(uint32_t addr, void *buf, uint32_t n)
{
    uint8_t *p = buf;
    flash_addr(0x03, addr);
    while (n--) *p++ = flash_xfer(0xFF);
    flash_release();
}

uint32_t flash_id(void)
{
    flash_select(0x9F);
    uint32_t id = (uint32_t)flash_xfer(0xFF) << 16;
    id |= (uint32_t)flash_xfer(0xFF) << 8;
    id |= flash_xfer(0xFF);
    flash_release();
    return id;
}

static bool flash_wait(uint32_t ms)
{
    uint32_t t = board_ticks;
    for (;;) {
        flash_select(0x05);
        uint8_t status = flash_xfer(0xFF);
        flash_release();
        if (!(status & 1)) return true;
        if (board_ticks - t > ms) return false;
    }
}

static void flash_write_enable(void)
{
    flash_select(0x06);
    flash_release();
}

/* The hal_store_* functions are the only code that erases or programs the SPI flash, and they can
 * only reach [STORE_BASE, STORE_BASE + HAL_STORE_SIZE). */
bool hal_flash_read(uint32_t addr, void *buf, size_t n)
{
    if (addr > HAL_FLASH_SIZE || n > HAL_FLASH_SIZE - addr) return false;
    flash_read(addr, buf, (uint32_t)n);
    return true;
}

bool hal_store_read(uint32_t off, void *buf, size_t n)
{
    if (off > HAL_STORE_SIZE || n > HAL_STORE_SIZE - off) return false;
    flash_read(STORE_BASE + off, buf, (uint32_t)n);
    return true;
}

bool hal_store_erase(uint32_t off, size_t n)
{
    if (off % HAL_STORE_SECTOR || n % HAL_STORE_SECTOR || off > HAL_STORE_SIZE || n > HAL_STORE_SIZE - off) return false;
    for (uint32_t a = off; a < off + n; a += HAL_STORE_SECTOR) {
        flash_write_enable();
        flash_addr(0x20, STORE_BASE + a);
        flash_release();
        if (!flash_wait(1000)) return false;
    }
    return true;
}

bool hal_store_write(uint32_t off, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    if (off > HAL_STORE_SIZE || n > HAL_STORE_SIZE - off) return false;
    while (n) {
        uint32_t chunk = 256 - (off & 255);             /* a page program must not cross a page */
        if (chunk > n) chunk = (uint32_t)n;
        flash_write_enable();
        flash_addr(0x02, STORE_BASE + off);
        for (uint32_t i = 0; i < chunk; i++) flash_xfer(p[i]);
        flash_release();
        if (!flash_wait(50)) return false;
        off += chunk; p += chunk; n -= chunk;
    }
    return true;
}

/* ---------------- speaker amplifier (PF8, high = on) ---------------- */
/* A sound clip opens the amplifier, and the amplifier hears the receiver's audio wire as well as the DAC.
 * With the squelch closed on an FM channel that wire is silent; on a P25 channel the receiver's audio is
 * kept on for the decoder and the clip would come with a blast of raw data noise (heard at power-on).
 * So while clips are the amplifier's only user, PC4 takes the receiver off the wire (clip_alone); the P25
 * sampler hears nothing for those moments. Voice mode (capture.c) drives PC4 itself and is left alone. */
static int spk_users;
static bool clip_alone;

static void clip_isolate(void)
{
    bool want = spk_users == SPK_CLIPS && !capture_voice_clip(0);
    if (want == clip_alone) return;
    clip_alone = want;
    if (want) gpio_bits_set(GPIOC, GPIO_PINS_4);
    else if (!capture_voice_clip(0)) gpio_bits_reset(GPIOC, GPIO_PINS_4);      /* voice mode has the pin now: leave it */
}

void speaker_request(int who, int on)
{
    if (on) spk_users |= who; else spk_users &= ~who;
    clip_isolate();
    if (spk_users) gpio_bits_set(GPIOF, GPIO_PINS_8); else gpio_bits_reset(GPIOF, GPIO_PINS_8);
}

/* ---------------- sound clips: TMR6 at SOUND_RATE feeding DAC2 (PA5) ----------------
 * EXPERIMENTAL. PA5 is known to sit on the audio line (another project samples receive audio
 * there); that the DAC reaches the speaker from it has not been confirmed on a radio yet.
 * Build with AUDIO_DAC=0 to keep the pin untouched (clips are then silent). */
void TMR6_DAC_GLOBAL_IRQHandler(void)
{
    tmr_flag_clear(TMR6, TMR_OVF_FLAG);
    int16_t s = audio_next_sample();
#if AUDIO_DAC
    if (capture_voice_clip(s)) return;                  /* a P25 call is playing: capture.c mixes the clip in */
    dac_2_data_set(DAC2_12BIT_RIGHT, (uint16_t)(2048 + (s >> 5)));
#else
    (void)s;
#endif
}

void hal_audio_clock(bool on)
{
    bool voice = capture_voice_clip(0);                 /* true: capture.c has the DAC and the amplifier (a P25 call) */
    (void)voice;
    if (on) {
        crm_periph_clock_enable(CRM_TMR6_PERIPH_CLOCK, TRUE);
        /* APB1 is sysclk / 2, so its timers run at sysclk */
        tmr_base_init(TMR6, system_core_clock / SOUND_RATE - 1, 0);
        tmr_cnt_dir_set(TMR6, TMR_COUNT_UP);
        tmr_interrupt_enable(TMR6, TMR_OVF_INT, TRUE);
        NVIC_EnableIRQ(TMR6_DAC_GLOBAL_IRQn);
#if AUDIO_DAC
        if (!voice) {
            crm_periph_clock_enable(CRM_DAC_PERIPH_CLOCK, TRUE);
            pin_cfg(GPIOA, GPIO_PINS_5, GPIO_MODE_ANALOG, GPIO_PULL_NONE);
            dac_2_data_set(DAC2_12BIT_RIGHT, 2048);
            dac_output_buffer_enable(DAC2_SELECT, TRUE);
            dac_enable(DAC2_SELECT, TRUE);
            speaker_request(SPK_CLIPS, 1);
        }
#endif
        tmr_counter_enable(TMR6, TRUE);
    } else {
        tmr_counter_enable(TMR6, FALSE);
        NVIC_DisableIRQ(TMR6_DAC_GLOBAL_IRQn);
#if AUDIO_DAC
        speaker_request(SPK_CLIPS, 0);
        if (!voice) dac_enable(DAC2_SELECT, FALSE);     /* hand the audio line back */
#endif
    }
}

/* ---------------- start-up ---------------- */
void board_init(void)
{
    bootloader_cleanup();
    system_core_clock_update();
    SysTick_Config(system_core_clock / 1000);

    crm_periph_clock_enable(CRM_GPIOA_PERIPH_CLOCK, TRUE);
    crm_periph_clock_enable(CRM_GPIOB_PERIPH_CLOCK, TRUE);
    crm_periph_clock_enable(CRM_GPIOC_PERIPH_CLOCK, TRUE);
    crm_periph_clock_enable(CRM_GPIOD_PERIPH_CLOCK, TRUE);
    crm_periph_clock_enable(CRM_GPIOF_PERIPH_CLOCK, TRUE);

    /* Transmit amplifier pins low, before anything else. They stay low for the life of the firmware. */
    gpio_bits_reset(GPIOC, GPIO_PINS_15);
    gpio_bits_reset(GPIOB, GPIO_PINS_11);
    pin_out(GPIOC, GPIO_PINS_15);
    pin_out(GPIOB, GPIO_PINS_11);
    radio_hw_safe();                 /* the chips keep their registers through a processor reset: un-key them now */

    clock_config();
    SysTick_Config(system_core_clock / 1000);

    /* remaining start-up pin states of the stock board setup */
    gpio_bits_set(GPIOF, GPIO_PINS_0);
    pin_out(GPIOF, GPIO_PINS_0);
    gpio_bits_reset(GPIOA, GPIO_PINS_0 | GPIO_PINS_1 | GPIO_PINS_9);
    pin_out(GPIOA, GPIO_PINS_0 | GPIO_PINS_1 | GPIO_PINS_9);
    gpio_bits_reset(GPIOB, GPIO_PINS_9);
    gpio_bits_set(GPIOB, GPIO_PINS_7);
    pin_out(GPIOB, GPIO_PINS_7 | GPIO_PINS_9);
    gpio_bits_reset(GPIOC, GPIO_PINS_3 | GPIO_PINS_4 | GPIO_PINS_5);
    pin_out(GPIOC, GPIO_PINS_3 | GPIO_PINS_4 | GPIO_PINS_5);
    gpio_bits_reset(GPIOF, GPIO_PINS_1 | GPIO_PINS_8);
    pin_out(GPIOF, GPIO_PINS_1 | GPIO_PINS_8);
    gpio_bits_reset(GPIOA, GPIO_PINS_13 | GPIO_PINS_14);
    pin_out(GPIOA, GPIO_PINS_13 | GPIO_PINS_14);

    uart_init();
    keys_init();
    adc_setup();
    lcd_init();
    hal_lcd_fill(0, 0, LCD_W, LCD_H, 0);
    flash_init();
    radio_hw_init();
}
