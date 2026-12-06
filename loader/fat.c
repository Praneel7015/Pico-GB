/*
 * Minimal read-only FAT16/FAT32 reader for the boot loader: lists the root
 * directory (with long names) and reads a file front to back.
 * Copyright (c) 2026 Praneel7015. MIT License. Written with the help of an
 * AI assistant (Anthropic's Claude).
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "loader.h"

static uint8_t sec[512];
static uint32_t sec_lba = 0xffffffffu;

static uint32_t fat_lba, data_lba, root_lba, root_secs, root_clus;
static uint8_t spc; /* sectors per cluster */
static bool fat32;

static const uint8_t *rd(uint32_t lba)
{
    if (lba != sec_lba) {
        if (!sd_read(lba, sec)) {
            sec_lba = 0xffffffffu;
            return NULL;
        }
        sec_lba = lba;
    }
    return sec;
}

static inline uint16_t u16(const uint8_t *p) { return p[0] | p[1] << 8; }
static inline uint32_t u32(const uint8_t *p) { return u16(p) | (uint32_t)u16(p + 2) << 16; }

static bool is_bpb(const uint8_t *b)
{
    return u16(b + 510) == 0xaa55 && u16(b + 11) == 512 && b[13] && !(b[13] & (b[13] - 1)) && b[16];
}

bool fat_mount(void)
{
    sec_lba = 0xffffffffu; /* the card may have been swapped since the last scan */
    const uint8_t *b = rd(0);
    uint32_t base = 0;

    if (!b || u16(b + 510) != 0xaa55)
        return false;
    if (!is_bpb(b)) {
        /* MBR: first partition */
        base = u32(b + 446 + 8);
        if (!(b = rd(base)) || !is_bpb(b))
            return false;
    }
    spc = b[13];
    uint32_t rsvd = u16(b + 14), nfats = b[16], rootent = u16(b + 17);
    uint32_t fatsz = u16(b + 22) ? u16(b + 22) : u32(b + 36);
    uint32_t total = u16(b + 19) ? u16(b + 19) : u32(b + 32);
    fat_lba = base + rsvd;
    root_lba = fat_lba + nfats * fatsz;
    root_secs = (rootent * 32 + 511) / 512;
    data_lba = root_lba + root_secs;
    uint32_t clusters = (total - (data_lba - base)) / spc;
    fat32 = clusters >= 65525;
    if (!fat32 && clusters < 4085)
        return false; /* FAT12: not supported */
    root_clus = fat32 ? u32(b + 44) : 0;
    return true;
}

static uint32_t next_cluster(uint32_t c)
{
    const uint8_t *b;
    if (fat32) {
        if (!(b = rd(fat_lba + c / 128)))
            return 0;
        c = u32(b + (c % 128) * 4) & 0x0fffffff;
        return c >= 0x0ffffff8 ? 0 : c;
    }
    if (!(b = rd(fat_lba + c / 256)))
        return 0;
    c = u16(b + (c % 256) * 2);
    return c >= 0xfff8 ? 0 : c;
}

static inline uint32_t clus_lba(uint32_t c) { return data_lba + (c - 2) * spc; }

static int ext_kind(const uint8_t *e, const char *exts)
{
    for (int k = 0; exts[k * 3]; k++)
        if (!memcmp(e + 8, exts + k * 3, 3))
            return k;
    return -1;
}

int fat_list(fat_entry_t *out, int max, const char *exts)
{
    uint32_t clus = root_clus, lba = fat32 ? clus_lba(clus) : root_lba;
    uint32_t left = fat32 ? spc : root_secs;
    char lfn[FAT_NAME_MAX + 1];
    int n = 0;

    memset(lfn, 0, sizeof lfn);
    for (;;) {
        const uint8_t *b = rd(lba);
        if (!b)
            return n;
        for (int i = 0; i < 512; i += 32) {
            const uint8_t *e = b + i;
            if (e[0] == 0)
                return n;
            if (e[0] == 0xe5) {
                lfn[0] = 0;
                continue;
            }
            if (e[11] == 0x0f) {
                /* long name part: 13 UTF-16 chars, ASCII kept */
                static const uint8_t off[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
                int part = (e[0] & 0x3f) - 1;
                if (e[0] & 0x40)
                    memset(lfn, 0, sizeof lfn);
                for (int k = 0; k < 13; k++) {
                    int pos = part * 13 + k;
                    uint16_t ch = u16(e + off[k]);
                    if (pos >= 0 && pos < FAT_NAME_MAX && ch && ch != 0xffff)
                        lfn[pos] = ch < 128 ? (char)ch : '?';
                }
                continue;
            }
            /* skip directories, labels, hidden and system files (macOS ._ files) */
            int kind = ext_kind(e, exts);
            if (!(e[11] & 0x1e) && n < max && kind >= 0) {
                fat_entry_t *f = &out[n++];
                f->kind = (uint8_t)kind;
                if (lfn[0]) {
                    memcpy(f->name, lfn, FAT_NAME_MAX);
                } else {
                    int k = 0;
                    for (int j = 0; j < 8 && e[j] != ' '; j++)
                        f->name[k++] = e[j];
                    f->name[k++] = '.';
                    for (int j = 8; j < 11 && e[j] != ' '; j++)
                        f->name[k++] = e[j];
                    f->name[k] = 0;
                }
                f->name[FAT_NAME_MAX] = 0;
                f->cluster = u16(e + 26) | (fat32 ? (uint32_t)u16(e + 20) << 16 : 0);
                f->size = u32(e + 28);
            }
            lfn[0] = 0;
        }
        lba++;
        if (--left == 0) {
            if (!fat32)
                return n;
            if (!(clus = next_cluster(clus)))
                return n;
            lba = clus_lba(clus);
            left = spc;
        }
    }
}

bool fat_open(fat_file_t *f, const fat_entry_t *e)
{
    f->cluster = e->cluster;
    f->sector = 0;
    f->left = e->size;
    return e->cluster >= 2;
}

/* Next 512 bytes of the file into buf; false at the end or on error. */
bool fat_read(fat_file_t *f, uint8_t *buf)
{
    if (!f->left || !f->cluster)
        return false;
    if (f->sector == spc) {
        if (!(f->cluster = next_cluster(f->cluster)))
            return false;
        f->sector = 0;
    }
    if (!sd_read(clus_lba(f->cluster) + f->sector, buf))
        return false;
    f->sector++;
    f->left = f->left > 512 ? f->left - 512 : 0;
    return true;
}
