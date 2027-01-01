#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "ttl.h"
#include "appendfat_arena.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { slots = 1024, quantum = 4096, ns_per_second = 1000000000 };

struct payload {
    uint32_t length;
    unsigned char bytes[];
};

struct object {
    uint64_t id, deadline;
    union {
        struct payload *ram;
        struct { uint32_t offset, length; };
    };
};

struct ttl_store {
    pthread_mutex_t lock;
    pthread_t collector;
    int timer, stop, file, error;
    char *directory;
    uint32_t ram_limit, file_limit, threshold;
    uint64_t last_id, armed;
    struct ttl_stats usage;
    /* Sorted file extents, followed by memory objects. */
    struct object *objects;
    uint32_t capacity, files;
};

static int reject(int error) {
    errno = error;
    return -1;
}

static int boot_ns(uint64_t *now) {
    struct timespec t;
    if (clock_gettime(CLOCK_BOOTTIME, &t) < 0) return -1;
    *now = (uint64_t)t.tv_sec * ns_per_second + (uint64_t)t.tv_nsec;
    return 0;
}

static int set_deadline(ttl_store *s, uint64_t deadline) {
    if (s->armed == deadline) return 0;
    struct itimerspec spec = {0};
    spec.it_value.tv_sec = (time_t)(deadline ÷ ns_per_second);
    spec.it_value.tv_nsec = (long)(deadline % ns_per_second);
    if (timerfd_settime(s->timer, TFD_TIMER_ABSTIME, &spec, NULL) < 0) return -1;
    s->armed = deadline;
    return 0;
}

static void release_unused(ttl_store *s) {
    if (!s->usage.objects) {
        free(s->objects);
        s->objects = NULL;
        s->capacity = 0;
    }
    if (s->file >= 0 && s->usage.file_bytes == 0) {
        close(s->file);
        s->file = -1;
        s->usage.reserved_bytes = 0;
    }
}

/* Compact metadata only. Surviving bytes never move. */
static uint64_t expire(ttl_store *s, uint64_t now) {
    uint32_t kept = 0, files = 0;
    uint64_t next = 0;
    for (uint32_t i = 0; i < s->usage.objects; ++i) {
        struct object *o = &s->objects[i];
        if (now >= o->deadline) {
            if (i >= s->files) {
                s->usage.ram_bytes -= o->ram->length;
                free(o->ram);
            } else {
                s->usage.file_bytes -= o->length;
            }
        } else {
            if (i < s->files) ++files;
            if (!next || o->deadline < next) next = o->deadline;
            if (kept != i) s->objects[kept] = *o;
            ++kept;
        }
    }
    s->files = files;
    s->usage.objects = kept;
    release_unused(s);
    return next;
}

static void *collect(void *context) {
    ttl_store *s = context;
    struct pollfd fds[] = {{s->stop, POLLIN, 0}, {s->timer, POLLIN, 0}};
    for (;;) {
        int ready = poll(fds, 2, -1);
        if (ready < 0 && errno == EINTR) continue;
        if (ready > 0 && fds[0].revents) return NULL;
        int error = ready < 0 ? errno : 0;
        pthread_mutex_lock(&s->lock);
        if (!error) {
            uint64_t ticks, now;
            ssize_t n = read(s->timer, &ticks, sizeof(ticks));
            if (n == sizeof(ticks)) {
                s->armed = 0;
                if (boot_ns(&now) < 0 || set_deadline(s, expire(s, now)) < 0)
                    error = errno;
            } else if (n >= 0 || (errno != EINTR && errno != EAGAIN)) {
                error = EIO;
            }
        }
        if (error) {
            s->error = error;
            expire(s, UINT64_MAX);
        }
        pthread_mutex_unlock(&s->lock);
        if (error) return NULL;
    }
}

ttl_store *ttl_open(const char *directory, uint32_t ram_bytes,
                    uint32_t file_bytes, uint32_t ram_ttl_ms) {
    if (!directory || directory[0] != '/' || file_bytes % quantum ||
        (!file_bytes && !ram_bytes)) {
        errno = EINVAL;
        return NULL;
    }
    ttl_store *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->file = s->timer = s->stop = -1;
    s->ram_limit = ram_bytes;
    s->file_limit = file_bytes;
    s->threshold = ram_ttl_ms;
    int error = pthread_mutex_init(&s->lock, NULL);
    if (error) {
        free(s);
        errno = error;
        return NULL;
    }
    s->directory = strdup(directory);
    if (!s->directory) goto fail;
    s->timer = timerfd_create(CLOCK_BOOTTIME, TFD_CLOEXEC | TFD_NONBLOCK);
    if (s->timer < 0) goto fail;
    s->stop = eventfd(0, EFD_CLOEXEC);
    if (s->stop < 0) goto fail;
    error = pthread_create(&s->collector, NULL, collect, s);
    if (!error) return s;
    errno = error;
fail:
    error = errno;
    if (s->timer >= 0) close(s->timer);
    if (s->stop >= 0) close(s->stop);
    pthread_mutex_destroy(&s->lock);
    free(s->directory);
    free(s);
    errno = error;
    return NULL;
}

void ttl_close(ttl_store *s) {
    if (!s) return;
    uint64_t stop = 1;
    while (write(s->stop, &stop, sizeof(stop)) < 0 && errno == EINTR) {}
    pthread_join(s->collector, NULL);
    expire(s, UINT64_MAX);
    close(s->timer);
    close(s->stop);
    pthread_mutex_destroy(&s->lock);
    free(s->directory);
    free(s);
}

/* No data is written until the new file has no directory entry. */
static int spill_file(const char *directory) {
    char *path = NULL;
    if (asprintf(&path, "%s/crawlspace-ttl-XXXXXX", directory) < 0) return -1;
    int fd = mkostemp(path, O_CLOEXEC);
    int error = errno;
    if (fd >= 0 && unlink(path) < 0) {
        error = errno;
        close(fd);
        fd = -1;
    }
    free(path);
    if (fd < 0) errno = error;
    return fd;
}

static int transfer(int fd, const struct object *o, const void *input, void *output) {
    uint32_t done = 0;
    while (done < o->length) {
        size_t n = o->length - done;
        if (n > 65536) n = 65536;
        off_t pos = (off_t)o->offset + done;
        ssize_t count = input
            ? pwrite(fd, (const unsigned char *)input + done, n, pos)
            : pread(fd, (unsigned char *)output + done, n, pos);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return -1;
        if (!count) return reject(EIO);
        done += (uint32_t)count;
    }
    return 0;
}

static int stage_file(ttl_store *s, struct object *o, const void *data,
                      uint32_t *index) {
    uint32_t i = 0;
    uint32_t offset = 0;
    while (i < s->files) {
        const struct object *live = &s->objects[i];
        if (live->offset - offset >= o->length) break;
        offset = live->offset + live->length;
        ++i;
    }
    if (o->length > s->file_limit - offset) return reject(ENOSPC);
    if (s->file < 0) {
        s->file = spill_file(s->directory);
        if (s->file < 0) return -1;
    }
    o->offset = offset;
    *index = i;
    uint64_t grown;
    if (appendfat_arena_reserve_fd(s->file, s->usage.reserved_bytes,
                                   offset + o->length, quantum, &grown) < 0) {
        /* A partial zero-fill can extend the file even on failure. Keep
           that space private, unreferenced and available to the next put. */
        int saved = errno;
        struct stat state;
        if (fstat(s->file, &state) == 0 &&
            state.st_size >= (off_t)s->usage.reserved_bytes &&
            state.st_size <= (off_t)s->file_limit)
            s->usage.reserved_bytes = (uint32_t)state.st_size;
        return reject(saved);
    }
    s->usage.reserved_bytes = (uint32_t)grown;
    return transfer(s->file, o, data, NULL);
}

/* Caller holds lock. Only publish the record after copying and arming. */
static int put_locked(ttl_store *s, const void *data, uint32_t bytes,
                      uint32_t lifetime_ms, uint64_t *id) {
    if (s->error) return reject(s->error);
    uint64_t now;
    if (boot_ns(&now) < 0) return -1;
    if (s->armed && now >= s->armed) expire(s, now);
    if (s->usage.objects == slots) return reject(ENOSPC);
    if (s->last_id == UINT64_MAX) return reject(EOVERFLOW);

    /* Grow only for live objects. A packed batch needs one slot. */
    if (s->usage.objects == s->capacity) {
        uint32_t capacity = s->capacity ? 2 * s->capacity : 1;
        struct object *objects = realloc(s->objects, capacity * sizeof(*objects));
        if (!objects) return -1;
        s->objects = objects;
        s->capacity = capacity;
    }
    struct object o = {0};
    struct payload *ram = NULL;
    uint32_t index = s->usage.objects;
    if ((!s->file_limit || lifetime_ms <= s->threshold) &&
        bytes <= s->ram_limit - s->usage.ram_bytes) {
        size_t size;
        if (__builtin_add_overflow(sizeof(*ram), bytes, &size)) {
            errno = ENOMEM;
            goto fail;
        }
        ram = malloc(size);
        if (ram) {
            ram->length = bytes;
            memcpy(ram->bytes, data, bytes);
            o.ram = ram;
        } else if (!s->file_limit) goto fail;
    }
    if (!ram) {
        o.length = bytes;
        if (stage_file(s, &o, data, &index) < 0) goto fail;
    }
    if (boot_ns(&now) < 0) goto fail;
    o.deadline = now + (uint64_t)lifetime_ms * 1000000;
    if ((!s->armed || o.deadline < s->armed) && set_deadline(s, o.deadline) < 0)
        goto fail;

    o.id = ++s->last_id;
    if (index < s->usage.objects)
        memmove(&s->objects[index + 1], &s->objects[index],
                (s->usage.objects - index) * sizeof(o));
    s->objects[index] = o;
    ++s->usage.objects;
    if (ram) s->usage.ram_bytes += bytes;
    else {
        ++s->files;
        s->usage.file_bytes += bytes;
    }
    *id = o.id;
    return 0;

fail: {
        int error = errno;
        free(ram);
        release_unused(s);
        return reject(error);
    }
}

int ttl_put(ttl_store *s, const void *data, uint32_t bytes,
            uint32_t lifetime_ms, uint64_t *id) {
    if (!s || !data || !bytes || !lifetime_ms || !id) return reject(EINVAL);
    pthread_mutex_lock(&s->lock);
    int result = put_locked(s, data, bytes, lifetime_ms, id);
    pthread_mutex_unlock(&s->lock);
    return result;
}

static int get_locked(ttl_store *s, uint64_t id, void *out,
                      uint32_t capacity, uint32_t *bytes) {
    if (s->error) return reject(s->error);
    for (uint32_t i = 0; i < s->usage.objects; ++i) {
        const struct object *o = &s->objects[i];
        if (o->id != id) continue;
        uint64_t now;
        if (boot_ns(&now) < 0) return -1;
        if (now >= o->deadline) return reject(ENOENT);
        uint32_t size = i < s->files ? o->length : o->ram->length;
        if (capacity < size) return reject(EMSGSIZE);
        if (i >= s->files) memcpy(out, o->ram->bytes, size);
        else if (transfer(s->file, o, NULL, out) < 0) return -1;
        *bytes = size;
        return 0;
    }
    return reject(ENOENT);
}

int ttl_get(ttl_store *s, uint64_t id, void *out, uint32_t capacity,
            uint32_t *bytes) {
    if (!s || !out || !bytes) return reject(EINVAL);
    pthread_mutex_lock(&s->lock);
    int result = get_locked(s, id, out, capacity, bytes);
    pthread_mutex_unlock(&s->lock);
    return result;
}

int ttl_stats(ttl_store *s, struct ttl_stats *out) {
    if (!s || !out) return reject(EINVAL);
    pthread_mutex_lock(&s->lock);
    int error = s->error;
    *out = s->usage;
    out->index_bytes = (uint32_t)(s->capacity * sizeof(struct object) +
                                  (s->usage.objects - s->files) * sizeof(struct payload));
    pthread_mutex_unlock(&s->lock);
    return error ? reject(error) : 0;
}
