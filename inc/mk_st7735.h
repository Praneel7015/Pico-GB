#pragma once
#include <stdint.h>
/* ST7735 1.8" module in landscape. */
#define ST7735_WIDTH  160u
#define ST7735_HEIGHT 128u

/**
 * Game picture path, for core 1. Fill the buffer returned by
 * mk_st7735_line_buffer() with one viewport-wide row, then call
 * mk_st7735_line_commit(row), row counted from the top of the viewport. Returns at once; rows are sent by DMA in the
 * background. Blocks only when ST7735_RING rows are already queued.
 */
uint16_t *mk_st7735_line_buffer(void);
void mk_st7735_line_commit(uint_fast8_t y);

/**
 * Stream the picture into a w x h rectangle at (x, y) and paint the rest of
 * the panel bar_color (RGB565). Use it to letterbox/pillarbox a picture
 * that is scaled to fit without cropping. Call before streaming a frame;
 * mk_ili9225_init() resets it to the whole panel.
 */
void mk_st7735_set_viewport(uint8_t x, uint8_t y, uint8_t w, uint8_t h,
		uint16_t bar_color);

/* RGB565 helper for bar colours. */
#define ST7735_RGB(r, g, b) \
	((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
