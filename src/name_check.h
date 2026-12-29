/* Checks file names coming from the parser worker. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef EXTWINDOWS_NAME_CHECK_H
#define EXTWINDOWS_NAME_CHECK_H

#include <stddef.h>
#include <stdint.h>

/* The worker already maps characters Windows forbids into the private use area. The
   service checks again, because a worker that a crafted disk has taken over could
   return names that escape the folder they are listed in. */
static inline int broker_name_ok(const uint16_t *name, size_t len)
{
    size_t i;
    if (!len || len > 256) return 0;
    for (i = 0; i < len; i++) {
        uint16_t c = name[i];
        if (c < 32 || c == '\\' || c == '/' || c == ':' || c == '*' || c == '?'
            || c == '"' || c == '<' || c == '>' || c == '|') return 0;
    }
    return name[len - 1] != '.' && name[len - 1] != ' ';     /* also rejects "." and ".." */
}

#endif
