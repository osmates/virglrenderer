/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#ifndef PROXY_MEMORY_H
#define PROXY_MEMORY_H

#include "proxy_common.h"

#include "c11/threads.h"

struct proxy_memory_objects {
   struct list_head list;
   uint32_t count;
   uint64_t bytes;
};

/* Makes one context's shared memory for it, from a thread of its own, so a
 * context that stops reading holds up nothing but its own requests.  The proxy
 * keeps a descriptor of each object and counts the object until nobody else has
 * a descriptor or a mapping of it, also past the context's end. */
struct proxy_memory {
   int fd;
   /* The context's end, until its first request shows that it took it: macOS
    * empties a socket that nothing but a message in flight holds. */
   int context_fd;
   thrd_t thread;
   /* releases since the objects were last looked at */
   uint32_t releases;

   /* the rest is guarded by the mutex of all channels */
   struct list_head head;
   struct proxy_memory_objects objects;
   /* the context's process, 0 if it has none of its own */
   pid_t pid;
   /* the context asked for its share of what is free */
   bool shares;
};

/* On success *out_context_fd is the context's end, which stays mem's. */
bool
proxy_memory_init(struct proxy_memory *mem, pid_t pid, int *out_context_fd);

void
proxy_memory_fini(struct proxy_memory *mem);

/* The most all contexts hold together; 0 is the machine's physical memory. */
void
proxy_memory_set_limit(uint64_t limit);

uint64_t
proxy_memory_get_limit(void);

/* Takes what the contexts' processes hold besides shared memory, which leaves
 * less of the limit, and fills in each one's shared memory.  Returns all shared
 * memory, with that of contexts that have ended. */
uint64_t
proxy_memory_count(struct virgl_renderer_context_memory *contexts, uint32_t count);

#endif /* PROXY_MEMORY_H */
