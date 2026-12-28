/* ext4ro - read-only ext2/3/4 reader. SPDX-License-Identifier: LGPL-3.0-or-later
   Modelled on the behaviour of ext4tc (c) 2010 Krzysztof Stasiak. */
#include <stdlib.h>
#include <string.h>
#include "ext.h"

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

/* incompat features this reader understands */
#define SUPPORTED_INCOMPAT (0x2u|0x4|0x10|0x40|0x80|0x100|0x200|0x400|0x2000|0x4000|0x8000|0x10000|0x20000)

int ext_probe(const uint8_t *sb)
{
    return le16(sb + 0x38) == 0xEF53 && le32(sb + 0x18) <= 6 && le32(sb + 0x28) != 0
        && le32(sb + 0x20) != 0 && !(le32(sb + 0x60) & 0x8 /* external journal */);
}

int ext_open(ext_fs *fs, ext_read_fn read, void *ctx)
{
    uint8_t sb[1024];
    memset(fs, 0, sizeof *fs);
    fs->read = read; fs->ctx = ctx;
    if (read(ctx, 1024, sb, 1024) || !ext_probe(sb)) return -1;
    fs->bs = 1024u << le32(sb + 0x18);
    fs->inodes = le32(sb);
    fs->first_data = le32(sb + 0x14);
    fs->bpg = le32(sb + 0x20);
    fs->ipg = le32(sb + 0x28);
    fs->inode_size = le32(sb + 0x4C) ? le16(sb + 0x58) : 128;
    fs->compat = le32(sb + 0x5C);
    fs->incompat = le32(sb + 0x60);
    fs->ro_compat = le32(sb + 0x64);
    fs->first_meta_bg = le32(sb + 0x104);
    fs->blocks = le32(sb + 4);
    fs->desc_size = 32;
    if (fs->incompat & 0x80) {
        fs->blocks |= (uint64_t)le32(sb + 0x150) << 32;
        fs->desc_size = le16(sb + 0xFE);
    }
    if (fs->incompat & ~SUPPORTED_INCOMPAT) return -1;
    /* Reject inconsistent geometry before it can drive metadata arithmetic or allocation. */
    if (fs->bs < 1024 || fs->bs > 65536 || !fs->blocks || !fs->inodes
        || !fs->ipg || !fs->bpg || fs->first_data >= fs->blocks) return -1;
    if (fs->inode_size < 128 || fs->inode_size > fs->bs || (fs->inode_size & (fs->inode_size - 1))) return -1;
    if (fs->desc_size < 32 || fs->desc_size > fs->bs || (fs->desc_size & (fs->desc_size - 1))) return -1;
    if (fs->blocks > UINT64_MAX / fs->bs) return -1;
    fs->cache = malloc((size_t)EXT_CACHE_SLOTS * fs->bs);
    return fs->cache ? 0 : -1;
}

void ext_close(ext_fs *fs) { free(fs->cache); fs->cache = NULL; }

/* Cached metadata block. The pointer is valid until the next call. */
static const uint8_t *meta(ext_fs *fs, uint64_t blk)
{
    unsigned s = (unsigned)(blk % EXT_CACHE_SLOTS);
    uint8_t *p = fs->cache + (size_t)s * fs->bs;
    if (!blk || blk >= fs->blocks || blk > UINT64_MAX / fs->bs) return NULL;
    if (fs->tag[s] != blk) {
        fs->tag[s] = 0;
        if (fs->read(fs->ctx, blk * fs->bs, p, fs->bs)) return NULL;
        fs->tag[s] = blk;
    }
    return p;
}

static int is_power(uint64_t g, uint32_t b) { while (g > 1 && g % b == 0) g /= b; return g == 1; }

static int has_super(const ext_fs *fs, uint64_t g)
{
    if (g == 0 || !(fs->ro_compat & 1)) return 1;
    return g == 1 || is_power(g, 3) || is_power(g, 5) || is_power(g, 7);
}

int ext_get_inode(ext_fs *fs, uint32_t ino, ext_inode *out)
{
    const uint8_t *p;
    uint64_t group, table, blk, mbg;
    uint32_t per, index, off, extra = 0;

    if (!fs->ipg || !fs->desc_size || !fs->bs || ino == 0 || ino > fs->inodes) return -1;
    group = (ino - 1) / fs->ipg;
    index = (ino - 1) % fs->ipg;
    per = fs->bs / fs->desc_size;
    mbg = group / per;
    if ((fs->incompat & 0x10) && mbg >= fs->first_meta_bg)
        blk = fs->first_data + mbg * per * fs->bpg + has_super(fs, mbg * per);
    else
        blk = fs->first_data + 1 + mbg;
    if (!(p = meta(fs, blk))) return -1;
    p += (group % per) * fs->desc_size;
    table = le32(p + 8);
    if (fs->desc_size >= 64) table |= (uint64_t)le32(p + 0x28) << 32;

    off = index * fs->inode_size;
    if (!(p = meta(fs, table + off / fs->bs))) return -1;
    p += off % fs->bs;

    out->ino = ino;
    out->mode = le16(p);
    out->flags = le32(p + 0x20);
    out->size = le32(p + 4);
    if (EXT_ISREG(out->mode) || EXT_ISDIR(out->mode)) out->size |= (uint64_t)le32(p + 0x6C) << 32;
    out->mtime = (int32_t)le32(p + 0x10);
    if (fs->inode_size > 128) extra = le16(p + 0x80);
    if (extra >= 12 && 128 + extra <= fs->inode_size)
        out->mtime += (int64_t)(le32(p + 0x88) & 3) << 32;
    memcpy(out->block, p + 0x28, 60);
    return 0;
}

/* Maps logical block lb. *pb == 0 means a hole or unwritten area (reads as zeros);
   *run is the number of blocks, starting at lb, that share this mapping. */
static int map_extent(ext_fs *fs, const ext_inode *in, uint64_t lb, uint64_t *pb, uint64_t *run)
{
    const uint8_t *node = in->block;
    uint32_t cap = (60 - 12) / 12;
    uint64_t limit = (uint64_t)1 << 32;   /* first block of the next subtree */
    int level, depth = -1;

    *pb = 0; *run = 1;
    for (level = 0; level <= 5; level++) {
        uint32_t n, d, i;
        if (le16(node) != 0xF30A) return -1;
        n = le16(node + 2); d = le16(node + 6);
        if (n > cap || d > 5 || (depth >= 0 && (int)d != depth - 1)) return -1;
        depth = (int)d;
        /* i = number of entries starting at or before lb */
        for (i = 0; i < n && le32(node + 12 + 12 * i) <= lb; i++) ;
        if (i < n) limit = le32(node + 12 + 12 * i);
        if (i == 0) { *run = limit - lb; return *run ? 0 : -1; }
        node += 12 * i;   /* last entry at or before lb */
        if (d == 0) {
            uint64_t first = le32(node), len = le16(node + 4);
            int unwritten = len > 32768;
            if (unwritten) len -= 32768;
            if (lb < first + len) {
                *run = first + len - lb;
                if (!unwritten) {
                    *pb = ((uint64_t)le16(node + 6) << 32 | le32(node + 8)) + (lb - first);
                    if (!*pb) return -1;
                }
            } else {
                *run = limit > lb ? limit - lb : 1;
            }
            return 0;
        }
        if (!(node = meta(fs, (uint64_t)le16(node + 8) << 32 | le32(node + 4)))) return -1;
        cap = (fs->bs - 12) / 12;
    }
    return -1;
}

static int map_indirect(ext_fs *fs, const ext_inode *in, uint64_t lb, uint64_t *pb, uint64_t *run)
{
    uint64_t ptrs = fs->bs / 4, span = 1, n;
    uint32_t blk;
    int level = 0, i;

    *run = 1;
    if (lb < 12) { *pb = le32(in->block + 4 * lb); return 0; }
    lb -= 12;
    for (i = 1; i <= 3; i++) {
        span *= ptrs;
        if (lb < span) { level = i; break; }
        lb -= span;
    }
    if (!level) return -1;
    blk = le32(in->block + 4 * (11 + level));
    for (i = level; i > 0; i--) {
        const uint8_t *p;
        if (!blk) { *pb = 0; return 0; }
        span /= ptrs;
        n = lb / span; lb %= span;
        if (!(p = meta(fs, blk))) return -1;
        blk = le32(p + 4 * n);
    }
    *pb = blk;
    return 0;
}

/* Inline data: 60 bytes in i_block, the rest in the in-inode xattr "system.data". */
static int inline_data(ext_fs *fs, const ext_inode *in, uint8_t **data, uint32_t *len)
{
    uint8_t *raw, *buf;
    uint32_t extra, start, e, vlen = 0, voff = 0, off, group, per, mbg;
    uint64_t blk, table;
    const uint8_t *p;

    /* locate the raw inode again to reach the xattr area */
    group = (in->ino - 1) / fs->ipg;
    per = fs->bs / fs->desc_size; mbg = group / per;
    blk = ((fs->incompat & 0x10) && mbg >= fs->first_meta_bg)
        ? fs->first_data + (uint64_t)mbg * per * fs->bpg + has_super(fs, (uint64_t)mbg * per)
        : fs->first_data + 1 + mbg;
    if (!(p = meta(fs, blk))) return -1;
    p += (group % per) * fs->desc_size;
    table = le32(p + 8);
    if (fs->desc_size >= 64) table |= (uint64_t)le32(p + 0x28) << 32;
    off = ((in->ino - 1) % fs->ipg) * fs->inode_size;
    if (!(p = meta(fs, table + off / fs->bs))) return -1;
    if (!(raw = malloc(fs->inode_size))) return -1;
    memcpy(raw, p + off % fs->bs, fs->inode_size);

    extra = fs->inode_size > 128 ? le16(raw + 0x80) : 0;
    start = 128 + extra + 4;
    if (extra && start <= fs->inode_size && le32(raw + start - 4) == 0xEA020000u) {
        for (e = start; e + 16 <= fs->inode_size && le32(raw + e); e += (16 + raw[e] + 3) & ~3u) {
            if (raw[e + 1] == 7 && raw[e] == 4 && e + 20 <= fs->inode_size && !memcmp(raw + e + 16, "data", 4)) {
                voff = start + le16(raw + e + 2);
                vlen = le32(raw + e + 8);
                if (vlen > fs->inode_size || voff > fs->inode_size || vlen > fs->inode_size - voff) vlen = 0;
                break;
            }
        }
    }
    if (!(buf = malloc(60 + vlen))) { free(raw); return -1; }
    memcpy(buf, in->block, 60);
    memcpy(buf + 60, raw + voff, vlen);
    free(raw);
    *data = buf; *len = 60 + vlen;
    return 0;
}

int ext_pread(ext_fs *fs, const ext_inode *in, uint64_t off, void *buf, uint32_t len)
{
    uint8_t *dst = buf;
    if (off > in->size || len > in->size - off) return -1;
    if (in->flags & EXT_FL_ENCRYPT) return -1;
    if (in->flags & EXT_FL_INLINE) {
        uint8_t *d; uint32_t n;
        if (inline_data(fs, in, &d, &n)) return -1;
        if (off + len > n) { free(d); return -1; }
        memcpy(dst, d + off, len);
        free(d);
        return 0;
    }
    while (len) {
        uint64_t pb, run, lb = off / fs->bs, avail;
        uint32_t skip = (uint32_t)(off % fs->bs), take;
        int ext = (in->flags & EXT_FL_EXTENTS) != 0;
        if (ext ? map_extent(fs, in, lb, &pb, &run) : map_indirect(fs, in, lb, &pb, &run)) return -1;
        if (!ext) {   /* merge neighbouring blocks into one large read */
            uint64_t p2, r2;
            while (run * fs->bs < (uint64_t)skip + len) {
                if (map_indirect(fs, in, lb + run, &p2, &r2)) break;
                if (pb ? p2 != pb + run : p2 != 0) break;
                run++;
            }
        }
        if (!run || run > UINT64_MAX / fs->bs) return -1;
        avail = run * fs->bs;
        if (avail < skip) return -1;
        avail -= skip;
        take = avail < len ? (uint32_t)avail : len;
        if (!pb) memset(dst, 0, take);
        else {
            if (pb >= fs->blocks || (skip + (uint64_t)take + fs->bs - 1) / fs->bs > fs->blocks - pb) return -1;
            if (pb > (UINT64_MAX - skip) / fs->bs) return -1;
            if (fs->read(fs->ctx, pb * fs->bs + skip, dst, take)) return -1;
        }
        dst += take; off += take; len -= take;
    }
    return 0;
}

static int walk(const uint8_t *p, uint32_t len, int filetype, ext_dir_cb cb, void *arg)
{
    uint32_t o = 0;
    while (o + 8 <= len) {
        uint32_t ino = le32(p + o), rec = le16(p + o + 4);
        uint32_t nl = filetype ? p[o + 6] : le16(p + o + 6);
        const char *name = (const char *)p + o + 8;
        if (len == 65536 && (rec == 65535 || rec == 0)) rec = 65536;
        if (rec < 8 || (rec & 3) || rec > len - o) return -1;
        if (ino && nl && nl <= 255 && nl + 8 <= rec
            && !(nl <= 2 && name[0] == '.' && (nl == 1 || name[1] == '.'))
            && cb(arg, name, (int)nl, ino)) return 1;
        o += rec;
    }
    return 0;
}

int ext_list(ext_fs *fs, const ext_inode *dir, ext_dir_cb cb, void *arg)
{
    int ft = (fs->incompat & 2) != 0, r = 0;
    uint8_t *buf;
    uint64_t off;

    if (!EXT_ISDIR(dir->mode) || (dir->flags & EXT_FL_ENCRYPT)) return -1;
    if (dir->flags & EXT_FL_INLINE) {
        uint32_t n;
        if (inline_data(fs, dir, &buf, &n)) return -1;
        r = walk(buf + 4, 56, ft, cb, arg);           /* first 4 bytes: parent inode */
        if (!r && n > 60) r = walk(buf + 60, n - 60, ft, cb, arg);
        free(buf);
        return r < 0 ? -1 : 0;
    }
    if (dir->size > (64u << 20) || !(buf = malloc(fs->bs))) return -1;
    for (off = 0; off + fs->bs <= dir->size && !r; off += fs->bs) {
        if (ext_pread(fs, dir, off, buf, fs->bs)) r = -1;
        else r = walk(buf, fs->bs, ft, cb, arg);
    }
    free(buf);
    return r < 0 ? -1 : 0;
}

struct find { const char *name; int len; uint32_t ino; };
static int find_cb(void *arg, const char *name, int len, uint32_t ino)
{
    struct find *f = arg;
    if (len != f->len || memcmp(name, f->name, (size_t)len)) return 0;
    f->ino = ino;
    return 1;
}

int ext_lookup(ext_fs *fs, const ext_inode *dir, const char *name, int len, uint32_t *ino)
{
    struct find f = { name, len, 0 };
    if (ext_list(fs, dir, find_cb, &f) || !f.ino) return -1;
    *ino = f.ino;
    return 0;
}

static int resolve(ext_fs *fs, ext_chain *c, ext_inode *in, int *budget)
{
    char path[4096];
    const char *s = path;
    ext_inode cur, next;
    uint64_t n = in->size;

    if (--*budget < 0 || n == 0 || n >= sizeof path || c->n < 1) return -1;
    if (n < 60 && !(in->flags & (EXT_FL_EXTENTS | EXT_FL_INLINE))) memcpy(path, in->block, (size_t)n);
    else if (ext_pread(fs, in, 0, path, (uint32_t)n)) return -1;
    path[n] = 0;
    if (*s == '/') c->n = 1;
    if (ext_get_inode(fs, c->ino[c->n - 1], &cur)) return -1;

    while (*s) {
        const char *e;
        uint32_t ino;
        int len;
        while (*s == '/') s++;
        for (e = s; *e && *e != '/'; e++) ;
        len = (int)(e - s);
        if (!len) break;
        if (!EXT_ISDIR(cur.mode)) return -1;
        if (len == 1 && s[0] == '.') { s = e; continue; }
        if (len == 2 && s[0] == '.' && s[1] == '.') {
            if (c->n > 1) c->n--;
            if (ext_get_inode(fs, c->ino[c->n - 1], &cur)) return -1;
            s = e; continue;
        }
        if (ext_lookup(fs, &cur, s, len, &ino) || ext_get_inode(fs, ino, &next)) return -1;
        if (EXT_ISLNK(next.mode)) {
            if (resolve(fs, c, &next, budget)) return -1;
        }
        if (EXT_ISDIR(next.mode)) {
            if (c->n >= EXT_MAX_DEPTH) return -1;
            c->ino[c->n++] = next.ino;
        }
        cur = next;
        s = e;
    }
    /* leave only the parents of the target on the chain */
    if (EXT_ISDIR(cur.mode) && c->n > 0 && c->ino[c->n - 1] == cur.ino) c->n--;
    *in = cur;
    return 0;
}

int ext_follow(ext_fs *fs, ext_chain *chain, ext_inode *in)
{
    ext_chain c = *chain;
    int budget = 16, i;
    ext_inode t = *in;
    if (resolve(fs, &c, &t, &budget)) return -1;
    if (EXT_ISDIR(t.mode)) {   /* a link back to one of our own parents would recurse forever */
        if (t.ino == EXT_ROOT_INO) return -1;
        for (i = 0; i < chain->n; i++) if (chain->ino[i] == t.ino) return -1;
    }
    *chain = c;
    *in = t;
    return 0;
}

/* ---- partition tables ---- */

static void probe_at(ext_read_fn rd, void *ctx, uint64_t off, uint64_t len, int part,
                     ext_vol *out, int max, int *n)
{
    uint8_t b[4096];
    if (*n >= max || rd(ctx, off, b, sizeof b)) return;
    if (!memcmp(b + 3, "NTFS    ", 8) || !memcmp(b + 3, "EXFAT   ", 8)) return;  /* stale superblock */
    if (!ext_probe(b + 1024)) return;
    if (!len) {   /* no partition table: size comes from the superblock */
        uint64_t blocks = le32(b + 1028);
        if (le32(b + 1024 + 0x60) & 0x80) blocks |= (uint64_t)le32(b + 1024 + 0x150) << 32;
        len = blocks * (1024u << le32(b + 1024 + 0x18));
    }
    out[*n].off = off; out[*n].len = len; out[*n].part = part;
    memcpy(out[*n].label, b + 1024 + 0x78, 16);
    out[*n].label[16] = 0;
    (*n)++;
}

int ext_scan(ext_read_fn rd, void *ctx, uint32_t ss, ext_vol *out, int max)
{
    uint8_t s[4096], e[4096];
    int n = 0, i, part, used = 0;

    if (ss < 512 || ss > 4096 || rd(ctx, 0, s, 4096)) return 0;
    if (le16(s + 510) == 0xAA55)
        for (i = 0; i < 4; i++) used |= s[446 + 16 * i + 4];
    if (!used) { probe_at(rd, ctx, 0, 0, 0, out, max, &n); return n; }

    if (s[446 + 4] == 0xEE) {                       /* GPT */
        uint64_t table;
        uint32_t count, size, k;
        if (rd(ctx, ss, e, ss) || memcmp(e, "EFI PART", 8)) return 0;
        table = le64(e + 72); count = le32(e + 80); size = le32(e + 84);
        if (size < 128 || size > ss || (size & (size - 1)) || count > 1024) return 0;
        for (k = 0; k < count; k++) {
            const uint8_t *p;
            uint64_t first, last;
            if (k % (ss / size) == 0 && rd(ctx, (table + k / (ss / size)) * ss, e, ss)) break;
            p = e + (k % (ss / size)) * size;
            if (!le64(p) && !le64(p + 8)) continue;
            first = le64(p + 32); last = le64(p + 40);
            if (last >= first) probe_at(rd, ctx, first * ss, (last - first + 1) * ss, (int)k + 1, out, max, &n);
        }
        return n;
    }

    for (i = 0, part = 5; i < 4; i++) {             /* MBR */
        const uint8_t *p = s + 446 + 16 * i;
        uint32_t type = p[4], start = le32(p + 8), count = le32(p + 12);
        if (!type || !count) continue;
        if (type == 0x05 || type == 0x0F || type == 0x85) {
            uint64_t ebr = start;
            int hops;
            for (hops = 0; hops < 128; hops++) {
                uint32_t rel;
                if (rd(ctx, ebr * ss, e, ss) || le16(e + 510) != 0xAA55) break;
                if (e[446 + 4] && le32(e + 446 + 12))
                    probe_at(rd, ctx, (ebr + le32(e + 446 + 8)) * ss, (uint64_t)le32(e + 446 + 12) * ss,
                             part++, out, max, &n);
                rel = le32(e + 462 + 8);
                if (!e[462 + 4] || !rel) break;
                ebr = (uint64_t)start + rel;
            }
        } else
            probe_at(rd, ctx, (uint64_t)start * ss, (uint64_t)count * ss, i + 1, out, max, &n);
    }
    return n;
}
