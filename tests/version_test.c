/* prints which ext the image named on the command line is */
#include <stdio.h>
#include "../src/ext_version.h"

int main(int argc, char **argv)
{
    uint8_t sb[1024];
    FILE *f = argc == 2 ? fopen(argv[1], "rb") : NULL;
    if (!f || fseek(f, 1024, SEEK_SET) || fread(sb, 1, sizeof sb, f) != sizeof sb) return 2;
    puts(ext_version(sb));
    return 0;
}
