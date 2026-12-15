/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#ifndef PROXY_MEMORY_H
#define PROXY_MEMORY_H

#include "proxy_common.h"

#include "c11/threads.h"

/* Makes one context's shared memory for it, from a thread of its own, so a
 * context that stops reading holds up nothing but its own requests. */
struct proxy_memory {
   int fd;
   /* The context's end, until its first request shows that it took it: macOS
    * empties a socket that nothing but a message in flight holds. */
   int context_fd;
   thrd_t thread;
   /* what the context was given and has not given back */
   uint64_t held;
};

/* On success *out_context_fd is the context's end, which stays mem's. */
bool
proxy_memory_init(struct proxy_memory *mem, int *out_context_fd);

void
proxy_memory_fini(struct proxy_memory *mem);

/* The most all contexts hold together; 0 is the machine's physical memory. */
void
proxy_memory_set_limit(uint64_t limit);

uint64_t
proxy_memory_get_limit(void);

/* What they hold besides shared memory, which leaves less of the limit. */
void
proxy_memory_count(uint64_t bytes);

uint64_t
proxy_memory_get_held(void);

#endif /* PROXY_MEMORY_H */
