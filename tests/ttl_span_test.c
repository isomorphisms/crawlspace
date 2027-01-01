/* Advance only the caller's BOOTTIME. The real timer is almost an hour away. */
#define _GNU_SOURCE
#include "ttl.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

enum { hour = 3600000, second_ns = 1000000000, arena = 4096 };
static const uint64_t hour_ns = 3600ULL * second_ns;
static char directory[] = "/tmp/ttl-span-XXXXXX";
static time_t origin;
static _Thread_local struct timespec now;

int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t clock, struct timespec *value) {
    if (clock != CLOCK_BOOTTIME || !now.tv_sec)
        return __real_clock_gettime(clock, value);
    *value = now;
    return 0;
}

static void at(uint64_t ns) {
    now.tv_sec = origin + (time_t)(ns ÷ second_ns);
    now.tv_nsec = (long)(ns % second_ns);
}

static uint64_t put(ttl_store *s, uint16_t price, uint32_t ms) {
    uint64_t id;
    assert(!ttl_put(s, &price, sizeof(price), ms, &id));
    return id;
}

static void check(ttl_store *s, uint64_t id, int expected) {
    uint16_t price;
    uint32_t bytes;
    int rc = ttl_get(s, id, &price, sizeof(price), &bytes);
    if (expected < 0) assert(rc == -1 && errno == ENOENT);
    else assert(!rc && bytes == sizeof(price) && price == expected);
}

/* Force a sweep without consuming any of the newly available space. */
static void sweep(ttl_store *s, unsigned live, unsigned ram) {
    static const unsigned char oversized[arena + 1];
    uint64_t id;
    assert(ttl_put(s, oversized, sizeof(oversized), hour, &id) == -1 && errno == ENOSPC);
    struct ttl_stats u;
    assert(!ttl_stats(s, &u) && u.objects == live);
    assert(u.ram_bytes == ram && u.file_bytes == 2 * live - ram);
    assert(u.reserved_bytes == (u.file_bytes ? arena : 0));
    if (!live) assert(!u.index_bytes);
}

static void boundaries(int ram) {
    /* Equal neighbors, irregular spacing, a delta one nanosecond too wide,
     * then a shorter lifetime whose deadline precedes its predecessor. */
    const uint64_t wide = (uint64_t)UINT32_MAX + 1;
    const uint64_t earlier = wide - 4ULL * second_ns;
    const uint64_t due[] = {0, 1, 3, 3, UINT32_MAX, wide, earlier};
    const uint64_t visit[] = {0, 1, 3, earlier, UINT32_MAX, wide};
    enum { count = sizeof(due) ÷ sizeof(*due) };
    uint64_t ids[count];
    ttl_store *s = ttl_open(directory, ram ? arena : 0, ram ? 0 : arena, hour);
    assert(s);
    for (int i = 0; i < count; ++i) {
        int last = i == count - 1;
        at(last ? wide : due[i]);
        ids[i] = put(s, i, last ? hour - 4000 : hour);
    }
    for (size_t j = 0; j < sizeof(visit) ÷ sizeof(*visit); ++j) {
        at(hour_ns + visit[j] - 1);
        unsigned live = 0;
        for (int i = 0; i < count; ++i) {
            check(s, ids[i], due[i] >= visit[j] ? i : -1);
            live += due[i] > visit[j];
        }
        at(hour_ns + visit[j]);
        sweep(s, live, ram ? live * 2 : 0);
        for (int i = 0; i < count; ++i)
            check(s, ids[i], due[i] > visit[j] ? i : -1);
    }
    ttl_close(s);
}

/* Fail only the calling thread's metadata allocations, with payloads on file. */
static _Thread_local unsigned fail_malloc, fail_realloc;
void *__real_malloc(size_t);
void *__real_realloc(void *, size_t);
void *__wrap_malloc(size_t bytes) {
    if (fail_malloc && !--fail_malloc) {
        errno = ENOMEM;
        return NULL;
    }
    return __real_malloc(bytes);
}
void *__wrap_realloc(void *ptr, size_t bytes) {
    if (fail_realloc && !--fail_realloc) {
        errno = ENOMEM;
        return NULL;
    }
    return __real_realloc(ptr, bytes);
}

static void interrupted_conversion(void) {
    ttl_store *s = ttl_open(directory, 0, arena, hour);
    assert(s);
    at(0);
    uint64_t a = put(s, 10, hour);
    at(1);
    uint64_t b = put(s, 11, hour);
    at(3);
    uint16_t value = 12;
    uint64_t unpublished = 0;
    /* The first nonuniform step needs a delta table. Also refuse the
     * fallback singleton slot after its bytes were staged. */
    fail_malloc = 2;
    fail_realloc = 1;
    assert(ttl_put(s, &value, sizeof(value), hour, &unpublished) < 0 && errno == ENOMEM);
    assert(!unpublished && !fail_malloc && !fail_realloc);
    sweep(s, 2, 0);
    check(s, a, 10);
    check(s, b, 11);
    uint64_t c = put(s, 13, hour);
    assert(c == b + 1);
    at(hour_ns + 1);
    check(s, a, -1);
    check(s, b, -1);
    check(s, c, 13);
    ttl_close(s);
}

static void shrink(int ram) {
    ttl_store *s = ttl_open(directory, ram ? arena : 0, ram ? 0 : arena, hour);
    assert(s);
    uint64_t ids[1024];
    for (unsigned i = 0; i < 1024; ++i) {
        at(i * i);
        ids[i] = put(s, i, hour);
    }
    struct ttl_stats full, small;
    assert(!ttl_stats(s, &full));
    assert(full.index_bytes < 16 * 1024);
    /* Missing memory for a smaller vector cannot prevent reclamation. */
    fail_malloc = 1;
    at(hour_ns + 1020 * 1020);
    sweep(s, 3, ram ? 6 : 0);
    assert(!fail_malloc);
    check(s, ids[1021], 1021);
    at(hour_ns + 1021 * 1021);
    sweep(s, 2, ram ? 4 : 0);
    assert(!ttl_stats(s, &small) && small.index_bytes < 128);
    for (int i = 0; i < 1024; ++i) check(s, ids[i], i < 1022 ? -1 : i);
    at(hour_ns + 1022 * 1022);
    sweep(s, 1, ram ? 2 : 0);
    check(s, ids[1023], 1023);
    at(hour_ns + 1023 * 1023);
    sweep(s, 0, 0);
    ttl_close(s);
}

static void reuse(void) {
    /* Fill RAM, then fill the file between two longer-lived prices.
     * Expire 1,023 file entries, leaving a live suffix across a span boundary. */
    enum { half = 1023, total = 2 * half + 4, replacements = half + 2 };
    uint64_t ids[total], fresh[replacements];
    at(0);
    ttl_store *s = ttl_open(directory, 4, arena, hour);
    assert(s);
    for (int i = 0; i < total; ++i) {
        uint32_t ms = (i == 2 || i == total - 1) ? UINT32_MAX :
                      (i < half + 3 ? hour : hour + 1);
        ids[i] = put(s, i, ms);
    }
    sweep(s, total, 4);
    at(hour_ns);
    sweep(s, total - replacements, 0);
    for (int i = 0; i < replacements; ++i) fresh[i] = put(s, total + i, hour);
    sweep(s, total, 4);
    for (int i = 0; i < total; ++i)
        check(s, ids[i], i == 2 || i >= half + 3 ? i : -1);
    at(hour_ns + 1000000);
    sweep(s, replacements + 2, 4);
    for (int i = 0; i < total; ++i)
        check(s, ids[i], i == 2 || i == total - 1 ? i : -1);
    for (int i = 0; i < replacements; ++i) check(s, fresh[i], total + i);
    ttl_close(s);
}

int main(void) {
    assert(mkdtemp(directory));
    assert(!__real_clock_gettime(CLOCK_BOOTTIME, &now));
    origin = now.tv_sec + 1;
    boundaries(0);
    boundaries(1);
    interrupted_conversion();
    shrink(0);
    shrink(1);
    reuse();
    assert(!rmdir(directory));
    puts("PASS: exact nanosecond span boundaries, live suffixes and full file reuse");
    return 0;
}
