# How much does a separate deadline cost?

Each price gets its own PUT, 64-bit ID and exact expiration. The worker
can share a description of those deadlines even when no two are equal.
A refresh still creates a new ID. The old object expires on its own schedule.

## Allocated bytes for 1,000 two-byte prices

| Index | RAM only | 500 in each tier | File only |
| --- | ---: | ---: | ---: |
| Original record | 32,768 | 32,768 | 32,768 |
| Compact location union | 28,576 | 26,576 | 24,576 |
| Spans, same deadline | 8,240 | 4,192 | 48 |
| Spans, 1 ms apart | 8,240 | 4,192 | 48 |
| Spans, 1 ms apart with jitter | 12,336 | 8,288 | 4,144 |
| Spans, descending deadlines | 32,768 | 32,768 | 32,768 |

The two fixed-record layouts use the same bytes under all four schedules.
These are requested allocation sizes at the end of the fill, including spare
slots and all separate timing and pointer arrays. They exclude the 2,000
payload bytes, fixed store, scratch buffers, allocator overhead and any
overlap of old and new allocations during growth. RAM still needs one
payload allocation per ID. This experiment measures neither RSS nor peak
heap use.

The [original array](https://github.com/isomorphisms/crawlspace/blob/d18924ca05c9dca4f4f3083c639fca816bbd836b/src/ttl.c)
reserves 1,024 records of 32 bytes. The [compact control](https://github.com/isomorphisms/crawlspace/blob/dc7ce386714a718a438873cad50b5236d431dac5/src/ttl.c)
uses the position in the array to distinguish tiers. A 24-byte record
contains ID, deadline and either a file extent or a RAM pointer. Count the
four-byte length stored with each RAM allocation too.

The [candidate](../src/ttl.c) keeps the same file-first order and stores
a run of adjacent records in a 32-byte span. A singleton fits inline.
For two or more members a 16-byte allocation holds the file origin,
nanosecond step and optional delta-table pointer. RAM spans also hold a
vector of payload pointers. For 500 prices in each tier the two spans
therefore need 64 + 32 + 512 × 8 = 4,192 bytes. A regular file span needs
only 32 + 16 = 48 bytes because each offset follows from the first offset,
length and member number. The [original one-PUT case](ttl.md#one-hour-of-prices)
costs 32 bytes and gives the whole batch just one ID.

## Admission and expiration

Only consecutive IDs of the same length in the same tier can share a
span. File bytes must also be adjacent in ascending offset order. The
worker samples CLOCK_BOOTTIME after copying each payload. It compares
each observed deadline against the first deadline plus the exact step
times the member number. A zero step represents equal deadlines. At
the first mismatch the worker expands the arithmetic sequence to exact
32-bit nanosecond offsets, then appends each actual offset. Vectors grow
in powers of two. Jitter costs another 1,024 × 4 bytes for this workload.

A deadline earlier than its predecessor, a difference above 4,294,967,295 ns
from the span origin or a full 1,024-member span starts another span. The
difference limit applies only to sharing. The absolute deadline, ID and
supported lifetime range remain unchanged. A failed conversion can fall
back to a singleton. If that also fails, no new ID is published.

GET finds the span by ID, checks the member's deadline under lock and
reads from the original location. A collector only needs to discard a
prefix of each span. It advances the first live member and arms the next
deadline. It frees expired RAM buffers and exposes file gaps for first-fit
reuse. On reaching one-quarter occupancy the worker attempts to shrink
the pointer and timing vectors and the span array. A failed shrink can
retain spare capacity without reviving an expired object. One survivor
needs no side allocation. An empty store releases the index.

The new 65,536-object limit bounds the number of live IDs. It does not
preallocate space for them. GET, first-fit file placement, stats and
collection can still scan every span. Alternating lengths or decreasing
deadlines can give one span per ID, so a full sequence of file inserts
can still require quadratic work. The object limit is a guard against
unbounded growth, not a throughput estimate.

## Operation costs

The [comparison run](https://github.com/isomorphisms/crawlspace/actions/runs/53210895526/job/164779242798)
built all three implementations on one Ubuntu 24.04 x86-64 runner with
the pinned ICK compiler at O2 and the verified append-fat library. The
[full table](ttl-index.tsv) gives all 252 phase measurements, with a
layout column added to the benchmark output. The following are median
nanoseconds per call for the 1 ms schedule.

| Tier | Layout | PUT | GET | Refresh | Sweep 500 | Sweep remaining originals |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| RAM | Original | 28 | 287 | 70 | 4,456 | 3,766 |
| RAM | Union | 31 | 203 | 140 | 4,577 | 3,835 |
| RAM | Spans | 28 | 13 | 200 | 5,118 | 13,741 |
| Mixed | Original | 670 | 481 | 1,653 | 4,687 | 731 |
| Mixed | Union | 628 | 511 | 1,802 | 4,747 | 531 |
| Mixed | Spans | 497 | 338 | 1,633 | 5,538 | 2,223 |
| File | Original | 1,238 | 822 | 2,904 | 1,652 | 741 |
| File | Union | 1,195 | 832 | 2,935 | 1,352 | 481 |
| File | Spans | 933 | 676 | 2,844 | 2,314 | 2,053 |

For regular prices, GET improved in all three placements. Both sweeps
cost more with spans. A single RAM refresh also cost more. In the
descending control a RAM GET took 424 ns with spans versus 164 ns in
the original array. The union used fewer bytes than spans in that case.
Host scheduling, caches and file I/O influence these numbers. They are
one run, with no timing pass threshold.

[The benchmark](../tests/ttl_bench.c) calls the public C API directly.
It takes the median of 11 trials using CLOCK_MONOTONIC and divides each
phase by its call count. PUT and GET each cover 1,000 calls. PUT includes
setting the precomputed test time. Refresh is one new two-byte PUT 1 ms
before the first expiry. A sweep times a single 4,097-byte PUT that forces
foreground collection and fails with ENOSPC, including the placement
check and refusal. Stats and byte comparisons are outside those timings.
The test advances the caller's boot clock while real timer deadlines
remain far in the future. These costs exclude pipe and process startup.

All three one-hour cases use the same 4,096-byte file budget and RAM
budgets of 4,096, 1,000 or zero bytes. The test owner allows an hour in
RAM. The worker's ordinary 10-second threshold would send these prices
to file. Equal times, 1 ms steps, and 1 ms steps plus (i² mod 1,009) ns
all have 1,000 separate IDs. The descending control changes the lifetime
to 3,600,999 − i ms and writes at one instant. It raises the RAM threshold
by 999 ms to preserve placement and reverses the original set of deadlines.

## What is reclaimed

In the mixed 1 ms run, the index used 4,192 bytes after fill, 4,256
after refresh and 144 after the first 500 expirations. At that point RAM
payload had fallen from 1,000 bytes to zero. The file held 1,002 live
bytes and retained its 4,096-byte reservation. After the last original
expired, the replacement occupied two file bytes with 32 index bytes.
The baseline still held 32,768 index bytes. Refilling 999 prices left
the replacement intact and every stale ID unreadable. The final sweep
returned index, RAM, file and reservation counts to zero in every trial.

The candidate rearms the timer after a foreground sweep. The two older
implementations leave the prior timer armed until the collector runs.
With the controlled clock that can cause repeated scans on refill, so
the refill column in the full data includes a timer-policy difference.
The first PUT and GET phases precede that difference.

The independent [middle-extent probe](../tests/ttl_reuse_probe.c) also
observed 4,096 reusable bytes in a full 12 KiB file and zero blocks
returned to the filesystem at expiration. The replacement used the same
gap. The two neighbors and the old ID behaved as before.

## Reproduction and checks

Use the [TTL build inputs](ttl.md#reproduction). Run `make ttl-test`
for the independent-reader price workload, partial append-fat growth,
idle timers and gap reuse. The [span tests](../tests/ttl_span_test.c)
exercise sub-millisecond differences, the 32-bit boundary, interrupted
conversion, sparse tables and a full arena with 2,050 live IDs. The
capacity test reads back 65,536 live IDs and checks refusal of the next
one while payload space is available.

Run `make ttl-bench` for the current implementation. To repeat the
three-way comparison use a checkout with the history of
[the measured revision](https://github.com/isomorphisms/crawlspace/commit/6dba153eb6c481f42c01f3c20facff9bd59a1a2f)
and run `make ttl-compare`. That target extracts the original and union
sources from their pinned commits. Routine CI needs only the current tree.
The sanitizer run uses AddressSanitizer and UndefinedBehaviorSanitizer
with leak detection disabled. The hour is simulated. The live timer
tests run on Linux. No phone, suspend or physical flash behavior was
measured.
