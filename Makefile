CC ?= cc
CFLAGS ?= -std=c11 -D_GNU_SOURCE -Os -Wall -Wextra -Werror
BUILD_ID ?= $(shell git rev-parse HEAD 2>/dev/null || printf unknown)
BUILD_ID_CFLAG := -DCRAWLSPACE_BUILD_ID=\"$(BUILD_ID)\"

HOST_BUILD := build/host
HOST_BINARY := $(HOST_BUILD)/crawlspace
HOST_TEST := $(HOST_BUILD)/protocol_test

.PHONY: all test clean

all: $(HOST_BINARY)

$(HOST_BUILD):
	mkdir -p $@

$(HOST_BINARY): src/crawlspace.c | $(HOST_BUILD)
	$(CC) $(CFLAGS) $(BUILD_ID_CFLAG) -fPIE -pie $< -o $@

$(HOST_TEST): tests/protocol_test.c | $(HOST_BUILD)
	$(CC) $(CFLAGS) $< -o $@

test: $(HOST_BINARY) $(HOST_TEST)
	$(HOST_TEST) $(HOST_BINARY)
	$(HOST_BINARY) --version | grep -Fx 'crawlspace transport=2 discovery=1'
	$(HOST_BINARY) --build-id | grep -Fx '$(BUILD_ID)'

clean:
	rm -rf $(HOST_BUILD)

# Isolated from the Android command bridge. Build the actual append-fat
# userspace library with ICK, including its literal integer division.
APPENDFAT_ROOT ?= .appendfat
TTL_CC = "$(ICK)" $(TTL_FLAGS) -fno-link-libatomic -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -pthread -Isrc -I"$(APPENDFAT_ROOT)/lib"
TTL_LIB = src/ttl.c "$(APPENDFAT_ROOT)/lib/appendfat_arena.c"

.PHONY: ttl ttl-test

ttl: | $(HOST_BUILD)
	test -x "$(ICK)"
	cd "$(APPENDFAT_ROOT)" && sha256sum -c --strict "$(CURDIR)/tests/appendfat.sha256"
	$(TTL_CC) $(TTL_LIB) src/ttl_worker.c -o $(HOST_BUILD)/ttl_worker

ttl-test: ttl
	$(TTL_CC) $(TTL_LIB) tests/ttl_test.c -o $(HOST_BUILD)/ttl_test
	$(TTL_CC) $(TTL_LIB) tests/ttl_fault_test.c -Wl,--wrap=pwrite64,--wrap=clock_gettime -o $(HOST_BUILD)/ttl_fault_test
	$(TTL_CC) tests/ttl_worker_test.c -o $(HOST_BUILD)/ttl_worker_test
	$(HOST_BUILD)/ttl_test
	$(HOST_BUILD)/ttl_fault_test
	$(TTL_CC) $(TTL_LIB) tests/ttl_span_test.c -Wl,--wrap=clock_gettime,--wrap=malloc,--wrap=realloc -o $(HOST_BUILD)/ttl_span_test
	$(HOST_BUILD)/ttl_span_test
	timeout 15 $(HOST_BUILD)/ttl_worker_test "$(abspath $(HOST_BUILD)/ttl_worker)"
	$(TTL_CC) -Dmain=ttl_worker_main -c src/ttl_worker.c -o $(HOST_BUILD)/ttl_worker_main.o
	$(TTL_CC) $(TTL_LIB) $(HOST_BUILD)/ttl_worker_main.o tests/ttl_prices.c -Wl,--wrap=clock_gettime,--wrap=ttl_open,--wrap=ttl_stats -o $(HOST_BUILD)/ttl_prices
	$(TTL_CC) $(TTL_LIB) tests/ttl_reuse_probe.c -o $(HOST_BUILD)/ttl_reuse_probe
	timeout 20 $(HOST_BUILD)/ttl_prices
	timeout 10 $(HOST_BUILD)/ttl_reuse_probe

# Run the identical workload against a selected implementation of ttl.h.
TTL_SOURCE ?= src/ttl.c
.PHONY: ttl-bench
ttl-bench: | $(HOST_BUILD)
	test -x "$(ICK)"
	cd "$(APPENDFAT_ROOT)" && sha256sum -c --strict "$(CURDIR)/tests/appendfat.sha256"
	$(TTL_CC) "$(TTL_SOURCE)" "$(APPENDFAT_ROOT)/lib/appendfat_arena.c" tests/ttl_bench.c -Wl,--wrap=clock_gettime -o $(HOST_BUILD)/ttl_bench
	timeout 30 $(HOST_BUILD)/ttl_bench

.PHONY: ttl-compare
ttl-compare: | $(HOST_BUILD)
	git show d18924ca05c9dca4f4f3083c639fca816bbd836b:src/ttl.c > $(HOST_BUILD)/ttl_base.c
	$(MAKE) ttl-bench TTL_SOURCE=$(HOST_BUILD)/ttl_base.c
	git show dc7ce386714a718a438873cad50b5236d431dac5:src/ttl.c > $(HOST_BUILD)/ttl_union.c
	$(MAKE) ttl-bench TTL_SOURCE=$(HOST_BUILD)/ttl_union.c
	$(MAKE) ttl-bench
