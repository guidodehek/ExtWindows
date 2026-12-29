/* Listing and formatting partitions. Formatting is confirmed unless -y is explicitly supplied. */

static const GUID linux_data = {0x0fc63daf, 0x8483, 0x4772, {0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4}};

/* What the first sectors hold, so the user knows what would be lost */
static const char *contents(source *s)
{
    uint8_t b[4096];
    if (raw_read(s, 0, b, sizeof b)) return "unreadable";
    if (!memcmp(b + 3, "NTFS    ", 8)) return "NTFS";
    if (!memcmp(b + 3, "EXFAT   ", 8)) return "exFAT";
    if (!memcmp(b + 3, "-FVE-FS-", 8)) return "BitLocker";
    if (!memcmp(b + 82, "FAT32", 5) || !memcmp(b + 54, "FAT", 3)) return "FAT";
    if (!memcmp(b, "LUKS\xba\xbe", 6)) return "LUKS (encrypted Linux)";
    if (!memcmp(b + 512, "LABELONE", 8)) return "LVM";
    if (!memcmp(b + 4086, "SWAPSPACE2", 10)) return "Linux swap";
    if (ext_probe(b + 1024)) return "ext2/3/4";
    return "nothing recognised";
}

static DRIVE_LAYOUT_INFORMATION_EX *layout(HANDLE h)
{
    const DWORD capacity = 256;
    DWORD size = (DWORD)(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)
                         + capacity * sizeof(PARTITION_INFORMATION_EX)), got;
    DRIVE_LAYOUT_INFORMATION_EX *l = malloc(size);
    if (l && disk_ioctl(h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0, l, size, &got)
        && got >= offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)
        && l->PartitionCount <= capacity
        && l->PartitionCount <= (got - offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry))
                               / sizeof(PARTITION_INFORMATION_EX)) return l;
    free(l);
    return NULL;
}

/* only partitions typed for Linux may be formatted */
static int is_linux(const PARTITION_INFORMATION_EX *p)
{
    if (p->PartitionStyle == PARTITION_STYLE_MBR) return p->Mbr.PartitionType == 0x83;
    return p->PartitionStyle == PARTITION_STYLE_GPT && IsEqualGUID(&p->Gpt.PartitionType, &linux_data);
}

static int format_partition_range_valid(const DRIVE_LAYOUT_INFORMATION_EX *layout,
                                        DWORD index, uint64_t disk_len)
{
    const PARTITION_INFORMATION_EX *p = &layout->PartitionEntry[index];
    uint64_t off, len, end;
    DWORD i;
    if (!p->PartitionNumber || p->StartingOffset.QuadPart < 0 || p->PartitionLength.QuadPart <= 0)
        return 0;
    off = (uint64_t)p->StartingOffset.QuadPart;
    len = (uint64_t)p->PartitionLength.QuadPart;
    if (off > disk_len || len > disk_len - off) return 0;
    end = off + len;
    for (i = 0; i < layout->PartitionCount; i++) {
        const PARTITION_INFORMATION_EX *other = &layout->PartitionEntry[i];
        uint64_t other_off, other_len;
        if (i == index || !other->PartitionNumber) continue;
        if (other->StartingOffset.QuadPart < 0 || other->PartitionLength.QuadPart <= 0) return 0;
        if (other->PartitionStyle == PARTITION_STYLE_MBR
            && (other->Mbr.PartitionType == 0x05 || other->Mbr.PartitionType == 0x0F
                || other->Mbr.PartitionType == 0x85)) continue;
        other_off = (uint64_t)other->StartingOffset.QuadPart;
        other_len = (uint64_t)other->PartitionLength.QuadPart;
        if (other_off > disk_len || other_len > disk_len - other_off) return 0;
        if (off < other_off + other_len && other_off < end) return 0;
    }
    return 1;
}

static void list_partitions(void)
{
    int disk;
    DWORD i;
    for (disk = 0; disk < 32; disk++) {
        source s = {0};
        DRIVE_LAYOUT_INFORMATION_EX *l;
        s.h = open_disk(disk, 0, &s.sector, &s.disk_len);
        if (s.h == INVALID_HANDLE_VALUE) continue;
        if ((l = layout(s.h))) {
            for (i = 0; i < l->PartitionCount; i++) {
                PARTITION_INFORMATION_EX *p = &l->PartitionEntry[i];
                if (!format_partition_range_valid(l, i, s.disk_len)) continue;
                s.base = (uint64_t)p->StartingOffset.QuadPart;
                s.len = (uint64_t)p->PartitionLength.QuadPart;
                wprintf(L"disk %d  partition %lu  %8.1f GB  %hs%ls\n", disk, p->PartitionNumber,
                        s.len / 1e9, contents(&s), is_linux(p) ? L"  [Linux type, can be formatted]" : L"");
            }
            free(l);
        }
        CloseHandle(s.h);
    }
}

static int service_control(int start)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), s;
    int was = 0;
    SERVICE_STATUS st;
    if (!scm) return 0;
    if ((s = OpenServiceW(scm, SERVICE, SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS))) {
        if (start) StartServiceW(s, 0, NULL);
        else if (QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED) was = stop_service(s) ? -1 : 1;
        CloseServiceHandle(s);
    }
    CloseServiceHandle(scm);
    return was;
}

static int do_format(int disk, DWORD number, int type, const char *label, int yes)
{
    source s = {0};
    efs_dev dev = {0};
    DRIVE_LAYOUT_INFORMATION_EX *l;
    PARTITION_INFORMATION_EX *p = NULL;
    HANDLE locks[MAX_LOCKS];
    wchar_t answer[32] = {0};
    DWORD i;
    int nlocks = 0, was_running, rc = 1;

    s.h = open_disk(disk, 1, &s.sector, &s.disk_len);
    if (s.h == INVALID_HANDLE_VALUE || !(l = layout(s.h))) { wprintf(L"Cannot open disk %d.\n", disk); return 1; }
    for (i = 0; i < l->PartitionCount; i++)
        if (l->PartitionEntry[i].PartitionNumber == number
            && format_partition_range_valid(l, i, s.disk_len))
            p = &l->PartitionEntry[i];
    if (!p) { wprintf(L"No such partition.\n"); goto out; }
    if (!is_linux(p)) {
        wprintf(L"Refused: this partition is not of a Linux type (MBR 83 or GPT Linux data).\n"
                L"That protects Windows partitions. Set the type with diskpart first (see README).\n");
        goto out;
    }
    s.base = (uint64_t)p->StartingOffset.QuadPart;
    s.len = (uint64_t)p->PartitionLength.QuadPart;
    wprintf(L"\nDisk %d, partition %lu, %.1f GB, currently: %hs\nEVERYTHING ON IT WILL BE LOST.\n",
            disk, number, s.len / 1e9, contents(&s));
    if (!yes) {
        wprintf(L"Type FORMAT to continue: ");
        if (!fgetws(answer, 31, stdin)) {
            wprintf(L"Cancelled.\n");
            goto out;
        }
        /* Ignore CR/LF, but require the exact word FORMAT. */
        answer[wcscspn(answer, L"\r\n")] = 0;
        if (wcscmp(answer, L"FORMAT")) {
            wprintf(L"Cancelled.\n");
            goto out;
        }
    } else wprintf(L"Confirmation skipped because -y was specified.\n");
    wprintf(L"Stopping the ExtWindows service and locking the partition...\n");
    fflush(stdout);
    if ((was_running = service_control(0)) < 0) { wprintf(L"Could not stop the ExtWindows service.\n"); goto out; }
    wprintf(L"Checking for open Windows volume handles...\n");
    fflush(stdout);
    nlocks = lock_volumes(disk, s.base, s.len, locks);
    if (nlocks < 0) { nlocks = 0; wprintf(L"The partition is in use. Close programs using it.\n"); }
    else {
        s.write_allowed = 1;
        dev.read = dev_read; dev.write = dev_write; dev.flush = dev_flush; dev.ctx = &s;
        wprintf(L"Formatting...\n");
        rc = efs_format(&dev, s.len, type, label) || !FlushFileBuffers(s.h);
        wprintf(rc ? L"Format failed.\n" : L"Formatted.\n");
        if (!rc) {
            uint8_t uuid[16];
            wchar_t name[33];
            if (!broker_read_uuid(&s, uuid)) {
                uuid_name(uuid, name);
                if (set_writing(name, 1)) wprintf(L"It will mount read-only; use allow-write to change that.\n");
            }
        }
    }
    while (nlocks) CloseHandle(locks[--nlocks]);
    if (was_running) service_control(1);
out:
    free(l);
    CloseHandle(s.h);
    return rc;
}

static int interactive_format(void)
{
    wchar_t fs[64], label_w[64] = {0};
    char label[64] = {0};
    int disk, type, label_bytes;
    unsigned number;
    size_t fs_len, label_len;
    wprintf(L"Select the partition to format. Only Linux-type partitions are eligible.\n\n");
    list_partitions();
    wprintf(L"\nDisk number: ");
    if (wscanf(L"%d", &disk) != 1 || disk < 0 || disk > 31) return 1;
    wprintf(L"Partition number: ");
    if (wscanf(L"%u", &number) != 1 || !number) return 1;
    /* Consume the newline left by wscanf so the filesystem can be read as a full line. */
    { int ch; while ((ch = getwchar()) != L'\n' && ch != WEOF) { } }
    wprintf(L"Filesystem (ext2, ext3, ext4) [ext4]: ");
    if (!fgetws(fs, sizeof fs / sizeof fs[0], stdin)) return 1;
    fs_len = wcscspn(fs, L"\r\n");
    if (fs[fs_len]) fs[fs_len] = 0;
    else if (fs_len == sizeof fs / sizeof fs[0] - 1 && !feof(stdin)) {
        int ch;
        while ((ch = getwchar()) != L'\n' && ch != WEOF) { }
        wprintf(L"Filesystem entry is too long.\n");
        return 1;
    }
    if (!fs[0]) wcscpy(fs, L"ext4");
    type = !wcscmp(fs, L"ext2") ? 2 : !wcscmp(fs, L"ext3") ? 3 : !wcscmp(fs, L"ext4") ? 4 : 0;
    if (!type) { wprintf(L"Unknown filesystem type.\n"); return 1; }

    wprintf(L"Label (optional, max 16 UTF-8 bytes): ");
    if (!fgetws(label_w, sizeof label_w / sizeof label_w[0], stdin)) return 1;
    label_len = wcscspn(label_w, L"\r\n");
    if (label_w[label_len] != 0) {
        label_w[label_len] = 0;
    } else if (label_len == sizeof label_w / sizeof label_w[0] - 1 && !feof(stdin)) {
        int ch;
        while ((ch = getwchar()) != L'\n' && ch != WEOF) { }
        wprintf(L"Label is too long.\n");
        return 1;
    }
    if (wcschr(label_w, L'"') || wcschr(label_w, L'\\')) {
        wprintf(L"Label cannot contain quotes or backslashes.\n");
        return 1;
    }
    label_bytes = WideCharToMultiByte(CP_UTF8, 0, label_w, -1, label, sizeof label, NULL, NULL);
    if (!label_bytes || label_bytes > 17) {
        wprintf(L"Label must be at most 16 bytes when encoded as UTF-8.\n");
        return 1;
    }
    return do_format(disk, number, type, label, 0);
}

/* relaunches itself elevated in its own console window when needed */
static int list_or_format(int argc, wchar_t **argv)
{
    int format = argc >= 5, type = 0, disk = 0, i, yes = 0, endarg = argc;
    char label[64] = {0};
    wchar_t *end;
    DWORD number = 0;
    if (format) {
        if (endarg > 5 && !wcscmp(argv[endarg - 1], L"-y")) { yes = 1; endarg--; }
        if (endarg < 5 || endarg > 6) return 1;
        disk = (int)wcstol(argv[2], &end, 10);
        if (*end || end == argv[2] || disk < 0 || disk > 31) return 1;
        number = wcstoul(argv[3], &end, 10);
        if (*end || !number) return 1;
        type = !wcscmp(argv[4], L"ext2") ? 2 : !wcscmp(argv[4], L"ext3") ? 3 : !wcscmp(argv[4], L"ext4") ? 4 : 0;
        if (!type) return 1;
        if (endarg == 6) {
            int n = WideCharToMultiByte(CP_UTF8, 0, argv[5], -1, label, sizeof label, NULL, NULL);
            if (!n || n > 17 || wcschr(argv[5], L'"') || wcschr(argv[5], L'\\')) {
                wprintf(L"A label is at most 16 bytes, without quotes or backslashes.\n");
                return 1;
            }
        }
    }
    if (!elevated()) {
        SHELLEXECUTEINFOW se = {0};
        wchar_t self[MAX_PATH], params[512];
        DWORD code = 1;
        size_t n = 0;
        if (!GetModuleFileNameW(NULL, self, MAX_PATH)) return 1;
        for (i = 1; i < argc; i++) n += _snwprintf(params + n, 500 - n, L"\"%ls\" ", argv[i]);
        _snwprintf(params + n, 500 - n, L"--pause");
        se.cbSize = sizeof se; se.fMask = SEE_MASK_NOCLOSEPROCESS; se.lpVerb = L"runas";
        se.lpFile = self; se.lpParameters = params; se.nShow = SW_SHOW;
        if (!ShellExecuteExW(&se) || !se.hProcess) return 1;
        WaitForSingleObject(se.hProcess, INFINITE);
        GetExitCodeProcess(se.hProcess, &code);
        CloseHandle(se.hProcess);
        return (int)code;
    }
    if (!format) {
        if (argc == 2 && !wcscmp(argv[1], L"format")) return interactive_format();
        list_partitions();
        return 0;
    }
    return do_format(disk, number, type, label, yes);
}
