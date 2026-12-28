/* Restricted filesystem parser worker IPC. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef EXTWINDOWS_EFS_WORKER_H
#define EXTWINDOWS_EFS_WORKER_H

#include <windows.h>
#include "efs.h"

typedef int (*efs_broker_io_fn)(void *ctx, int operation, uint64_t off, void *buf, uint32_t len);

typedef struct {
    int writable;
    int replayed;
    char why_ro[128];
    uint8_t uuid[16];
    char label[17];
} efs_worker_meta;

#define EFS_WORKER_DIR_ENTRIES 256
typedef struct {
    uint32_t ino;
    efs_stat st;
    uint16_t name_len;
    u16 name[EFS_NAME];
} efs_worker_dirent;
typedef struct {
    uint32_t count;
    uint32_t more;
    efs_worker_dirent entry[EFS_WORKER_DIR_ENTRIES];
} efs_worker_dir;

typedef struct {
    HANDLE pipe;
    HANDLE process;
    HANDLE job;
    CRITICAL_SECTION lock;
    efs_broker_io_fn io;
    void *io_ctx;
    int lock_initialized;
    int connected;
} efs_remote;

int efs_remote_start(efs_remote *r, efs_broker_io_fn io, void *io_ctx);
void efs_remote_stop(efs_remote *r);
int efs_remote_open(efs_remote *r, int want_write, efs_worker_meta *meta);
int efs_remote_sync(efs_remote *r);
int efs_remote_space(efs_remote *r, uint64_t *total, uint64_t *avail);
int efs_remote_getattr(efs_remote *r, uint32_t ino, efs_stat *st);
int efs_remote_epoch(efs_remote *r, uint32_t ino, uint32_t *epoch);
int efs_remote_lookup(efs_remote *r, const u16 *path, size_t len, efs_node *node);
int efs_remote_locked(efs_remote *r, const efs_node *node, int *locked);
int efs_remote_read(efs_remote *r, uint32_t ino, uint64_t off, void *buf, uint32_t len, uint32_t *done);
int efs_remote_write(efs_remote *r, uint32_t ino, uint64_t off, const void *buf, uint32_t len);
int efs_remote_truncate(efs_remote *r, uint32_t ino, uint64_t size);
int efs_remote_set_mtime(efs_remote *r, uint32_t ino, int64_t mtime);
int efs_remote_create(efs_remote *r, const u16 *path, size_t len, int isdir, efs_node *node);
int efs_remote_can_remove(efs_remote *r, const efs_node *node);
int efs_remote_remove(efs_remote *r, const u16 *path, size_t len);
int efs_remote_rename(efs_remote *r, const u16 *from, size_t flen,
                      const u16 *to, size_t tlen, int replace);
int efs_remote_dir_page(efs_remote *r, uint32_t ino, const u16 *marker,
                         size_t marker_len, efs_worker_dir *page);
int efs_remote_uuid(efs_remote *r, uint8_t uuid[16]);
int efs_remote_set_write_failed(efs_remote *r);
int efs_worker_main(const wchar_t *pipe_name);

#endif
