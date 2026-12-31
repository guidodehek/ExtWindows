/* Physical block journal in JBD2 format. A crash leaves each change either fully applied
   or not at all. A block that was free at the last commit is referenced by nothing on disk,
   so it is written straight to its real place, once, before the commit (the idea behind
   Linux's data=ordered). Every other block written since the last commit, rewritten file
   data included, goes to the journal first and to its real place afterwards. One
   transaction is outstanding at a time and is written home before the next, so no revoke
   records are needed.
   SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "jnl.h"

#define MAGIC 0xC03B3998u
#define T_DESCRIPTOR 1
#define T_COMMIT 2
#define T_REVOKE 5
#define F_REVOKE 0x1u
#define F_64BIT 0x2u
#define F_ASYNC 0x4u
#define F_CSUM2 0x8u
#define F_CSUM3 0x10u
#define TAG_ESCAPE 1
#define TAG_SAME_UUID 2
#define TAG_LAST 8
#define MIN_SEEN 65536
#define MAX_PENDING 8192
#define BATCH (1u << 20)        /* most bytes written by one device request */
#define MAX_HELD (32u << 20)    /* most bytes held in memory between commits */

typedef struct { uint64_t block; uint8_t *data; int fresh; } pend;   /* fresh: free at the last commit */

struct jnl {
    efs_dev layer;              /* first member: the device callbacks cast back to jnl */
    efs_dev *disk;
    uint32_t bs, first, last, seq, start, incompat, seed;
    uint64_t blocks;            /* size of the file system */
    ext2_filsys fs;
    ext2fs_block_bitmap committed;      /* blocks in use as of the last commit; NULL: journal all */
    uint64_t *map;              /* journal block number -> file system block */
    uint8_t *sb;                /* journal superblock, one block */
    pend *p; size_t n, cap, logged;       /* logged: how many of the n need the journal */
    uint32_t *index; size_t index_size;                 /* hash: block -> position + 1 */
    struct { uint64_t block, hash; } *seen; size_t nseen;   /* what is on disk, to skip no-op writes */
};

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t crc(uint32_t c, const void *p, size_t n) { return ext2fs_crc32c_le(c, p, n); }
static int csum(const jnl *j) { return (j->incompat & (F_CSUM2 | F_CSUM3)) != 0; }

static uint64_t hash(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ULL, w;
    size_t i;
    for (i = 0; i + 8 <= n; i += 8) { memcpy(&w, p + i, 8); h = (h ^ w) * 0x100000001b3ULL; h ^= h >> 29; }
    return h;
}

static void remember(jnl *j, uint64_t block, const uint8_t *data)
{
    size_t s = (size_t)(block % j->nseen);
    j->seen[s].block = block + 1;
    j->seen[s].hash = hash(data, j->bs);
}

static int rd(jnl *j, uint64_t block, void *buf) { return j->disk->read(j->disk, block * j->bs, buf, j->bs); }
static int wr(jnl *j, uint64_t block, const void *buf) { return j->disk->write(j->disk, block * j->bs, buf, j->bs); }
static int barrier(jnl *j) { return j->disk->flush ? j->disk->flush(j->disk) : 0; }

/* ---- writing neighbouring blocks together ----
   One device request per block is very slow. Blocks queued here go out as one request per
   run of adjacent blocks; only the order between barriers matters for crash safety. */

typedef struct { jnl *j; uint8_t *buf; uint64_t at; size_t n, max; } batch;

static int batch_flush(batch *b)
{
    size_t n = b->n;
    b->n = 0;
    return n ? b->j->disk->write(b->j->disk, b->at * b->j->bs, b->buf, (uint32_t)(n * b->j->bs)) : 0;
}

/* NULL if the run before could not be written */
static uint8_t *batch_slot(batch *b, uint64_t block)
{
    if (b->n && (block != b->at + b->n || b->n == b->max) && batch_flush(b)) return NULL;
    if (!b->n) b->at = block;
    return b->buf + b->n++ * b->j->bs;
}

/* journalled blocks before fresh ones, each in disk order */
static int by_place(const void *a, const void *b)
{
    const pend *x = a, *y = b;
    if (x->fresh != y->fresh) return x->fresh - y->fresh;
    return x->block < y->block ? -1 : x->block > y->block;
}

/* ---- the transaction in memory ---- */

static size_t slot_of(const jnl *j, uint64_t block)
{
    size_t i = (size_t)((block * 0x9E3779B97F4A7C15ULL) >> 20) & (j->index_size - 1);
    while (j->index[i] && j->p[j->index[i] - 1].block != block) i = (i + 1) & (j->index_size - 1);
    return i;
}

static uint8_t *pending(const jnl *j, uint64_t block)
{
    size_t i;
    if (!j->n) return NULL;
    i = slot_of(j, block);
    return j->index[i] ? j->p[j->index[i] - 1].data : NULL;
}

static void reindex(jnl *j)
{
    size_t i;
    memset(j->index, 0, j->index_size * sizeof *j->index);
    for (i = 0; i < j->n; i++) j->index[slot_of(j, j->p[i].block)] = (uint32_t)i + 1;
}

static uint8_t *add(jnl *j, uint64_t block)
{
    uint8_t *d = pending(j, block);
    if (d) return d;
    if (j->n == j->cap) {
        size_t cap = j->cap ? j->cap * 2 : 256;
        void *p = realloc(j->p, cap * sizeof *j->p);
        if (!p) return NULL;
        j->p = p; j->cap = cap;
    }
    if ((j->n + 1) * 2 > j->index_size) {
        size_t size = j->index_size ? j->index_size * 2 : 1024;
        uint32_t *x = calloc(size, sizeof *x);
        if (!x) return NULL;
        free(j->index); j->index = x; j->index_size = size;
        reindex(j);
    }
    if (!(d = malloc(j->bs))) return NULL;
    j->p[j->n].block = block; j->p[j->n].data = d;
    j->p[j->n].fresh = j->committed && block >= j->fs->super->s_first_data_block
                       && !ext2fs_test_block_bitmap2(j->committed, block);
    j->index[slot_of(j, block)] = (uint32_t)j->n + 1;
    j->logged += !j->p[j->n].fresh;
    j->n++;
    return d;
}

static void clear(jnl *j)
{
    size_t i;
    for (i = 0; i < j->n; i++) free(j->p[i].data);
    j->n = j->logged = 0;
    if (j->index) memset(j->index, 0, j->index_size * sizeof *j->index);
}

/* Call only while the bitmaps in memory match the disk: nothing is waiting. */
void jnl_snapshot(jnl *j)
{
    if (j->committed) ext2fs_free_block_bitmap(j->committed);
    j->committed = NULL;
    if (j->fs->block_map && ext2fs_copy_bitmap(j->fs->block_map, &j->committed)) j->committed = NULL;
}

static int layer_read(efs_dev *d, uint64_t off, void *buf, uint32_t len)
{
    jnl *j = (jnl *)d;
    uint8_t *out = buf, *tmp = NULL;
    int rc = -1;
    while (len) {
        uint64_t b = off / j->bs;
        uint32_t skip = (uint32_t)(off % j->bs), take = j->bs - skip < len ? j->bs - skip : len;
        uint8_t *m = pending(j, b);
        if (m) memcpy(out, m + skip, take);
        else if (!skip && len >= j->bs) {       /* read a run of untouched blocks in one go */
            uint32_t k = 1;
            while ((uint64_t)(k + 1) * j->bs <= len && !pending(j, b + k)) k++;
            take = k * j->bs;
            if (j->disk->read(j->disk, off, out, take)) goto done;
            for (k = 0; k < take / j->bs && take <= 64 * j->bs; k++) remember(j, b + k, out + (size_t)k * j->bs);
        } else {
            if (!tmp && !(tmp = malloc(j->bs))) goto done;
            if (rd(j, b, tmp)) goto done;
            remember(j, b, tmp);
            memcpy(out, tmp + skip, take);
        }
        out += take; off += take; len -= take;
    }
    rc = 0;
done:
    free(tmp);
    return rc;
}

static int layer_write(efs_dev *d, uint64_t off, const void *buf, uint32_t len)
{
    jnl *j = (jnl *)d;
    const uint8_t *in = buf;
    while (len) {
        uint64_t b = off / j->bs;
        uint32_t skip = (uint32_t)(off % j->bs), take = j->bs - skip < len ? j->bs - skip : len;
        uint8_t *m = pending(j, b);
        if (b >= j->blocks) return -1;
        if (m) {
            memcpy(m + skip, in, take);
        } else {
            int fresh = j->committed && b >= j->fs->super->s_first_data_block
                        && !ext2fs_test_block_bitmap2(j->committed, b);
            /* Rewriting an unchanged block need not generate another device write. */
            if (take == j->bs && j->seen[b % j->nseen].block == b + 1
                && j->seen[b % j->nseen].hash == hash(in, j->bs)) goto next;

            if (fresh && !skip && take == j->bs) {
                /* Ordered-data rule: a block free at the last commit cannot be
                   referenced by on-disk metadata yet. Write new file data directly,
                   batching adjacent fresh blocks into one broker/device request. */
                uint32_t count = 1, k;
                while ((uint64_t)(count + 1) * j->bs <= len
                       && b + count < j->blocks
                       && !pending(j, b + count)
                       && b + count >= j->fs->super->s_first_data_block
                       && !ext2fs_test_block_bitmap2(j->committed, b + count)) count++;
                if (j->disk->write(j->disk, off, in, count * j->bs)) return -1;
                for (k = 0; k < count; k++)
                    remember(j, b + k, in + (size_t)k * j->bs);
                in += (size_t)count * j->bs;
                off += (uint64_t)count * j->bs;
                len -= count * j->bs;
                continue;
            }
            if (fresh) {
                /* A partial new block is also safe to write home immediately:
                   it is still unreachable until its allocation metadata commits. */
                uint8_t *tmp = (uint8_t *)malloc(j->bs);
                if (!tmp) return -1;
                if (rd(j, b, tmp)) { free(tmp); return -1; }
                memcpy(tmp + skip, in, take);
                if (wr(j, b, tmp)) { free(tmp); return -1; }
                remember(j, b, tmp);
                free(tmp);
            } else {
                if (!(m = add(j, b))) return -1;
                if (take != j->bs && rd(j, b, m)) return -1;
                memcpy(m + skip, in, take);
            }
        }
next:
        in += take; off += take; len -= take;
    }
    return 0;
}

static int layer_flush(efs_dev *d) { (void)d; return 0; }    /* durability comes from jnl_commit */

/* ---- journal superblock ---- */

static int write_sb(jnl *j, uint32_t start, uint32_t seq)
{
    put32(j->sb + 24, seq);
    put32(j->sb + 28, start);
    if (csum(j)) {
        put32(j->sb + 0xFC, 0);
        put32(j->sb + 0xFC, crc(~0u, j->sb, 1024));
    }
    if (wr(j, j->map[0], j->sb) || barrier(j)) return -1;
    j->start = start; j->seq = seq;
    return 0;
}

jnl *jnl_open(ext2_filsys fs, efs_dev *disk, const char **why)
{
    struct ext2_super_block *es = fs->super;
    struct ext2_inode in;
    jnl *j = calloc(1, sizeof *j);
    uint32_t type, maxlen, stored, i;

    if (!j) { *why = "is too large to journal in memory"; return NULL; }
    j->nseen = MIN_SEEN;
    while (j->nseen < (size_t)fs->group_desc_count * 8) j->nseen *= 2;
    if (!(j->seen = calloc(j->nseen, sizeof *j->seen))) { *why = "is too large to journal in memory"; free(j); return NULL; }
    j->fs = fs; j->disk = disk; j->bs = fs->blocksize; j->blocks = ext2fs_blocks_count(es);
    j->layer.read = layer_read; j->layer.write = layer_write; j->layer.flush = layer_flush;
    *why = "has an unusable or unsupported journal";
    if (!es->s_journal_inum || es->s_journal_dev || ext2fs_read_inode(fs, es->s_journal_inum, &in)) goto fail;
    if (!(j->sb = malloc(j->bs))) goto fail;
    {
        blk64_t phys;
        if (ext2fs_bmap2(fs, es->s_journal_inum, &in, NULL, 0, 0, NULL, &phys) || !phys || phys >= j->blocks) goto fail;
        if (rd(j, phys, j->sb)) goto fail;
    }
    type = be32(j->sb + 4);
    if (be32(j->sb) != MAGIC || (type != 3 && type != 4) || be32(j->sb + 12) != j->bs) goto fail;
    maxlen = be32(j->sb + 16); j->first = be32(j->sb + 20); j->seq = be32(j->sb + 24); j->start = be32(j->sb + 28);
    if (be32(j->sb + 32)) { *why = "has a journal that recorded an error"; goto fail; }
    if (type == 4) {
        j->incompat = be32(j->sb + 40);
        if (be32(j->sb + 36) || be32(j->sb + 44)) goto fail;       /* v1 checksums, unknown ro features */
        if (j->incompat & ~(F_REVOKE | F_64BIT | F_ASYNC | F_CSUM2 | F_CSUM3)) goto fail;   /* e.g. fast commit */
        if ((j->incompat & F_CSUM2) && (j->incompat & F_CSUM3)) goto fail;
        if (be32(j->sb + 64) > 1) goto fail;                        /* shared journal */
    }
    if (csum(j)) {
        if (j->sb[0x50] != 4 /* crc32c */) goto fail;
        stored = be32(j->sb + 0xFC);
        put32(j->sb + 0xFC, 0);
        if (crc(~0u, j->sb, 1024) != stored) goto fail;
        put32(j->sb + 0xFC, stored);
        j->seed = crc(~0u, j->sb + 48, 16);
    }
    if (j->blocks > 0xFFFFFFFFu && !(j->incompat & F_64BIT)) goto fail;
    if (maxlen < 256 || maxlen > EXT2_I_SIZE(&in) / j->bs || j->first < 1 || j->first >= maxlen - 128) goto fail;
    j->last = maxlen;
    if (!(j->map = malloc((size_t)maxlen * sizeof *j->map))) goto fail;
    for (i = 0; i < maxlen; i++) {
        blk64_t phys;
        if (ext2fs_bmap2(fs, es->s_journal_inum, &in, NULL, 0, i, NULL, &phys) || !phys || phys >= j->blocks) goto fail;
        j->map[i] = phys;
    }
    *why = NULL;
    return j;
fail:
    jnl_free(j);
    return NULL;
}

void jnl_free(jnl *j)
{
    if (!j) return;
    clear(j);
    if (j->committed) ext2fs_free_block_bitmap(j->committed);
    free(j->p); free(j->index); free(j->map); free(j->sb); free(j->seen); free(j);
}

void jnl_seed(jnl *j, uint64_t block)
{
    uint8_t *b = malloc(j->bs);
    if (b && block && block < j->blocks && !rd(j, block, b)) remember(j, block, b);
    free(b);
}

int jnl_dirty(const jnl *j) { return j->start != 0; }
efs_dev *jnl_device(jnl *j) { return &j->layer; }
size_t jnl_pending(const jnl *j) { return j->n; }
static size_t jnl_limit(const jnl *j) { size_t n = (j->last - j->first) / 4; return n > 2048 ? 2048 : n; }

/* Like Linux's large transactions: fresh blocks take no journal space, so many more of
   them can gather before a commit and its four cache flushes. */
int jnl_full(const jnl *j)
{
    size_t held = MAX_HELD / j->bs < MAX_PENDING ? MAX_HELD / j->bs : MAX_PENDING;
    return j->logged >= jnl_limit(j) || j->n >= held;
}
size_t jnl_chunk(const jnl *j) { size_t n = (j->last - j->first) / 8; return n > 256 ? 256 : n; }

/* ---- commit ---- */

static size_t tag_size(const jnl *j)
{
    if (j->incompat & F_CSUM3) return 16;
    return 8 + ((j->incompat & F_64BIT) ? 4 : 0) + ((j->incompat & F_CSUM2) ? 2 : 0);
}

static void header(uint8_t *b, uint32_t type, uint32_t seq) { put32(b, MAGIC); put32(b + 4, type); put32(b + 8, seq); }

int jnl_commit(jnl *j)
{
    static const uint8_t zero[4];
    uint8_t *desc = NULL, *slot;
    batch out = {j, NULL, 0, 0, BATCH / j->bs};
    size_t i = 0, m = 0, ts = tag_size(j), tail = csum(j) ? 4 : 0, per;
    uint32_t pos = j->first, seq = j->seq;
    uint8_t seqbe[4];
    int rc = -1;

    if (j->layer.write_failed) return -1;      /* a change is only partly held */
    if (!j->n) return 0;
    per = (j->bs - 12 - 16 - tail) / ts;
    /* m blocks go through the journal; the fresh ones after them do not */
    qsort(j->p, j->n, sizeof *j->p, by_place);
    reindex(j);
    while (m < j->n && !j->p[m].fresh) m++;
    /* too big for one transaction: nothing has been written, so simply refuse */
    if (j->n > MAX_PENDING * 4u || m + (m + per - 1) / per + 1 > j->last - j->first) return -1;
    if (!(desc = malloc(j->bs)) || !(out.buf = malloc(BATCH))) goto done;
    put32(seqbe, seq);
    if (j->start && write_sb(j, 0, seq)) goto done;

    /* fresh blocks go home now; the barrier below makes them durable before the log is live */
    for (i = m; i < j->n; i++) {
        if (!(slot = batch_slot(&out, j->p[i].block))) goto done;
        memcpy(slot, j->p[i].data, j->bs);
    }
    if (batch_flush(&out)) goto done;

    for (i = 0; i < m;) {
        size_t k, count = m - i < per ? m - i : per, at = 12;
        uint32_t desc_pos = pos++;
        memset(desc, 0, j->bs);
        header(desc, T_DESCRIPTOR, seq);
        for (k = 0; k < count; k++) {
            uint64_t block = j->p[i + k].block;
            const uint8_t *data = j->p[i + k].data;
            uint16_t flags = (k ? TAG_SAME_UUID : 0) | (k == count - 1 ? TAG_LAST : 0);
            uint8_t *t = desc + at;
            uint32_t c = 0;
            if (be32(data) == MAGIC) flags |= TAG_ESCAPE;    /* stored with those bytes zeroed */
            if (csum(j)) {
                c = crc(j->seed, seqbe, 4);
                c = flags & TAG_ESCAPE ? crc(crc(c, zero, 4), data + 4, j->bs - 4) : crc(c, data, j->bs);
            }
            put32(t, (uint32_t)block);
            if (j->incompat & F_CSUM3) {
                put32(t + 4, flags); put32(t + 8, (uint32_t)(block >> 32)); put32(t + 12, c);
            } else {
                t[4] = (uint8_t)(c >> 8); t[5] = (uint8_t)c; t[6] = 0; t[7] = (uint8_t)flags;
                if (j->incompat & F_64BIT) put32(t + 8, (uint32_t)(block >> 32));
            }
            at += ts;
            if (!k) { memcpy(desc + at, j->sb + 48, 16); at += 16; }
        }
        if (tail) put32(desc + j->bs - 4, crc(j->seed, desc, j->bs));
        if (!(slot = batch_slot(&out, j->map[desc_pos]))) goto done;
        memcpy(slot, desc, j->bs);
        for (k = 0; k < count; k++, i++) {
            const uint8_t *data = j->p[i].data;
            if (!(slot = batch_slot(&out, j->map[pos++]))) goto done;
            memcpy(slot, data, j->bs);
            if (be32(data) == MAGIC) memset(slot, 0, 4);
        }
    }
    if (batch_flush(&out)) goto done;

    memset(desc, 0, j->bs);
    header(desc, T_COMMIT, seq);
    { uint64_t now = (uint64_t)time(NULL); put32(desc + 48, (uint32_t)(now >> 32)); put32(desc + 52, (uint32_t)now); }
    if (csum(j)) put32(desc + 16, crc(j->seed, desc, j->bs));
    if (wr(j, j->map[pos], desc) || barrier(j)) goto done;      /* log durable ... */
    if (write_sb(j, j->first, seq)) goto done;                  /* ... before it is declared live */
    /* Home blocks in disk order, so that neighbours share a request. The one holding the
       file system superblock goes last and on its own: a superblock torn by a power cut
       cannot be opened to be replayed, so it is exposed as briefly as possible. */
    for (i = 0; i < m; i++) {
        if (j->p[i].block == 1024 / j->bs) continue;
        if (!(slot = batch_slot(&out, j->p[i].block))) goto done;
        memcpy(slot, j->p[i].data, j->bs);
    }
    if (batch_flush(&out)) goto done;
    if ((slot = pending(j, 1024 / j->bs)) && wr(j, 1024 / j->bs, slot)) goto done;   /* never fresh */
    if (barrier(j) || write_sb(j, 0, seq + 1)) goto done;       /* home before the log is reused */
    for (i = 0; i < j->n; i++) remember(j, j->p[i].block, j->p[i].data);
    clear(j);
    jnl_snapshot(j);
    rc = 0;
done:
    free(desc); free(out.buf);
    return rc;
}

/* ---- replay of our own single transaction ---- */

int jnl_replay(jnl *j)
{
    uint8_t *desc = malloc(j->bs), *data = malloc(j->bs), seqbe[4];
    size_t ts = tag_size(j), tail = csum(j) ? 4 : 0;
    uint32_t seq = j->seq, pos, c;
    int pass, rc = -1;

    if (!desc || !data) goto done;
    put32(seqbe, seq);
    if (j->start != j->first) goto done;
    /* pass 0 checks everything, pass 1 writes */
    for (pass = 0; pass < 2; pass++) {
        for (pos = j->start;;) {
            size_t at = 12;
            int last = 0;
            if (pos >= j->last || rd(j, j->map[pos++], desc)) goto done;
            if (be32(desc) != MAGIC || be32(desc + 8) != seq) goto done;
            if (be32(desc + 4) == T_COMMIT) {
                if (csum(j)) { c = be32(desc + 16); memset(desc + 16, 0, 4); if (crc(j->seed, desc, j->bs) != c) goto done; }
                break;
            }
            if (be32(desc + 4) != T_DESCRIPTOR) goto done;
            if (tail) { c = be32(desc + j->bs - 4); memset(desc + j->bs - 4, 0, 4); if (crc(j->seed, desc, j->bs) != c) goto done; }
            while (!last) {
                const uint8_t *t = desc + at;
                uint64_t block;
                uint32_t flags;
                if (at + ts > j->bs - tail || pos >= j->last) goto done;
                block = be32(t);
                if (j->incompat & F_CSUM3) { flags = be32(t + 4); block |= (uint64_t)be32(t + 8) << 32; }
                else { flags = t[7]; if (j->incompat & F_64BIT) block |= (uint64_t)be32(t + 8) << 32; }
                if (block >= j->blocks || rd(j, j->map[pos++], data)) goto done;
                if (csum(j)) {
                    c = crc(crc(j->seed, seqbe, 4), data, j->bs);
                    if (j->incompat & F_CSUM3 ? c != be32(t + 12) : (uint16_t)c != (t[4] << 8 | t[5])) goto done;
                }
                if (pass) {
                    if (flags & TAG_ESCAPE) put32(data, MAGIC);
                    if (wr(j, block, data)) goto done;
                }
                at += ts + ((flags & TAG_SAME_UUID) ? 0 : 16);
                last = (flags & TAG_LAST) != 0;
            }
        }
        if (pass && barrier(j)) goto done;
    }
    rc = write_sb(j, 0, seq + 1);
done:
    free(desc); free(data);
    return rc;
}
