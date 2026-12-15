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
 * ID3D11Multithread::Enter gives a ring an object past the command, until
 * its Leave.  That is the lock's `owner`, not its mutex, which no thread
 * holds between commands: any thread can end it, and a ring that meets
 * another's drops every lock it holds and waits for it to go.  Two rings
 * that enter two objects crosswise wait for each other, as two threads of
 * the app would; the wait ends when the ring stops or its context fails
 * (npt_lockset.abandoned), which refuses the command.
 */

#ifndef NPT_SERIAL_H
#define NPT_SERIAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "c11/threads.h"

struct npt_context;
struct npt_lockset;

struct npt_object_lock {
   mtx_t mutex;
   _Atomic uint32_t refs;
   /* The set that entered the object, under `mutex`; `left` when it goes. */
   const struct npt_lockset *owner;
   cnd_t left;
   /* A command list's allocator, with a ref; read and written under
    * `mutex`. */
   struct npt_object_lock *allocator;
   /* A command list takes record calls: from its creation or a Reset that
    * succeeds until its Close.  Under `mutex`. */
   bool recording;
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
   /* `object` is what Enter named; the caller keeps it and its lock. */
   struct npt_entered {
      struct npt_object_lock *lock;
      void *object;
      uint32_t depth;
   } entered[NPT_LOCKSET_MAX_ENTERED];
   uint32_t entered_count;
   /* Asked while waiting for an object another set entered, with how long
    * it has been: true gives up.  NULL waits on. */
   bool (*abandoned)(struct npt_context *ctx, uint64_t waited_ns);
   struct npt_context *ctx;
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
 * grow, or gave up on another set's Enter and now holds nothing: the
 * command must not run. */
bool
npt_lockset_add(struct npt_lockset *set, struct npt_object_lock *lock);

/* Takes a command list's lock and the lock of the allocator it records
 * into, as that stands once both are held. */
bool
npt_lockset_add_list(struct npt_lockset *set, struct npt_object_lock *list);

/* Takes `lock` for a caller outside the set, unless it is held or entered. */
bool
npt_object_lock_try(struct npt_object_lock *lock);

/* This set's entry for `object`, or NULL. */
struct npt_entered *
npt_lockset_entered(struct npt_lockset *set, const void *object);

/* Keeps `object`, whose lock is held for this command, until
 * npt_lockset_leave.  False when the set has no room for it. */
bool
npt_lockset_enter(struct npt_lockset *set, struct npt_object_lock *lock,
                  void *object);

/* Ends an entry, whatever its depth. */
void
npt_lockset_leave(struct npt_lockset *set, struct npt_entered *entered);

/* Drops every lock held for the command.  A command holds none while the
 * commands of an EXECUTE_COMMAND_STREAM it carries are dispatched. */
void
npt_lockset_release(struct npt_lockset *set);

void
npt_lockset_fini(struct npt_lockset *set);

#endif /* NPT_SERIAL_H */
