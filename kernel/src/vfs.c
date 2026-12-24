#include <vfs.h>
#include <mm/heap.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <limine.h>
#include <fs.h>
#include <drivers/ps2kbd.h>
#include <sched.h>

static struct vfs_node nodes[VFS_FILES_MAX];
static u32 node_count;
static struct vfs_node *node_list;

struct file files[FD_MAX];
struct file *stdin_file;

struct file *stdout_file;
struct file *stderr_file;

void vfs_init(void) {
    memset(nodes, 0, sizeof(nodes));
    memset(files, 0, sizeof(files));
    node_count = 0;
    node_list = 0;
}

struct vfs_node *vfs_add_file(const char *path, const void *data, u64 size) {
    if (path == 0 || node_count >= VFS_FILES_MAX) {
        return 0;
    }
    struct vfs_node *n = &nodes[node_count++];
    memset(n, 0, sizeof(*n));
    snprintf(n->path, sizeof(n->path), "%s", path);
    const char *slash = strrchr(path, '/');
    snprintf(n->name, sizeof(n->name), "%s", slash ? slash + 1 : path);
    n->data = (const u8 *)data;
    n->size = size;
    n->mode = 0644;
    n->used = true;
    n->next = node_list;
    node_list = n;
    return n;
}

void vfs_mount_initramfs(void *module_response) {
    struct limine_module_response *modules = module_response;
    if (modules == 0) {
        return;
    }
    for (uint64_t i = 0; i < modules->module_count; i++) {
        struct limine_file *f = modules->modules[i];
        if (f == 0 || f->path == 0) {
            continue;
        }
        char path[VFS_PATH_MAX];
        snprintf(path, sizeof(path), "/%s", f->path);
        vfs_add_file(path, f->address, f->size);
        printf("vfs: /%s (%llu bytes)\n", f->path, (unsigned long long)f->size);
    }
}

static struct vfs_node *ram_lookup(const char *path) {
    for (struct vfs_node *n = node_list; n; n = n->next) {
        if (strcmp(n->path, path) == 0) {
            return n;
        }
    }
    return 0;
}

static struct vfs_node *vfs_ensure_node(const char *path, u32 kind, u64 size,
                                        bool is_dir) {
    struct vfs_node *n = ram_lookup(path);
    if (n != 0) {
        n->kind = kind;
        n->is_dir = is_dir;
        if (size > n->size) {
            n->size = size;
        }
        return n;
    }
    n = vfs_add_file(path, 0, size);
    if (n != 0) {
        n->kind = kind;
        n->is_dir = is_dir;
    }
    return n;
}

struct vfs_node *vfs_lookup(const char *path) {
    struct vfs_node *n = ram_lookup(path);
    if (n != 0) {
        return n;
    }
    /* Not a RAM file: ask the on-disk filesystems (fatfs / lwext4). */
    struct fs_file_info info;
    if (fs_stat_backend(path, &info) == 0) {
        return vfs_ensure_node(path, (u32)info.kind, info.size, info.is_dir);
    }
    return 0;
}

void vfs_list(void) {
    for (struct vfs_node *n = node_list; n; n = n->next) {
        printf("  %s (%llu bytes)\n", n->path, (unsigned long long)n->size);
    }
}

int fd_alloc(struct file *f) {
    for (int i = 0; i < FD_MAX; i++) {
        if (!files[i].used) {
            files[i] = *f;
            files[i].fd = i;
            files[i].used = true;
            return i;
        }
    }
    errno = EMFILE;
    return -1;
}

void fd_free(int fd) {
    if (fd < 0 || fd >= FD_MAX) {
        return;
    }
    memset(&files[fd], 0, sizeof(files[fd]));
}

struct file *fd_get(int fd) {
    if (fd < 0 || fd >= FD_MAX || !files[fd].used) {
        return 0;
    }
    return &files[fd];
}

int vfs_open(const char *path, u32 flags) {
    struct vfs_node *n = ram_lookup(path);
    if (n != 0 && n->kind == FS_KIND_RAM) {
        struct file f = {0};
        f.node = n;
        f.offset = 0;
        f.flags = flags;
        f.kind = FS_KIND_RAM;
        return fd_alloc(&f);
    }

    /* On-disk file below a mount point (fatfs / lwext4). */
    int kind = FS_KIND_RAM;
    void *handle = 0;
    u64 size = 0;
    if (fs_open_backend(path, flags, &kind, &handle, &size) != 0) {
        return -1;
    }
    n = vfs_ensure_node(path, (u32)kind, size, false);
    struct file f = {0};
    f.node = n;
    f.offset = 0;
    f.flags = flags;
    f.kind = (u32)kind;
    f.handle = handle;
    int fd = fd_alloc(&f);
    if (fd < 0) {
        fs_close_backend(kind, handle);
    }
    return fd;
}

int vfs_read(int fd, void *buf, size_t count) {
    struct file *f = fd_get(fd);
    if (f == 0) {
        errno = EBADF;
        return -1;
    }
    if (f->kind != FS_KIND_RAM) {
        int n = fs_read_backend((int)f->kind, f->handle, buf, count);
        if (n > 0) {
            f->offset += (u64)n;
        }
        return n;
    }
    if (f->node == 0) {
        /* Console stdin: bytes queued by the PS/2 keyboard IRQ.
         * Block (sleeping, not spinning) until at least one byte is
         * available; the boot/idle contexts keep the old poll/EOF
         * behaviour because they must never sleep. */
        int n = ps2kbd_read(buf, count);
        while (n == 0 && count != 0) {
            struct thread *t = thread_current();
            if (t == 0 || t->idle) {
                break;
            }
            thread_sleep(5);
            n = ps2kbd_read(buf, count);
        }
        return n;
    }
    if (f->offset >= f->node->size) {
        return 0;
    }
    u64 remaining = f->node->size - f->offset;
    size_t n = count < remaining ? count : (size_t)remaining;
    memcpy(buf, f->node->data + f->offset, n);
    f->offset += n;
    return (int)n;
}

int vfs_write(int fd, const void *buf, size_t count) {
    struct file *f = fd_get(fd);
    if (f == 0) {
        errno = EBADF;
        return -1;
    }
    if (f->kind != FS_KIND_RAM) {
        int n = fs_write_backend((int)f->kind, f->handle, buf, count);
        if (n > 0) {
            f->offset += (u64)n;
            if (f->node != 0 && f->offset > f->node->size) {
                f->node->size = f->offset;
            }
        }
        return n;
    }
    if (f->node != 0) {
        /* RAM files are read-only initramfs blobs. */
        errno = EINVAL;
        return -1;
    }
    extern void console_write(const char *buf, size_t len);
    console_write((const char *)buf, count);
    return (int)count;
}

int vfs_close(int fd) {
    struct file *f = fd_get(fd);
    if (f != 0 && f->kind != FS_KIND_RAM) {
        fs_close_backend((int)f->kind, f->handle);
        f->handle = 0;
    }
    fd_free(fd);
    return 0;
}

int vfs_seek(int fd, s64 offset, int whence) {
    struct file *f = fd_get(fd);
    if (f == 0) {
        errno = EBADF;
        return -1;
    }
    if (f->kind != FS_KIND_RAM) {
        u64 pos = 0;
        if (fs_seek_backend((int)f->kind, f->handle, offset, whence, &pos) != 0) {
            return -1;
        }
        f->offset = pos;
        return 0;
    }
    s64 base = 0;
    switch (whence) {
    case 0: base = 0; break;
    case 1: base = (s64)f->offset; break;
    case 2: base = f->node ? (s64)f->node->size : 0; break;
    default: errno = EINVAL; return -1;
    }
    s64 n = base + offset;
    if (n < 0) {
        errno = EINVAL;
        return -1;
    }
    f->offset = (u64)n;
    return 0;
}

int vfs_ioctl(int fd, unsigned long request, void *arg) {
    (void)fd;
    (void)request;
    (void)arg;
    errno = ENOTTY;
    return -1;
}
