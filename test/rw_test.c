/* Exercises efs on an image file.
   format IMG TYPE | stress IMG SEED OPS MIRRORDIR | read IMG (walk and read everything) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <dirent.h>
#include "../src/efs.h"
static int fd; static uint64_t dsize;
static int rd(efs_dev *d, uint64_t o, void *b, uint32_t n) { (void)d; return o + n > dsize || pread(fd, b, n, o) != (ssize_t)n; }
static int wr(efs_dev *d, uint64_t o, const void *b, uint32_t n) { (void)d; return o + n > dsize || pwrite(fd, b, n, o) != (ssize_t)n; }
static size_t w(const char *s, u16 *out) { size_t i; for (i = 0; s[i]; i++) out[i] = s[i] == '/' ? '\\' : (unsigned char)s[i]; return i; }

#define MAXP 4000
static char *paths[MAXP]; static int isd[MAXP]; static int np;
static int under(const char *p, const char *dir) { size_t n = strlen(dir); return !strncmp(p, dir, n) && p[n] == '/'; }
static int empty(int k) { int i; for (i = 0; i < np; i++) if (under(paths[i], paths[k])) return 0; return 1; }
static void del(int k) { free(paths[k]); paths[k] = paths[--np]; isd[k] = isd[np]; }
static const char *pick_dir(void) { int i, t; for (t = 0; t < 20; t++) { if (!np) break; i = rand() % np; if (isd[i] && strlen(paths[i]) < 200) return paths[i]; } return ""; }

#define CHECK(x, ...) do { if (!(x)) { printf("FAIL op %d: ", op); printf(__VA_ARGS__); printf("\n"); return 1; } } while (0)

static int stress(efs *v, int ops, const char *mirror)
{
    static unsigned char data[300000];
    int op;
    for (op = 0; op < ops; op++) {
        char p[600], h[1200], q[600], h2[1200]; u16 wp[600], wq[600]; efs_node n;
        int c = rand() % 100, k = np ? rand() % np : -1, rc, i;
        if (c < 30 && np < MAXP) {                       /* create */
            int dir = rand() % 4 == 0;
            snprintf(p, sizeof p, "%s/%s%d_%.*s", pick_dir(), dir ? "d" : "f", rand() % 100000, rand() % 3 ? 3 : rand() % 180,
                     "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
            snprintf(h, sizeof h, "%s%s", mirror, p);
            rc = efs_create(v, wp, w(p, wp), dir, NULL);
            if (rc == EFS_NOSPACE || rc == EFS_EXIST) continue;
            CHECK(rc == EFS_OK, "create %s -> %d", p, rc);
            if (dir) CHECK(!mkdir(h, 0755), "host mkdir"); else close(open(h, O_CREAT | O_WRONLY, 0644));
            paths[np] = strdup(p); isd[np++] = dir;
        } else if (k < 0) continue;
        else if (c < 55 && !isd[k]) {                    /* write at random offset */
            uint64_t off = rand() % 3 ? rand() % 5000 : rand() % 2000000; uint32_t len = rand() % (rand() % 5 ? 9000 : sizeof data);
            int f;
            for (i = 0; i < (int)len; i++) data[i] = (unsigned char)(rand() >> 3);
            CHECK(!efs_lookup(v, wp, w(paths[k], wp), &n), "lookup %s", paths[k]);
            rc = efs_write(v, n.ino, off, data, len);
            if (rc == EFS_NOSPACE) { efs_stat st; snprintf(h, sizeof h, "%s%s", mirror, paths[k]); CHECK(!efs_getattr(v, n.ino, &st), "stat"); CHECK(!efs_truncate(v, n.ino, 0), "trunc"); CHECK(!truncate(h, 0), "host"); continue; }
            CHECK(rc == EFS_OK, "write %s %llu %u -> %d", paths[k], (unsigned long long)off, len, rc);
            snprintf(h, sizeof h, "%s%s", mirror, paths[k]);
            f = open(h, O_WRONLY); CHECK(!len || pwrite(f, data, len, off) == (ssize_t)len, "host write"); close(f);
        } else if (c < 65 && !isd[k]) {                  /* truncate or extend */
            uint64_t size = rand() % 3 ? rand() % 10000 : rand() % 1000000;
            CHECK(!efs_lookup(v, wp, w(paths[k], wp), &n), "lookup %s", paths[k]);
            rc = efs_truncate(v, n.ino, size);
            CHECK(rc == EFS_OK, "truncate -> %d", rc);
            snprintf(h, sizeof h, "%s%s", mirror, paths[k]); CHECK(!truncate(h, size), "host");
        } else if (c < 82) {                             /* remove */
            int e = !isd[k] || empty(k);
            rc = efs_remove(v, wp, w(paths[k], wp));
            CHECK(rc == (e ? EFS_OK : EFS_NOTEMPTY), "remove %s -> %d", paths[k], rc);
            if (!e) continue;
            snprintf(h, sizeof h, "%s%s", mirror, paths[k]); CHECK(!(isd[k] ? rmdir(h) : unlink(h)), "host remove");
            del(k);
        } else {                                         /* rename or move, sometimes replacing */
            int other = rand() % np, replace = !isd[k] && !isd[other] && other != k && rand() % 2;
            if (replace) snprintf(q, sizeof q, "%s", paths[other]);
            else snprintf(q, sizeof q, "%s/r%d", pick_dir(), rand() % 100000);
            rc = efs_rename(v, wp, w(paths[k], wp), wq, w(q, wq), replace);
            if (rc == EFS_NOSPACE || rc == EFS_EXIST) continue;
            if (isd[k] && under(q, paths[k])) { CHECK(rc == EFS_DENIED, "move into self -> %d", rc); continue; }
            CHECK(rc == EFS_OK, "rename %s %s -> %d", paths[k], q, rc);
            snprintf(h, sizeof h, "%s%s", mirror, paths[k]); snprintf(h2, sizeof h2, "%s%s", mirror, q);
            CHECK(!rename(h, h2), "host rename");
            if (replace) { free(paths[other]); paths[other] = strdup(q); del(k); }
            else {
                char *old = strdup(paths[k]); size_t ol = strlen(old);
                for (i = 0; i < np; i++) if (i != k && under(paths[i], old)) {
                    char t[900]; snprintf(t, sizeof t, "%s%s", q, paths[i] + ol); free(paths[i]); paths[i] = strdup(t);
                }
                free(paths[k]); paths[k] = strdup(q); free(old);
            }
        }
        if (op % 97 == 0) CHECK(!efs_sync(v), "sync");
    }
    return 0;
}

static void extract(efs *v, const efs_node *dir, const char *out, int depth)
{
    static unsigned char buf[1 << 16]; size_t i = 0;
    mkdir(out, 0755);
    for (;;) {
        const efs_dir *d = efs_readdir(v, dir->ino); efs_node c; efs_stat st; char h[4096]; int len;
        if (!d || i >= d->n) return;
        len = snprintf(h, sizeof h, "%s/%s", out, d->e[i].raw);
        if (efs_child(v, dir, &d->e[i++], &c) || efs_getattr(v, c.ino, &st) || len >= (int)sizeof h) continue;
        if (LINUX_S_ISDIR(st.mode)) { if (depth < 40) extract(v, &c, h, depth + 1); }
        else if (LINUX_S_ISREG(st.mode) && st.size < (16u << 20)) {
            FILE *f = fopen(h, "wb"); uint64_t o = 0; uint32_t got;
            while (f && o < st.size && !efs_read(v, c.ino, o, buf, sizeof buf, &got) && got) { fwrite(buf, 1, got, f); o += got; }
            if (f) fclose(f);
        }
    }
}

int main(int argc, char **argv)
{
    static efs v; efs_dev dev = { rd, wr, NULL, NULL, 0 }; struct stat s; efs_node root; int rc;
    if (argc < 3 || (fd = open(argv[2], O_RDWR)) < 0 || fstat(fd, &s)) return 2;
    dsize = s.st_size;
    if (!strcmp(argv[1], "format")) { rc = efs_format(&dev, dsize, atoi(argv[3]), "testvol"); printf("format %d\n", rc); return rc; }
    if (efs_open(&v, &dev, strcmp(argv[1], "read") != 0)) { printf("open failed\n"); return 1; }
    if (!strcmp(argv[1], "stress")) {
        if (!v.writable) { printf("read-only: %s\n", v.why_ro); return 3; }
        srand(atoi(argv[3]));
        rc = stress(&v, atoi(argv[4]), argv[5]);
        efs_close(&v);
        if (!rc) {      /* reopen and extract for comparison with the mirror */
            char out[1200];
            if (efs_open(&v, &dev, 0)) return 1;
            efs_lookup(&v, (u16[]){ '\\' }, 1, &root);
            snprintf(out, sizeof out, "%s.out", argv[5]);
            extract(&v, &root, out, 0);
            efs_close(&v);
        }
        printf("entries=%d rc=%d\n", np, rc);
        return rc;
    }
    efs_lookup(&v, (u16[]){ '\\' }, 1, &root);
    extract(&v, &root, argc > 3 ? argv[3] : "/tmp/efs-read", 0);
    efs_close(&v);
    return 0;
}
