#include <stdio.h>
#include "../src/pick.h"

int main(void)
{
    int bad = drive_arg(L"e") != L'E' || drive_arg(L"E:") != L'E' || drive_arg(L"l:\\") != L'L'
        || drive_arg(L"1") || drive_arg(L"") || drive_arg(L"EF") || drive_arg(L"E:\\x") || drive_arg(L"10")
        || pick_number(L"1", 3) != 1 || pick_number(L"3", 3) != 3 || pick_number(L"4", 3)
        || pick_number(L"0", 3) || pick_number(L"", 3) || pick_number(L"2x", 3)
        || pick_number(L"99999999999999999999", 3);
    puts(bad ? "FAIL drive selection" : "PASS drive selection");
    return bad;
}
