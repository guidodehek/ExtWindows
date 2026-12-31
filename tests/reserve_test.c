/* A grown file has its space promised to it, since the data may arrive later. */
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

static uint64_t avail(efs *v) { uint64_t t, a; efs_space(v, &t, &a); return a; }

int main(int argc, char **argv)
{
    static efs v; static char buf[1 << 20];
    efs_dev dev = {0}; efs_node a, b;
    u16 na[] = {'\\', 'a'}, nb[] = {'\\', 'b'};
    uint64_t start, big, off;
    if (argc != 2 || (fd = open(argv[1], O_RDWR)) < 0) return 2;
    dev.read = rd; dev.write = wr; dev.flush = fl;
    CHECK(!efs_format(&dev, lseek(fd, 0, SEEK_END), 4, "r") && !efs_open(&v, &dev, 1));
    CHECK(!efs_create(&v, na, 2, 0, &a) && !efs_create(&v, nb, 2, 0, &b));
    start = avail(&v);
    big = start * 3 / 4 >> 20 << 20;

    CHECK(!efs_truncate(&v, a.ino, big));
    CHECK(avail(&v) <= start - big);                              /* shown as taken at once */
    CHECK(efs_truncate(&v, b.ino, big) == EFS_NOSPACE);           /* cannot be promised twice */
    CHECK(efs_write(&v, b.ino, 0, buf, 1) == EFS_OK);             /* small writes still fit */
    memset(buf, 'x', sizeof buf);
    for (off = 0; off < big; off += sizeof buf)                   /* the promise is kept */
        CHECK(!efs_write(&v, a.ino, off, buf, sizeof buf));
    CHECK(v.reserved == 0);
    CHECK(!efs_truncate(&v, a.ino, 0) && avail(&v) > start - (1 << 20));

    CHECK(!efs_truncate(&v, a.ino, big) && avail(&v) <= start - big);
    efs_release(&v, a.ino);                                       /* closed without writing */
    CHECK(v.reserved == 0 && avail(&v) > start - (1 << 20));
    CHECK(!efs_truncate(&v, a.ino, 0) && !efs_truncate(&v, a.ino, big));
    CHECK(!efs_truncate(&v, a.ino, big / 2) && v.reserved <= big / 2 / 4096 + 1);
    CHECK(!efs_remove(&v, na, 2) && v.reserved == 0);             /* deletion gives it back */
    efs_close(&v);
    return 0;
}
