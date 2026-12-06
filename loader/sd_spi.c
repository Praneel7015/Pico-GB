/*
 * SD card over SPI, read-only, single block. For the boot loader.
 * Copyright (c) 2026 Praneel7015. MIT License. Written with the help of an
 * AI assistant (Anthropic's Claude).
 */
#include <stdbool.h>
#include <stdint.h>

#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "pico/time.h"

#include "loader.h"

#define SD_SPI spi1

static bool sd_hc; /* block addressed (SDHC/SDXC) */

static inline uint8_t xfer(uint8_t b)
{
    uint8_t r;
    spi_write_read_blocking(SD_SPI, &b, &r, 1);
    return r;
}

static void cs(bool v)
{
    gpio_put(SD_PIN_CS, v);
    xfer(0xff); /* one extra clock so the card releases MISO */
}

static uint8_t cmd(uint8_t c, uint32_t arg)
{
    uint8_t crc = c == 0 ? 0x95 : c == 8 ? 0x87 : 0x01;
    uint8_t r;

    xfer(0xff);
    xfer(0x40 | c);
    xfer(arg >> 24);
    xfer(arg >> 16);
    xfer(arg >> 8);
    xfer(arg);
    xfer(crc);
    for (int i = 0; i < 10; i++)
        if (!((r = xfer(0xff)) & 0x80))
            return r;
    return 0xff;
}

bool sd_init(void)
{
    uint8_t r;
    bool v2 = false;

    spi_init(SD_SPI, 400000);
    gpio_set_function(SD_PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(SD_PIN_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(SD_PIN_MISO, GPIO_FUNC_SPI);
    gpio_pull_up(SD_PIN_MISO);
    gpio_init(SD_PIN_CS);
    gpio_set_dir(SD_PIN_CS, GPIO_OUT);
    gpio_put(SD_PIN_CS, 1);
    for (int i = 0; i < 10; i++)
        xfer(0xff); /* >= 74 clocks with CS high */

    gpio_put(SD_PIN_CS, 0);
    for (int i = 0; (r = cmd(0, 0)) != 0x01; i++)
        if (i > 20)
            goto fail;
    if (cmd(8, 0x1aa) == 0x01) {
        uint8_t ocr[4];
        for (int i = 0; i < 4; i++)
            ocr[i] = xfer(0xff);
        if (ocr[2] != 0x01 || ocr[3] != 0xaa)
            goto fail;
        v2 = true;
    }
    absolute_time_t until = make_timeout_time_ms(1500);
    do {
        cmd(55, 0);
        r = cmd(41, v2 ? 0x40000000u : 0);
        if (time_reached(until))
            goto fail;
    } while (r != 0);
    sd_hc = false;
    if (v2 && cmd(58, 0) == 0) {
        uint8_t ocr0 = xfer(0xff);
        xfer(0xff); xfer(0xff); xfer(0xff);
        sd_hc = ocr0 & 0x40;
    }
    if (!sd_hc && cmd(16, 512) != 0)
        goto fail;
    cs(1);
    spi_set_baudrate(SD_SPI, 12500000);
    return true;
fail:
    cs(1);
    return false;
}

bool sd_read(uint32_t lba, uint8_t *buf)
{
    bool ok = false;
    uint8_t t;

    gpio_put(SD_PIN_CS, 0);
    if (cmd(17, sd_hc ? lba : lba * 512) == 0) {
        absolute_time_t until = make_timeout_time_ms(300);
        while ((t = xfer(0xff)) == 0xff && !time_reached(until))
            ;
        if (t == 0xfe) {
            spi_read_blocking(SD_SPI, 0xff, buf, 512);
            xfer(0xff);
            xfer(0xff); /* CRC */
            ok = true;
        }
    }
    cs(1);
    return ok;
}
