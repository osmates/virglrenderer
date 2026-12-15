/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#include "npt_serial.h"

#include <stdlib.h>

#include "npt_common.h"

struct npt_object_lock *
npt_object_lock_create(void)
{
   struct npt_object_lock *lock = calloc(1, sizeof(*lock));
   if (!lock)
      return NULL;
   if (mtx_init(&lock->mutex, mtx_plain) != thrd_success) {
      free(lock);
      return NULL;
   }
   atomic_init(&lock->refs, 1);
   return lock;
}

void
npt_object_lock_ref(struct npt_object_lock *lock)
{
   atomic_fetch_add_explicit(&lock->refs, 1, memory_order_relaxed);
}

bool
npt_object_lock_unref(struct npt_object_lock *lock)
{
   return atomic_fetch_sub_explicit(&lock->refs, 1, memory_order_acq_rel) == 1;
}

void
npt_object_lock_destroy(struct npt_object_lock *lock)
{
   mtx_destroy(&lock->mutex);
   free(lock);
}

struct npt_object_lock *
npt_object_lock_bind(struct npt_object_lock *list,
                     struct npt_object_lock *allocator)
{
   if (allocator)
      npt_object_lock_ref(allocator);
   struct npt_object_lock *old = list->allocator;
   list->allocator = allocator;
   return old;
}

bool
npt_lockset_holds(const struct npt_lockset *set,
                  const struct npt_object_lock *lock)
{
   for (uint32_t i = 0; i < set->count; i++) {
      if (set->held[i] == lock)
         return true;
   }
   return false;
}

static int
npt_lock_order(const void *a, const void *b)
{
   const uintptr_t x = (uintptr_t)*(struct npt_object_lock *const *)a;
   const uintptr_t y = (uintptr_t)*(struct npt_object_lock *const *)b;
   return x < y ? -1 : x > y;
}

void
npt_lockset_add(struct npt_lockset *set, struct npt_object_lock *lock)
{
   if (!lock || npt_lockset_holds(set, lock))
      return;
   if (set->count == set->cap) {
      const uint32_t cap = set->cap ? set->cap * 2 : 8;
      struct npt_object_lock **held =
         realloc(set->held, cap * sizeof(*held));
      if (!held) {
         npt_log("object lock: out of memory, a command runs unserialised");
         return;
      }
      set->held = held;
      set->cap = cap;
   }
   if (mtx_trylock(&lock->mutex) == thrd_success) {
      set->held[set->count++] = lock;
      return;
   }
   /* Contended: waiting with others held could close a cycle, so drop
    * them and take the whole set in address order. */
   for (uint32_t i = 0; i < set->count; i++)
      mtx_unlock(&set->held[i]->mutex);
   set->held[set->count++] = lock;
   qsort(set->held, set->count, sizeof(set->held[0]), npt_lock_order);
   for (uint32_t i = 0; i < set->count; i++)
      mtx_lock(&set->held[i]->mutex);
}

void
npt_lockset_add_list(struct npt_lockset *set, struct npt_object_lock *list)
{
   npt_lockset_add(set, list);
   if (!npt_lockset_holds(set, list))
      return;
   /* Taking the allocator may have dropped the list for a moment, and a
    * Reset on another ring may have moved it meanwhile. */
   for (;;) {
      struct npt_object_lock *allocator = list->allocator;
      if (!allocator || npt_lockset_holds(set, allocator))
         return;
      npt_lockset_add(set, allocator);
      if (!npt_lockset_holds(set, allocator))
         return;
   }
}

void
npt_lockset_release(struct npt_lockset *set)
{
   while (set->count)
      mtx_unlock(&set->held[--set->count]->mutex);
}

void
npt_lockset_fini(struct npt_lockset *set)
{
   npt_lockset_release(set);
   free(set->held);
   set->held = NULL;
   set->cap = 0;
}
