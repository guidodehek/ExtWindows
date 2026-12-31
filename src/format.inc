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
    if (ext_probe(b + 1024)) return ext_version(b + 1024);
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

/* file systems that can be made: 2 to 4 are ext, the others are made by Windows */
enum { FS_NTFS = 5, FS_EXFAT, FS_FAT32, FS_FAT };
static const wchar_t *const fs_names[] = {L"ext2", L"ext3", L"ext4", L"ntfs", L"exfat", L"fat32", L"fat"};

static int parse_type(const wchar_t *s)
{
    int i;
    for (i = 0; i < 7; i++) if (!_wcsicmp(s, fs_names[i])) return i + 2;
    return 0;
}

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

static const GUID basic_data = {0xebd0a0a2, 0xb9e5, 0x4433, {0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7}};

/* an ordinary Windows data partition: not system, boot, recovery or reserved */
static int is_windows_data(const PARTITION_INFORMATION_EX *p)
{
    if (p->PartitionStyle == PARTITION_STYLE_MBR) {
        BYTE t = p->Mbr.PartitionType;
        return t == 0x01 || t == 0x04 || t == 0x06 || t == 0x07 || t == 0x0B || t == 0x0C || t == 0x0E;
    }
    /* platform required, shadow copy, hidden and no-drive-letter mark partitions to leave alone */
    return p->PartitionStyle == PARTITION_STYLE_GPT && IsEqualGUID(&p->Gpt.PartitionType, &basic_data)
        && !(p->Gpt.Attributes & 0xE000000000000001ULL);
}

/* 1 if the volume at X: lies over the range, 0 if not, -1 if Windows cannot say.
   *on_disk is set when it is anywhere on that disk. */
static int letter_over(wchar_t letter, int disk, uint64_t base, uint64_t len, int *on_disk)
{
    union { VOLUME_DISK_EXTENTS v; BYTE b[sizeof(VOLUME_DISK_EXTENTS) + 16 * sizeof(DISK_EXTENT)]; } x;
    wchar_t path[] = L"\\\\.\\C:";
    HANDLE h;
    DWORD got, i;
    int over = 0;
    path[4] = letter;
    h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (!DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &x, sizeof x, &got, NULL)) over = -1;
    else for (i = 0; i < x.v.NumberOfDiskExtents; i++) {
        const DISK_EXTENT *e = &x.v.Extents[i];
        if ((int)e->DiskNumber != disk) continue;
        if (on_disk) *on_disk = 1;
        if ((uint64_t)e->StartingOffset.QuadPart < base + len
            && (uint64_t)e->StartingOffset.QuadPart + e->ExtentLength.QuadPart > base) over = 1;
    }
    CloseHandle(h);
    return over;
}

/* NULL if the partition may be formatted, otherwise why not */
static const char *protected_partition(int disk, const PARTITION_INFORMATION_EX *p)
{
    wchar_t windows[MAX_PATH];
    uint64_t base = (uint64_t)p->StartingOffset.QuadPart, len = (uint64_t)p->PartitionLength.QuadPart;
    int on_disk = 0, over;
    if (!is_linux(p) && !is_windows_data(p))
        return "system, recovery, reserved and other special partitions are never formatted";
    if (!GetWindowsDirectoryW(windows, MAX_PATH)) return "cannot tell where Windows is installed";
    over = letter_over(windows[0], disk, base, len, &on_disk);
    if (over < 0) return "cannot tell where Windows is installed";
    if (over) return "Windows runs from it";
    if (on_disk && p->PartitionStyle == PARTITION_STYLE_MBR && p->Mbr.BootIndicator)
        return "Windows may start from it";
    return NULL;
}

/* " E:" and so on, so the user can tell which drive is meant */
static void drive_letters(int disk, uint64_t base, uint64_t len, wchar_t out[80])
{
    DWORD drives = GetLogicalDrives();
    int i, n = 0;
    out[0] = 0;
    for (i = 0; i < 26 && n < 70; i++)
        if ((drives >> i & 1) && letter_over((wchar_t)(L'A' + i), disk, base, len, NULL) == 1)
            n += _snwprintf(out + n, 79 - n, L"  %c:", L'A' + i);
}

/* runs a PowerShell script made of fixed text and numbers only; user text goes in the
   environment, where it cannot be taken for code */
static int powershell(const wchar_t *script)
{
    wchar_t exe[MAX_PATH], line[2048];
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    DWORD code = 1;
    if (!GetSystemDirectoryW(exe, MAX_PATH - 45)) return -1;
    wcscat(exe, L"\\WindowsPowerShell\\v1.0\\powershell.exe");
    if (_snwprintf(line, 2047, L"\"%ls\" -NoProfile -NonInteractive -Command \"%ls\"", exe, script) < 0) return -1;
    line[2047] = 0;
    si.cb = sizeof si;
    if (!CreateProcessW(exe, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code ? -1 : 0;
}

/* the partition is picked by where it starts, so no other can be meant */
#define SELECT L"$ErrorActionPreference='Stop'; $p = @(Get-Partition -DiskNumber %d | Where-Object Offset -eq %llu); " \
               L"if ($p.Count -ne 1) { exit 2 }; "

/* Changes the partition's type in the partition table itself. PowerShell's Set-Partition
   answers "Not Supported" for some drives. The partition is found by where it starts, every
   other entry goes back as it was read, and the table is read again to see that it took. */
static int set_partition_type(HANDLE disk, const PARTITION_INFORMATION_EX *p, int type)
{
    static const GUID linux_data = {0x0fc63daf, 0x8483, 0x4772, {0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4}};
    BYTE mbr = type <= 4 ? 0x83 : type == FS_FAT32 ? 0x0C : type == FS_FAT ? 0x0E : 0x07;
    DRIVE_LAYOUT_INFORMATION_EX *l = layout(disk);
    DWORD i, got, size;
    int written = 0, rc = -1;
    if (!l) return -1;
    size = (DWORD)(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)
                   + l->PartitionCount * sizeof(PARTITION_INFORMATION_EX));
    for (;;) {
        for (i = 0; i < l->PartitionCount; i++) {
            PARTITION_INFORMATION_EX *e = &l->PartitionEntry[i];
            if (e->StartingOffset.QuadPart != p->StartingOffset.QuadPart
                || e->PartitionLength.QuadPart != p->PartitionLength.QuadPart) continue;
            if (l->PartitionStyle == PARTITION_STYLE_MBR) {
                if (written) rc = e->Mbr.PartitionType == mbr ? 0 : -1;
                e->Mbr.PartitionType = mbr;
            } else if (l->PartitionStyle == PARTITION_STYLE_GPT) {
                const GUID *want = type <= 4 ? &linux_data : &basic_data;
                if (written) rc = IsEqualGUID(&e->Gpt.PartitionType, want) ? 0 : -1;
                e->Gpt.PartitionType = *want;
            } else continue;
            e->RewritePartition = TRUE;
            break;
        }
        if (written || i == l->PartitionCount) break;
        if (!disk_ioctl(disk, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, l, size, NULL, 0, &got)) {
            wprintf(L"Writing the partition table failed (error %lu).\n", GetLastError());
            break;
        }
        disk_ioctl(disk, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &got);
        written = 1;
        free(l);
        if (!(l = layout(disk))) return -1;
    }
    free(l);
    return rc;
}

static int windows_format(int disk, const PARTITION_INFORMATION_EX *p, int type, const wchar_t *label)
{
    wchar_t script[1536];
    if (!SetEnvironmentVariableW(L"EXTWINDOWS_LABEL", label[0] ? label : NULL)) label = L"";
    /* the new volume takes a moment to appear */
    if (_snwprintf(script, 1535, L"Update-HostStorageCache; " SELECT
            L"for ($i = 0; ; $i++) { try { $p[0] | Format-Volume -FileSystem %ls %ls -Force -Confirm:$false | Out-Null; break } "
            L"catch { if ($i -ge 9) { Write-Host $_; exit 1 }; Start-Sleep 1; Update-HostStorageCache } }; "
            L"$q = Get-Partition -DiskNumber %d | Where-Object Offset -eq %llu; "
            L"if (-not $q.DriveLetter) { try { $q | Add-PartitionAccessPath -AssignDriveLetter } catch { } }",
            disk, (unsigned long long)p->StartingOffset.QuadPart, fs_names[type - 2],
            label[0] ? L"-NewFileSystemLabel $env:EXTWINDOWS_LABEL" : L"",
            disk, (unsigned long long)p->StartingOffset.QuadPart) < 0) return -1;
    script[1535] = 0;
    return powershell(script);
}

/* removes what would identify the old file system at either end of the partition */
static int wipe_signatures(source *s)
{
    static uint8_t zero[65536];
    return raw_io(s, 0, zero, sizeof zero, 1) || raw_io(s, s->len - 4096, zero, 4096, 1)
           || !FlushFileBuffers(s->h) ? -1 : 0;
}

/* NULL if the file system can be made with this label on a partition of this size */
static const char *unsuitable(int type, const char *label, const wchar_t *wide, uint64_t size)
{
    size_t i;
    if (type <= 4) return strlen(label) > 16 ? "An ext label is at most 16 bytes." : NULL;
    if (type == FS_FAT32 && size > (32ULL << 30)) return "Windows makes FAT32 only up to 32 GB. Use exfat.";
    if (type == FS_FAT && size > (4ULL << 30)) return "FAT is only for partitions up to 4 GB. Use exfat or fat32.";
    if (wcslen(wide) > (type == FS_NTFS ? 32u : 11u))
        return type == FS_NTFS ? "An NTFS label is at most 32 characters." : "A FAT or exFAT label is at most 11 characters.";
    for (i = 0; wide[i]; i++)
        if (!iswalnum(wide[i]) && !wcschr(L" _-.", wide[i]))
            return "Use only letters, digits, spaces, '_', '-' and '.' in this label.";
    return NULL;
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
                wchar_t letters[80];
                drive_letters(disk, s.base, s.len, letters);
                wprintf(L"disk %d  partition %lu  %8.1f GB  %-22hs%-8ls%ls\n", disk, p->PartitionNumber,
                        s.len / 1e9, contents(&s), letters,
                        protected_partition(disk, p) ? L"  [protected]" : L"  [can be formatted]");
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
    wchar_t answer[32] = {0}, wide[64] = {0}, letters[80];
    const char *why;
    DWORD i;
    int nlocks = 0, was_running, rc = 1;

    s.h = open_disk(disk, 1, &s.sector, &s.disk_len);
    if (s.h == INVALID_HANDLE_VALUE || !(l = layout(s.h))) { wprintf(L"Cannot open disk %d.\n", disk); return 1; }
    for (i = 0; i < l->PartitionCount; i++)
        if (l->PartitionEntry[i].PartitionNumber == number
            && format_partition_range_valid(l, i, s.disk_len))
            p = &l->PartitionEntry[i];
    if (!p) { wprintf(L"No such partition.\n"); goto out; }
    if ((why = protected_partition(disk, p))) { wprintf(L"Refused: %hs.\n", why); goto out; }
    if (!MultiByteToWideChar(CP_UTF8, 0, label, -1, wide, 64)) { wprintf(L"The label is too long.\n"); goto out; }
    if ((why = unsuitable(type, label, wide, (uint64_t)p->PartitionLength.QuadPart))) {
        wprintf(L"%hs\n", why);
        goto out;
    }
    s.base = (uint64_t)p->StartingOffset.QuadPart;
    s.len = (uint64_t)p->PartitionLength.QuadPart;
    drive_letters(disk, s.base, s.len, letters);
    wprintf(L"\nDisk %d, partition %lu%ls, %.1f GB, currently: %hs\nNew file system: %ls\nEVERYTHING ON IT WILL BE LOST.\n",
            disk, number, letters, s.len / 1e9, contents(&s), fs_names[type - 2]);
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
        wprintf(L"Formatting...\n");
        fflush(stdout);
        if (type <= 4) {
            dev.read = dev_read; dev.write = dev_write; dev.flush = dev_flush; dev.ctx = &s;
            rc = wipe_signatures(&s) || efs_format(&dev, s.len, type, label) || !FlushFileBuffers(s.h);
            wprintf(rc ? L"Format failed.\n" : L"Formatted.\n");
            if (!rc && !is_linux(p)) {
                /* Windows denies the change while the volume is locked. */
                int typed;
                while (nlocks) CloseHandle(locks[--nlocks]);
                typed = !set_partition_type(s.h, p, type);
                if (!typed)
                    wprintf(L"The partition type could not be changed, so ExtWindows will not show it yet.\n"
                            L"In diskpart: select disk %d, select partition %lu, set id=%ls override\n",
                            disk, number, p->PartitionStyle == PARTITION_STYLE_MBR
                                              ? L"83" : L"0FC63DAF-8483-4772-8E79-3D69D8477DE4");
            }
            if (!rc) {
                uint8_t uuid[16];
                wchar_t name[33];
                if (!broker_read_uuid(&s, uuid)) {
                    uuid_name(uuid, name);
                    if (set_writing(name, 1)) wprintf(L"Could not clear an earlier read-only setting.\n");
                }
            }
        } else {
            int tries;
            /* The type goes first: if that fails, nothing has been lost. */
            while (nlocks) CloseHandle(locks[--nlocks]);
            if (set_partition_type(s.h, p, type)) wprintf(L"The partition type could not be changed. Nothing was erased.\n");
            else {
                for (tries = 0; (nlocks = lock_volumes(disk, s.base, s.len, locks)) < 0 && tries < 10; tries++) Sleep(1000);
                if (nlocks < 0 || wipe_signatures(&s)) wprintf(L"The old file system could not be removed.\n");
                else {
                    while (nlocks) CloseHandle(locks[--nlocks]);
                    disk_ioctl(s.h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &i);
                    rc = windows_format(disk, p, type, wide) != 0;
                }
                if (nlocks < 0) nlocks = 0;
                wprintf(rc ? L"Format failed. Run the same command again to retry.\n" : L"Formatted.\n");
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
    wprintf(L"Select the partition to format. System and recovery partitions are protected.\n\n");
    list_partitions();
    wprintf(L"\nDisk number: ");
    if (wscanf(L"%d", &disk) != 1 || disk < 0 || disk > 31) return 1;
    wprintf(L"Partition number: ");
    if (wscanf(L"%u", &number) != 1 || !number) return 1;
    /* Consume the newline left by wscanf so the filesystem can be read as a full line. */
    { int ch; while ((ch = getwchar()) != L'\n' && ch != WEOF) { } }
    wprintf(L"Filesystem (ext2, ext3, ext4, ntfs, exfat, fat32, fat) [ext4]: ");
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
    type = parse_type(fs);
    if (!type) { wprintf(L"Unknown filesystem type.\n"); return 1; }

    wprintf(L"Label (optional): ");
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
    if (!label_bytes) {
        wprintf(L"Label is too long.\n");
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
        type = parse_type(argv[4]);
        if (!type) return 1;
        if (endarg == 6) {
            int n = WideCharToMultiByte(CP_UTF8, 0, argv[5], -1, label, sizeof label, NULL, NULL);
            if (!n || wcschr(argv[5], L'"') || wcschr(argv[5], L'\\')) {
                wprintf(L"A label is short, without quotes or backslashes.\n");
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
