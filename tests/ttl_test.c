#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ttl.h"

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition) do {                                                 \
    if (!(condition)) {                                                      \
        fprintf(stderr, "FAIL ttl_test.c:%d %s (errno %d)\n",                \
                __LINE__, #condition, errno);                                \
        exit(1);                                                             \
    }                                                                        \
} while (0)

#define REJECT(call, error) do {                                             \
    errno = 0;                                                               \
    CHECK((call) == -1 && errno == (error));                                 \
} while (0)

enum { file_limit = 4096, short_limit = 30000, long_life = 60000 };
static const unsigned char sample[] = {0, 0xff, 0, 0x80, 3, 4, 5, 0};

static uint64_t put(ttl_store *store, const void *data, uint32_t size, uint32_t ms) {
    uint64_t id;
    CHECK(ttl_put(store, data, size, ms, &id) == 0);
    return id;
}

static void expect_bytes(ttl_store *store, uint64_t id, const void *data, uint32_t size) {
    unsigned char actual[file_limit];
    uint32_t count = 0;
    CHECK(size <= sizeof(actual));
    CHECK(ttl_get(store, id, actual, size, &count) == 0);
    CHECK(count == size && memcmp(actual, data, size) == 0);
}

static void expect_usage(ttl_store *store, uint32_t objects, uint32_t ram, uint32_t file) {
    struct ttl_stats snapshot;
    CHECK(ttl_stats(store, &snapshot) == 0);
    CHECK(snapshot.objects == objects);
    CHECK(snapshot.ram_bytes == ram && snapshot.file_bytes == file);
    CHECK(snapshot.reserved_bytes >= file && snapshot.reserved_bytes <= file_limit);
    if (!file) CHECK(snapshot.reserved_bytes == 0);
    if (!objects) CHECK(snapshot.index_bytes == 0);
}

/* Look only at descriptors for this test directory. This observes release
 * without making any store calls that could perform lazy cleanup. */
static int spill_count(const char *directory) {
    DIR *descriptors = opendir("/proc/self/fd");
    CHECK(descriptors != NULL);
    size_t prefix = strlen(directory);
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(descriptors)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        char path[512];
        ssize_t length = readlinkat(dirfd(descriptors), entry->d_name, path, sizeof(path));
        if (length < 0 && errno == ENOENT) continue; /* closed during observation */
        CHECK(length >= 0);
        if ((size_t)length <= prefix || memcmp(path, directory, prefix) ||
            path[prefix] != '/') continue;
        struct stat status;
        if (fstatat(dirfd(descriptors), entry->d_name, &status, 0) != 0) {
            CHECK(errno == ENOENT);
            continue;
        }
        if (!S_ISREG(status.st_mode)) continue;
        CHECK(status.st_nlink == 0 && status.st_size <= file_limit);
        count++;
    }
    CHECK(closedir(descriptors) == 0);
    return count;
}

static void mixed(const char *directory) {
    ttl_store *store = ttl_open(directory, sizeof(sample), file_limit, short_limit);
    CHECK(store != NULL);
    uint64_t unused;
    REJECT(ttl_put(store, sample, sizeof(sample), 0, &unused), EINVAL);
    REJECT(ttl_put(store, sample, 0, short_limit, &unused), EINVAL);
    unsigned char oversized[file_limit + 1] = {0};
    REJECT(ttl_put(store, oversized, sizeof(oversized), long_life, &unused), ENOSPC);
    expect_usage(store, 0, 0, 0);

    unsigned char buffer[sizeof(sample)];
    memcpy(buffer, sample, sizeof(sample));
    uint64_t disk = put(store, buffer, sizeof(buffer), short_limit + 1);
    expect_usage(store, 1, 0, sizeof(sample));
    uint64_t ram = put(store, buffer, sizeof(buffer), short_limit);
    uint64_t overflow = put(store, sample + 1, 1, short_limit);
    CHECK(ram != disk && overflow != ram && overflow != disk);
    memset(buffer, 0, sizeof(buffer));
    expect_usage(store, 3, sizeof(sample), sizeof(sample) + 1);
    CHECK(spill_count(directory) == 1);
    uint32_t length;
    REJECT(ttl_get(store, ram, buffer, sizeof(buffer) - 1, &length), EMSGSIZE);
    REJECT(ttl_get(store, disk, buffer, sizeof(buffer) - 1, &length), EMSGSIZE);
    expect_bytes(store, disk, sample, sizeof(sample));
    expect_bytes(store, ram, sample, sizeof(sample));
    expect_bytes(store, overflow, sample + 1, 1);
    expect_bytes(store, disk, sample, sizeof(sample));
    ttl_close(store);
    CHECK(spill_count(directory) == 0);
}

static void unavailable_spill(const char *directory) {
    char missing[128];
    int length = snprintf(missing, sizeof(missing), "%s/absent", directory);
    CHECK(length > 0 && (size_t)length < sizeof(missing));
    ttl_store *store = ttl_open(missing, sizeof(sample), file_limit, short_limit);
    CHECK(store != NULL);
    uint64_t ram = put(store, sample, sizeof(sample), short_limit);
    uint64_t unused;
    CHECK(ttl_put(store, sample, sizeof(sample), long_life, &unused) == -1);
    expect_usage(store, 1, sizeof(sample), 0);
    expect_bytes(store, ram, sample, sizeof(sample));
    CHECK(mkdir(missing, 0700) == 0);
    uint64_t spill = put(store, sample, sizeof(sample), long_life);
    expect_bytes(store, spill, sample, sizeof(sample));
    ttl_close(store);
    CHECK(rmdir(missing) == 0);
}

static void pause_briefly(void) {
    struct timespec delay = {0, 10000000};
    while (nanosleep(&delay, &delay) != 0) CHECK(errno == EINTR);
}

static void reuse_middle(const char *directory) {
    ttl_store *store = ttl_open(directory, 1, file_limit, short_limit);
    CHECK(store != NULL);
    unsigned char left[1009], hole[127], right[file_limit - sizeof(left) - sizeof(hole)];
    memset(left, 0xab, sizeof(left));
    memset(hole, 0xcd, sizeof(hole));
    memset(right, 0xef, sizeof(right));
    uint64_t first = put(store, left, sizeof(left), long_life);
    uint64_t stale = put(store, hole, sizeof(hole), 200);
    uint64_t last = put(store, right, sizeof(right), long_life);
    struct ttl_stats snapshot;
    for (int i = 0; i < 300; i++) {
        CHECK(ttl_stats(store, &snapshot) == 0);
        if (snapshot.objects == 2) break;
        pause_briefly();
    }
    expect_usage(store, 2, 0, sizeof(left) + sizeof(right));
    memset(hole, 0x42, sizeof(hole));
    uint64_t fresh = put(store, hole, sizeof(hole), long_life);
    CHECK(stale != fresh);
    uint32_t count;
    unsigned char out[sizeof(hole)];
    REJECT(ttl_get(store, stale, out, sizeof(out), &count), ENOENT);
    uint64_t unused;
    REJECT(ttl_put(store, sample, 1, long_life, &unused), ENOSPC);
    expect_usage(store, 3, 0, file_limit);
    CHECK(spill_count(directory) == 1);
    expect_bytes(store, first, left, sizeof(left));
    expect_bytes(store, fresh, hole, sizeof(hole));
    expect_bytes(store, last, right, sizeof(right));
    ttl_close(store);
}

static void idle_expiry(const char *directory) {
    ttl_store *store = ttl_open(directory, sizeof(sample), file_limit, short_limit);
    CHECK(store != NULL);
    uint64_t ram = put(store, sample, sizeof(sample), 150);
    unsigned char block[file_limit] = {1, 2, 3};
    uint64_t spill = put(store, block, sizeof(block), 300);
    CHECK(spill_count(directory) == 1);
    for (int i = 0; i < 300 && spill_count(directory); i++) pause_briefly();
    CHECK(spill_count(directory) == 0);
    expect_usage(store, 0, 0, 0);
    uint32_t count;
    REJECT(ttl_get(store, ram, block, sizeof(block), &count), ENOENT);
    REJECT(ttl_get(store, spill, block, sizeof(block), &count), ENOENT);
    uint64_t fresh = put(store, block, sizeof(block), long_life);
    CHECK(fresh != spill && fresh != ram);
    expect_bytes(store, fresh, block, sizeof(block));
    ttl_close(store);
    CHECK(spill_count(directory) == 0);
}

/* Each deadline must rearm the same live timer for the next member. No
 * foreground PUT is available to advance the prefix between deadlines. */
static void idle_prefix(const char *directory) {
    ttl_store *store = ttl_open(directory, 0, file_limit, 0);
    CHECK(store);
    uint64_t ids[3];
    for (unsigned i = 0; i < 3; ++i)
        ids[i] = put(store, &sample[i], 1, 250 + i * 400);
    for (unsigned i = 0; i < 3; ++i) {
        struct ttl_stats stats;
        for (int tries = 0; ; ++tries) {
            CHECK(!ttl_stats(store, &stats));
            if (stats.objects <= 2 - i) break;
            CHECK(tries < 300);
            pause_briefly();
        }
        expect_usage(store, 2 - i, 0, 2 - i);
        unsigned char out;
        uint32_t n;
        REJECT(ttl_get(store, ids[i], &out, 1, &n), ENOENT);
        if (i < 2) expect_bytes(store, ids[i + 1], &sample[i + 1], 1);
    }
    CHECK(spill_count(directory) == 0);
    ttl_close(store);
}

static void index_capacity(const char *directory) {
    enum { limit = 65536 };
    ttl_store *store = ttl_open(directory, limit + 1, 0, 0);
    CHECK(store);
    static uint64_t ids[limit];
    struct ttl_stats usage;
    CHECK(!ttl_stats(store, &usage) && usage.index_bytes == 0);
    for (size_t i = 0; i < limit; ++i) {
        unsigned char value = (unsigned char)i;
        ids[i] = put(store, &value, 1, long_life);
        if (i) CHECK(ids[i] > ids[i - 1]);
        if (i == 0) CHECK(!ttl_stats(store, &usage) && usage.index_bytes <= 32);
    }
    uint64_t extra;
    REJECT(ttl_put(store, sample, 1, long_life, &extra), ENOSPC);
    expect_usage(store, limit, limit, 0);
    for (size_t i = 0; i < limit; ++i) {
        unsigned char value = (unsigned char)i;
        expect_bytes(store, ids[i], &value, 1);
    }
    ttl_close(store);
}

int main(void) {
    char directory[] = "/tmp/crawlspace-ttl-XXXXXX";
    CHECK(mkdtemp(directory) != NULL);
    index_capacity(directory);
    mixed(directory);
    unavailable_spill(directory);
    reuse_middle(directory);
    idle_expiry(directory);
    idle_prefix(directory);
    CHECK(rmdir(directory) == 0);
    puts("PASS: TTL placement, bounded binary reads, spill recovery, reuse and idle expiry");
    return 0;
}
