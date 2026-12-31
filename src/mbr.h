/* The classic partition table in a disk's first sector. Windows refuses to create or change
   one on some drives (error 50, "not supported"), so it is written here. */
#ifndef MBR_H
#define MBR_H
#include <stdint.h>
#include <string.h>

static void mbr_put32(uint8_t *at, uint32_t v)
{
    at[0] = (uint8_t)v; at[1] = (uint8_t)(v >> 8); at[2] = (uint8_t)(v >> 16); at[3] = (uint8_t)(v >> 24);
}

static uint32_t mbr_get32(const uint8_t *at)
{
    return (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
}

/* A new table with one partition from 1 MiB to the end of the disk (2 TiB at most with
   512-byte sectors). sector0 has sector_size bytes. Returns 0, or -1 if the disk is too small. */
static int mbr_make(uint8_t *sector0, uint32_t sector_size, uint64_t disk_len, uint8_t type,
                    uint32_t signature, uint64_t *start, uint64_t *length)
{
    uint64_t first = (1u << 20) / sector_size, count;
    uint8_t *e = sector0 + 446;
    if (disk_len / sector_size < first * 2) return -1;
    count = disk_len / sector_size - first;
    if (count > 0xFFFFFFFFu) count = 0xFFFFFFFFu;
    memset(sector0, 0, sector_size);
    mbr_put32(sector0 + 440, signature);
    e[1] = e[5] = 0xFE; e[2] = e[3] = e[6] = e[7] = 0xFF;     /* "use the sector numbers" */
    e[4] = type;
    mbr_put32(e + 8, (uint32_t)first);
    mbr_put32(e + 12, (uint32_t)count);
    sector0[510] = 0x55; sector0[511] = 0xAA;
    *start = first * sector_size;
    *length = count * sector_size;
    return 0;
}

/* Changes the type of the one primary partition with exactly this place and size. */
static int mbr_set_type(uint8_t *sector0, uint32_t sector_size, uint64_t start, uint64_t length, uint8_t type)
{
    int i;
    if (sector0[510] != 0x55 || sector0[511] != 0xAA || !start) return -1;
    for (i = 0; i < 4; i++) {
        uint8_t *e = sector0 + 446 + i * 16;
        if (e[4] && (uint64_t)mbr_get32(e + 8) * sector_size == start
            && (uint64_t)mbr_get32(e + 12) * sector_size == length) {
            e[4] = type;
            return 0;
        }
    }
    return -1;
}
#endif
