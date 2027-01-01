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

enum {
    max_objects = 65536, max_span = 1024,
    quantum = 4096, ns_per_second = 1000000000
};

/* Within a span, consecutive IDs have equal lengths, consecutive file
 * offsets (if spilled), and nondecreasing deadlines. The first deadline
 * is absolute. Never quantize a difference to make it fit. */
struct series {
    uint32_t offset, step_ns;
    uint32_t *delta_ns; /* NULL while deadline[i] = deadline[0] + i * step */
    unsigned char *ram[]; /* no pointers for a file span */
};

struct span {
    uint64_t id, deadline;
    uint32_t length;
    uint16_t first, end;
    union {
        unsigned char *ram; /* single RAM object */
        uint32_t offset;    /* single file object */
        struct series *many;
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
    /* Sorted file spans occupy [0, files), followed by RAM spans. */
    struct span *spans;
    uint32_t files, used, capacity;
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

/* The live members occupy [first, end). Prefix expiration advances first,
 * so a sequence of single expirations need not copy the entire suffix. */
static uint32_t file_offset(const struct span *r, uint32_t i) {
    return r->end == 1 ? r->offset : r->many->offset + i * r->length;
}

static uint64_t deadline_at(const struct span *r, uint32_t i) {
    if (!i) return r->deadline;
    const struct series *m = r->many;
    return r->deadline + (m->delta_ns ? m->delta_ns[i] : (uint64_t)i * m->step_ns);
}

static uint32_t capacity_for(uint32_t count) {
    uint32_t n = 1;
    while (n < count) n *= 2;
    return n;
}

static size_t series_size(int ram, uint32_t capacity) {
    return sizeof(struct series) + (ram ? capacity * sizeof(unsigned char *) : 0);
}

static void free_series(struct series *m) {
    free(m->delta_ns);
    free(m);
}

/* Allocate before replacing. On failure a PUT can try a singleton, and
 * expiration can still discard a prefix without allocating anything. */
static int repack(struct span *r, int ram, int irregular, uint32_t needed) {
    uint32_t capacity = capacity_for(needed);
    struct series *m = malloc(series_size(ram, capacity));
    if (!m) return 0;
    uint32_t live = r->end - r->first;
    uint64_t base = deadline_at(r, r->first);
    m->offset = ram ? 0 : file_offset(r, r->first);
    m->step_ns = r->end == 1 ? 0 : r->many->step_ns;
    m->delta_ns = NULL;
    if (irregular) {
        m->delta_ns = malloc(capacity * sizeof(uint32_t));
        if (!m->delta_ns) {
            free(m);
            return 0;
        }
        for (uint32_t i = 0; i < live; ++i)
            m->delta_ns[i] = (uint32_t)(deadline_at(r, r->first + i) - base);
    }
    if (ram) {
        if (r->end == 1) m->ram[0] = r->ram;
        else memcpy(m->ram, r->many->ram + r->first, live * sizeof(*m->ram));
    }
    if (r->end > 1) free_series(r->many);
    r->many = m;
    r->deadline = base;
    r->id += r->first;
    r->first = 0;
    r->end = (uint16_t)live;
    return 1;
}

/* A later (or equal) deadline never requires an earlier timer. */
static int extend(struct span *r, const struct span *item, int ram) {
    uint32_t n = r->end;
    if (n == max_span || item->id - r->id != n || item->length != r->length ||
        (!ram && file_offset(r, n - 1) + r->length != item->offset) ||
        item->deadline < deadline_at(r, n - 1) ||
        item->deadline - r->deadline > UINT32_MAX) return 0;

    int irregular = n > 1 && (r->many->delta_ns ||
        (uint64_t)n * r->many->step_ns != item->deadline - r->deadline);
    int full = (n & (n - 1)) == 0; /* Vectors double at powers of two. */
    if (n == 1 || (irregular && !r->many->delta_ns) ||
        ((ram || irregular) && full)) {
        if (!repack(r, ram, irregular, n - r->first + 1)) return 0;
    }
    struct series *m = r->many;
    uint32_t delta = (uint32_t)(item->deadline - r->deadline);
    if (r->end == 1) m->step_ns = delta;
    if (irregular) m->delta_ns[r->end] = delta;
    if (ram) m->ram[r->end] = item->ram;
    ++r->end;
    return 1;
}

static void release_unused(ttl_store *s) {
    if (!s->used) {
        free(s->spans);
        s->spans = NULL;
        s->capacity = 0;
    } else if (s->used <= s->capacity ÷ 4) {
        uint32_t capacity = capacity_for(s->used);
        struct span *smaller = realloc(s->spans, capacity * sizeof(*smaller));
        if (smaller) {
            s->spans = smaller;
            s->capacity = capacity;
        }
    }
    if (s->file >= 0 && s->usage.file_bytes == 0) {
        close(s->file);
        s->file = -1;
        s->usage.reserved_bytes = 0;
    }
}

/* Only a prefix can be due. Never move live payloads or reuse an old ID. */
static uint32_t expire_prefix(struct span *r, int ram, uint64_t now) {
    if (deadline_at(r, r->first) > now) return 0;
    if (r->end == 1) {
        if (ram) free(r->ram);
        r->first = 1;
        return 1;
    }
    struct series *m = r->many;
    uint32_t begin = r->first;
    while (r->first < r->end && deadline_at(r, r->first) <= now) {
        if (ram) free(m->ram[r->first]);
        ++r->first;
    }
    uint32_t expired = r->first - begin;
    uint32_t left = r->end - r->first;
    if (!left) {
        free_series(m);
    } else if (left == 1) {
        r->id += r->first;
        r->deadline = deadline_at(r, r->first);
        if (ram) r->ram = m->ram[r->first];
        else r->offset = file_offset(r, r->first);
        r->first = 0;
        r->end = 1;
        free_series(m);
    } else if ((ram || m->delta_ns) && left <= capacity_for(r->end) ÷ 4) {
        repack(r, ram, m->delta_ns != NULL, left);
    }
    return expired;
}

static uint64_t expire(ttl_store *s, uint64_t now) {
    uint32_t kept = 0, files = 0;
    uint64_t next = 0;
    for (uint32_t i = 0; i < s->used; ++i) {
        struct span *r = &s->spans[i];
        int ram = i >= s->files;
        uint32_t expired = expire_prefix(r, ram, now);
        s->usage.objects -= expired;
        if (ram) s->usage.ram_bytes -= expired * r->length;
        else s->usage.file_bytes -= expired * r->length;
        if (r->first == r->end) continue;
        if (!ram) ++files;
        uint64_t due = deadline_at(r, r->first);
        if (!next || due < next) next = due;
        if (kept != i) s->spans[kept] = *r;
        ++kept;
    }
    s->used = kept;
    s->files = files;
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

static int transfer(int fd, uint32_t offset, uint32_t length,
                    const void *input, void *output) {
    uint32_t done = 0;
    while (done < length) {
        size_t n = length - done;
        if (n > 65536) n = 65536;
        off_t pos = (off_t)offset + done;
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

static int stage_file(ttl_store *s, struct span *o, const void *data,
                      uint32_t *index) {
    uint32_t i = 0;
    uint32_t offset = 0;
    while (i < s->files) {
        const struct span *live = &s->spans[i];
        uint32_t start = file_offset(live, live->first);
        if (start - offset >= o->length) break;
        offset = file_offset(live, live->end - 1) + live->length;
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
    return transfer(s->file, offset, o->length, data, NULL);
}

/* Reserve the ordered slot only if we could not extend a span. */
static int insert(ttl_store *s, uint32_t index, const struct span *item, int ram) {
    if (index > (ram ? s->files : 0) && extend(&s->spans[index - 1], item, ram))
        return 0;
    if (s->used == s->capacity) {
        uint32_t capacity = s->capacity ? 2 * s->capacity : 1;
        struct span *spans = realloc(s->spans, capacity * sizeof(*spans));
        if (!spans) return -1;
        s->spans = spans;
        s->capacity = capacity;
    }
    if ((!s->armed || item->deadline < s->armed) && set_deadline(s, item->deadline) < 0)
        return -1;
    if (index < s->used)
        memmove(&s->spans[index + 1], &s->spans[index],
                (s->used - index) * sizeof(*item));
    s->spans[index] = *item;
    ++s->used;
    if (!ram) ++s->files;
    return 0;
}

/* Caller holds lock. Only publish the record after copying and arming. */
static int put_locked(ttl_store *s, const void *data, uint32_t bytes,
                      uint32_t lifetime_ms, uint64_t *id) {
    if (s->error) return reject(s->error);
    uint64_t now;
    if (boot_ns(&now) < 0) return -1;
    if (s->armed && now >= s->armed && set_deadline(s, expire(s, now)) < 0)
        return -1;
    if (s->usage.objects == max_objects) return reject(ENOSPC);
    if (s->last_id == UINT64_MAX) return reject(EOVERFLOW);

    struct span item = {.id = s->last_id + 1, .length = bytes, .end = 1};
    uint32_t index = s->used;
    unsigned char *ram = NULL;
    if ((!s->file_limit || lifetime_ms <= s->threshold) &&
        bytes <= s->ram_limit - s->usage.ram_bytes) {
        ram = malloc(bytes);
        if (ram) memcpy(ram, data, bytes);
        else if (!s->file_limit) return -1;
    }
    if (ram) item.ram = ram;
    else if (stage_file(s, &item, data, &index) < 0) goto fail;
    if (boot_ns(&now) < 0) goto fail;
    uint64_t duration = (uint64_t)lifetime_ms * 1000000;
    if (now > UINT64_MAX - duration) {
        errno = EOVERFLOW;
        goto fail;
    }
    item.deadline = now + duration;
    if (insert(s, index, &item, ram != NULL) < 0) goto fail;
    ++s->usage.objects;
    if (ram) s->usage.ram_bytes += bytes;
    else s->usage.file_bytes += bytes;
    *id = ++s->last_id;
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
    for (uint32_t i = 0; i < s->used; ++i) {
        const struct span *r = &s->spans[i];
        if (id < r->id + r->first || id - r->id >= r->end) continue;
        uint32_t j = (uint32_t)(id - r->id);
        uint64_t now;
        if (boot_ns(&now) < 0) return -1;
        if (now >= deadline_at(r, j)) return reject(ENOENT);
        if (capacity < r->length) return reject(EMSGSIZE);
        if (i >= s->files) {
            memcpy(out, r->end == 1 ? r->ram : r->many->ram[j], r->length);
        } else if (transfer(s->file, file_offset(r, j),
                            r->length, NULL, out) < 0) return -1;
        *bytes = r->length;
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
    size_t index = s->capacity * sizeof(struct span);
    for (uint32_t i = 0; i < s->used; ++i) {
        const struct span *r = &s->spans[i];
        if (r->end == 1) continue;
        uint32_t capacity = capacity_for(r->end);
        index += series_size(i >= s->files, capacity);
        if (r->many->delta_ns) index += capacity * sizeof(uint32_t);
    }
    out->index_bytes = (uint32_t)index;
    pthread_mutex_unlock(&s->lock);
    return error ? reject(error) : 0;
}
