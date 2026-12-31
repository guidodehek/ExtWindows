/* Unit tests for the name and PATH checks. SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <string.h>
#include "name_check.h"
#include "path_list.h"

static int failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failed = 1; } } while (0)

static int name_ok(const char *s)
{
    uint16_t n[600];
    size_t i, len = strlen(s);
    for (i = 0; i < len; i++) n[i] = (unsigned char)s[i];
    return broker_name_ok(n, len);
}

static int path_is(const wchar_t *in, int add, const wchar_t *want)
{
    static wchar_t out[8192];
    return !path_list_edit(in, L"C:\\Program Files\\ExtWindows", add, out, 8192) && !wcscmp(out, want);
}

int main(void)
{
    static const uint16_t nul[] = { 'a', 0, 'b' }, mapped[] = { 'a', 0xF000 + '\\' };
    static wchar_t longpath[4000], out[8192];
    wchar_t small[8];
    int i;

    CHECK(name_ok("file.txt")); CHECK(name_ok(".bashrc")); CHECK(name_ok("a..b")); CHECK(broker_name_ok(mapped, 2));
    CHECK(!name_ok("")); CHECK(!name_ok(".")); CHECK(!name_ok("..")); CHECK(!name_ok("..\\x")); CHECK(!name_ok("a/b"));
    CHECK(!name_ok("C:")); CHECK(!name_ok("trail.")); CHECK(!name_ok("trail ")); CHECK(!name_ok("a\nb"));
    CHECK(!broker_name_ok(nul, 3));

    CHECK(path_is(L"C:\\a;C:\\b", 1, L"C:\\a;C:\\b;C:\\Program Files\\ExtWindows"));
    CHECK(path_is(L"", 1, L"C:\\Program Files\\ExtWindows"));
    CHECK(path_is(L"C:\\a;c:\\program files\\extwindows\\;C:\\b", 0, L"C:\\a;C:\\b"));
    CHECK(path_is(L"C:\\Program Files\\ExtWindows;C:\\b", 1, L"C:\\Program Files\\ExtWindows;C:\\b"));
    CHECK(path_is(L"C:\\a;C:\\Program Files\\ExtWindows2", 0, L"C:\\a;C:\\Program Files\\ExtWindows2"));
    /* a very long entry is kept whole */
    for (i = 0; i < 3000; i++) longpath[i] = L'x';
    CHECK(!path_list_edit(longpath, L"d", 0, out, 8192) && !wcscmp(out, longpath));
    CHECK(path_list_edit(L"C:\\aaaaaaaaaa", L"d", 0, small, 8) == -1);

    if (!failed) puts("PASS name and PATH checks");
    return failed;
}
