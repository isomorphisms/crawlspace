#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "ttl.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "reuse probe line %d: %s (errno %d)\n", __LINE__, #c, errno); \
    exit(1); \
} } while (0)

/* A and C outlive this measurement. All four store objects are volatile. */
enum { bytes = 4096, capacity = 3 * bytes, price_ms = 500, long_ms = 60000 };
static unsigned char data[4][bytes];
static const char *names[] = {"A", "B", "C", "D"};
static uint64_t ids[4];
static ttl_store *store;
static int directory, held_b;

static void check_fd(int fd, off_t offset, int i) {
    unsigned char copy[bytes];
    CHECK(pread(fd, copy, bytes, offset) == bytes);
    CHECK(!memcmp(copy, data[i], bytes));
}

/* The ordinary-file control limits named bytes, not physical allocations. */
static int file_put(int i) {
    off_t used = 0;
    for (int k = 0; k < 4; ++k) {
        struct stat state;
        if (!fstatat(directory, names[k], &state, 0)) used += state.st_size;
        else CHECK(errno == ENOENT);
    }
    if (used + bytes > capacity) {
        errno = ENOSPC;
        return -1;
    }
    int fd = openat(directory, names[i], O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && write(fd, data[i], bytes) == bytes && close(fd) == 0);
    return 0;
}

enum phase { full, expired, replaced };

/* Each reader opens its own files and uses only the original store IDs. */
static void *read_objects(void *arg) {
    enum phase phase = *(enum phase *)arg;
    for (int i = 0; i < (phase == replaced ? 4 : 3); ++i) {
        unsigned char copy[bytes];
        uint32_t n;
        int fd = openat(directory, names[i], O_RDONLY);
        if (i == 1 && phase != full) {
            CHECK(fd == -1 && errno == ENOENT);
            CHECK(ttl_get(store, ids[i], copy, bytes, &n) == -1 && errno == ENOENT);
        } else {
            CHECK(fd >= 0);
            check_fd(fd, 0, i);
            CHECK(close(fd) == 0);
            CHECK(ttl_get(store, ids[i], copy, bytes, &n) == 0);
            CHECK(n == bytes && !memcmp(copy, data[i], bytes));
        }
    }
    check_fd(held_b, 0, 1);
    return NULL;
}

/* Observe the actual spill file, without adding a public raw-offset reader.
 * The two long-lived extents keep the same descriptor open throughout. */
static long long arena_blocks(const char *path, enum phase phase) {
    DIR *fds = opendir("/proc/self/fd");
    if (!fds) return -1;
    struct dirent *entry;
    long long blocks = -1;
    while ((entry = readdir(fds))) {
        char target[256];
        ssize_t n = readlinkat(dirfd(fds), entry->d_name, target, sizeof(target));
        size_t len = strlen(path);
        static const char prefix[] = "/crawlspace-ttl-";
        if (n < (ssize_t)(len + sizeof(prefix) - 1) || memcmp(target, path, len) ||
            memcmp(target + len, prefix, sizeof(prefix) - 1)) continue;
        struct stat state;
        int fd = atoi(entry->d_name);
        CHECK(blocks == -1 && fstat(fd, &state) == 0 && S_ISREG(state.st_mode));
        CHECK(!state.st_nlink && state.st_size == capacity);
        blocks = state.st_blocks;
        check_fd(fd, 0, 0);
        check_fd(fd, 2 * bytes, 2);
        if (phase != expired) check_fd(fd, bytes, phase == full ? 1 : 3);
    }
    CHECK(closedir(fds) == 0);
    return blocks;
}

static void snapshot(const char *path, enum phase phase) {
    pthread_t reader;
    CHECK(pthread_create(&reader, NULL, read_objects, &phase) == 0);
    CHECK(pthread_join(reader, NULL) == 0);
    struct ttl_stats usage;
    CHECK(ttl_stats(store, &usage) == 0 && !usage.ram_bytes);
    CHECK(usage.objects == (phase == expired ? 2u : 3u));
    CHECK(usage.file_bytes == usage.objects * bytes && usage.reserved_bytes == capacity);

    struct stat state;
    CHECK(fstat(held_b, &state) == 0 && state.st_nlink == (phase == full ? 1u : 0u));
    long long files = state.st_blocks;
    for (int i = 0; i < (phase == replaced ? 4 : 3); ++i) {
        if (i == 1) continue; /* Already counted through the old reader. */
        CHECK(fstatat(directory, names[i], &state, 0) == 0 && state.st_size == bytes);
        files += state.st_blocks;
    }
    const char *labels[] = {"full", "expired", "replaced"};
    const char *admission[] = {"ENOSPC", "pending", "OK"};
    printf("%s\t%u\t%d\t%s\t%d\t%s\tB\t%lld\t%u\t", labels[phase], usage.file_bytes,
           phase == full ? 0 : bytes, admission[phase], phase == replaced ? bytes : 0,
           phase == full ? "B" : "ENOENT", files, usage.reserved_bytes);
    long long blocks = arena_blocks(path, phase);
    if (blocks < 0) puts("NA");
    else printf("%lld\n", blocks);
}

int main(void) {
    char path[] = "/tmp/crawlspace-reuse-XXXXXX";
    CHECK(mkdtemp(path));
    directory = open(path, O_DIRECTORY | O_RDONLY);
    CHECK(directory >= 0);
    store = ttl_open(path, 0, capacity, 0);
    CHECK(store);
    for (int i = 0; i < 4; ++i) memset(data[i], 'A' + i, bytes);
    for (int i = 0; i < 3; ++i) {
        CHECK(file_put(i) == 0);
        CHECK(ttl_put(store, data[i], bytes, i == 1 ? price_ms : long_ms, &ids[i]) == 0);
    }
    held_b = openat(directory, "B", O_RDONLY);
    CHECK(held_b >= 0);
    CHECK(file_put(3) == -1 && errno == ENOSPC);
    CHECK(ttl_put(store, data[3], bytes, long_ms, &ids[3]) == -1 && errno == ENOSPC);
    puts("phase\tlive_bytes_each\texpired_bytes_each\tput_D_each\taccepted_D_bytes_each\t"
         "fresh_B_each\told_file_reader_B\tfiles_st_blocks_incl_held_B\t"
         "arena_reserved_bytes\tarena_st_blocks");
    snapshot(path, full);

    for (int tries = 0; tries < 300; ++tries) {
        struct ttl_stats usage;
        CHECK(ttl_stats(store, &usage) == 0);
        if (usage.objects == 2) break;
        struct timespec wait = {0, 10000000};
        while (nanosleep(&wait, &wait) < 0) CHECK(errno == EINTR);
    }
    /* The control needs explicit unlink. The store collected B by itself. */
    CHECK(unlinkat(directory, "B", 0) == 0);
    snapshot(path, expired);
    CHECK(file_put(3) == 0);
    CHECK(ttl_put(store, data[3], bytes, long_ms, &ids[3]) == 0 && ids[3] != ids[1]);
    snapshot(path, replaced);
    CHECK(close(held_b) == 0);
    ttl_close(store);
    for (int i = 0; i < 4; ++i) if (i != 1) CHECK(unlinkat(directory, names[i], 0) == 0);
    CHECK(close(directory) == 0 && rmdir(path) == 0);
    return 0;
}
