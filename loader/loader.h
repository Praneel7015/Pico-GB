/*
 * Pico handheld boot loader internals.
 * Copyright (c) 2026 Praneel7015. MIT License.
 */
#ifndef LOADER_H
#define LOADER_H

#include <stdbool.h>
#include <stdint.h>

/* Pico-GB handheld wiring: the display module's SD slot on SPI1. */
#define SD_PIN_MISO 12
#define SD_PIN_CS   13
#define SD_PIN_SCK  14
#define SD_PIN_MOSI 15

bool sd_init(void);
bool sd_read(uint32_t lba, uint8_t *buf);

#define FAT_NAME_MAX 39
typedef struct {
    char name[FAT_NAME_MAX + 1];
    uint8_t kind; /* which extension of fat_list()'s list it has */
    uint32_t cluster, size;
} fat_entry_t;
typedef struct {
    uint32_t cluster, left;
    uint8_t sector;
} fat_file_t;

bool fat_mount(void);
/* exts: 3-character 8.3 extensions run together, e.g. "UF2GB GBC" */
int fat_list(fat_entry_t *out, int max, const char *exts);
bool fat_open(fat_file_t *f, const fat_entry_t *e);
bool fat_read(fat_file_t *f, uint8_t *buf);

#define LCD_W 160
#define LCD_H 128
#define RGB(r, g, b) ((uint16_t)((((r) & 0xf8) << 8) | (((g) & 0xfc) << 3) | ((b) >> 3)))
void lcd_init(void);
void lcd_fill(int x, int y, int w, int h, uint16_t c);
void lcd_text(int x, int y, const char *s, int maxch, uint16_t fg, uint16_t bg);

#endif
