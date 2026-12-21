/**
 * ST7735 back-end for Pico-GB.
 *
 * Copyright (c) 2026 Praneel7015. MIT License, see LICENSE.
 * The 8x8 font at the end of this file is from mk_ili9225.c,
 * Copyright (C) 2019-2022 Mahyar Koshkouei, used under its permissive terms.
 * Written with the help of an AI assistant (Anthropic's Claude).
 *
 * Implements the mk_ili9225_* API that main.c uses, so the emulator core is
 * unchanged. Targets the common 1.8" 128x160 ST7735S/ST7735R module, driven in
 * landscape (160x128). The Game Boy picture is 160x144, so it is fitted to the
 * 128 rows in core1_lcd_draw_line() in main.c (see ST7735_GB_MODE there).
 *
 * Pin use is the same as the ILI9225 build: RS = DC/A0, CLK = SCK/SCL,
 * SDA = SDA/MOSI/DIN, plus CS, RST and LED/BL.
 *
 * Panel tuning (override with -D or before including):
 *   ST7735_MADCTL  memory access control. 0x68 = landscape with the module's SD slot
 *                  on top, BGR (most red-tab 1.8" boards). Upside down: 0xA8. Red and blue
 *                  swapped: toggle bit 0x08 (e.g. 0xA0 / 0x60).
 *   ST7735_XOFF / ST7735_YOFF  RAM offsets. 0/0 for red/black tab. If you see
 *                  a 1-2 px line of garbage on an edge (green tab), try 1/2.
 *   ST7735_INVERT  1 if colours look like a photo negative (some ST7735S).
 *   ST7735_SPI_DIV SPI clock = clk_peri / ST7735_SPI_DIV (even, >= 2).
 *                  Pico-GB runs clk_peri = clk_sys = 266 MHz (the ILI9225
 *                  build tells the SDK 125 MHz, so its SPI speeds come out
 *                  2.1x higher). The divider is set here directly instead:
 *                  12 = 22.2 MHz (default), 8 = 33.25 MHz, 18 = 14.8 MHz.
 *                  The ST7735 datasheet rates the write cycle at 66 ns
 *                  (15 MHz); most modules run faster. 12 keeps 60 fps.
 *
 * Game picture path (mk_st7735_line_buffer / mk_st7735_line_commit): core 1
 * converts each Game Boy line into a ring of ST7735_RING line buffers; a
 * DMA-complete interrupt (DMA_IRQ_1, on core 1) feeds them to SPI back to
 * back. One RAMWR window is opened per frame, not per line. Core 1 blocks
 * only when the ring is full, so core 0 (the emulator) is not held up by
 * the SPI bus. CS stays low while streaming (the panel is alone on SPI0);
 * any other command first waits for the ring and the bus to drain.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <assert.h>

#include <hardware/spi.h>
#include <hardware/dma.h>
#include <hardware/irq.h>
#include <hardware/sync.h>

#include "mk_ili9225.h"
#include "mk_st7735.h"

#ifndef ST7735_SPI
#define ST7735_SPI spi0
#endif
#ifndef ST7735_MADCTL
#define ST7735_MADCTL 0x68
#endif
#ifndef ST7735_XOFF
#define ST7735_XOFF 0
#endif
#ifndef ST7735_YOFF
#define ST7735_YOFF 0
#endif
#ifndef ST7735_INVERT
#define ST7735_INVERT 0
#endif
#ifndef ST7735_SPI_DIV
#define ST7735_SPI_DIV 12
#endif
#ifndef ST7735_RING
#define ST7735_RING 24		/* lines; 24 * 320 B = 7.5 KiB of RAM (leaves the heap
				   room for FatFs after the audio buffers) */
#endif
#if (ST7735_SPI_DIV < 2) || (ST7735_SPI_DIV % 2) || (ST7735_SPI_DIV > 512)
#error "ST7735_SPI_DIV must be even, 2..512"
#endif

#define ST_SWRESET 0x01
#define ST_SLPOUT  0x11
#define ST_NORON   0x13
#define ST_INVOFF  0x20
#define ST_INVON   0x21
#define ST_DISPOFF 0x28
#define ST_DISPON  0x29
#define ST_CASET   0x2A
#define ST_RASET   0x2B
#define ST_RAMWR   0x2C
#define ST_MADCTL  0x36
#define ST_IDMOFF  0x38
#define ST_IDMON   0x39
#define ST_COLMOD  0x3A
#define ST_FRMCTR1 0xB1
#define ST_FRMCTR2 0xB2
#define ST_FRMCTR3 0xB3
#define ST_INVCTR  0xB4
#define ST_PWCTR1  0xC0
#define ST_PWCTR2  0xC1
#define ST_PWCTR3  0xC2
#define ST_PWCTR4  0xC3
#define ST_PWCTR5  0xC4
#define ST_VMCTR1  0xC5
#define ST_GMCTRP1 0xE0
#define ST_GMCTRN1 0xE1

static int dma_ch = -1;
static bool streaming;		/* full-screen RAMWR open, CS held low */
static uint_fast8_t next_y;	/* row the panel will write next */

/* Viewport the picture streams into; the rest of the panel is bars. */
static uint8_t vp_x, vp_y, vp_w = ST7735_WIDTH, vp_h = ST7735_HEIGHT;

/* Line ring: core 1 fills ring[head], the DMA IRQ sends ring[tail]. */
static uint16_t ring[ST7735_RING][ST7735_WIDTH];
static uint8_t ring_y[ST7735_RING];
static volatile uint32_t head, tail;
static volatile bool dma_running;

/* Wait until every queued pixel has left the Pico. Required before
 * touching DC, CS or the SPI format. */
static inline void st_sync(void)
{
	while(head != tail || dma_running)
		tight_loop_contents();
	if(dma_ch >= 0)
		dma_channel_wait_for_finish_blocking(dma_ch);
	while(spi_is_busy(ST7735_SPI))
		tight_loop_contents();
}

/* main.c leaves spi0 in 16-bit mode for pixels. Commands and their
 * parameters are bytes, so switch for those and switch back. */
static inline void spi_bits(uint bits)
{
	spi_set_format(ST7735_SPI, bits, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
}

/* Command without waiting for the ring: the caller has drained the bus. */
static void st_cmd_raw(uint8_t c, const uint8_t *args, size_t n)
{
	streaming = false;	/* any command ends a RAMWR stream */
	spi_bits(8);
	mk_ili9225_set_cs(0);
	mk_ili9225_set_rs(0);	/* DC low: command */
	spi_write_blocking(ST7735_SPI, &c, 1);	/* returns once shifted out */
	mk_ili9225_set_rs(1);	/* DC high: data */
	if(n)
		spi_write_blocking(ST7735_SPI, args, n);
	mk_ili9225_set_cs(1);
	spi_bits(16);
}

static void st_cmd(uint8_t c, const uint8_t *args, size_t n)
{
	st_sync();
	st_cmd_raw(c, args, n);
}

static void st_cmd0(uint8_t c) { st_cmd(c, NULL, 0); }

static void st_window_raw(uint8_t x0, uint8_t y0, uint8_t x1, uint8_t y1);

/* Open the window x0..x1, y0..y1 (inclusive, landscape coordinates) and
 * start RAMWR. Leaves CS low, DC high, SPI in 16-bit mode. */
static void st_window(uint8_t x0, uint8_t y0, uint8_t x1, uint8_t y1)
{
	st_sync();
	st_window_raw(x0, y0, x1, y1);
}

static void st_window_raw(uint8_t x0, uint8_t y0, uint8_t x1, uint8_t y1)
{
	uint8_t ca[4] = { 0, (uint8_t)(x0 + ST7735_XOFF), 0, (uint8_t)(x1 + ST7735_XOFF) };
	uint8_t ra[4] = { 0, (uint8_t)(y0 + ST7735_YOFF), 0, (uint8_t)(y1 + ST7735_YOFF) };
	uint8_t c = ST_RAMWR;

	st_cmd_raw(ST_CASET, ca, 4);
	st_cmd_raw(ST_RASET, ra, 4);

	spi_bits(8);
	mk_ili9225_set_cs(0);
	mk_ili9225_set_rs(0);
	spi_write_blocking(ST7735_SPI, &c, 1);
	mk_ili9225_set_rs(1);
	spi_bits(16);
}

static void st_pixels(const uint16_t *px, size_t n)
{
	st_sync();
	mk_ili9225_spi_write16(px, n);
}

static void st_solid(uint16_t color, size_t n)
{
	uint16_t buf[32];
	for(unsigned i = 0; i < 32; i++)
		buf[i] = color;
	while(n) {
		size_t k = n > 32 ? 32 : n;
		st_pixels(buf, k);
		n -= k;
	}
}

unsigned mk_ili9225_init(void)
{
	static const uint8_t frm[]   = { 0x01, 0x2C, 0x2D };
	static const uint8_t frm3[]  = { 0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D };
	static const uint8_t invc[]  = { 0x07 };
	static const uint8_t pw1[]   = { 0xA2, 0x02, 0x84 };
	static const uint8_t pw2[]   = { 0xC5 };
	static const uint8_t pw3[]   = { 0x0A, 0x00 };
	static const uint8_t pw4[]   = { 0x8A, 0x2A };
	static const uint8_t pw5[]   = { 0x8A, 0xEE };
	static const uint8_t vm1[]   = { 0x0E };
	static const uint8_t mad[]   = { ST7735_MADCTL };
	static const uint8_t col[]   = { 0x05 };	/* 16 bit RGB565 */
	static const uint8_t gp[]    = { 0x02, 0x1C, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2D,
					 0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10 };
	static const uint8_t gn[]    = { 0x03, 0x1D, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D,
					 0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10 };

	/* Core 1 may have been reset mid-frame (Pico-GB does this when a game
	 * ends): drop whatever was queued. */
	if(dma_ch >= 0) {
		dma_channel_set_irq1_enabled(dma_ch, false);
		dma_channel_abort(dma_ch);
		/* A transfer that finished after core 1 was reset (or the
		 * RP2040-E13 abort IRQ) leaves INTR set: clear it, or the IRQ
		 * fires as soon as it is re-enabled and runs tail past head. */
		dma_channel_acknowledge_irq1(dma_ch);
	}
	dma_running = false;
	head = tail = 0;
	vp_x = 0; vp_y = 0; vp_w = ST7735_WIDTH; vp_h = ST7735_HEIGHT;
	while(spi_is_busy(ST7735_SPI))
		tight_loop_contents();
	streaming = false;
	mk_ili9225_set_cs(1);
	mk_ili9225_set_led(0);

	/* SPI clock: see ST7735_SPI_DIV. clk_peri / (CPSDVSR * (1 + SCR)). */
	spi_get_hw(ST7735_SPI)->cpsr = 2;
	hw_write_masked(&spi_get_hw(ST7735_SPI)->cr0,
			(ST7735_SPI_DIV / 2 - 1) << SPI_SSPCR0_SCR_LSB,
			SPI_SSPCR0_SCR_BITS);
	spi_bits(16);

	if(dma_ch < 0) {
		dma_channel_config c;
		dma_ch = dma_claim_unused_channel(true);
		c = dma_channel_get_default_config(dma_ch);
		channel_config_set_transfer_data_size(&c, DMA_SIZE_16);
		channel_config_set_read_increment(&c, true);
		channel_config_set_write_increment(&c, false);
		channel_config_set_dreq(&c, spi_get_dreq(ST7735_SPI, true));
		dma_channel_configure(dma_ch, &c, &spi_get_hw(ST7735_SPI)->dr,
				NULL, 0, false);
	}

	/* Hardware reset. */
	mk_ili9225_set_rst(1);
	mk_ili9225_delay_ms(5);
	mk_ili9225_set_rst(0);
	mk_ili9225_delay_ms(20);
	mk_ili9225_set_rst(1);
	mk_ili9225_delay_ms(150);

	st_cmd0(ST_SWRESET);	mk_ili9225_delay_ms(150);
	st_cmd0(ST_SLPOUT);	mk_ili9225_delay_ms(255);

	st_cmd(ST_FRMCTR1, frm, 3);
	st_cmd(ST_FRMCTR2, frm, 3);
	st_cmd(ST_FRMCTR3, frm3, 6);
	st_cmd(ST_INVCTR, invc, 1);
	st_cmd(ST_PWCTR1, pw1, 3);
	st_cmd(ST_PWCTR2, pw2, 1);
	st_cmd(ST_PWCTR3, pw3, 2);
	st_cmd(ST_PWCTR4, pw4, 2);
	st_cmd(ST_PWCTR5, pw5, 2);
	st_cmd(ST_VMCTR1, vm1, 1);
	st_cmd0(ST7735_INVERT ? ST_INVON : ST_INVOFF);
	st_cmd(ST_MADCTL, mad, 1);
	st_cmd(ST_COLMOD, col, 1);
	st_cmd(ST_GMCTRP1, gp, 16);
	st_cmd(ST_GMCTRN1, gn, 16);
	st_cmd0(ST_NORON);	mk_ili9225_delay_ms(10);
	st_cmd0(ST_DISPON);	mk_ili9225_delay_ms(100);

	mk_ili9225_set_led(1);
	return 0;
}

/* Start sending ring[tail]. Runs with the DMA IRQ masked (from the IRQ
 * itself, or from commit with interrupts off). */
static void __not_in_flash_func(ring_kick)(void)
{
	uint_fast8_t y;

	if(head == tail) {
		dma_running = false;
		return;
	}
	y = ring_y[tail % ST7735_RING];
	if(!streaming || y != next_y) {
		/* New frame, or rows were skipped: open rows y..end. Only once
		 * per frame, so a few microseconds here is fine. */
		while(spi_is_busy(ST7735_SPI))
			tight_loop_contents();
		st_window_raw(vp_x, vp_y + y, vp_x + vp_w - 1, vp_y + vp_h - 1);
		streaming = true;
	}
	next_y = y + 1;
	dma_running = true;
	dma_channel_transfer_from_buffer_now(dma_ch,
			ring[tail % ST7735_RING], vp_w);
}

static void __not_in_flash_func(ring_irq)(void)
{
	if(!(dma_hw->ints1 & (1u << dma_ch)))
		return;
	dma_hw->ints1 = 1u << dma_ch;
	if(!dma_running)	/* stale completion: nothing of ours in flight */
		return;
	tail++;
	ring_kick();
}

uint16_t *mk_st7735_line_buffer(void)
{
	/* Called on core 1. Wire up the IRQ here, on the core that runs it. */
	static bool irq_ready_on_this_launch;
	if(!irq_ready_on_this_launch || !irq_is_enabled(DMA_IRQ_1)) {
		if(irq_get_exclusive_handler(DMA_IRQ_1) != ring_irq)
			irq_set_exclusive_handler(DMA_IRQ_1, ring_irq);
		dma_channel_acknowledge_irq1(dma_ch);
		dma_channel_set_irq1_enabled(dma_ch, true);
		irq_set_enabled(DMA_IRQ_1, true);
		irq_ready_on_this_launch = true;
	}
	while(head - tail >= ST7735_RING)	/* ring full: SPI is the limit */
		tight_loop_contents();
	return ring[head % ST7735_RING];
}

void mk_st7735_set_viewport(uint8_t x, uint8_t y, uint8_t w, uint8_t h,
		uint16_t bar_color)
{
	if(!w || !h || x + w > ST7735_WIDTH || y + h > ST7735_HEIGHT) {
		x = 0; y = 0; w = ST7735_WIDTH; h = ST7735_HEIGHT;
	}
	st_sync();	/* ring empty: the IRQ is not using the viewport */
	vp_x = x; vp_y = y; vp_w = w; vp_h = h;
	/* Bars: top, bottom, left, right. */
	mk_ili9225_fill_rect(0, 0, ST7735_WIDTH, y, bar_color);
	mk_ili9225_fill_rect(0, y + h, ST7735_WIDTH, ST7735_HEIGHT - (y + h), bar_color);
	mk_ili9225_fill_rect(0, y, x, h, bar_color);
	mk_ili9225_fill_rect(x + w, y, ST7735_WIDTH - (x + w), h, bar_color);
}

void mk_st7735_line_commit(uint_fast8_t y)
{
	uint32_t save;

	ring_y[head % ST7735_RING] = y;
	save = save_and_disable_interrupts();
	head++;
	if(!dma_running)
		ring_kick();
	restore_interrupts(save);
}

void mk_ili9225_exit(void)
{
	st_cmd0(ST_DISPOFF);
	mk_ili9225_set_led(0);
}

void mk_ili9225_display_control(bool invert, ili9225_color_mode_e colour_mode)
{
	/* ILI9225 semantics: invert=true is REV=1, the normal picture that
	 * mk_ili9225.c's init sets and main.c always passes. */
	st_cmd0((!invert != ST7735_INVERT) ? ST_INVON : ST_INVOFF);
	st_cmd0(colour_mode == ILI9225_COLOR_MODE_8COLOR ? ST_IDMON : ST_IDMOFF);
}

void mk_ili9225_invert_display(bool invert)
{
	st_cmd0((invert != ST7735_INVERT) ? ST_INVON : ST_INVOFF);
}

/* No ST7735 equivalent worth exposing; kept so main.c links. */
void mk_ili9225_set_drive_freq(uint16_t f) { (void)f; }
void mk_ili9225_power_control(uint8_t drive_power, bool sleep)
{
	(void)drive_power;
	st_cmd0(sleep ? 0x10 /* SLPIN */ : ST_SLPOUT);
}

/* Landscape coordinates: x 0..159, y 0..127. */
void mk_ili9225_set_window(uint16_t hor_start, uint16_t hor_end,
		uint16_t vert_start, uint16_t vert_end)
{
	st_window(hor_start, vert_start, hor_end, vert_end);
	mk_ili9225_set_cs(1);
}

void mk_ili9225_set_address(uint8_t x, uint8_t y)
{
	st_window(x, y, ST7735_WIDTH - 1, ST7735_HEIGHT - 1);
	mk_ili9225_set_cs(1);
}

/* Select display row y for the next write_pixels() of one full line. */
void mk_ili9225_set_x(uint8_t y)
{
	st_window(0, y, ST7735_WIDTH - 1, y);
	mk_ili9225_set_cs(1);
}

void mk_ili9225_write_pixels_start(void)
{
	/* Window was set by set_x/set_address; re-issue RAMWR. */
	uint8_t c = ST_RAMWR;
	spi_bits(8);
	mk_ili9225_set_cs(0);
	mk_ili9225_set_rs(0);
	spi_write_blocking(ST7735_SPI, &c, 1);
	mk_ili9225_set_rs(1);
	spi_bits(16);
}

void mk_ili9225_write_pixels_end(void)
{
	mk_ili9225_set_cs(1);
}

void mk_ili9225_write_pixels(const uint16_t *pixels, uint_fast16_t nmemb)
{
	assert(pixels != NULL);
	assert(nmemb > 0);
	mk_ili9225_write_pixels_start();
	st_pixels(pixels, nmemb);
	mk_ili9225_write_pixels_end();
}

void mk_ili9225_fill_rect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint16_t color)
{
	if(x >= ST7735_WIDTH || y >= ST7735_HEIGHT || !w || !h)
		return;
	if(x + w > ST7735_WIDTH)  w = ST7735_WIDTH - x;
	if(y + h > ST7735_HEIGHT) h = ST7735_HEIGHT - y;
	st_window(x, y, x + w - 1, y + h - 1);
	st_solid(color, (size_t)w * h);
	mk_ili9225_set_cs(1);
}

void mk_ili9225_fill(uint16_t color)
{
	mk_ili9225_fill_rect(0, 0, ST7735_WIDTH, ST7735_HEIGHT, color);
}

void mk_ili9225_pixel(uint8_t x, uint8_t y, uint16_t color)
{
	mk_ili9225_fill_rect(x, y, 1, 1, color);
}

void mk_ili9225_blit(uint16_t *fbuf, uint8_t x, uint8_t y, uint8_t w, uint8_t h)
{
	if(x + w > ST7735_WIDTH || y + h > ST7735_HEIGHT)
		return;
	st_window(x, y, x + w - 1, y + h - 1);
	st_pixels(fbuf, (size_t)w * h);
	mk_ili9225_set_cs(1);
}

void mk_ili9225_text(char *s, uint8_t x, uint8_t y, uint16_t color, uint16_t bgcolor)
{
	uint16_t fbuf[8*8];
	for(size_t i = 0; s[i]; i++) {
		if(x + 8u > ST7735_WIDTH)
			break;
		mk_ili9225_get_letter(fbuf, s[i], color, bgcolor);
		mk_ili9225_blit(fbuf, x, y, 8, 8);
		x += 8;
	}
}

/* 8x8 font, copied unchanged from mk_ili9225.c (Pico-GB, MIT). */
void mk_ili9225_get_letter(uint16_t *fbuf,char l,uint16_t color,uint16_t bgcolor) {
	uint8_t letter[8];
	uint8_t row;
	
	switch(l)
	{
		case 'a':
		case 'A':
		{
			const uint8_t letter_[8]={0b00111100,
						              0b01100110,
						              0b01100110,
						              0b01111110,
						              0b01100110,
						              0b01100110,
						              0b01100110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case 'b':
		case 'B':
		{
			const uint8_t letter_[8]={0b01111100,
						              0b01100110,
						              0b01100110,
						              0b01111100,
						              0b01100110,
						              0b01100110,
						              0b01111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'c':
		case 'C':
		{
			const uint8_t letter_[8]={0b00011110,
						              0b00110000,
						              0b01100000,
						              0b01100000,
						              0b01100000,
						              0b00110000,
						              0b00011110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'd':
		case 'D':
		{
			const uint8_t letter_[8]={0b01111000,
						              0b01101100,
						              0b01100110,
						              0b01100110,
						              0b01100110,
						              0b01101100,
						              0b01111000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'e':
		case 'E':
		{
			const uint8_t letter_[8]={0b01111110,
						              0b01100000,
						              0b01100000,
						              0b01111000,
						              0b01100000,
						              0b01100000,
						              0b01111110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'f':
		case 'F':
		{
			const uint8_t letter_[8]={0b01111110,
						              0b01100000,
						              0b01100000,
						              0b01111000,
						              0b01100000,
						              0b01100000,
						              0b01100000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'g':
		case 'G':
		{
			const uint8_t letter_[8]={0b00111100,
						              0b01100110,
						              0b01100000,
						              0b01101110,
						              0b01100110,
						              0b01100110,
						              0b00111110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'h':
		case 'H':
		{
			const uint8_t letter_[8]={0b01100110,
						              0b01100110,
						              0b01100110,
						              0b01111110,
						              0b01100110,
						              0b01100110,
						              0b01100110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'i':
		case 'I':
		{
			const uint8_t letter_[8]={0b00111100,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'j':
		case 'J':
		{
			const uint8_t letter_[8]={0b00000110,
						              0b00000110,
						              0b00000110,
						              0b00000110,
						              0b00000110,
						              0b01100110,
						              0b00111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'k':
		case 'K':
		{
			const uint8_t letter_[8]={0b11000110,
						              0b11001100,
						              0b11011000,
						              0b11110000,
						              0b11011000,
						              0b11001100,
						              0b11000110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'l':
		case 'L':
		{
			const uint8_t letter_[8]={0b01100000,
						              0b01100000,
						              0b01100000,
						              0b01100000,
						              0b01100000,
						              0b01100000,
						              0b01111110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'm':
		case 'M':
		{
			const uint8_t letter_[8]={0b11000110,
						              0b11101110,
						              0b11111110,
						              0b11010110,
						              0b11000110,
						              0b11000110,
						              0b11000110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'n':
		case 'N':
		{
			const uint8_t letter_[8]={0b11000110,
						              0b11100110,
						              0b11110110,
						              0b11011110,
						              0b11001110,
						              0b11000110,
						              0b11000110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'o':
		case 'O':
		{
			const uint8_t letter_[8]={0b00111100,
						              0b01100110,
						              0b01100110,
						              0b01100110,
						              0b01100110,
						              0b01100110,
						              0b00111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'p':
		case 'P':
		{
			const uint8_t letter_[8]={0b01111100,
						              0b01100110,
						              0b01100110,
						              0b01111100,
						              0b01100000,
						              0b01100000,
						              0b01100000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'q':
		case 'Q':
		{
			const uint8_t letter_[8]={0b01111000,
						              0b11001100,
						              0b11001100,
						              0b11001100,
						              0b11001100,
						              0b11011100,
						              0b01111110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'r':
		case 'R':
		{
			const uint8_t letter_[8]={0b01111100,
						              0b01100110,
						              0b01100110,
						              0b01111100,
						              0b01101100,
						              0b01100110,
						              0b01100110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 's':
		case 'S':
		{
			const uint8_t letter_[8]={0b00111100,
						              0b01100110,
						              0b01110000,
						              0b00111100,
						              0b00001110,
						              0b01100110,
						              0b00111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 't':
		case 'T':
		{
			const uint8_t letter_[8]={0b01111110,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'u':
		case 'U':
		{
			const uint8_t letter_[8]={0b01100110,
						              0b01100110,
						              0b01100110,
						              0b01100110,
						              0b01100110,
						              0b01100110,
						              0b00111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'v':
		case 'V':
		{
			const uint8_t letter_[8]={0b01100110,
						              0b01100110,
						              0b01100110,
						              0b01100110,
						              0b00111100,
						              0b00111100,
						              0b00011000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'w':
		case 'W':
		{
			const uint8_t letter_[8]={0b11000110,
						              0b11000110,
						              0b11000110,
						              0b11010110,
						              0b11111110,
						              0b11101110,
						              0b11000110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'x':
		case 'X':
		{
			const uint8_t letter_[8]={0b11000011,
						              0b01100110,
						              0b00111100,
						              0b00011000,
						              0b00111100,
						              0b01100110,
						              0b11000011,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'y':
		case 'Y':
		{
			const uint8_t letter_[8]={0b11000011,
						              0b01100110,
						              0b00111100,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case 'z':
		case 'Z':
		{
			const uint8_t letter_[8]={0b11111110,
						              0b00001100,
						              0b00011000,
						              0b00110000,
						              0b01100000,
						              0b11000000,
						              0b11111110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case '-':
		{
			const uint8_t letter_[8]={0b00000000,
						              0b00000000,
						              0b00000000,
									  0b01111110,
						              0b00000000,
						              0b00000000,
						              0b00000000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case '(':
		case '[':
		case '{':
		{
			const uint8_t letter_[8]={0b00001100,
						              0b00011000,
						              0b00110000,
									  0b00110000,
						              0b00110000,
						              0b00011000,
						              0b00001100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

        case ')':
		case ']':
		case '}':
		{
			const uint8_t letter_[8]={0b00110000,
						              0b00011000,
						              0b00001100,
									  0b00001100,
						              0b00001100,
						              0b00011000,
						              0b00110000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case ',':
		{
			const uint8_t letter_[8]={0b00000000,
						              0b00000000,
						              0b00000000,
									  0b00000000,
						              0b00000000,
						              0b00011000,
						              0b00011000,
						              0b00110000};
			memcpy(letter,letter_,8);
			break;
		}

		case '.':
		{
			const uint8_t letter_[8]={0b00000000,
						              0b00000000,
						              0b00000000,
									  0b00000000,
						              0b00000000,
						              0b00011000,
						              0b00011000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '!':
		{
			const uint8_t letter_[8]={0b00011000,
						              0b00011000,
						              0b00011000,
									  0b00011000,
						              0b00011000,
						              0b00000000,
						              0b00011000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '&':
		{
			const uint8_t letter_[8]={0b00111000,
						              0b01101100,
						              0b01101000,
									  0b01110110,
						              0b11011100,
						              0b11001110,
						              0b01111011,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '\'':
		{
			const uint8_t letter_[8]={0b00011000,
						              0b00011000,
						              0b00110000,
									  0b00000000,
						              0b00000000,
						              0b00000000,
						              0b00000000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '0':
		{
			const uint8_t letter_[8]={0b00111100,
						              0b01100110,
						              0b01101110,
									  0b01111110,
						              0b01110110,
						              0b01100110,
						              0b00111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '1':
		{
			const uint8_t letter_[8]={0b00011000,
						              0b00111000,
						              0b01111000,
									  0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '2':
		{
			const uint8_t letter_[8]={0b00111100,
						              0b01100110,
						              0b00000110,
									  0b00001100,
						              0b00011000,
						              0b00110000,
						              0b01111110,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '3':
		{
			const uint8_t letter_[8]={0b00111100,
						              0b01100110,
						              0b00000110,
									  0b00011100,
						              0b00000110,
						              0b01100110,
						              0b00111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '4':
		{
			const uint8_t letter_[8]={0b00011100,
						              0b00111100,
						              0b01101100,
									  0b11001100,
						              0b11111110,
						              0b00001100,
						              0b00001100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '5':
		{
			const uint8_t letter_[8]={0b01111110,
						              0b01100000,
						              0b01111100,
									  0b00000110,
						              0b00000110,
						              0b01100110,
						              0b00111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '6':
		{
			const uint8_t letter_[8]={0b00011100,
						              0b00110000,
						              0b01100000,
									  0b01111100,
						              0b01100110,
						              0b01100110,
						              0b00111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '7':
		{
			const uint8_t letter_[8]={0b01111110,
						              0b00000110,
						              0b00000110,
									  0b00001100,
						              0b00011000,
						              0b00011000,
						              0b00011000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '8':
		{
			const uint8_t letter_[8]={0b00111100,
						              0b01100110,
						              0b01100110,
									  0b00111100,
						              0b01100110,
						              0b01100110,
						              0b00111100,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		case '9':
		{
			const uint8_t letter_[8]={0b00111100,
						              0b01100110,
						              0b01100110,
									  0b00111110,
						              0b00000110,
						              0b00001100,
						              0b00111000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}

		default:
		{
			const uint8_t letter_[8]={0b00000000,
						              0b00000000,
						              0b00000000,
						              0b00000000,
						              0b00000000,
						              0b00000000,
						              0b00000000,
						              0b00000000};
			memcpy(letter,letter_,8);
			break;
		}
	}

	for(uint8_t y=0;y<8;y++) {
		row=letter[y];
		for(uint8_t x=0;x<8;x++) {
			if(row & 128) {
				fbuf[y*8+x]=color;
			} else {
				fbuf[y*8+x]=bgcolor;
			}
			row=row<<1;
		}
	}
}

