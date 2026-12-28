#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "broker_range.h"

static void valid(uint64_t base, uint64_t length, uint64_t disk_length,
                  uint32_t sector, uint64_t off, uint32_t bytes, int write, int allowed,
                  uint64_t disk_off, uint64_t buffer_off, uint32_t span_bytes)
{
    broker_io_span span;
    assert(broker_io_range(base, length, disk_length, sector, off, bytes,
                           write, allowed, &span) == 0);
    assert(span.disk_offset == disk_off);
    assert(span.buffer_offset == buffer_off);
    assert(span.span == span_bytes);
}

static void invalid(uint64_t base, uint64_t length, uint64_t disk_length,
                    uint32_t sector, uint64_t off, uint32_t bytes, int write, int allowed)
{
    broker_io_span span;
    assert(broker_io_range(base, length, disk_length, sector, off, bytes,
                           write, allowed, &span) != 0);
}

int main(void)
{
    const uint64_t base = 1024u * 1024u;
    const uint64_t length = 8u * 1024u * 1024u;
    const uint64_t disk_length = base + length;

    valid(base, length, disk_length, 512, 0, 1, 0, 0, base, 0, 512);
    valid(base, length, disk_length, 512, 511, 2, 0, 0, base, 511, 1024);
    valid(base, length, disk_length, 4096, 4095, 2, 0, 0, base, 4095, 8192);
    valid(base, length, disk_length, 4096, length - 4096, 4096, 1, 1,
          base + length - 4096, 0, 4096);
    valid(base, length, disk_length, 4096, length - 1, 1, 0, 0,
          base + length - 4096, 4095, 4096);
    valid(0, 0, 1024, 512, 123, 17, 0, 0, 0, 123, 512);

    /* A logical range may fit while its physical-sector RMW would cross the edge. */
    invalid(base, length - 1, disk_length, 4096, length - 2, 1, 0, 0);
    invalid(base, length, disk_length, 512, length, 1, 0, 0);
    invalid(base, length, disk_length, 512, UINT64_MAX, 8, 0, 0);
    invalid(UINT64_MAX - 100, 0, UINT64_MAX, 512, 90, 20, 0, 0);
    invalid(UINT64_MAX - 100, 200, UINT64_MAX, 512, 0, 1, 0, 0);
    invalid(base, length, disk_length - 1, 512, 0, 1, 0, 0);
    invalid(base, length, disk_length, 512, 0, 1, 1, 0);
    invalid(0, 0, 1024, 512, 0, 1, 1, 1);
    invalid(base + 1, length, disk_length, 512, 0, 1, 0, 0);
    invalid(base, length, disk_length, 0, 0, 1, 0, 0);
    invalid(base, length, disk_length, 512, 0, 0, 0, 0);
    invalid(base, length, 0, 512, 0, 1, 0, 0);

    puts("broker partition-range tests passed");
    return 0;
}
