/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Per-renderer-context Neptune state.
 */

#ifndef NPT_CONTEXT_H
#define NPT_CONTEXT_H

#include "npt_common.h"
#include "npt_cs.h"
#include "npt_event.h"
#include "npt_feedback.h"
#include "npt_renderer.h"
#include "neptune-protocol/npt_protocol_host_dispatch_types.h"
#include "neptune-protocol/npt_protocol_transport.h"
#include "virgl_resource.h"

/* Workers per context for npt_context_create_async.  A pipeline compile
 * is CPU-bound in the backend, and an app that creates pipelines from
 * several threads expects them to compile side by side. */
#define NPT_ASYNC_CREATE_THREADS 4

struct npt_queue;

/* Server-created resource (a shared texture's dmabuf export) that the
 * guest later claims via create_blob. */
struct npt_pending_blob {
   uint64_t blob_id;
   enum virgl_resource_fd_type fd_type;
   int fd;
   uint64_t size;
   /* enum virgl_formats the exporting context created the texture with,
    * or 0 if unknown.  See virgl_resource::export_format. */
   uint32_t virgl_format;
};

/* Sync Map/Unmap bookkeeping.  Keyed by (resource_id, subresource):
 * the map pool packs many resources' slots into ONE shm blob, so state
 * cannot live on the blob — two overlapping sync maps of pool
 * neighbours would clobber each other's mapped_data and mismatch their
 * unmaps.  Kept in a per-context table (all map/unmap for a context
 * run on its ring thread; no locking needed). */
struct npt_sync_map_entry {
   uint64_t resource_id;
   uint32_t subresource;
   uint32_t access_flags;  /* NPT_MAP_ACCESS_* — decides copy direction */
   void    *resource;      /* a ref held until the entry goes */
   void    *mapped_data;   /* host pointer returned by D3D11/12 Map */
   uint32_t mapped_size;   /* within the backend's mapping */
   bool     persistent;    /* D3D12 persistent map: no Unmap expected */
   /* The Map landed on a guest shmem bound to the buffer: the guest
    * wrote it in place, so UNMAP copies nothing. */
   bool     external;
   bool     d3d11;         /* mapped through an ID3D11DeviceContext */
   bool     renamed_by_map; /* a dynamic buffer: each discard moves it */
};

struct npt_resource {
   uint32_t res_id;

   enum virgl_resource_fd_type fd_type;
   bool iov_owned; /* data borrowed from IOV: don't munmap */

   /* A struct, not a union: an imported shm resource keeps BOTH its
    * mapping (ring/feedback/transfer windows read data) and its fd
    * (on hosts where shared textures ride shm, SHARED_OPEN_RES hands
    * the fd back to the D3D library).  fd is -1 when absent (e.g.
    * iov-backed guest storage). */
   struct {
      int fd;          /* dma_buf / opaque / shm export */
      uint8_t *data;   /* shm mapping */
   } u;

   size_t size;

   /* fd is a GPU dmabuf rather than a memfd; u.data maps it. */
   bool dmabuf_backed;

   /* Made here by virgl_shm_create. */
   bool created;

   /* Made here for a blob no other context shares, and its fd given to
    * no D3D library: its memory may go, zeroed, to a later blob. */
   bool recyclable;

   /* Users of u.data or u.fd that outlive a resource_mutex section:
    * live ID3D12Heap imports aliasing it, an import in progress, a
    * reply stream, commands reading or writing it, and rings that have
    * yet to decode what the guest published before its destroy.
    * DESTROY_RESOURCE is a virtio control command, not ordered against
    * ring commands, so it can arrive while any of these runs.  While
    * nonzero the mapping must NOT be munmapped: destroy marks the entry
    * `zombie` instead and the last unpin completes the free.  Both fields
    * are guarded by resource_mutex. */
   uint32_t pin_count;
   bool zombie;
};

/* A guest driver that maps each new staging texture through a new pool
 * blob, as the Windows 3D driver does, otherwise gets fresh memory each
 * time, which faults in page by page on both sides. */
#define NPT_SHM_CACHE_SLOTS 2
#define NPT_SHM_CACHE_MIN_SIZE (1u << 20)

struct npt_shm_cache_entry {
   int fd;
   uint8_t *data;
   size_t size;
};

struct npt_context {
   uint32_t ctx_id;

   /* Caller-supplied tag for log lines (typically the guest process
    * name).  May be NULL. */
   char *debug_name;

   /* True when this context runs on a virgl_render_server worker
    * thread; false in the default worker-process mode. */
   bool on_worker_thread;

   npt_renderer_retire_fence_callback_type retire_fence;

   mtx_t ring_mutex;
   struct list_head rings;
   /* Broadcast under ring_mutex whenever a ring joins or leaves `rings`,
    * so a decoder that needs a ring the guest has named but the context
    * path has not registered yet can wait for it. */
   cnd_t ring_cond;
   /* Ids of rings removed by DESTROY_RING, under ring_mutex: a named ring
    * that is neither listed nor here is one the guest created and the
    * context path is still about to register. */
   uint64_t *destroyed_ring_ids;
   uint32_t destroyed_ring_count;
   uint32_t destroyed_ring_cap;
   /* Set once a second ring registers: the guest runs a multi-ring model. */
   atomic_bool multi_ring;

   /* Watchdog-reporter thread, lazily started by CREATE_RING.  OR-sets
    * NPT_RING_STATUS_ALIVE_BIT on every monitored ring at a period
    * equal to the smallest monitor_report_period_us requested across
    * all rings. */
   struct {
      mtx_t mutex;
      cnd_t cond;
      thrd_t thread;
      atomic_bool started;
      atomic_uint report_period_us;
   } ring_monitor;

   /* Single-waiter park lot: block until ring->id reaches a target
    * seqno.  Ring thread signals on progress and on fatal teardown.
    *
    * .id is atomic so the per-command on_ring_seqno_update can fast-
    * path via lockless load when no waiter is installed (the steady-
    * state case).  Writes to .id always happen under the mutex; the
    * atomic just lets the producer poll without contending for it. */
   struct {
      mtx_t mutex;
      cnd_t cond;
      _Atomic uint64_t id;
      uint32_t seqno;
   } wait_ring;

   mtx_t resource_mutex;
   struct hash_table *resource_table;
   /* of npt_renderer_set_resource_ops, NULL where nothing is behind */
   const atomic_uint *resource_ops_sent;
   const atomic_uint *resource_ops_handled;

   /* Zeroed memory of destroyed recyclable blobs, for the next blob of
    * the same size; guarded by resource_mutex. */
   struct npt_shm_cache_entry shm_cache[NPT_SHM_CACHE_SLOTS];
   uint32_t shm_cache_count;

   /* Active sync maps, keyed (resource_id, subresource); see
    * npt_sync_map_entry.  Every ring maps, so `mutex` guards them. */
   struct {
      mtx_t mutex;
      struct npt_sync_map_entry *entries;
      uint32_t count;
      uint32_t cap;
   } sync_maps;

   /* Object handle table.  Maps the guest-minted object_id to the host
    * COM pointer and npt_object_type, so handle lookup can reject ids
    * the guest never obtained from Create* / QI.  identity_table maps
    * a host object (its IUnknown) to every id registered for it, so a
    * canonical getter answers an id the guest already holds.  Both
    * drained by COM_RELEASE and context_destroy. */
   mtx_t object_mutex;
   struct hash_table *object_table;
   struct hash_table *identity_table;
   /* Ring threads blocked in a lookup on an id another ring has yet to
    * register; registration broadcasts when nonzero.  Both under
    * object_mutex. */
   cnd_t object_cond;
   uint32_t object_waiters;
   /* Creates that run off the ring thread (npt_context_create_async):
    * the jobs no thread has picked up yet, oldest first, and the
    * workers that run them, started on first use.  All under
    * object_mutex. */
   struct {
      struct list_head queue;
      cnd_t cond;
      thrd_t threads[NPT_ASYNC_CREATE_THREADS];
      uint32_t thread_count;
      bool stop;
   } async_create;

   /* COM_RELEASEs decoded while another ring still had published-but-
    * undecoded bytes; each waits, through a watch on every such ring,
    * for those rings to pass the decode positions snapshotted at decode
    * time, and runs on the ring thread that settles its last watch. */
   mtx_t deferred_mutex;
   struct list_head deferred_releases;
   /* One generation per decoder lookup-cache slot (npt_cs.h), bumped
    * (release) when an id hashing to that slot leaves the table or
    * changes type; a cache entry is valid only while its slot's
    * generation still equals the one it was filled under (acquire).
    * Per slot so that one id leaving the table invalidates one entry
    * per decoder, not every decoder's whole cache.  Registration of a
    * NEW id never bumps: a cache can only hold ids that were present,
    * and a fresh id is a miss until first looked up. */
   _Atomic uint64_t object_gen[NPT_CS_LOOKUP_CACHE_SIZE];

   mtx_t pending_blob_mutex;
   struct hash_table *pending_blob_table;  /* blob_id -> npt_pending_blob */

   /* Shmem-imported D3D12 heaps: heap guest id -> backing SHM
    * npt_resource, consulted on COM_RELEASE to drop that resource's
    * import pin. */
   mtx_t heap_import_mutex;
   struct hash_table *heap_import_table;

   /* Indexed by guest-supplied ring_idx; entry 0 is unused (ring_idx
    * 0 means "retire on CPU timeline").  Lazily populated when the
    * first fence on a given ring_idx arrives.
    *
    * Partition:
    *   0                          : CPU timeline
    *   [1, NPT_EVENT_RING_BASE)   : reserved
    *   [NPT_EVENT_RING_BASE, end) : Win32 event proxies */
   mtx_t sync_queues_mutex;
   struct npt_queue *sync_queues[NPT_MAX_TIMELINES];

   /* Per-ring gate events for D3D12 monitored-fence gates, kept alive
    * until context teardown so the host D3D library's asynchronous
    * completion fires always land on a live object of the right ring.
    * Guarded by event_mutex. */
   struct npt_event_fd gate_ring[64];

   /* Win32 event HANDLE emulation: each proxy owns an eventfd handed
    * to the host D3D library as the HANDLE.  event_pending_arms
    * carries (ring_idx, dup_fd) triples; the next matching
    * submit_fence pops one and feeds dup_fd to the sync-queue worker. */
   mtx_t                 event_mutex;
   struct hash_table    *event_proxies;
   struct list_head      event_pending_arms;
   /* Fences that arrived before their ARM_EVENT_FENCE was decoded: the
    * Windows KMD delivers the fence on the virtio control queue while
    * the ARM sits in the npt event ring, so either can win.  Parked here
    * under event_mutex and paired when the ARM lands -- retiring on the
    * miss would complete the guest's wait before the GPU work ran, and
    * leave the arm to mispair with the ring's next fence. */
   struct list_head      event_pending_fences;

   /* Per-object shmem slots (queries, fences, ...) the dispatch
    * thread writes when host state advances, so the guest reads
    * results locally instead of round-tripping.  See npt_feedback. */
   struct npt_feedback_state feedback;

   /* A released object or object lock is freed once every command that
    * began before the release has ended, as those may have looked it up.
    * A command records the epoch it began in (npt_cs_decoder.epoch). */
   struct {
      mtx_t mutex;
      struct list_head pending;
      struct list_head dispatchers;
      _Atomic uint64_t epoch;
      _Atomic uint32_t count;
      /* The backlog was reported. */
      bool warned;
   } reclaim;

   /* Locks made for objects not registered yet, keyed by IUnknown: a
    * command list's, bound by the Create that made it, or a D3D11
    * context's taken before the guest names it.  The identity the object
    * registers as takes its lock from here.  Under object_mutex. */
   struct hash_table *early_locks;

   /* Any ring sets it, for all of them. */
   atomic_bool cs_fatal_error;
   struct npt_cs_encoder encoder;
   struct npt_cs_decoder decoder;

   /* dispatch.data = ctx; override functions recover the outer
    * struct via npt_context_from_dispatch. */
   struct npt_dispatch_context dispatch;

   struct list_head head;
};

struct npt_context *
npt_context_create(uint32_t ctx_id,
                   npt_renderer_retire_fence_callback_type retire_fence,
                   size_t debug_len,
                   const char *debug_name);

void
npt_context_destroy(struct npt_context *ctx);

bool
npt_context_submit_cmd(struct npt_context *ctx, const void *buffer, size_t size);

/* A decoder that dispatches commands, which a release waits for. */
void
npt_context_add_dispatcher(struct npt_context *ctx,
                           struct npt_cs_decoder *dec);

void
npt_context_remove_dispatcher(struct npt_context *ctx,
                              struct npt_cs_decoder *dec);

/* Ends every Enter a decoder is inside, when it decodes nothing more. */
void
npt_context_leave_all(struct npt_context *ctx, struct npt_cs_decoder *dec);

typedef void (*npt_reclaim_fn)(struct npt_context *ctx, void *arg,
                               uint64_t arg2);

/* Runs fn(ctx, arg, arg2) once every command that began before this call
 * has ended, here or at the end of the last one.  `now` leaves out the
 * command on this thread, for a release that command does not use;
 * without it fn never runs here, for a caller holding a context mutex or
 * a lock fn frees. */
void
npt_context_defer(struct npt_context *ctx, npt_reclaim_fn fn, void *arg,
                  uint64_t arg2, bool now);

/* The lock of the object behind interface pointer `obj`, made when it has
 * none.  `early` makes one for an object not registered yet.  Valid until
 * the command being dispatched ends. */
struct npt_object_lock *
npt_context_object_lock(struct npt_context *ctx, void *obj, bool early);

/* The object locks the command being dispatched on this thread holds,
 * or NULL outside a command. */
struct npt_lockset *
npt_context_lockset(void);

/* Holds the lock of the object behind `obj` until the command being
 * dispatched on this thread ends.  False when there is no lock to take:
 * the caller must not call the object. */
bool
npt_context_hold_object(struct npt_context *ctx, void *obj);

/* ID3D11Multithread::Enter on the device context `obj`: no other ring
 * calls it until this ring's matching Leave or its end, whatever ids come
 * and go.  False when the ring has no room for it or gave up waiting. */
bool
npt_context_enter_object(struct npt_context *ctx, void *obj);

/* Ends one npt_context_enter_object of `obj` by this ring; false when
 * there is none. */
bool
npt_context_leave_object(struct npt_context *ctx, void *obj);

/* Whether a command that has waited `waited_ns` for another ring must give
 * up: its ring is stopping, its context failed, or no ring is there to be
 * stopped and it has been long enough. */
bool
npt_context_wait_abandoned(struct npt_context *ctx, uint64_t waited_ns);

/* Around a wait without an end of its own, in a command that holds no lock
 * and has its own refs to what it uses: releases stop waiting for the
 * command.  `quiet` is what the first returned. */
bool
npt_context_begin_quiet(void);

void
npt_context_end_quiet(struct npt_context *ctx, bool quiet);

/* Locks the object behind `obj` unless another thread holds it, for a
 * caller between commands or inside one.  False when it is busy; else
 * *lock is for npt_context_unlock_object, NULL when there is nothing to
 * undo. */
bool
npt_context_try_lock_object(struct npt_context *ctx, void *obj,
                            struct npt_object_lock **lock);

void
npt_context_unlock_object(struct npt_context *ctx,
                          struct npt_object_lock *lock);

/* Drops a ref on `lock`, freeing it once no command can be using it. */
void
npt_context_unref_lock(struct npt_context *ctx, struct npt_object_lock *lock);

/* Peek one command header, route to transport dispatch (group 0) or
 * the generated protocol dispatcher otherwise.  Shared by context and
 * ring submit_cmd loops.  Returns false on group-0 with no handler
 * (decoder left fatal); otherwise true (caller checks get_fatal). */
bool
npt_context_dispatch_one_command(struct npt_context *ctx,
                                 struct npt_dispatch_context *dispatch,
                                 struct npt_cs_decoder *dec,
                                 struct npt_cs_encoder *enc);

/* ring_idx 0 retires immediately on the CPU timeline; event rings
 * (>= NPT_EVENT_RING_BASE) wait on the pending ARM_EVENT_FENCE's
 * proxy eventfd via a per-ring npt_queue worker. */
bool
npt_context_submit_fence(struct npt_context *ctx,
                         uint32_t ring_idx,
                         uint64_t fence_id);

/* Route a paired (arm wait fd, fence) to the ring's sync queue, taking
 * ownership of the fd. */
struct npt_event_paired;
bool
npt_context_pair_event_fence(struct npt_context *ctx,
                             uint32_t ring_idx, uint64_t fence_id,
                             const struct npt_event_paired *paired);

bool
npt_context_create_resource(struct npt_context *ctx,
                            uint32_t res_id,
                            uint64_t blob_id,
                            uint64_t blob_size,
                            uint32_t blob_flags,
                            struct virgl_context_blob *out_blob);

bool
npt_context_import_resource(struct npt_context *ctx,
                            uint32_t res_id,
                            enum virgl_resource_fd_type fd_type,
                            int fd,
                            uint64_t size);

void
npt_context_destroy_resource(struct npt_context *ctx, uint32_t res_id);

/* Free a resource already detached from resource_table, completing a
 * munmap that was deferred while it was pinned. */
void
npt_context_free_detached_resource(struct npt_resource *res);

/* Look up a resource and pin it inside one resource_mutex section, so a
 * concurrent destroy cannot free it between the lookup and the pin.  NULL
 * if absent.  Balanced by npt_context_unpin_resource. */
struct npt_resource *
npt_context_pin_resource(struct npt_context *ctx, uint32_t res_id);

/* Once the destroys and imports sent before this are handled: another
 * context's resource can take a freed id while this one still has the old
 * one's destroy to come.  Waits at most timeout_ms for the resource. */
struct npt_resource *
npt_context_wait_resource(struct npt_context *ctx, uint32_t res_id,
                          int timeout_ms);

/* Mapped SHM, NULL if it is anything else.  On a ring thread the id names
 * what it named when the guest published the command: a resource destroyed
 * since then, if there is one. */
struct npt_resource *
npt_context_pin_shm_resource(struct npt_context *ctx, uint32_t res_id);

/* Drop one pin, completing the free of a resource destroyed while
 * pinned. */
void
npt_context_unpin_resource(struct npt_context *ctx, struct npt_resource *res);

/* For the context thread only: it alone destroys resources.  Any other
 * thread pins. */
static inline struct npt_resource *
npt_context_get_resource(struct npt_context *ctx, uint32_t res_id)
{
   mtx_lock(&ctx->resource_mutex);
   const struct hash_entry *entry =
      _mesa_hash_table_search(ctx->resource_table, &res_id);
   mtx_unlock(&ctx->resource_mutex);

   return likely(entry) ? entry->data : NULL;
}

/* Takes ownership of the fd. */
bool
npt_context_register_pending_blob(struct npt_context *ctx,
                                  uint64_t blob_id,
                                  enum virgl_resource_fd_type fd_type,
                                  int fd,
                                  uint64_t size,
                                  uint32_t virgl_format);

struct npt_cmd_com_release_wait;

/* COM_RELEASE.  Runs the release now when every ring named in `wait`
 * has already decoded past its position; otherwise defers it until they
 * have, so a use of the object still in flight on another ring is
 * decoded before the host object goes.  The positions come from the
 * guest (see struct npt_cmd_com_release). */
void
npt_context_release_object_ordered(struct npt_context *ctx,
                                   uint64_t guest_id,
                                   const struct npt_cmd_com_release_wait *wait,
                                   uint32_t count);

/* One of a deferred release's watches was settled; runs the release
 * once the last one is. */
struct npt_deferred_release;
void
npt_context_deferred_release_settle(struct npt_context *ctx,
                                    struct npt_deferred_release *d);

/* Wake any wait_ring waiter on \p ring_id whose target seqno is
 * reached.  Called after each dispatched command. */
void
npt_context_on_ring_seqno_update(struct npt_context *ctx,
                                 uint64_t ring_id,
                                 uint32_t ring_seqno);

/* Tell every ring thread of this context that a feedback poll is owed,
 * so an entry armed off the ring thread can never be left unpolled.
 * Must NOT be called holding the feedback state lock (it takes
 * ring->mutex, which the poll path nests the other way round). */
void
npt_context_notify_rings_feedback(struct npt_context *ctx);

/* Mark the context fatal and wake any wait_ring waiter. */
void
npt_context_on_ring_fatal(struct npt_context *ctx);

/* Idempotent.  Tightens the reporting rate when called with a shorter
 * period than the current one.  Returns false if the thread can't start. */
bool
npt_context_ring_monitor_init(struct npt_context *ctx,
                              uint32_t report_period_us);

/* Block until ring->id advances past ring_seqno or the context goes
 * fatal.  Returns false on cnd_wait failure; true on normal progress
 * AND on fatal-observed exit. */
struct npt_ring;
bool
npt_context_wait_ring_seqno(struct npt_context *ctx,
                            struct npt_ring *ring,
                            uint32_t ring_seqno);

/* Idle-path probe.  True (and writes *out_seqno) when the context is
 * currently waiting on ring_id; used by the ring thread to detect a
 * driver-supplied seqno the ring can never reach. */
bool
npt_context_get_wait_ring_seqno(struct npt_context *ctx,
                                uint64_t ring_id,
                                uint32_t *out_seqno);

static inline struct npt_context *
npt_context_from_dispatch(struct npt_dispatch_context *dispatch)
{
   return dispatch->data;
}

/* Object handle table.  Without it a compromised guest could pass an
 * arbitrary uint64_t and have the host deref it as a COM pointer. */

/* Register a new object under the id the guest minted for it (a
 * Create's output).  Safe with obj == NULL or type == 0.  Re-register
 * with the same type is a no-op; type upgrade (parent -> child) is
 * allowed; unrelated types log and keep the existing entry. */
void
npt_context_register_object(struct npt_context *ctx,
                            uint64_t id,
                            void *obj,
                            npt_object_type type);

struct npt_wire_object_ref;

/* Register the object a canonical method returned (a getter or
 * QueryInterface whose result may be an object this context already
 * knows).  When the object is already registered under an id whose type
 * is in `type`'s interface family, or derives from `type`, that id is
 * answered -- the most derived such id, the primary on a tie -- and
 * counted as one more registration of it, the guest-minted `id`
 * staying unused; otherwise `obj` is registered under `id` as another
 * view of the object.  `ref` receives the id the slot is registered
 * under, the object's primary id and that id's type; zero for a NULL
 * obj.  The host-library ref `obj` carries is kept either way, and one
 * COM_RELEASE of the answered id drops it. */
void
npt_context_register_canonical_object(struct npt_context *ctx,
                                      uint64_t id,
                                      void *obj,
                                      npt_object_type type,
                                      struct npt_wire_object_ref *ref);

/* A Create whose host call failed leaves its guest-minted id with no
 * object.  Record that, so a ring waiting for the id to appear is
 * answered (with a miss) instead of waiting out its timeout; the
 * guest's eventual COM_RELEASE of the id drops the record. */
void
npt_context_register_failed_object(struct npt_context *ctx, uint64_t id);

void
npt_context_unregister_object(struct npt_context *ctx, uint64_t id);

/* A Create the ring thread hands to a worker.  The job owns copies of
 * everything its arguments point at; `run` makes the object (NULL on
 * failure) and `destroy` frees the job, run or not. */
struct npt_async_create {
   struct list_head head;
   uint64_t guest_id;
   npt_object_type type;
   /* Picked up by a worker or a waiting lookup.  Under object_mutex. */
   bool started;
   void *(*run)(struct npt_async_create *job);
   void (*destroy)(struct npt_async_create *job);
};

/* Register job->guest_id as pending and queue the job.  Until it has
 * run, a lookup of the id waits for it -- or runs it on the spot when no
 * worker has started it -- so later commands see the object exactly as
 * if the Create had run inline.  False (job untouched) when the id is
 * already registered or no worker can start; the caller then creates
 * inline. */
bool
npt_context_create_async(struct npt_context *ctx,
                         struct npt_async_create *job);

/* Whether the registered object is compatible with `want`, with none of
 * npt_context_lookup_object's miss diagnostics: an id of another type is
 * an expected answer here, not a violation. */
bool
npt_context_object_is(struct npt_context *ctx, uint64_t id,
                      npt_object_type want);

/* Returns the pointer when the registered type is compatible with
 * `expected` (exact match, or either is an ancestor of the other;
 * IUNKNOWN matches anything).  On miss / type-mismatch logs the
 * violation and returns NULL; non-permissive lookups also mark the
 * decoder fatal so the ring tears down.  (The generated dispatch goes
 * through npt_cs_handle_lookup instead, which records a decoder-private
 * miss it may absorb.)  IUNKNOWN-expected lookups are permissive: a
 * missing id returns NULL silently to accommodate the
 * COM_RELEASE-vs-Create race. */
void *
npt_context_lookup_object(struct npt_context *ctx,
                          struct npt_cs_decoder *dec,
                          uint64_t id,
                          npt_object_type expected);

/* The same without a decoder, and with the device the object belongs to:
 * that device's IUnknown, only to compare, or NULL for none. */
void *
npt_context_lookup_object_device(struct npt_context *ctx, uint64_t id,
                                 npt_object_type expected, void **device);

/* COM_RELEASE coordination: drop one registration of the id and the
 * host-library ref it holds via IUnknown::Release; on the last one also
 * drop the feedback entry (if any) and unmap the object_table entry
 * first.  Stray RELEASE on an unregistered id is silent. */
void
npt_context_release_object(struct npt_context *ctx, uint64_t guest_id);

/* COM_QUERY_INTERFACE: resolve src_guest_id, call QI for riid, and on
 * success register the returned interface canonically (see
 * npt_context_register_canonical_object), new_guest_id being the id it
 * takes when the object is new to this context; `ref` names the id it
 * is registered under.  Returns the host HRESULT (or NPT_E_NOINTERFACE
 * if src_guest_id is not registered). */
HRESULT
npt_context_query_interface(struct npt_context *ctx,
                            uint64_t src_guest_id,
                            const GUID *riid,
                            uint64_t new_guest_id,
                            struct npt_wire_object_ref *ref);

#endif /* NPT_CONTEXT_H */
