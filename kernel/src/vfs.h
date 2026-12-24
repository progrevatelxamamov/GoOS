/* Virtual filesystem and file descriptors. */
#ifndef GOOS_VFS_H
#define GOOS_VFS_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VFS_PATH_MAX 256
#define VFS_NAME_MAX 128
#define VFS_FILES_MAX 256
#define FD_MAX 256

struct vfs_node {
    char name[VFS_NAME_MAX];
    char path[VFS_PATH_MAX];
    u64 size;
    u32 mode;
    const u8 *data;      /* RAM files only (initramfs modules) */
    u32 kind;            /* enum fs_kind: RAM / FAT / EXT4 */
    bool is_dir;
    bool used;
    struct vfs_node *next;
};

struct file {
    int fd;
    struct vfs_node *node;
    u64 offset;
    u32 flags;
    u32 kind;            /* enum fs_kind */
    void *handle;        /* FIL* or ext4_file* for on-disk files */
    bool used;
};

void vfs_init(void);
void vfs_mount_initramfs(void *module_response);
struct vfs_node *vfs_lookup(const char *path);
struct vfs_node *vfs_add_file(const char *path, const void *data, u64 size);
void vfs_list(void);

int  fd_alloc(struct file *f);
void fd_free(int fd);
struct file *fd_get(int fd);
int  vfs_open(const char *path, u32 flags);
int  vfs_read(int fd, void *buf, size_t count);
int  vfs_write(int fd, const void *buf, size_t count);
int  vfs_close(int fd);
int  vfs_seek(int fd, s64 offset, int whence);
int  vfs_ioctl(int fd, unsigned long request, void *arg);

extern struct file files[FD_MAX];
extern struct file *stdin_file;
extern struct file *stdout_file;
extern struct file *stderr_file;

#ifdef __cplusplus
}
#endif

#endif /* GOOS_VFS_H */
