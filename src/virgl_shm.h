/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#ifndef VIRGL_SHM_H
#define VIRGL_SHM_H

#include <stdbool.h>
#include <stdint.h>

/* Shared memory of a context.  A context process in a sandbox that refuses
 * shm_open asks the proxy for it, over the socket virgl_shm_init_channel
 * takes; any other process makes its own.  Any thread may call these. */

/* Returns a descriptor the caller owns, or -1. */
int
virgl_shm_create(uint64_t size, const char *name);

/* Once the memory's mappings are gone.  size is the one it was made with. */
void
virgl_shm_release(uint64_t size);

/* This context's share of what is free under the limit all contexts share.  False
 * without a proxy to ask. */
bool
virgl_shm_get_share(uint64_t *out_share);

/* Takes ownership of the fd. */
void
virgl_shm_init_channel(int fd);

void
virgl_shm_fini_channel(void);

#endif /* VIRGL_SHM_H */
