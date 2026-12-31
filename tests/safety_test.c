/* safety_test IMG: indexed directories and symlink rules. IMG holds big/f1..f4000 and links. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "../src/efs.h"
static int fd; static uint64_t dsize; static int fails;
static int rd(efs_dev *d, uint64_t o, void *b, uint32_t n) { (void)d; return o + n > dsize || pread(fd, b, n, o) != (ssize_t)n; }
static int wr(efs_dev *d, uint64_t o, const void *b, uint32_t n) { (void)d; return o + n > dsize || pwrite(fd, b, n, o) != (ssize_t)n; }
static size_t w(const char *s, u16 *out) { size_t i; for (i = 0; s[i]; i++) out[i] = s[i] == '/' ? '\\' : (unsigned char)s[i]; return i; }
#define EXPECT(x, v) do { int g = (x); if (g != (v)) { printf("line %d: got %d want %d\n", __LINE__, g, v); fails++; } } while (0)
int main(int argc, char **argv)
{
    static efs v; efs_dev dev = { rd, wr, NULL, NULL, 0 }; struct stat s; u16 a[600], b[600]; char p[600], q[600]; efs_node n; int i;
    if (argc < 2 || (fd = open(argv[1], O_RDWR)) < 0 || fstat(fd, &s)) return 2;
    dsize = s.st_size;
    if (efs_open(&v, &dev, 1) || !v.writable) { printf("not writable: %s\n", v.why_ro); return 1; }
#define A(x) a, w(x, a)
#define B(x) b, w(x, b)
    /* nothing may be changed through a symlink, and removing one leaves its target */
    EXPECT(efs_remove(&v, A("/dirlink/inside")), EFS_DENIED);
    EXPECT(efs_create(&v, A("/dirlink/new"), 0, NULL), EFS_DENIED);
    EXPECT(efs_rename(&v, A("/dirlink/inside"), B("/stolen"), 0), EFS_DENIED);
    EXPECT(efs_rename(&v, A("/big/f1"), B("/dirlink/f1"), 0), EFS_DENIED);
    EXPECT(efs_lookup(&v, A("/filelink"), &n), EFS_OK); EXPECT(efs_locked(&v, &n), 1);
    EXPECT(efs_remove(&v, A("/dirlink")), EFS_OK);   /* only the link goes */
    EXPECT(efs_remove(&v, A("/filelink")), EFS_OK);
    { uint32_t ino, e; EXPECT(efs_create(&v, A("/gone"), 0, &n), EFS_OK); ino = n.ino; e = efs_epoch(&v, ino);
      EXPECT(efs_remove(&v, A("/gone")), EFS_OK); EXPECT(efs_epoch(&v, ino) != e, 1); }
    EXPECT(efs_lookup(&v, A("/real/inside"), &n), EFS_OK);
    EXPECT(efs_lookup(&v, A("/target"), &n), EFS_OK);
    /* hard links: removing one name keeps the data */
    EXPECT(efs_remove(&v, A("/hard1")), EFS_OK);
    EXPECT(efs_lookup(&v, A("/hard2"), &n), EFS_OK);
    EXPECT(efs_rename(&v, A("/real"), B("/real/sub/x"), 0), EFS_DENIED);
    /* indexed directory: delete, create, rename */
    for (i = 1; i <= 4000; i += 3) { snprintf(p, sizeof p, "/big/f%d", i); EXPECT(efs_remove(&v, A(p)), EFS_OK); }
    for (i = 0; i < 3000; i++) { snprintf(p, sizeof p, "/big/new_file_with_a_long_name_%d", i); EXPECT(efs_create(&v, A(p), 0, NULL), EFS_OK); if (fails > 5) break; }
    for (i = 2; i <= 4000; i += 3) { snprintf(p, sizeof p, "/big/f%d", i); snprintf(q, sizeof q, "/real/moved%d", i); EXPECT(efs_rename(&v, A(p), B(q), 0), EFS_OK); if (fails > 5) break; }
    EXPECT(efs_lookup(&v, A("/big/new_file_with_a_long_name_2999"), &n), EFS_OK);
    EXPECT(efs_lookup(&v, A("/big/f3"), &n), EFS_OK);
    efs_close(&v);
    printf("failures=%d\n", fails);
    return fails != 0;
}
