/* Which ext a superblock belongs to, by the rule Linux's blkid uses: features ext3 does
   not know make it ext4, otherwise a journal makes it ext3. */
#ifndef EXT_VERSION_H
#define EXT_VERSION_H
#include <stdint.h>

/* sb is the superblock: the 1024 bytes at offset 1024 of the partition */
static const char *ext_version(const uint8_t *sb)
{
    #define LE32(at) ((uint32_t)sb[at] | (uint32_t)sb[(at) + 1] << 8 \
                      | (uint32_t)sb[(at) + 2] << 16 | (uint32_t)sb[(at) + 3] << 24)
    uint32_t compat = LE32(0x5C), incompat = LE32(0x60), ro = LE32(0x64);
    #undef LE32
    if (incompat & 0x8) return "ext journal device";
    /* known to ext3: filetype, needs recovery, meta_bg; sparse_super, large_file, btree_dir */
    if ((incompat & ~0x16u) || (ro & ~0x7u)) return "ext4";
    return compat & 0x4 ? "ext3" : "ext2";
}
#endif
