/*
 * Block device layer.
 *
 * fatfs (vendor/fatfs) and lwext4 (vendor/lwext4) both need a block device.
 * The drivers register one here; the FAT glue below translates fatfs'
 * disk_* callbacks into this layer.
 */

#include <ff.h>
#include "diskio.h"
#include <disk.h>
#include <stdio.h>
#include <string.h>

static struct disk_device disks[DISK_MAX_DEVICES];
static u32 disk_count;

void disk_init(void) {
    memset(disks, 0, sizeof(disks));
    disk_count = 0;
}

struct disk_device *disk_add(const char *name, u64 sectors, u32 sector_size,
                             void *priv,
                             int (*read)(void *, u64, u32, void *),
                             int (*write)(void *, u64, u32, const void *)) {
    if (disk_count >= DISK_MAX_DEVICES) {
        return 0;
    }
    struct disk_device *d = &disks[disk_count];
    memset(d, 0, sizeof(*d));
    snprintf(d->name, sizeof(d->name), "%s", name);
    d->sector_count = sectors;
    d->sector_size = sector_size ? sector_size : 512;
    d->priv = priv;
    d->read = read;
    d->write = write;
    disk_count++;
    return d;
}

struct disk_device *disk_get(int index) {
    if (index < 0 || (u32)index >= disk_count) {
        return 0;
    }
    return &disks[index];
}

int disk_index(struct disk_device *d) {
    for (u32 i = 0; i < disk_count; i++) {
        if (&disks[i] == d) {
            return (int)i;
        }
    }
    return -1;
}

int diskdev_read(int index, u64 lba, u32 count, void *buf) {
    struct disk_device *d = disk_get(index);
    if (d == 0 || d->read == 0) {
        return -1;
    }
    return d->read(d->priv, lba, count, buf);
}

int diskdev_write(int index, u64 lba, u32 count, const void *buf) {
    struct disk_device *d = disk_get(index);
    if (d == 0 || d->write == 0) {
        return -1;
    }
    return d->write(d->priv, lba, count, buf);
}

void disk_list(void) {
    printf("disk: %u device(s)\n", (unsigned)disk_count);
    for (u32 i = 0; i < disk_count; i++) {
        printf("  [%u] %s: %llu sectors x %u bytes\n", (unsigned)i,
               disks[i].name, (unsigned long long)disks[i].sector_count,
               (unsigned)disks[i].sector_size);
    }
}

/* -------------------------------------------------------------------------
 * fatfs glue (ff.c calls these)
 * ---------------------------------------------------------------------- */

DWORD get_fattime(void) {
    /* 2026-12-24 00:00:00 — the RTC driver will supply real time later. */
    return ((DWORD)(2026 - 1980) << 25) | ((DWORD)12 << 21) | ((DWORD)24 << 16);
}

DSTATUS disk_status(BYTE pdrv) {
    return disk_get(pdrv) != 0 ? 0 : STA_NOINIT;
}

DSTATUS disk_initialize(BYTE pdrv) {
    return disk_get(pdrv) != 0 ? 0 : STA_NOINIT;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    if (diskdev_read(pdrv, sector, count, buff) < 0) {
        return RES_ERROR;
    }
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    if (diskdev_write(pdrv, sector, count, buff) < 0) {
        return RES_ERROR;
    }
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    struct disk_device *d = disk_get(pdrv);
    if (d == 0) {
        return RES_NOTRDY;
    }
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_COUNT:
        *(LBA_t *)buff = (LBA_t)d->sector_count;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buff = (WORD)d->sector_size;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD *)buff = 1;
        return RES_OK;
    case CTRL_TRIM:
        return RES_OK;
    default:
        return RES_PARERR;
    }
}
