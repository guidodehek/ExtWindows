/* Creates a file and a folder; run.sh then checks their permissions. */
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "../src/efs.h"
static int fd; static uint64_t dsize;
static int rd(efs_dev *d, uint64_t o, void *b, uint32_t n) { (void)d; return o + n > dsize || pread(fd, b, n, o) != (ssize_t)n; }
static int wr(efs_dev *d, uint64_t o, const void *b, uint32_t n) { (void)d; return o + n > dsize || pwrite(fd, b, n, o) != (ssize_t)n; }
static int make(efs *v, const char *p, int dir)
{
    u16 w[300]; efs_node n; size_t i, len = strlen(p);
    for (i = 0; i < len; i++) w[i] = p[i] == '/' ? '\\' : p[i];
    return efs_create(v, w, len, dir, &n);
}
int main(int argc, char **argv)
{
    static efs v; efs_dev dev = { rd, wr, NULL, NULL, 0 }; struct stat s; int rc;
    if (argc != 2 || (fd = open(argv[1], O_RDWR)) < 0 || fstat(fd, &s)) return 2;
    dsize = s.st_size;
    if (efs_open(&v, &dev, 1) || !v.writable) return 2;
    rc = make(&v, "/d/f", 0) || make(&v, "/d/sub", 1);
    efs_close(&v);
    return rc;
}
