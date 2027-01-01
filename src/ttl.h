#ifndef CRAWLSPACE_TTL_H
#define CRAWLSPACE_TTL_H

#include <stdint.h>

typedef struct ttl_store ttl_store;

struct ttl_stats {
    uint32_t objects, ram_bytes, file_bytes, reserved_bytes, index_bytes;
};

/* A single owner sets policy. directory is a private absolute path.
 * A zero file budget disables spill. File budgets use 4096-byte units.
 * Destroy only after callers have stopped. Handles are local to this store. */
ttl_store *ttl_open(const char *directory, uint32_t ram_bytes,
                    uint32_t file_bytes, uint32_t ram_ttl_ms);
void ttl_close(ttl_store *store);

/* A successful put copies bytes and starts a non-renewing lifetime.
 * Reads admitted before expiry may complete after it. Failure returns -1
 * with errno set. Never use the output buffer of a failed read. */
int ttl_put(ttl_store *store, const void *data, uint32_t bytes,
            uint32_t lifetime_ms, uint64_t *id);
int ttl_get(ttl_store *store, uint64_t id, void *out, uint32_t capacity,
            uint32_t *bytes);
/* Passive allocation counters. Reading them never triggers collection. */
int ttl_stats(ttl_store *store, struct ttl_stats *out);

#endif
