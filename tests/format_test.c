/* Formats over random data, then fills the volume far enough to use inode tables that
   formatting did not zero. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../src/efs.h"

static int fd;
static int rd(efs_dev *d, uint64_t o, void *b, uint32_t n) { (void)d; return pread(fd, b, n, o) == (ssize_t)n ? 0 : -1; }
static int wr(efs_dev *d, uint64_t o, const void *b, uint32_t n) { (void)d; return pwrite(fd, b, n, o) == (ssize_t)n ? 0 : -1; }
static int fl(efs_dev *d) { (void)d; return 0; }
#define CHECK(x) do { if (!(x)) { printf("check failed at line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static size_t wide(u16 *out, const char *s) { size_t n = 0; while (s[n]) { out[n] = (unsigned char)s[n]; n++; } return n; }

int main(int argc, char **argv)
{
    static efs v;
    efs_dev dev = {0}; efs_node n; efs_stat st;
    u16 name[64];
    char s[64];
    int i, d, type;
    if (argc != 3 || (fd = open(argv[1], O_RDWR)) < 0) return 2;
    type = atoi(argv[2]);
    dev.read = rd; dev.write = wr; dev.flush = fl;
    CHECK(!efs_format(&dev, lseek(fd, 0, SEEK_END), type, "g"));
    CHECK(!efs_open(&v, &dev, 1));
    for (d = 0; d < 3; d++) {
        snprintf(s, sizeof s, "\\d%d", d);
        CHECK(!efs_create(&v, name, wide(name, s), 1, &n));
        for (i = 0; i < 6000; i++) {
            snprintf(s, sizeof s, "\\d%d\\f%d", d, i);
            CHECK(!efs_create(&v, name, wide(name, s), 0, &n));
            if (i % 100 == 0) CHECK(!efs_write(&v, n.ino, 0, s, sizeof s));
        }
    }
    for (i = 0; i < 6000; i += 3) {
        snprintf(s, sizeof s, "\\d0\\f%d", i);
        CHECK(!efs_remove(&v, name, wide(name, s)));
    }
    CHECK(!efs_lookup(&v, name, wide(name, "\\d2\\f5999"), &n) && !efs_getattr(&v, n.ino, &st) && !st.size);
    CHECK(n.ino > 8192);        /* beyond the one zeroed table */
    efs_close(&v);
    return 0;
}
