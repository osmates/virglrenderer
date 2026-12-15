/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#include "npt_serial.h"

#include <stdlib.h>
#include <string.h>

#include "npt_common.h"
#include "npt_profile.h"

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
   if (cnd_init(&lock->left) != thrd_success) {
      mtx_destroy(&lock->mutex);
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
   cnd_destroy(&lock->left);
   mtx_destroy(&lock->mutex);
   free(lock);
}

bool
npt_object_lock_try(struct npt_object_lock *lock)
{
   if (mtx_trylock(&lock->mutex) != thrd_success)
      return false;
   if (!lock->owner)
      return true;
   mtx_unlock(&lock->mutex);
   return false;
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

static bool
npt_lockset_in(struct npt_object_lock *const *locks, uint32_t count,
               const struct npt_object_lock *lock)
{
   for (uint32_t i = 0; i < count; i++) {
      if (locks[i] == lock)
         return true;
   }
   return false;
}

struct npt_entered *
npt_lockset_entered(struct npt_lockset *set, const void *object)
{
   for (uint32_t i = 0; i < set->entered_count; i++) {
      if (set->entered[i].object == object)
         return &set->entered[i];
   }
   return NULL;
}

bool
npt_lockset_holds(const struct npt_lockset *set,
                  const struct npt_object_lock *lock)
{
   for (uint32_t i = 0; i < set->entered_count; i++) {
      if (set->entered[i].lock == lock)
         return true;
   }
   return npt_lockset_in(set->held, set->count, lock);
}

static bool
npt_lockset_grow(struct npt_object_lock ***locks, uint32_t count,
                 uint32_t *cap)
{
   if (count < *cap)
      return true;
   const uint32_t grown = *cap ? *cap * 2 : 8;
   struct npt_object_lock **more = realloc(*locks, grown * sizeof(*more));
   if (!more)
      return false;
   *locks = more;
   *cap = grown;
   return true;
}

static int
npt_lock_order(const void *a, const void *b)
{
   const uintptr_t x = (uintptr_t)*(struct npt_object_lock *const *)a;
   const uintptr_t y = (uintptr_t)*(struct npt_object_lock *const *)b;
   return x < y ? -1 : x > y;
}

/* Waits, holding `lock`'s mutex and nothing else, until no set has entered
 * the object. */
static bool
npt_lockset_wait_left(const struct npt_lockset *set,
                      struct npt_object_lock *lock)
{
   const uint64_t slice_ns = 10ull * 1000 * 1000;
   const uint64_t since = npt_profile_now_ns();
   while (lock->owner) {
      if (set->abandoned &&
          set->abandoned(set->ctx, npt_profile_now_ns() - since))
         return false;
      npt_cnd_wait_rel_ns(&lock->left, &lock->mutex, slice_ns);
   }
   return true;
}

/* Takes `lock`, which the set does not hold; *retook when every held lock
 * was dropped and taken again on the way. */
static bool
npt_lockset_take(struct npt_lockset *set, struct npt_object_lock *lock,
                 bool *retook)
{
   *retook = false;
   if (!npt_lockset_grow(&set->held, set->count, &set->cap))
      return false;
   if (npt_object_lock_try(lock)) {
      set->held[set->count++] = lock;
      return true;
   }
   /* Contended: waiting with others held could close a cycle, so drop
    * them and take the whole set in address order. */
   for (uint32_t i = 0; i < set->count; i++)
      mtx_unlock(&set->held[i]->mutex);
   set->held[set->count++] = lock;
   qsort(set->held, set->count, sizeof(set->held[0]), npt_lock_order);
   *retook = true;
   for (uint32_t i = 0; i < set->count;) {
      struct npt_object_lock *next = set->held[i];
      mtx_lock(&next->mutex);
      if (!next->owner || next->owner == set) {
         i++;
         continue;
      }
      while (i)
         mtx_unlock(&set->held[--i]->mutex);
      const bool left = npt_lockset_wait_left(set, next);
      mtx_unlock(&next->mutex);
      if (!left) {
         set->count = 0;
         set->list_count = 0;
         return false;
      }
   }
   return true;
}

/* Holds the allocator of every list the set holds from `from` on.  A
 * retake drops every list for a while, in which another ring may move one
 * to another allocator, so each retake reads every binding again. */
static bool
npt_lockset_settle(struct npt_lockset *set, uint32_t from)
{
   for (;;) {
      bool retook = false;
      for (uint32_t i = from; i < set->list_count && !retook; i++) {
         struct npt_object_lock *allocator = set->lists[i]->allocator;
         if (!allocator || npt_lockset_holds(set, allocator))
            continue;
         if (!npt_lockset_take(set, allocator, &retook))
            return false;
      }
      if (!retook)
         return true;
      from = 0;
   }
}

bool
npt_lockset_add(struct npt_lockset *set, struct npt_object_lock *lock)
{
   if (!lock)
      return false;
   if (npt_lockset_holds(set, lock))
      return true;
   bool retook;
   if (!npt_lockset_take(set, lock, &retook))
      return false;
   return !retook || npt_lockset_settle(set, 0);
}

bool
npt_lockset_add_list(struct npt_lockset *set, struct npt_object_lock *list)
{
   if (!list)
      return false;
   if (npt_lockset_in(set->lists, set->list_count, list))
      return true;
   if (!npt_lockset_grow(&set->lists, set->list_count, &set->list_cap) ||
       !npt_lockset_add(set, list))
      return false;
   set->lists[set->list_count++] = list;
   return npt_lockset_settle(set, set->list_count - 1);
}

bool
npt_lockset_enter(struct npt_lockset *set, struct npt_object_lock *lock,
                  void *object)
{
   if (set->entered_count == NPT_LOCKSET_MAX_ENTERED ||
       !npt_lockset_in(set->held, set->count, lock))
      return false;
   lock->owner = set;
   set->entered[set->entered_count++] =
      (struct npt_entered){ .lock = lock, .object = object, .depth = 1 };
   return true;
}

void
npt_lockset_leave(struct npt_lockset *set, struct npt_entered *entered)
{
   struct npt_object_lock *lock = entered->lock;
   *entered = set->entered[--set->entered_count];
   const bool held = npt_lockset_in(set->held, set->count, lock);
   if (!held)
      mtx_lock(&lock->mutex);
   lock->owner = NULL;
   cnd_broadcast(&lock->left);
   if (!held)
      mtx_unlock(&lock->mutex);
}

void
npt_lockset_release(struct npt_lockset *set)
{
   while (set->count)
      mtx_unlock(&set->held[--set->count]->mutex);
   set->list_count = 0;
}

void
npt_lockset_fini(struct npt_lockset *set)
{
   npt_lockset_release(set);
   while (set->entered_count)
      npt_lockset_leave(set, &set->entered[0]);
   free(set->held);
   free(set->lists);
   set->held = NULL;
   set->lists = NULL;
   set->cap = 0;
   set->list_cap = 0;
}
