/*
 * On-disk filesystem layer.
 *
 * fatfs (vendor/fatfs) provides FAT12/16/32 volumes; its block callbacks
 * (disk_read/disk_write/...) live in disk.c and map a logical drive
 * number onto a block device registered there.
 *
 * lwext4 (vendor/lwext4) provides ext2/3/4.  For each block device we
 * build an ext4_blockdev whose bread/bwrite forward to the same block
 * layer, scan the partition table (MBR/GPT via ext4_partition_scan),
 * and mount the first partition that carries an ext filesystem (or the
 * whole disk if there is no partition table).
 *
 * Mount points (disk index 0 shown):
 *   /mnt/fat0        FAT volume on disk 0 (auto-search finds the partition)
 *   /mnt/ext0        ext filesystem filling disk 0 (no partition table)
 *   /mnt/ext0p2      ext filesystem on partition 2 of disk 0
 */

#include <fs.h>
#include <vfs.h>
#include <disk.h>
#include <mm/heap.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <limits.h>

#include <ff.h>
#include "diskio.h"

#include <ext4.h>
#include <ext4_partition.h>

/* Linux open() flag bits (same numeric values as POSIX octal). */
#define GO_O_ACCMODE 0x0003
#define GO_O_RDONLY  0x0000
#define GO_O_WRONLY  0x0001
#define GO_O_RDWR    0x0002
#define GO_O_CREAT   0x0040
#define GO_O_TRUNC   0x0200
#define GO_O_APPEND  0x0400

#define FS_MAX_MOUNTS 8
#define FS_POINT_MAX 64

struct fs_mount {
    char point[FS_POINT_MAX];
    int kind;          /* FS_KIND_FAT / FS_KIND_EXT4 */
    int drive;         /* disk index */
    bool used;
    bool mounted;
    /* FAT state (kind == FS_KIND_FAT). */
    FATFS fatfs;
    /* ext4 state (kind == FS_KIND_EXT4). */
    char devname[32];
    void *scan_storage; /* ext4_part_bdevs, keeps partition bdevs alive */
};

static struct fs_mount mounts[FS_MAX_MOUNTS];

static struct fs_mount *mount_alloc(const char *point, int kind, int drive) {
    for (int i = 0; i < FS_MAX_MOUNTS; i++) {
        if (!mounts[i].used) {
            struct fs_mount *m = &mounts[i];
            memset(m, 0, sizeof(*m));
            snprintf(m->point, sizeof(m->point), "%s", point);
            m->kind = kind;
            m->drive = drive;
            m->used = true;
            return m;
        }
    }
    return 0;
}

/* Longest mount-point prefix match.  *rest_out points at the part of the
 * path below the mount point ("" for the mount point itself). */
static struct fs_mount *mount_resolve(const char *path, const char **rest_out) {
    struct fs_mount *best = 0;
    size_t best_len = 0;
    for (int i = 0; i < FS_MAX_MOUNTS; i++) {
        struct fs_mount *m = &mounts[i];
        if (!m->used || !m->mounted) {
            continue;
        }
        size_t len = strlen(m->point);
        if (strncmp(path, m->point, len) != 0) {
            continue;
        }
        if (path[len] != '\0' && path[len] != '/') {
            continue;
        }
        if (len > best_len) {
            best = m;
            best_len = len;
            if (rest_out != 0) {
                *rest_out = path + len;
            }
        }
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* ext4 block device glue                                              */
/* ------------------------------------------------------------------ */

static int ext4_bd_open(struct ext4_blockdev *bdev) {
    struct disk_device *d = (struct disk_device *)bdev->bdif->p_user;
    if (d == 0) {
        return EIO;
    }
    bdev->bdif->ph_bcnt = d->sector_count;
    return EOK;
}

static int ext4_bd_bread(struct ext4_blockdev *bdev, void *buf,
                         uint64_t blk_id, uint32_t blk_cnt) {
    struct disk_device *d = (struct disk_device *)bdev->bdif->p_user;
    int idx = disk_index(d);
    if (idx < 0) {
        return EIO;
    }
    return diskdev_read(idx, blk_id, blk_cnt, buf) == 0 ? EOK : EIO;
}

static int ext4_bd_bwrite(struct ext4_blockdev *bdev, const void *buf,
                          uint64_t blk_id, uint32_t blk_cnt) {
    struct disk_device *d = (struct disk_device *)bdev->bdif->p_user;
    int idx = disk_index(d);
    if (idx < 0) {
        return EIO;
    }
    return diskdev_write(idx, blk_id, blk_cnt, buf) == 0 ? EOK : EIO;
}

static int ext4_bd_close(struct ext4_blockdev *bdev) {
    (void)bdev;
    return EOK;
}

static struct ext4_blockdev *ext4_make_blockdev(struct disk_device *d) {
    struct ext4_blockdev *bdev = kmalloc(sizeof(*bdev));
    struct ext4_blockdev_iface *iface = kmalloc(sizeof(*iface));
    if (bdev == 0 || iface == 0) {
        kfree(bdev);
        kfree(iface);
        return 0;
    }
    memset(bdev, 0, sizeof(*bdev));
    memset(iface, 0, sizeof(*iface));
    iface->open = ext4_bd_open;
    iface->bread = ext4_bd_bread;
    iface->bwrite = ext4_bd_bwrite;
    iface->close = ext4_bd_close;
    iface->lock = 0;
    iface->unlock = 0;
    iface->ph_bsize = d->sector_size;
    iface->ph_bcnt = d->sector_count;
    iface->ph_bbuf = kmalloc(d->sector_size);
    if (iface->ph_bbuf == 0) {
        kfree(bdev);
        kfree(iface);
        return 0;
    }
    memset(iface->ph_bbuf, 0, d->sector_size);
    iface->p_user = d;
    bdev->bdif = iface;
    bdev->part_offset = 0;
    bdev->part_size = d->sector_count * (u64)d->sector_size;
    return bdev;
}

/* ------------------------------------------------------------------ */
/* Mount probing                                                       */
/* ------------------------------------------------------------------ */

static void fat_try_mount(int idx, struct disk_device *d) {
    char point[FS_POINT_MAX];
    char drive[8];
    snprintf(point, sizeof(point), "/mnt/fat%u", (unsigned)idx);
    snprintf(drive, sizeof(drive), "%u:", (unsigned)idx);

    struct fs_mount *m = mount_alloc(point, FS_KIND_FAT, idx);
    if (m == 0) {
        return;
    }
    FRESULT r = f_mount(&m->fatfs, drive, 1);
    if (r != FR_OK) {
        printf("fs: disk %u (%s): no FAT filesystem (%d)\n", (unsigned)idx,
               d->name, (int)r);
        m->used = false;
        return;
    }
    m->mounted = true;
    const char *type = m->fatfs.fs_type == FS_FAT12 ? "FAT12"
                       : m->fatfs.fs_type == FS_FAT16 ? "FAT16"
                       : m->fatfs.fs_type == FS_FAT32 ? "FAT32"
                       : m->fatfs.fs_type == FS_EXFAT ? "exFAT"
                                                       : "?";
    printf("fs: %s mounted at %s on disk %u (%s, %llu sectors)\n", type,
           point, (unsigned)idx, d->name,
           (unsigned long long)d->sector_count);
    fs_list_dir(point);
}

static void ext4_try_mount(int idx, struct disk_device *d) {
    struct ext4_blockdev *parent = ext4_make_blockdev(d);
    if (parent == 0) {
        return;
    }

    struct ext4_part_bdevs *parts = kmalloc(sizeof(*parts));
    if (parts == 0) {
        return;
    }
    memset(parts, 0, sizeof(*parts));
    int scan = ext4_partition_scan(parent, parts);

    /* Candidate block devices: partitions if a table was found, else the
     * whole disk. */
    struct ext4_blockdev *cands[4];
    u32 cand_part[4];
    int ncand = 0;
    if (scan == EOK && parts->count > 0) {
        for (u32 i = 0; i < parts->count && ncand < 4; i++) {
            cands[ncand] = &parts->partitions[i];
            cand_part[ncand] = parts->info[i].number;
            ncand++;
        }
    } else {
        cands[0] = parent;
        cand_part[0] = 0;
        ncand = 1;
    }

    for (int i = 0; i < ncand; i++) {
        char devname[32];
        char point[FS_POINT_MAX];
        if (cand_part[i] != 0) {
            snprintf(devname, sizeof(devname), "disk%up%u", (unsigned)idx,
                     (unsigned)cand_part[i]);
            snprintf(point, sizeof(point), "/mnt/ext%up%u", (unsigned)idx,
                     (unsigned)cand_part[i]);
        } else {
            snprintf(devname, sizeof(devname), "disk%u", (unsigned)idx);
            snprintf(point, sizeof(point), "/mnt/ext%u", (unsigned)idx);
        }

        int r = ext4_device_register(cands[i], devname);
        if (r != EOK && r != EEXIST) {
            printf("fs: disk %u (%s): ext4 register %s failed (%d)\n",
                   (unsigned)idx, d->name, devname, r);
            continue;
        }
        /* lwext4 requires the mount point to end with '/'. */
        char mpoint[FS_POINT_MAX];
        snprintf(mpoint, sizeof(mpoint), "%s/", point);
        r = ext4_mount(devname, mpoint, false);
        if (r != EOK) {
            /* Journal replay may need the read-only attempt first on a
             * dirty volume; try once more read-only before giving up. */
            r = ext4_mount(devname, mpoint, true);
        }
        if (r != EOK) {
            printf("fs: disk %u (%s): no ext filesystem on %s (%d)\n",
                   (unsigned)idx, d->name, devname, r);
            ext4_device_unregister(devname);
            continue;
        }

        struct fs_mount *m = mount_alloc(point, FS_KIND_EXT4, idx);
        if (m == 0) {
            ext4_umount(mpoint);
            ext4_device_unregister(devname);
            continue;
        }
        snprintf(m->devname, sizeof(m->devname), "%s", devname);
        m->scan_storage = parts; /* partition bdevs stay alive in here */
        m->mounted = true;

        /* Best effort: replay the journal if there is one. */
        ext4_recover(mpoint);
        ext4_journal_start(mpoint);

        struct ext4_mount_stats stats;
        if (ext4_mount_point_stats(mpoint, &stats) == EOK) {
            printf("fs: ext mounted at %s on disk %u (%s, %u-byte blocks, "
                   "%llu blocks)\n",
                   point, (unsigned)idx, d->name, (unsigned)stats.block_size,
                   (unsigned long long)stats.blocks_count);
        } else {
            printf("fs: ext mounted at %s on disk %u (%s)\n", point,
                   (unsigned)idx, d->name);
        }
        fs_list_dir(point);
        return; /* first working ext partition per disk is enough */
    }

    if (scan != EOK && scan != ENOENT) {
        printf("fs: disk %u (%s): partition scan error (%d)\n", (unsigned)idx,
               d->name, scan);
    }
}

void fs_mount_all(void) {
    for (int idx = 0;; idx++) {
        struct disk_device *d = disk_get(idx);
        if (d == 0) {
            break;
        }
        fat_try_mount(idx, d);
        ext4_try_mount(idx, d);
    }
    fs_list_mounts();
}

void fs_list_mounts(void) {
    printf("fs: mounts:\n");
    bool any = false;
    for (int i = 0; i < FS_MAX_MOUNTS; i++) {
        if (mounts[i].used && mounts[i].mounted) {
            printf("  %s on disk %u (%s)\n", mounts[i].point,
                   (unsigned)mounts[i].drive,
                   mounts[i].kind == FS_KIND_FAT ? "fat" : "ext4");
            any = true;
        }
    }
    if (!any) {
        printf("  (none)\n");
    }
}

/* ------------------------------------------------------------------ */
/* File operations                                                     */
/* ------------------------------------------------------------------ */

static int fat_errno(FRESULT r) {
    switch (r) {
    case FR_NO_FILE:
    case FR_NO_PATH:
        return ENOENT;
    case FR_DENIED:
    case FR_WRITE_PROTECTED:
        return EACCES;
    case FR_EXIST:
        return EEXIST;
    case FR_INVALID_OBJECT:
    case FR_INVALID_NAME:
    case FR_INVALID_PARAMETER:
        return EINVAL;
    case FR_INVALID_DRIVE:
    case FR_NOT_ENABLED:
        return ENODEV;
    default:
        return EIO;
    }
}

static void fat_translate(int drive, const char *rest, char *out, size_t outsz) {
    if (rest[0] == '\0') {
        snprintf(out, outsz, "%u:/", (unsigned)drive);
    } else {
        snprintf(out, outsz, "%u:%s", (unsigned)drive, rest);
    }
}

int fs_open_backend(const char *path, u32 flags, int *kind_out,
                    void **handle_out, u64 *size_out) {
    const char *rest = 0;
    struct fs_mount *m = mount_resolve(path, &rest);
    if (m == 0) {
        errno = ENOENT;
        return -1;
    }
    u32 acc = flags & GO_O_ACCMODE;

    if (m->kind == FS_KIND_FAT) {
        char fatpath[300];
        fat_translate(m->drive, rest, fatpath, sizeof(fatpath));
        FIL *fp = kmalloc(sizeof(FIL));
        if (fp == 0) {
            errno = ENOMEM;
            return -1;
        }
        memset(fp, 0, sizeof(*fp));
        BYTE mode = FA_OPEN_EXISTING;
        if (acc == GO_O_RDONLY) {
            mode |= FA_READ;
        } else if (acc == GO_O_WRONLY) {
            mode |= FA_WRITE;
        } else {
            mode |= FA_READ | FA_WRITE;
        }
        if (flags & GO_O_APPEND) {
            mode |= FA_OPEN_APPEND;
        } else if ((flags & GO_O_CREAT) && (flags & GO_O_TRUNC)) {
            mode |= FA_CREATE_ALWAYS;
        } else if (flags & GO_O_CREAT) {
            mode |= FA_OPEN_ALWAYS;
        }
        FRESULT r = f_open(fp, fatpath, mode);
        if (r != FR_OK) {
            errno = fat_errno(r);
            kfree(fp);
            return -1;
        }
        *kind_out = FS_KIND_FAT;
        *handle_out = fp;
        *size_out = (u64)fp->obj.objsize;
        return 0;
    }

    /* ext4 */
    ext4_file *f = kmalloc(sizeof(ext4_file));
    if (f == 0) {
        errno = ENOMEM;
        return -1;
    }
    memset(f, 0, sizeof(*f));
    int oflags = (int)acc;
    if (flags & GO_O_CREAT) {
        oflags |= O_CREAT;
    }
    if (flags & GO_O_TRUNC) {
        oflags |= O_TRUNC;
    }
    if (flags & GO_O_APPEND) {
        oflags |= O_APPEND;
    }
    int r = ext4_fopen2(f, path, oflags);
    if (r != EOK) {
        errno = r;
        kfree(f);
        return -1;
    }
    *kind_out = FS_KIND_EXT4;
    *handle_out = f;
    *size_out = (u64)f->fsize;
    return 0;
}

int fs_read_backend(int kind, void *handle, void *buf, size_t count) {
    if (kind == FS_KIND_FAT) {
        UINT br = 0;
        FRESULT r = f_read((FIL *)handle, buf, (UINT)count, &br);
        if (r != FR_OK) {
            errno = fat_errno(r);
            return -1;
        }
        return (int)br;
    }
    if (kind == FS_KIND_EXT4) {
        size_t rcnt = 0;
        int r = ext4_fread((ext4_file *)handle, buf, count, &rcnt);
        if (r != EOK) {
            errno = r;
            return -1;
        }
        return (int)rcnt;
    }
    errno = EINVAL;
    return -1;
}

int fs_write_backend(int kind, void *handle, const void *buf, size_t count) {
    if (kind == FS_KIND_FAT) {
        UINT bw = 0;
        FRESULT r = f_write((FIL *)handle, buf, (UINT)count, &bw);
        if (r != FR_OK) {
            errno = fat_errno(r);
            return -1;
        }
        return (int)bw;
    }
    if (kind == FS_KIND_EXT4) {
        size_t wcnt = 0;
        int r = ext4_fwrite((ext4_file *)handle, buf, count, &wcnt);
        if (r != EOK) {
            errno = r;
            return -1;
        }
        return (int)wcnt;
    }
    errno = EINVAL;
    return -1;
}

int fs_seek_backend(int kind, void *handle, s64 offset, int whence, u64 *pos_out) {
    if (kind == FS_KIND_FAT) {
        FIL *fp = (FIL *)handle;
        s64 base;
        if (whence == 0) {
            base = 0;
        } else if (whence == 1) {
            base = (s64)fp->fptr;
        } else if (whence == 2) {
            base = (s64)fp->obj.objsize;
        } else {
            errno = EINVAL;
            return -1;
        }
        s64 target = base + offset;
        if (target < 0) {
            errno = EINVAL;
            return -1;
        }
        FRESULT r = f_lseek(fp, (FSIZE_t)target);
        if (r != FR_OK) {
            errno = fat_errno(r);
            return -1;
        }
        *pos_out = (u64)target;
        return 0;
    }
    if (kind == FS_KIND_EXT4) {
        ext4_file *f = (ext4_file *)handle;
        s64 base;
        if (whence == 0) {
            base = 0;
        } else if (whence == 1) {
            base = (s64)f->fpos;
        } else if (whence == 2) {
            base = (s64)f->fsize;
        } else {
            errno = EINVAL;
            return -1;
        }
        s64 target = base + offset;
        if (target < 0) {
            errno = EINVAL;
            return -1;
        }
        if ((u64)target <= f->fsize) {
            int r = ext4_fseek(f, (int64_t)target, SEEK_SET);
            if (r != EOK) {
                errno = r;
                return -1;
            }
        } else {
            /* ext4_fseek refuses positions past EOF; setting fpos
             * directly gives the usual lseek-past-end behaviour. */
            f->fpos = (uint64_t)target;
        }
        *pos_out = (u64)target;
        return 0;
    }
    errno = EINVAL;
    return -1;
}

int fs_close_backend(int kind, void *handle) {
    if (handle == 0) {
        return 0;
    }
    if (kind == FS_KIND_FAT) {
        f_close((FIL *)handle);
        kfree(handle);
        return 0;
    }
    if (kind == FS_KIND_EXT4) {
        ext4_fclose((ext4_file *)handle);
        kfree(handle);
        return 0;
    }
    return 0;
}

int fs_stat_backend(const char *path, struct fs_file_info *info) {
    const char *rest = 0;
    struct fs_mount *m = mount_resolve(path, &rest);
    if (m == 0) {
        errno = ENOENT;
        return -1;
    }
    memset(info, 0, sizeof(*info));
    info->kind = m->kind;

    if (m->kind == FS_KIND_FAT) {
        char fatpath[300];
        fat_translate(m->drive, rest, fatpath, sizeof(fatpath));
        FILINFO fi;
        FRESULT r = f_stat(fatpath, &fi);
        if (r != FR_OK) {
            errno = fat_errno(r);
            return -1;
        }
        info->is_dir = (fi.fattrib & AM_DIR) != 0;
        info->size = (u64)fi.fsize;
        return 0;
    }

    /* ext4: a directory opens as a dir but not as a file.  The mount
     * point itself must be spelled with a trailing '/'. */
    char dirpath[FS_POINT_MAX + 2];
    const char *dpath = path;
    if (strcmp(path, m->point) == 0) {
        snprintf(dirpath, sizeof(dirpath), "%s/", path);
        dpath = dirpath;
    }
    ext4_dir dir;
    if (ext4_dir_open(&dir, dpath) == EOK) {
        ext4_dir_close(&dir);
        info->is_dir = true;
        info->size = 0;
        return 0;
    }
    ext4_file f;
    memset(&f, 0, sizeof(f));
    int r = ext4_fopen2(&f, path, O_RDONLY);
    if (r != EOK) {
        errno = r;
        return -1;
    }
    info->is_dir = false;
    info->size = (u64)f.fsize;
    ext4_fclose(&f);
    return 0;
}

void fs_list_dir(const char *vfs_path) {
    const char *rest = 0;
    struct fs_mount *m = mount_resolve(vfs_path, &rest);
    if (m == 0) {
        return;
    }

    if (m->kind == FS_KIND_FAT) {
        char fatpath[300];
        fat_translate(m->drive, rest, fatpath, sizeof(fatpath));
        DIR dir;
        if (f_opendir(&dir, fatpath) != FR_OK) {
            return;
        }
        printf("  %s:\n", vfs_path);
        FILINFO fi;
        int shown = 0;
        while (f_readdir(&dir, &fi) == FR_OK && fi.fname[0] != '\0' &&
               shown < 32) {
            printf("    %s%s %llu bytes\n", (fi.fattrib & AM_DIR) ? "" : "",
                   fi.fname, (unsigned long long)fi.fsize);
            shown++;
        }
        f_closedir(&dir);
        return;
    }

    char dirpath[VFS_PATH_MAX + 2];
    const char *dpath = vfs_path;
    if (strcmp(vfs_path, m->point) == 0) {
        snprintf(dirpath, sizeof(dirpath), "%s/", vfs_path);
        dpath = dirpath;
    }
    ext4_dir dir;
    if (ext4_dir_open(&dir, dpath) != EOK) {
        return;
    }
    printf("  %s:\n", vfs_path);
    const ext4_direntry *de;
    int shown = 0;
    while (shown < 32 && (de = ext4_dir_entry_next(&dir)) != 0) {
        printf("    %.*s\n", (int)de->name_length, (const char *)de->name);
        shown++;
    }
    ext4_dir_close(&dir);
}
