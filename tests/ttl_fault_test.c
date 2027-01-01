#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "ttl.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* The real timer cannot fire for a minute. Advance only this calling
 * thread's clock to test admission independently of the collector. */
static _Thread_local int freeze_clock;
static _Thread_local struct timespec frozen;
int __real_clock_gettime(clockid_t id, struct timespec *value);
int __wrap_clock_gettime(clockid_t id, struct timespec *value) {
    if (id == CLOCK_BOOTTIME && freeze_clock) {
        *value = frozen;
        return 0;
    }
    return __real_clock_gettime(id, value);
}

static int interrupt_growth;
ssize_t __real_pwrite64(int fd, const void *p, size_t n, off_t offset);
ssize_t __wrap_pwrite64(int fd, const void *p, size_t n, off_t offset) {
    if (interrupt_growth && offset == 4096 && n == 4096)
        return __real_pwrite64(fd, p, 17, offset);
    if (interrupt_growth && offset == 4113) {
        errno = ENOSPC;
        return -1;
    }
    return __real_pwrite64(fd, p, n, offset);
}

int main(void) {
    char directory[] = "/tmp/ttl-fault-XXXXXX";
    assert(mkdtemp(directory));
    ttl_store *s = ttl_open(directory, 16, 8192, 60000);
    assert(s);
    assert(!clock_gettime(CLOCK_BOOTTIME, &frozen));
    freeze_clock = 1;
    uint64_t ram, file, next = 0;
    unsigned char data[4096], output[4096];
    memset(data, 0xed, sizeof(data));
    assert(!ttl_put(s, data, 16, 60000, &ram));
    assert(!ttl_put(s, data, 4096, 60000, &file));
    interrupt_growth = 1;
    assert(ttl_put(s, data, 4096, 60000, &next) == -1 && errno == ENOSPC);
    interrupt_growth = 0;
    struct ttl_stats stats;
    assert(!ttl_stats(s, &stats));
    assert(next == 0 && stats.objects == 2 && stats.file_bytes == 4096);
    assert(stats.reserved_bytes == 4113);
    memset(output, 0x17, sizeof(output));
    assert(!ttl_put(s, output, 4096, 60000, &next));
    assert(!ttl_stats(s, &stats) && stats.reserved_bytes == 8192);
    frozen.tv_sec += 60;
    struct timespec deadline = frozen;
    if (!frozen.tv_nsec) {
        frozen.tv_nsec = 1000000000;
        --frozen.tv_sec;
    }
    --frozen.tv_nsec;
    uint32_t count;
    assert(!ttl_get(s, file, output, sizeof(output), &count));
    assert(count == 4096 && !memcmp(output, data, count));
    assert(!ttl_get(s, ram, output, sizeof(output), &count));
    assert(count == 16 && !memcmp(output, data, count));
    frozen = deadline;
    assert(ttl_get(s, ram, output, sizeof(output), &count) < 0 && errno == ENOENT);
    assert(ttl_get(s, file, output, sizeof(output), &count) < 0 && errno == ENOENT);
    assert(ttl_get(s, next, output, sizeof(output), &count) < 0 && errno == ENOENT);
    assert(!ttl_put(s, data, 4096, 60000, &next));
    assert(!ttl_stats(s, &stats) && stats.objects == 1 && stats.reserved_bytes == 4096);
    ttl_close(s);
    assert(!rmdir(directory));
    puts("PASS: partial append-fat reservation, retry and exact BOOTTIME expiry");
    return 0;
}
