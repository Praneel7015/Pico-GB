/*
 * Pico handheld boot loader.
 *
 * Copyright (c) 2026 Praneel7015. MIT License (see LICENSE at the top of this repository).
 * Written with the help of an AI assistant (Anthropic's Claude). The idea of
 * a small SD loader in front of apps linked higher in flash follows
 * pondahai/rp2040-retro-loader; this is a separate implementation.
 *
 * Power on: shows the menu. The installed app is started directly only when
 * the loader itself rebooted to start it (after installing it, or B in the
 * menu), so an app that resets or asks for the menu also lands here.
 * Menu: lists the .uf2 files in the SD card's root folder. A installs the
 * selected one (only sectors that differ are rewritten) and starts it;
 * B starts the installed app as it is. Game Boy ROMs (.gb, .gbc) are listed
 * too: A installs "Game Boy.uf2", copies the ROM where Pico-GB keeps it
 * (1 MiB into the flash) and asks it to start the game at once. The loader's own 16 KiB are never
 * written, so a bad file can't brick it: power on and pick another.
 */
#include <string.h>

#include "hardware/flash.h"
#include "hardware/gpio.h"
#include "hardware/resets.h"
#include "hardware/structs/scb.h"
#include "hardware/structs/systick.h"
#include "hardware/structs/nvic.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "pico/time.h"

#define HH_NO_APP_HELPERS
#include "handheld_boot.h"
#include "loader.h"

enum { B_UP = 2, B_DOWN, B_LEFT, B_RIGHT, B_A, B_B, B_SELECT, B_START };

#define C_BG    RGB(0, 0, 0)
#define C_TEXT  RGB(220, 220, 220)
#define C_DIM   RGB(120, 120, 120)
#define C_HEAD  RGB(255, 255, 255)
#define C_BAR   RGB(150, 20, 20)
#define C_SEL   RGB(255, 210, 60)
#define C_ERR   RGB(255, 90, 90)
#define C_OK    RGB(90, 220, 120)

static inline bool pressed(int pin) { return !gpio_get(pin); }

/* ---------------------------------------------------------------- app ---- */

static bool app_valid(void)
{
    const uint32_t *v = (const uint32_t *)HH_APP_BASE;
    uint32_t sp = v[0], pc = v[1];
    return sp >= 0x20000000u && sp <= 0x20042000u && (sp & 3) == 0 &&
           (pc & 1) && pc >= HH_APP_BASE && pc < HH_FLASH_BASE + 16u * 1024 * 1024;
}

static void __attribute__((noreturn)) start_app(void)
{
    const uint32_t *v = (const uint32_t *)HH_APP_BASE;
    /* hand over the chip close to how boot2 leaves it */
    save_and_disable_interrupts();
    systick_hw->csr = 0;
    nvic_hw->icer = 0xffffffffu;
    nvic_hw->icpr = 0xffffffffu;
    reset_block(RESETS_RESET_SPI0_BITS | RESETS_RESET_SPI1_BITS);
    for (int p = 2; p <= 22; p++)
        gpio_set_function(p, GPIO_FUNC_NULL);
    scb_hw->vtor = HH_APP_BASE;
    __asm volatile(
        "msr msp, %0\n"
        "cpsie i\n"
        "bx %1\n" ::"r"(v[0]), "r"(v[1]));
    __builtin_unreachable();
}

static void __attribute__((noreturn)) reboot_into_app(void)
{
    watchdog_hw->scratch[0] = HH_REQ_BOOT;
    watchdog_hw->scratch[1] = ~HH_REQ_BOOT;
    watchdog_reboot(0, 0, 0);
    for (;;)
        ;
}

/* --------------------------------------------------------------- flash ---- */

static uint32_t flash_size(void)
{
    /* JEDEC ID: the third byte is log2 of the size on common QSPI parts.
     * Never guess high: writing past the end of the chip wraps round to
     * address 0, which is the loader. */
    uint8_t cmd[4] = {0x9f, 0, 0, 0}, id[4] = {0};
    uint32_t irq = save_and_disable_interrupts();
    flash_do_cmd(cmd, id, 4);
    restore_interrupts(irq);
    if (id[3] >= 20 && id[3] <= 24)
        return 1u << id[3];
    /* else: past the end of the chip, XIP addresses wrap round to the start */
    for (uint32_t s = 2u << 20; s < 16u << 20; s <<= 1)
        if (!memcmp((const void *)(HH_FLASH_BASE + s), (const void *)HH_FLASH_BASE, 256))
            return s;
    return 2u << 20; /* unknown: assume the smallest Pico flash */
}

static uint8_t sector_buf[FLASH_SECTOR_SIZE];
static uint32_t sector_addr; /* 0 = none */
static uint32_t sectors_written;
/* The app's first sector (its vector table) is written last, and erased
 * before anything else is written: an install that stops half way leaves no
 * valid app, so the next power-on shows the menu instead of crashing. */
static uint8_t first_buf[FLASH_SECTOR_SIZE];
static bool have_first, app_erased;
static uint32_t first_addr = HH_APP_BASE; /* the app's, or a ROM's, first sector */

static bool write_sector(uint32_t addr, const uint8_t *data)
{
    uint32_t off = addr - HH_FLASH_BASE;
    uint32_t irq = save_and_disable_interrupts();
    flash_range_erase(off, FLASH_SECTOR_SIZE);
    flash_range_program(off, data, FLASH_SECTOR_SIZE);
    restore_interrupts(irq);
    sectors_written++;
    return !memcmp(data, (const void *)addr, FLASH_SECTOR_SIZE);
}

static bool flush_sector(void)
{
    uint32_t a = sector_addr;
    sector_addr = 0;
    if (!a)
        return true;
    if (a == first_addr) {
        memcpy(first_buf, sector_buf, FLASH_SECTOR_SIZE);
        have_first = true;
        return true;
    }
    if (!memcmp(sector_buf, (const void *)a, FLASH_SECTOR_SIZE))
        return true;
    if (!app_erased) {
        uint32_t irq = save_and_disable_interrupts();
        flash_range_erase(first_addr - HH_FLASH_BASE, FLASH_SECTOR_SIZE);
        restore_interrupts(irq);
        app_erased = true;
    }
    return write_sector(a, sector_buf);
}

static bool finish_first_sector(void)
{
    if (!have_first)
        return !app_erased;
    if (!app_erased && !memcmp(first_buf, (const void *)first_addr, FLASH_SECTOR_SIZE))
        return true;
    return write_sector(first_addr, first_buf);
}

typedef struct {
    uint32_t magic0, magic1, flags, addr, size, block, nblocks, family;
    uint8_t data[476];
    uint32_t magic_end;
} uf2_block_t;

#define UF2_FAMILY_RP2040 0xe48bff56u

static void progress(int done, int total, uint16_t c)
{
    int w = total ? (int)((int64_t)done * 140 / total) : 0;
    lcd_fill(10, 80, w, 8, c);
    lcd_fill(10 + w, 80, 140 - w, 8, RGB(40, 40, 40));
}

static uf2_block_t blk;

static const char *install(const fat_entry_t *e)
{
    fat_file_t f;
    uint32_t end = HH_FLASH_BASE + flash_size();
    uint32_t total = e->size / 512, n = 0, used = 0;

    if (!fat_open(&f, e) || total == 0)
        return "EMPTY FILE";
    sector_addr = 0;
    sectors_written = 0;
    have_first = app_erased = false;
    first_addr = HH_APP_BASE;
    while (fat_read(&f, (uint8_t *)&blk)) {
        n++;
        if ((n & 31) == 0)
            progress(n, total, C_OK);
        if (blk.magic0 != 0x0a324655u || blk.magic1 != 0x9e5d5157u || blk.magic_end != 0x0ab16f30u)
            return "NOT A UF2 FILE";
        if (blk.flags & 1)
            continue; /* "not main flash" */
        if ((blk.flags & 0x2000) && blk.family != UF2_FAMILY_RP2040)
            continue; /* another chip's part of a combined file */
        if (blk.size > 476 || blk.addr < HH_FLASH_BASE || blk.addr + blk.size > end)
            return "ADDRESS OUT OF FLASH";
        if (blk.addr < HH_APP_BASE)
            return "NOT BUILT FOR LOADER";
        uint32_t a = blk.addr;
        const uint8_t *d = blk.data;
        uint32_t left = blk.size;
        while (left) {
            uint32_t s = a & ~(FLASH_SECTOR_SIZE - 1);
            if (s != sector_addr) {
                if (!flush_sector())
                    return "FLASH WRITE FAILED";
                memcpy(sector_buf, (const void *)s, FLASH_SECTOR_SIZE);
                sector_addr = s;
            }
            uint32_t k = s + FLASH_SECTOR_SIZE - a;
            if (k > left)
                k = left;
            memcpy(sector_buf + (a - s), d, k);
            a += k;
            d += k;
            left -= k;
        }
        used++;
    }
    if (!flush_sector())
        return "FLASH WRITE FAILED";
    if (n < total)
        return "SD READ ERROR";
    if (!finish_first_sector())
        return have_first ? "FLASH WRITE FAILED" : "NO APP IN FILE";
    if (!used || !app_valid())
        return "NO APP IN FILE";
    progress(1, 1, C_OK);
    return NULL;
}

/* A raw file (a Game Boy ROM) into flash at base. */
static const char *install_rom(const fat_entry_t *e, uint32_t base)
{
    fat_file_t f;
    uint8_t *buf = (uint8_t *)&blk;
    uint32_t end = base + e->size, n = 0, total = (e->size + 511) / 512;

    if (!fat_open(&f, e) || !e->size)
        return "EMPTY FILE";
    /* the ROM's first sector (its header) last, as for an app: a ROM
     * copied half way is not taken for a game */
    sector_addr = 0;
    have_first = app_erased = false;
    first_addr = base;
    for (uint32_t a = base; a < end; a += 512) {
        if (!fat_read(&f, buf))
            return "SD READ ERROR";
        uint32_t s = a & ~(FLASH_SECTOR_SIZE - 1);
        if (s != sector_addr) {
            if (!flush_sector())
                return "FLASH WRITE FAILED";
            memcpy(sector_buf, (const void *)s, FLASH_SECTOR_SIZE);
            sector_addr = s;
        }
        memcpy(sector_buf + (a - s), buf, 512);
        if ((++n & 31) == 0)
            progress(n, total, C_OK);
    }
    return flush_sector() && finish_first_sector() ? NULL : "FLASH WRITE FAILED";
}

/* ---------------------------------------------------------------- menu ---- */

#define MAX_FILES 64
#define FILE_EXTS "UF2GB GBCNESSMSGG SG Z80" /* the file kinds: .uf2 apps, then ROMs */
#define ROWS 11
static fat_entry_t files[MAX_FILES];
static int nfiles;

static void header(const char *sub)
{
    lcd_fill(0, 0, LCD_W, 12, C_BAR);
    lcd_text(4, 2, "PICO HANDHELD", 19, C_HEAD, C_BAR);
    lcd_text(4, 16, sub, 19, C_DIM, C_BG);
}

static void footer(const char *s)
{
    lcd_text(0, LCD_H - 9, s, 20, C_DIM, C_BG);
}

static void draw_row(int i, int top, int sel)
{
    char name[FAT_NAME_MAX + 1];
    int y = 30 + (i - top) * 8;
    if (i >= nfiles) {
        lcd_fill(0, y, LCD_W, 8, C_BG);
        return;
    }
    strcpy(name, files[i].name);
    int len = (int)strlen(name);
    if (!files[i].kind && len > 4 && name[len - 4] == '.')
        name[len - 4] = 0; /* hide .uf2 */
    lcd_text(0, y, i == sel ? ">" : " ", 1, C_SEL, C_BG);
    lcd_text(8, y, name, 19, i == sel ? C_SEL : C_TEXT, C_BG);
}

static void draw_list(int top, int sel)
{
    for (int i = top; i < top + ROWS; i++)
        draw_row(i, top, sel);
}

static bool scan(void)
{
    header("READING SD CARD...");
    nfiles = 0;
    if (!sd_init() || !fat_mount())
        return false;
    nfiles = fat_list(files, MAX_FILES, FILE_EXTS);
    return true;
}

/* Wait for a press of one of the buttons in mask; returns its pin.
 * UP/DOWN repeat while held. */
static int wait_button(uint32_t mask)
{
    static int last = -1;
    static absolute_time_t repeat_at; /* kept between calls, like last */
    for (;;) {
        int down = -1;
        for (int p = B_UP; p <= B_START; p++)
            if ((mask & 1u << p) && pressed(p)) {
                down = p;
                break;
            }
        if (down < 0) {
            last = -1;
        } else if (down != last) {
            last = down;
            repeat_at = make_timeout_time_ms(400);
            sleep_ms(20);
            return down;
        } else if ((down == B_UP || down == B_DOWN) && time_reached(repeat_at)) {
            repeat_at = make_timeout_time_ms(80);
            return down;
        }
        sleep_ms(5);
    }
}

/* ROMs run on an emulator from the card: Game Boy ("Game Boy.uf2" or
 * GAMEBOY.UF2, any case) for .gb/.gbc, NES (NES.UF2) for .nes, Sega
 * (SMS.UF2 or "Master System.uf2") for .sms/.gg/.sg, ZX Spectrum (ZX.UF2
 * or "ZX Spectrum.uf2") for .z80 snapshots. The ROM goes to a
 * fixed place in flash, after the emulator's code. */
static const struct emu {
    const char *name[2];
    uint32_t rom_base;
    const char *missing;
} emus[] = {
    {{"game boy.uf2", "gameboy.uf2"}, HH_FLASH_BASE + 0x100000u, "NO GAME BOY.UF2"},
    {{"nes.uf2", "nes.uf2"}, HH_FLASH_BASE + 0x80000u, "NO NES.UF2"},
    {{"sms.uf2", "master system.uf2"}, HH_FLASH_BASE + 0x80000u, "NO SMS.UF2"},
    {{"zx.uf2", "zx spectrum.uf2"}, HH_FLASH_BASE + 0x80000u, "NO ZX.UF2"},
};
static const struct emu *emu_for(int kind) { return &emus[kind < 3 ? 0 : kind == 3 ? 1 : kind < 7 ? 2 : 3]; }

static bool is_app(const fat_entry_t *e, const struct emu *m)
{
    for (int k = 0; k < 2; k++) {
        const char *a = e->name, *b = m->name[k];
        while (*a && (*a | 0x20) == *b)
            a++, b++;
        if (!*a && !*b && !e->kind)
            return true;
    }
    return false;
}

static const char *run_rom(const fat_entry_t *rom)
{
    const struct emu *m = emu_for(rom->kind);
    const char *err = m->missing;
    if (m->rom_base + rom->size > HH_FLASH_BASE + flash_size())
        return "ROM TOO BIG"; /* before anything is overwritten */
    for (int i = 0; i < nfiles; i++)
        if (is_app(&files[i], m)) {
            err = install(&files[i]);
            break;
        }
    if (!err) {
        lcd_fill(0, 80, LCD_W, 8, C_BG);
        err = install_rom(rom, m->rom_base);
    }
    if (!err) {
        watchdog_hw->scratch[2] = HH_APP_PLAY;
        watchdog_hw->scratch[3] = ~HH_APP_PLAY;
    }
    return err;
}

static void __attribute__((noreturn)) menu(void)
{
    int sel = 0, top = 0;
    /* a PLAY request left over from a reboot into this menu must not
     * start an old ROM later */
    watchdog_hw->scratch[2] = watchdog_hw->scratch[3] = 0;
    lcd_init();
    for (;;) {
        lcd_fill(0, 0, LCD_W, LCD_H, C_BG);
        if (!scan()) {
            header("");
            lcd_text(4, 40, "NO SD CARD", 19, C_ERR, C_BG);
            lcd_text(4, 56, "OR NOT FAT16/FAT32", 19, C_DIM, C_BG);
            footer(app_valid() ? "A RETRY  B RUN APP" : "A RETRY");
            if (wait_button(1u << B_A | 1u << B_B) == B_B && app_valid())
                reboot_into_app();
            continue;
        }
        header(nfiles ? "CHOOSE A GAME:" : "NO GAMES ON SD CARD");
        footer(app_valid() ? "A INSTALL  B RUN APP" : "A INSTALL");
        if (sel >= nfiles)
            sel = top = 0;
        draw_list(top, sel);
        for (;;) {
            int b = wait_button(1u << B_UP | 1u << B_DOWN | 1u << B_A | 1u << B_B | 1u << B_START);
            int old = sel;
            if (b == B_UP && nfiles)
                sel = (sel + nfiles - 1) % nfiles;
            else if (b == B_DOWN && nfiles)
                sel = (sel + 1) % nfiles;
            else if (b == B_B && app_valid())
                reboot_into_app();
            else if (b == B_START)
                break; /* rescan */
            else if (b == B_A && nfiles) {
                lcd_fill(0, 12, LCD_W, LCD_H - 12, C_BG);
                lcd_text(4, 40, "INSTALLING", 19, C_TEXT, C_BG);
                lcd_text(4, 56, files[sel].name, 19, C_SEL, C_BG);
                const char *err = files[sel].kind ? run_rom(&files[sel]) : install(&files[sel]);
                if (!err)
                    reboot_into_app();
                lcd_text(4, 96, err, 19, C_ERR, C_BG);
                lcd_text(4, 112, "PRESS A", 19, C_DIM, C_BG);
                wait_button(1u << B_A);
                break;
            }
            if (sel != old) {
                if (sel < top || sel >= top + ROWS) {
                    top = sel < top ? sel : sel - ROWS + 1;
                    draw_list(top, sel);
                } else {
                    draw_row(old, top, sel);
                    draw_row(sel, top, sel);
                }
            }
        }
    }
}

int main(void)
{
    uint32_t req = watchdog_hw->scratch[0];
    bool req_ok = watchdog_hw->scratch[1] == ~req;
    watchdog_hw->scratch[0] = watchdog_hw->scratch[1] = 0;

    for (int p = B_UP; p <= B_START; p++) {
        gpio_init(p);
        gpio_pull_up(p);
    }
    busy_wait_us(2000); /* let the pull-ups settle */

    /* Always the menu at power-on; start the app only when the loader
     * rebooted to start it (reboot_into_app()). */
    if (req_ok && req == HH_REQ_BOOT && app_valid())
        start_app();
    menu();
}
