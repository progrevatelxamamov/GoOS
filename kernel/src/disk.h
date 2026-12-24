/* Block device layer (back-end for fatfs / lwext4). */
#ifndef GOOS_DISK_H
#define GOOS_DISK_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DISK_MAX_DEVICES 8

struct disk_device {
    char name[32];
    u64 sector_count;
    u32 sector_size;
    void *priv;
    int (*read)(void *priv, u64 lba, u32 count, void *buf);
    int (*write)(void *priv, u64 lba, u32 count, const void *buf);
};

void disk_init(void);
struct disk_device *disk_add(const char *name, u64 sectors, u32 sector_size,
                             void *priv,
                             int (*read)(void *, u64, u32, void *),
                             int (*write)(void *, u64, u32, const void *));
struct disk_device *disk_get(int index);
int disk_index(struct disk_device *d);
int diskdev_read(int index, u64 lba, u32 count, void *buf);
int diskdev_write(int index, u64 lba, u32 count, const void *buf);
void disk_list(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_DISK_H */
