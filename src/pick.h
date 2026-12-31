/* Reading what the user typed to name a drive: "e", "E:" or "E:\" (as Explorer passes it). */
#ifndef PICK_H
#define PICK_H
#include <wchar.h>

/* the capital letter, or 0 if this is not a drive letter */
static wchar_t drive_arg(const wchar_t *s)
{
    wchar_t c = s[0];
    if (c >= L'a' && c <= L'z') c = (wchar_t)(c - L'a' + L'A');
    if (c < L'A' || c > L'Z') return 0;
    if (!s[1] || (s[1] == L':' && (!s[2] || (s[2] == L'\\' && !s[3])))) return c;
    return 0;
}

/* 1..count from the list, or 0 */
static int pick_number(const wchar_t *s, int count)
{
    int n = 0;
    if (!*s) return 0;
    for (; *s; s++) {
        if (*s < L'0' || *s > L'9' || n > count) return 0;
        n = n * 10 + (*s - L'0');
    }
    return n >= 1 && n <= count ? n : 0;
}
#endif
