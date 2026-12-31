/* crash_test run IMG SEED CRASH_AT  - change the volume, cut the power at disk write CRASH_AT.
                                       Prints the two tree hashes allowed after recovery.
   crash_test hash IMG               - tree hash of a volume (read-only)
   crash_test recover IMG            - open for writing (our replay) and close */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "../src/efs.h"
#include "../src/jnl.h"

static int fd; static uint64_t dsize;
static struct { uint64_t off; uint32_t len; unsigned char *d; } *q; static size_t nq, cq;
static long writes, crash_at = -1; static int dead;

static void apply(size_t i) { if (pwrite(fd, q[i].d, q[i].len, q[i].off) != (ssize_t)q[i].len) exit(9); }
static void drain(void) { size_t i; for (i = 0; i < nq; i++) { if (q[i].d) apply(i); free(q[i].d); } nq = 0; }
static int rd(efs_dev *d, uint64_t o, void *b, uint32_t n)
{
    size_t i; (void)d;
    if (o + n > dsize || pread(fd, b, n, o) != (ssize_t)n) return 1;
    for (i = 0; i < nq; i++) {          /* the drive cache is visible to reads */
        uint64_t lo = q[i].off > o ? q[i].off : o, hi = q[i].off + q[i].len < o + n ? q[i].off + q[i].len : o + n;
        if (lo < hi) memcpy((char *)b + (lo - o), q[i].d + (lo - q[i].off), hi - lo);
    }
    return 0;
}
static int wr(efs_dev *d, uint64_t o, const void *b, uint32_t n)
{
    (void)d;
    if (dead) return 0;
    if (o + n > dsize) return 1;
    if (nq == cq) { cq = cq ? cq * 2 : 1024; q = realloc(q, cq * sizeof *q); }
    q[nq].off = o; q[nq].len = n; q[nq].d = malloc(n); memcpy(q[nq].d, b, n); nq++;
    if (++writes == crash_at) {         /* power cut: any sectors of the cache may have landed */
        size_t i; int keep = rand() % 5;
        for (i = 0; i < nq; i++) {      /* large writes can be torn between 4 KiB physical sectors */
            uint32_t at, n;
            for (at = 0; at < q[i].len; at += n) {
                n = 4096 - (uint32_t)((q[i].off + at) % 4096);
                if (n > q[i].len - at) n = q[i].len - at;
                if ((keep == 4 || rand() % 4 < keep) && pwrite(fd, q[i].d + at, n, q[i].off + at) != (ssize_t)n) exit(9);
            }
        }
        nq = 0; dead = 1;
    }
    return 0;
}
static int fl(efs_dev *d) { (void)d; if (!dead) drain(); return 0; }

static uint64_t h(uint64_t x, const void *p, size_t n) { const unsigned char *s = p; while (n--) x = (x ^ *s++) * 0x100000001b3ULL; return x; }
static uint64_t tree(efs *v, const efs_node *dir, int depth)
{
    uint64_t x = 0xcbf29ce484222325ULL; size_t i = 0;
    static unsigned char buf[1 << 16];
    for (;;) {
        const efs_dir *d = efs_readdir(v, dir->ino); efs_node c; efs_stat st; uint32_t got; uint64_t o = 0;
        if (!d) return x ^ 1;
        if (i >= d->n) return x;
        x = h(x, d->e[i].raw, d->e[i].raw_len + 1);
        if (efs_child(v, dir, &d->e[i++], &c) || efs_getattr(v, c.ino, &st)) { x ^= 2; continue; }
        if (LINUX_S_ISDIR(st.mode)) { if (depth < 30) { uint64_t s = tree(v, &c, depth + 1); x = h(x, &s, sizeof s); } }
        else {
            x = h(x, &st.size, sizeof st.size);
            while (o < st.size && !efs_read(v, c.ino, o, buf, sizeof buf, &got) && got) { x = h(x, buf, got); o += got; }
        }
    }
}
static uint64_t root_hash(efs *v) { efs_node r; u16 s = '\\'; efs_lookup(v, &s, 1, &r); return tree(v, &r, 0); }

static uint64_t done, pending_hash; static int commits;
static size_t biggest;
static void hook(efs *v) { if (jnl_pending(v->jnl) > biggest) biggest = jnl_pending(v->jnl); if (dead) return; done = pending_hash; pending_hash = root_hash(v); commits++; }

static size_t w(const char *s, u16 *out) { size_t i; for (i = 0; s[i]; i++) out[i] = s[i] == '/' ? '\\' : (unsigned char)s[i]; return i; }

int main(int argc, char **argv)
{
    static efs v; efs_dev dev = { rd, wr, fl, NULL, 0 }; struct stat s;
    if (argc < 3 || (fd = open(argv[2], O_RDWR)) < 0 || fstat(fd, &s)) return 2;
    dsize = s.st_size;
    if (!strcmp(argv[1], "hash")) {
        if (efs_open(&v, &dev, 0)) return 1;
        printf("%016llx\n", (unsigned long long)root_hash(&v)); return 0;
    }
    if (!strcmp(argv[1], "recover")) {
        if (efs_open(&v, &dev, 1) || !v.writable) { printf("not writable: %s\n", v.why_ro ? v.why_ro : "?"); return 1; }
        printf("replayed=%d\n", v.replayed); efs_close(&v); drain(); return 0;
    }
    {
        static char name[64][80]; static int isdir[64]; int op, i; static unsigned char data[200000];
        srand(atoi(argv[3])); crash_at = atol(argv[4]);
        if (efs_open(&v, &dev, 1) || !v.writable) { printf("not writable: %s\n", v.why_ro ? v.why_ro : "?"); return 1; }
        done = pending_hash = root_hash(&v);
        v.on_commit = hook;
        for (op = 0; op < 400 && !dead; op++) {
            u16 a[200], b[200]; efs_node n; char p[80]; int k = rand() % 64, c = rand() % 100;
            if (!name[k][0]) {
                const char *parent = ""; for (i = 0; i < 64; i++) if (isdir[i] && name[i][0] && rand() % 4 == 0) { parent = name[i]; break; }
                if (strlen(parent) > 40) parent = "";
                isdir[k] = rand() % 6 == 0;
                snprintf(name[k], 80, "%s/%c%d", parent, isdir[k] ? 'd' : 'f', op);
                if (efs_create(&v, a, w(name[k], a), isdir[k], NULL)) name[k][0] = 0;
            } else if (c < 45 && !isdir[k]) {
                uint32_t len = rand() % (rand() % 4 ? 6000 : sizeof data);
                for (i = 0; i < (int)len; i += 7) data[i] = (unsigned char)rand();
                if (rand() % 10 == 0) memcpy(data, "\xc0\x3b\x39\x98", 4);      /* the journal's own magic */
                if (!efs_lookup(&v, a, w(name[k], a), &n)) efs_write(&v, n.ino, rand() % 3 ? 0 : rand() % 100000, data, len);
            } else if (c < 55 && !isdir[k]) {
                if (!efs_lookup(&v, a, w(name[k], a), &n)) efs_truncate(&v, n.ino, rand() % 30000);
            } else if (c < 75) {
                if (!efs_remove(&v, a, w(name[k], a))) name[k][0] = 0;
            } else if (c < 85) {
                snprintf(p, 80, "/r%d", op);
                if (!efs_rename(&v, a, w(name[k], a), b, w(p, b), 0)) {
                    char old[80]; strcpy(old, name[k]); strcpy(name[k], p);
                    for (i = 0; i < 64; i++) if (i != k && !strncmp(name[i], old, strlen(old)) && name[i][strlen(old)] == '/') name[i][0] = 0;
                }
            }
            if (rand() % 6 == 0) efs_sync(&v);
        }
        if (!dead) efs_sync(&v);
        if (!dead) done = pending_hash;
        fprintf(stderr, "largest transaction: %zu blocks, volume %s\n", biggest, v.dev->write_failed ? "FAILED" : "ok");
        printf("%016llx %016llx %d %ld %d\n", (unsigned long long)done, (unsigned long long)pending_hash, dead, writes, commits);
        return 0;
    }
}
