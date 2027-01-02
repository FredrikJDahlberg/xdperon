// SPDX-License-Identifier: Apache-2.0
#include "capture.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

struct capture
{
    bool on;
    uint64_t tail; // as in control, which is not read back
    uint8_t* ring;
    struct capture_control* control;
    char* path;
};

uint8_t* capture_map_ring(int file)
{
    uint8_t* ring = mmap(NULL, 2 * (size_t)CAPTURE_RING_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ring == MAP_FAILED)
    {
        return NULL;
    }
    for (int half = 0; half < 2; ++half)
    {
        if (mmap(ring + half * (size_t)CAPTURE_RING_SIZE, CAPTURE_RING_SIZE, PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_FIXED, file, CAPTURE_RING_AT) == MAP_FAILED)
        {
            const int reason = errno;
            munmap(ring, 2 * (size_t)CAPTURE_RING_SIZE);
            errno = reason;
            return NULL;
        }
    }
    return ring;
}

struct capture* capture_open(const char* path, const char* const* interfaces, int count)
{
    if (count > CAPTURE_MOST_INTERFACES)
    {
        errno = EINVAL;
        return NULL;
    }
    struct capture* self = calloc(1, sizeof(*self));
    if (!self)
    {
        return NULL;
    }
    self->path = strdup(path);
    self->control = MAP_FAILED;
    unlink(path); // a killed process's: its reader sees that it is gone
    const int file = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0660);
    // It takes no memory until the reader allocates it, which the writer must not find out to be impossible.
    if (self->path && file >= 0 && ftruncate(file, (off_t)CAPTURE_RING_AT + CAPTURE_RING_SIZE) == 0)
    {
        self->control = mmap(NULL, sizeof(*self->control), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
        self->ring = self->control == MAP_FAILED ? NULL : capture_map_ring(file);
    }
    const int reason = errno;
    if (file >= 0)
    {
        close(file);
    }
    if (!self->ring)
    {
        capture_close(self);
        errno = reason;
        return NULL;
    }
    self->control->interfaces = (uint32_t)count;
    for (int i = 0; i < count; ++i)
    {
        snprintf(self->control->names[i], CAPTURE_NAME_LENGTH, "%s", interfaces[i]);
    }
    // A reader that comes before the first look must not think that nobody writes.
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    self->control->writer_ms = (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
    __atomic_store_n(&self->control->magic, CAPTURE_MAGIC, __ATOMIC_RELEASE);
    return self;
}

void capture_close(struct capture* self)
{
    if (self->ring)
    {
        munmap(self->ring, 2 * (size_t)CAPTURE_RING_SIZE);
    }
    if (self->control != MAP_FAILED)
    {
        munmap(self->control, sizeof(*self->control));
        unlink(self->path);
    }
    free(self->path);
    free(self);
}

int capture_find(const struct capture* self, const char* interface)
{
    for (int i = 0; i < CAPTURE_MOST_INTERFACES && i < (int)self->control->interfaces; ++i)
    {
        if (strncmp(self->control->names[i], interface, CAPTURE_NAME_LENGTH) == 0)
        {
            return i;
        }
    }
    return -1;
}

void capture_look(struct capture* self, uint64_t now_ms)
{
    const uint64_t beat = __atomic_load_n(&self->control->reader_ms, __ATOMIC_ACQUIRE);
    self->on = beat && now_ms < beat + CAPTURE_READER_LIFETIME_MS;
    __atomic_store_n(&self->control->writing, self->on, __ATOMIC_RELAXED);
    __atomic_store_n(&self->control->writer_ms, now_ms, __ATOMIC_RELEASE);
}

bool capture_is_on(const struct capture* self)
{
    return self->on;
}

void capture_add(struct capture* self, int interface, bool sent, const uint8_t* frame, size_t length, uint64_t time_ns)
{
    const size_t size = capture_record_size(length);
    const uint64_t used = self->tail - __atomic_load_n(&self->control->head, __ATOMIC_ACQUIRE);
    if (length > CAPTURE_MOST_LENGTH || used > CAPTURE_RING_SIZE || CAPTURE_RING_SIZE - used < size)
    {
        __atomic_fetch_add(&self->control->left_out, 1, __ATOMIC_RELAXED);
        return;
    }
    uint8_t* at = self->ring + self->tail % CAPTURE_RING_SIZE;
    const struct capture_record record = { .time_ns = time_ns,
                                           .length = (uint16_t)length,
                                           .interface = (uint8_t)interface,
                                           .sent = sent };
    memcpy(at, &record, sizeof(record));
    memcpy(at + sizeof(record), frame, length);
    self->tail += size;
    __atomic_store_n(&self->control->tail, self->tail, __ATOMIC_RELEASE);
}
