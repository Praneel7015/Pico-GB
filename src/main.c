/**
 * Copyright (C) 2022 by Mahyar Koshkouei <mk@deltabeard.com>
 * 
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted.
 * 
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR
 * OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

// Peanut-GB emulator settings
#define ENABLE_LCD	1
#define ENABLE_SOUND	1
#if HANDHELD_APP
#include "handheld_boot.h"
#endif
#define ENABLE_SDCARD	1
#define PEANUT_GB_HIGH_LCD_ACCURACY 1
#define PEANUT_GB_USE_BIOS 0

/* Use DMA for all drawing to LCD. Benefits aren't fully realised at the moment
 * due to busy loops waiting for DMA completion. */
#define USE_DMA		0

/**
 * Reducing VSYNC calculation to lower multiple.
 * When setting a clock IRQ to DMG_CLOCK_FREQ_REDUCED, count to
 * SCREEN_REFRESH_CYCLES_REDUCED to obtain the time required each VSYNC.
 * DMG_CLOCK_FREQ_REDUCED = 2^18, and SCREEN_REFRESH_CYCLES_REDUCED = 4389.
 * Currently unused.
 */
#define VSYNC_REDUCTION_FACTOR 16u
#define SCREEN_REFRESH_CYCLES_REDUCED (SCREEN_REFRESH_CYCLES/VSYNC_REDUCTION_FACTOR)
#define DMG_CLOCK_FREQ_REDUCED (DMG_CLOCK_FREQ/VSYNC_REDUCTION_FACTOR)

/* C Headers */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* RP2040 Headers */
#include <hardware/pio.h>
#include <hardware/clocks.h>
#include <hardware/dma.h>
#include <hardware/spi.h>
#include <hardware/sync.h>
#include <hardware/flash.h>
#include <hardware/timer.h>
#include <hardware/vreg.h>
#include <pico/bootrom.h>
#include <pico/stdio.h>
#include <pico/stdlib.h>
#include <pico/multicore.h>
#include <sys/unistd.h>
#include <hardware/irq.h>

/* Project headers */
#include "hedley.h"
#include "minigb_apu.h"
/** Definition of ROM data
 * We're going to erase and reprogram a region 1Mb from the start of the flash
 * Once done, we can access this at XIP_BASE + 1Mb.
 * Game Boy DMG ROM size ranges from 32768 bytes (e.g. Tetris) to 1,048,576 bytes (e.g. Pokemod Red)
 */
#define FLASH_TARGET_OFFSET (1024 * 1024)
static const uint8_t *const rom = (const uint8_t *) (XIP_BASE + FLASH_TARGET_OFFSET);
/* The first ROM banks are copied to RAM: faster than reading flash.
 * Game Boy Color support needs 32 KiB more for WRAM and VRAM, so it
 * keeps banks 0 and 1 only. */
#if PEANUT_FULL_GBC_SUPPORT
static unsigned char rom_bank0[32768];
#else
static unsigned char rom_bank0[65536];
#endif

/* Read the ROM straight from rom_bank0 (RAM) or flash in the CPU's hot
 * path, instead of through the gb_rom_read() callback. */
#define PEANUT_GB_ROM0_READ(gb, a) (rom_bank0[(a)])
#define PEANUT_GB_ROM_READ(gb, a) \
	((a) < sizeof(rom_bank0) ? rom_bank0[(a)] : rom[(a)])
#include "peanut_gb.h"
#include "mk_ili9225.h"
#if USE_ST7735
#include "mk_st7735.h"
/* The Game Boy is 160x144, the ST7735 is 160x128. ST7735_GB_MODE:
 * 0 = fit (default): scale both axes by 8/9 (drop every 9th line and
 *     column) to 143x128, keeping the aspect ratio. Nothing is cut off;
 *     the 17 spare columns become bars, 8 left and 9 right.
 * 1 = stretch: drop every 9th line only. Full width, slightly squashed.
 * 2 = crop: drop 8 lines at the top and bottom. Sharpest, loses edges. */
#ifndef ST7735_GB_MODE
#define ST7735_GB_MODE 0
#endif
/* Bar colour (RGB565), e.g. -DST7735_BAR_COLOR=0x2104 for dark grey. */
#ifndef ST7735_BAR_COLOR
#define ST7735_BAR_COLOR 0x0000
#endif
#if ST7735_GB_MODE == 0
#define GB_VIEW_W 143u	/* 160 minus columns 8, 17, ... 152 */
#else
#define GB_VIEW_W 160u
#endif
#define MENU_ROWS (ST7735_HEIGHT/8)
#else
#define MENU_ROWS 22
#endif
#include "sdcard.h"
#include "i2s.h"
#include "gbcolors.h"

/* GPIO Connections. */
#define GPIO_UP		2
#define GPIO_DOWN	3
#define GPIO_LEFT	4
#define GPIO_RIGHT	5
#define GPIO_A		6
#define GPIO_B		7
#define GPIO_SELECT	8
#define GPIO_START	9
#define GPIO_CS		17
#define GPIO_CLK	18
#define GPIO_SDA	19
#define GPIO_RS		20
#define GPIO_RST	21
#define GPIO_LED	22

#if ENABLE_SOUND
/**
 * Global variables for audio task
 * stream contains N=AUDIO_SAMPLES samples
 * each sample is 32 bits
 * 16 bits for the left channel + 16 bits for the right channel in stereo interleaved format)
 * This is intended to be played at AUDIO_SAMPLE_RATE Hz
 */
uint16_t *stream;
#endif


static uint8_t ram[32768];
static int lcd_line_busy = 0;
static palette_t palette;	// Colour palette
static uint8_t manual_palette_selected=0;
/* select + A: draw every other frame and run without waiting for sound */
static bool fast_forward;
#if PEANUT_FULL_GBC_SUPPORT
/* Colour game: the 64 RGB565 colours in use for the line in pixels_buffer,
 * copied by core 0 so a palette change for a later line can't leak in. */
static uint16_t cgb_line_pal[64];
static bool cgb_game;	/* gb.cgb.cgbMode of the running game */
#endif

static struct
{
	unsigned a	: 1;
	unsigned b	: 1;
	unsigned select	: 1;
	unsigned start	: 1;
	unsigned right	: 1;
	unsigned left	: 1;
	unsigned up	: 1;
	unsigned down	: 1;
} prev_joypad_bits;

/* Multicore command structure. */
union core_cmd {
    struct {
	/* Does nothing. */
#define CORE_CMD_NOP		0
	/* Set line "data" on the LCD. Pixel data is in pixels_buffer. */
#define CORE_CMD_LCD_LINE	1
	/* Control idle mode on the LCD. Limits colours to 2 bits. */
#define CORE_CMD_IDLE_SET	2
	/* Set a specific pixel. For debugging. */
#define CORE_CMD_SET_PIXEL	3
	uint8_t cmd;
	uint8_t unused1;
	uint8_t unused2;
	uint8_t data;
    };
    uint32_t full;
};

/* Pixel data is stored in here. */
static uint8_t pixels_buffer[LCD_WIDTH];

#define putstdio(x) write(1, x, strlen(x))

/* Functions required for communication with the ILI9225. */
void mk_ili9225_set_rst(bool state)
{
	gpio_put(GPIO_RST, state);
}

void mk_ili9225_set_rs(bool state)
{
	gpio_put(GPIO_RS, state);
}

void mk_ili9225_set_cs(bool state)
{
	gpio_put(GPIO_CS, state);
}

void mk_ili9225_set_led(bool state)
{
	gpio_put(GPIO_LED, state);
}

void mk_ili9225_spi_write16(const uint16_t *halfwords, size_t len)
{
	spi_write16_blocking(spi0, halfwords, len);
}

void mk_ili9225_delay_ms(unsigned ms)
{
	sleep_ms(ms);
}

/**
 * Returns a byte from the ROM file at the given address.
 */
uint8_t gb_rom_read(struct gb_s *gb, const uint_fast32_t addr)
{
	(void) gb;
	if(addr < sizeof(rom_bank0))
		return rom_bank0[addr];

	return rom[addr];
}

/**
 * Returns a byte from the cartridge RAM at the given address.
 */
uint8_t gb_cart_ram_read(struct gb_s *gb, const uint_fast32_t addr)
{
	(void) gb;
	/* Up to 128 KiB is addressable (MBC5), only 32 KiB is kept. Like a
	 * cartridge with 32 KiB, higher banks mirror the first four: games
	 * that size the RAM by writing every bank (uCity) then find 4 banks,
	 * where reading 0xFF made them find none. */
	return ram[addr & (sizeof(ram) - 1)];
}

/**
 * Writes a given byte to the cartridge RAM at the given address.
 */
#ifndef ENABLE_AUTOSAVE
#define ENABLE_AUTOSAVE 1
#endif
/* Auto-save: the game changed its battery RAM (its save), on this frame. */
static bool ram_dirty;
static uint32_t frame_count, ram_dirty_frame, last_autosave_frame;

void gb_cart_ram_write(struct gb_s *gb, const uint_fast32_t addr,
		       const uint8_t val)
{
	uint8_t *p = &ram[addr & (sizeof(ram) - 1)];
	if(*p != val) {
		*p = val;
		ram_dirty = true;
		ram_dirty_frame = frame_count;
	}
}

/**
 * Ignore all errors.
 */
void gb_error(struct gb_s *gb, const enum gb_error_e gb_err, const uint16_t addr)
{
#if 1
	const char* gb_err_str[4] = {
			"UNKNOWN",
			"INVALID OPCODE",
			"INVALID READ",
			"INVALID WRITE"
		};
	printf("Error %d occurred: %s at %04X\n.\n", gb_err, gb_err_str[gb_err], addr);
//	abort();
#endif
}

#if ENABLE_LCD 
#if USE_ST7735
/* Average two RGB565 pixels, channel by channel. */
static inline uint16_t rgb565_avg(uint16_t a, uint16_t b)
{
	return (uint16_t)(((a & 0xF7DEu) >> 1) + ((b & 0xF7DEu) >> 1) + (a & b & 0x0821u));
}

/* Every pixel value to RGB565 through one 64-entry table: dmg_lut for
 * Game Boy games, cgb_line_pal for Game Boy Color games. */
static uint16_t dmg_lut[64];

static void build_dmg_lut(void)
{
	for(unsigned int p = 0; p < 64; p++) {
		/* palette has 3 rows: 0x30 (never drawn) would read past it. */
		unsigned int row = (p & LCD_PALETTE_ALL) >> 4;
		dmg_lut[p] = row < 3 ? palette[row][p & 3] : 0;
	}
}

static inline uint16_t gb_px(const uint16_t *pal, uint8_t p)
{
	return pal[p & 0x3F];
}

/* One Game Boy line to GB_VIEW_W panel pixels. */
static inline void gb_scale_row(uint16_t *dst, const uint16_t *pal,
		const uint8_t *src)
{
#if ST7735_GB_MODE == 0
	/* 9 columns -> 8: columns 7 and 8 of each group are averaged. */
	unsigned int sx = 0, dx = 0;
	while(sx + 9 <= LCD_WIDTH) {
		for(unsigned int k = 0; k < 7; k++)
			dst[dx++] = gb_px(pal, src[sx + k]);
		dst[dx++] = rgb565_avg(gb_px(pal, src[sx + 7]),
				gb_px(pal, src[sx + 8]));
		sx += 9;
	}
	while(sx < LCD_WIDTH)	/* last 7 columns (160 = 17 * 9 + 7) */
		dst[dx++] = gb_px(pal, src[sx++]);
#else
	for(unsigned int x = 0; x < LCD_WIDTH; x++)
		dst[x] = gb_px(pal, src[x]);
#endif
}
#endif

void core1_lcd_draw_line(const uint_fast8_t line)
{
#if USE_ST7735
#if PEANUT_FULL_GBC_SUPPORT
	const uint16_t *pal = cgb_game ? cgb_line_pal : dmg_lut;
#else
	const uint16_t *pal = dmg_lut;
#endif
	uint_fast8_t y;

#if ST7735_GB_MODE == 2
	/* Crop: show lines 8..135. */
	if(line < 8 || line >= 8 + ST7735_HEIGHT) {
		__atomic_store_n(&lcd_line_busy, 0, __ATOMIC_SEQ_CST);
		return;
	}
	y = line - 8;
	uint16_t *fb = mk_st7735_line_buffer();
	for(unsigned int x = 0; x < LCD_WIDTH; x++)
		fb[x] = gb_px(pal, pixels_buffer[x]);
#else
	/* Scale 144 lines to 128: every 9 lines become 8, lines 7 and 8 of
	 * each group are averaged so no detail is dropped. Mode 0 does the
	 * same across (160 -> 143 columns) to keep the aspect ratio. */
	static uint16_t held[LCD_WIDTH];
	const unsigned phase = line % 9;
	uint16_t *fb;

	y = line - line / 9 - (phase == 8);
	if(phase == 7) {
		gb_scale_row(held, pal, pixels_buffer);
		__atomic_store_n(&lcd_line_busy, 0, __ATOMIC_SEQ_CST);
		return;
	}
	fb = mk_st7735_line_buffer();
	gb_scale_row(fb, pal, pixels_buffer);
	if(phase == 8)
		for(unsigned int x = 0; x < GB_VIEW_W; x++)
			fb[x] = rgb565_avg(fb[x], held[x]);
#endif

	/* pixels_buffer is consumed: let core 0 emulate the next line. */
	__atomic_store_n(&lcd_line_busy, 0, __ATOMIC_SEQ_CST);
	mk_st7735_line_commit(y);
#else
	static uint16_t fb[LCD_WIDTH];

#if PEANUT_FULL_GBC_SUPPORT
	if(cgb_game)
		for(unsigned int x = 0; x < LCD_WIDTH; x++)
			fb[x] = cgb_line_pal[pixels_buffer[x] & 0x3F];
	else
#endif
	for(unsigned int x = 0; x < LCD_WIDTH; x++)
	{
		fb[x] = palette[(pixels_buffer[x] & LCD_PALETTE_ALL) >> 4]
				[pixels_buffer[x] & 3];
	}

	mk_ili9225_set_x(line + 16);
	mk_ili9225_write_pixels(fb, LCD_WIDTH);
	__atomic_store_n(&lcd_line_busy, 0, __ATOMIC_SEQ_CST);
#endif
}

_Noreturn
void main_core1(void)
{
	union core_cmd cmd;

	/* Initialise and control LCD on core 1. */
	mk_ili9225_init();

	/* Clear LCD screen. */
	mk_ili9225_fill(0x0000);

	/* Set LCD window to DMG size. */
#if USE_ST7735
	mk_st7735_set_viewport((ST7735_WIDTH - GB_VIEW_W) / 2, 0,
			GB_VIEW_W, ST7735_HEIGHT, ST7735_BAR_COLOR);
#else
	mk_ili9225_fill_rect(31,16,LCD_WIDTH,LCD_HEIGHT,0x0000);
#endif

	// Sleep used for debugging LCD window.
	//sleep_ms(1000);

	/* Handle commands coming from core0. */
	while(1)
	{
		cmd.full = multicore_fifo_pop_blocking();
		switch(cmd.cmd)
		{
		case CORE_CMD_LCD_LINE:
			core1_lcd_draw_line(cmd.data);
			break;

		case CORE_CMD_IDLE_SET:
			mk_ili9225_display_control(true, cmd.data);
			break;

		case CORE_CMD_NOP:
		default:
			break;
		}
	}

	HEDLEY_UNREACHABLE();
}
#endif

#if ENABLE_LCD
void lcd_draw_line(struct gb_s *gb, const uint8_t pixels[LCD_WIDTH],
		   const uint_fast8_t line)
{
	union core_cmd cmd;

	/* Wait until previous line is sent. */
	while(__atomic_load_n(&lcd_line_busy, __ATOMIC_SEQ_CST))
		tight_loop_contents();

	memcpy(pixels_buffer, pixels, LCD_WIDTH);
#if PEANUT_FULL_GBC_SUPPORT
	if(gb->cgb.cgbMode)
		memcpy(cgb_line_pal, gb->cgb.fixPalette, sizeof(cgb_line_pal));
#endif
	
	/* Populate command. */
	cmd.cmd = CORE_CMD_LCD_LINE;
	cmd.data = line;

	__atomic_store_n(&lcd_line_busy, 1, __ATOMIC_SEQ_CST);
	multicore_fifo_push_blocking(cmd.full);
}
#endif

#if ENABLE_SDCARD
/**
 * Load a save file from the SD card
 */
void read_cart_ram_file(struct gb_s *gb) {
	char filename[16];
	uint_fast32_t save_size;
	UINT br;
	
	gb_get_rom_name(gb,filename);
	save_size=gb_get_save_size(gb);
	if(save_size>0) {
		sd_card_t *pSD=sd_get_by_num(0);
		FRESULT fr=f_mount(&pSD->fatfs,pSD->pcName,1);
		if (FR_OK!=fr) {
			printf("E f_mount error: %s (%d)\n",FRESULT_str(fr),fr);
			return;
		}

		FIL fil;
		fr=f_open(&fil,filename,FA_READ);
		if (fr==FR_OK) {
			f_read(&fil,ram,f_size(&fil)<sizeof(ram)?f_size(&fil):sizeof(ram),&br);
		} else {
			printf("E f_open(%s) error: %s (%d)\n",filename,FRESULT_str(fr),fr);
		}
		
		fr=f_close(&fil);
		if(fr!=FR_OK) {
			printf("E f_close error: %s (%d)\n", FRESULT_str(fr), fr);
		}
		f_unmount(pSD->pcName);
	}
	printf("I read_cart_ram_file(%s) COMPLETE (%lu bytes)\n",filename,save_size);
}

/**
 * Write a save file to the SD card
 */
void write_cart_ram_file(struct gb_s *gb) {
	char filename[16];
	uint_fast32_t save_size;
	UINT bw;
	
	gb_get_rom_name(gb,filename);
	save_size=gb_get_save_size(gb);
	if(save_size>sizeof(ram))
		save_size=sizeof(ram);	/* only 32 KiB of cartridge RAM is kept */
	if(save_size>0) {
		sd_card_t *pSD=sd_get_by_num(0);
		FRESULT fr=f_mount(&pSD->fatfs,pSD->pcName,1);
		if (FR_OK!=fr) {
			printf("E f_mount error: %s (%d)\n",FRESULT_str(fr),fr);
			return;
		}

		FIL fil;
		fr=f_open(&fil,filename,FA_CREATE_ALWAYS | FA_WRITE);
		if (fr==FR_OK) {
			f_write(&fil,ram,save_size,&bw);
		} else {
			printf("E f_open(%s) error: %s (%d)\n",filename,FRESULT_str(fr),fr);
		}
		
		fr=f_close(&fil);
		if(fr!=FR_OK) {
			printf("E f_close error: %s (%d)\n", FRESULT_str(fr), fr);
		}
		f_unmount(pSD->pcName);
	}
	printf("I write_cart_ram_file(%s) COMPLETE (%lu bytes)\n",filename,save_size);
}

/**
 * Load a .gb rom file in flash from the SD card 
 */ 
bool load_cart_rom_file(char *filename) {
	UINT br;
	/* rom_bank0 is only filled once the game starts: use it as the sector
	 * buffer instead of 4 KiB of the 4 KiB stack. */
	uint8_t *buffer=rom_bank0;
	bool mismatch=false;
	bool loaded=false;
	sd_card_t *pSD=sd_get_by_num(0);
	FRESULT fr=f_mount(&pSD->fatfs,pSD->pcName,1);
	if (FR_OK!=fr) {
		printf("E f_mount error: %s (%d)\n",FRESULT_str(fr),fr);
		return false;
	}
	FIL fil;
	fr=f_open(&fil,filename,FA_READ);
	if (fr==FR_OK && f_size(&fil)>PICO_FLASH_SIZE_BYTES-FLASH_TARGET_OFFSET) {
		/* Writing on would run past the end of the flash, which wraps
		 * around and erases this program. */
		printf("E %s: %lu bytes, the flash holds %u\n",filename,
		       (unsigned long)f_size(&fil),PICO_FLASH_SIZE_BYTES-FLASH_TARGET_OFFSET);
	} else if (fr==FR_OK) {
		uint32_t flash_target_offset=FLASH_TARGET_OFFSET;
		for(;;) {
			f_read(&fil,buffer,FLASH_SECTOR_SIZE,&br);
			if(br==0) break; /* end of file */

			printf("I Erasing target region...\n");
			flash_range_erase(flash_target_offset,FLASH_SECTOR_SIZE);
			printf("I Programming target region...\n");
			flash_range_program(flash_target_offset,buffer,FLASH_SECTOR_SIZE);
			
			/* Read back target region and check programming */
			printf("I Done. Reading back target region...\n");
			for(uint32_t i=0;i<FLASH_SECTOR_SIZE;i++) {
				if(rom[flash_target_offset-FLASH_TARGET_OFFSET+i]!=buffer[i]) {
					mismatch=true;
				}
			}

			/* Next sector */
			flash_target_offset+=FLASH_SECTOR_SIZE;
		}
		if(!mismatch) {
	        printf("I Programming successful!\n");
			loaded=true;
		} else {
			printf("E Programming failed!\n");
		}
	} else {
		printf("E f_open(%s) error: %s (%d)\n",filename,FRESULT_str(fr),fr);
	}
	
	fr=f_close(&fil);
	if(fr!=FR_OK) {
		printf("E f_close error: %s (%d)\n", FRESULT_str(fr), fr);
	}
	f_unmount(pSD->pcName);

	printf("I load_cart_rom_file(%s) COMPLETE (%lu bytes)\n",filename,br);
	return loaded;
}

/**
 * Is there a Game Boy ROM in flash? (Its header checksum.) After another
 * app (Doom) was installed, the flash at 1 MiB holds something else, and
 * starting it would crash.
 */
static bool flash_rom_valid(void)
{
	/* the logo every cartridge carries (the boot ROM checks it) */
	static const uint8_t logo[48] = {
		0xCE,0xED,0x66,0x66,0xCC,0x0D,0x00,0x0B,0x03,0x73,0x00,0x83,
		0x00,0x0C,0x00,0x0D,0x00,0x08,0x11,0x1F,0x88,0x89,0x00,0x0E,
		0xDC,0xCC,0x6E,0xE6,0xDD,0xDD,0xD9,0x99,0xBB,0xBB,0x67,0x63,
		0x6E,0x0E,0xEC,0xCC,0xDD,0xDC,0x99,0x9F,0xBB,0xB9,0x33,0x3E};
	uint8_t x = 0;
	for(int i = 0x134; i <= 0x14c; i++)
		x = x - rom[i] - 1;
	return x == rom[0x14d] && !memcmp(rom + 0x104, logo, sizeof(logo));
}

#if PEANUT_FULL_GBC_SUPPORT
/* "*.gb*" also matches .gba and friends: keep only .gb and .gbc. */
static bool is_rom_name(const char *name)
{
	const char *dot = strrchr(name, '.');
	if(dot == NULL || (dot[1] | 0x20) != 'g' || (dot[2] | 0x20) != 'b')
		return false;
	return dot[3] == '\0' || ((dot[3] | 0x20) == 'c' && dot[4] == '\0');
}

static FRESULT rom_find_next(DIR *dj, FILINFO *fno)
{
	FRESULT fr;
	do
		fr = f_findnext(dj, fno);
	while(fr == FR_OK && fno->fname[0] && !is_rom_name(fno->fname));
	return fr;
}

static FRESULT rom_find_first(DIR *dj, FILINFO *fno)
{
	FRESULT fr = f_findfirst(dj, fno, "", "*.gb*");
	if(fr == FR_OK && fno->fname[0] && !is_rom_name(fno->fname))
		fr = rom_find_next(dj, fno);
	return fr;
}
#else
#define rom_find_first(dj, fno) f_findfirst(dj, fno, "", "*.gb")
#define rom_find_next(dj, fno) f_findnext(dj, fno)
#endif

/**
 * Function used by the rom file selector to display one page of .gb rom files
 */
uint16_t rom_file_selector_display_page(char filename[MENU_ROWS][256],uint16_t num_page) {
	sd_card_t *pSD=sd_get_by_num(0);
    DIR dj;
    FILINFO fno;
    FRESULT fr;

    fr=f_mount(&pSD->fatfs,pSD->pcName,1);
    if (FR_OK!=fr) {
        printf("E f_mount error: %s (%d)\n",FRESULT_str(fr),fr);
        return 0;
    }

	/* clear the filenames array */
	for(uint8_t ifile=0;ifile<MENU_ROWS;ifile++) {
		strcpy(filename[ifile],"");
	}

    /* search *.gb (and *.gbc with Game Boy Color support) files */
	uint16_t num_file=0;
	fr=rom_find_first(&dj, &fno);

	/* skip the first N pages */
	if(num_page>0) {
		while(num_file<num_page*MENU_ROWS && fr == FR_OK && fno.fname[0]) {
			num_file++;
			fr=rom_find_next(&dj, &fno);
		}
	}

	/* store the filenames of this page */
	num_file=0;
    while(num_file<MENU_ROWS && fr == FR_OK && fno.fname[0]) {
		strcpy(filename[num_file],fno.fname);
        num_file++;
        fr=rom_find_next(&dj, &fno);
    }
	f_closedir(&dj);
	f_unmount(pSD->pcName);

	/* display *.gb rom files on screen */
	mk_ili9225_fill(0x0000);
	for(uint8_t ifile=0;ifile<num_file;ifile++) {
		mk_ili9225_text(filename[ifile],0,ifile*8,0xFFFF,0x0000);
    }
	return num_file;
}

/**
 * The ROM selector displays pages of up to 22 rom files
 * allowing the user to select which rom file to start
 * Copy your *.gb rom files to the root directory of the SD card
 */
void rom_file_selector() {
    uint16_t num_page=0;
	/* MENU_ROWS * 256 bytes is 4 KiB (ST7735) or 5.5 KiB (ILI9225): more
	 * than the 4 KiB stack. rom_bank0 is free until the game starts; its
	 * first sector is load_cart_rom_file()'s buffer. */
	_Static_assert(sizeof(rom_bank0) >= FLASH_SECTOR_SIZE + MENU_ROWS * 256,
		       "rom_bank0 holds the sector buffer and the file names");
	char (*filename)[256] = (char (*)[256])(rom_bank0 + FLASH_SECTOR_SIZE);
	uint16_t num_file;
	
	/* display the first page with up to 22 rom files */
	num_file=rom_file_selector_display_page(filename,num_page);

	/* select the first rom */
	uint8_t selected=0;
	mk_ili9225_text(filename[selected],0,selected*8,0xFFFF,0xF800);

	/* get user's input */
	bool up,down,left,right,a,b,select,start;
	while(true) {
		up=gpio_get(GPIO_UP);
		down=gpio_get(GPIO_DOWN);
		left=gpio_get(GPIO_LEFT);
		right=gpio_get(GPIO_RIGHT);
		a=gpio_get(GPIO_A);
		b=gpio_get(GPIO_B);
		select=gpio_get(GPIO_SELECT);
		start=gpio_get(GPIO_START);
		if(!start && flash_rom_valid()) {
			/* re-start the last game (no need to reprogram flash) */
			break;
		}
#if HANDHELD_APP
		if(!select) {
			/* back to the boot loader's game list (NES, Doom, ...) */
			handheld_return_to_menu();
		}
#endif
		if(!a | !b) {
			/* copy the rom from the SD card to flash and start the game */
			if(load_cart_rom_file(filename[selected]))
				break;
			/* too big for the flash, or the SD card failed (fits 20 columns) */
			mk_ili9225_text("Can't load this ROM",0,selected*8,0xFFFF,0xF800);
			sleep_ms(2000);
			num_file=rom_file_selector_display_page(filename,num_page);
			mk_ili9225_text(filename[selected],0,selected*8,0xFFFF,0xF800);
		}
		if(!down) {
			/* select the next rom */
			mk_ili9225_text(filename[selected],0,selected*8,0xFFFF,0x0000);
			selected++;
			if(selected>=num_file) selected=0;
			mk_ili9225_text(filename[selected],0,selected*8,0xFFFF,0xF800);
			sleep_ms(150);
		}
		if(!up) {
			/* select the previous rom */
			mk_ili9225_text(filename[selected],0,selected*8,0xFFFF,0x0000);
			if(selected==0) {
				selected=num_file-1;
			} else {
				selected--;
			}
			mk_ili9225_text(filename[selected],0,selected*8,0xFFFF,0xF800);
			sleep_ms(150);
		}
		if(!right) {
			/* select the next page */
			num_page++;
			num_file=rom_file_selector_display_page(filename,num_page);
			if(num_file==0) {
				/* no files in this page, go to the previous page */
				num_page--;
				num_file=rom_file_selector_display_page(filename,num_page);
			}
			/* select the first file */
			selected=0;
			mk_ili9225_text(filename[selected],0,selected*8,0xFFFF,0xF800);
			sleep_ms(150);
		}
		if((!left) && num_page>0) {
			/* select the previous page */
			num_page--;
			num_file=rom_file_selector_display_page(filename,num_page);
			/* select the first file */
			selected=0;
			mk_ili9225_text(filename[selected],0,selected*8,0xFFFF,0xF800);
			sleep_ms(150);
		}
		tight_loop_contents();
	}
}

#endif

int main(void)
{
	static struct gb_s gb;
	enum gb_init_error_e ret;
	
	/* Overclock. */
	{
		const unsigned vco = 1596*1000*1000;	/* 266MHz */
		const unsigned div1 = 6, div2 = 1;

		vreg_set_voltage(VREG_VOLTAGE_1_15);
		sleep_ms(2);
		set_sys_clock_pll(vco, div1, div2);
		sleep_ms(2);
	}

	/* Initialise USB serial connection for debugging. */
	stdio_init_all();
	time_init();
	// sleep_ms(5000);
	putstdio("INIT: ");

	/* Initialise GPIO pins. */
	gpio_set_function(GPIO_UP, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_DOWN, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_LEFT, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_RIGHT, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_A, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_B, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_SELECT, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_START, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_CS, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_CLK, GPIO_FUNC_SPI);
	gpio_set_function(GPIO_SDA, GPIO_FUNC_SPI);
	gpio_set_function(GPIO_RS, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_RST, GPIO_FUNC_SIO);
	gpio_set_function(GPIO_LED, GPIO_FUNC_SIO);

	gpio_set_dir(GPIO_UP, false);
	gpio_set_dir(GPIO_DOWN, false);
	gpio_set_dir(GPIO_LEFT, false);
	gpio_set_dir(GPIO_RIGHT, false);
	gpio_set_dir(GPIO_A, false);
	gpio_set_dir(GPIO_B, false);
	gpio_set_dir(GPIO_SELECT, false);
	gpio_set_dir(GPIO_START, false);
	gpio_set_dir(GPIO_CS, true);
	gpio_set_dir(GPIO_RS, true);
	gpio_set_dir(GPIO_RST, true);
	gpio_set_dir(GPIO_LED, true);
	gpio_set_slew_rate(GPIO_CLK, GPIO_SLEW_RATE_FAST);
	gpio_set_slew_rate(GPIO_SDA, GPIO_SLEW_RATE_FAST);
	
	gpio_pull_up(GPIO_UP);
	gpio_pull_up(GPIO_DOWN);
	gpio_pull_up(GPIO_LEFT);
	gpio_pull_up(GPIO_RIGHT);
	gpio_pull_up(GPIO_A);
	gpio_pull_up(GPIO_B);
	gpio_pull_up(GPIO_SELECT);
	gpio_pull_up(GPIO_START);

	/* Set SPI clock to use high frequency. */
#if USE_ST7735
	/* clk_peri = clk_sys (266 MHz), and the SDK is told so: the SD card
	 * driver's 400 kHz and 12.5 MHz are then real. Telling it 125 MHz (as
	 * below) ran the card 2.1x too fast, 26.6 MHz, over the SD spec's
	 * 25 MHz: on breadboard wiring the reads came back corrupted. The
	 * ST7735 driver sets its own divider (ST7735_SPI_DIV). */
	clock_configure(clk_peri, 0,
			CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS,
			clock_get_hz(clk_sys), clock_get_hz(clk_sys));
#else
	clock_configure(clk_peri, 0,
			CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS,
			125 * 1000 * 1000, 125 * 1000 * 1000);
#endif
	spi_init(spi0, 30*1000*1000);
	spi_set_format(spi0, 16, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);

#if ENABLE_SOUND
	// Allocate memory for the stream buffer
	stream=malloc(AUDIO_BUFFER_SIZE_BYTES);
    assert(stream!=NULL);
    memset(stream,0,AUDIO_BUFFER_SIZE_BYTES);  // Zero out the stream buffer
	
	// Initialize I2S sound driver
	i2s_config_t i2s_config = i2s_get_default_config();
	i2s_config.sample_freq=AUDIO_SAMPLE_RATE;
	i2s_config.dma_trans_count =AUDIO_SAMPLES;
	i2s_volume(&i2s_config,2);
	i2s_init(&i2s_config);
#endif

while(true)
{
#if ENABLE_LCD
#if ENABLE_SDCARD
	/* ROM File selector */
	mk_ili9225_init();
	mk_ili9225_fill(0x0000);
#if HANDHELD_APP
	/* The boot loader's list includes the .gb/.gbc files: it copied the
	 * chosen one to flash and asks for it to be started directly. */
	if(!(handheld_take_play_request() && flash_rom_valid()))
#endif
	rom_file_selector();
#endif
#endif

	/* Initialise GB context. */
	memcpy(rom_bank0, rom, sizeof(rom_bank0));
	ret = gb_init(&gb, &gb_rom_read, &gb_cart_ram_read,
		      &gb_cart_ram_write, &gb_error, NULL);
	putstdio("GB ");

	if(ret != GB_INIT_NO_ERROR)
	{
		printf("Error: %d\n", ret);
		goto out;
	}

#if PEANUT_FULL_GBC_SUPPORT
	cgb_game = gb.cgb.cgbMode;
#endif
	/* Automatically assign a colour palette to the game */
	char rom_title[16];
	auto_assign_palette(palette, gb_colour_hash(&gb),gb_get_rom_name(&gb,rom_title));
#if ENABLE_LCD && USE_ST7735
	build_dmg_lut();
#endif
	
#if ENABLE_LCD
	gb_init_lcd(&gb, &lcd_draw_line);

	/* Start Core1, which processes requests to the LCD. */
	putstdio("CORE1 ");
#if USE_ST7735
	/* Core 1 may have been reset while it still owned a line (it blocks
	 * when the ring is full): drop that claim, or the next game's first
	 * lcd_draw_line() waits forever. */
	__atomic_store_n(&lcd_line_busy, 0, __ATOMIC_SEQ_CST);
#endif
	multicore_launch_core1(main_core1);
	
	putstdio("LCD ");
#endif

#if ENABLE_SOUND
	// Initialize audio emulation
	audio_init();
	
	putstdio("AUDIO ");
#endif

#if ENABLE_SDCARD
	/* Load Save File. (Clear first: a game without one must not start
	 * with, and auto-save, the previous game's RAM.) */
	memset(ram, 0, sizeof(ram));
	read_cart_ram_file(&gb);
#if ENABLE_AUTOSAVE
	ram_dirty = false;
	frame_count = ram_dirty_frame = last_autosave_frame = 0;
#endif
#endif

	putstdio("\n> ");
	uint_fast32_t frames = 0;
	uint64_t start_time = time_us_64();
	while(1)
	{
		int input;

		gb.gb_frame = 0;

		do {
			__gb_step_cpu(&gb);
			tight_loop_contents();
		} while(HEDLEY_LIKELY(gb.gb_frame == 0));

		frames++;
#if ENABLE_SOUND
		if(!fast_forward) {
			/* Automatic frame skip. The previous frame's sound should
			 * still be playing: if it has already finished, emulation
			 * is behind real time (heavy Game Boy Color scenes in
			 * double-speed mode), so draw only every other frame for
			 * a while. Game speed and sound are kept. */
			static uint_fast8_t skip_hold;
			if(!dma_channel_is_busy(i2s_config.dma_channel))
				skip_hold = 8;
			else if(skip_hold > 0)
				skip_hold--;
			gb.direct.frame_skip = skip_hold > 0;

			audio_callback(NULL, stream, AUDIO_BUFFER_SIZE_BYTES);
			i2s_dma_write(&i2s_config, stream);
		}
#endif

#if ENABLE_SDCARD && ENABLE_AUTOSAVE
		/* Auto-save to the SD card: once the game has stopped writing its
		 * save RAM for a second (games write a save in one burst), and at
		 * most every 5 s. Takes ~50 ms: one short pause in the sound. */
		frame_count++;
		if(ram_dirty && frame_count - ram_dirty_frame >= 60 &&
		   frame_count - last_autosave_frame >= 300) {
			ram_dirty = false;
			last_autosave_frame = frame_count;
			write_cart_ram_file(&gb);
		}
#endif

		/* Update buttons state */
		prev_joypad_bits.up=gb.direct.joypad_bits.up;
		prev_joypad_bits.down=gb.direct.joypad_bits.down;
		prev_joypad_bits.left=gb.direct.joypad_bits.left;
		prev_joypad_bits.right=gb.direct.joypad_bits.right;
		prev_joypad_bits.a=gb.direct.joypad_bits.a;
		prev_joypad_bits.b=gb.direct.joypad_bits.b;
		prev_joypad_bits.select=gb.direct.joypad_bits.select;
		prev_joypad_bits.start=gb.direct.joypad_bits.start;
		gb.direct.joypad_bits.up=gpio_get(GPIO_UP);
		gb.direct.joypad_bits.down=gpio_get(GPIO_DOWN);
		gb.direct.joypad_bits.left=gpio_get(GPIO_LEFT);
		gb.direct.joypad_bits.right=gpio_get(GPIO_RIGHT);
		gb.direct.joypad_bits.a=gpio_get(GPIO_A);
		gb.direct.joypad_bits.b=gpio_get(GPIO_B);
		gb.direct.joypad_bits.select=gpio_get(GPIO_SELECT);
		gb.direct.joypad_bits.start=gpio_get(GPIO_START);

		/* hotkeys (select + * combo)*/
		if(!gb.direct.joypad_bits.select) {
#if ENABLE_SOUND
			if(!gb.direct.joypad_bits.up && prev_joypad_bits.up) {
				/* select + up: increase sound volume */
				i2s_increase_volume(&i2s_config);
			}
			if(!gb.direct.joypad_bits.down && prev_joypad_bits.down) {
				/* select + down: decrease sound volume */
				i2s_decrease_volume(&i2s_config);
			}
#endif
			if(!gb.direct.joypad_bits.right && prev_joypad_bits.right) {
				/* select + right: select the next manual color palette */
				if(manual_palette_selected<12) {
					manual_palette_selected++;
					manual_assign_palette(palette,manual_palette_selected);
#if ENABLE_LCD && USE_ST7735
					build_dmg_lut();
#endif
				}	
			}
			if(!gb.direct.joypad_bits.left && prev_joypad_bits.left) {
				/* select + left: select the previous manual color palette */
				if(manual_palette_selected>0) {
					manual_palette_selected--;
					manual_assign_palette(palette,manual_palette_selected);
#if ENABLE_LCD && USE_ST7735
					build_dmg_lut();
#endif
				}
			}
			if(!gb.direct.joypad_bits.start && prev_joypad_bits.start) {
				/* select + start: save ram and resets to the game selection menu */
#if ENABLE_SDCARD				
				write_cart_ram_file(&gb);
#endif				
				goto out;
			}
			if(!gb.direct.joypad_bits.a && prev_joypad_bits.a) {
				/* select + A: enable/disable frame-skip => fast-forward */
				fast_forward=!fast_forward;
				gb.direct.frame_skip=fast_forward;
				printf("I fast_forward = %d\n",fast_forward);
			}
		}

		/* Serial monitor commands */ 
		input = getchar_timeout_us(0);
		if(input == PICO_ERROR_TIMEOUT)
			continue;

		switch(input)
		{
#if 0
		static bool invert = false;
		static bool sleep = false;
		static uint8_t freq = 1;
		static ili9225_color_mode_e colour = ILI9225_COLOR_MODE_FULL;

		case 'i':
			invert = !invert;
			mk_ili9225_display_control(invert, colour);
			break;

		case 'f':
			freq++;
			freq &= 0x0F;
			mk_ili9225_set_drive_freq(freq);
			printf("Freq %u\n", freq);
			break;
#endif
		case 'c':
		{
			static ili9225_color_mode_e mode = ILI9225_COLOR_MODE_FULL;
			union core_cmd cmd;

			mode = !mode;
			cmd.cmd = CORE_CMD_IDLE_SET;
			cmd.data = mode;
			multicore_fifo_push_blocking(cmd.full);
			break;
		}

		case 'i':
			gb.direct.interlace = !gb.direct.interlace;
			break;

		case 'f':
			fast_forward = !fast_forward;
			gb.direct.frame_skip = fast_forward;
			break;

		case 'b':
		{
			uint64_t end_time;
			uint32_t diff;
			uint32_t fps;

			end_time = time_us_64();
			diff = end_time-start_time;
			fps = ((uint64_t)frames*1000*1000)/diff;
			printf("Frames: %u\n"
				"Time: %lu us\n"
				"FPS: %lu\n",
				frames, diff, fps);
			stdio_flush();
			frames = 0;
			start_time = time_us_64();
			break;
		}

		case '\n':
		case '\r':
		{
			gb.direct.joypad_bits.start = 0;
			break;
		}

		case '\b':
		{
			gb.direct.joypad_bits.select = 0;
			break;
		}

		case '8':
		{
			gb.direct.joypad_bits.up = 0;
			break;
		}

		case '2':
		{
			gb.direct.joypad_bits.down = 0;
			break;
		}

		case '4':
		{
			gb.direct.joypad_bits.left= 0;
			break;
		}

		case '6':
		{
			gb.direct.joypad_bits.right = 0;
			break;
		}

		case 'z':
		case 'w':
		{
			gb.direct.joypad_bits.a = 0;
			break;
		}

		case 'x':
		{
			gb.direct.joypad_bits.b = 0;
			break;
		}

		case 'q':
			goto out;

		default:
			break;
		}
	}
out:
	puts("\nEmulation Ended");
	/* stop lcd task running on core 1 */
	multicore_reset_core1(); 

}

}
