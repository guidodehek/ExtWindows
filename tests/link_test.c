/* Which symlinks are followed. The image is made by run.sh. */
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "../src/efs.h"
static int fd; static uint64_t dsize; static int failed;
static int rd(efs_dev *d, uint64_t o, void *b, uint32_t n) { (void)d; return o + n > dsize || pread(fd, b, n, o) != (ssize_t)n; }
static void check(efs *v, const char *path, int followed)
{
    u16 w[300]; efs_node n; efs_stat st; size_t i, len = strlen(path);
    char buf[16] = {0}; uint32_t got = 0; int is_file;
    for (i = 0; i < len; i++) w[i] = path[i] == '/' ? '\\' : path[i];
    if (efs_lookup(v, w, len, &n) || efs_getattr(v, n.ino, &st)) { printf("lookup %s failed\n", path); failed = 1; return; }
    is_file = LINUX_S_ISREG(st.mode) && !efs_read(v, n.ino, 0, buf, 6, &got) && !memcmp(buf, "hello\n", 6);
    if (is_file != followed) { printf("%s: followed=%d, expected %d\n", path, is_file, followed); failed = 1; }
}
int main(int argc, char **argv)
{
    static efs v; efs_dev dev = { rd, NULL, NULL, NULL, 0 }; struct stat s;
    if (argc < 2 || (fd = open(argv[1], O_RDONLY)) < 0 || fstat(fd, &s)) return 2;
    dsize = s.st_size;
    if (efs_open(&v, &dev, 0)) return 2;
    if (argc > 2) {   /* "inline": reading past what the inode holds must fail, not overflow */
        u16 w[2] = { '\\', 'f' }; efs_node n; char buf[16]; uint32_t got = 0;
        if (efs_lookup(&v, w, 2, &n)) return 2;
        failed = efs_read(&v, n.ino, 1000, buf, sizeof buf, &got) != EFS_IO;
        efs_close(&v);
        return failed;
    }
    check(&v, "/rel", 1); check(&v, "/abs", 1); check(&v, "/chain", 1); check(&v, "/long", 1);
    check(&v, "/dir/up", 1); check(&v, "/loop", 0); check(&v, "/liar", 0);
    efs_close(&v);
    return failed;
}
