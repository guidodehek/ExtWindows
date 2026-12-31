/* Adds or removes one folder in a ';' separated PATH value. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef EXTWINDOWS_PATH_LIST_H
#define EXTWINDOWS_PATH_LIST_H

#include <wchar.h>
#include <wctype.h>

/* is entry [p, p+n) the folder dir? Spaces around it, case and a trailing backslash are ignored. */
static inline int path_entry_is(const wchar_t *p, size_t n, const wchar_t *dir)
{
    size_t d = wcslen(dir), i;
    while (n && *p == L' ') p++, n--;
    while (n && p[n - 1] == L' ') n--;
    if (n == d + 1 && p[n - 1] == L'\\') n--;
    if (n != d) return 0;
    for (i = 0; i < d; i++) if (towlower(p[i]) != towlower(dir[i])) return 0;
    return 1;
}

/* Writes the new value to out. Every other entry is copied whole and unchanged.
   Returns -1, leaving nothing usable, if out (cap characters) is too small. */
static inline int path_list_edit(const wchar_t *in, const wchar_t *dir, int add, wchar_t *out, size_t cap)
{
    size_t used = 0, n;
    int found = 0;
    if (!cap) return -1;
    while (*in) {
        const wchar_t *end = wcschr(in, L';');
        n = end ? (size_t)(end - in) : wcslen(in);
        if (n && path_entry_is(in, n, dir)) found = 1;
        if (n && (add || !path_entry_is(in, n, dir))) {
            if (used + (used != 0) + n >= cap) return -1;
            if (used) out[used++] = L';';
            wmemcpy(out + used, in, n);
            used += n;
        }
        in += n + (end != NULL);
    }
    if (add && !found) {
        n = wcslen(dir);
        if (used + (used != 0) + n >= cap) return -1;
        if (used) out[used++] = L';';
        wmemcpy(out + used, dir, n);
        used += n;
    }
    out[used] = 0;
    return 0;
}

#endif
