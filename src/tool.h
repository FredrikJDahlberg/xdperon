// SPDX-License-Identifier: Apache-2.0
// What the command-line tools have in common.
#ifndef XDPERON_TOOL_H
#define XDPERON_TOOL_H

#include <signal.h>
#include <stdint.h>

#include "histogram.h"

// Each tool defines its name, for its messages.
extern const char tool_name[];

// 1 until SIGINT or SIGTERM, once stop_on_signals has been called.
extern volatile sig_atomic_t running;
void stop_on_signals(void);

// Exits the process with a message.
__attribute__((noreturn, format(printf, 1, 2))) void fail(const char* format, ...);

uint64_t now_ns(void);

// Reads a number, or exits with a message that calls it by the name given.
uint64_t parse_number(const char* name, const char* text, uint64_t least, uint64_t most);

void print_latency(const struct histogram* latency);

#endif
