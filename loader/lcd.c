/*
 * ST7735 1.8" 128x160 (landscape 160x128), blocking, for the boot loader.
 * Copyright (c) 2026 Praneel7015. MIT License. Written with the help of an
 * AI assistant (Anthropic's Claude). Init values follow Adafruit's ST7735
 * library (red tab); set ST7735_MADCTL / ST7735_INVERT as for the games.
 */
#include <stdint.h>

#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "pico/time.h"

#include "font8x8.h"
#include "loader.h"

#define LCD_SPI spi0
#define PIN_CS   17
#define PIN_SCK  18
#define PIN_MOSI 19
#define PIN_DC   20
#define PIN_RST  21
#define PIN_BL   22
#ifndef ST7735_MADCTL
#define ST7735_MADCTL 0xA8
#endif
#ifndef ST7735_INVERT
#define ST7735_INVERT 0
#endif
#ifndef ST7735_XOFF
#define ST7735_XOFF 0
#endif
#ifndef ST7735_YOFF
#define ST7735_YOFF 0
#endif

static void cmd(uint8_t c, const uint8_t *a, int n)
{
    spi_set_format(LCD_SPI, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    gpio_put(PIN_CS, 0);
    gpio_put(PIN_DC, 0);
    spi_write_blocking(LCD_SPI, &c, 1);
    gpio_put(PIN_DC, 1);
    if (n)
        spi_write_blocking(LCD_SPI, a, n);
    gpio_put(PIN_CS, 1);
}

/* Init sequence: command, argument count (| 0x80: then a delay byte, x 2 ms). */
static const uint8_t init_seq[] = {
    0x01, 0x80, 75,                          /* SWRESET */
    0x11, 0x80, 128,                         /* SLPOUT */
    0xB1, 3, 0x01, 0x2C, 0x2D,
    0xB2, 3, 0x01, 0x2C, 0x2D,
    0xB3, 6, 0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D,
    0xB4, 1, 0x07,
    0xC0, 3, 0xA2, 0x02, 0x84,
    0xC1, 1, 0xC5,
    0xC2, 2, 0x0A, 0x00,
    0xC3, 2, 0x8A, 0x2A,
    0xC4, 2, 0x8A, 0xEE,
    0xC5, 1, 0x0E,
    ST7735_INVERT ? 0x21 : 0x20, 0,
    0x36, 1, ST7735_MADCTL,
    0x3A, 1, 0x05,
    0xE0, 16, 0x02, 0x1C, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2D, 0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10,
    0xE1, 16, 0x03, 0x1D, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D, 0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10,
    0x13, 0x80, 5,                           /* NORON */
    0x29, 0x80, 50,                          /* DISPON */
};

void lcd_init(void)
{
    static const uint8_t outs[] = {PIN_CS, PIN_DC, PIN_RST, PIN_BL};
    for (unsigned i = 0; i < sizeof outs; i++) {
        gpio_init(outs[i]);
        gpio_set_dir(outs[i], GPIO_OUT);
        gpio_put(outs[i], outs[i] != PIN_BL);
    }
    spi_init(LCD_SPI, 16000000);
    gpio_set_function(PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(PIN_MOSI, GPIO_FUNC_SPI);
    gpio_put(PIN_RST, 0);
    sleep_ms(20);
    gpio_put(PIN_RST, 1);
    sleep_ms(150);
    for (const uint8_t *p = init_seq; p < init_seq + sizeof init_seq;) {
        uint8_t c = *p++, n = *p++;
        cmd(c, p, n & 0x7f);
        p += n & 0x7f;
        if (n & 0x80)
            sleep_ms(2u * *p++);
    }
    lcd_fill(0, 0, LCD_W, LCD_H, 0);
    gpio_put(PIN_BL, 1);
}

static void window(int x, int y, int w, int h)
{
    uint8_t a[4] = {0, (uint8_t)(x + ST7735_XOFF), 0, (uint8_t)(x + w - 1 + ST7735_XOFF)};
    cmd(0x2A, a, 4);
    a[1] = (uint8_t)(y + ST7735_YOFF);
    a[3] = (uint8_t)(y + h - 1 + ST7735_YOFF);
    cmd(0x2B, a, 4);
    cmd(0x2C, 0, 0);
    spi_set_format(LCD_SPI, 16, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    gpio_put(PIN_CS, 0);
}

static void end(void)
{
    while (spi_is_busy(LCD_SPI))
        ;
    while (spi_is_readable(LCD_SPI))
        (void)spi_get_hw(LCD_SPI)->dr;
    gpio_put(PIN_CS, 1);
}

static inline void px(uint16_t c)
{
    while (!spi_is_writable(LCD_SPI))
        ;
    spi_get_hw(LCD_SPI)->dr = c;
}

void lcd_fill(int x, int y, int w, int h, uint16_t c)
{
    if (w <= 0 || h <= 0)
        return;
    window(x, y, w, h);
    for (int n = w * h; n; n--)
        px(c);
    end();
}

/* Draw up to maxch characters, padding with spaces to exactly maxch. */
void lcd_text(int x, int y, const char *s, int maxch, uint16_t fg, uint16_t bg)
{
    window(x, y, maxch * 8, 8);
    for (int row = 0; row < 8; row++) {
        const char *p = s;
        for (int i = 0; i < maxch; i++) {
            char ch = *p ? *p++ : ' ';
            if (ch >= 'a' && ch <= 'z')
                ch -= 32;
            uint8_t bits = (ch >= 32 && ch < 96) ? font8x8[ch - 32][row] : 0;
            for (int b = 7; b >= 0; b--)
                px(bits >> b & 1 ? fg : bg);
        }
    }
    end();
}
