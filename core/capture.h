// SPDX-License-Identifier: Apache-2.0
// Shows the frames that AF_XDP carries to another process, xdperon-capture, as tcpdump cannot see them. They go through
// a file in shared memory, which one thread writes and never waits for: what the reader has no room for is counted and
// left out. While there is no reader, nothing is written.
#ifndef XDPERON_CAPTURE_H
#define XDPERON_CAPTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CAPTURE_MAGIC 0x3130706163706478ull // changes with the layout below
#define CAPTURE_MOST_INTERFACES 4
#define CAPTURE_NAME_LENGTH 16
#define CAPTURE_RING_AT 65536u          // in the file, and a multiple of any page size
#define CAPTURE_RING_SIZE (32u << 20)   // a power of two
#define CAPTURE_READER_LIFETIME_MS 3000 // without a beat
#define CAPTURE_MOST_LENGTH 4096        // of a frame

// At the start of the file. Times are of CLOCK_MONOTONIC, in ms. The reader could write anything here, so the writer
// uses nothing of it that could make it write outside the ring.
struct capture_control
{
    uint64_t magic; // written last
    uint32_t interfaces;
    char names[CAPTURE_MOST_INTERFACES][CAPTURE_NAME_LENGTH];
    uint64_t reader_ms __attribute__((aligned(128))); // the reader's latest beat, or 0 when it is gone
    uint64_t head;                                    // the reader is done with the bytes before it
    uint64_t writer_ms __attribute__((aligned(128))); // when the writer last looked for a reader, or began
    uint64_t writing;                                 // whether it found one
    uint64_t left_out;                                // frames, since the file was made
    uint64_t tail __attribute__((aligned(128)));      // the writer's: bytes written since the file was made
};

// In the ring at a multiple of 8 bytes, with the frame behind it. Both may go on at the ring's start.
struct capture_record
{
    uint64_t time_ns; // of CLOCK_REALTIME
    uint16_t length;
    uint8_t interface; // in names
    bool sent;
    uint32_t zero;
};

struct capture;

// Makes the file, in place of any that is there. Returns NULL, with errno set, if it cannot.
struct capture* capture_open(const char* path, const char* const* interfaces, int count);
void capture_close(struct capture* self); // and removes the file

// The interface's number for capture_add, or -1.
int capture_find(const struct capture* self, const char* interface);

// Looks whether there is a reader: to be called about once a second. The same thread must do this and capture_add.
void capture_look(struct capture* self, uint64_t now_ms);
bool capture_is_on(const struct capture* self);
void capture_add(struct capture* self, int interface, bool sent, const uint8_t* frame, size_t length, uint64_t time_ns);

// The bytes of a record with a frame of that length.
static inline size_t capture_record_size(size_t length)
{
    return (sizeof(struct capture_record) + length + 7) / 8 * 8;
}

// Maps the ring of an open file twice in a row, so that no record is in two parts. Returns NULL, with errno set, if it
// cannot.
uint8_t* capture_map_ring(int file);

#ifdef __cplusplus
}
#endif

#endif
