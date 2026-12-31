/* Reads pieces of /data, /holes and /uninit at many offsets and compares them with the
   files the image was made from. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../src/efs.h"

static int fd;
static int rd(efs_dev *d, uint64_t o, void *b, uint32_t n) { (void)d; return pread(fd, b, n, o) == (ssize_t)n ? 0 : -1; }

int main(int argc, char **argv)
{
    static efs v; static char got[1 << 20], want[1 << 20], path[600];
    static const char *names[] = {"data", "holes", "uninit"};
    efs_dev dev = {0};
    int f, i;
    if (argc != 3 || (fd = open(argv[1], O_RDONLY)) < 0) return 2;
    dev.read = rd;
    if (efs_open(&v, &dev, 0)) return 3;
    srand(1);
    for (f = 0; f < 3; f++) {
        u16 name[16] = {'\\'};
        efs_node n; efs_stat st;
        size_t len = strlen(names[f]), k;
        int host;
        for (k = 0; k < len; k++) name[k + 1] = names[f][k];
        snprintf(path, sizeof path, "%s/%s", argv[2], names[f]);
        if (efs_lookup(&v, name, len + 1, &n) || efs_getattr(&v, n.ino, &st)
            || (host = open(path, O_RDONLY)) < 0) return 4;
        for (i = 0; i < 600; i++) {
            uint64_t off = i ? (uint64_t)rand() % (st.size + 8192) : 0;
            uint32_t ask = i < 2 ? sizeof got : (uint32_t)rand() % (i % 3 ? 20000 : sizeof got) + 1, done;
            ssize_t real = pread(host, want, ask, off);
            memset(got, 0xAA, sizeof got);
            if (efs_read(&v, n.ino, off, got, ask, &done) || (ssize_t)done != real || memcmp(got, want, done)) {
                printf("%s: wrong at offset %llu, %u bytes\n", names[f], (unsigned long long)off, ask);
                return 1;
            }
        }
        close(host);
    }
    efs_close(&v);
    return 0;
}
