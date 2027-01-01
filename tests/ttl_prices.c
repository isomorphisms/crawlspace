/* Exercise the worker across writer exit and fresh reader processes.
 * Link only this probe with the clock, policy and accounting wrappers. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "ttl.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { prices = 1000, hour = 3600000, total = prices * 2 };
struct fixture {
    atomic_uint elapsed;
    uint32_t ram, file;
    struct ttl_stats stats;
    uint64_t ids[prices], replacement;
};
static struct fixture *run;
static struct timespec origin;
static unsigned char values[total];
static const unsigned char fresh[] = {0x42, 0x99};
static char directory[] = "/tmp/ttl-prices-XXXXXX";
static int input, output, history_fd;
static size_t groups;

int ttl_worker_main(int, char **);
int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t which, struct timespec *value) {
    if (which != CLOCK_BOOTTIME) return __real_clock_gettime(which, value);
    unsigned ms = atomic_load(&run->elapsed);
    *value = origin;
    value->tv_sec += ms ÷ 1000;
    value->tv_nsec += (ms % 1000) * 1000000L;
    if (value->tv_nsec >= 1000000000L) {
        value->tv_nsec -= 1000000000L;
        ++value->tv_sec;
    }
    return 0;
}

ttl_store *__real_ttl_open(const char *, uint32_t, uint32_t, uint32_t);
ttl_store *__wrap_ttl_open(const char *path, uint32_t ram, uint32_t file, uint32_t ms) {
    (void)ram;
    (void)file;
    (void)ms;
    return __real_ttl_open(path, run->ram, run->file, hour);
}

int __real_ttl_stats(ttl_store *, struct ttl_stats *);
int __wrap_ttl_stats(ttl_store *store, struct ttl_stats *stats) {
    int rc = __real_ttl_stats(store, stats);
    if (!rc) run->stats = *stats;
    return rc;
}

static void wait_ok(pid_t pid) {
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static pid_t start(void) {
    int commands[2], replies[2];
    assert(!pipe(commands) && !pipe(replies));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(commands[1]);
        close(replies[0]);
        assert(dup2(commands[0], 0) == 0 && dup2(replies[1], 1) == 1);
        close(commands[0]);
        close(replies[1]);
        close(history_fd);
        char *args[] = {"ttl_worker", directory, NULL};
        _exit(ttl_worker_main(2, args));
    }
    close(commands[0]);
    close(replies[1]);
    input = commands[1];
    output = replies[0];
    return pid;
}

static uint64_t put(FILE *to, FILE *from, const unsigned char *data, size_t size) {
    fprintf(to, "PUT %u %zu\n", hour, size);
    assert(fwrite(data, 1, size, to) == size && !fflush(to));
    uint64_t id;
    char line[80];
    assert(fgets(line, sizeof(line), from) && sscanf(line, "OK %" SCNu64, &id) == 1);
    return id;
}

static void check(FILE *to, FILE *from, uint64_t id, const unsigned char *data, size_t size) {
    fprintf(to, "GET %" PRIu64 "\n", id);
    assert(!fflush(to));
    char line[80];
    assert(fgets(line, sizeof(line), from));
    if (!data) {
        assert(!strcmp(line, "ERR 2\n"));
        return;
    }
    size_t length;
    unsigned char copy[total];
    assert(sscanf(line, "DATA %zu", &length) == 1 && length == size);
    assert(fread(copy, 1, size, from) == size && !memcmp(copy, data, size));
}

enum operation { WRITE, BEFORE, AT, AFTER };
static void application(enum operation operation) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid) {
        wait_ok(pid);
        return;
    }
    FILE *to = fdopen(input, "w");
    FILE *from = fdopen(output, "r");
    assert(to && from);
    size_t size = total ÷ groups;
    if (operation == WRITE) {
        assert(write(history_fd, values, total) == total && !fsync(history_fd));
        for (size_t i = 0; i < groups; ++i) {
            atomic_store(&run->elapsed, (unsigned)i);
            run->ids[i] = put(to, from, values + i * size, size);
        }
        char line[96];
        fputs("STATS\n", to);
        assert(!fflush(to) && fgets(line, sizeof(line), from));
        assert(run->stats.objects == groups);
    } else {
        unsigned char historical[total];
        assert(pread(history_fd, historical, total, 0) == total);
        assert(!memcmp(historical, values, total));
        unsigned now = operation == BEFORE ? hour - 1 :
                       operation == AT ? hour : hour + prices;
        atomic_store(&run->elapsed, now);
        for (size_t i = 0; i < groups; ++i) {
            check(to, from, run->ids[i], now < hour + i ? values + i * size : NULL, size);
        }
        if (operation == BEFORE)
            run->replacement = put(to, from, fresh, sizeof(fresh));
        check(to, from, run->replacement, fresh, sizeof(fresh));
    }
    assert(!fclose(to) && !fclose(from));
    _exit(0);
}

static void experiment(const char *label, uint32_t ram, uint32_t file, size_t n) {
    groups = n;
    run->ram = ram;
    run->file = file;
    atomic_store(&run->elapsed, 0);
    history_fd = open("history", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(history_fd >= 0);
    pid_t owner = start();
    application(WRITE);
    assert(!close(history_fd));
    history_fd = open("history", O_RDONLY);
    assert(history_fd >= 0);
    application(BEFORE);
    application(AT);
    application(AFTER);
    close(input);
    wait_ok(owner);
    close(output);
    assert(!close(history_fd) && !unlink("history"));
    struct ttl_stats s = run->stats;
    assert(s.ram_bytes + s.file_bytes == total);
    assert(s.ram_bytes <= ram && s.reserved_bytes <= file);
    printf("%s\t%zu\t%u\t%u\t%u\t%u\n", label, groups, s.ram_bytes,
           s.file_bytes, s.reserved_bytes, s.index_bytes);
    fflush(stdout);
}

int main(void) {
    assert(mkdtemp(directory) && !chdir(directory));
    run = mmap(NULL, sizeof(*run), PROT_READ | PROT_WRITE,
               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(run != MAP_FAILED);
    atomic_init(&run->elapsed, 0);
    assert(!__real_clock_gettime(CLOCK_BOOTTIME, &origin));
    for (size_t i = 0; i < prices; ++i) {
        values[i * 2] = (unsigned char)i;
        values[i * 2 + 1] = (unsigned char)(i >> 8);
    }
    puts("policy\tbatches\tram_bytes\tfile_bytes\treserved_bytes\tindex_bytes");
    fflush(stdout);
    const size_t batch_counts[] = {1, 100, 1000};
    for (size_t i = 0; i < 3; ++i) {
        experiment("ample", 4096, 4096, batch_counts[i]);
        experiment("limited", 1000, 4096, batch_counts[i]);
        experiment("file", 0, 4096, batch_counts[i]);
    }
    assert(!munmap(run, sizeof(*run)));
    assert(!chdir("/") && !rmdir(directory));
    return 0;
}
