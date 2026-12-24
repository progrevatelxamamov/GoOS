/* On-disk filesystems mounted from block devices: FAT (fatfs) and
 * ext2/3/4 (lwext4).  This layer sits between the VFS (vfs.c) and the
 * block device layer (disk.c): it probes every registered disk, mounts
 * whatever filesystem it finds, and translates VFS paths below a mount
 * point into fatfs / lwext4 calls.
 *
 * Mount points: /mnt/fat<disk> and /mnt/ext<disk>[p<part>].
 */
#ifndef GOOS_FS_H
#define GOOS_FS_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

/* File back-ends understood by struct file (see vfs.h). */
enum fs_kind {
    FS_KIND_RAM = 0,   /* in-memory file (initramfs modules, stdio) */
    FS_KIND_FAT = 1,   /* fatfs (vendor/fatfs) */
    FS_KIND_EXT4 = 2,  /* lwext4 (vendor/lwext4) */
};

struct fs_file_info {
    u64 size;
    bool is_dir;
    int kind;
};

/* Probe all disks and mount what is found.  Prints a line per disk and
 * lists the root directory of every successful mount. */
void fs_mount_all(void);
void fs_list_mounts(void);

/* Open the file at a VFS path through its filesystem back-end.
 * On success *handle_out owns a heap handle (FIL* or ext4_file*) that
 * must be released with fs_close_backend().  Returns 0 or -1 (errno set). */
int fs_open_backend(const char *path, u32 flags, int *kind_out,
                    void **handle_out, u64 *size_out);

/* Stat a path below a mount point without keeping it open. */
int fs_stat_backend(const char *path, struct fs_file_info *info);

int fs_read_backend(int kind, void *handle, void *buf, size_t count);
int fs_write_backend(int kind, void *handle, const void *buf, size_t count);
int fs_seek_backend(int kind, void *handle, s64 offset, int whence, u64 *pos_out);
int fs_close_backend(int kind, void *handle);

/* Print the entries of a directory below a mount point (boot listing). */
void fs_list_dir(const char *vfs_path);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_FS_H */
