/* Read/write ext2/3/4 operations on top of libext2fs. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef EFS_H
#define EFS_H
#include <stdint.h>
#include <stddef.h>
#include <ext2fs/ext2_fs.h>
#include <ext2fs/ext2fs.h>

/* A device is one volume. Offsets are bytes from its start. All return 0 on success. */
typedef struct efs_dev {
    int (*read)(struct efs_dev *d, uint64_t off, void *buf, uint32_t len);
    int (*write)(struct efs_dev *d, uint64_t off, const void *buf, uint32_t len);
    int (*flush)(struct efs_dev *d);
    void *ctx;
    int write_failed;
} efs_dev;

typedef uint16_t u16;
#define EFS_NAME 257          /* UTF-16 units including the terminator */
#define EFS_DEPTH 128
#define EFS_DIRS 32

enum { EFS_OK, EFS_NOENT, EFS_NOPATH, EFS_EXIST, EFS_NOTEMPTY, EFS_NOSPACE, EFS_RDONLY,
       EFS_DENIED, EFS_NAMEBAD, EFS_IO };

typedef struct { uint32_t ino; u16 *name; char *raw; int raw_len; } efs_ent;
typedef struct { uint32_t ino; efs_ent *e; size_t n; uint64_t used; } efs_dir;

struct jnl;
typedef struct efs {
    ext2_filsys fs;
    efs_dev *dev;
    struct jnl *jnl;          /* NULL on ext2 and on read-only volumes */
    void (*on_commit)(struct efs *);    /* for tests */
    int busy, replayed;
    uint8_t saved_mounted[64];
    int writable, dirty;
    const char *why_ro;       /* why a writable open fell back to read-only */
    uint16_t saved_state;
    efs_dir dir[EFS_DIRS];
    uint64_t tick;
    uint32_t freed[65536];    /* bumped when an inode is freed, so old handles can tell */
    struct efs_resv { uint32_t ino; uint64_t blocks; } *resv;   /* promised but not yet allocated */
    size_t nresv, cresv;
    uint64_t reserved;        /* sum of resv[].blocks */
} efs;

typedef struct {
    uint32_t ino;             /* target (symlinks followed) */
    uint32_t entry;           /* inode named by the directory entry */
    uint32_t parent;
    int through_link;         /* a parent component was a symlink */
    char name[256]; int name_len;
    uint32_t walked[EFS_DEPTH]; int depth;
} efs_node;

typedef struct { uint16_t mode; uint64_t size; int64_t mtime; uint32_t flags, links; } efs_stat;

int  efs_open(efs *v, efs_dev *dev, int want_write);
void efs_close(efs *v);
int  efs_sync(efs *v);
void efs_space(efs *v, uint64_t *total, uint64_t *avail);
int  efs_getattr(efs *v, uint32_t ino, efs_stat *st);
uint32_t efs_epoch(const efs *v, uint32_t ino);
/* path uses backslashes. On EFS_NOENT, parent and name describe what would be created. */
int  efs_lookup(efs *v, const u16 *path, size_t len, efs_node *n);
const efs_dir *efs_readdir(efs *v, uint32_t ino);    /* sorted; valid until the next call */
int  efs_child(efs *v, const efs_node *dir, const efs_ent *e, efs_node *out);
size_t efs_after(const efs_dir *d, const u16 *marker, size_t len);
size_t efs_len(const u16 *s);
/* nonzero if the node must not be modified (link involved, immutable, encrypted) */
int  efs_locked(efs *v, const efs_node *n);

int  efs_read(efs *v, uint32_t ino, uint64_t off, void *buf, uint32_t len, uint32_t *done);
int  efs_write(efs *v, uint32_t ino, uint64_t off, const void *buf, uint32_t len);
int  efs_truncate(efs *v, uint32_t ino, uint64_t size);
int  efs_set_mtime(efs *v, uint32_t ino, int64_t mtime);
/* Growing a file reserves its space, because the data may arrive later (Windows caches
   writes). This gives back what is left once the file has been closed. */
void efs_release(efs *v, uint32_t ino);
int  efs_create(efs *v, const u16 *path, size_t len, int isdir, efs_node *out);
int  efs_can_remove(efs *v, const efs_node *n);
int  efs_remove(efs *v, const u16 *path, size_t len);
int  efs_rename(efs *v, const u16 *from, size_t flen, const u16 *to, size_t tlen, int replace);

/* type is 2, 3 or 4. size is in bytes. */
int  efs_format(efs_dev *dev, uint64_t size, int type, const char *label);
#endif
