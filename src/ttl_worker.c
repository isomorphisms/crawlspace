/* ttl_worker /absolute/private/directory
 * One owner, inherited pipes, one request followed by one reply. Positive
 * decimal fields, LF headers, exact binary payloads with no trailing LF.
 * PUT milliseconds size\n<bytes> -> OK id\n
 * GET id\n                       -> DATA size\n<bytes>
 * STATS\n                        -> STATS objects ram file reserved\n
 * ERR errno\n uses decimal errno. A bad frame ends the stream (exit 2).
 * EOF between requests closes the store. IDs belong to this process only. */
#include "ttl.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ram_limit = 256 * 1024, file_limit = 4 * 1024 * 1024, short_ms = 10000 };
static unsigned char payload[65536];

static uint64_t number(char **cursor, char delimiter, uint64_t limit) {
    char *end;
    if (**cursor < '0' || **cursor > '9') return 0;
    errno = 0;
    uintmax_t value = strtoumax(*cursor, &end, 10);
    if (errno || !value || value > limit || *end != delimiter) return 0;
    *cursor = end + (delimiter != '\0');
    return (uint64_t)value;
}

static int bad_frame(int error) {
    printf("ERR %d\n", error);
    return 2;
}

static int serve(ttl_store *store) {
    for (;;) {
        char header[64];
        size_t length = 0;
        int c;
        while ((c = getchar()) != '\n') {
            if (c == EOF) {
                if (ferror(stdin)) return 1;
                return length ? bad_frame(EPROTO) : 0;
            }
            if (!c || length == sizeof(header) - 1) return bad_frame(EINVAL);
            header[length++] = (char)c;
        }
        header[length] = '\0';
        char *fields = header + 4;
        uint64_t id;
        uint32_t size;
        if (!strncmp(header, "PUT ", 4)) {
            uint32_t lifetime = (uint32_t)number(&fields, ' ', UINT32_MAX);
            size = (uint32_t)number(&fields, '\0', UINT32_MAX);
            if (!lifetime || !size) return bad_frame(EINVAL);
            if (size > sizeof(payload)) return bad_frame(EMSGSIZE);
            if (fread(payload, 1, size, stdin) != size) return bad_frame(EPROTO);
            if (ttl_put(store, payload, size, lifetime, &id) < 0)
                printf("ERR %d\n", errno);
            else
                printf("OK %" PRIu64 "\n", id);
        } else if (!strncmp(header, "GET ", 4)) {
            id = number(&fields, '\0', UINT64_MAX);
            if (!id) return bad_frame(EINVAL);
            if (ttl_get(store, id, payload, sizeof(payload), &size) < 0)
                printf("ERR %d\n", errno);
            else {
                printf("DATA %" PRIu32 "\n", size);
                if (fwrite(payload, 1, size, stdout) != size) return 1;
            }
        } else if (!strcmp(header, "STATS")) {
            struct ttl_stats stats;
            if (ttl_stats(store, &stats) < 0)
                printf("ERR %d\n", errno);
            else
                printf("STATS %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 "\n",
                       stats.objects, stats.ram_bytes, stats.file_bytes, stats.reserved_bytes);
        } else {
            /* No safe way to find another header inside arbitrary payload bytes. */
            return bad_frame(EINVAL);
        }
        if (fflush(stdout) || ferror(stdout)) return 1;
    }
}

int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] != '/') {
        fputs("usage: ttl_worker /absolute/private/directory\n", stderr);
        return 2;
    }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) return 1;
    ttl_store *store = ttl_open(argv[1], ram_limit, file_limit, short_ms);
    if (!store) {
        perror("ttl_open");
        return 1;
    }
    int result = serve(store);
    ttl_close(store);
    return result;
}
