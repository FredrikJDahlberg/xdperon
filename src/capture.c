// SPDX-License-Identifier: Apache-2.0
// xdperon-capture: writes what a running media driver sends and receives with AF_XDP to a file for tcpdump and
// Wireshark, of the format pcapng. It can start and stop at any time. The driver never waits for it.
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <linux/falloc.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../core/capture.h"
#include "tool.h"

const char tool_name[] = "xdperon-capture";

enum
{
    BEAT_MS = 200,
    START_MS = 5000,        // for the driver to notice, which looks every second
    DRIVER_SILENT_MS = 10000,
    IDLE_US = 1000,
    FILE_BUFFER = 1 << 20,
    BLOCK_MOST = CAPTURE_MOST_LENGTH + 64,
    DEFAULT_MOST_MB = 1000,
    ETHERNET = 1, // pcapng's numbers from here
    OPTION_NAME = 2,
    OPTION_RESOLUTION = 9,
    OPTION_FLAGS = 2,
    OPTION_LEFT_OUT = 5,
    INBOUND = 1,
    OUTBOUND = 2
};

struct block
{
    size_t length;
    uint8_t bytes[BLOCK_MOST];
};

static struct capture_control* control;
static uint64_t interrupted; // set by the beats' thread

static uint64_t monotonic_ms(void)
{
    return now_ns() / 1000000;
}

static uint64_t load(const uint64_t* value)
{
    return __atomic_load_n(value, __ATOMIC_ACQUIRE);
}

// A thread of its own, so that a slow disk does not make the driver think that nobody reads.
static void* beat(void* unused)
{
    uint64_t last = monotonic_ms();
    for (;;)
    {
        const uint64_t now = monotonic_ms();
        if (now > last + CAPTURE_READER_LIFETIME_MS)
        {
            __atomic_store_n(&interrupted, 1, __ATOMIC_RELAXED);
        }
        last = now;
        __atomic_store_n(&control->reader_ms, now, __ATOMIC_RELEASE);
        usleep(BEAT_MS * 1000);
    }
    return unused;
}

static void put(struct block* block, const void* bytes, size_t length)
{
    memcpy(block->bytes + block->length, bytes, length);
    block->length += length;
    while (block->length % 4)
    {
        block->bytes[block->length++] = 0;
    }
}

static void put32(struct block* block, uint32_t value)
{
    put(block, &value, sizeof(value));
}

static void put_option(struct block* block, uint16_t code, const void* value, uint16_t length)
{
    put(block, (const uint16_t[]){ code, length }, 4);
    put(block, value, length);
}

static void begin(struct block* block, uint32_t type)
{
    block->length = 0;
    put32(block, type);
    put32(block, 0); // the length, which end sets
}

static void put_time(struct block* block, uint64_t time_ns)
{
    put32(block, (uint32_t)(time_ns >> 32));
    put32(block, (uint32_t)time_ns);
}

static size_t end(struct block* block, FILE* file)
{
    const uint32_t length = (uint32_t)block->length + 4;
    put32(block, length);
    memcpy(block->bytes + 4, &length, sizeof(length));
    if (fwrite(block->bytes, 1, length, file) != length)
    {
        fail("cannot write: %s", strerror(errno));
    }
    return length;
}

static size_t write_start(FILE* file)
{
    struct block block;
    begin(&block, 0x0A0D0D0A);
    put32(&block, 0x1A2B3C4D);
    put32(&block, 1); // version 1.0
    put32(&block, UINT32_MAX); // no length of it all, of 64 bits
    put32(&block, UINT32_MAX);
    size_t written = end(&block, file);
    for (uint32_t i = 0; i < control->interfaces; ++i)
    {
        begin(&block, 1);
        put32(&block, ETHERNET);
        put32(&block, CAPTURE_MOST_LENGTH);
        put_option(&block, OPTION_NAME, control->names[i],
                   (uint16_t)strnlen(control->names[i], CAPTURE_NAME_LENGTH));
        put_option(&block, OPTION_RESOLUTION, &(const uint8_t){ 9 }, 1); // nanoseconds
        put32(&block, 0);
        written += end(&block, file);
    }
    return written;
}

static size_t write_frame(FILE* file, const struct capture_record* record, const uint8_t* frame)
{
    struct block block;
    begin(&block, 6);
    put32(&block, record->interface);
    put_time(&block, record->time_ns);
    put32(&block, record->length);
    put32(&block, record->length);
    put(&block, frame, record->length);
    put_option(&block, OPTION_FLAGS, &(const uint32_t){ record->sent ? OUTBOUND : INBOUND }, 4);
    put32(&block, 0);
    return end(&block, file);
}

// The count is not kept for each interface, so the first has it all.
static void write_end(FILE* file, uint64_t left_out)
{
    struct timespec time;
    clock_gettime(CLOCK_REALTIME, &time);
    struct block block;
    begin(&block, 5);
    put32(&block, 0);
    put_time(&block, (uint64_t)time.tv_sec * 1000000000u + (uint64_t)time.tv_nsec);
    put_option(&block, OPTION_LEFT_OUT, &left_out, sizeof(left_out));
    put32(&block, 0);
    end(&block, file);
}

static int open_ring(const char* directory)
{
    char path[4096];
    snprintf(path, sizeof(path), "%s/xdperon-capture", directory);
    const int ring = open(path, O_RDWR | O_CLOEXEC);
    if (ring < 0)
    {
        fail("no driver with AF_XDP has its directory at %s, or you may not read it: %s", directory, strerror(errno));
    }
    struct stat status;
    if (fstat(ring, &status) < 0 || status.st_size != (off_t)CAPTURE_RING_AT + CAPTURE_RING_SIZE)
    {
        fail("%s is of another version of xdperon", path);
    }
    control = mmap(NULL, sizeof(*control), PROT_READ | PROT_WRITE, MAP_SHARED, ring, 0);
    if (control == MAP_FAILED)
    {
        fail("cannot map %s: %s", path, strerror(errno));
    }
    if (load(&control->magic) != CAPTURE_MAGIC || control->interfaces > CAPTURE_MOST_INTERFACES)
    {
        fail("%s is of another version of xdperon", path);
    }
    if (flock(ring, LOCK_EX | LOCK_NB) < 0)
    {
        fail("another xdperon-capture reads from this driver");
    }
    // Before the driver writes, which a lack of memory would kill.
    const int reason = posix_fallocate(ring, CAPTURE_RING_AT, CAPTURE_RING_SIZE);
    if (reason)
    {
        fail("no room for %u MB in %s: %s", CAPTURE_RING_SIZE >> 20, directory, strerror(reason));
    }
    return ring;
}

static bool is_driver_gone(int ring)
{
    struct stat status;
    return fstat(ring, &status) < 0 || status.st_nlink == 0 ||
           monotonic_ms() > load(&control->writer_ms) + DRIVER_SILENT_MS;
}

static void wait_for_driver(int ring, uint64_t writing)
{
    const uint64_t until = monotonic_ms() + START_MS;
    while (load(&control->writing) != writing && monotonic_ms() < until && !is_driver_gone(ring))
    {
        usleep(IDLE_US);
    }
}

static FILE* open_file(const char* path)
{
    if (strcmp(path, "-") == 0)
    {
        return stdout;
    }
    const int file = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (file < 0)
    {
        fail("cannot make %s: %s", path, strerror(errno));
    }
    return fdopen(file, "w");
}

__attribute__((noreturn)) static void print_usage(FILE* stream, int status)
{
    fputs("usage: xdperon-capture --write FILE [options]\n"
          "Writes what a running media driver sends and receives with AF_XDP, for tcpdump and Wireshark.\n\n"
          "  --write FILE      a new file, or - for standard output\n"
          "  --aeron-dir DIR   the driver's directory (AERON_DIR, or /dev/shm/aeron-<user>)\n"
          "  --max-size MB     stop when the file is this long (1000)\n"
          "  --seconds N       stop after this long (when interrupted)\n",
          stream);
    exit(status);
}

int main(int argc, char** argv)
{
    static const struct option options[] = { { "write", required_argument, NULL, 'w' },
                                             { "aeron-dir", required_argument, NULL, 'd' },
                                             { "max-size", required_argument, NULL, 'm' },
                                             { "seconds", required_argument, NULL, 's' },
                                             { "help", no_argument, NULL, 'h' },
                                             { NULL, 0, NULL, 0 } };
    const char* path = NULL;
    const char* directory = getenv("AERON_DIR");
    uint64_t most = DEFAULT_MOST_MB;
    uint64_t seconds = 0;
    for (int option; (option = getopt_long(argc, argv, "", options, NULL)) != -1;)
    {
        switch (option)
        {
            case 'w':
                path = optarg;
                break;
            case 'd':
                directory = optarg;
                break;
            case 'm':
                most = parse_number("--max-size", optarg, 1, 1000000);
                break;
            case 's':
                seconds = parse_number("--seconds", optarg, 1, 1000000);
                break;
            case 'h':
                print_usage(stdout, EXIT_SUCCESS);
            default:
                print_usage(stderr, EXIT_FAILURE);
        }
    }
    if (!path || optind != argc)
    {
        print_usage(stderr, EXIT_FAILURE);
    }
    char usual[256];
    if (!directory || !*directory)
    {
        const struct passwd* user = getpwuid(getuid());
        snprintf(usual, sizeof(usual), "/dev/shm/aeron-%s", user ? user->pw_name : "default");
        directory = usual;
    }

    const int ring = open_ring(directory);
    const uint8_t* records = capture_map_ring(ring);
    if (!records)
    {
        fail("cannot map the driver's frames: %s", strerror(errno));
    }
    if (is_driver_gone(ring))
    {
        fail("the driver of %s does not run", directory);
    }
    FILE* file = open_file(path);
    if (!file || setvbuf(file, NULL, _IOFBF, FILE_BUFFER) != 0)
    {
        fail("no memory");
    }

    uint64_t head = load(&control->tail);
    const uint64_t left_out_before = load(&control->left_out);
    __atomic_store_n(&control->head, head, __ATOMIC_RELEASE);
    sigset_t all;
    sigset_t before;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &before); // they are for this thread, not for the one of the beats
    pthread_t beats;
    if (pthread_create(&beats, NULL, beat, NULL) != 0)
    {
        fail("cannot start a thread");
    }
    pthread_sigmask(SIG_SETMASK, &before, NULL);
    stop_on_signals();
    wait_for_driver(ring, 1);
    if (!load(&control->writing))
    {
        fail("the driver does not answer");
    }
    fprintf(stderr, "capturing\n");

    const char* reason = "stopped";
    const uint64_t until = seconds ? monotonic_ms() + seconds * 1000 : UINT64_MAX;
    uint64_t written = write_start(file);
    uint64_t frames = 0;
    for (bool more = true; more;)
    {
        // Looked at before the frames, so that all of them until then are written.
        if (!running || monotonic_ms() >= until)
        {
            more = false;
        }
        else if (is_driver_gone(ring))
        {
            reason = "the driver ended";
            more = false;
        }
        const uint64_t tail = load(&control->tail);
        const bool idle = head == tail;
        while (head != tail)
        {
            const uint8_t* at = records + head % CAPTURE_RING_SIZE;
            struct capture_record record;
            memcpy(&record, at, sizeof(record));
            const size_t size = capture_record_size(record.length);
            if (record.length > CAPTURE_MOST_LENGTH || size > tail - head || record.interface >= control->interfaces)
            {
                fail("the driver's frames are damaged, after %" PRIu64, frames);
            }
            if (written + BLOCK_MOST > most << 20)
            {
                reason = "the file is as long as --max-size lets it be";
                more = false;
                break;
            }
            written += write_frame(file, &record, at + sizeof(record));
            ++frames;
            head += size;
            __atomic_store_n(&control->head, head, __ATOMIC_RELEASE);
        }
        if (idle && more)
        {
            fflush(file); // for who looks at it meanwhile
            usleep(IDLE_US);
        }
    }

    const uint64_t left_out = load(&control->left_out) - left_out_before;
    write_end(file, left_out);
    if (fclose(file) != 0)
    {
        fail("cannot write: %s", strerror(errno));
    }
    pthread_cancel(beats);
    pthread_join(beats, NULL);
    __atomic_store_n(&control->reader_ms, 0, __ATOMIC_RELEASE);
    fprintf(stderr, "%s: %" PRIu64 " frames written, %" PRIu64 " left out\n", reason, frames, left_out);
    if (__atomic_load_n(&interrupted, __ATOMIC_RELAXED))
    {
        fprintf(stderr, "this process was held up for seconds, when frames were left out and not counted\n");
    }
    // The memory is given back once the driver does not write to it.
    wait_for_driver(ring, 0);
    if (!load(&control->writing))
    {
        fallocate(ring, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, CAPTURE_RING_AT, CAPTURE_RING_SIZE);
    }
    return left_out || interrupted ? 2 : 0;
}
