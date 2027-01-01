/* ExtWindows - exposes ext2/3/4 partitions as Windows drive letters through WinFsp.
   SPDX-License-Identifier: GPL-3.0-or-later
   WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos
   https://github.com/winfsp/winfsp */
/* mingw shim for the MSVC-oriented WinFsp headers */
#include <assert.h>
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#undef _ReadWriteBarrier
#include <winfsp/winfsp.h>
#include <winioctl.h>
#include <dbt.h>
#include <sddl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <conio.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <wchar.h>
#include "efs.h"
#include "ext.h"
#include "efs_worker.h"
#include "broker_range.h"
#include "name_check.h"
#include "path_list.h"
#include "ext_version.h"
#include "mbr.h"
#include "pick.h"

#define EXTWINDOWS_VERSION "0.5.0"
#define EXTWINDOWS_RELEASES L"https://github.com/guidodehek/ExtWindows/releases"
#define SERVICE L"ExtWindows"
#define PIPE_NAME L"\\\\.\\pipe\\ExtWindows"
#define MAX_MOUNTS 24
/* what a permitted user needs on the control pipe: read and write, but not the right
   to create further instances of it (which GENERIC_WRITE would include) */
#define PIPE_CLIENT_ACCESS ((FILE_GENERIC_READ | FILE_GENERIC_WRITE) & ~FILE_CREATE_PIPE_INSTANCE)
#define PIPE_REQUEST_TIMEOUT_MS 2000
#define MAX_PARTS 64

/* Bound the time acknowledged writes can wait in the filesystem journal. */
#define JOURNAL_SYNC_INTERVAL_MS 5000u

/* ---- WinFsp, loaded from its install directory (never from the search path) ---- */

#define API_LIST(X) X(FspFileSystemCreate) X(FspFileSystemSetMountPoint) X(FspFileSystemStartDispatcher) \
    X(FspFileSystemStopDispatcher) X(FspFileSystemDelete) X(FspFileSystemAddDirInfo) \
    X(FspFileSystemGetOperationContext)
#define DECL(n) static __typeof__(n) *p_##n;
API_LIST(DECL)

static int load_winfsp(void)
{
    wchar_t dir[MAX_PATH], dll[MAX_PATH + 32];
    DWORD size = sizeof dir;
    HMODULE m;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WinFsp", L"InstallDir", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY,
                     NULL, dir, &size)) return -1;
    _snwprintf(dll, MAX_PATH + 31, L"%lsbin\\winfsp-x64.dll", dir);
    dll[MAX_PATH + 31] = 0;
    if (!(m = LoadLibraryW(dll))) return -1;
#define LOAD(n) if (!(p_##n = (__typeof__(n) *)(void *)GetProcAddress(m, #n))) return -1;
    API_LIST(LOAD)
    return 0;
}

static void logline(const wchar_t *fmt, ...);

/* Partitions are writable unless an administrator made them read-only. Those are listed
   here by file system UUID; only administrators can change HKLM. */
#define SETTINGS_KEY L"SOFTWARE\\ExtWindows"
#define READ_ONLY_KEY SETTINGS_KEY L"\\ReadOnly"

static void uuid_name(const uint8_t uuid[16], wchar_t out[33])
{
    int i;
    for (i = 0; i < 16; i++) _snwprintf(out + 2 * i, 3, L"%02x", uuid[i]);
    out[32] = 0;
}

static int marked_read_only(const uint8_t uuid[16])
{
    wchar_t name[33];
    DWORD value = 0, size = sizeof value;
    LONG r;
    uuid_name(uuid, name);
    r = RegGetValueW(HKEY_LOCAL_MACHINE, READ_ONLY_KEY, name, RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY,
                     NULL, &value, &size);
    /* if the setting exists but cannot be read, do not write */
    return r != ERROR_FILE_NOT_FOUND && !(r == ERROR_SUCCESS && value == 0);
}

/* needs elevation */
static int set_writing(const wchar_t *name, int allowed)
{
    HKEY key;
    DWORD one = 1;
    LONG r;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, READ_ONLY_KEY, 0, NULL, 0, KEY_SET_VALUE | KEY_WOW64_64KEY,
                        NULL, &key, NULL)) return -1;
    r = allowed ? RegDeleteValueW(key, name)
                : RegSetValueExW(key, name, 0, REG_DWORD, (const BYTE *)&one, sizeof one);
    RegCloseKey(key);
    return r == ERROR_SUCCESS || (allowed && r == ERROR_FILE_NOT_FOUND) ? 0 : -1;
}

static void logline(const wchar_t *fmt, ...)
{
    wchar_t path[MAX_PATH], *slash;
    SYSTEMTIME t;
    va_list ap;
    FILE *f;
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH - 16);
    va_start(ap, fmt);
    vfwprintf(stderr, fmt, ap); fputwc(L'\n', stderr);
    va_end(ap);
    if (!n || n >= MAX_PATH - 16 || !(slash = wcsrchr(path, L'\\'))) return;
    wcscpy(slash + 1, L"ExtWindows.log");
    if (!(f = _wfopen(path, L"a, ccs=UTF-8"))) return;
    GetLocalTime(&t);
    fwprintf(f, L"%04u-%02u-%02u %02u:%02u:%02u ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    va_start(ap, fmt);
    vfwprintf(f, fmt, ap); fputwc(L'\n', f);
    va_end(ap);
    fclose(f);
}

/* ---- disks ---- */

#define MAX_LOCKS 8
typedef struct {
    HANDLE h; uint32_t sector; uint64_t base, len, disk_len; int write_allowed;
    /* how long the drive itself takes, for the log */
    struct { uint64_t bytes, writes, write_us, slowest_us, flushes, flush_us; } spent;
} source;

/* Raw disk handles are opened for overlapped I/O. Every worker request is
 * partition-relative; even sector-rounded read/modify/write spans are kept
 * inside that partition, not just the logical byte range supplied by EFS. */
static int raw_transfer(HANDLE h, uint64_t off, void *buf, DWORD len, int write)
{
    OVERLAPPED ov;
    HANDLE event;
    DWORD got = 0, error;
    BOOL ok;
    memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!event) return -1;
    ov.hEvent = event;
    ok = write ? WriteFile(h, buf, len, &got, &ov) : ReadFile(h, buf, len, &got, &ov);
    if (!ok) {
        error = GetLastError();
        if (error == ERROR_IO_PENDING) {
            if (WaitForSingleObject(event, 60000) != WAIT_OBJECT_0) {
                CancelIoEx(h, &ov);
                GetOverlappedResult(h, &ov, &got, TRUE);
                CloseHandle(event);
                return -1;
            }
            if (!GetOverlappedResult(h, &ov, &got, FALSE)) {
                CloseHandle(event);
                return -1;
            }
        } else {
            CloseHandle(event);
            return -1;
        }
    }
    CloseHandle(event);
    return got == len ? 0 : -1;
}

static int raw_io(source *s, uint64_t off, void *buf, uint32_t len, int write)
{
    broker_io_span span;
    uint8_t *tmp;
    int ok = 1;
    if (!len) return 0;
    if (broker_io_range(s->base, s->len, s->disk_len, s->sector, off, len,
                        write, s->write_allowed, &span)) return -1;
    /* Independently cap the partition-derived span to the physical device. */
    if (!s->disk_len || span.disk_offset > s->disk_len
        || span.span > s->disk_len - span.disk_offset) return -1;
    if (!(tmp = (uint8_t *)VirtualAlloc(NULL, span.span, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) return -1;
    if (!write || span.buffer_offset || span.span != len)
        ok = !raw_transfer(s->h, span.disk_offset, tmp, span.span, 0);
    if (ok && write) {
        memcpy(tmp + span.buffer_offset, buf, len);
        ok = !raw_transfer(s->h, span.disk_offset, tmp, span.span, 1);
    } else if (ok) memcpy(buf, tmp + span.buffer_offset, len);
    VirtualFree(tmp, 0, MEM_RELEASE);
    return ok ? 0 : -1;
}

/* Read only the fixed ext superblock UUID field in the privileged broker.
 * This is not a filesystem parser; it provides an independent media identity
 * check that does not trust metadata returned by the worker. */
static int broker_read_uuid(source *s, uint8_t uuid[16])
{
    uint8_t sb[1024];
    if (!uuid || s->len < 2048 || raw_io(s, 1024, sb, sizeof sb, 0)
        || sb[0x38] != 0x53 || sb[0x39] != 0xEF) return -1;
    memcpy(uuid, sb + 0x68, 16);
    return 0;
}

/* Device-control queries use the same overlapped handle mode as raw I/O. */
static BOOL disk_ioctl(HANDLE h, DWORD code, void *in, DWORD in_len,
                       void *out, DWORD out_len, DWORD *transferred)
{
    OVERLAPPED ov;
    HANDLE event;
    DWORD got = 0, error;
    BOOL ok;
    event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!event) return FALSE;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = event;
    ok = DeviceIoControl(h, code, in, in_len, out, out_len, &got, &ov);
    if (!ok) {
        error = GetLastError();
        if (error != ERROR_IO_PENDING) { CloseHandle(event); return FALSE; }
        if (WaitForSingleObject(event, 120000) != WAIT_OBJECT_0) {
            CancelIoEx(h, &ov);
            GetOverlappedResult(h, &ov, &got, TRUE);
            CloseHandle(event);
            return FALSE;
        }
        if (!GetOverlappedResult(h, &ov, &got, FALSE)) {
            CloseHandle(event);
            return FALSE;
        }
    }
    CloseHandle(event);
    if (transferred) *transferred = got;
    return TRUE;
}

static int raw_read(void *ctx, uint64_t off, void *buf, uint32_t len) { return raw_io(ctx, off, buf, len, 0); }

static int dev_read(efs_dev *d, uint64_t off, void *buf, uint32_t len) { return raw_io(d->ctx, off, buf, len, 0); }
static int dev_write(efs_dev *d, uint64_t off, const void *buf, uint32_t len)
{
    if (raw_io(d->ctx, off, (void *)buf, len, 1)) { logline(L"write error %lu", GetLastError()); return -1; }
    return 0;
}
static int dev_flush(efs_dev *d) { return FlushFileBuffers(((source *)d->ctx)->h) ? 0 : -1; }

#define REPORT_EVERY (256u << 20)    /* bytes written between two log lines */

static uint64_t microseconds(void)
{
    LARGE_INTEGER now, per_second;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&per_second);
    return (uint64_t)((double)now.QuadPart * 1e6 / (double)per_second.QuadPart);
}

/* says how fast the drive took the data, so a slow copy can be put down to the drive or not */
static void report_writes(source *s)
{
    if (!s->spent.writes || !s->spent.write_us) return;
    logline(L"drive: wrote %.0f MiB in %llu requests, %.1f s (%.1f MB/s, slowest %llu ms); %llu flushes, %.1f s",
            s->spent.bytes / 1048576.0, (unsigned long long)s->spent.writes, s->spent.write_us / 1e6,
            (double)s->spent.bytes / (double)s->spent.write_us, (unsigned long long)(s->spent.slowest_us / 1000),
            (unsigned long long)s->spent.flushes, s->spent.flush_us / 1e6);
    memset(&s->spent, 0, sizeof s->spent);
}

/* All worker I/O is relative to m->src, whose base and length are fixed by
 * the broker's partition-layout scan. raw_io enforces those bounds. */
static int broker_disk_io(void *ctx, int operation, uint64_t off, void *buf, uint32_t len)
{
    source *s = (source *)ctx;
    if (operation == 0) return raw_io(s, off, buf, len, 0);
    if (operation == 1 || operation == 2) {
        uint64_t began = microseconds(), took;
        int rc = operation == 1 ? raw_io(s, off, buf, len, 1) : FlushFileBuffers(s->h) ? 0 : -1;
        took = microseconds() - began;
        if (operation == 2) {
            s->spent.flushes++;
            s->spent.flush_us += took;
        } else {
            s->spent.bytes += len;
            s->spent.writes++;
            s->spent.write_us += took;
            if (took > s->spent.slowest_us) s->spent.slowest_us = took;
            if (s->spent.bytes >= REPORT_EVERY) report_writes(s);
        }
        return rc;
    }
    return -1;
}

/* Windows refuses raw writes underneath a mounted volume, even a RAW one. Lock and dismount
   any volume lying over the partition and keep it that way while we use the area. */
static int lock_volumes(int disk, uint64_t base, uint64_t len, HANDLE *held)
{
    wchar_t name[MAX_PATH];
    HANDLE find = FindFirstVolumeW(name, MAX_PATH), h;
    int n = 0, ok = 1;
    if (find == INVALID_HANDLE_VALUE) return -1;
    do {
        union { VOLUME_DISK_EXTENTS v; BYTE b[sizeof(VOLUME_DISK_EXTENTS) + 16 * sizeof(DISK_EXTENT)]; } x;
        size_t l = wcslen(name);
        DWORD got, i;
        int over = 0;
        if (l && name[l - 1] == L'\\') name[l - 1] = 0;
        h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &x, sizeof x, &got, NULL))
            for (i = 0; i < x.v.NumberOfDiskExtents; i++) {
                const DISK_EXTENT *e = &x.v.Extents[i];
                if ((int)e->DiskNumber == disk && (uint64_t)e->StartingOffset.QuadPart < base + len
                    && (uint64_t)e->StartingOffset.QuadPart + e->ExtentLength.QuadPart > base) over = 1;
            }
        if (over && n < MAX_LOCKS
            && DeviceIoControl(h, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &got, NULL)
            && DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &got, NULL)) { held[n++] = h; continue; }
        if (over) ok = 0;
        CloseHandle(h);
    } while (FindNextVolumeW(find, name, MAX_PATH));
    FindVolumeClose(find);
    if (ok) return n;
    while (n) CloseHandle(held[--n]);
    return -1;
}

/* ---- one mounted volume ---- */

struct open_handle;
typedef struct {
    int used, seen, disk, nlocks, closing;
    volatile LONG open_handles;
    struct open_handle *open_files;
    uint64_t base;
    uint8_t uuid[16];
    source src;
    efs_remote worker;
    int writable, replayed, needs_sync, sync_error_logged;
    char why_ro[128];
    CRITICAL_SECTION lock;       /* protects WinFsp callback state */
    HANDLE locks[MAX_LOCKS];
    FSP_FILE_SYSTEM *fsp;
    wchar_t label[17], letter[3];
    wchar_t raw_letter[4], raw_volume[MAX_PATH];
} volume;

static volume mounts[MAX_MOUNTS];
static PSECURITY_DESCRIPTOR security[2];     /* read-only, writable */
static ULONG security_len[2];
static int allow_write = 1;

static CRITICAL_SECTION mounts_guard;

/* Remove only the drive-letter mount point belonging to this exact partition.
   The volume GUID/device remains present and is restored when the WinFsp mount ends. */
static void hide_raw_drive(volume *m)
{
    wchar_t name[MAX_PATH], paths[1024];
    HANDLE find = FindFirstVolumeW(name, MAX_PATH), h;
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        union { VOLUME_DISK_EXTENTS v; BYTE b[sizeof(VOLUME_DISK_EXTENTS) + 16 * sizeof(DISK_EXTENT)]; } x;
        DWORD got = 0, chars = 0, i;
        size_t n = wcslen(name);
        int match = 0;
        if (n && name[n - 1] == L'\\') name[n - 1] = 0;
        h = CreateFileW(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &x, sizeof x, &got, NULL))
            for (i = 0; i < x.v.NumberOfDiskExtents; i++)
                if (x.v.Extents[i].DiskNumber == (DWORD)m->disk
                    && (uint64_t)x.v.Extents[i].StartingOffset.QuadPart == m->base
                    && (uint64_t)x.v.Extents[i].ExtentLength.QuadPart == m->src.len) match = 1;
        CloseHandle(h);
        if (!match) continue;
        wcscat(name, L"\\");
        if (!GetVolumePathNamesForVolumeNameW(name, paths, sizeof paths / sizeof paths[0], &chars)) continue;
        for (i = 0; i < chars && paths[i]; i += (DWORD)wcslen(paths + i) + 1) {
            if (wcslen(paths + i) == 3 && paths[i + 1] == L':' && paths[i + 2] == L'\\') {
                if (DeleteVolumeMountPointW(paths + i)) {
                    wcsncpy(m->raw_letter, paths + i, 3); m->raw_letter[3] = 0;
                    wcsncpy(m->raw_volume, name, MAX_PATH - 1); m->raw_volume[MAX_PATH - 1] = 0;
                    logline(L"temporarily removed raw partition mount %ls", m->raw_letter);
                    FindVolumeClose(find);
                    return;
                } else logline(L"could not hide raw partition mount %ls (error %lu)", paths + i, GetLastError());
            }
        }
    } while (FindNextVolumeW(find, name, MAX_PATH));
    FindVolumeClose(find);
}

static void restore_raw_drive(volume *m)
{
    if (m->raw_letter[0] && m->raw_volume[0]) {
        wchar_t path[4] = { m->raw_letter[0], L':', L'\\', 0 };
        if (!SetVolumeMountPointW(path, m->raw_volume))
            logline(L"could not restore raw partition mount %ls (error %lu)", path, GetLastError());
        else logline(L"restored raw partition mount %ls", path);
    }
}

static UINT64 filetime(int64_t unix_time)
{
    uint64_t seconds;
    if (unix_time < -11644473600LL) return 0;
    if (unix_time > INT64_MAX - 11644473600LL) return UINT64_MAX;
    seconds = (uint64_t)(unix_time + 11644473600LL);
    if (seconds > UINT64_MAX / 10000000u) return UINT64_MAX;
    return seconds * 10000000u;
}

#define VOL(fs) ((volume *)(fs)->UserContext)

typedef struct open_handle {
    uint32_t ino, epoch; int locked, isdir; wchar_t *name; struct open_handle *next;
    int has_mtime; int64_t mtime;      /* a time set explicitly, to survive late cached writes */
} handle;

/* Called under the volume lock after (or immediately before) a filesystem mutation. */
static void mark_inode_modified(volume *m, uint32_t ino)
{
    (void)ino;
    m->needs_sync = 1;
}

/* Called with the volume lock held. Failed commits stay pending for a later retry. */
static int sync_pending(volume *m)
{
    if (!m->needs_sync) return 0;
    if (efs_remote_sync(&m->worker)) {
        if (!m->sync_error_logged)
            logline(L"%ls: could not save changes to disk", m->letter);
        m->sync_error_logged = 1;
        return -1;
    }
    m->needs_sync = 0;
    m->sync_error_logged = 0;
    return 0;
}
#define PIPE_PATH_CHARS 2048
typedef struct { DWORD result; wchar_t paths[PIPE_PATH_CHARS]; } pipe_reply;

static NTSTATUS status(int e)
{
    switch (e) {
    case EFS_OK: return STATUS_SUCCESS;
    case EFS_NOENT: return STATUS_OBJECT_NAME_NOT_FOUND;
    case EFS_NOPATH: return STATUS_OBJECT_PATH_NOT_FOUND;
    case EFS_EXIST: return STATUS_OBJECT_NAME_COLLISION;
    case EFS_NOTEMPTY: return STATUS_DIRECTORY_NOT_EMPTY;
    case EFS_NOSPACE: return STATUS_DISK_FULL;
    case EFS_RDONLY: return STATUS_MEDIA_WRITE_PROTECTED;
    case EFS_DENIED: return STATUS_ACCESS_DENIED;
    case EFS_NAMEBAD: return STATUS_OBJECT_NAME_INVALID;
    default: return STATUS_DISK_CORRUPT_ERROR;
    }
}

static int info_from_stat(uint32_t ino, const efs_stat *st, FSP_FSCTL_FILE_INFO *fi)
{
    memset(fi, 0, sizeof *fi);
    fi->FileAttributes = LINUX_S_ISDIR(st->mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    if (LINUX_S_ISREG(st->mode)) fi->FileSize = st->size;
    if (fi->FileSize > UINT64_MAX - 4095) return EFS_IO;
    fi->AllocationSize = (fi->FileSize + 4095) / 4096 * 4096;
    fi->CreationTime = fi->LastAccessTime = fi->LastWriteTime = fi->ChangeTime = filetime(st->mtime);
    fi->IndexNumber = ino;
    return EFS_OK;
}

/* Data a program writes is not held back in Windows' cache: otherwise a copy to a slow drive
   looks finished long before it is, and then hangs while the file is closed. What is only
   read stays cached. */
static void write_uncached(UINT32 access)
{
    if (access & (FILE_WRITE_DATA | FILE_APPEND_DATA))
        p_FspFileSystemGetOperationContext()->Response->Rsp.Create.Opened.DisableCache = 1;
}

static int info(volume *m, uint32_t ino, FSP_FSCTL_FILE_INFO *fi)
{
    efs_stat st;
    if (efs_remote_getattr(&m->worker, ino, &st)) return EFS_IO;
    return info_from_stat(ino, &st, fi);
}

static int lookup(volume *m, const wchar_t *name, efs_node *n)
{
    return efs_remote_lookup(&m->worker, (const u16 *)name, wcslen(name), n);
}

static handle *new_handle(volume *m, const efs_node *n, const wchar_t *name)
{
    handle *h = calloc(1, sizeof *h);
    efs_stat st;
    int locked;
    uint32_t epoch;
    if (!h || efs_remote_getattr(&m->worker, n->ino, &st)
        || efs_remote_epoch(&m->worker, n->ino, &epoch)
        || efs_remote_locked(&m->worker, n, &locked)) { free(h); return NULL; }
    h->name = _wcsdup(name);
    if (!h->name) { free(h); return NULL; }
    h->ino = n->ino;
    h->epoch = epoch;
    h->isdir = LINUX_S_ISDIR(st.mode);
    h->locked = locked;
    return h;
}

/* the file behind this handle has been deleted and its inode may be in use again */
static int stale(volume *m, const handle *h)
{
    uint32_t epoch;
    return efs_remote_epoch(&m->worker, h->ino, &epoch) || h->epoch != epoch;
}

static NTSTATUS copy_security(volume *m, PSECURITY_DESCRIPTOR out, SIZE_T *size)
{
    int w = m->writable;
    if (!size) return STATUS_SUCCESS;
    if (*size < security_len[w]) { *size = security_len[w]; return STATUS_BUFFER_OVERFLOW; }
    *size = security_len[w];
    if (out) memcpy(out, security[w], security_len[w]);
    return STATUS_SUCCESS;
}

#define ENTER(m) EnterCriticalSection(&(m)->lock)
#define LEAVE(m) LeaveCriticalSection(&(m)->lock)

static NTSTATUS op_volume_info(FSP_FILE_SYSTEM *fs, FSP_FSCTL_VOLUME_INFO *vi)
{
    volume *m = VOL(fs);
    size_t n = wcslen(m->label);
    uint64_t total = 0, avail = 0;
    ENTER(m);
    if (efs_remote_space(&m->worker, &total, &avail) || !total || avail > total) {
        LEAVE(m);
        return STATUS_DISK_CORRUPT_ERROR;
    }
    LEAVE(m);
    vi->TotalSize = total;
    vi->FreeSize = avail;
    vi->VolumeLabelLength = (UINT16)(n * sizeof(WCHAR));
    memcpy(vi->VolumeLabel, m->label, n * sizeof(WCHAR));
    return STATUS_SUCCESS;
}

static NTSTATUS op_security_by_name(FSP_FILE_SYSTEM *fs, PWSTR name, PUINT32 attr,
                                    PSECURITY_DESCRIPTOR sd, SIZE_T *size)
{
    volume *m = VOL(fs);
    efs_node n;
    FSP_FSCTL_FILE_INFO fi;
    int r;
    ENTER(m);
    r = lookup(m, name, &n);
    if (!r) r = info(m, n.ino, &fi);
    LEAVE(m);
    if (r) return status(r);
    if (attr) *attr = fi.FileAttributes;
    return copy_security(m, sd, size);
}

static NTSTATUS op_open(FSP_FILE_SYSTEM *fs, PWSTR name, UINT32 options, UINT32 access,
                        PVOID *ctx, FSP_FSCTL_FILE_INFO *fi)
{
    volume *m = VOL(fs);
    efs_node n;
    handle *h = NULL;
    int r;
    (void)options;
    ENTER(m);
    r = m->closing ? EFS_DENIED : lookup(m, name, &n);
    if (!r && (!(h = new_handle(m, &n, name)) || info(m, n.ino, fi))) r = EFS_IO;
    if (!r) { h->next = m->open_files; m->open_files = h; InterlockedIncrement(&m->open_handles); }
    LEAVE(m);
    if (r) { if (h) free(h->name); free(h); return status(r); }
    *ctx = h;
    write_uncached(access);
    return STATUS_SUCCESS;
}

static NTSTATUS op_create(FSP_FILE_SYSTEM *fs, PWSTR name, UINT32 options, UINT32 access, UINT32 attr,
                          PSECURITY_DESCRIPTOR sd, UINT64 alloc, PVOID *ctx, FSP_FSCTL_FILE_INFO *fi)
{
    volume *m = VOL(fs);
    efs_node n;
    handle *h = NULL;
    int r;
    (void)attr; (void)sd; (void)alloc;
    ENTER(m);
    if (m->closing) r = EFS_DENIED;
    else {
        m->needs_sync = 1;       /* creation can change directory and inode metadata */
        r = efs_remote_create(&m->worker, (const u16 *)name, wcslen(name), (options & FILE_DIRECTORY_FILE) != 0, &n);
    }
    if (!r && (!(h = new_handle(m, &n, name)) || info(m, n.ino, fi))) r = EFS_IO;
    if (!r) { h->next = m->open_files; m->open_files = h; InterlockedIncrement(&m->open_handles); }
    LEAVE(m);
    if (r) { if (h) free(h->name); free(h); return status(r); }
    *ctx = h;
    write_uncached(access);
    return STATUS_SUCCESS;
}

static NTSTATUS op_overwrite(FSP_FILE_SYSTEM *fs, PVOID ctx, UINT32 attr, BOOLEAN replace,
                             UINT64 alloc, FSP_FSCTL_FILE_INFO *fi)
{
    volume *m = VOL(fs);
    handle *h = ctx;
    int r;
    (void)attr; (void)replace; (void)alloc;
    ENTER(m);
    r = h->locked || stale(m, h) ? EFS_DENIED : EFS_OK;
    if (!r) { mark_inode_modified(m, h->ino); r = efs_remote_truncate(&m->worker, h->ino, 0); }
    if (!r) r = info(m, h->ino, fi);
    LEAVE(m);
    return status(r);
}

/* Windows asks for deletion when the last handle of a doomed file is cleaned up. */
static VOID op_cleanup(FSP_FILE_SYSTEM *fs, PVOID ctx, PWSTR name, ULONG flags)
{
    volume *m = VOL(fs);
    handle *h = (handle *)ctx;
    ENTER(m);
    if ((flags & FspCleanupDelete) && name) {
        int r;
        if (h) mark_inode_modified(m, h->ino);
        else m->needs_sync = 1;
        r = efs_remote_remove(&m->worker, (const u16 *)name, wcslen(name));
        if (r) logline(L"%ls: delete of %ls failed (%d)", m->letter, name, r);
    }
    LEAVE(m);
}

static VOID op_close(FSP_FILE_SYSTEM *fs, PVOID ctx)
{
    volume *m = VOL(fs);
    handle *h = ctx, **p;
    if (!h) return;
    ENTER(m);
    for (p = (handle **)&m->open_files; *p && *p != h; p = &(*p)->next) { }
    if (*p == h) { *p = h->next; InterlockedDecrement(&m->open_handles); }
    {   /* last handle of this file: give back space it was promised and never used */
        handle *other = (handle *)m->open_files;
        while (other && other->ino != h->ino) other = other->next;
        if (!other && !h->isdir && m->writable)
            (void)efs_remote_release(&m->worker, h->ino);
        /* Do not commit here: Explorer closes every file after copying it.
           The service batches metadata commits on its timer and on explicit flush,
           avoiding one expensive journal transaction per small file. */
    }
    LEAVE(m);
    free(h->name);
    free(h);
}

static NTSTATUS op_read(FSP_FILE_SYSTEM *fs, PVOID ctx, PVOID buf, UINT64 off, ULONG len, PULONG done)
{
    volume *m = VOL(fs);
    handle *h = ctx;
    uint32_t got = 0;
    int r;
    ENTER(m);
    r = stale(m, h) ? EFS_DENIED : efs_remote_read(&m->worker, h->ino, off, buf, len, &got);
    LEAVE(m);
    if (r) return status(r);
    if (!got && len) return STATUS_END_OF_FILE;
    *done = got;
    return STATUS_SUCCESS;
}

static NTSTATUS op_write(FSP_FILE_SYSTEM *fs, PVOID ctx, PVOID buf, UINT64 off, ULONG len,
                         BOOLEAN to_end, BOOLEAN constrained, PULONG done, FSP_FSCTL_FILE_INFO *fi)
{
    volume *m = VOL(fs);
    handle *h = ctx;
    efs_stat st;
    int r;
    ENTER(m);
    r = h->locked || stale(m, h) ? EFS_DENIED : efs_remote_getattr(&m->worker, h->ino, &st);
    if (!r) {
        if (to_end) off = st.size;
        if (constrained) {            /* paging I/O may not grow the file */
            if (off >= st.size) len = 0;
            else if (len > st.size - off) len = (ULONG)(st.size - off);
        }
        if (len) mark_inode_modified(m, h->ino);   /* retain retry state if a multi-chunk write fails part way */
        r = efs_remote_write(&m->worker, h->ino, off, buf, len);
    }
    if (!r && len) {
        /* Cached data reaches us after the program may have set the file's time, as
           copying does. Put that time back; a direct write moves on from it. */
        handle *o;
        const handle *pinned = NULL;
        for (o = (handle *)m->open_files; o; o = o->next) {
            if (o->ino != h->ino) continue;
            if (!constrained) o->has_mtime = 0;
            else if (o->has_mtime) pinned = o;
        }
        if (pinned) r = efs_remote_set_mtime(&m->worker, h->ino, pinned->mtime);
    }
    if (!r) { *done = len; r = info(m, h->ino, fi); }
    LEAVE(m);
    return status(r);
}

static NTSTATUS op_flush(FSP_FILE_SYSTEM *fs, PVOID ctx, FSP_FSCTL_FILE_INFO *fi)
{
    volume *m = VOL(fs);
    handle *h = ctx;
    int r;
    ENTER(m);
    r = efs_remote_sync(&m->worker);
    if (!r) { m->needs_sync = 0; m->sync_error_logged = 0; }
    if (!r && h) r = stale(m, h) ? EFS_DENIED : info(m, h->ino, fi);
    LEAVE(m);
    return status(r);
}

static NTSTATUS op_file_info(FSP_FILE_SYSTEM *fs, PVOID ctx, FSP_FSCTL_FILE_INFO *fi)
{
    volume *m = VOL(fs);
    handle *h = ctx;
    int r;
    ENTER(m); r = stale(m, h) ? EFS_DENIED : info(m, h->ino, fi); LEAVE(m);
    return status(r);
}

/* Only the modification time is stored; attributes have no ext equivalent. */
static NTSTATUS op_basic_info(FSP_FILE_SYSTEM *fs, PVOID ctx, UINT32 attr, UINT64 created, UINT64 accessed,
                              UINT64 written, UINT64 change, FSP_FSCTL_FILE_INFO *fi)
{
    volume *m = VOL(fs);
    handle *h = ctx;
    int r = EFS_OK;
    (void)attr; (void)created; (void)accessed; (void)change;
    ENTER(m);
    if (stale(m, h)) r = EFS_DENIED;
    else if (written && !h->locked) {
        int64_t t = (int64_t)(written / 10000000u) - 11644473600LL;
        handle *o;
        mark_inode_modified(m, h->ino);
        r = efs_remote_set_mtime(&m->worker, h->ino, t);
        if (!r) {
            for (o = (handle *)m->open_files; o; o = o->next)
                if (o->ino == h->ino) { o->has_mtime = 1; o->mtime = t; }
        }
    }
    if (!r) r = info(m, h->ino, fi);
    LEAVE(m);
    return status(r);
}

static NTSTATUS op_file_size(FSP_FILE_SYSTEM *fs, PVOID ctx, UINT64 size, BOOLEAN allocation,
                             FSP_FSCTL_FILE_INFO *fi)
{
    volume *m = VOL(fs);
    handle *h = ctx;
    efs_stat st;
    int r;
    ENTER(m);
    r = stale(m, h) ? EFS_DENIED : efs_remote_getattr(&m->worker, h->ino, &st);
    if (!r && (allocation ? size < st.size : size != st.size)) {
        if (h->locked) r = EFS_DENIED;
        else {
            mark_inode_modified(m, h->ino);
            r = efs_remote_truncate(&m->worker, h->ino, size);
        }
    }
    if (!r) r = info(m, h->ino, fi);
    LEAVE(m);
    return status(r);
}

static NTSTATUS op_can_delete(FSP_FILE_SYSTEM *fs, PVOID ctx, PWSTR name)
{
    volume *m = VOL(fs);
    efs_node n;
    int r;
    (void)ctx;
    ENTER(m);
    r = lookup(m, name, &n);
    if (!r) r = efs_remote_can_remove(&m->worker, &n);
    LEAVE(m);
    return status(r);
}

static NTSTATUS op_rename(FSP_FILE_SYSTEM *fs, PVOID ctx, PWSTR from, PWSTR to, BOOLEAN replace)
{
    volume *m = VOL(fs);
    int r;
    (void)ctx;
    ENTER(m);
    m->needs_sync = 1;
    r = efs_remote_rename(&m->worker, (const u16 *)from, wcslen(from), (const u16 *)to, wcslen(to), replace);
    LEAVE(m);
    return status(r);
}

static NTSTATUS op_security(FSP_FILE_SYSTEM *fs, PVOID ctx, PSECURITY_DESCRIPTOR sd, SIZE_T *size)
{
    (void)ctx;
    return copy_security(VOL(fs), sd, size);
}

static NTSTATUS op_read_dir(FSP_FILE_SYSTEM *fs, PVOID ctx, PWSTR pattern, PWSTR marker,
                            PVOID buf, ULONG len, PULONG done)
{
    volume *m = VOL(fs);
    handle *h = ctx;
    efs_worker_dir page;
    union { FSP_FSCTL_DIR_INFO d; UINT8 b[sizeof(FSP_FSCTL_DIR_INFO) + EFS_NAME * sizeof(WCHAR)]; } e;
    uint32_t i;
    int r;
    (void)pattern;

    ENTER(m);
    if (stale(m, h)) { LEAVE(m); return STATUS_DISK_CORRUPT_ERROR; }
    r = efs_remote_dir_page(&m->worker, h->ino, (const u16 *)marker,
                            marker ? wcslen(marker) : 0, &page);
    if (r) { LEAVE(m); return STATUS_DISK_CORRUPT_ERROR; }
    for (i = 0; i < page.count; i++) {
        size_t n = page.entry[i].name_len;
        if (n >= EFS_NAME || !broker_name_ok((const uint16_t *)page.entry[i].name, n)) continue;
        memset(&e, 0, sizeof e);
        if (info_from_stat(page.entry[i].ino, &page.entry[i].st, &e.d.FileInfo)) continue;
        e.d.Size = (UINT16)(sizeof(FSP_FSCTL_DIR_INFO) + n * sizeof(WCHAR));
        memcpy(e.d.FileNameBuf, page.entry[i].name, n * sizeof(WCHAR));
        if (!p_FspFileSystemAddDirInfo(&e.d, buf, len, done)) goto full;
    }
    if (!page.more) p_FspFileSystemAddDirInfo(NULL, buf, len, done);
full:
    LEAVE(m);
    return STATUS_SUCCESS;
}

static FSP_FILE_SYSTEM_INTERFACE ops = {
    .GetVolumeInfo = op_volume_info, .GetSecurityByName = op_security_by_name,
    .Create = op_create, .Open = op_open, .Overwrite = op_overwrite, .Cleanup = op_cleanup, .Close = op_close,
    .Read = op_read, .Write = op_write, .Flush = op_flush, .GetFileInfo = op_file_info,
    .SetBasicInfo = op_basic_info, .SetFileSize = op_file_size, .CanDelete = op_can_delete,
    .Rename = op_rename, .GetSecurity = op_security, .ReadDirectory = op_read_dir,
};

/* Has Windows write out everything it still caches for this volume. */
static void flush_cached(const volume *m)
{
    wchar_t path[8];
    HANDLE h;
    _snwprintf(path, 8, L"\\\\.\\%ls", m->letter);
    path[7] = 0;
    h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE || !FlushFileBuffers(h))
        logline(L"%ls: cached data could not be flushed (error %lu)", m->letter, GetLastError());
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

/* Open folders, such as an Explorer window showing the drive, hold nothing unsaved and do
   not stand in the way of unmounting. Open files do. Call with the volume entered. */
static int files_open(const volume *m)
{
    const handle *h;
    for (h = (const handle *)m->open_files; h; h = h->next) if (!h->isdir) return 1;
    return 0;
}

static int unmount(volume *m, int force)
{
    if (!m->used) return 0;
    ENTER(m);
    m->closing = 1;
    if (!force && files_open(m)) {
        m->closing = 0;
        LEAVE(m);
        logline(L"%ls: unmount refused because files are still open", m->letter);
        return -1;
    }
    LEAVE(m);
    logline(L"unmounting %ls", m->letter);
    if (m->writable) flush_cached(m);      /* while Windows can still hand the data over */
    /* Stop and drain callbacks before the final sync so no late write can follow it. */
    p_FspFileSystemStopDispatcher(m->fsp);
    p_FspFileSystemDelete(m->fsp);
    ENTER(m);
    if (efs_remote_sync(&m->worker))
        logline(L"%ls: final flush failed; journal recovery may be needed on next mount", m->letter);
    report_writes(&m->src);
    LEAVE(m);
    {   /* the dispatcher is gone, so these will never be closed by Windows */
        handle *h = (handle *)m->open_files;
        while (h) {
            handle *next = h->next;
            free(h->name);
            free(h);
            h = next;
        }
        m->open_files = NULL;
        m->open_handles = 0;
    }
    {
        uint8_t uuid[16];
        if (broker_read_uuid(&m->src, uuid) || memcmp(uuid, m->uuid, 16)) {
            logline(L"the partition changed or is gone; nothing more is written to it");
            m->src.write_allowed = 0;
            ENTER(m);
            (void)efs_remote_set_write_failed(&m->worker);
            LEAVE(m);
        }
    }
    /* The worker performs efs_close and is gone before the broker releases its disk handle. */
    efs_remote_stop(&m->worker);
    while (m->nlocks) CloseHandle(m->locks[--m->nlocks]);
    CloseHandle(m->src.h);
    restore_raw_drive(m);
    DeleteCriticalSection(&m->lock);
    memset(m, 0, sizeof *m);
    return 0;
}

/* Takes ownership of src.h on success. wanted is "X:" or NULL for the first free letter. */
static int mount(const source *src, int disk, const wchar_t *wanted, int write)
{
    FSP_FSCTL_VOLUME_PARAMS p;
    volume *m = NULL;
    efs_worker_meta meta;
    uint32_t serial;
    uint8_t broker_uuid[16];
    DWORD drives = GetLogicalDrives();
    int i, letter, volume_lock_initialized = 0, rc;
    NTSTATUS r;

    if (!src->len || !src->disk_len || src->base > src->disk_len
        || src->len > src->disk_len - src->base
        || src->base % src->sector || src->len % src->sector) return -1;
    for (i = 0; i < MAX_MOUNTS && !m; i++) if (!mounts[i].used) m = &mounts[i];
    if (!m) return -1;
    memset(m, 0, sizeof *m);
    m->src = *src; m->src.write_allowed = 0; m->disk = disk; m->base = src->base;
    if (disk >= 0) hide_raw_drive(m);
    if (write && disk >= 0 && (broker_read_uuid(&m->src, broker_uuid) || marked_read_only(broker_uuid))) {
        write = 0;
        logline(L"disk %d: mounting read-only as set by an administrator "
                L"(\"ExtWindows allow-write <X:>\" undoes that)", disk);
    }
    if (write && disk >= 0) {
        m->nlocks = lock_volumes(disk, src->base, src->len, m->locks);
        if (m->nlocks < 0) {
            m->nlocks = 0; write = 0;
            logline(L"disk %d: another program holds the volume, mounting read-only", disk);
        }
    }
    /* The broker, not the worker, decides whether writes are permitted. */
    m->src.write_allowed = write;

    /* The filesystem parser runs only in the restricted worker. The broker
       passes it a pipe-backed efs_dev; no physical-disk HANDLE is inherited. */
    if (efs_remote_start(&m->worker, broker_disk_io, &m->src)) {
        logline(L"disk %d: could not start the restricted filesystem worker", disk);
        goto unlock;
    }
    memset(&meta, 0, sizeof meta);
    rc = efs_remote_open(&m->worker, write, &meta);
    if (rc != EFS_OK || (meta.writable != 0 && meta.writable != 1)
        || (meta.replayed != 0 && meta.replayed != 1)
        || broker_read_uuid(&m->src, broker_uuid)
        || memcmp(meta.uuid, broker_uuid, sizeof broker_uuid)) {
        logline(L"disk %d offset %llu: unsupported, damaged or invalid worker response (result %d)",
                disk, (unsigned long long)src->base, rc);
        goto worker_fail;
    }
    meta.why_ro[sizeof meta.why_ro - 1] = 0;
    meta.label[sizeof meta.label - 1] = 0;
    m->src.write_allowed = m->src.write_allowed && meta.writable;
    m->writable = m->src.write_allowed;
    m->replayed = meta.replayed;
    memcpy(m->uuid, broker_uuid, sizeof m->uuid);
    if (m->replayed) logline(L"disk %d: completed the changes that were interrupted last time", disk);
    if (write && !m->writable)
        logline(L"disk %d: mounting read-only, the volume %hs", disk, meta.why_ro);
    memcpy(&serial, m->uuid, sizeof serial);
    MultiByteToWideChar(CP_UTF8, 0, meta.label, (int)strnlen(meta.label, 16), m->label, 16);
    m->label[16] = 0;

    memset(&p, 0, sizeof p);
    p.Version = sizeof p;
    p.SectorSize = 4096;
    p.SectorsPerAllocationUnit = 1;
    p.MaxComponentLength = 255;
    p.VolumeSerialNumber = serial;
    /* An endless timeout enables Windows' file cache. A closed file is flushed before the close completes. */
    p.FileInfoTimeout = (UINT32)-1;
    p.FlushAndPurgeOnCleanup = 1;
    p.VolumeInfoTimeoutValid = 1;          /* free space must not be cached for ever */
    p.VolumeInfoTimeout = 1000;
    p.CaseSensitiveSearch = 1;
    p.CasePreservedNames = 1;
    p.UnicodeOnDisk = 1;
    p.PersistentAcls = 1;
    p.ReadOnlyVolume = !m->writable;
    p.PostCleanupWhenModifiedOnly = 1;
    p.UmFileContextIsUserContext2 = 1;     /* op_open allocates per handle */
    {   /* what Explorer shows under Properties */
        uint8_t sb[1024];
        const char *version = raw_io(&m->src, 1024, sb, sizeof sb, 0) ? "ext" : ext_version(sb);
        int k;
        for (k = 0; k < 15 && version[k]; k++) p.FileSystemName[k] = (WCHAR)version[k];
        p.FileSystemName[k] = 0;
    }

    InitializeCriticalSection(&m->lock);
    volume_lock_initialized = 1;
    r = p_FspFileSystemCreate((PWSTR)L"" FSP_FSCTL_DISK_DEVICE_NAME, &p, &ops, &m->fsp);
    if (!NT_SUCCESS(r)) { logline(L"WinFsp create failed: 0x%08lx", (unsigned long)r); goto fail; }
    m->fsp->UserContext = m;
    if (wanted) {
        wcsncpy(m->letter, wanted, 2);
        r = p_FspFileSystemSetMountPoint(m->fsp, m->letter);
    } else {
        r = STATUS_OBJECT_NAME_COLLISION;
        for (letter = 'L'; letter <= 'Z' && !NT_SUCCESS(r); letter++) {
            if (drives & (1u << (letter - 'A'))) continue;
            m->letter[0] = (wchar_t)letter; m->letter[1] = L':';
            r = p_FspFileSystemSetMountPoint(m->fsp, m->letter);
        }
    }
    if (NT_SUCCESS(r)) r = p_FspFileSystemStartDispatcher(m->fsp, 0);
    if (!NT_SUCCESS(r)) {
        logline(L"mount failed: 0x%08lx", (unsigned long)r);
        if (m->fsp) p_FspFileSystemDelete(m->fsp);
        goto fail;
    }
    m->used = m->seen = 1;
    logline(L"mounted disk %d offset %llu as %ls (%ls)", disk, (unsigned long long)src->base, m->letter,
            m->writable ? L"read-write" : L"read-only");
    return 0;
fail:
    efs_remote_stop(&m->worker);
    if (volume_lock_initialized) DeleteCriticalSection(&m->lock);
    goto unlock;
worker_fail:
    efs_remote_stop(&m->worker);
unlock:
    while (m->nlocks) CloseHandle(m->locks[--m->nlocks]);
    restore_raw_drive(m);
    return -1;
}

static void sync_all(void)
{
    int i;
    for (i = 0; i < MAX_MOUNTS; i++) {
        volume *m = &mounts[i];
        if (!m->used) continue;
        ENTER(m);
        (void)sync_pending(m);
        LEAVE(m);
    }
}

static HANDLE open_disk(int disk, int write, uint32_t *sector, uint64_t *disk_len)
{
    wchar_t path[64];
    DISK_GEOMETRY geo;
    GET_LENGTH_INFORMATION length;
    DWORD got;
    HANDLE h;
    _snwprintf(path, 64, L"\\\\.\\PhysicalDrive%d", disk);
    h = CreateFileW(path, write ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                    /* nothing is held back by Windows; raw_io already uses whole sectors */
                    FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, NULL);
    *sector = 0;
    *disk_len = 0;
    if (h == INVALID_HANDLE_VALUE) return h;
    if (!disk_ioctl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &geo, sizeof geo, &got)
        || geo.BytesPerSector < 512 || geo.BytesPerSector > 4096
        || !disk_ioctl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length, sizeof length, &got)
        || length.Length.QuadPart <= 0) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    *sector = geo.BytesPerSector;
    *disk_len = (uint64_t)length.Length.QuadPart;
    return h;
}

static const GUID linux_partition_guid =
    {0x0fc63daf, 0x8483, 0x4772, {0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4}};

/* Partition-table interpretation is performed by Windows. The parser worker
 * is given one Linux-typed partition at a time, never an entire physical disk. */
static int linux_partition(const PARTITION_INFORMATION_EX *p)
{
    if (p->PartitionStyle == PARTITION_STYLE_MBR) return p->Mbr.PartitionType == 0x83;
    return p->PartitionStyle == PARTITION_STYLE_GPT
        && IsEqualGUID(&p->Gpt.PartitionType, &linux_partition_guid);
}

/* The extended MBR entry is a container for logical partitions, not a
 * separately addressable partition extent; overlap checks exempt this entry. */
static int extended_partition(const PARTITION_INFORMATION_EX *p)
{
    return p->PartitionStyle == PARTITION_STYLE_MBR
        && (p->Mbr.PartitionType == 0x05 || p->Mbr.PartitionType == 0x0F
            || p->Mbr.PartitionType == 0x85);
}

static int scan_linux_partitions(HANDLE disk, uint64_t disk_len, ext_vol *out, int max)
{
    const DWORD capacity = 256;
    DWORD bytes = (DWORD)(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)
                          + capacity * sizeof(PARTITION_INFORMATION_EX));
    DRIVE_LAYOUT_INFORMATION_EX *layout = (DRIVE_LAYOUT_INFORMATION_EX *)malloc(bytes);
    uint64_t starts[256], ends[256];
    BYTE valid[256] = {0};
    DWORD got = 0, i, j;
    int count = 0;
    if (!layout || !disk_len) { free(layout); return 0; }
    if (!disk_ioctl(disk, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0,
                    layout, bytes, &got)
        || got < offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)
        || layout->PartitionCount > capacity
        || layout->PartitionCount >
           (got - offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)) / sizeof(PARTITION_INFORMATION_EX)) {
        free(layout);
        return 0;
    }

    /* Validate every partition extent against the real device size before
       considering any Linux candidate. An invalid layout fails closed. */
    for (i = 0; i < layout->PartitionCount; i++) {
        const PARTITION_INFORMATION_EX *p = &layout->PartitionEntry[i];
        uint64_t off, len;
        if (!p->PartitionNumber) continue;
        if (p->StartingOffset.QuadPart < 0 || p->PartitionLength.QuadPart <= 0) {
            free(layout);
            return 0;
        }
        off = (uint64_t)p->StartingOffset.QuadPart;
        len = (uint64_t)p->PartitionLength.QuadPart;
        if (off > disk_len || len > disk_len - off) {
            free(layout);
            return 0;
        }
        starts[i] = off;
        ends[i] = off + len;
        valid[i] = 1;
    }

    for (i = 0; i < layout->PartitionCount && count < max; i++) {
        const PARTITION_INFORMATION_EX *p = &layout->PartitionEntry[i];
        int overlap = 0;
        if (!valid[i] || !linux_partition(p)) continue;
        /* Never give a worker an extent aliased by another partition entry. */
        for (j = 0; j < layout->PartitionCount; j++)
            if (i != j && valid[j] && !extended_partition(&layout->PartitionEntry[j])
                && starts[i] < ends[j] && starts[j] < ends[i]) {
                overlap = 1;
                break;
            }
        if (overlap) continue;
        memset(&out[count], 0, sizeof out[count]);
        out[count].off = starts[i];
        out[count].len = ends[i] - starts[i];
        out[count].part = (int)p->PartitionNumber;
        count++;
    }
    free(layout);
    return count;
}

/* Discover Linux-typed partitions without reading their filesystem metadata in
 * the privileged service. All ext superblock and libext2fs parsing happens in
 * the isolated worker after a partition-bounded pipe has been established. */
static void rescan(void)
{
    static ext_vol found[MAX_PARTS];
    int disk, i, k, n;

    for (i = 0; i < MAX_MOUNTS; i++) mounts[i].seen = 0;
    for (disk = 0; disk < 32; disk++) {
        source whole = {0};
        int can_write = allow_write;
        whole.h = open_disk(disk, can_write, &whole.sector, &whole.disk_len);
        if (whole.h == INVALID_HANDLE_VALUE && can_write) {
            can_write = 0;
            whole.h = open_disk(disk, 0, &whole.sector, &whole.disk_len);
        }
        if (whole.h == INVALID_HANDLE_VALUE) continue;
        whole.write_allowed = can_write;
        n = scan_linux_partitions(whole.h, whole.disk_len, found, MAX_PARTS);
        for (k = 0; k < n; k++) {
            source part = whole;
            volume *same = NULL, *have = NULL;
            uint8_t uuid[16];
            part.base = found[k].off; part.len = found[k].len;
            if (part.base % part.sector || part.len % part.sector || part.len < 2048) continue;

            for (i = 0; i < MAX_MOUNTS; i++) {
                if (!mounts[i].used || mounts[i].disk != disk || mounts[i].base != part.base) continue;
                same = &mounts[i];
                if (mounts[i].src.len == part.len
                    && !broker_read_uuid(&mounts[i].src, uuid)
                    && !memcmp(mounts[i].uuid, uuid, sizeof uuid))
                    have = &mounts[i];
                break;
            }
            if (have) { have->seen = 1; continue; }
            if (same) unmount(same, 1);

            if (!DuplicateHandle(GetCurrentProcess(), whole.h, GetCurrentProcess(), &part.h, 0, FALSE,
                                 DUPLICATE_SAME_ACCESS)) continue;
            if (mount(&part, disk, NULL, can_write)) CloseHandle(part.h);
        }
        CloseHandle(whole.h);
    }
    for (i = 0; i < MAX_MOUNTS; i++) if (mounts[i].used && !mounts[i].seen) unmount(&mounts[i], 1);
}

/* The SID of the current process's user, as a string. */
static int my_sid(wchar_t *out, size_t cap)
{
    HANDLE t;
    union { TOKEN_USER u; BYTE b[256]; } info;
    DWORD n;
    wchar_t *s = NULL;
    int rc = -1;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return -1;
    if (GetTokenInformation(t, TokenUser, &info, sizeof info, &n) && ConvertSidToStringSidW(info.u.User.Sid, &s)) {
        if (wcslen(s) < cap) { wcscpy(out, s); rc = 0; }
        LocalFree(s);
    }
    CloseHandle(t);
    return rc;
}

/* "*" means everyone logged on interactively, otherwise a user SID */
static int valid_reader(const wchar_t *who)
{
    PSID sid;
    if (!wcscmp(who, L"*")) return 1;
    if (wcsncmp(who, L"S-1-", 4) || !ConvertStringSidToSidW(who, &sid)) return 0;
    LocalFree(sid);
    return 1;
}

static int prepare(const wchar_t *reader)
{
    wchar_t sddl[320];
    int w;
    if (load_winfsp()) { logline(L"WinFsp is not installed (https://winfsp.dev)"); return -1; }
    if (!valid_reader(reader)) return -1;
    /* the chosen user and elevated administrators: read/execute, or modify on writable volumes */
    for (w = 0; w < 2; w++) {
        const wchar_t *rights = w ? L"0x1301ff" : L"0x1200a9";
        _snwprintf(sddl, 319, L"O:SYG:SYD:P(A;;FA;;;SY)(A;;%ls;;;BA)(A;;%ls;;;%ls)", rights, rights,
                   wcscmp(reader, L"*") ? reader : L"IU");
        sddl[319] = 0;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &security[w], &security_len[w]))
            return -1;
    }
    return 0;
}

/* ---- service ---- */

static SERVICE_STATUS_HANDLE status_handle;
static HANDLE stop_event, rescan_event, suspend_event, suspended_event;
static volatile LONG suspended;
static const wchar_t *service_reader;

/* Authorize normal unmount for the configured drive readers; force is admin-only. */
static int pipe_caller_authorized(HANDLE pipe, int force)
{
    HANDLE token = NULL;
    BYTE sidbuf[SECURITY_MAX_SID_SIZE];
    DWORD sidlen = sizeof sidbuf;
    PSID check_sid = (PSID)sidbuf;
    BOOL member = FALSE, impersonated = FALSE;
    int allowed = 0;

    /* The client connects at identification level: take its token, then stop impersonating. */
    impersonated = ImpersonateNamedPipeClient(pipe);
    if (!impersonated || !OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token))
        goto done;
    RevertToSelf();
    impersonated = FALSE;

    if (!CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, check_sid, &sidlen))
        goto done;
    if (CheckTokenMembership(token, check_sid, &member) && member) {
        allowed = 1;
        goto done;
    }
    if (force) goto done;

    if (service_reader && !wcscmp(service_reader, L"*")) {
        sidlen = sizeof sidbuf;
        if (CreateWellKnownSid(WinInteractiveSid, NULL, check_sid, &sidlen)
            && CheckTokenMembership(token, check_sid, &member) && member)
            allowed = 1;
    } else if (service_reader) {
        PSID configured = NULL;
        DWORD needed = 0;
        TOKEN_USER *user = NULL;
        if (ConvertStringSidToSidW(service_reader, &configured)) {
            GetTokenInformation(token, TokenUser, NULL, 0, &needed);
            if (needed && (user = (TOKEN_USER *)malloc(needed))
                && GetTokenInformation(token, TokenUser, user, needed, &needed))
                allowed = EqualSid(user->User.Sid, configured) != FALSE;
            free(user);
            LocalFree(configured);
        }
    }

done:
    if (token) CloseHandle(token);
    if (impersonated) RevertToSelf();
    return allowed;
}

static void report(DWORD state, DWORD error)
{
    SERVICE_STATUS s = { SERVICE_WIN32_OWN_PROCESS, state, 0, error, 0, 0, 30000 };
    if (state == SERVICE_RUNNING) s.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_POWEREVENT;
    SetServiceStatus(status_handle, &s);
}

static DWORD WINAPI control(DWORD code, DWORD type, LPVOID data, LPVOID ctx)
{
    (void)data; (void)ctx;
    if (code == SERVICE_CONTROL_STOP || code == SERVICE_CONTROL_SHUTDOWN) {
        report(SERVICE_STOP_PENDING, 0);
        SetEvent(stop_event);
    } else if (code == SERVICE_CONTROL_DEVICEEVENT) {
        if (type == DBT_DEVICEARRIVAL || type == DBT_DEVICEREMOVECOMPLETE) SetEvent(rescan_event);
    } else if (code == SERVICE_CONTROL_POWEREVENT) {
        if (type == PBT_APMSUSPEND) {
            InterlockedExchange(&suspended, 1);
            ResetEvent(suspended_event);
            SetEvent(suspend_event);
            WaitForSingleObject(suspended_event, 15000);   /* hold off sleep until the disks are closed */
        } else if (type == PBT_APMRESUMEAUTOMATIC) {
            InterlockedExchange(&suspended, 0);
            SetEvent(rescan_event);
        }
    } else if (code != SERVICE_CONTROL_INTERROGATE) return ERROR_CALL_NOT_IMPLEMENTED;
    return NO_ERROR;
}


static DWORD WINAPI unmount_pipe_thread(LPVOID unused)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    SECURITY_ATTRIBUTES sa;
    wchar_t sddl[512];
    int complained = 0;
    (void)unused;
    /* Match the configured mounted-drive readers for normal unmount. Force is
       separately checked against the caller's impersonated administrator token. */
    if (service_reader && !wcscmp(service_reader, L"*"))
        wcscpy(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x12019b;;;IU)");
    else
        _snwprintf(sddl, 511, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x12019b;;;%ls)", service_reader);
    sddl[511] = 0;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL)) return 1;
    sa.nLength = sizeof sa; sa.lpSecurityDescriptor = sd; sa.bInheritHandle = FALSE;
    while (WaitForSingleObject(stop_event, 0) != WAIT_OBJECT_0) {
        /* FIRST_PIPE_INSTANCE fails if another process already owns the name */
        HANDLE pipe = CreateNamedPipeW(PIPE_NAME, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, sizeof(pipe_reply), 16, 250, &sa);
        if (pipe == INVALID_HANDLE_VALUE) {
            if (!complained) logline(L"cannot create the control pipe (error %lu)", GetLastError());
            complained = 1;
            Sleep(500);
            continue;
        }
        complained = 0;
        {
            BOOL connected = FALSE;
            for (;;) {
                DWORD error;
                if (ConnectNamedPipe(pipe, NULL)) { connected = TRUE; break; }
                error = GetLastError();
                if (error == ERROR_PIPE_CONNECTED) { connected = TRUE; break; }
                if (error != ERROR_PIPE_LISTENING || WaitForSingleObject(stop_event, 50) != WAIT_TIMEOUT) break;
            }
            if (connected) {
                wchar_t request[4] = {0};
                pipe_reply reply = {1};
                DWORD got = 0, sent = 0;
                /* a client that sends nothing is dropped, so it cannot block the others */
                ULONGLONG deadline = GetTickCount64() + PIPE_REQUEST_TIMEOUT_MS;
                while (!ReadFile(pipe, request, sizeof request, &got, NULL) && GetLastError() == ERROR_NO_DATA
                       && GetTickCount64() < deadline
                       && WaitForSingleObject(stop_event, 50) == WAIT_TIMEOUT) { got = 0; }
                if (got == sizeof request && request[0] && wcschr(L"UFIM", request[0]) && request[1] == L':'
                    && request[2] >= L'A' && request[2] <= L'Z' && request[3] == 0) {
                    int i;
                    int authorized = pipe_caller_authorized(pipe, request[0] == L'F' || request[0] == L'M');
                    if (authorized) {
                    EnterCriticalSection(&mounts_guard);
                    for (i = 0; i < MAX_MOUNTS; i++)
                        if (mounts[i].used && mounts[i].letter[0] == request[2]) {
                            if (request[0] == L'I') {
                                uuid_name(mounts[i].uuid, reply.paths);
                                reply.result = 0;
                                break;
                            }
                            reply.result = unmount(&mounts[i], request[0] == L'F') ? 2 : 0;
                            if (request[0] == L'M' && !reply.result) SetEvent(rescan_event);
                            if (reply.result == 2) {
                                handle *h;
                                size_t used = 0;
                                ENTER(&mounts[i]);
                                for (h = (handle *)mounts[i].open_files; h; h = h->next) {
                                    if (h->isdir) continue;
                                    int n = _snwprintf(reply.paths + used, PIPE_PATH_CHARS - used, L"  %ls\r\n", h->name);
                                    if (n < 0 || (size_t)n >= PIPE_PATH_CHARS - used) {
                                        static const wchar_t more[] = L"  ... (list truncated)\r\n";
                                        size_t chars = sizeof more / sizeof more[0];
                                        if (PIPE_PATH_CHARS - used > chars) wcscpy(reply.paths + PIPE_PATH_CHARS - chars, more);
                                        break;
                                    }
                                    used += (size_t)n;
                                }
                                LEAVE(&mounts[i]);
                            }
                            break;
                        }
                    LeaveCriticalSection(&mounts_guard);
                    } else reply.result = 3; /* caller is not allowed to perform this operation */
                }
                WriteFile(pipe, &reply, sizeof reply, &sent, NULL);
            }
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    LocalFree(sd);
    return 0;
}

/* is the other end of the pipe really the ExtWindows service? */
static int pipe_server_is_service(HANDLE pipe)
{
    SC_HANDLE scm, s;
    SERVICE_STATUS_PROCESS sp;
    DWORD need;
    ULONG pid = 0;
    int ok = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid) || !(scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT))) return 0;
    if ((s = OpenServiceW(scm, SERVICE, SERVICE_QUERY_STATUS))) {
        ok = QueryServiceStatusEx(s, SC_STATUS_PROCESS_INFO, (BYTE *)&sp, sizeof sp, &need) && sp.dwProcessId == pid;
        CloseServiceHandle(s);
    }
    CloseServiceHandle(scm);
    return ok;
}

static int pipe_request(wchar_t operation, wchar_t letter, pipe_reply *reply)
{
    HANDLE pipe;
    DWORD wrote = 0, got = 0;
    wchar_t request[4] = { operation, L':', letter, 0 };
    if (!WaitNamedPipeW(PIPE_NAME, 5000)) return 1;
    /* the server may only identify us, never act as us */
    pipe = CreateFileW(PIPE_NAME, PIPE_CLIENT_ACCESS, 0, NULL, OPEN_EXISTING,
                       SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
    if (pipe == INVALID_HANDLE_VALUE) return 1;
    if (!pipe_server_is_service(pipe)) { CloseHandle(pipe); SetLastError(ERROR_ACCESS_DENIED); return 1; }
    if (!WriteFile(pipe, request, sizeof request, &wrote, NULL) || wrote != sizeof request
        || !ReadFile(pipe, reply, sizeof *reply, &got, NULL) || got != sizeof *reply) {
        CloseHandle(pipe); return 1;
    }
    CloseHandle(pipe);
    return 0;
}

static int request_unmount(const wchar_t *drive, int force)
{
    pipe_reply reply = {1};
    if (!drive || (wcslen(drive) != 2 && !(wcslen(drive) == 3 && (drive[2] == L'\\' || drive[2] == L'/')))
        || drive[1] != L':' || drive[0] < L'A' || drive[0] > L'Z') return 1;
    if (force) wprintf(L"WARNING: force-unmounting %ls with open handles may cause data loss.\n", drive);
    if (pipe_request(force ? L'F' : L'U', drive[0], &reply)) {
        wprintf(L"Cannot contact ExtWindows service (error %lu).\n", GetLastError()); return 1;
    }
    if (reply.result == 2) {
        wprintf(L"Cannot unmount %ls; these files are still open:\n%ls", drive, reply.paths[0] ? reply.paths : L"  (Windows did not report a path)\n");
        wprintf(L"Close the listed items (or the applications using them) and try again.\n");
        return 1;
    }
    if (reply.result == 3) {
        wprintf(force ? L"Force unmount requires an administrator account.\n"
                      : L"You are not authorized to unmount this ExtWindows drive.\n");
        return 1;
    }
    if (reply.result) { wprintf(L"No ExtWindows mount found for %ls.\n", drive); return 1; }
    wprintf(L"Unmounted %ls.\n", drive);
    return 0;
}

/* Add one static command to Explorer's CommandStore. */
static int menu_store_verb(const wchar_t *store, const wchar_t *name,
                           const wchar_t *label, const wchar_t *exe, const wchar_t *args)
{
    HKEY key;
    wchar_t path[512], command[MAX_PATH + 128];
    LONG r;

    _snwprintf(path, 511, L"%ls\\%ls", store, name);
    path[511] = 0;
    r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, path, 0, NULL, 0, KEY_WRITE, NULL, &key, NULL);
    if (r != ERROR_SUCCESS) return 1;
    /* The CommandStore verb's default value is its displayed label. */
    r = RegSetValueExW(key, NULL, 0, REG_SZ, (const BYTE *)label,
                       (DWORD)((wcslen(label) + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    if (r != ERROR_SUCCESS) return 1;

    wcscat(path, L"\\command");
    r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, path, 0, NULL, 0, KEY_WRITE, NULL, &key, NULL);
    if (r != ERROR_SUCCESS) return 1;
    _snwprintf(command, MAX_PATH + 127, L"\"%ls\" %ls", exe, args);
    command[MAX_PATH + 127] = 0;
    r = RegSetValueExW(key, NULL, 0, REG_SZ, (const BYTE *)command,
                       (DWORD)((wcslen(command) + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return r == ERROR_SUCCESS ? 0 : 1;
}

/* Register the machine-wide drive menu using Microsoft's SubCommands + CommandStore layout. */
static int explorer_menu(int install, const wchar_t *exe)
{
    static const wchar_t *verbs[] = {
        L"ExtWindows.Version",
        L"ExtWindows.Format",
        L"ExtWindows.Unmount",
        L"ExtWindows.AllowWrite",
        L"ExtWindows.ReadOnly"
    };
    const wchar_t *parent = L"Software\\Classes\\Drive\\shell\\ExtWindows";
    const wchar_t *store = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\CommandStore\\shell";
    const wchar_t *subcommands =
        L"ExtWindows.Version;ExtWindows.Format;ExtWindows.Unmount;ExtWindows.AllowWrite;ExtWindows.ReadOnly";
    const wchar_t *labels[] = { L"Version", L"Format...", L"Unmount", L"Allow writing", L"Make read-only" };
    const wchar_t *arguments[] = {
        L"version --pause",
        L"format %1 --pause",
        L"unmount %1 --pause",
        L"allow-write %1 --pause",
        L"deny-write %1 --pause"
    };
    HKEY key;
    LONG r;
    int i;

    if (!install) {
        RegDeleteTreeW(HKEY_CURRENT_USER, parent);
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, parent);
        for (i = 0; i < (int)(sizeof verbs / sizeof verbs[0]); i++) {
            wchar_t path[512];
            _snwprintf(path, 511, L"%ls\\%ls", store, verbs[i]);
            path[511] = 0;
            RegDeleteTreeW(HKEY_LOCAL_MACHINE, path);
        }
        /* Remove entries from the earlier ExtendedSubCommandsKey experiment too. */
        RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\Drive\\shell\\ExtWindows");
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"Software\\Classes\\Drive\\shell\\ExtWindowsVersion");
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"Software\\Classes\\Drive\\shell\\ExtWindowsUnmount");
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);
        return 0;
    }

    /* Remove stale registrations before writing a fresh, deterministic layout. */
    explorer_menu(0, NULL);
    r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, parent, 0, NULL, 0, KEY_WRITE, NULL, &key, NULL);
    if (r != ERROR_SUCCESS) return 1;
    /* Leave the parent's (Default) value unset; MUIVerb labels the menu. */
    r = RegSetValueExW(key, L"MUIVerb", 0, REG_SZ, (const BYTE *)L"ExtWindows",
                       sizeof(L"ExtWindows"));
    if (r == ERROR_SUCCESS)
        r = RegSetValueExW(key, L"SubCommands", 0, REG_SZ, (const BYTE *)subcommands,
                           (DWORD)((wcslen(subcommands) + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    if (r != ERROR_SUCCESS) return 1;

    for (i = 0; i < (int)(sizeof verbs / sizeof verbs[0]); i++)
        if (menu_store_verb(store, verbs[i], labels[i], exe, arguments[i])) return 1;

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);
    return 0;
}

static void WINAPI service_main(DWORD argc, LPWSTR *argv)
{
    static const GUID disk_class = {0x53f56307, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};
    DEV_BROADCAST_DEVICEINTERFACE_W filter = {0};
    HANDLE wait[3], pipe_thread;
    HDEVNOTIFY notify = NULL;
    int i;
    (void)argc; (void)argv;

    status_handle = RegisterServiceCtrlHandlerExW(SERVICE, control, NULL);
    if (!status_handle) return;
    report(SERVICE_START_PENDING, 0);
    InitializeCriticalSection(&mounts_guard);
    stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    rescan_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    suspend_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    suspended_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!suspend_event || !suspended_event || !stop_event || !rescan_event || !service_reader || prepare(service_reader)) { report(SERVICE_STOPPED, ERROR_SERVICE_DEPENDENCY_FAIL); return; }
    filter.dbcc_size = sizeof filter;
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    filter.dbcc_classguid = disk_class;
    notify = RegisterDeviceNotificationW(status_handle, &filter, DEVICE_NOTIFY_SERVICE_HANDLE);
    pipe_thread = CreateThread(NULL, 0, unmount_pipe_thread, NULL, 0, NULL);
    report(SERVICE_RUNNING, 0);
    EnterCriticalSection(&mounts_guard); rescan(); LeaveCriticalSection(&mounts_guard);
    wait[0] = stop_event; wait[1] = suspend_event; wait[2] = rescan_event;
    for (;;) {
        /* Batch journal commits to avoid frequent device flushes during sustained writes. */
        DWORD r = WaitForMultipleObjects(3, wait, FALSE, JOURNAL_SYNC_INTERVAL_MS);
        if (r == WAIT_TIMEOUT) { EnterCriticalSection(&mounts_guard); sync_all(); LeaveCriticalSection(&mounts_guard); continue; }
        if (r == WAIT_OBJECT_0 + 1) {
            EnterCriticalSection(&mounts_guard);
            for (i = 0; i < MAX_MOUNTS; i++) unmount(&mounts[i], 1);
            LeaveCriticalSection(&mounts_guard);
            SetEvent(suspended_event);
            continue;
        }
        if (r != WAIT_OBJECT_0 + 2) break;
        if (WaitForSingleObject(stop_event, 2000) == WAIT_OBJECT_0) break;  /* let the disk settle */
        if (!suspended) { EnterCriticalSection(&mounts_guard); rescan(); LeaveCriticalSection(&mounts_guard); }
    }
    if (notify) UnregisterDeviceNotification(notify);
    EnterCriticalSection(&mounts_guard);
    for (i = 0; i < MAX_MOUNTS; i++) unmount(&mounts[i], 1);
    LeaveCriticalSection(&mounts_guard);
    if (pipe_thread) { WaitForSingleObject(pipe_thread, 2000); CloseHandle(pipe_thread); }
    DeleteCriticalSection(&mounts_guard);
    report(SERVICE_STOPPED, 0);
}

/* ---- install and uninstall (the only steps that need elevation) ---- */

static int elevated(void)
{
    HANDLE t;
    TOKEN_ELEVATION e = {0};
    DWORD n;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return 0;
    if (!GetTokenInformation(t, TokenElevation, &e, sizeof e, &n)) e.TokenIsElevated = 0;
    CloseHandle(t);
    return e.TokenIsElevated != 0;
}

static int stop_service(SC_HANDLE s)
{
    SERVICE_STATUS st;
    SERVICE_STATUS_PROCESS sp;
    DWORD need;
    HANDLE process = NULL;
    int i, rc = -1;
    if (QueryServiceStatusEx(s, SC_STATUS_PROCESS_INFO, (BYTE *)&sp, sizeof sp, &need) && sp.dwProcessId)
        process = OpenProcess(SYNCHRONIZE, FALSE, sp.dwProcessId);
    ControlService(s, SERVICE_CONTROL_STOP, &st);
    for (i = 0; i < 200 && rc; i++) {
        if (!QueryServiceStatus(s, &st) || st.dwCurrentState == SERVICE_STOPPED) rc = 0;
        else Sleep(100);
    }
    if (process) {
        if (!rc && WaitForSingleObject(process, 20000) != WAIT_OBJECT_0) rc = -1;
        CloseHandle(process);
    }
    return rc;
}

/* Add/remove the installed command directory from the machine PATH. */
static int update_path(int install, const wchar_t *dir)
{
    HKEY key;
    wchar_t *path = NULL, *next = NULL;
    DWORD type = 0, bytes = 0;
    size_t cap;
    int rc = 1;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment",
                      0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS) return 1;
    if (RegQueryValueExW(key, L"Path", NULL, &type, NULL, &bytes) != ERROR_SUCCESS
        || (type != REG_SZ && type != REG_EXPAND_SZ)) goto done;
    /* one extra character, because the stored value may lack its terminator */
    if (!(path = (wchar_t *)calloc(bytes / sizeof(wchar_t) + 1, sizeof(wchar_t)))
        || RegQueryValueExW(key, L"Path", NULL, &type, (BYTE *)path, &bytes) != ERROR_SUCCESS) goto done;
    cap = wcslen(path) + wcslen(dir) + 2;
    if (!(next = (wchar_t *)malloc(cap * sizeof(wchar_t))) || path_list_edit(path, dir, install, next, cap)) goto done;
    if (wcscmp(path, next)) {
        DWORD_PTR ignored;
        if (RegSetValueExW(key, L"Path", 0, type, (const BYTE *)next,
                           (DWORD)((wcslen(next) + 1) * sizeof(wchar_t))) != ERROR_SUCCESS) goto done;
        SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment",
                            SMTO_ABORTIFHUNG, 5000, &ignored);
    }
    rc = 0;
done:
    free(path);
    free(next);
    RegCloseKey(key);
    return rc;
}

/* The service and its worker never use the network, so Windows Firewall blocks the program.
   This stops a taken over worker from sending anything out. */
#define FIREWALL_RULE L"ExtWindows (no network)"
static int netsh(const wchar_t *args)
{
    wchar_t system[MAX_PATH], exe[MAX_PATH], command[2 * MAX_PATH + 256];
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    DWORD code = 1;
    UINT n = GetSystemDirectoryW(system, MAX_PATH);
    if (!n || n >= MAX_PATH) return 1;
    _snwprintf(exe, MAX_PATH - 1, L"%ls\\netsh.exe", system);
    exe[MAX_PATH - 1] = 0;
    _snwprintf(command, 2 * MAX_PATH + 255, L"\"%ls\" advfirewall firewall %ls", exe, args);
    command[2 * MAX_PATH + 255] = 0;
    si.cb = sizeof si;
    if (!CreateProcessW(exe, command, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return 1;
    if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code != 0;
}

static int firewall_block(int install, const wchar_t *exe)
{
    wchar_t args[MAX_PATH + 160];
    netsh(L"delete rule name=\"" FIREWALL_RULE L"\"");       /* fails if there is none yet */
    if (!install) return 0;
    _snwprintf(args, MAX_PATH + 159, L"add rule name=\"" FIREWALL_RULE L"\" dir=out action=block program=\"%ls\"", exe);
    args[MAX_PATH + 159] = 0;
    return netsh(args);
}

/* The uninstall helper is written here, never copied from the folder the installer ran from. */
static int write_uninstall_script(const wchar_t *path)
{
    /* one line, because cmd reads a script line by line and this one gets deleted */
    static const char script[] =
        "@cd /d \"%SystemRoot%\" & \"%~dp0ExtWindows.exe\" uninstall & pause & exit /b\r\n";
    DWORD written = 0;
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    int ok;
    if (h == INVALID_HANDLE_VALUE) return -1;
    ok = WriteFile(h, script, sizeof script - 1, &written, NULL) && written == sizeof script - 1;
    CloseHandle(h);
    return ok ? 0 : -1;
}

/* Deletes the settings and every file ExtWindows put on this computer. The program cannot
   delete itself while it runs, so a command prompt removes the folder once it has exited. */
static int remove_leftovers(const wchar_t *dir, const wchar_t *programs)
{
    static const wchar_t *old_files[] = { L"ext4mount.exe", L"ext4mount.log", L"uninstall.cmd" };
    wchar_t system[MAX_PATH], shell[MAX_PATH], command[4 * MAX_PATH + 256], path[MAX_PATH];
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    UINT n;
    int i;
    RegDeleteKeyExW(HKEY_LOCAL_MACHINE, SETTINGS_KEY L"\\ReadOnly", KEY_WOW64_64KEY, 0);
    RegDeleteKeyExW(HKEY_LOCAL_MACHINE, SETTINGS_KEY L"\\Writable", KEY_WOW64_64KEY, 0);
    RegDeleteKeyExW(HKEY_LOCAL_MACHINE, SETTINGS_KEY, KEY_WOW64_64KEY, 0);

    /* the folder of the program's earlier name */
    for (i = 0; i < (int)(sizeof old_files / sizeof old_files[0]); i++) {
        _snwprintf(path, MAX_PATH - 1, L"%ls\\Ext4Mount\\%ls", programs, old_files[i]);
        path[MAX_PATH - 1] = 0;
        DeleteFileW(path);
    }
    _snwprintf(path, MAX_PATH - 1, L"%ls\\Ext4Mount", programs);
    path[MAX_PATH - 1] = 0;
    RemoveDirectoryW(path);

    n = GetSystemDirectoryW(system, MAX_PATH);
    if (!n || n >= MAX_PATH) return -1;
    SetCurrentDirectoryW(system);            /* do not keep the folder in use */
    _snwprintf(shell, MAX_PATH - 1, L"%ls\\cmd.exe", system);
    shell[MAX_PATH - 1] = 0;
    /* try once a second for two minutes; stop as soon as the folder is gone, so that a new
       installation made in the meantime is left alone */
    _snwprintf(command, 4 * MAX_PATH + 255,
               L"\"%ls\" /d /s /c \"for /l %%i in (1,1,120) do @((if not exist \"%ls\" exit) & "
               L"\"%ls\\ping.exe\" -n 2 127.0.0.1 >nul & rmdir /s /q \"%ls\" 2>nul)\"",
               shell, dir, system, dir);
    command[4 * MAX_PATH + 255] = 0;
    si.cb = sizeof si;
    if (!CreateProcessW(shell, command, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, system, &si, &pi)) return -1;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

static int setup(int install, const wchar_t *reader)
{
    wchar_t self[MAX_PATH], dir[MAX_PATH], exe[MAX_PATH], command[MAX_PATH + 256], params[256], target_script[MAX_PATH], *programs = NULL;
    SC_HANDLE scm, s;
    int rc = 1;

    if (!GetModuleFileNameW(NULL, self, MAX_PATH)) return 1;
    if (!elevated()) {
        SHELLEXECUTEINFOW se = {0};
        DWORD code = 1;
        se.cbSize = sizeof se;
        se.fMask = SEE_MASK_NOCLOSEPROCESS;
        se.lpVerb = L"runas";
        se.lpFile = self;
        _snwprintf(params, 255, install ? L"install %ls%ls" : L"uninstall", reader, allow_write ? L"" : L" --read-only");
        params[255] = 0;
        se.lpParameters = params;
        se.nShow = SW_SHOW;
        if (!ShellExecuteExW(&se) || !se.hProcess) return 1;
        WaitForSingleObject(se.hProcess, INFINITE);
        GetExitCodeProcess(se.hProcess, &code);
        CloseHandle(se.hProcess);
        wprintf(code ? L"Failed.\n" : L"Done.\n");
        return (int)code;
    }
    if (install && load_winfsp()) {
        MessageBoxW(NULL, L"Install WinFsp first (https://winfsp.dev), then run this again.", SERVICE, MB_OK);
        return 1;
    }
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_ProgramFiles, 0, NULL, &programs))) return 1;
    _snwprintf(dir, MAX_PATH, L"%ls\\ExtWindows", programs);
    _snwprintf(exe, MAX_PATH, L"%ls\\ExtWindows.exe", dir);
    _snwprintf(command, MAX_PATH + 255, L"\"%ls\" service %ls%ls", exe, install ? reader : L"*",
               allow_write ? L"" : L" --read-only");
    command[MAX_PATH + 255] = 0;
    CoTaskMemFree(programs);

    if (!(scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS))) return 1;
    /* Retire the previous service identity during an install/upgrade. */
    if (install) {
        SC_HANDLE old = OpenServiceW(scm, L"Ext4Mount", SERVICE_ALL_ACCESS);
        if (old) {
            if (stop_service(old)) { CloseServiceHandle(old); CloseServiceHandle(scm); return 1; }
            DeleteService(old);
            CloseServiceHandle(old);
            {
                wchar_t oldexe[MAX_PATH], olddir[MAX_PATH];
                if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_ProgramFiles, 0, NULL, &programs))) {
                    _snwprintf(olddir, MAX_PATH, L"%ls\\Ext4Mount", programs);
                    _snwprintf(oldexe, MAX_PATH, L"%ls\\ext4mount.exe", olddir);
                    DeleteFileW(oldexe); RemoveDirectoryW(olddir); CoTaskMemFree(programs); programs = NULL;
                }
            }
        }
    }
    s = OpenServiceW(scm, SERVICE, SERVICE_ALL_ACCESS);
    if (s && stop_service(s)) goto done;
    if (install) {
        CreateDirectoryW(dir, NULL);
        if (_wcsicmp(self, exe) && !CopyFileW(self, exe, FALSE)) goto done;
        /* Keep the uninstall helper beside the installed executable. */
        _snwprintf(target_script, MAX_PATH, L"%ls\\uninstall.cmd", dir);
        target_script[MAX_PATH - 1] = 0;
        if (write_uninstall_script(target_script)) {
            logline(L"could not write %ls (error %lu)", target_script, GetLastError());
            goto done;
        }
        if (firewall_block(1, exe)) logline(L"could not add the firewall rule that keeps ExtWindows off the network");
        if (!s) s = CreateServiceW(scm, SERVICE, L"ExtWindows (Linux partitions)", SERVICE_ALL_ACCESS,
                                   SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                                   command, NULL, NULL, NULL, NULL, NULL);
        /* an existing service keeps its old command line unless we update it */
        if (s && ChangeServiceConfigW(s, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, command,
                                      NULL, NULL, NULL, NULL, NULL, NULL)
            && StartServiceW(s, 0, NULL)) rc = 0;
        else logline(L"could not configure or start the ExtWindows service");
        /* Register the menu and PATH independently, even if service startup fails. */
        if (explorer_menu(1, exe)) { logline(L"could not register the Explorer context menu"); rc = 1; }
        if (update_path(1, dir)) logline(L"could not add %ls to the system PATH", dir);
    } else {
        if (s && !DeleteService(s)) goto done;
        explorer_menu(0, exe);
        firewall_block(0, exe);
        if (update_path(0, dir)) logline(L"could not remove %ls from the system PATH", dir);
        if (FAILED(SHGetKnownFolderPath(&FOLDERID_ProgramFiles, 0, NULL, &programs))) goto done;
        if (remove_leftovers(dir, programs)) {
            wprintf(L"Could not remove %ls; delete it by hand.\n", dir);
            CoTaskMemFree(programs);
            goto done;
        }
        CoTaskMemFree(programs);
        programs = NULL;
        rc = 0;
    }
done:
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(scm);
    return rc;
}

#include "format.inc"

/* allow-write / deny-write X: */
static int change_writing(const wchar_t *drive, int allowed)
{
    pipe_reply reply = {1};
    wchar_t letter, uuid[33];
    size_t n = drive ? wcslen(drive) : 0;
    if (n < 2 || n > 3 || drive[1] != L':' || (n == 3 && drive[2] != L'\\' && drive[2] != L'/')) return 1;
    letter = (wchar_t)towupper(drive[0]);
    if (letter < L'A' || letter > L'Z') return 1;
    if (!elevated()) {
        SHELLEXECUTEINFOW se = {0};
        wchar_t self[MAX_PATH], params[64];
        DWORD code = 1;
        if (!GetModuleFileNameW(NULL, self, MAX_PATH)) return 1;
        _snwprintf(params, 63, L"%ls %lc: --pause", allowed ? L"allow-write" : L"deny-write", letter);
        params[63] = 0;
        se.cbSize = sizeof se; se.fMask = SEE_MASK_NOCLOSEPROCESS; se.lpVerb = L"runas";
        se.lpFile = self; se.lpParameters = params; se.nShow = SW_SHOW;
        if (!ShellExecuteExW(&se) || !se.hProcess) return 1;
        WaitForSingleObject(se.hProcess, INFINITE);
        GetExitCodeProcess(se.hProcess, &code);
        CloseHandle(se.hProcess);
        return (int)code;
    }
    if (pipe_request(L'I', letter, &reply)) { wprintf(L"Cannot contact ExtWindows service.\n"); return 1; }
    if (reply.result) { wprintf(L"No ExtWindows mount found for %lc:.\n", letter); return 1; }
    wcsncpy(uuid, reply.paths, 32); uuid[32] = 0;
    if (set_writing(uuid, allowed)) { wprintf(L"Could not save the setting.\n"); return 1; }
    wprintf(allowed ? L"Writing is now allowed on this partition.\n" : L"This partition is now read-only.\n");
    if (pipe_request(L'M', letter, &reply) || reply.result) {
        wprintf(L"The drive is still in use, so the change applies the next time it is mounted.\n"
                L"Close its files and run this command again to apply it now.\n");
        return 1;
    }
    wprintf(L"The drive is being mounted again.\n");
    return 0;
}

static int run(int argc, wchar_t **argv)
{
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (argc == 3 && !wcscmp(argv[1], L"efs-worker"))
        return efs_worker_main(argv[2]);
    if (argc > 1 && !wcscmp(argv[argc - 1], L"--read-only")) {
        allow_write = 0;
        argc--;
    }
    if (argc == 3 && !wcscmp(argv[1], L"service")) {
        SERVICE_TABLE_ENTRYW table[] = { { (PWSTR)SERVICE, service_main }, { NULL, NULL } };
        service_reader = argv[2];
        return StartServiceCtrlDispatcherW(table) ? 0 : 1;
    }
    if (argc >= 2 && argc <= 3 && !wcscmp(argv[1], L"install")) {
        /* the user is captured before elevation, which may switch to another account */
        wchar_t sid[200];
        const wchar_t *who = L"*"; /* every interactive user is the default */
        if (argc == 3 && !wcscmp(argv[2], L"--current-user")) {
            if (my_sid(sid, 200)) return 1;
            who = sid;
        } else if (argc == 3 && wcscmp(argv[2], L"--all-users")) {
            who = argv[2]; /* also accept an explicit reader SID */
        }
        if (!valid_reader(who)) return 1;
        return setup(1, who);
    }
    if (argc == 2 && !wcscmp(argv[1], L"uninstall")) return setup(0, L"*");
    if (argc == 3 && !wcscmp(argv[1], L"unmount")) return request_unmount(argv[2], 0);
    if (argc == 4 && !wcscmp(argv[1], L"unmount") && !wcscmp(argv[3], L"-f")) return request_unmount(argv[2], 1);
    if (argc == 4 && !wcscmp(argv[1], L"unmount") && !wcscmp(argv[2], L"-f")) return request_unmount(argv[3], 1);
    if (argc == 3 && !wcscmp(argv[1], L"allow-write")) return change_writing(argv[2], 1);
    if (argc == 3 && !wcscmp(argv[1], L"deny-write")) return change_writing(argv[2], 0);
    if (argc == 2 && !wcscmp(argv[1], L"version")) {
        wprintf(L"ExtWindows %hs\n", EXTWINDOWS_VERSION);
        return 0;
    }
    if (argc == 2 && !wcscmp(argv[1], L"check-updates")) {
        wprintf(L"ExtWindows %hs\nChecking GitHub releases...\n", EXTWINDOWS_VERSION);
        return (int)(INT_PTR)ShellExecuteW(NULL, L"open", EXTWINDOWS_RELEASES, NULL, NULL, SW_SHOWNORMAL) <= 32;
    }
    if (argc == 2 && !wcscmp(argv[1], L"list")) return list_or_format(argc, argv);
    if (argc >= 2 && argc <= 7 && !wcscmp(argv[1], L"format")) return list_or_format(argc, argv);
    wprintf(L"ExtWindows - ext2/3/4 drive tool.\n"
            L"WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos\n"
            L"https://github.com/winfsp/winfsp\n\n"
            L"  ExtWindows install [--current-user | --all-users] [--read-only]   (administrator)\n"
            L"  ExtWindows uninstall                                              (administrator)\n"
            L"  ExtWindows version\n"
            L"  ExtWindows list                                                   (administrator)\n"
            L"  ExtWindows format [X:]                                            (administrator)\n"
            L"  ExtWindows format <X:> <type> [label] [-y]                        (administrator)\n"
            L"  ExtWindows format <disk> <partition> <type> [label] [-y]          (administrator)\n"
            L"  ExtWindows unmount <X:>\n"
            L"  ExtWindows allow-write <X:> | deny-write <X:>                     (administrator)\n"
            L"\n  <type> is ext2, ext3, ext4, ntfs, exfat, fat32 or fat.\n"
            L"  format without a type lets you choose from a list.\n");
    return 1;
}

int wmain(int argc, wchar_t **argv)
{
    int pause = argc > 1 && !wcscmp(argv[argc - 1], L"--pause"), rc;
    if (pause) argc--;
    rc = run(argc, argv);
    if (pause) { wprintf(L"\nPress any key to close."); fflush(stdout); _getch(); }
    return rc;
}
