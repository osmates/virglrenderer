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
 * and retaking the ones it holds when a new one is contended.  After a
 * retake every list's allocator is read again, as another ring may have
 * moved a list while it was dropped.
 *
 * ID3D11Multithread::Enter keeps its context's lock past the command until
 * the same ring's Leave.  No command that waits for a context lock holds
 * another lock, so a ring that entered may still take others.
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

#define NPT_LOCKSET_MAX_ENTERED 4

/* The object locks a decoder holds for the command it is dispatching, and
 * the ones it entered for longer. */
struct npt_lockset {
   struct npt_object_lock **held;
   uint32_t count;
   uint32_t cap;
   /* The command lists among `held`. */
   struct npt_object_lock **lists;
   uint32_t list_count;
   uint32_t list_cap;
   struct {
      struct npt_object_lock *lock;
      uint32_t depth;
   } entered[NPT_LOCKSET_MAX_ENTERED];
   uint32_t entered_count;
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

/* Held for this command, or entered. */
bool
npt_lockset_holds(const struct npt_lockset *set,
                  const struct npt_object_lock *lock);

/* Takes `lock` for the rest of the command.  False when the set could not
 * grow to hold it: the command must not run. */
bool
npt_lockset_add(struct npt_lockset *set, struct npt_object_lock *lock);

/* Takes a command list's lock and the lock of the allocator it records
 * into, as that stands once both are held. */
bool
npt_lockset_add_list(struct npt_lockset *set, struct npt_object_lock *list);

/* Keeps `lock`, held for this command or entered, until a matching
 * npt_lockset_leave; the first enter takes a ref.  False when the set has
 * no room for it. */
bool
npt_lockset_enter(struct npt_lockset *set, struct npt_object_lock *lock);

/* Ends one npt_lockset_enter of `lock`, unlocking it after the last, when
 * *last is set and the caller drops the ref.  False, with nothing done,
 * when this set has not entered it. */
bool
npt_lockset_leave(struct npt_lockset *set, struct npt_object_lock *lock,
                  bool *last);

/* Unlocks every entered lock into `out` (NPT_LOCKSET_MAX_ENTERED), whose
 * refs pass to the caller; returns how many. */
uint32_t
npt_lockset_leave_all(struct npt_lockset *set, struct npt_object_lock **out);

/* Drops every lock held for the command.  A command holds none while the
 * commands of an EXECUTE_COMMAND_STREAM it carries are dispatched. */
void
npt_lockset_release(struct npt_lockset *set);

void
npt_lockset_fini(struct npt_lockset *set);

#endif /* NPT_SERIAL_H */
