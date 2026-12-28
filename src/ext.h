/* ext4ro - read-only ext2/3/4 reader. SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef EXT_H
#define EXT_H
#include <stdint.h>
#include <stddef.h>

/* Reads len bytes at byte offset off of one volume. Returns 0 on success. */
typedef int (*ext_read_fn)(void *ctx, uint64_t off, void *buf, uint32_t len);

#define EXT_CACHE_SLOTS 256

typedef struct {
    ext_read_fn read; void *ctx;
    uint32_t bs, inode_size, ipg, bpg, inodes, first_data, desc_size, first_meta_bg;
    uint32_t compat, incompat, ro_compat;
    uint64_t blocks;
    uint8_t *cache; uint64_t tag[EXT_CACHE_SLOTS];
} ext_fs;

typedef struct {
    uint32_t ino, flags;
    uint16_t mode;
    uint64_t size;
    int64_t mtime;
    uint8_t block[60];
} ext_inode;

#define EXT_ISDIR(m) (((m) & 0xF000) == 0x4000)
#define EXT_ISREG(m) (((m) & 0xF000) == 0x8000)
#define EXT_ISLNK(m) (((m) & 0xF000) == 0xA000)
#define EXT_FL_ENCRYPT 0x800u
#define EXT_FL_EXTENTS 0x80000u
#define EXT_FL_INLINE  0x10000000u
#define EXT_ROOT_INO 2
#define EXT_MAX_DEPTH 128

/* Directory chain from the root to the current object; used to stop symlink loops. */
typedef struct { uint32_t ino[EXT_MAX_DEPTH]; int n; } ext_chain;

int  ext_probe(const uint8_t *superblock);   /* 1024 bytes found at offset 1024 */
int  ext_open(ext_fs *fs, ext_read_fn read, void *ctx);
void ext_close(ext_fs *fs);
int  ext_get_inode(ext_fs *fs, uint32_t ino, ext_inode *out);
/* Fills buf with file data [off, off+len); len must not pass the end of the file. */
int  ext_pread(ext_fs *fs, const ext_inode *in, uint64_t off, void *buf, uint32_t len);
/* Calls cb for every entry except . and ..; a non-zero return from cb stops. */
typedef int (*ext_dir_cb)(void *arg, const char *name, int name_len, uint32_t ino);
int  ext_list(ext_fs *fs, const ext_inode *dir, ext_dir_cb cb, void *arg);
int  ext_lookup(ext_fs *fs, const ext_inode *dir, const char *name, int len, uint32_t *ino);
/* Follows symlink *in, which lives in the last directory of chain. On success *in is
   the target and chain holds the target's parents. Fails on broken links and loops. */
int  ext_follow(ext_fs *fs, ext_chain *chain, ext_inode *in);

/* Partition scanning */
typedef struct { uint64_t off, len; char label[17]; int part; } ext_vol;
int ext_scan(ext_read_fn read, void *ctx, uint32_t sector, ext_vol *out, int max);
#endif
