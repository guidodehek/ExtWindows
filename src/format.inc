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


static BYTE mbr_type(int type)
{
    return type <= 4 ? 0x83 : type == FS_FAT32 ? 0x0C : type == FS_FAT ? 0x0E : 0x07;
}

static int has_type(const PARTITION_INFORMATION_EX *p, int type)
{
    if (p->PartitionStyle == PARTITION_STYLE_MBR) return p->Mbr.PartitionType == mbr_type(type);
    return IsEqualGUID(&p->Gpt.PartitionType, type <= 4 ? &linux_data : &basic_data);
}

/* a drive formatted as a whole has no partition table: Windows then reports one
   "partition" that starts at the very beginning */
static int whole_disk(const PARTITION_INFORMATION_EX *p)
{
    return p->PartitionStyle == PARTITION_STYLE_MBR && !p->StartingOffset.QuadPart;
}

static int disk_sector0(const source *s, uint8_t *sector, int write)
{
    source d = *s;
    d.base = 0;
    d.len = s->disk_len;
    return raw_io(&d, 0, sector, d.sector, write) || (write && !FlushFileBuffers(d.h)) ? -1 : 0;
}

/* nonzero if the partition table now says this */
static int table_says(HANDLE disk, const PARTITION_INFORMATION_EX *p, int type)
{
    DRIVE_LAYOUT_INFORMATION_EX *l = layout(disk);
    DWORD i;
    int yes = 0;
    for (i = 0; l && i < l->PartitionCount; i++)
        if (l->PartitionEntry[i].StartingOffset.QuadPart == p->StartingOffset.QuadPart
            && l->PartitionEntry[i].PartitionLength.QuadPart == p->PartitionLength.QuadPart)
            yes = has_type(&l->PartitionEntry[i], type);
    free(l);
    return yes;
}

/* Changes the partition's type. Windows is asked first; if it will not (error 50 on some
   drives), the one byte is changed in an MBR table directly. The partition is found by
   where it starts and how long it is, and the table is read again to see that it took. */
static int set_partition_type(const source *s, const PARTITION_INFORMATION_EX *p, int type)
{
    DRIVE_LAYOUT_INFORMATION_EX *l;
    DWORD i, got, size;
    uint8_t sector[4096];
    if (has_type(p, type)) return 0;
    if (!(l = layout(s->h))) return -1;
    size = (DWORD)(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)
                   + l->PartitionCount * sizeof(PARTITION_INFORMATION_EX));
    for (i = 0; i < l->PartitionCount; i++) {
        PARTITION_INFORMATION_EX *e = &l->PartitionEntry[i];
        if (e->StartingOffset.QuadPart != p->StartingOffset.QuadPart
            || e->PartitionLength.QuadPart != p->PartitionLength.QuadPart) continue;
        if (e->PartitionStyle == PARTITION_STYLE_MBR) e->Mbr.PartitionType = mbr_type(type);
        else e->Gpt.PartitionType = type <= 4 ? linux_data : basic_data;
        e->RewritePartition = TRUE;
        if (disk_ioctl(s->h, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, l, size, NULL, 0, &got))
            disk_ioctl(s->h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &got);
        break;
    }
    free(l);
    if (table_says(s->h, p, type)) return 0;
    if (p->PartitionStyle != PARTITION_STYLE_MBR || s->sector > sizeof sector || disk_sector0(s, sector, 0)
        || mbr_set_type(sector, s->sector, (uint64_t)p->StartingOffset.QuadPart,
                        (uint64_t)p->PartitionLength.QuadPart, mbr_type(type))
        || disk_sector0(s, sector, 1)) return -1;
    disk_ioctl(s->h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &got);
    return table_says(s->h, p, type) ? 0 : -1;
}

/* Gives a drive that was formatted as a whole a table with one Linux partition. */
static int make_partition_table(const source *s, uint64_t *start, uint64_t *length)
{
    uint8_t sector[4096];
    DWORD got;
    uint32_t signature = GetTickCount() ^ (uint32_t)(s->disk_len >> 9) ^ 0x45787457u;
    if (s->sector > sizeof sector
        || mbr_make(sector, s->sector, s->disk_len, 0x83, signature, start, length)
        || disk_sector0(s, sector, 1)) return -1;
    {   /* and nothing of the old file system after it */
        source d = *s;
        uint64_t at;
        uint8_t zero[4096] = {0};
        d.base = 0;
        d.len = s->disk_len;
        for (at = s->sector; at < 65536 && at + s->sector <= d.len; at += s->sector)
            if (raw_io(&d, at, zero, s->sector, 1)) return -1;
    }
    disk_ioctl(s->h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &got);
    return 0;
}

/* progress, in the same form as the ext formatter prints */
static void stage(int step, int total, const wchar_t *what, DWORD *since)
{
    DWORD now = GetTickCount();
    wprintf(L"[format] step %d/%d: %ls (previous stage: %lu s)\n", step, total, what, (now - *since) / 1000);
    fflush(stdout);
    *since = now;
}

/* letter is used for a drive without a partition table, otherwise the partition's place */
static int windows_format(int disk, const PARTITION_INFORMATION_EX *p, int type, const wchar_t *label,
                          wchar_t letter)
{
    wchar_t script[1536], target[512];
    const wchar_t *how;
    if (!SetEnvironmentVariableW(L"EXTWINDOWS_LABEL", label[0] ? label : NULL)) label = L"";
    how = label[0] ? L"-NewFileSystemLabel $env:EXTWINDOWS_LABEL" : L"";
    if (letter) _snwprintf(target, 511, L"$ErrorActionPreference='Stop'; ");
    else _snwprintf(target, 511, SELECT, disk, (unsigned long long)p->StartingOffset.QuadPart);
    target[511] = 0;
    /* the new volume takes a moment to appear */
    if (letter) {
        if (_snwprintf(script, 1535, L"%lsFormat-Volume -DriveLetter %c -FileSystem %ls %ls -Force -Confirm:$false | Out-Null",
                       target, letter, fs_names[type - 2], how) < 0) return -1;
    } else if (_snwprintf(script, 1535, L"Update-HostStorageCache; %ls"
            L"for ($i = 0; ; $i++) { try { $p[0] | Format-Volume -FileSystem %ls %ls -Force -Confirm:$false | Out-Null; break } "
            L"catch { if ($i -ge 9) { Write-Host $_; exit 1 }; Start-Sleep 1; Update-HostStorageCache } }",
            target, fs_names[type - 2], how) < 0) return -1;
    script[1535] = 0;
    return powershell(script);
}

static void assign_letter(int disk, const PARTITION_INFORMATION_EX *p)
{
    wchar_t script[512];
    if (_snwprintf(script, 511, SELECT L"if (-not $p[0].DriveLetter) { try { $p[0] | Add-PartitionAccessPath -AssignDriveLetter } catch { } }",
                   disk, (unsigned long long)p->StartingOffset.QuadPart) < 0) return;
    script[511] = 0;
    (void)powershell(script);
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

/* the letter ExtWindows serves this ext partition under, or 0 */
static wchar_t ext_letter(source *s)
{
    uint8_t uuid[16];
    DWORD drives = GetLogicalDrives(), want, serial;
    int i;
    if (broker_read_uuid(s, uuid)) return 0;
    memcpy(&want, uuid, sizeof want);
    for (i = 0; i < 26; i++) {
        wchar_t root[] = L"A:\\", fsname[16] = {0};
        root[0] = (wchar_t)(L'A' + i);
        if ((drives >> i & 1) && GetVolumeInformationW(root, NULL, 0, &serial, NULL, NULL, fsname, 16)
            && serial == want && !wcsncmp(fsname, L"ext", 3)) return root[0];
    }
    return 0;
}

/* the drive's maker and model, to tell drives apart */
static void disk_name(HANDLE disk, wchar_t *out, size_t cap)
{
    STORAGE_PROPERTY_QUERY q;
    union { STORAGE_DEVICE_DESCRIPTOR d; char b[1025]; } x;
    DWORD got = 0, at[2], i;
    size_t n = 0;
    memset(&q, 0, sizeof q);
    memset(&x, 0, sizeof x);
    q.PropertyId = StorageDeviceProperty;
    q.QueryType = PropertyStandardQuery;
    out[0] = 0;
    if (!disk_ioctl(disk, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &x, 1024, &got)) return;
    at[0] = x.d.VendorIdOffset;
    at[1] = x.d.ProductIdOffset;
    for (i = 0; i < 2; i++) {
        const char *c;
        size_t start = n;
        if (!at[i] || at[i] >= got) continue;
        if (n && n + 1 < cap) out[n++] = L' ';
        for (c = x.b + at[i]; *c && n + 1 < cap; c++)
            if (*c >= 32 && *c < 127 && (*c != ' ' || (n > start && out[n - 1] != L' '))) out[n++] = (wchar_t)*c;
        while (n && out[n - 1] == L' ') n--;
    }
    if (x.d.BusType == BusTypeUsb && n + 7 < cap) { wcscpy(out + n, L" (USB)"); n += 6; }
    out[n] = 0;
}

/* a partition that may be formatted, as offered to the user */
typedef struct {
    int disk;
    DWORD number;
    uint64_t len;
    const char *what;
    wchar_t letter, label[34], name[64];
} choice;

#define MAX_CHOICES 64

static void volume_label(source *s, choice *c)
{
    wchar_t root[] = L"A:\\";
    c->label[0] = 0;
    if (c->letter) {
        root[0] = c->letter;
        if (!GetVolumeInformationW(root, c->label, 33, NULL, NULL, NULL, NULL, 0)) c->label[0] = 0;
    } else if (!strncmp(c->what, "ext", 3)) {
        uint8_t sb[1024];
        int n;
        if (s->len < 2048 || raw_io(s, 1024, sb, sizeof sb, 0)) return;
        n = MultiByteToWideChar(CP_UTF8, 0, (const char *)sb + 0x78,
                                (int)strnlen((const char *)sb + 0x78, 16), c->label, 33);
        c->label[n] = 0;
    }
}

static int find_choices(choice *out)
{
    int disk, n = 0;
    DWORD i;
    for (disk = 0; disk < 32; disk++) {
        source s = {0};
        DRIVE_LAYOUT_INFORMATION_EX *l;
        s.h = open_disk(disk, 0, &s.sector, &s.disk_len);
        if (s.h == INVALID_HANDLE_VALUE) continue;
        if ((l = layout(s.h))) {
            for (i = 0; i < l->PartitionCount && n < MAX_CHOICES; i++) {
                PARTITION_INFORMATION_EX *p = &l->PartitionEntry[i];
                choice *c = &out[n];
                wchar_t letters[80], *at;
                if (!format_partition_range_valid(l, i, s.disk_len) || protected_partition(disk, p)) continue;
                s.base = (uint64_t)p->StartingOffset.QuadPart;
                s.len = (uint64_t)p->PartitionLength.QuadPart;
                c->disk = disk;
                c->number = p->PartitionNumber;
                c->len = s.len;
                c->what = contents(&s);
                drive_letters(disk, s.base, s.len, letters);
                for (at = letters; *at == L' '; at++) { }
                c->letter = *at ? *at : ext_letter(&s);
                volume_label(&s, c);
                disk_name(s.h, c->name, 64);
                n++;
            }
            free(l);
        }
        CloseHandle(s.h);
    }
    return n;
}

/* the one choice with this letter, or -1 */
static int by_letter(const choice *c, int n, wchar_t letter)
{
    int i, found = -1;
    for (i = 0; i < n; i++)
        if (c[i].letter == letter) {
            if (found >= 0) return -1;
            found = i;
        }
    return found;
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
                if (!letters[0]) {
                    wchar_t served = ext_letter(&s);
                    if (served) _snwprintf(letters, 79, L"  %c:", served);
                }
                wprintf(L"disk %d  partition %lu  %8.1f GB  %-22hs%-8ls%ls\n", disk, p->PartitionNumber,
                        s.len / 1e9, contents(&s), letters,
                        protected_partition(disk, p) ? L"  [protected]"
                        : whole_disk(p) ? L"  [can be formatted, no partition table]" : L"  [can be formatted]");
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
    int nlocks = 0, was_running, rc = 1, whole;
    PARTITION_INFORMATION_EX made;
    DWORD since;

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
    whole = whole_disk(p);
    if (whole) wprintf(L"\nDisk %d has no partition table: the file system fills the whole drive.\n%ls", disk,
                       type <= 4 ? L"A table with one Linux partition will be created.\n" : L"");
    else wprintf(L"\nDisk %d uses %ls; the partition starts at %llu MiB.\n", disk,
                 p->PartitionStyle == PARTITION_STYLE_MBR ? L"MBR" : L"GPT", (unsigned long long)(s.base >> 20));
    if (whole && type > 4 && !letters[0]) { wprintf(L"Give the drive a letter first.\n"); goto out; }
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
        since = GetTickCount();
        if (type <= 4 && whole) {
            uint64_t start, length;
            wprintf(L"Creating a partition table...\n");
            /* lock_volumes holds the whole drive, so its first sector may be written */
            if (make_partition_table(&s, &start, &length)) {
                wprintf(L"The partition table could not be written.\n");
                goto done;
            }
            while (nlocks) CloseHandle(locks[--nlocks]);
            memset(&made, 0, sizeof made);
            made.PartitionStyle = PARTITION_STYLE_MBR;
            made.StartingOffset.QuadPart = (LONGLONG)start;
            made.PartitionLength.QuadPart = (LONGLONG)length;
            made.Mbr.PartitionType = 0x83;
            p = &made;
            number = 1;
            s.base = start;
            s.len = length;
            disk_ioctl(s.h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &i);
            Sleep(2000);            /* Windows rereads the table */
            /* hold whatever volume Windows made for the new partition */
            {
                int tries;
                for (tries = 0; (nlocks = lock_volumes(disk, s.base, s.len, locks)) < 0 && tries < 10; tries++) Sleep(1000);
            }
            if (nlocks < 0 || !table_says(s.h, p, type)) {
                if (nlocks < 0) nlocks = 0;
                wprintf(L"Windows does not see the new partition. Unplug the drive, plug it in and format again.\n");
                goto done;
            }
        }
        if (type <= 4) {
            dev.read = dev_read; dev.write = dev_write; dev.flush = dev_flush; dev.ctx = &s;
            rc = wipe_signatures(&s) || efs_format(&dev, s.len, type, label) || !FlushFileBuffers(s.h);
            wprintf(rc ? L"Format failed.\n" : L"Formatted.\n");
            if (!rc && !is_linux(p)) {
                /* Windows denies the change while the volume is locked. */
                int typed;
                while (nlocks) CloseHandle(locks[--nlocks]);
                typed = !set_partition_type(&s, p, type);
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
            wchar_t letter = 0;
            const wchar_t *c;
            for (c = letters; whole && *c && !letter; c++) if (*c != L' ') letter = *c;
            while (nlocks) CloseHandle(locks[--nlocks]);
            stage(1, 4, L"setting the partition type", &since);
            /* The type goes first: if that fails, nothing has been lost. Between Windows
               types it hardly matters, so formatting goes on. */
            if (!whole && set_partition_type(&s, p, type) && !is_windows_data(p)) {
                wprintf(L"The partition type could not be changed. Nothing was erased.\n");
                goto done;
            }
            stage(2, 4, L"removing the old file system", &since);
            if (!whole) {       /* a whole drive keeps its volume only while it holds something */
                for (tries = 0; (nlocks = lock_volumes(disk, s.base, s.len, locks)) < 0 && tries < 10; tries++) Sleep(1000);
                if (nlocks < 0 || wipe_signatures(&s)) {
                    if (nlocks < 0) nlocks = 0;
                    wprintf(L"The old file system could not be removed.\n");
                    goto done;
                }
                while (nlocks) CloseHandle(locks[--nlocks]);
                disk_ioctl(s.h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &i);
            }
            stage(3, 4, L"creating the file system (Windows)", &since);
            rc = windows_format(disk, p, type, wide, letter) != 0;
            if (!rc) {
                stage(4, 4, L"assigning a drive letter", &since);
                if (!whole) assign_letter(disk, p);
            }
            wprintf(rc ? L"Format failed. Run the same command again to retry.\n" : L"Formatted.\n");
        }
    }
done:
    while (nlocks) CloseHandle(locks[--nlocks]);
    if (was_running) service_control(1);
out:
    free(l);
    CloseHandle(s.h);
    return rc;
}

/* one line from the user, without the line end; 0 if there is none or it does not fit */
static int ask(wchar_t *out, int cap)
{
    size_t n;
    if (!fgetws(out, cap, stdin)) return 0;
    n = wcscspn(out, L"\r\n");
    if (out[n]) out[n] = 0;
    else if (n == (size_t)cap - 1 && !feof(stdin)) {
        int ch;
        while ((ch = getwchar()) != L'\n' && ch != WEOF) { }
        wprintf(L"That entry is too long.\n");
        return 0;
    }
    return 1;
}

/* letter is the drive the user started from, or 0 to offer a list */
static int interactive_format(wchar_t letter)
{
    static choice c[MAX_CHOICES];
    wchar_t fs[64], label_w[64] = {0}, typed[16];
    char label[64] = {0};
    int type, label_bytes, i, n, pick = -1;
    size_t fs_len, label_len;
    n = find_choices(c);
    if (!n) { wprintf(L"There is no drive that can be formatted.\n"); return 1; }
    if (letter && (pick = by_letter(c, n, letter)) < 0)
        wprintf(L"Drive %c: cannot be formatted here. Choose another drive.\n", letter);
    if (pick < 0) {
        wprintf(L"Which drive do you want to format?\n\n"
                L" No.  Drive       Size  File system       Label             Disk\n");
        for (i = 0; i < n; i++) {
            wchar_t drive[3] = L"-";
            if (c[i].letter) { drive[0] = c[i].letter; drive[1] = L':'; drive[2] = 0; }
            wprintf(L"%3d   %-5ls %7.1f GB  %-18hs%-18ls%ls%lsdisk %d, partition %lu\n", i + 1, drive,
                    c[i].len / 1e9, c[i].what, c[i].label, c[i].name, c[i].name[0] ? L", " : L"",
                    c[i].disk, c[i].number);
        }
        wprintf(L"\nSystem and recovery partitions are not shown.\nNumber or drive letter (Enter to cancel): ");
        if (!ask(typed, 16)) return 1;
        pick = pick_number(typed, n) - 1;
        if (pick < 0 && drive_arg(typed)) pick = by_letter(c, n, drive_arg(typed));
        if (pick < 0) { wprintf(typed[0] ? L"That is not in the list.\n" : L"Cancelled.\n"); return 1; }
    }
    wprintf(L"\nSelected: %c%ls %.1f GB %hs %ls\n\n", c[pick].letter ? c[pick].letter : L'-',
            c[pick].letter ? L":" : L"", c[pick].len / 1e9, c[pick].what, c[pick].label);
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
    return do_format(c[pick].disk, c[pick].number, type, label, 0);
}

/* relaunches itself elevated in its own console window when needed */
static int list_or_format(int argc, wchar_t **argv)
{
    int format = 0, type = 0, disk = 0, i, yes = 0, endarg = argc, at = 4;
    char label[64] = {0};
    wchar_t *end;
    static wchar_t shown[3];
    wchar_t letter = argc >= 3 ? drive_arg(argv[2]) : 0;
    DWORD number = 0;
    if (letter) {
        /* Explorer passes "E:\"; the final backslash would upset the quoting when relaunching */
        shown[0] = letter;
        shown[1] = L':';
        argv[2] = shown;
        format = argc >= 4;
        at = 3;
    } else if (argc >= 3) {
        format = 1;
        if (argc < 5) return 1;
    }
    if (format) {
        if (endarg > at + 1 && !wcscmp(argv[endarg - 1], L"-y")) { yes = 1; endarg--; }
        if (endarg < at + 1 || endarg > at + 2) return 1;
        if (!letter) {
            disk = (int)wcstol(argv[2], &end, 10);
            if (*end || end == argv[2] || disk < 0 || disk > 31) return 1;
            number = wcstoul(argv[3], &end, 10);
            if (*end || !number) return 1;
        }
        type = parse_type(argv[at]);
        if (!type) return 1;
        if (endarg == at + 2) {
            int n = WideCharToMultiByte(CP_UTF8, 0, argv[at + 1], -1, label, sizeof label, NULL, NULL);
            if (!n || wcschr(argv[at + 1], L'"') || wcschr(argv[at + 1], L'\\')) {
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
        if (!wcscmp(argv[1], L"format")) return interactive_format(letter);
        list_partitions();
        return 0;
    }
    if (letter) {
        static choice c[MAX_CHOICES];
        int n = find_choices(c), pick = by_letter(c, n, letter);
        if (pick < 0) {
            wprintf(L"Drive %c: cannot be formatted. Run \"ExtWindows format\" to see which drives can.\n", letter);
            return 1;
        }
        disk = c[pick].disk;
        number = c[pick].number;
    }
    return do_format(disk, number, type, label, yes);
}
