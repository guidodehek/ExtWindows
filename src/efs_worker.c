/* Filesystem parser worker and broker IPC. SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The service (broker) owns every physical-disk HANDLE. This worker runs as a
 * restricted LocalService token and receives only partition-relative I/O over
 * a private named pipe. It never inherits or opens a physical-disk handle.
 */
#include <windows.h>
#include <sddl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <stdio.h>
#include "efs_worker.h"

#define EW_MAGIC 0x45574653u
#define EW_MAX_FRAME (2u * 1024u * 1024u)
#define EW_MAX_IO (1024u * 1024u)
#define EW_IO_CHUNK (256u * 1024u)
#define EW_IPC_TIMEOUT_MS 120000u
/* one whole operation, including all the disk I/O the worker asks for while doing it */
#define EW_OPERATION_TIMEOUT_MS (5u * 60u * 1000u)
#define EW_MEMORY_LIMIT ((SIZE_T)2048 * 1024 * 1024)
/* process creation mitigation policies (winbase.h names, spelled out for older headers) */
#define EW_MITIGATIONS ((DWORD64)1 << 12        /* terminate on heap corruption */ \
                      | (DWORD64)1 << 16        /* bottom-up ASLR */ \
                      | (DWORD64)1 << 32        /* no extension point DLLs */ \
                      | (DWORD64)1 << 36        /* no dynamic code */ \
                      | (DWORD64)1 << 48        /* no non-system fonts */ \
                      | (DWORD64)1 << 52        /* no images from remote shares */ \
                      | (DWORD64)1 << 56)       /* no low integrity images */
#ifndef PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY
#define PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY 0x00020007
#endif

enum { EW_CMD = 1, EW_RESULT, EW_IO_READ, EW_IO_WRITE, EW_IO_FLUSH, EW_IO_RESULT, EW_HELLO };
enum {
    EW_OPEN = 1, EW_SHUTDOWN, EW_SYNC, EW_SPACE, EW_GETATTR, EW_EPOCH, EW_RELEASE,
    EW_LOOKUP, EW_LOCKED, EW_READ, EW_WRITE, EW_TRUNCATE, EW_SET_MTIME,
    EW_CREATE, EW_CAN_REMOVE, EW_REMOVE, EW_RENAME, EW_DIR_PAGE,
    EW_SET_WRITE_FAILED
};

typedef struct { DWORD magic, type, size; } ew_frame;
typedef struct { uint64_t off; uint32_t len, reserved; } ew_io_request;
typedef struct { int32_t rc; uint32_t len; } ew_io_reply;

#pragma pack(push, 1)
typedef struct { uint32_t len; } ew_path_request;
typedef struct { uint32_t ino; uint64_t off; uint32_t len; } ew_read_request;
typedef struct { uint32_t ino; uint64_t off; uint32_t len; } ew_write_request;
typedef struct { uint32_t ino; uint64_t size; } ew_truncate_request;
typedef struct { uint32_t ino; int64_t mtime; } ew_mtime_request;
typedef struct { uint32_t len, isdir; } ew_create_request;
typedef struct { uint32_t len; } ew_remove_request;
typedef struct { uint32_t flen, tlen, replace; } ew_rename_request;
typedef struct { uint32_t ino, marker_len; } ew_dir_request;
typedef struct { uint32_t count, more; } ew_dir_header;
typedef struct { int32_t rc; uint32_t done; } ew_read_reply;
#pragma pack(pop)

typedef struct { HANDLE pipe; } ew_channel;

__declspec(dllimport) unsigned char __stdcall SystemFunction036(void *, unsigned long);

/* Bounded overlapped pipe transfers ensure a crashed or wedged parser worker
 * cannot leave SYSTEM service threads blocked forever in synchronous ReadFile. */
static int ew_transfer_all(HANDLE h, void *buf, DWORD len, int writing)
{
    BYTE *p = (BYTE *)buf;
    while (len) {
        OVERLAPPED ov;
        HANDLE event;
        DWORD n = 0, error;
        BOOL ok;
        event = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!event) return -1;
        memset(&ov, 0, sizeof ov);
        ov.hEvent = event;
        ok = writing ? WriteFile(h, p, len, &n, &ov) : ReadFile(h, p, len, &n, &ov);
        if (!ok) {
            error = GetLastError();
            if (error != ERROR_IO_PENDING) { CloseHandle(event); return -1; }
            if (WaitForSingleObject(event, EW_IPC_TIMEOUT_MS) != WAIT_OBJECT_0) {
                CancelIoEx(h, &ov);
                GetOverlappedResult(h, &ov, &n, TRUE);
                CloseHandle(event);
                return -1;
            }
            if (!GetOverlappedResult(h, &ov, &n, FALSE)) {
                CloseHandle(event);
                return -1;
            }
        }
        CloseHandle(event);
        if (!n) return -1;
        p += n; len -= n;
    }
    return 0;
}

static int ew_write_all(HANDLE h, const void *buf, DWORD len)
{
    return ew_transfer_all(h, (void *)buf, len, 1);
}

static int ew_read_all(HANDLE h, void *buf, DWORD len)
{
    return ew_transfer_all(h, buf, len, 0);
}

static int ew_write_frame(HANDLE h, DWORD type, const void *body, DWORD size)
{
    ew_frame f;
    if (size > EW_MAX_FRAME) return -1;
    f.magic = EW_MAGIC; f.type = type; f.size = size;
    return ew_write_all(h, &f, sizeof f) || (size && ew_write_all(h, body, size)) ? -1 : 0;
}

/* Caller owns *body and must free it. */
static int ew_read_frame(HANDLE h, DWORD *type, BYTE **body, DWORD *size)
{
    ew_frame f;
    BYTE *p = NULL;
    if (ew_read_all(h, &f, sizeof f) || f.magic != EW_MAGIC || f.size > EW_MAX_FRAME) return -1;
    if (f.size) {
        p = (BYTE *)malloc(f.size);
        if (!p || ew_read_all(h, p, f.size)) { free(p); return -1; }
    }
    *type = f.type; *body = p; *size = f.size;
    return 0;
}

/* Broker-side I/O pump. EFS calls may ask the worker's broker for bounded I/O
 * while a filesystem operation is in progress; the broker services those
 * requests before waiting for the operation's final result. */
static int ew_rpc(efs_remote *r, DWORD op, const void *input, DWORD input_size,
                  BYTE **output, DWORD *output_size)
{
    BYTE *cmd = NULL;
    DWORD type, size;
    BYTE *body = NULL;
    int rc = -1;
    ULONGLONG started;
    if (!r || !r->connected || input_size > EW_MAX_FRAME - sizeof(DWORD)) return -1;
    cmd = (BYTE *)malloc(sizeof(DWORD) + input_size);
    if (!cmd) return -1;
    memcpy(cmd, &op, sizeof op);
    if (input_size) memcpy(cmd + sizeof op, input, input_size);

    EnterCriticalSection(&r->lock);
    if (!r->connected) goto done;
    if (ew_write_frame(r->pipe, EW_CMD, cmd, sizeof op + input_size)) goto done;
    started = GetTickCount64();
    for (;;) {
        DWORD sent_size;
        BYTE *reply = NULL;
        ew_io_reply ir;
        /* a worker that keeps asking for I/O must not hold the service for ever */
        if (GetTickCount64() - started > EW_OPERATION_TIMEOUT_MS) goto done;
        if (ew_read_frame(r->pipe, &type, &body, &size)) goto done;
        if (type == EW_RESULT) {
            if (size < sizeof(int32_t)) goto done;
            *output = body; *output_size = size; body = NULL; rc = 0;
            break;
        }
        if (type == EW_IO_READ || type == EW_IO_WRITE || type == EW_IO_FLUSH) {
            ew_io_request req;
            DWORD data_len = 0;
            int io_rc = -1;
            if (type == EW_IO_FLUSH) {
                if (size != 0) goto done;
                io_rc = r->io(r->io_ctx, 2, 0, NULL, 0);
            } else {
                if (size < sizeof req) goto done;
                memcpy(&req, body, sizeof req);
                if (!req.len || req.len > EW_MAX_IO) goto done;
                if (type == EW_IO_READ) {
                    if (size != sizeof req) goto done;
                    reply = (BYTE *)malloc(sizeof ir + req.len);
                    if (!reply) goto done;
                    io_rc = r->io(r->io_ctx, 0, req.off, reply + sizeof ir, req.len);
                    data_len = io_rc ? 0 : req.len;
                } else {
                    if (size != sizeof req + req.len) goto done;
                    io_rc = r->io(r->io_ctx, 1, req.off, body + sizeof req, req.len);
                }
            }
            ir.rc = io_rc; ir.len = data_len;
            sent_size = sizeof ir + data_len;
            if (!reply) reply = (BYTE *)malloc(sent_size);
            if (!reply) goto done;
            memcpy(reply, &ir, sizeof ir);
            if (ew_write_frame(r->pipe, EW_IO_RESULT, reply, sent_size)) { free(reply); goto done; }
            free(reply);
            free(body); body = NULL;
            continue;
        }
        goto done;
    }
done:
    free(body);
    free(cmd);
    if (rc && r->process) {
        /* A malformed or unresponsive worker is treated as compromised and
         * killed. Subsequent filesystem callbacks fail closed. */
        r->connected = 0;
        if (r->job) TerminateJobObject(r->job, ERROR_PROCESS_ABORTED);
        else TerminateProcess(r->process, ERROR_PROCESS_ABORTED);
    }
    LeaveCriticalSection(&r->lock);
    return rc;
}

static int ew_call(efs_remote *r, DWORD op, const void *input, DWORD input_size,
                   BYTE **payload, DWORD *payload_size)
{
    BYTE *out = NULL;
    DWORD n = 0;
    int rc;
    if (ew_rpc(r, op, input, input_size, &out, &n) || n < sizeof(int32_t)) {
        free(out); return -1;
    }
    memcpy(&rc, out, sizeof rc);
    *payload = out + sizeof rc;
    *payload_size = n - sizeof rc;
    /* The allocation base is immediately before payload. Callers free(payload - sizeof(int32_t)). */
    return rc;
}

static int ew_send_result(HANDLE pipe, int rc, const void *data, DWORD size)
{
    BYTE *body;
    int ok;
    if (size > EW_MAX_FRAME - sizeof(int32_t)) return -1;
    body = (BYTE *)malloc(sizeof(int32_t) + size);
    if (!body) return -1;
    memcpy(body, &rc, sizeof rc);
    if (size) memcpy(body + sizeof rc, data, size);
    ok = ew_write_frame(pipe, EW_RESULT, body, sizeof rc + size);
    free(body);
    return ok;
}

/* Worker -> broker raw I/O. The broker validates every operation against the
 * one partition assigned to this worker. */
static int ew_worker_io(ew_channel *ch, DWORD type, uint64_t off, void *buf, uint32_t len)
{
    ew_io_request req;
    BYTE *body = NULL;
    DWORD got_type, got_size;
    ew_io_reply reply;
    int rc = -1;
    if (type != EW_IO_FLUSH && (!len || len > EW_MAX_IO)) return -1;
    if (type == EW_IO_FLUSH) {
        if (ew_write_frame(ch->pipe, type, NULL, 0)) return -1;
    } else {
        req.off = off; req.len = len; req.reserved = 0;
        if (type == EW_IO_WRITE) {
            BYTE *msg = (BYTE *)malloc(sizeof req + len);
            if (!msg) return -1;
            memcpy(msg, &req, sizeof req); memcpy(msg + sizeof req, buf, len);
            rc = ew_write_frame(ch->pipe, type, msg, sizeof req + len);
            free(msg);
            if (rc) return -1;
        } else if (ew_write_frame(ch->pipe, type, &req, sizeof req)) return -1;
    }
    if (ew_read_frame(ch->pipe, &got_type, &body, &got_size) || got_type != EW_IO_RESULT
        || got_size < sizeof reply) goto done;
    memcpy(&reply, body, sizeof reply);
    if (reply.rc || (type != EW_IO_WRITE && reply.len != len)
        || (type == EW_IO_WRITE && reply.len != 0)
        || got_size != sizeof reply + reply.len) goto done;
    if (type == EW_IO_READ) memcpy(buf, body + sizeof reply, len);
    rc = 0;
done:
    free(body);
    return rc;
}

static int ew_dev_read(efs_dev *d, uint64_t off, void *buf, uint32_t len)
{
    return ew_worker_io((ew_channel *)d->ctx, EW_IO_READ, off, buf, len);
}
static int ew_dev_write(efs_dev *d, uint64_t off, const void *buf, uint32_t len)
{
    return ew_worker_io((ew_channel *)d->ctx, EW_IO_WRITE, off, (void *)buf, len);
}
static int ew_dev_flush(efs_dev *d)
{
    return ew_worker_io((ew_channel *)d->ctx, EW_IO_FLUSH, 0, NULL, 0);
}

static int ew_is_local_service_restricted(void)
{
    HANDLE token = NULL;
    BYTE sidbuf[SECURITY_MAX_SID_SIZE];
    DWORD sidlen = sizeof sidbuf, n = 0, il_size = 0;
    PSID sid = (PSID)sidbuf;
    TOKEN_USER *user = NULL;
    TOKEN_MANDATORY_LABEL *integrity = NULL;
    int ok = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return 0;
    if (!CreateWellKnownSid(WinLocalServiceSid, NULL, sid, &sidlen)) goto done;
    GetTokenInformation(token, TokenUser, NULL, 0, &n);
    if (!n || !(user = (TOKEN_USER *)malloc(n))) goto done;
    if (!GetTokenInformation(token, TokenUser, user, n, &n)
        || !EqualSid(user->User.Sid, sid) || !IsTokenRestricted(token)) goto done;
    GetTokenInformation(token, TokenIntegrityLevel, NULL, 0, &il_size);
    if (!il_size || !(integrity = (TOKEN_MANDATORY_LABEL *)malloc(il_size))) goto done;
    if (GetTokenInformation(token, TokenIntegrityLevel, integrity, il_size, &il_size)) {
        UCHAR count = *GetSidSubAuthorityCount(integrity->Label.Sid);
        if (count && *GetSidSubAuthority(integrity->Label.Sid, count - 1) == SECURITY_MANDATORY_LOW_RID)
            ok = 1;
    }
done:
    free(integrity);
    free(user);
    CloseHandle(token);
    return ok;
}

/* The worker accepts only a restricted LocalService token. It is not a general
 * command-line entry point for running the parser with an arbitrary account. */
int efs_worker_main(const wchar_t *pipe_name)
{
    HANDLE pipe = INVALID_HANDLE_VALUE;
    ew_channel channel;
    efs_dev dev;
    efs fs;
    int opened = 0, running = 1;
    DWORD attempt;
    if (!pipe_name || !ew_is_local_service_restricted()) return 1;

    for (attempt = 0; attempt < 200; attempt++) {
        pipe = CreateFileW(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, NULL);
        if (pipe != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_PIPE_BUSY && GetLastError() != ERROR_FILE_NOT_FOUND) return 1;
        WaitNamedPipeW(pipe_name, 50);
        Sleep(25);
    }
    if (pipe == INVALID_HANDLE_VALUE) return 1;
    {
        DWORD mode = PIPE_READMODE_BYTE | PIPE_WAIT;
        if (!SetNamedPipeHandleState(pipe, &mode, NULL, NULL)) { CloseHandle(pipe); return 1; }
    }
    channel.pipe = pipe;
    /* Send a first frame so the broker can impersonate and verify this pipe client. */
    if (ew_write_frame(pipe, EW_HELLO, NULL, 0)) { CloseHandle(pipe); return 1; }
    memset(&dev, 0, sizeof dev);
    dev.read = ew_dev_read; dev.write = ew_dev_write; dev.flush = ew_dev_flush; dev.ctx = &channel;

    while (running) {
        DWORD type, size;
        BYTE *body = NULL;
        DWORD op;
        const BYTE *p;
        DWORD n;
        int rc = EFS_IO;
        BYTE *out = NULL;
        DWORD outn = 0;
        if (ew_read_frame(pipe, &type, &body, &size) || type != EW_CMD || size < sizeof op) {
            free(body); break;
        }
        memcpy(&op, body, sizeof op);
        p = body + sizeof op; n = size - sizeof op;

#define NEED(sz) do { if (n != (DWORD)(sz)) goto command_done; } while (0)
#define EW_OUT(type_) do { out = (BYTE *)malloc(sizeof(type_)); if (!out) goto command_done; memcpy(out, &(type_), sizeof(type_)); outn = sizeof(type_); } while (0)
        switch (op) {
        case EW_OPEN: {
            int want_write;
            efs_worker_meta meta;
            NEED(sizeof want_write);
            memcpy(&want_write, p, sizeof want_write);
            if (opened) { rc = EFS_IO; break; }
            rc = efs_open(&fs, &dev, want_write != 0);
            if (!rc) {
                memset(&meta, 0, sizeof meta);
                meta.writable = fs.writable;
                meta.replayed = fs.replayed;
                if (fs.why_ro) strncpy(meta.why_ro, fs.why_ro, sizeof meta.why_ro - 1);
                if (fs.fs && fs.fs->super) {
                    memcpy(meta.uuid, fs.fs->super->s_uuid, sizeof meta.uuid);
                    memcpy(meta.label, fs.fs->super->s_volume_name, 16);
                }
                opened = 1;
                EW_OUT(meta);
            }
            break;
        }
        case EW_SHUTDOWN:
            NEED(0);
            if (opened) { efs_close(&fs); opened = 0; }
            rc = EFS_OK; running = 0;
            break;
        case EW_SYNC:
            NEED(0); rc = opened ? efs_sync(&fs) : EFS_IO; break;
        case EW_SPACE: {
            uint64_t v[2];
            NEED(0);
            if (!opened) { rc = EFS_IO; break; }
            efs_space(&fs, &v[0], &v[1]); rc = EFS_OK; EW_OUT(v);
            break;
        }
        case EW_GETATTR: {
            uint32_t ino; efs_stat st;
            NEED(sizeof ino); memcpy(&ino, p, sizeof ino);
            rc = opened ? efs_getattr(&fs, ino, &st) : EFS_IO;
            if (!rc) EW_OUT(st);
            break;
        }
        case EW_RELEASE: {
            uint32_t ino;
            NEED(sizeof ino); memcpy(&ino, p, sizeof ino);
            if (!opened) { rc = EFS_IO; break; }
            efs_release(&fs, ino); rc = EFS_OK;
            break;
        }
        case EW_EPOCH: {
            uint32_t ino, epoch;
            NEED(sizeof ino); memcpy(&ino, p, sizeof ino);
            if (!opened) { rc = EFS_IO; break; }
            epoch = efs_epoch(&fs, ino); rc = EFS_OK; EW_OUT(epoch);
            break;
        }
        case EW_LOOKUP: {
            ew_path_request q;
            efs_node node;
            if (n < sizeof q) break;
            memcpy(&q, p, sizeof q);
            if (q.len > 32767 || n != sizeof q + q.len * sizeof(u16)) break;
            rc = opened ? efs_lookup(&fs, (const u16 *)(p + sizeof q), q.len, &node) : EFS_IO;
            if (!rc) EW_OUT(node);
            break;
        }
        case EW_LOCKED: {
            efs_node node; int locked;
            NEED(sizeof node); memcpy(&node, p, sizeof node);
            if (!opened) { rc = EFS_IO; break; }
            locked = efs_locked(&fs, &node); rc = EFS_OK; EW_OUT(locked);
            break;
        }
        case EW_READ: {
            ew_read_request q;
            BYTE *tmp;
            ew_read_reply h;
            uint32_t done = 0;
            if (n != sizeof q) break;
            memcpy(&q, p, sizeof q);
            if (!q.len || q.len > EW_MAX_IO) break;
            tmp = (BYTE *)malloc(sizeof h + q.len);
            if (!tmp) break;
            rc = opened ? efs_read(&fs, q.ino, q.off, tmp + sizeof h, q.len, &done) : EFS_IO;
            if (done > q.len) { free(tmp); rc = EFS_IO; break; }
            h.rc = rc; h.done = done;
            memcpy(tmp, &h, sizeof h);
            if (!rc) { out = tmp; outn = sizeof h + done; } else free(tmp);
            break;
        }
        case EW_WRITE: {
            ew_write_request q;
            if (n < sizeof q) break;
            memcpy(&q, p, sizeof q);
            if (!q.len || q.len > EW_MAX_IO || n != sizeof q + q.len) break;
            rc = opened ? efs_write(&fs, q.ino, q.off, p + sizeof q, q.len) : EFS_IO;
            break;
        }
        case EW_TRUNCATE: {
            ew_truncate_request q;
            NEED(sizeof q); memcpy(&q, p, sizeof q);
            rc = opened ? efs_truncate(&fs, q.ino, q.size) : EFS_IO; break;
        }
        case EW_SET_MTIME: {
            ew_mtime_request q;
            NEED(sizeof q); memcpy(&q, p, sizeof q);
            rc = opened ? efs_set_mtime(&fs, q.ino, q.mtime) : EFS_IO; break;
        }
        case EW_CREATE: {
            ew_create_request q; efs_node node;
            if (n < sizeof q) break;
            memcpy(&q, p, sizeof q);
            if (q.len > 32767 || n != sizeof q + q.len * sizeof(u16)) break;
            rc = opened ? efs_create(&fs, (const u16 *)(p + sizeof q), q.len, q.isdir != 0, &node) : EFS_IO;
            if (!rc) EW_OUT(node);
            break;
        }
        case EW_CAN_REMOVE: {
            efs_node node;
            NEED(sizeof node); memcpy(&node, p, sizeof node);
            rc = opened ? efs_can_remove(&fs, &node) : EFS_IO; break;
        }
        case EW_REMOVE: {
            ew_remove_request q;
            if (n < sizeof q) break;
            memcpy(&q, p, sizeof q);
            if (q.len > 32767 || n != sizeof q + q.len * sizeof(u16)) break;
            rc = opened ? efs_remove(&fs, (const u16 *)(p + sizeof q), q.len) : EFS_IO; break;
        }
        case EW_RENAME: {
            ew_rename_request q;
            const u16 *from, *to;
            if (n < sizeof q) break;
            memcpy(&q, p, sizeof q);
            if (q.flen > 32767 || q.tlen > 32767
                || n != sizeof q + (q.flen + q.tlen) * sizeof(u16)) break;
            from = (const u16 *)(p + sizeof q);
            to = from + q.flen;
            rc = opened ? efs_rename(&fs, from, q.flen, to, q.tlen, q.replace != 0) : EFS_IO;
            break;
        }
        case EW_DIR_PAGE: {
            ew_dir_request q;
            const efs_dir *d;
            efs_node dir, child;
            size_t i, start;
            efs_worker_dirent *entries;
            ew_dir_header head;
            BYTE *tmp;
            if (n < sizeof q) break;
            memcpy(&q, p, sizeof q);
            if (q.marker_len > EFS_NAME - 1 || n != sizeof q + q.marker_len * sizeof(u16)) break;
            if (!opened || !(d = efs_readdir(&fs, q.ino))) { rc = EFS_IO; break; }
            start = q.marker_len ? efs_after(d, (const u16 *)(p + sizeof q), q.marker_len) : 0;
            entries = (efs_worker_dirent *)calloc(EFS_WORKER_DIR_ENTRIES, sizeof *entries);
            if (!entries) break;
            memset(&head, 0, sizeof head);
            memset(&dir, 0, sizeof dir); dir.ino = dir.entry = q.ino;
            for (i = start; i < d->n && head.count < EFS_WORKER_DIR_ENTRIES; i++) {
                size_t nl = efs_len(d->e[i].name);
                efs_stat st;
                if (nl >= EFS_NAME) nl = EFS_NAME - 1;
                if (efs_child(&fs, &dir, &d->e[i], &child)
                    || efs_getattr(&fs, child.ino, &st)) continue;
                entries[head.count].ino = child.ino;
                entries[head.count].st = st;
                entries[head.count].name_len = (uint16_t)nl;
                memcpy(entries[head.count].name, d->e[i].name, nl * sizeof(u16));
                head.count++;
            }
            head.more = i < d->n;
            tmp = (BYTE *)malloc(sizeof head + head.count * sizeof *entries);
            if (tmp) {
                memcpy(tmp, &head, sizeof head);
                if (head.count) memcpy(tmp + sizeof head, entries, head.count * sizeof *entries);
                out = tmp; outn = sizeof head + head.count * sizeof *entries; rc = EFS_OK;
            }
            free(entries);
            break;
        }
        case EW_SET_WRITE_FAILED:
            NEED(0); dev.write_failed = 1; rc = EFS_OK; break;
        default: break;
        }
command_done:
        ew_send_result(pipe, rc, out, outn);
        free(out);
        free(body);
#undef NEED
#undef EW_OUT
        if (!running) break;
    }
    if (opened) efs_close(&fs);
    CloseHandle(pipe);
    return 0;
}

/* Enable a privilege temporarily available to LocalSystem while it creates a
 * process under the LocalService service logon. */
static int ew_set_privilege(const wchar_t *name, int enabled)
{
    HANDLE token;
    TOKEN_PRIVILEGES tp;
    LUID luid;
    DWORD error;
    BOOL adjusted;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return -1;
    if (!LookupPrivilegeValueW(NULL, name, &luid)) { CloseHandle(token); return -1; }
    memset(&tp, 0, sizeof tp);
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = enabled ? SE_PRIVILEGE_ENABLED : 0;
    SetLastError(ERROR_SUCCESS);
    adjusted = AdjustTokenPrivileges(token, FALSE, &tp, sizeof tp, NULL, NULL);
    error = GetLastError();
    CloseHandle(token);
    return !adjusted || error == ERROR_NOT_ALL_ASSIGNED ? -1 : 0;
}

static int ew_enable_privilege(const wchar_t *name)
{
    return ew_set_privilege(name, 1);
}

static void ew_disable_privilege(const wchar_t *name)
{
    (void)ew_set_privilege(name, 0);
}

static int ew_pipe_client_is_worker(HANDLE pipe, DWORD expected_pid, PSID local_service_sid)
{
    ULONG pid = 0;
    HANDLE token = NULL;
    TOKEN_USER *user = NULL;
    DWORD needed = 0, il_size = 0;
    TOKEN_MANDATORY_LABEL *integrity = NULL;
    int ok = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid) || pid != expected_pid) return 0;
    if (!ImpersonateNamedPipeClient(pipe)) return 0;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
        GetTokenInformation(token, TokenUser, NULL, 0, &needed);
        if (needed && (user = (TOKEN_USER *)malloc(needed))
            && GetTokenInformation(token, TokenUser, user, needed, &needed)
            && EqualSid(user->User.Sid, local_service_sid) && IsTokenRestricted(token)) {
            GetTokenInformation(token, TokenIntegrityLevel, NULL, 0, &il_size);
            if (il_size && (integrity = (TOKEN_MANDATORY_LABEL *)malloc(il_size))
                && GetTokenInformation(token, TokenIntegrityLevel, integrity, il_size, &il_size)) {
                UCHAR count = *GetSidSubAuthorityCount(integrity->Label.Sid);
                ok = count && *GetSidSubAuthority(integrity->Label.Sid, count - 1) == SECURITY_MANDATORY_LOW_RID;
            }
        }
    }
    free(integrity);
    free(user);
    if (token) CloseHandle(token);
    RevertToSelf();
    return ok;
}

int efs_remote_start(efs_remote *r, efs_broker_io_fn io, void *io_ctx)
{
    HANDLE logon = NULL, primary = NULL, restricted = NULL;
    PSID local_sid = NULL, low_sid = NULL;
    BYTE sidbuf[SECURITY_MAX_SID_SIZE], usersbuf[SECURITY_MAX_SID_SIZE];
    BYTE authbuf[SECURITY_MAX_SID_SIZE], worldbuf[SECURITY_MAX_SID_SIZE];
    DWORD sidlen = sizeof sidbuf, userslen = sizeof usersbuf;
    DWORD authlen = sizeof authbuf, worldlen = sizeof worldbuf;
    SID_AND_ATTRIBUTES restrict_sids[4];
    PSECURITY_DESCRIPTOR sd = NULL;
    SECURITY_ATTRIBUTES sa;
    STARTUPINFOEXW si;
    LPPROC_THREAD_ATTRIBUTE_LIST attributes = NULL;
    SIZE_T attributes_size = 0;
    DWORD64 mitigations = EW_MITIGATIONS;
    PROCESS_INFORMATION pi;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limit;
    wchar_t exe[MAX_PATH], pipe_name[128], command[MAX_PATH + 256];
    BYTE nonce[8];
    DWORD mode;
    HANDLE worker_thread = NULL;
    int connected = 0;
    BOOL created = FALSE;

    memset(r, 0, sizeof *r);
    r->pipe = r->process = r->job = NULL;
    r->io = io; r->io_ctx = io_ctx;
    local_sid = (PSID)sidbuf;
    if (!CreateWellKnownSid(WinLocalServiceSid, NULL, local_sid, &sidlen)
        || !SystemFunction036(nonce, sizeof nonce)
        || !GetModuleFileNameW(NULL, exe, MAX_PATH)
        || ew_enable_privilege(SE_SECURITY_NAME)) goto fail;
    {
        uint32_t nonce_a, nonce_b;
        memcpy(&nonce_a, nonce, sizeof nonce_a);
        memcpy(&nonce_b, nonce + sizeof nonce_a, sizeof nonce_b);
        _snwprintf(pipe_name, 127, L"\\\\.\\pipe\\ExtWindowsEfs_%08lx%08lx",
                   (unsigned long)nonce_a, (unsigned long)nonce_b);
    }
    pipe_name[127] = 0;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;LS)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &sd, NULL)) goto fail;
    sa.nLength = sizeof sa; sa.lpSecurityDescriptor = sd; sa.bInheritHandle = FALSE;
    r->pipe = CreateNamedPipeW(pipe_name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 65536, 65536, 0, &sa);
    ew_disable_privilege(SE_SECURITY_NAME);
    if (r->pipe == INVALID_HANDLE_VALUE) { r->pipe = NULL; goto fail; }

    if (!LogonUserW(L"LocalService", L"NT AUTHORITY", NULL, LOGON32_LOGON_SERVICE,
                    LOGON32_PROVIDER_DEFAULT, &logon)
        || !DuplicateTokenEx(logon, MAXIMUM_ALLOWED, NULL, SecurityImpersonation,
                             TokenPrimary, &primary)) goto fail;
    /* Keep read access to standard Windows binaries and libraries while
       requiring both the LocalService and ordinary-user ACL checks. */
    restrict_sids[0].Sid = local_sid;
    restrict_sids[0].Attributes = 0;
    restrict_sids[1].Sid = (PSID)usersbuf;
    restrict_sids[1].Attributes = 0;
    restrict_sids[2].Sid = (PSID)authbuf;
    restrict_sids[2].Attributes = 0;
    restrict_sids[3].Sid = (PSID)worldbuf;
    restrict_sids[3].Attributes = 0;
    if (!CreateWellKnownSid(WinBuiltinUsersSid, NULL, restrict_sids[1].Sid, &userslen)
        || !CreateWellKnownSid(WinAuthenticatedUserSid, NULL, restrict_sids[2].Sid, &authlen)
        || !CreateWellKnownSid(WinWorldSid, NULL, restrict_sids[3].Sid, &worldlen)
        || !CreateRestrictedToken(primary, DISABLE_MAX_PRIVILEGE, 0, NULL, 0, NULL,
                                  4, restrict_sids, &restricted)) goto fail;
    CloseHandle(primary); primary = NULL;
    CloseHandle(logon); logon = NULL;
    {
        TOKEN_MANDATORY_LABEL integrity;
        DWORD integrity_size;
        if (!ConvertStringSidToSidW(L"S-1-16-4096", &low_sid)) goto fail;
        memset(&integrity, 0, sizeof integrity);
        integrity.Label.Sid = low_sid;
        integrity.Label.Attributes = SE_GROUP_INTEGRITY;
        integrity_size = sizeof integrity + GetLengthSid(low_sid);
        if (!SetTokenInformation(restricted, TokenIntegrityLevel, &integrity, integrity_size)) goto fail;
        LocalFree(low_sid); low_sid = NULL;
    }

    if (ew_enable_privilege(SE_INCREASE_QUOTA_NAME)
        || ew_enable_privilege(SE_ASSIGNPRIMARYTOKEN_NAME)) goto fail;

    _snwprintf(command, MAX_PATH + 255, L"\"%ls\" efs-worker \"%ls\"", exe, pipe_name);
    command[MAX_PATH + 255] = 0;
    memset(&si, 0, sizeof si); si.StartupInfo.cb = sizeof si;
    memset(&pi, 0, sizeof pi);
    InitializeProcThreadAttributeList(NULL, 1, 0, &attributes_size);
    if (!attributes_size || !(attributes = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attributes_size))
        || !InitializeProcThreadAttributeList(attributes, 1, 0, &attributes_size)) {
        free(attributes);
        goto fail;
    }
    if (UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
                                  &mitigations, sizeof mitigations, NULL, NULL)) {
        si.lpAttributeList = attributes;
        created = CreateProcessAsUserW(restricted, exe, command, NULL, NULL, FALSE,
                                       CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                                       NULL, NULL, &si.StartupInfo, &pi);
    }
    DeleteProcThreadAttributeList(attributes);
    free(attributes);
    ew_disable_privilege(SE_INCREASE_QUOTA_NAME);
    ew_disable_privilege(SE_ASSIGNPRIMARYTOKEN_NAME);
    if (!created) goto fail;
    r->process = pi.hProcess;
    worker_thread = pi.hThread;

    r->job = CreateJobObjectW(NULL, NULL);
    if (!r->job) goto fail;
    memset(&job_limit, 0, sizeof job_limit);
    job_limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
                                               | JOB_OBJECT_LIMIT_ACTIVE_PROCESS
                                               | JOB_OBJECT_LIMIT_PROCESS_MEMORY
                                               | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    job_limit.BasicLimitInformation.ActiveProcessLimit = 1;
    job_limit.ProcessMemoryLimit = EW_MEMORY_LIMIT;
    if (!SetInformationJobObject(r->job, JobObjectExtendedLimitInformation,
                                 &job_limit, sizeof job_limit)
        || !AssignProcessToJobObject(r->job, r->process)) goto fail;
    /* There are no inherited handles: the worker receives only this pipe name. */
    if (ResumeThread(worker_thread) == (DWORD)-1) goto fail;
    CloseHandle(worker_thread); worker_thread = NULL;

    {
        OVERLAPPED ov;
        HANDLE waits[2];
        DWORD wait_result, ignored = 0, error;
        HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!event) goto fail;
        memset(&ov, 0, sizeof ov); ov.hEvent = event;
        if (ConnectNamedPipe(r->pipe, &ov)) connected = 1;
        else {
            error = GetLastError();
            if (error == ERROR_PIPE_CONNECTED) connected = 1;
            else if (error == ERROR_IO_PENDING) {
                waits[0] = event; waits[1] = r->process;
                wait_result = WaitForMultipleObjects(2, waits, FALSE, 15000);
                if (wait_result == WAIT_OBJECT_0
                    && GetOverlappedResult(r->pipe, &ov, &ignored, FALSE)) connected = 1;
                else {
                    CancelIoEx(r->pipe, &ov);
                    GetOverlappedResult(r->pipe, &ov, &ignored, TRUE);
                }
            }
        }
        CloseHandle(event);
    }
    if (!connected) goto fail;
    {
        DWORD hello_type = 0, hello_size = 0;
        BYTE *hello_body = NULL;
        if (ew_read_frame(r->pipe, &hello_type, &hello_body, &hello_size)
            || hello_type != EW_HELLO || hello_size != 0) {
            free(hello_body);
            goto fail;
        }
        free(hello_body);
    }
    if (!ew_pipe_client_is_worker(r->pipe, pi.dwProcessId, local_sid)) goto fail;
    mode = PIPE_READMODE_BYTE | PIPE_WAIT;
    if (!SetNamedPipeHandleState(r->pipe, &mode, NULL, NULL)) goto fail;

    InitializeCriticalSection(&r->lock);
    r->lock_initialized = 1;
    r->connected = 1;
    if (restricted) CloseHandle(restricted);
    if (logon) CloseHandle(logon);
    if (sd) LocalFree(sd);
    return 0;

fail:
    ew_disable_privilege(SE_SECURITY_NAME);
    ew_disable_privilege(SE_INCREASE_QUOTA_NAME);
    ew_disable_privilege(SE_ASSIGNPRIMARYTOKEN_NAME);
    if (worker_thread) CloseHandle(worker_thread);
    if (r->job) TerminateJobObject(r->job, ERROR_PROCESS_ABORTED);
    if (r->process) TerminateProcess(r->process, ERROR_PROCESS_ABORTED);
    if (r->pipe) { DisconnectNamedPipe(r->pipe); CloseHandle(r->pipe); }
    if (r->process) { WaitForSingleObject(r->process, 5000); CloseHandle(r->process); }
    if (r->job) CloseHandle(r->job);
    if (restricted) CloseHandle(restricted);
    if (primary) CloseHandle(primary);
    if (logon) CloseHandle(logon);
    if (low_sid) LocalFree(low_sid);
    if (sd) LocalFree(sd);
    memset(r, 0, sizeof *r);
    return -1;
}

/* Helpers below normalize the result frame's leading EFS return code. */
static int ew_remote_result(efs_remote *r, DWORD op, const void *in, DWORD inlen,
                            BYTE **data, DWORD *len)
{
    return ew_call(r, op, in, inlen, data, len);
}
#define EW_FREE_RESULT(p) free((p) - sizeof(int32_t))

int efs_remote_open(efs_remote *r, int want_write, efs_worker_meta *meta)
{
    BYTE *p = NULL; DWORD n = 0; int rc;
    rc = ew_remote_result(r, EW_OPEN, &want_write, sizeof want_write, &p, &n);
    if (rc == 0) {
        if (n != sizeof *meta) rc = -1;
        else memcpy(meta, p, sizeof *meta);
    }
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_sync(efs_remote *r)
{
    BYTE *p = NULL; DWORD n = 0; int rc = ew_remote_result(r, EW_SYNC, NULL, 0, &p, &n);
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_space(efs_remote *r, uint64_t *total, uint64_t *avail)
{
    BYTE *p = NULL; DWORD n = 0; int rc = ew_remote_result(r, EW_SPACE, NULL, 0, &p, &n);
    if (rc == 0 && n == 2 * sizeof(uint64_t)) { memcpy(total, p, sizeof *total); memcpy(avail, p + sizeof *total, sizeof *avail); }
    else if (rc == 0) rc = -1;
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_getattr(efs_remote *r, uint32_t ino, efs_stat *st)
{
    BYTE *p = NULL; DWORD n = 0; int rc = ew_remote_result(r, EW_GETATTR, &ino, sizeof ino, &p, &n);
    if (rc == 0 && n == sizeof *st) memcpy(st, p, sizeof *st); else if (rc == 0) rc = -1;
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_epoch(efs_remote *r, uint32_t ino, uint32_t *epoch)
{
    BYTE *p = NULL; DWORD n = 0; int rc = ew_remote_result(r, EW_EPOCH, &ino, sizeof ino, &p, &n);
    if (rc == 0 && n == sizeof *epoch) memcpy(epoch, p, sizeof *epoch); else if (rc == 0) rc = -1;
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_release(efs_remote *r, uint32_t ino)
{
    BYTE *p = NULL; DWORD n = 0; int rc = ew_remote_result(r, EW_RELEASE, &ino, sizeof ino, &p, &n);
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_lookup(efs_remote *r, const u16 *path, size_t len, efs_node *node)
{
    ew_path_request q; BYTE *in, *p = NULL; DWORD n = 0; int rc;
    if (len > 32767) return EFS_NAMEBAD;
    q.len = (uint32_t)len;
    in = (BYTE *)malloc(sizeof q + (DWORD)len * sizeof(u16)); if (!in) return EFS_IO;
    memcpy(in, &q, sizeof q); memcpy(in + sizeof q, path, len * sizeof(u16));
    rc = ew_remote_result(r, EW_LOOKUP, in, sizeof q + (DWORD)len * sizeof(u16), &p, &n);
    free(in);
    if (rc == 0 && n == sizeof *node) memcpy(node, p, sizeof *node); else if (rc == 0) rc = -1;
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_locked(efs_remote *r, const efs_node *node, int *locked)
{
    BYTE *p = NULL; DWORD n = 0; int rc = ew_remote_result(r, EW_LOCKED, node, sizeof *node, &p, &n);
    if (rc == 0 && n == sizeof *locked) memcpy(locked, p, sizeof *locked); else if (rc == 0) rc = -1;
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_read(efs_remote *r, uint32_t ino, uint64_t off, void *buf, uint32_t len, uint32_t *done)
{
    uint32_t total = 0;
    if (!done || (len && !buf) || (uint64_t)len > UINT64_MAX - off) return EFS_IO;
    while (total < len) {
        ew_read_request q;
        BYTE *p = NULL; DWORD n = 0; int rc;
        uint32_t step = len - total;
        ew_read_reply h;
        if (step > EW_IO_CHUNK) step = EW_IO_CHUNK;
        q.ino = ino; q.off = off + total; q.len = step;
        rc = ew_remote_result(r, EW_READ, &q, sizeof q, &p, &n);
        if (rc < 0 || n < sizeof h) { if (p) EW_FREE_RESULT(p); return EFS_IO; }
        memcpy(&h, p, sizeof h);
        if (h.rc || h.done > step || n != sizeof h + h.done) {
            EW_FREE_RESULT(p); return h.rc ? h.rc : EFS_IO;
        }
        if (h.done) memcpy((BYTE *)buf + total, p + sizeof h, h.done);
        total += h.done;
        EW_FREE_RESULT(p);
        if (h.done < step) break;
    }
    *done = total;
    return EFS_OK;
}
int efs_remote_write(efs_remote *r, uint32_t ino, uint64_t off, const void *buf, uint32_t len)
{
    uint32_t done = 0;
    if ((len && !buf) || (uint64_t)len > UINT64_MAX - off) return EFS_IO;
    while (done < len) {
        ew_write_request q;
        BYTE *in, *p = NULL; DWORD n = 0; int rc;
        uint32_t step = len - done;
        if (step > EW_IO_CHUNK) step = EW_IO_CHUNK;
        q.ino = ino; q.off = off + done; q.len = step;
        in = (BYTE *)malloc(sizeof q + step); if (!in) return EFS_IO;
        memcpy(in, &q, sizeof q); memcpy(in + sizeof q, (const BYTE *)buf + done, step);
        rc = ew_remote_result(r, EW_WRITE, in, sizeof q + step, &p, &n);
        free(in); if (p) EW_FREE_RESULT(p);
        if (rc) return rc;
        done += step;
    }
    return EFS_OK;
}
int efs_remote_truncate(efs_remote *r, uint32_t ino, uint64_t size)
{
    ew_truncate_request q = {ino, size}; BYTE *p = NULL; DWORD n = 0;
    int rc = ew_remote_result(r, EW_TRUNCATE, &q, sizeof q, &p, &n);
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_set_mtime(efs_remote *r, uint32_t ino, int64_t mtime)
{
    ew_mtime_request q = {ino, mtime}; BYTE *p = NULL; DWORD n = 0;
    int rc = ew_remote_result(r, EW_SET_MTIME, &q, sizeof q, &p, &n);
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_create(efs_remote *r, const u16 *path, size_t len, int isdir, efs_node *node)
{
    ew_create_request q; BYTE *in, *p = NULL; DWORD n = 0; int rc;
    if (len > 32767) return EFS_NAMEBAD;
    q.len = (uint32_t)len; q.isdir = isdir != 0;
    in = (BYTE *)malloc(sizeof q + (DWORD)len * sizeof(u16)); if (!in) return EFS_IO;
    memcpy(in, &q, sizeof q); memcpy(in + sizeof q, path, len * sizeof(u16));
    rc = ew_remote_result(r, EW_CREATE, in, sizeof q + (DWORD)len * sizeof(u16), &p, &n);
    free(in);
    if (rc == 0 && n == sizeof *node) memcpy(node, p, sizeof *node); else if (rc == 0) rc = -1;
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_can_remove(efs_remote *r, const efs_node *node)
{
    BYTE *p = NULL; DWORD n = 0; int rc = ew_remote_result(r, EW_CAN_REMOVE, node, sizeof *node, &p, &n);
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_remove(efs_remote *r, const u16 *path, size_t len)
{
    ew_remove_request q; BYTE *in, *p = NULL; DWORD n = 0; int rc;
    if (len > 32767) return EFS_NAMEBAD;
    q.len = (uint32_t)len;
    in = (BYTE *)malloc(sizeof q + (DWORD)len * sizeof(u16)); if (!in) return EFS_IO;
    memcpy(in, &q, sizeof q); memcpy(in + sizeof q, path, len * sizeof(u16));
    rc = ew_remote_result(r, EW_REMOVE, in, sizeof q + (DWORD)len * sizeof(u16), &p, &n);
    free(in); if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_rename(efs_remote *r, const u16 *from, size_t flen, const u16 *to, size_t tlen, int replace)
{
    ew_rename_request q; BYTE *in, *p = NULL; DWORD n = 0; int rc;
    if (flen > 32767 || tlen > 32767) return EFS_NAMEBAD;
    q.flen = (uint32_t)flen; q.tlen = (uint32_t)tlen; q.replace = replace != 0;
    in = (BYTE *)malloc(sizeof q + ((DWORD)flen + (DWORD)tlen) * sizeof(u16)); if (!in) return EFS_IO;
    memcpy(in, &q, sizeof q); memcpy(in + sizeof q, from, flen * sizeof(u16));
    memcpy(in + sizeof q + flen * sizeof(u16), to, tlen * sizeof(u16));
    rc = ew_remote_result(r, EW_RENAME, in, sizeof q + ((DWORD)flen + (DWORD)tlen) * sizeof(u16), &p, &n);
    free(in); if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_dir_page(efs_remote *r, uint32_t ino, const u16 *marker, size_t marker_len, efs_worker_dir *page)
{
    ew_dir_request q; BYTE *in, *p = NULL; DWORD n = 0; int rc; size_t need;
    if (marker_len > EFS_NAME - 1) return EFS_NAMEBAD;
    q.ino = ino; q.marker_len = (uint32_t)marker_len;
    in = (BYTE *)malloc(sizeof q + (DWORD)marker_len * sizeof(u16)); if (!in) return EFS_IO;
    memcpy(in, &q, sizeof q);
    if (marker_len) memcpy(in + sizeof q, marker, marker_len * sizeof(u16));
    rc = ew_remote_result(r, EW_DIR_PAGE, in, sizeof q + (DWORD)marker_len * sizeof(u16), &p, &n);
    free(in);
    if (rc == 0) {
        ew_dir_header h;
        if (n < sizeof h) rc = -1;
        else {
            memcpy(&h, p, sizeof h);
            need = sizeof h + (size_t)h.count * sizeof(efs_worker_dirent);
            if (h.count > EFS_WORKER_DIR_ENTRIES || n != need) rc = -1;
            else {
                memset(page, 0, sizeof *page);
                page->count = h.count; page->more = h.more;
                if (h.count) memcpy(page->entry, p + sizeof h, h.count * sizeof(efs_worker_dirent));
            }
        }
    }
    if (p) EW_FREE_RESULT(p);
    return rc;
}
int efs_remote_set_write_failed(efs_remote *r)
{
    BYTE *p = NULL; DWORD n = 0; int rc = ew_remote_result(r, EW_SET_WRITE_FAILED, NULL, 0, &p, &n);
    if (p) EW_FREE_RESULT(p);
    return rc;
}

void efs_remote_stop(efs_remote *r)
{
    if (!r) return;
    if (r->connected) {
        BYTE *p = NULL; DWORD n = 0;
        (void)ew_remote_result(r, EW_SHUTDOWN, NULL, 0, &p, &n);
        if (p) EW_FREE_RESULT(p);
        r->connected = 0;
    }
    if (r->process && WaitForSingleObject(r->process, 5000) != WAIT_OBJECT_0) {
        if (r->job) TerminateJobObject(r->job, ERROR_PROCESS_ABORTED);
        else TerminateProcess(r->process, ERROR_PROCESS_ABORTED);
        WaitForSingleObject(r->process, 5000);
    }
    if (r->pipe) { DisconnectNamedPipe(r->pipe); CloseHandle(r->pipe); }
    if (r->process) CloseHandle(r->process);
    if (r->job) CloseHandle(r->job);
    if (r->lock_initialized) DeleteCriticalSection(&r->lock);
    memset(r, 0, sizeof *r);
}
