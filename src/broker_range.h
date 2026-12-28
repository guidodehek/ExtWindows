/* Partition-bound broker I/O range validation. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef EXTWINDOWS_BROKER_RANGE_H
#define EXTWINDOWS_BROKER_RANGE_H

#include <stdint.h>

typedef struct {
    uint64_t disk_offset;
    uint64_t buffer_offset;
    uint32_t span;
} broker_io_span;

/* Validate both the logical request and the sector-rounded physical transfer.
 * A len of zero describes an unbounded whole-disk read-only scan source. */
static inline int broker_io_range(uint64_t partition_base, uint64_t partition_len,
                                  uint64_t disk_length, uint32_t sector_size, uint64_t offset,
                                  uint32_t bytes, int write, int write_allowed,
                                  broker_io_span *span)
{
    uint64_t absolute, request_end, first, end, partition_end;
    if (!span || !disk_length || !sector_size || !bytes) return -1;
    if (write && (!partition_len || !write_allowed)) return -1;
    if (partition_len) {
        if (partition_base > disk_length || partition_len > disk_length - partition_base
            || offset > partition_len || bytes > partition_len - offset) return -1;
    }
    if (offset > UINT64_MAX - partition_base) return -1;
    absolute = partition_base + offset;
    if (bytes > UINT64_MAX - absolute) return -1;
    request_end = absolute + bytes;
    if (request_end > UINT64_MAX - (sector_size - 1)) return -1;
    first = absolute - absolute % sector_size;
    end = ((request_end + sector_size - 1) / sector_size) * sector_size;
    if (partition_len) {
        if (partition_base > UINT64_MAX - partition_len) return -1;
        partition_end = partition_base + partition_len;
        if (first < partition_base || end > partition_end) return -1;
    }
    if (end < first || end - first > 0x7fffffffU) return -1;
    if (first > disk_length || end - first > disk_length - first) return -1;
    span->disk_offset = first;
    span->buffer_offset = absolute - first;
    span->span = (uint32_t)(end - first);
    return 0;
}

#endif
