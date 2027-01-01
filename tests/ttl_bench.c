/* Link this same workload against each store with --wrap=clock_gettime.
 * Only the client thread advances BOOTTIME. Real timers are an hour away. */
#define _GNU_SOURCE
#include "ttl.h"
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { prices = 1000, hour_ms = 3600000, trials = 11, budget = 4096 };
enum pattern { equal, staggered, jitter, descending };
enum phase { fill, read_all, refresh, halfway, survivors, refill, empty, phases };
static const char *const names[] = {
    "put", "get", "refresh", "sweep_499.5ms", "sweep_1s", "refill", "drain"
};
static const unsigned calls[] = {prices, prices, 1, 1, 1, prices - 1, 1};
static char directory[] = "/tmp/ttl-bench-XXXXXX";
static unsigned char values[prices][2];
static const unsigned char fresh[2] = {0x42, 0x99};
static _Thread_local struct timespec now;
static struct ttl_stats usage[phases];
static uint64_t elapsed[phases][trials];

int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t clock, struct timespec *value) {
    if (clock != CLOCK_BOOTTIME || !now.tv_sec)
        return __real_clock_gettime(clock, value);
    *value = now;
    return 0;
}

static uint64_t ticks(void) {
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

static void record(ttl_store *s, unsigned trial, enum phase p,
                   uint64_t start, unsigned objects) {
    elapsed[p][trial] = ticks() - start;
    struct ttl_stats u;
    assert(!ttl_stats(s, &u) && u.objects == objects);
    assert(u.ram_bytes + u.file_bytes == 2 * objects);
    assert(u.reserved_bytes == (u.file_bytes ? budget : 0));
    if (!objects) assert(!u.index_bytes);
    if (trial) assert(usage[p].index_bytes == u.index_bytes);
    usage[p] = u;
}

/* A rejected PUT runs foreground expiration without adding a sentinel.
 * Time includes placement and refusal. STATS itself is passive. */
static void sweep(ttl_store *s, unsigned trial, enum phase p, unsigned objects) {
    static const unsigned char too_large[budget + 1];
    uint64_t unused, start = ticks();
    assert(ttl_put(s, too_large, sizeof(too_large), hour_ms, &unused) < 0);
    assert(errno == ENOSPC);
    record(s, trial, p, start, objects);
}

static void check(ttl_store *s, uint64_t id, const unsigned char *expected) {
    unsigned char copy[2];
    uint32_t size;
    int rc = ttl_get(s, id, copy, sizeof(copy), &size);
    if (expected) assert(!rc && size == 2 && !memcmp(expected, copy, 2));
    else assert(rc < 0 && errno == ENOENT);
}

static void run(unsigned trial, uint32_t ram, enum pattern pattern) {
    long schedule[prices], due[prices];
    uint32_t lifetime[prices];
    /* For the descending control, publish together and vary only TTL.
     * Keep the same set of deadlines and the same placement as staggered. */
    uint32_t threshold = pattern == descending ? hour_ms + prices - 1 : hour_ms;
    for (unsigned i = 0; i < prices; ++i) {
        schedule[i] = pattern == equal || pattern == descending ? 0 : 1000000L * i;
        if (pattern == jitter) schedule[i] += (i * i) % 1009;
        lifetime[i] = pattern == descending ? threshold - i : hour_ms;
        due[i] = schedule[i] + (long)(lifetime[i] - hour_ms) * 1000000L;
    }
    ttl_store *s = ttl_open(directory, ram, budget, threshold);
    assert(s);
    assert(!__real_clock_gettime(CLOCK_BOOTTIME, &now));
    time_t origin = ++now.tv_sec;
    uint64_t ids[prices], replacement, reused[prices];
    unsigned char copies[prices][2];
    uint32_t sizes[prices];
    uint64_t start = ticks();
    for (unsigned i = 0; i < prices; ++i) {
        now.tv_nsec = schedule[i];
        assert(!ttl_put(s, values[i], 2, lifetime[i], &ids[i]));
    }
    record(s, trial, fill, start, prices);
    start = ticks();
    for (unsigned i = 0; i < prices; ++i)
        assert(!ttl_get(s, ids[i], copies[i], 2, &sizes[i]));
    record(s, trial, read_all, start, prices);
    for (unsigned i = 0; i < prices; ++i) assert(sizes[i] == 2);
    assert(!memcmp(copies, values, sizeof(values)));

    now = (struct timespec){origin + 3599, 999000000};
    start = ticks();
    assert(!ttl_put(s, fresh, 2, hour_ms, &replacement));
    record(s, trial, refresh, start, prices + 1);
    check(s, ids[0], values[0]);
    now = (struct timespec){origin + 3600, 499500000};
    sweep(s, trial, halfway, pattern == equal ? 1 : 501);
    for (unsigned i = 0; i < prices; ++i)
        check(s, ids[i], due[i] > now.tv_nsec ? values[i] : NULL);
    check(s, replacement, fresh);
    now = (struct timespec){origin + 3601, 0};
    sweep(s, trial, survivors, 1);
    check(s, replacement, fresh);

    start = ticks();
    for (unsigned i = 1; i < prices; ++i) {
        now.tv_nsec = schedule[i];
        assert(!ttl_put(s, values[i], 2, lifetime[i], &reused[i]));
    }
    record(s, trial, refill, start, prices);
    for (unsigned i = 0; i < prices; ++i) {
        check(s, ids[i], NULL);
        if (i) check(s, reused[i], values[i]);
    }
    check(s, replacement, fresh);

    /* Walk the replacement and refill deadlines in order. Do all equal
     * pre-deadline reads together so the boot clock never goes backwards. */
    now = (struct timespec){origin + 7199, 998999999};
    check(s, replacement, fresh);
    ++now.tv_nsec;
    check(s, replacement, NULL);
    if (pattern == equal) {
        now = (struct timespec){origin + 7200, 999999999};
        for (unsigned i = 1; i < prices; ++i) check(s, reused[i], values[i]);
        now = (struct timespec){origin + 7201, 0};
    }
    for (unsigned k = 1; k < prices; ++k) {
        unsigned i = pattern == descending ? prices - k : k;
        if (pattern != equal) {
            now = due[i] ? (struct timespec){origin + 7201, due[i] - 1}
                         : (struct timespec){origin + 7200, 999999999};
            check(s, reused[i], values[i]);
            now = (struct timespec){origin + 7201, due[i]};
        }
        check(s, reused[i], NULL);
    }
    now = (struct timespec){origin + 7202, 0};
    sweep(s, trial, empty, 0);
    ttl_close(s);
}

static int compare(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void measure(const char *policy, uint32_t ram, enum pattern pattern) {
    const char *patterns[] = {"equal", "staggered", "jitter", "descending"};
    for (unsigned i = 0; i < trials; ++i) run(i, ram, pattern);
    for (unsigned p = 0; p < phases; ++p) {
        qsort(elapsed[p], trials, sizeof(uint64_t), compare);
        struct ttl_stats u = usage[p];
        printf("%s\t%s\t%s\t%u\t%u\t%u\t%u\t%u\t%u\t%" PRIu64 "\n",
               policy, patterns[pattern], names[p], u.objects, u.ram_bytes,
               u.file_bytes, u.reserved_bytes, u.index_bytes, calls[p],
               elapsed[p][trials ÷ 2] ÷ calls[p]);
    }
}

int main(void) {
    assert(mkdtemp(directory));
    for (unsigned i = 0; i < prices; ++i) {
        values[i][0] = (unsigned char)i;
        values[i][1] = (unsigned char)(i >> 8);
    }
    puts("policy\tpattern\tphase\tobjects\tram_bytes\tfile_bytes\treserved_bytes"
         "\tindex_bytes\tcalls\tmedian_ns_per_call");
    for (enum pattern p = equal; p <= descending; ++p) {
        measure("ample", 4096, p);
        measure("limited", 1000, p);
        measure("file", 0, p);
    }
    assert(!rmdir(directory));
    return 0;
}
