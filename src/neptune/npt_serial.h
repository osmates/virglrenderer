/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * Rings decode in parallel, but the host library's command lists, command
 * allocators and D3D11 device contexts are not free-threaded.  Each such
 * object gets an npt_object_lock, held for every command that runs a method
 * on it; a command list also holds the lock of the allocator it records
 * into, so an allocator Reset cannot free what a list is writing or a queue
 * is walking.
 *
 * Lock order: object locks are taken with no context mutex held, and a
 * command that needs more than one takes them in address order, dropping
 * and retaking the ones it holds when a new one is contended.
 */

#ifndef NPT_SERIAL_H
#define NPT_SERIAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "c11/threads.h"

struct npt_object_lock {
   mtx_t mutex;
   _Atomic uint32_t refs;
   /* A command list's allocator, with a ref; read and written under
    * `mutex`. */
   struct npt_object_lock *allocator;
};

/* The object locks a decoder holds for the command it is dispatching. */
struct npt_lockset {
   struct npt_object_lock **held;
   uint32_t count;
   uint32_t cap;
};

struct npt_object_lock *
npt_object_lock_create(void);

void
npt_object_lock_ref(struct npt_object_lock *lock);

/* True when that was the last ref: the caller frees the lock with
 * npt_object_lock_destroy once no decoder can still be using it, and
 * drops the ref it held on `allocator`. */
bool
npt_object_lock_unref(struct npt_object_lock *lock);

void
npt_object_lock_destroy(struct npt_object_lock *lock);

/* Points a command list, held or not yet published, at the allocator it
 * now records into.  Returns the allocator it recorded into before, whose
 * ref passes to the caller. */
struct npt_object_lock *
npt_object_lock_bind(struct npt_object_lock *list,
                     struct npt_object_lock *allocator);

bool
npt_lockset_holds(const struct npt_lockset *set,
                  const struct npt_object_lock *lock);

/* Takes `lock` for the rest of the command. */
void
npt_lockset_add(struct npt_lockset *set, struct npt_object_lock *lock);

/* Takes a command list's lock and the lock of the allocator it records
 * into, as that stands once both are held. */
void
npt_lockset_add_list(struct npt_lockset *set, struct npt_object_lock *list);

/* Drops every lock the set holds.  A command holds none while the
 * commands of an EXECUTE_COMMAND_STREAM it carries are dispatched. */
void
npt_lockset_release(struct npt_lockset *set);

void
npt_lockset_fini(struct npt_lockset *set);

#endif /* NPT_SERIAL_H */
