#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition) do {                                                \
    if (!(condition)) {                                                     \
        fprintf(stderr, "FAIL ttl_worker_test.c:%d %s\n", __LINE__, #condition); \
        exit(1);                                                            \
    }                                                                       \
} while (0)

static char directory[] = "/tmp/crawlspace-worker-XXXXXX";
static const char *program;
static pid_t child;
static FILE *request, *reply;

static void start(void) {
    int input[2], output[2];
    CHECK(pipe(input) == 0 && pipe(output) == 0);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(dup2(input[0], STDIN_FILENO) >= 0);
        CHECK(dup2(output[1], STDOUT_FILENO) >= 0);
        close(input[0]);
        close(input[1]);
        close(output[0]);
        close(output[1]);
        execl(program, program, directory, (char *)NULL);
        _exit(127);
    }
    close(input[0]);
    close(output[1]);
    request = fdopen(input[1], "w");
    reply = fdopen(output[0], "r");
    CHECK(request && reply);
}

static void finish(int code) {
    if (request) CHECK(fclose(request) == 0);
    CHECK(fgetc(reply) == EOF && feof(reply));
    CHECK(fclose(reply) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == code);
}

static const char *response(void) {
    static char line[128];
    if (request) CHECK(fflush(request) == 0);
    CHECK(fgets(line, sizeof(line), reply) && strchr(line, '\n'));
    return line;
}

static void expect_error(int error) {
    char expected[32];
    snprintf(expected, sizeof(expected), "ERR %d\n", error);
    CHECK(strcmp(response(), expected) == 0);
}

static uint64_t put(unsigned ms, const unsigned char *payload, size_t size) {
    fprintf(request, "PUT %u %zu\n", ms, size);
    CHECK(fwrite(payload, 1, size, request) == size);
    uint64_t id;
    char end;
    CHECK(sscanf(response(), "OK %" SCNu64 "%c", &id, &end) == 2 && end == '\n' && id);
    return id;
}

static void read_back(uint64_t id, const unsigned char *expected, size_t size) {
    unsigned char actual[65536];
    char header[48];
    snprintf(header, sizeof(header), "DATA %zu\n", size);
    fprintf(request, "GET %" PRIu64 "\n", id);
    CHECK(strcmp(response(), header) == 0);
    CHECK(size <= sizeof(actual) && fread(actual, 1, size, reply) == size);
    CHECK(memcmp(actual, expected, size) == 0);
}

static void round_trip(void) {
    static const unsigned char small[] = {0, '\n', 'G', 'E', 'T', ' ', '1', '\n', 255};
    unsigned char large[65536];
    for (size_t i = 0; i < sizeof(large); i++) large[i] = (unsigned char)i;
    start();
    uint64_t ram = put(10000, small, sizeof(small));
    uint64_t spill = put(10001, large, sizeof(large));
    CHECK(ram != spill);
    fputs("STATS\n", request);
    CHECK(!strcmp(response(), "STATS 2 9 65536 65536\n"));
    read_back(spill, large, sizeof(large));
    read_back(ram, small, sizeof(small));
    fprintf(request, "GET %" PRIu64 "\n", UINT64_MAX);
    expect_error(ENOENT);

    uint64_t brief = put(150, small, sizeof(small));
    CHECK(brief != ram && brief != spill);
    /* No cleanup request or GET. The passive counters must drop on their own. */
    struct timespec pause = {0, 200000000};
    for (int attempt = 0; ; attempt++) {
        CHECK(attempt < 15);
        nanosleep(&pause, NULL);
        fputs("STATS\n", request);
        if (!strcmp(response(), "STATS 2 9 65536 65536\n")) break;
    }
    fprintf(request, "GET %" PRIu64 "\n", brief);
    expect_error(ENOENT);
    read_back(spill, large, sizeof(large));
    finish(0);
}

static void invalid(const char *frame, int error) {
    start();
    fputs(frame, request);
    expect_error(error);
    finish(2);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    program = argv[1];
    alarm(15);
    CHECK(mkdtemp(directory));
    round_trip();
    invalid("PUT 1 65537\n", EMSGSIZE);
    invalid("PUT 0 1\n", EINVAL);
    invalid("PUT 4294967296 1\n", EINVAL);
    invalid("GET 18446744073709551616\n", EINVAL);
    invalid("GET -1\n", EINVAL);
    invalid("STATS extra\n", EINVAL);

    start();
    fputs("PUT 1 5\nabc", request);
    CHECK(fclose(request) == 0);
    request = NULL;
    expect_error(EPROTO);
    finish(2);

    /* Backend errors consume the whole frame and leave the stream usable. */
    CHECK(rmdir(directory) == 0);
    start();
    fputs("PUT 10001 3\nabc", request);
    expect_error(ENOENT);
    const unsigned char byte = 0;
    uint64_t id = put(10000, &byte, 1);
    read_back(id, &byte, 1);
    finish(0);
    puts("PASS: TTL worker pipes, binary framing, placement, expiry and errors");
    return 0;
}
