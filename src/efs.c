/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "efs.h"
#include "jnl.h"

#define MAX_ENTRIES 200000
#define IMMUTABLE_FLAGS (EXT2_IMMUTABLE_FL | EXT2_APPEND_FL | 0x800 /* encrypt */ | 0x100000 /* verity */)

/* ---- libext2fs I/O manager over an efs_dev, with a small write-through cache ---- */

/* Block cache: up to 32 MiB, each block with four places it may sit. With one place each,
   two blocks used for every file could keep evicting each other. */
#define SLOTS 8192
#define WAYS 4
typedef struct {
    efs_dev *dev; unsigned char *data; int bs; unsigned slots;
    unsigned long long tag[SLOTS], used[SLOTS], clock;
} chan;

static efs_dev *opening;    /* handed to io_open; callers serialise efs_open and efs_format */

static void cache_reset(chan *c, int bs)
{
    free(c->data);
    c->slots = (32u << 20) / (unsigned)bs < SLOTS ? ((32u << 20) / (unsigned)bs) & ~(WAYS - 1u) : SLOTS;
    c->data = malloc((size_t)bs * c->slots);
    c->bs = bs;
    memset(c->tag, 0xff, sizeof c->tag);
}

static errcode_t io_open(const char *name, int flags, io_channel *out)
{
    io_channel io = calloc(1, sizeof *io);
    chan *c = calloc(1, sizeof *c);
    (void)flags;
    if (!io || !c || !opening) { free(io); free(c); return EXT2_ET_NO_MEMORY; }
    c->dev = opening;
    cache_reset(c, 1024);
    io->magic = EXT2_ET_MAGIC_IO_CHANNEL;
    io->name = strdup(name);
    io->block_size = 1024;
    io->refcount = 1;
    io->private_data = c;
    {
        extern struct struct_io_manager efs_io_manager;
        io->manager = &efs_io_manager;
    }
    if (!c->data || !io->name) return EXT2_ET_NO_MEMORY;
    *out = io;
    return 0;
}

static errcode_t io_close(io_channel io)
{
    chan *c = io->private_data;
    if (--io->refcount > 0) return 0;
    free(c->data); free(c); free(io->name); free(io);
    return 0;
}

static errcode_t io_set_blksize(io_channel io, int bs)
{
    if (io->block_size != bs) { io->block_size = bs; cache_reset(io->private_data, bs); }
    return ((chan *)io->private_data)->data ? 0 : EXT2_ET_NO_MEMORY;
}

/* count < 0 means -count bytes */
static uint64_t io_bytes(io_channel io, int count) { return count < 0 ? (uint64_t)-count : (uint64_t)count * io->block_size; }

/* where a block is cached, or, if it is not, the place that has gone longest unused */
static unsigned cache_slot(const chan *c, unsigned long long block)
{
    unsigned first = (unsigned)(block % (c->slots / WAYS)) * WAYS, s, old = first;
    for (s = first; s < first + WAYS; s++) {
        if (c->tag[s] == block) return s;
        if (c->tag[s] == ~0ULL || (c->tag[old] != ~0ULL && c->used[s] < c->used[old])) old = s;
    }
    return old;
}

static errcode_t io_read64(io_channel io, unsigned long long block, int count, void *buf)
{
    chan *c = io->private_data;
    uint64_t n = io_bytes(io, count);
    if (count == 1) {
        unsigned s = cache_slot(c, block);
        unsigned char *slot = c->data + (size_t)s * c->bs;
        if (c->tag[s] != block) {
            c->tag[s] = ~0ULL;
            if (c->dev->read(c->dev, block * c->bs, slot, (uint32_t)c->bs)) return EXT2_ET_SHORT_READ;
            c->tag[s] = block;
        }
        c->used[s] = ++c->clock;
        memcpy(buf, slot, (size_t)c->bs);
        return 0;
    }
    while (n) {
        uint32_t step = n > (1u << 20) ? 1u << 20 : (uint32_t)n;
        if (c->dev->read(c->dev, block * c->bs, buf, step)) return EXT2_ET_SHORT_READ;
        buf = (char *)buf + step; n -= step; block += step / c->bs;
    }
    return 0;
}

static errcode_t io_write64(io_channel io, unsigned long long block, int count, const void *buf)
{
    chan *c = io->private_data;
    uint64_t n = io_bytes(io, count), off = block * c->bs, i;
    for (i = 0; i < (n + c->bs - 1) / c->bs; i++) {
        unsigned s = cache_slot(c, block + i);
        if (c->tag[s] == block + i) c->tag[s] = ~0ULL;
    }
    while (n) {
        uint32_t step = n > (1u << 20) ? 1u << 20 : (uint32_t)n;
        if (c->dev->write(c->dev, off, buf, step)) { c->dev->write_failed = 1; return EXT2_ET_SHORT_WRITE; }
        buf = (const char *)buf + step; n -= step; off += step;
    }
    return 0;
}

static errcode_t io_read(io_channel io, unsigned long b, int count, void *buf) { return io_read64(io, b, count, buf); }
static errcode_t io_write(io_channel io, unsigned long b, int count, const void *buf) { return io_write64(io, b, count, buf); }
static errcode_t io_flush(io_channel io)
{
    chan *c = io->private_data;
    if (c->dev->flush && c->dev->flush(c->dev)) { c->dev->write_failed = 1; return EXT2_ET_SHORT_WRITE; }
    return 0;
}

struct struct_io_manager efs_io_manager = {
    .magic = EXT2_ET_MAGIC_IO_MANAGER, .name = "efs", .open = io_open, .close = io_close,
    .set_blksize = io_set_blksize, .read_blk = io_read, .write_blk = io_write, .flush = io_flush,
    .read_blk64 = io_read64, .write_blk64 = io_write64,
};

/* ---- open and close ---- */

static const char *unsafe_to_write(ext2_filsys fs)
{
    struct ext2_super_block *sb = fs->super;
    if (!(sb->s_state & EXT2_VALID_FS) || (sb->s_state & EXT2_ERROR_FS)) return "marked as needing a check";
    if (sb->s_last_orphan || (sb->s_feature_ro_compat & 0x10000)) return "has unfinished deletions";
    if (sb->s_feature_incompat & (0x100 | 0x8000 | 0x10000 | 0x20000)) return "uses mmp, inline_data, encryption or casefold";
    if (sb->s_feature_ro_compat & (0x100 | 0x200 | 0x2000 | 0x8000)) return "uses quota, bigalloc, project quota or verity";
    return NULL;
}

static int start_writing(efs *v);

static void set_device(efs *v, efs_dev *d) { ((chan *)v->fs->io->private_data)->dev = d; }

/* Identifies a volume we had open for writing. Linux changes the mount time and count on
   every mount, so a journal left by Linux (a crash, or hibernation) never matches. */
static void marker(const struct ext2_super_block *sb, char out[64])
{
    memset(out, 0, 64);
    snprintf(out, 64, "<ext4mount:%u:%u>", (unsigned)sb->s_mtime, (unsigned)sb->s_mnt_count);
}

static int ours(const struct ext2_super_block *sb)
{
    char m[64];
    marker(sb, m);
    return !memcmp(sb->s_last_mounted, m, sizeof sb->s_last_mounted);
}

/* libext2fs accepts geometry that no tool creates and then copies the bitmaps past the end
   of its buffers (found by fuzzing: a wrong first data block). Refuse such volumes before
   any bitmap is read; these are the rules e2fsck enforces. */
static int sane_geometry(ext2_filsys fs)
{
    const struct ext2_super_block *sb = fs->super;
    uint32_t bits = fs->blocksize * 8, first = fs->blocksize == 1024 && !(sb->s_feature_ro_compat & 0x200) ? 1 : 0;
    return sb->s_first_data_block == first
        && sb->s_clusters_per_group && !(sb->s_clusters_per_group % 8) && sb->s_clusters_per_group <= bits
        && sb->s_inodes_per_group && !(sb->s_inodes_per_group % 8) && sb->s_inodes_per_group <= bits;
}

int efs_open(efs *v, efs_dev *dev, int want_write)
{
    errcode_t r;
    memset(v, 0, sizeof *v);
    v->dev = dev;
    opening = dev;
    r = ext2fs_open("volume", EXT2_FLAG_64BITS | (want_write ? EXT2_FLAG_RW : 0), 0, 0, &efs_io_manager, &v->fs);
    opening = NULL;
    if (r && want_write) { v->why_ro = "uses features that cannot be written"; return efs_open(v, dev, 0); }
    if (r) return EFS_IO;
    if (!sane_geometry(v->fs)) {
        ext2fs_free(v->fs);
        v->fs = NULL;
        return EFS_IO;
    }
    if (!want_write) return EFS_OK;
    return start_writing(v);
}

/* gives up on writing: reopen read-only and remember why */
static int fall_back(efs *v, const char *why)
{
    efs_dev *dev = v->dev;
    jnl_free(v->jnl);
    if (v->fs) ext2fs_free(v->fs);
    if (efs_open(v, dev, 0)) return EFS_IO;
    v->why_ro = why;
    return EFS_OK;
}

static int start_writing(efs *v)
{
    struct ext2_super_block *sb = v->fs->super;
    int journal = (sb->s_feature_compat & 0x4) != 0, recover = (sb->s_feature_incompat & 0x4) != 0;
    const char *why;

    if (recover && (!journal || !ours(sb))) return fall_back(v, "not cleanly unmounted (journal needs recovery by Linux)");
    if (journal) {
        if (!(v->jnl = jnl_open(v->fs, v->dev, &why))) return fall_back(v, why);
        if (jnl_dirty(v->jnl)) {
            if (!recover || v->replayed) return fall_back(v, "has a journal that Linux must replay");
            if (jnl_replay(v->jnl)) return fall_back(v, "has a journal that could not be replayed");
            /* the replay changed the disk under us: read it all again */
            jnl_free(v->jnl); v->jnl = NULL;
            ext2fs_free(v->fs); v->fs = NULL;
            opening = v->dev;
            if (ext2fs_open("volume", EXT2_FLAG_64BITS | EXT2_FLAG_RW, 0, 0, &efs_io_manager, &v->fs)) v->fs = NULL;
            /* the replay may have replaced the superblock */
            if (v->fs && !sane_geometry(v->fs)) { ext2fs_free(v->fs); v->fs = NULL; }
            opening = NULL;
            if (!v->fs) return EFS_IO;
            v->replayed = 1;
            return start_writing(v);
        }
    }
    if ((why = unsafe_to_write(v->fs))) return fall_back(v, why);
    if (ext2fs_read_bitmaps(v->fs)) return fall_back(v, "has damaged allocation bitmaps");

    sb = v->fs->super;
    v->saved_state = sb->s_state;
    v->fs->flags |= EXT2_FLAG_MASTER_SB_ONLY;
    if (journal) {
        /* as Linux does while mounted: flag the journal as needing recovery */
        memcpy(v->saved_mounted, sb->s_last_mounted, 64);
        if (ours(sb)) memset(v->saved_mounted, 0, 64);
        marker(sb, (char *)sb->s_last_mounted);
        sb->s_feature_incompat |= 0x4;
    } else {
        /* without a journal, mark the volume unclean so that Linux checks it after a crash */
        sb->s_state &= ~EXT2_VALID_FS;
    }
    ext2fs_mark_super_dirty(v->fs);
    if (ext2fs_flush2(v->fs, 0)) return fall_back(v, "could not be written to");
    if (journal) {
        dgrp_t g;
        /* the bitmaps were loaded before the journal was attached; libext2fs rewrites them all
           on every flush, so record their contents to journal only the ones that change */
        for (g = 0; g < v->fs->group_desc_count; g++) {
            if (!ext2fs_bg_flags_test(v->fs, g, EXT2_BG_BLOCK_UNINIT)) jnl_seed(v->jnl, ext2fs_block_bitmap_loc(v->fs, g));
            if (!ext2fs_bg_flags_test(v->fs, g, EXT2_BG_INODE_UNINIT)) jnl_seed(v->jnl, ext2fs_inode_bitmap_loc(v->fs, g));
        }
        set_device(v, jnl_device(v->jnl));
        jnl_snapshot(v->jnl);
    }
    v->writable = 1;
    return EFS_OK;
}

static void drop_dir(efs_dir *d)
{
    size_t i;
    for (i = 0; i < d->n; i++) { free(d->e[i].name); free(d->e[i].raw); }
    free(d->e);
    memset(d, 0, sizeof *d);
}

static void forget_dirs(efs *v) { int i; for (i = 0; i < EFS_DIRS; i++) drop_dir(&v->dir[i]); }

int efs_sync(efs *v)
{
    if (!v->writable || (!v->dirty && !(v->jnl && jnl_pending(v->jnl)))) return EFS_OK;
    if (v->dev->write_failed) return EFS_IO;
    if (ext2fs_flush2(v->fs, 0)) goto failed;
    if (v->jnl) {
        if (v->on_commit) v->on_commit(v);
        if (jnl_commit(v->jnl)) goto failed;
    }
    v->dirty = 0;
    return EFS_OK;
failed:
    /* what is in memory can no longer be saved: stop writing for good */
    v->dev->write_failed = 1;
    return EFS_IO;
}

/* commits between operations, never in the middle of one */
static int done_with(efs *v, int rc)
{
    if (--v->busy == 0 && v->jnl && v->writable && jnl_full(v->jnl)) {
        int r = efs_sync(v);
        if (!rc) rc = r;
    }
    return rc;
}

/* ---- space promised to grown files, as Linux's delayed allocation reserves it ---- */

static uint64_t reserved_for(const efs *v, uint32_t ino)
{
    size_t i;
    for (i = 0; i < v->nresv; i++) if (v->resv[i].ino == ino) return v->resv[i].blocks;
    return 0;
}

static void unreserve(efs *v, uint32_t ino, uint64_t blocks)
{
    size_t i;
    for (i = 0; i < v->nresv; i++) {
        if (v->resv[i].ino != ino) continue;
        if (blocks > v->resv[i].blocks) blocks = v->resv[i].blocks;
        v->resv[i].blocks -= blocks;
        v->reserved -= blocks;
        if (!v->resv[i].blocks) v->resv[i] = v->resv[--v->nresv];
        return;
    }
}

static int reserve(efs *v, uint32_t ino, uint64_t blocks)
{
    size_t i;
    for (i = 0; i < v->nresv && v->resv[i].ino != ino; i++) { }
    if (i == v->nresv) {
        if (v->nresv == v->cresv) {
            size_t cap = v->cresv ? v->cresv * 2 : 16;
            void *p = realloc(v->resv, cap * sizeof *v->resv);
            if (!p) return -1;
            v->resv = p; v->cresv = cap;
        }
        v->resv[i].ino = ino; v->resv[i].blocks = 0; v->nresv++;
    }
    v->resv[i].blocks += blocks;
    v->reserved += blocks;
    return 0;
}

/* free blocks nobody has been promised */
static uint64_t unpromised(const efs *v)
{
    uint64_t avail = ext2fs_free_blocks_count(v->fs->super);
    return avail > v->reserved ? avail - v->reserved : 0;
}

void efs_release(efs *v, uint32_t ino) { unreserve(v, ino, ~0ULL); }

void efs_close(efs *v)
{
    int clean;
    free(v->resv); v->resv = NULL; v->nresv = v->cresv = 0; v->reserved = 0;
    forget_dirs(v);
    if (!v->fs) return;
    clean = v->writable && !efs_sync(v) && !v->dev->write_failed;
    if (v->jnl) set_device(v, v->dev);
    if (clean) {
        struct ext2_super_block *sb = v->fs->super;
        v->fs->flags |= EXT2_FLAG_MASTER_SB_ONLY;
        if (v->jnl) {
            sb->s_feature_incompat &= ~0x4;
            memcpy(sb->s_last_mounted, v->saved_mounted, 64);
        } else sb->s_state = v->saved_state;
        ext2fs_mark_super_dirty(v->fs);
        if (ext2fs_close_free(&v->fs)) ext2fs_free(v->fs);
    } else {
        v->fs->flags &= ~(EXT2_FLAG_DIRTY | EXT2_FLAG_BB_DIRTY | EXT2_FLAG_IB_DIRTY);
        ext2fs_free(v->fs);
    }
    jnl_free(v->jnl);
    v->jnl = NULL; v->fs = NULL; v->writable = 0;
}

void efs_space(efs *v, uint64_t *total, uint64_t *avail)
{
    *total = ext2fs_blocks_count(v->fs->super) * v->fs->blocksize;
    *avail = unpromised(v) * v->fs->blocksize;
}

/* ---- names ---- */

/* ext names are bytes. Valid UTF-8 maps to UTF-16; characters Windows forbids map to
   U+F000+c (the WSL convention); stray bytes map to U+F100+b. */
static size_t to_windows(const char *s, int len, u16 *out)
{
    const unsigned char *p = (const unsigned char *)s;
    int i = 0;
    size_t o = 0;
    while (i < len && o < EFS_NAME - 1) {
        unsigned c = p[i], cp = 0;
        int n = 0, k;
        if (c < 0x80) {
            out[o++] = (u16)((c < 32 || strchr("\\/:*?\"<>|", (int)c)
                       || ((c == '.' || c == ' ') && i == len - 1)) ? 0xF000 + c : c);
            i++; continue;
        }
        if (c >= 0xC2 && c < 0xE0) n = 1, cp = c & 0x1F;
        else if (c >= 0xE0 && c < 0xF0) n = 2, cp = c & 0x0F;
        else if (c >= 0xF0 && c < 0xF5) n = 3, cp = c & 0x07;
        for (k = 1; n && k <= n; k++) {
            if (i + k >= len || (p[i + k] & 0xC0) != 0x80) { n = 0; break; }
            cp = cp << 6 | (p[i + k] & 0x3F);
        }
        if (!n || (n == 2 && (cp < 0x800 || (cp >= 0xD800 && cp < 0xE000))) || (n == 3 && (cp < 0x10000 || cp > 0x10FFFF))) {
            out[o++] = (u16)(0xF100 + c); i++; continue;
        }
        if (cp >= 0x10000) {
            if (o + 2 > EFS_NAME - 1) break;
            cp -= 0x10000;
            out[o++] = (u16)(0xD800 + (cp >> 10));
            out[o++] = (u16)(0xDC00 + (cp & 0x3FF));
        } else out[o++] = (u16)cp;
        i += n + 1;
    }
    out[o] = 0;
    return o;
}

/* For new names. Returns the byte length, or -1 if the name cannot be stored. */
static int to_linux(const u16 *s, size_t len, char *out)
{
    size_t i;
    int o = 0;
    for (i = 0; i < len; i++) {
        uint32_t c = s[i];
        if (o > 255 - 4) { if (o + (c < 0x80 ? 1 : c < 0x800 ? 2 : 3) > 255) return -1; }
        if (c >= 0xF000 && c < 0xF200) {
            c &= 0xFF;
            if (c == 0 || c == '/') return -1;
            out[o++] = (char)c;
            continue;
        }
        if (c >= 0xD800 && c < 0xE000) {
            if (c >= 0xDC00 || i + 1 >= len || s[i + 1] < 0xDC00 || s[i + 1] >= 0xE000) return -1;
            c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
        }
        if (c == 0 || c == '/') return -1;
        if (o + (c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4) > 255) return -1;
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
        else { out[o++] = (char)(0xF0 | c >> 18); out[o++] = (char)(0x80 | (c >> 12 & 63)); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
    }
    if (o == 0 || (o == 1 && out[0] == '.') || (o == 2 && out[0] == '.' && out[1] == '.')) return -1;
    out[o] = 0;
    return o;
}

/* ---- reading ---- */

size_t efs_len(const u16 *s) { size_t n = 0; while (s[n]) n++; return n; }

static int cmp(const u16 *a, size_t an, const u16 *b, size_t bn)
{
    size_t i, n = an < bn ? an : bn;
    for (i = 0; i < n; i++) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return an < bn ? -1 : an > bn;
}

static int by_name(const void *a, const void *b)
{
    const efs_ent *x = a, *y = b;
    return cmp(x->name, efs_len(x->name), y->name, efs_len(y->name));
}

struct build { efs_dir d; size_t cap; int failed; };

static int add_cb(ext2_ino_t dir, int entry, struct ext2_dir_entry *de, int offset, int bs, char *buf, void *arg)
{
    struct build *b = arg;
    int len = ext2fs_dirent_name_len(de);
    u16 w[EFS_NAME];
    efs_ent *e;
    size_t n;
    (void)dir; (void)offset; (void)bs; (void)buf;
    if (entry == DIRENT_DOT_FILE || entry == DIRENT_DOT_DOT_FILE || !de->inode || !len || len > 255) return 0;
    if (b->d.n >= MAX_ENTRIES) { b->failed = 1; return DIRENT_ABORT; }
    if (b->d.n == b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 32;
        void *p = realloc(b->d.e, cap * sizeof *b->d.e);
        if (!p) { b->failed = 1; return DIRENT_ABORT; }
        b->d.e = p; b->cap = cap;
    }
    n = to_windows(de->name, len, w);
    e = &b->d.e[b->d.n];
    e->ino = de->inode;
    e->raw_len = len;
    e->name = malloc((n + 1) * sizeof(u16));
    e->raw = malloc((size_t)len + 1);
    if (!e->name || !e->raw) { free(e->name); free(e->raw); b->failed = 1; return DIRENT_ABORT; }
    memcpy(e->name, w, (n + 1) * sizeof(u16));
    memcpy(e->raw, de->name, (size_t)len);
    e->raw[len] = 0;
    b->d.n++;
    return 0;
}

const efs_dir *efs_readdir(efs *v, uint32_t ino)
{
    struct build b;
    efs_dir *slot = &v->dir[0];
    int i;

    for (i = 0; i < EFS_DIRS; i++) {
        if (v->dir[i].ino == ino) { v->dir[i].used = ++v->tick; return &v->dir[i]; }
        if (v->dir[i].used < slot->used) slot = &v->dir[i];
    }
    if (ext2fs_check_directory(v->fs, ino)) return NULL;
    memset(&b, 0, sizeof b);
    if (ext2fs_dir_iterate2(v->fs, ino, 0, NULL, add_cb, &b) || b.failed) { drop_dir(&b.d); return NULL; }
    if (b.d.n) qsort(b.d.e, b.d.n, sizeof *b.d.e, by_name);
    drop_dir(slot);
    *slot = b.d;
    slot->ino = ino;
    slot->used = ++v->tick;
    return slot;
}

size_t efs_after(const efs_dir *d, const u16 *marker, size_t len)
{
    size_t lo = 0, hi = d->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cmp(d->e[mid].name, efs_len(d->e[mid].name), marker, len) <= 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static const efs_ent *find(const efs_dir *d, const u16 *name, size_t len)
{
    size_t at = efs_after(d, name, len);
    if (!at || cmp(d->e[at - 1].name, efs_len(d->e[at - 1].name), name, len)) return NULL;
    return &d->e[at - 1];
}

uint32_t efs_epoch(const efs *v, uint32_t ino) { return v->freed[ino & 0xFFFF]; }

int efs_getattr(efs *v, uint32_t ino, efs_stat *st)
{
    struct ext2_inode in;
    if (ext2fs_read_inode(v->fs, ino, &in)) return EFS_IO;
    st->mode = in.i_mode;
    st->size = LINUX_S_ISDIR(in.i_mode) ? in.i_size : EXT2_I_SIZE(&in);
    st->mtime = (int32_t)in.i_mtime;
    st->flags = in.i_flags;
    st->links = in.i_links_count;
    return EFS_OK;
}

/* Symlinks are followed here rather than with ext2fs_namei_follow, which reads one block
   for a long link but trusts the length stored on disk, so a damaged or crafted volume
   makes it read past its buffer. */
#define MAX_LINKS 8

/* The target of symlink ino, at most one block long. NULL if it cannot be trusted. */
static char *link_target(efs *v, const struct ext2_inode *in, ext2_ino_t ino, size_t *len)
{
    struct ext2_inode copy = *in;
    uint64_t size = EXT2_I_SIZE(&copy);
    blk64_t block = 0;
    char *buf;

    if (!size || size >= v->fs->blocksize || (in->i_flags & EXT4_INLINE_DATA_FL)) return NULL;
    if (!(buf = malloc(v->fs->blocksize))) return NULL;
    if (ext2fs_is_fast_symlink(&copy)) {
        if (size >= sizeof copy.i_block) goto fail;
        memcpy(buf, copy.i_block, (size_t)size);
    } else if (ext2fs_bmap2(v->fs, ino, &copy, NULL, 0, 0, NULL, &block) || !block
               || block >= ext2fs_blocks_count(v->fs->super)
               || io_channel_read_blk64(v->fs->io, block, 1, buf)) goto fail;
    *len = (size_t)size;
    return buf;
fail:
    free(buf);
    return NULL;
}

/* Follows path from dir. links counts every link followed, so loops and chains end. */
static int resolve(efs *v, ext2_ino_t dir, const char *path, size_t len, int *links, ext2_ino_t *out)
{
    size_t i = 0;
    ext2_ino_t at = dir;

    if (len && path[0] == '/') at = EXT2_ROOT_INO;
    while (i < len) {
        size_t start;
        ext2_ino_t ino;
        struct ext2_inode in;
        while (i < len && path[i] == '/') i++;
        start = i;
        while (i < len && path[i] != '/') i++;
        if (i == start) break;
        if (i - start > 255 || ext2fs_lookup(v->fs, at, path + start, (int)(i - start), NULL, &ino)
            || ext2fs_read_inode(v->fs, ino, &in)) return -1;
        if (LINUX_S_ISLNK(in.i_mode)) {
            size_t n = 0;
            char *target;
            int r;
            if (++*links > MAX_LINKS || !(target = link_target(v, &in, ino, &n))) return -1;
            r = resolve(v, at, target, n, links, &ino);
            free(target);
            if (r) return -1;
        }
        at = ino;
    }
    *out = at;
    return 0;
}

int efs_child(efs *v, const efs_node *dir, const efs_ent *e, efs_node *out)
{
    struct ext2_inode in;
    efs_node n = *dir;
    efs_stat st;
    int i;

    if (n.depth >= EFS_DEPTH) return EFS_IO;
    if (dir->entry != dir->ino) n.through_link = 1;
    n.walked[n.depth++] = dir->ino;
    n.parent = dir->ino;
    n.ino = n.entry = e->ino;
    n.name_len = e->raw_len;
    memcpy(n.name, e->raw, (size_t)e->raw_len + 1);
    if (ext2fs_read_inode(v->fs, e->ino, &in)) return EFS_IO;
    if (LINUX_S_ISLNK(in.i_mode)) {
        ext2_ino_t target = 0;
        int links = 0;
        /* a broken or looping link stays a link */
        if (!resolve(v, dir->ino, n.name, (size_t)n.name_len, &links, &target) && target != e->ino
            && !efs_getattr(v, target, &st)) {
            int seen = 0;
            if (LINUX_S_ISDIR(st.mode))
                for (i = 0; i < n.depth; i++) if (n.walked[i] == target) seen = 1;
            if (!seen) n.ino = target;
        }
    }
    *out = n;
    return EFS_OK;
}

/* Finds one path component. Searches by the Linux name directly; only names that use the
   private-use mapping characters need the (much slower) converted listing. */
static int find_name(efs *v, uint32_t dir, const u16 *name, size_t len, efs_ent *out, char *raw)
{
    const efs_dir *d;
    const efs_ent *e;
    size_t i;
    ext2_ino_t ino;
    int n = to_linux(name, len, raw);
    out->raw = raw;
    if (n > 0 && !ext2fs_lookup(v->fs, dir, raw, n, NULL, &ino)) {
        out->ino = ino; out->raw_len = n;
        return EFS_OK;
    }
    if (ext2fs_check_directory(v->fs, dir)) return EFS_NOPATH;
    for (i = 0; i < len && !(name[i] >= 0xF000 && name[i] < 0xF200); i++) ;
    if (i == len) return EFS_NOENT;
    if (!(d = efs_readdir(v, dir))) return EFS_NOPATH;
    if (!(e = find(d, name, len))) return EFS_NOENT;
    memcpy(raw, e->raw, (size_t)e->raw_len + 1);
    out->ino = e->ino; out->raw_len = e->raw_len;
    return EFS_OK;
}

int efs_lookup(efs *v, const u16 *path, size_t len, efs_node *n)
{
    size_t i = 0;
    efs_node cur;
    memset(&cur, 0, sizeof cur);
    cur.ino = cur.entry = cur.parent = EXT2_ROOT_INO;
    for (;;) {
        efs_ent e;
        char raw[256];
        size_t start, k;
        int last, r;
        while (i < len && path[i] == '\\') i++;
        if (i == len) break;
        start = i;
        while (i < len && path[i] != '\\') i++;
        k = i - start;
        last = i == len;
        if ((r = find_name(v, cur.ino, path + start, k, &e, raw))) {
            if (r != EFS_NOENT || !last) return EFS_NOPATH;
            *n = cur;
            if (cur.entry != cur.ino) n->through_link = 1;
            n->parent = cur.ino;
            n->ino = n->entry = 0;
            n->name_len = to_linux(path + start, k, n->name);
            return EFS_NOENT;
        }
        if (efs_child(v, &cur, &e, &cur)) return EFS_NOPATH;
    }
    *n = cur;
    return EFS_OK;
}

int efs_locked(efs *v, const efs_node *n)
{
    efs_stat st;
    if (n->through_link || n->ino != n->entry) return 1;
    if (efs_getattr(v, n->ino, &st) || LINUX_S_ISLNK(st.mode)) return 1;
    return (st.flags & IMMUTABLE_FLAGS) != 0;
}

/* where a file block is on disk; 0 for a hole or space that was never written */
static int disk_block(efs *v, uint32_t ino, struct ext2_inode *in, uint64_t block, blk64_t *out)
{
    int flags = 0;
    *out = 0;
    if (ext2fs_bmap2(v->fs, ino, in, NULL, 0, block, &flags, out)) return -1;
    if (flags & BMAP_RET_UNINIT) *out = 0;
    return *out && *out >= ext2fs_blocks_count(v->fs->super) ? -1 : 0;
}

/* Reads neighbouring blocks with one request, up to 1 MiB, instead of one block at a
   time: the larger part of what Linux gains from its read-ahead. */
static int read_blocks(efs *v, uint32_t ino, struct ext2_inode *in, uint64_t off, char *buf,
                       uint32_t len, uint32_t *done)
{
    uint32_t bs = v->fs->blocksize, max = (1u << 20) / bs;
    char *part = NULL;
    int r = EFS_IO;
    while (len) {
        uint64_t block = off / bs;
        uint32_t skip = (uint32_t)(off % bs), count = 1, n;
        blk64_t at, next;
        if (disk_block(v, ino, in, block, &at)) goto out;
        if (skip || len < bs) {         /* part of a block */
            n = bs - skip < len ? bs - skip : len;
            if (!at) memset(buf, 0, n);
            else {
                if (!part && !(part = malloc(bs))) goto out;
                if (io_channel_read_blk64(v->fs->io, at, 1, part)) goto out;
                memcpy(buf, part + skip, n);
            }
        } else {                        /* whole blocks: take the neighbours along */
            while (count < max && count < len / bs) {
                if (disk_block(v, ino, in, block + count, &next)) goto out;
                if (at ? next != at + count : next != 0) break;
                count++;
            }
            n = count * bs;
            if (!at) memset(buf, 0, n);
            else if (io_channel_read_blk64(v->fs->io, at, (int)count, buf)) goto out;
        }
        buf += n; off += n; len -= n; *done += n;
    }
    r = EFS_OK;
out:
    free(part);
    return r;
}

int efs_read(efs *v, uint32_t ino, uint64_t off, void *buf, uint32_t len, uint32_t *done)
{
    struct ext2_inode in;
    ext2_file_t f;
    __u64 pos;
    unsigned got;
    size_t stored = 0;
    *done = 0;
    if (ext2fs_read_inode(v->fs, ino, &in) || !LINUX_S_ISREG(in.i_mode)) return EFS_IO;
    if (in.i_flags & 0x800) return EFS_DENIED;
    if (off >= EXT2_I_SIZE(&in)) return EFS_OK;
    if (len > EXT2_I_SIZE(&in) - off) len = (uint32_t)(EXT2_I_SIZE(&in) - off);
    if (!(in.i_flags & EXT4_INLINE_DATA_FL)) return read_blocks(v, ino, &in, off, buf, len, done);
    /* a small file stored in the inode itself; libext2fs reads past its buffer if such a
       file claims to be longer than what is stored there */
    if (ext2fs_inline_data_size(v->fs, ino, &stored) || EXT2_I_SIZE(&in) > stored) return EFS_IO;
    if (ext2fs_file_open(v->fs, ino, 0, &f)) return EFS_IO;
    if (ext2fs_file_llseek(f, off, EXT2_SEEK_SET, &pos)) goto fail;
    while (len) {
        if (ext2fs_file_read(f, (char *)buf + *done, len, &got) || !got) goto fail;
        *done += got; len -= got;
    }
    ext2fs_file_close(f);
    return EFS_OK;
fail:
    ext2fs_file_close(f);
    return EFS_IO;
}

/* ---- writing ---- */

static int err(errcode_t r)
{
    if (!r) return EFS_OK;
    if (r == EXT2_ET_BLOCK_ALLOC_FAIL || r == EXT2_ET_INODE_ALLOC_FAIL || r == EXT2_ET_DIR_NO_SPACE) return EFS_NOSPACE;
    return EFS_IO;
}

static void touch(struct ext2_inode *in) { in->i_mtime = in->i_ctime = (__u32)time(NULL); }

/* directory link counts stop being counted past 65000 (dir_nlink) */
static void links_add(struct ext2_inode *in, int delta)
{
    if (LINUX_S_ISDIR(in->i_mode) && in->i_links_count == 1) return;
    if (LINUX_S_ISDIR(in->i_mode) && delta > 0 && in->i_links_count >= 64999) in->i_links_count = 1;
    else in->i_links_count += delta;
}

static int adjust_dir(efs *v, uint32_t ino, int delta)
{
    struct ext2_inode in;
    if (ext2fs_read_inode(v->fs, ino, &in)) return EFS_IO;
    if (delta) links_add(&in, delta);
    touch(&in);
    return err(ext2fs_write_inode(v->fs, ino, &in));
}

/* call before and after every change; libext2fs keeps counts in memory until flushed */
static void changed(efs *v) { v->dirty = 1; forget_dirs(v); }

static int ftype(uint16_t mode)
{
    if (LINUX_S_ISDIR(mode)) return EXT2_FT_DIR;
    if (LINUX_S_ISLNK(mode)) return EXT2_FT_SYMLINK;
    if (LINUX_S_ISCHR(mode)) return EXT2_FT_CHRDEV;
    if (LINUX_S_ISBLK(mode)) return EXT2_FT_BLKDEV;
    if (LINUX_S_ISFIFO(mode)) return EXT2_FT_FIFO;
    if (LINUX_S_ISSOCK(mode)) return EXT2_FT_SOCK;
    return EXT2_FT_REG_FILE;
}

static errcode_t link_entry(efs *v, uint32_t dir, const char *name, uint32_t ino, int type)
{
    errcode_t r = ext2fs_link(v->fs, dir, name, ino, type);
    if (r == EXT2_ET_DIR_NO_SPACE) {
        if (!(r = ext2fs_expand_dir(v->fs, dir))) r = ext2fs_link(v->fs, dir, name, ino, type);
    }
    return r;
}

static int write_step(efs *v, uint32_t ino, uint64_t off, const void *buf, uint32_t len)
{
    struct ext2_inode in;
    ext2_file_t f;
    __u64 pos;
    unsigned put;
    errcode_t r;
    uint64_t end = off + len, before;

    if (!v->writable || v->dev->write_failed) return EFS_RDONLY;
    if (ext2fs_read_inode(v->fs, ino, &in) || !LINUX_S_ISREG(in.i_mode)) return EFS_IO;
    if (!len) return EFS_OK;
    if (end < off) return EFS_NOSPACE;
    /* refuse early rather than fail half way through the allocation */
    {
        uint64_t need = len / v->fs->blocksize + 16, own = reserved_for(v, ino);
        if (end > EXT2_I_SIZE(&in) && need > own && need - own > unpromised(v)) return EFS_NOSPACE;
        before = ext2fs_get_stat_i_blocks(v->fs, &in);
    }
    changed(v);
    if ((r = ext2fs_file_open(v->fs, ino, EXT2_FILE_WRITE, &f))) return err(r);
    r = ext2fs_file_llseek(f, off, EXT2_SEEK_SET, &pos);
    while (!r && len) {
        r = ext2fs_file_write(f, buf, len, &put);
        if (!r && !put) r = EXT2_ET_SHORT_WRITE;
        if (!r) { buf = (const char *)buf + put; len -= put; }
    }
    if (!r && end > ext2fs_file_get_size(f)) r = ext2fs_file_set_size2(f, end);
    { errcode_t c = ext2fs_file_close(f); if (!r) r = c; }
    if (ext2fs_read_inode(v->fs, ino, &in)) return EFS_IO;
    {   /* what was just allocated no longer needs to be held back */
        uint64_t after = ext2fs_get_stat_i_blocks(v->fs, &in);
        if (after > before) unreserve(v, ino, (after - before) / (v->fs->blocksize / 512));
    }
    touch(&in);
    if (ext2fs_write_inode(v->fs, ino, &in) && !r) return EFS_IO;
    return err(r);
}

static int do_truncate(efs *v, uint32_t ino, uint64_t size)
{
    struct ext2_inode in;
    ext2_file_t f;
    errcode_t r;
    if (!v->writable || v->dev->write_failed) return EFS_RDONLY;
    if (ext2fs_read_inode(v->fs, ino, &in) || !LINUX_S_ISREG(in.i_mode)) return EFS_IO;
    if (size >= (1ULL << 32) * v->fs->blocksize) return EFS_NOSPACE;
    if (size == EXT2_I_SIZE(&in)) return EFS_OK;
    {   /* grown files get their space promised now: a later write must not find the disk full */
        uint64_t bs = v->fs->blocksize, was = (EXT2_I_SIZE(&in) + bs - 1) / bs, now = (size + bs - 1) / bs;
        if (now > was) {
            uint64_t need = now - was;
            if (need + need / 256 + 64 > unpromised(v) || reserve(v, ino, need)) return EFS_NOSPACE;
        } else unreserve(v, ino, was - now);
    }
    changed(v);
    if ((r = ext2fs_file_open(v->fs, ino, EXT2_FILE_WRITE, &f))) return err(r);
    r = ext2fs_file_set_size2(f, size);
    { errcode_t c = ext2fs_file_close(f); if (!r) r = c; }
    if (ext2fs_read_inode(v->fs, ino, &in)) return EFS_IO;
    touch(&in);
    if (ext2fs_write_inode(v->fs, ino, &in) && !r) return EFS_IO;
    return err(r);
}

static int do_set_mtime(efs *v, uint32_t ino, int64_t mtime)
{
    struct ext2_inode in;
    if (!v->writable || v->dev->write_failed) return EFS_RDONLY;
    if (ext2fs_read_inode(v->fs, ino, &in)) return EFS_IO;
    in.i_mtime = (__u32)mtime;
    in.i_ctime = (__u32)time(NULL);
    v->dirty = 1;
    return err(ext2fs_write_inode(v->fs, ino, &in));
}

/* Every Linux user can read and write what is created from Windows. */
#define NEW_FILE_MODE (LINUX_S_IFREG | 0666)
#define NEW_DIR_MODE  (LINUX_S_IFDIR | 0777)

static int do_create(efs *v, const u16 *path, size_t len, int isdir, efs_node *out)
{
    struct ext2_inode in, parent;
    efs_node n;
    ext2_ino_t ino = 0;
    errcode_t r;
    int rc;

    if (!v->writable || v->dev->write_failed) return EFS_RDONLY;
    rc = efs_lookup(v, path, len, &n);
    if (rc == EFS_OK) return EFS_EXIST;
    if (rc != EFS_NOENT) return rc;
    if (n.name_len < 0) return EFS_NAMEBAD;
    if (n.through_link) return EFS_DENIED;
    if (ext2fs_read_inode(v->fs, n.parent, &parent)) return EFS_IO;
    if (parent.i_flags & (EXT2_IMMUTABLE_FL | 0x800)) return EFS_DENIED;
    changed(v);
    if ((r = ext2fs_new_inode(v->fs, n.parent, isdir ? NEW_DIR_MODE : NEW_FILE_MODE, 0, &ino)))
        return err(r);
    if (isdir) {
        r = ext2fs_mkdir(v->fs, n.parent, ino, n.name);
        if (r == EXT2_ET_DIR_NO_SPACE && !(r = ext2fs_expand_dir(v->fs, n.parent)))
            r = ext2fs_mkdir(v->fs, n.parent, ino, n.name);
        if (r) return err(r);
        if (ext2fs_read_inode(v->fs, ino, &in)) return EFS_IO;
        in.i_mode = NEW_DIR_MODE;
        if (ext2fs_write_inode(v->fs, ino, &in)) return EFS_IO;
    } else {
        if ((r = link_entry(v, n.parent, n.name, ino, EXT2_FT_REG_FILE))) return err(r);
        ext2fs_inode_alloc_stats2(v->fs, ino, 1, 0);
        memset(&in, 0, sizeof in);
        in.i_mode = NEW_FILE_MODE;
        in.i_links_count = 1;
        if (ext2fs_has_feature_extents(v->fs->super)) {
            ext2_extent_handle_t h;
            in.i_flags |= EXT4_EXTENTS_FL;
            if ((r = ext2fs_extent_open2(v->fs, ino, &in, &h))) return err(r);
            ext2fs_extent_free(h);
        }
    }
    /* new files belong to whoever owns the folder they are in */
    in.i_uid = parent.i_uid; in.i_gid = parent.i_gid;
    in.osd2.linux2.l_i_uid_high = parent.osd2.linux2.l_i_uid_high;
    in.osd2.linux2.l_i_gid_high = parent.osd2.linux2.l_i_gid_high;
    in.i_atime = in.i_mtime = in.i_ctime = (__u32)time(NULL);
    r = isdir ? ext2fs_write_inode(v->fs, ino, &in) : ext2fs_write_new_inode(v->fs, ino, &in);
    if (r) return err(r);
    if ((rc = adjust_dir(v, n.parent, 0))) return rc;
    forget_dirs(v);
    return out ? efs_lookup(v, path, len, out) : EFS_OK;
}

int efs_can_remove(efs *v, const efs_node *n)
{
    struct ext2_inode in;
    const efs_dir *d;
    if (!v->writable || v->dev->write_failed) return EFS_RDONLY;
    if (n->through_link || !n->name_len || n->entry == EXT2_ROOT_INO) return EFS_DENIED;
    if (ext2fs_read_inode(v->fs, n->entry, &in)) return EFS_IO;
    if (in.i_flags & (EXT2_IMMUTABLE_FL | EXT2_APPEND_FL)) return EFS_DENIED;
    if (n->entry < EXT2_FIRST_INO(v->fs->super)) return EFS_DENIED;
    if (LINUX_S_ISDIR(in.i_mode)) {
        if (!(d = efs_readdir(v, n->entry))) return EFS_IO;
        if (d->n) return EFS_NOTEMPTY;
    }
    return EFS_OK;
}

/* drops one link to an inode and frees it when the last one is gone */
static int release(efs *v, uint32_t ino)
{
    struct ext2_inode in;
    int isdir;
    if (ext2fs_read_inode(v->fs, ino, &in)) return EFS_IO;
    isdir = LINUX_S_ISDIR(in.i_mode);
    if (!isdir && in.i_links_count > 1) {
        in.i_links_count--;
        in.i_ctime = (__u32)time(NULL);
        return err(ext2fs_write_inode(v->fs, ino, &in));
    }
    if (ext2fs_file_acl_block(v->fs, &in)) {
        struct ext2_inode_large large;
        memset(&large, 0, sizeof large);
        if (ext2fs_read_inode_full(v->fs, ino, (struct ext2_inode *)&large, sizeof large)
            || ext2fs_free_ext_attr(v->fs, ino, &large)) return EFS_IO;
    }
    if (ext2fs_read_inode(v->fs, ino, &in)) return EFS_IO;
    in.i_links_count = 0;
    in.i_dtime = (__u32)time(NULL);
    if (ext2fs_write_inode(v->fs, ino, &in)) return EFS_IO;
    if (ext2fs_inode_has_valid_blocks2(v->fs, &in) && ext2fs_punch(v->fs, ino, &in, NULL, 0, ~0ULL)) return EFS_IO;
    ext2fs_inode_alloc_stats2(v->fs, ino, -1, isdir);
    v->freed[ino & 0xFFFF]++;
    efs_release(v, ino);
    return EFS_OK;
}

static int do_remove(efs *v, const u16 *path, size_t len)
{
    struct ext2_inode in;
    efs_node n;
    int rc = efs_lookup(v, path, len, &n), isdir;
    if (rc) return rc;
    if ((rc = efs_can_remove(v, &n))) return rc;
    if (ext2fs_read_inode(v->fs, n.entry, &in)) return EFS_IO;
    isdir = LINUX_S_ISDIR(in.i_mode);
    changed(v);
    if (ext2fs_unlink(v->fs, n.parent, n.name, n.entry, 0)) return EFS_IO;
    if ((rc = release(v, n.entry))) return rc;
    rc = adjust_dir(v, n.parent, isdir ? -1 : 0);
    forget_dirs(v);
    return rc;
}

static int set_dotdot(ext2_ino_t dir, int entry, struct ext2_dir_entry *de, int offset, int bs, char *buf, void *arg)
{
    (void)dir; (void)offset; (void)bs; (void)buf;
    if (entry != DIRENT_DOT_DOT_FILE) return 0;
    de->inode = *(uint32_t *)arg;
    return DIRENT_CHANGED | DIRENT_ABORT;
}

/* refuses to move a folder into itself */
static int is_inside(efs *v, uint32_t dir, uint32_t ancestor)
{
    int i;
    for (i = 0; i < 1024; i++) {
        ext2_ino_t up;
        if (dir == ancestor) return 1;
        if (dir == EXT2_ROOT_INO) return 0;
        if (ext2fs_lookup(v->fs, dir, "..", 2, NULL, &up)) return 1;
        dir = up;
    }
    return 1;
}

static int do_rename(efs *v, const u16 *from, size_t flen, const u16 *to, size_t tlen, int replace)
{
    struct ext2_inode in;
    efs_node a, b;
    int rc, isdir;

    if (!v->writable || v->dev->write_failed) return EFS_RDONLY;
    if ((rc = efs_lookup(v, from, flen, &a))) return rc;
    if (a.through_link || !a.name_len || a.entry < EXT2_FIRST_INO(v->fs->super)) return EFS_DENIED;
    if (ext2fs_read_inode(v->fs, a.entry, &in)) return EFS_IO;
    if (in.i_flags & (EXT2_IMMUTABLE_FL | EXT2_APPEND_FL)) return EFS_DENIED;
    isdir = LINUX_S_ISDIR(in.i_mode);
    rc = efs_lookup(v, to, tlen, &b);
    if (rc != EFS_OK && rc != EFS_NOENT) return rc;
    if (b.through_link) return EFS_DENIED;
    if (isdir && is_inside(v, b.parent, a.entry)) return EFS_DENIED;
    if (rc == EFS_OK) {
        if (b.parent == a.parent && !strcmp(a.name, b.name)) return EFS_OK;
        if (!replace) return EFS_EXIST;
        if (b.entry == a.entry) return EFS_OK;          /* two hard links to one file */
        {
            struct ext2_inode old;
            if (ext2fs_read_inode(v->fs, b.entry, &old)) return EFS_IO;
            if (LINUX_S_ISDIR(old.i_mode)) return EFS_DENIED;
        }
        if ((rc = do_remove(v, to, tlen))) return rc;
    } else if (b.name_len < 0) return EFS_NAMEBAD;
    changed(v);
    if ((rc = err(link_entry(v, b.parent, b.name, a.entry, ftype(in.i_mode))))) return rc;
    if (ext2fs_unlink(v->fs, a.parent, a.name, a.entry, 0)) return EFS_IO;
    if (isdir && a.parent != b.parent) {
        uint32_t up = b.parent;
        if (ext2fs_dir_iterate2(v->fs, a.entry, 0, NULL, set_dotdot, &up)) return EFS_IO;
        if ((rc = adjust_dir(v, a.parent, -1)) || (rc = adjust_dir(v, b.parent, 1))) return rc;
    } else {
        if ((rc = adjust_dir(v, a.parent, 0))) return rc;
        if (a.parent != b.parent && (rc = adjust_dir(v, b.parent, 0))) return rc;
    }
    forget_dirs(v);
    return EFS_OK;
}

/* ---- public write operations ---- */

int efs_write(efs *v, uint32_t ino, uint64_t off, const void *buf, uint32_t len)
{
    int rc = EFS_OK;
    do {
        uint32_t n = len;
        if (v->jnl) {                /* a large write becomes several transactions */
            size_t max = jnl_chunk(v->jnl) * v->fs->blocksize;
            if (n > max) n = (uint32_t)max;
        }
        v->busy++;
        rc = done_with(v, write_step(v, ino, off, buf, n));
        off += n; buf = (const char *)buf + n; len -= n;
    } while (!rc && len);
    return rc;
}

int efs_truncate(efs *v, uint32_t ino, uint64_t size) { v->busy++; return done_with(v, do_truncate(v, ino, size)); }
int efs_set_mtime(efs *v, uint32_t ino, int64_t mtime) { v->busy++; return done_with(v, do_set_mtime(v, ino, mtime)); }
int efs_create(efs *v, const u16 *path, size_t len, int isdir, efs_node *out) { v->busy++; return done_with(v, do_create(v, path, len, isdir, out)); }
int efs_remove(efs *v, const u16 *path, size_t len) { v->busy++; return done_with(v, do_remove(v, path, len)); }
int efs_rename(efs *v, const u16 *from, size_t flen, const u16 *to, size_t tlen, int replace)
{
    v->busy++;
    return done_with(v, do_rename(v, from, flen, to, tlen, replace));
}

/* ---- formatting ---- */

/* Report phases so a slow mkfs operation is attributable to a specific step. */
static void format_stage(const char *name, time_t *previous, int step, int total)
{
    time_t now = time(NULL);
    fprintf(stderr, "[format] step %d/%d: %s (previous stage: %lld s)\n",
            step, total, name, (long long)(now - *previous));
    fflush(stderr);
    *previous = now;
}

#ifdef _WIN32
__declspec(dllimport) unsigned char __stdcall SystemFunction036(void *, unsigned long);   /* RtlGenRandom */
static int random_bytes(void *p, size_t n) { return SystemFunction036(p, (unsigned long)n) ? 0 : -1; }
#else
static int random_bytes(void *p, size_t n)
{
    FILE *f = fopen("/dev/urandom", "rb");
    int ok = f && fread(p, 1, n, f) == n;
    if (f) fclose(f);
    return ok ? 0 : -1;
}
#endif

/* a random (version 4) UUID */
static int new_uuid(void *out)
{
    unsigned char *u = out;
    if (random_bytes(u, 16)) return -1;
    u[6] = (u[6] & 0x0F) | 0x40;
    u[8] = (u[8] & 0x3F) | 0x80;
    return 0;
}

/* ---- gathering writes while formatting ----
   libext2fs builds an ext2/3 journal one block at a time. Small writes are held here and
   go out sorted, neighbours together. A format cut short leaves nothing usable either
   way, so their order does not matter. */

#define GATHER 8192     /* blocks of 4 KiB: 32 MiB */

typedef struct { uint64_t block; uint32_t slot; } gathered;
typedef struct {
    efs_dev dev, *to;
    uint8_t *data, *run;
    gathered *g;
    uint32_t index[GATHER * 2];     /* 0 is empty, otherwise entry of g + 1 */
    size_t n;
} gather;

static size_t gather_find(const gather *w, uint64_t block)
{
    size_t h = (size_t)((block * 0x9E3779B97F4A7C15ULL) >> 32) % (GATHER * 2);
    while (w->index[h] && w->g[w->index[h] - 1].block != block) h = (h + 1) % (GATHER * 2);
    return h;
}

static int by_number(const void *a, const void *b)
{
    uint64_t x = ((const gathered *)a)->block, y = ((const gathered *)b)->block;
    return x < y ? -1 : x > y;
}

static int gather_out(gather *w)
{
    size_t i, len = 0;
    qsort(w->g, w->n, sizeof *w->g, by_number);
    for (i = 0; i < w->n; i++) {
        memcpy(w->run + len * 4096, w->data + (size_t)w->g[i].slot * 4096, 4096);
        len++;
        if (len == 256 || i + 1 == w->n || w->g[i + 1].block != w->g[i].block + 1) {
            if (w->to->write(w->to, (w->g[i].block + 1 - len) * 4096, w->run, (uint32_t)len * 4096))
                return -1;
            len = 0;
        }
    }
    w->n = 0;
    memset(w->index, 0, sizeof w->index);
    return 0;
}

/* writes out what is waiting if a request cannot be served beside it */
static int gather_clear_of(gather *w, uint64_t off, uint32_t len)
{
    uint64_t b;
    for (b = off / 4096; b <= (off + len - 1) / 4096; b++)
        if (w->index[gather_find(w, b)]) return gather_out(w);
    return 0;
}

static int gather_read(efs_dev *d, uint64_t off, void *buf, uint32_t len)
{
    gather *w = d->ctx;
    if (len && off / 4096 == (off + len - 1) / 4096) {
        uint32_t at = w->index[gather_find(w, off / 4096)];
        if (at) { memcpy(buf, w->data + (size_t)w->g[at - 1].slot * 4096 + off % 4096, len); return 0; }
    } else if (len && gather_clear_of(w, off, len)) return -1;
    return w->to->read(w->to, off, buf, len);
}

static int gather_write(efs_dev *d, uint64_t off, const void *buf, uint32_t len)
{
    gather *w = d->ctx;
    size_t h;
    if (len != 4096 || off % 4096) {
        if (len && gather_clear_of(w, off, len)) return -1;
        return w->to->write(w->to, off, buf, len);
    }
    h = gather_find(w, off / 4096);
    if (!w->index[h]) {
        if (w->n == GATHER) {
            if (gather_out(w)) return -1;
            h = gather_find(w, off / 4096);
        }
        w->g[w->n].block = off / 4096; w->g[w->n].slot = (uint32_t)w->n;
        w->index[h] = (uint32_t)++w->n;
    }
    memcpy(w->data + (size_t)w->g[w->index[h] - 1].slot * 4096, buf, 4096);
    return 0;
}

static int gather_flush(efs_dev *d)
{
    gather *w = d->ctx;
    return gather_out(w) || (w->to->flush && w->to->flush(w->to)) ? -1 : 0;
}

static int make_filesystem(efs_dev *dev, uint64_t size, int type, const char *label);

int efs_format(efs_dev *dev, uint64_t size, int type, const char *label)
{
    gather *w = calloc(1, sizeof *w);
    int r = EFS_IO;
    if (w && (w->data = malloc((size_t)GATHER * 4096)) && (w->run = malloc(1u << 20))
        && (w->g = malloc(GATHER * sizeof *w->g))) {
        w->to = dev;
        w->dev.read = gather_read; w->dev.write = gather_write; w->dev.flush = gather_flush; w->dev.ctx = w;
        r = make_filesystem(&w->dev, size, type, label);
        if (!r && (gather_out(w) || (dev->flush && dev->flush(dev)))) r = EFS_IO;
    }
    if (w) { free(w->data); free(w->run); free(w->g); free(w); }
    return r;
}

static int make_filesystem(efs_dev *dev, uint64_t size, int type, const char *label)
{
    struct ext2_super_block p;
    ext2_filsys fs = NULL;
    errcode_t r;
    dgrp_t g;
    ext2_ino_t i;
    time_t stage_time = time(NULL);

    if (type < 2 || type > 4 || size < (16u << 20)) return EFS_IO;
    memset(&p, 0, sizeof p);
    p.s_log_block_size = p.s_log_cluster_size = 2;      /* 4 KiB */
    ext2fs_blocks_count_set(&p, size / 4096);
    ext2fs_r_blocks_count_set(&p, size / 4096 / 20);
    p.s_rev_level = EXT2_DYNAMIC_REV;
    p.s_inode_size = 256;
    p.s_inodes_count = (__u32)(size / 16384 > 0xFFFF0000u ? 0xFFFF0000u : size / 16384);
    p.s_feature_compat = 0x8 /* ext_attr */ | 0x20 /* dir_index */;
    p.s_feature_incompat = 0x2 /* filetype */;
    p.s_feature_ro_compat = 0x1 /* sparse_super */ | 0x2 /* large_file */;
    if (type == 4) {
        p.s_feature_incompat |= 0x40 /* extents */ | 0x80 /* 64bit */ | 0x200 /* flex_bg */;
        p.s_feature_ro_compat |= 0x8 /* huge_file */ | 0x20 /* dir_nlink */ | 0x40 /* extra_isize */ | 0x400 /* metadata_csum */;
        p.s_log_groups_per_flex = 4;
        p.s_desc_size = EXT2_MIN_DESC_SIZE_64BIT;
        p.s_checksum_type = EXT2_CRC32C_CHKSUM;
    } else if (size / 4096 >= 0xFFFFFFFFu) return EFS_IO;

    format_stage("initializing filesystem structures", &stage_time, 1, type >= 3 ? 6 : 5);
    opening = dev;
    r = ext2fs_initialize("volume", EXT2_FLAG_64BITS, &p, &efs_io_manager, &fs);
    opening = NULL;
    if (r) return EFS_IO;
    format_stage("allocating filesystem tables", &stage_time, 2, type >= 3 ? 6 : 5);
    if (new_uuid(fs->super->s_uuid) || new_uuid(fs->super->s_hash_seed)) goto fail;
    if (type == 4) fs->super->s_checksum_type = EXT2_CRC32C_CHKSUM;   /* not copied by initialize */
    ext2fs_init_csum_seed(fs);
    fs->super->s_def_hash_version = EXT2_HASH_HALF_MD4;
    fs->super->s_min_extra_isize = fs->super->s_want_extra_isize = 32;
    fs->super->s_mkfs_time = (__u32)time(NULL);
    fs->super->s_max_mnt_count = -1;
    fs->super->s_errors = EXT2_ERRORS_CONTINUE;
    if (label) strncpy((char *)fs->super->s_volume_name, label, sizeof fs->super->s_volume_name);

    if ((r = ext2fs_allocate_tables(fs))) goto fail;
    format_stage("zeroing inode tables", &stage_time, 3, type >= 3 ? 6 : 5);
    for (g = 0; g < fs->group_desc_count; g++) {
        /* As mke2fs's lazy_itable_init: ext4 marks the unused part of each inode table in
           the group descriptor, so only the first group, which gets the first files, needs
           zeros now. Linux zeroes the rest in the background after mounting. */
        if (type == 4 && g && ext2fs_bg_flags_test(fs, g, EXT2_BG_INODE_UNINIT)) continue;
        if ((r = ext2fs_zero_blocks2(fs, ext2fs_inode_table_loc(fs, g), (int)fs->inode_blocks_per_group, NULL, NULL)))
            goto fail;
        ext2fs_bg_flags_set(fs, g, EXT2_BG_INODE_ZEROED);
        ext2fs_group_desc_csum_set(fs, g);
    }
    ext2fs_zero_blocks2(NULL, 0, 0, NULL, NULL);
    format_stage("creating root directories and metadata", &stage_time, 4, type >= 3 ? 6 : 5);
    /* wipe whatever was in the boot block */
    { char zero[1024]; memset(zero, 0, sizeof zero); io_channel_set_blksize(fs->io, 1024);
      r = io_channel_write_blk64(fs->io, 0, 1, zero); io_channel_set_blksize(fs->io, (int)fs->blocksize);
      if (r) goto fail; }
    if ((r = ext2fs_mkdir(fs, EXT2_ROOT_INO, EXT2_ROOT_INO, 0))) goto fail;
    /* Explicitly make the root and recovery directory accessible to everyone. */
    {
        struct ext2_inode in;
        if (ext2fs_read_inode(fs, EXT2_ROOT_INO, &in)) goto fail;
        in.i_mode = LINUX_S_IFDIR | 0777;
        if (ext2fs_write_inode(fs, EXT2_ROOT_INO, &in)) goto fail;
    }
    fs->umask = 0;
    if ((r = ext2fs_mkdir(fs, EXT2_ROOT_INO, 0, "lost+found"))) goto fail;
    if (ext2fs_lookup(fs, EXT2_ROOT_INO, "lost+found", 10, NULL, &i)) goto fail;
    {
        struct ext2_inode in;
        if (ext2fs_read_inode(fs, i, &in)) goto fail;
        in.i_mode = LINUX_S_IFDIR | 0777;
        if (ext2fs_write_inode(fs, i, &in)) goto fail;
    }
    for (i = EXT2_ROOT_INO + 1; i < EXT2_FIRST_INODE(fs->super); i++) ext2fs_inode_alloc_stats2(fs, i, +1, 0);
    ext2fs_inode_alloc_stats2(fs, EXT2_BAD_INO, +1, 0);
    if ((r = ext2fs_update_bb_inode(fs, NULL))) goto fail;
    if (type >= 3) {
        format_stage("creating journal", &stage_time, 5, 6);
        if ((r = ext2fs_add_journal_inode(fs, ext2fs_default_journal_size(ext2fs_blocks_count(fs->super)), 0)))
            goto fail;
    }
    format_stage("finalizing filesystem metadata", &stage_time, type >= 3 ? 6 : 5, type >= 3 ? 6 : 5);
    ext2fs_mark_super_dirty(fs);
    if (ext2fs_close_free(&fs)) goto fail;
    return dev->write_failed ? EFS_IO : EFS_OK;
fail:
    if (fs) { fs->flags &= ~(EXT2_FLAG_DIRTY | EXT2_FLAG_BB_DIRTY | EXT2_FLAG_IB_DIRTY); ext2fs_free(fs); }
    return EFS_IO;
}
