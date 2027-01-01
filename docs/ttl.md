# Volatile storage with a declared lifetime

A caller gives Crawl Space the bytes and a lifetime in milliseconds. The
storage worker chooses a location, tracks expiration and reuses space.
There is no cleanup call. Closing the stream ends the store. A program
that needs recovery after worker death should use durable storage.

The implementation runs as an ordinary Linux process. It opens no listener
and needs no shell bridge, Android authority, mount change or kernel patch.
It exercises placement policy outside the kernel. It does not control which
physical pages the OS caches, swaps or writes to flash.

## Interface

Start `build/host/ttl_worker` with one argument, an absolute path to a private
scratch directory owned by the supervisor. Use inherited pipes. Send one
request and consume its entire response before sending another. Headers end
with LF, use a single space between fields and contain decimal integers.
Payloads have exactly the specified byte count, with no separator afterwards.

| Request | Response |
| --- | --- |
| `PUT milliseconds size` then bytes | `OK id` |
| `GET id` | `DATA size` then bytes, or `ERR 2` if absent or expired |
| `STATS` | `STATS objects ram_bytes file_bytes reserved_bytes` |

IDs belong to this worker instance. Discard them on disconnect. An operation
failure returns `ERR errno` using the host's numeric errno. Malformed or
incomplete framing ends the stream with exit 2. Clean EOF between requests
exits 0. The [C interface](../src/ttl.h) also lets the owner configure its
placement budgets directly.

## Expiration and placement

The lifetime begins after a successful copy, at the clock sample before
publication. A read can start strictly before the deadline. It may finish
afterwards and never extends the lifetime. The read checks CLOCK_BOOTTIME
inside the lock, so suspension counts and a delayed collector cannot extend
visibility. A single absolute timer wakes the collector at the earliest
deadline. It does not wake a sleeping machine. The counters describe
allocated storage and can briefly lag visibility during collection.

The worker accepts 1–65,536 bytes per object and 1–4,294,967,295 ms.
Its initial experimental policy keeps objects with lifetimes up to 10 seconds
in RAM while they fit in a 256 KiB payload budget. It places longer-lived
objects and overflow in a file with a 4 MiB limit. These values are testable
policy choices, not device tuning. Metadata, allocator and transfer buffers
are additional. An ordered table of 256 records bounds scans and memory.
When slots run out or no contiguous file extent fits, PUT fails with ENOSPC.
Live data stays in place.

The worker immediately unlinks its new private scratch file before writing
any object. It uses [append-fat's reserve function](https://github.com/isomorphisms/sd-card-append-fat/blob/94fcbbfabd7597bbd2d13ad9b8784a4e2f6bb31e/lib/appendfat_arena.c)
to zero-grow the file in 4 KiB quanta. The volatile index replaces the need
for a durable end pointer. Expiring one extent frees it for first-fit reuse.
When the final file object expires the worker closes the descriptor, releasing
the whole reservation. Partial expansion errors publish no object. Expiration
does not guarantee secure erasure. A process crash between creation and
unlink can leave an empty file.

## Reproduction

Use a Linux host and the [pinned ICK producer](https://github.com/isomorphisms/ai-ci/tree/015cc7901ae0b3ad262b476f24e129b53c56db95/ick-host).
Set `ICK` to its qualified compiler and `APPENDFAT_ROOT` to the checkout of
`isomorphisms/sd-card-append-fat` at `94fcbbfabd7597bbd2d13ad9b8784a4e2f6bb31e`.
Run `make ttl-test` in the Crawl Space checkout. The target verifies both
library files against [their digests](../tests/appendfat.sha256) before
compilation. [CI](../.github/workflows/ttl.yml) supplies these inputs.

The tests exercise actual worker pipes, binary records, automatic idle
release, reuse of a 127-byte internal gap in a full file, interrupted growth,
retry and read admission one nanosecond before and exactly at expiry.
They use newly created host scratch directories. Physical SD-card behavior,
Android installation and kernel-level placement remain untested.
