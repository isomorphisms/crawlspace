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
are additional. The [ordered index](ttl-index.md) holds up to 65,536 live
objects. It shares metadata for adjacent records where doing so preserves
every deadline. The C stats API reports allocated index bytes separately
from payload counts. Expiring the last object releases the entire index.
If the object limit is reached or no contiguous file extent fits, PUT
fails with ENOSPC. Live payloads stay in place.

The worker immediately unlinks its new private scratch file before writing
any object. It uses [append-fat's reserve function](https://github.com/isomorphisms/sd-card-append-fat/blob/94fcbbfabd7597bbd2d13ad9b8784a4e2f6bb31e/lib/appendfat_arena.c)
to zero-grow the file in 4 KiB quanta. The volatile index replaces the need
for a durable end pointer. Expiring one extent frees it for first-fit reuse.
When the final file object expires the worker closes the descriptor, releasing
the whole reservation. Partial expansion errors publish no object. Expiration
does not guarantee secure erasure. A process crash between creation and
unlink can leave an empty file.

## One hour of prices

[The price test](../tests/ttl_prices.c) submits 1,000 two-byte values with
a one-hour lifetime and syncs a separate history file. The writer exits.
New processes use the same worker through pipes. One checks the values
and submits a fresh price with a new ID one millisecond before expiry.
The next checks the exact deadline. The last checks after all original
deadlines. None can read expired records. The fresh ID and independently
reopened history still work. A refresh is a new object, with the mapping
from price to ID left to the caller.

The test advances a controlled boot clock for lookups. It does not simulate
a phone suspending or claim an hour of real elapsed time. The independent
idle-release test uses a live timer. Test-only owner budgets give the same
one-hour requests 4,096, 1,000 or zero bytes of available RAM, with 4,096
file bytes in each case. These reproduce capacity limits without claiming
to exhaust system memory. An object must fit entirely in one tier.

On the Linux x86-64 runner the 2,000 payload bytes produced the following
allocated index sizes. This includes spare capacity, RAM pointers and any
timing tables. It excludes the payload, fixed store, allocator overhead,
transfer buffers and other process memory.

| PUTs, 1 ms apart | Old index, any tier | New, ample RAM | New, 1,000 B RAM | New, file only |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 32 | 32 | 32 | 32 |
| 100 | 4,096 | 1,072 | 608 | 48 |
| 1,000 | 32,768 | 8,240 | 4,192 | 48 |

With the 1,000-byte RAM budget a single 2,000-byte object goes to file.
At 100 or 1,000 PUTs each tier holds 1,000 payload bytes. Only the last
row gives every price its own ID and deadline. All three policies use
the same request format. See the [comparison](ttl-index.md) for uneven
timing, unrelated deadlines, operation costs and reclamation.

## What the next writer can reuse

[The mixed-lifetime test](../tests/ttl_reuse_probe.c) fills 12 KiB with
A, B and C. B expires after 500 ms. D has the same size as B. The ordinary
file comparison counts named bytes, unlinks B explicitly and keeps an
earlier reader open. The worker uses a timer. It takes no deletion request.
On host ext4 and tmpfs, each using 4 KiB blocks, the results were the same.

| Observation | Separate files, old B reader open | File managed by worker |
| --- | ---: | ---: |
| Live bytes after B expires | 8,192 | 8,192 |
| Bytes available to D within the 12 KiB budget | 4,096 | 4,096 |
| Blocks returned at B expiry | 0 | 0 |
| Allocated bytes after D | 16,384 | 12,288 |

The old file descriptor could still read B. The worker rejected B's old ID
both before and after reuse. D occupied the former B offset. A and C remained
readable by their original IDs without relocation. The test observes inode
block counts in 512-byte units, not physical flash writes. A and C live
longer than B but are still volatile. These measurements do not establish
restart recovery, hot removal behavior, a retained-object store, or FAT
kernel semantics. The remaining experiments are tracked in
[issue 17](https://github.com/isomorphisms/crawlspace/issues/17) and
[issue 18](https://github.com/isomorphisms/crawlspace/issues/18).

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
