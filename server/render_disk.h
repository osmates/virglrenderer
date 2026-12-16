/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#ifndef RENDER_DISK_H
#define RENDER_DISK_H

#include "render_common.h"

/* What App Sandbox lets the server and its contexts write: the container's home
 * and the cache folder macOS keeps for the container, where Metal and DXMT keep
 * their shader caches.  Each call refuses to act outside a container. */

/* Everything goes, also what a context locked and the preferences cfprefsd
 * keeps for the container. */
bool
render_disk_empty(void);

/* In bytes on disk, or UINT64_MAX if a context made it impossible to tell, which
 * is over any limit. */
uint64_t
render_disk_size(void);

/* A descriptor that turns readable whenever the folders hold more than limit,
 * from a thread that measures them after the volume's free space fell or a while
 * passed.  -1 on failure. */
int
render_disk_watch(uint64_t limit);

#endif /* RENDER_DISK_H */
