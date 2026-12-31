/* mbr_test IMAGE make        writes a new table with a Linux partition
   mbr_test IMAGE type HEX    changes the type of the first partition */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "../src/mbr.h"

int main(int argc, char **argv)
{
    uint8_t s[512];
    uint64_t start, len;
    FILE *f;
    if (argc < 3 || !(f = fopen(argv[1], "r+b"))) return 2;
    if (!strcmp(argv[2], "make")) {
        fseek(f, 0, SEEK_END);
        if (mbr_make(s, 512, (uint64_t)ftell(f), 0x83, 0x12345678, &start, &len)) return 1;
    } else {
        if (argc != 4 || fread(s, 1, 512, f) != 512) return 2;
        start = (uint64_t)mbr_get32(s + 454) * 512; len = (uint64_t)mbr_get32(s + 458) * 512;
        if (mbr_set_type(s, 512, start, len + 512, 7) == 0) return 1;       /* wrong size */
        if (mbr_set_type(s, 512, start, len, (uint8_t)strtoul(argv[3], NULL, 16))) return 1;
    }
    fseek(f, 0, SEEK_SET);
    if (fwrite(s, 1, 512, f) != 512 || fclose(f)) return 2;
    return 0;
}
