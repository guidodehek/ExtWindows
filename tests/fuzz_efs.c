/* Fuzzes what the parser worker runs on a disk: libext2fs, efs.c and jnl.c.
   An input is a seed image number followed by patches to that image, so that the
   fuzzer spends its time on damaged file systems rather than on random bytes.
   FUZZ_SEEDS names a directory with the images seed0, seed1, ... */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "efs.h"

#define MAX_SEEDS 8
static uint8_t *seed[MAX_SEEDS], *disk;
static size_t seed_size[MAX_SEEDS], disk_size;
static int nseeds;

static int rd(efs_dev *d, uint64_t o, void *b, uint32_t n)
{ (void)d; if (o > disk_size || n > disk_size - o) return -1; memcpy(b, disk + o, n); return 0; }
static int wr(efs_dev *d, uint64_t o, const void *b, uint32_t n)
{ (void)d; if (o > disk_size || n > disk_size - o) return -1; memcpy(disk + o, b, n); return 0; }

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    const char *dir = getenv("FUZZ_SEEDS");
    size_t max = 0;
    (void)argc; (void)argv;
    for (; dir && nseeds < MAX_SEEDS; nseeds++) {
        char path[1024];
        FILE *f;
        long n;
        snprintf(path, sizeof path, "%s/seed%d", dir, nseeds);
        if (!(f = fopen(path, "rb"))) break;
        fseek(f, 0, SEEK_END); n = ftell(f); rewind(f);
        seed[nseeds] = malloc((size_t)n);
        if (!seed[nseeds] || fread(seed[nseeds], 1, (size_t)n, f) != (size_t)n) abort();
        seed_size[nseeds] = (size_t)n;
        if ((size_t)n > max) max = (size_t)n;
        fclose(f);
    }
    if (!nseeds) { fprintf(stderr, "FUZZ_SEEDS holds no seed images\n"); exit(1); }
    disk = malloc(max);
    if (!disk) abort();
    return 0;
}

static size_t wide(const char *s, u16 *out)
{ size_t i; for (i = 0; s[i]; i++) out[i] = (unsigned char)s[i]; return i; }

static void walk(efs *v, const efs_node *dir, int depth, int *budget)
{
    const efs_dir *d = efs_readdir(v, dir->ino);
    static uint8_t buf[65536];
    efs_node child[24];
    size_t i, n = 0;
    if (!d) return;
    /* the listing is only valid until the next one, so take the children first */
    for (i = 0; i < d->n && n < 24; i++) if (!efs_child(v, dir, &d->e[i], &child[n])) n++;
    for (i = 0; i < n && *budget > 0; i++) {
        efs_stat st;
        uint32_t got = 0;
        (*budget)--;
        if (efs_getattr(v, child[i].ino, &st)) continue;
        (void)efs_locked(v, &child[i]);
        if (LINUX_S_ISDIR(st.mode)) { if (depth < 3) walk(v, &child[i], depth + 1, budget); }
        else {
            (void)efs_read(v, child[i].ino, 0, buf, sizeof buf, &got);
            if (st.size > sizeof buf) (void)efs_read(v, child[i].ino, st.size - 100, buf, 100, &got);
            if (i < 3) {
                (void)efs_write(v, child[i].ino, st.size / 2, buf, 5000);
                (void)efs_truncate(v, child[i].ino, i * 700);
            }
        }
    }
}

static void modify(efs *v)
{
    static uint8_t data[20000];
    u16 a[64], b[64];
    efs_node n;
    size_t al, bl;
    al = wide("\\fuzzdir", a); (void)efs_create(v, a, al, 1, &n);
    al = wide("\\fuzzdir\\f", a);
    if (!efs_create(v, a, al, 0, &n)) (void)efs_write(v, n.ino, 3000, data, sizeof data);
    bl = wide("\\g", b); (void)efs_rename(v, a, al, b, bl, 1);
    (void)efs_remove(v, b, bl);
    al = wide("\\dir\\a", a); (void)efs_remove(v, a, al);
    al = wide("\\dir", a); bl = wide("\\dir2", b); (void)efs_rename(v, a, al, b, bl, 0);
    al = wide("\\file", a); (void)efs_remove(v, a, al);
    al = wide("\\fuzzdir", a); (void)efs_remove(v, a, al);
    (void)efs_sync(v);
}

int LLVMFuzzerTestOneInput(const uint8_t *in, size_t size)
{
    efs_dev dev = { rd, wr, NULL, NULL, 0 };
    static efs v;
    efs_node root;
    size_t p = 1;
    int which, budget = 120;
    if (!size) return 0;
    which = in[0] % nseeds;
    disk_size = seed_size[which];
    memcpy(disk, seed[which], disk_size);
    while (p + 4 <= size) {       /* patch: offset (3 bytes), length, bytes */
        size_t off = (size_t)(in[p] | in[p + 1] << 8 | (size_t)in[p + 2] << 16) % disk_size;
        size_t n = in[p + 3];
        p += 4;
        if (n > size - p) n = size - p;
        if (n > disk_size - off) n = disk_size - off;
        memcpy(disk + off, in + p, n);
        p += n;
    }
    if (efs_open(&v, &dev, 1)) return 0;
    { u16 slash = 92; if (!efs_lookup(&v, &slash, 1, &root)) walk(&v, &root, 0, &budget); }
    modify(&v);
    efs_close(&v);
    return 0;
}
