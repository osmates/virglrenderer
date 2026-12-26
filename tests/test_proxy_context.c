/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 *
 * The proxy against a context that sends whatever it likes: sizes, types,
 * descriptors, too much, too little or nothing.  The test plays the render
 * server and each context, and the proxy must answer or cut the context
 * off, keep no descriptor it was not due, and never wait for good.
 */

#include "config.h"

#ifdef __APPLE__
#include <mach/mach.h>
#undef LIST_ENTRY
#endif

#include <arpa/inet.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "proxy/proxy_client.h"
#include "proxy/proxy_context.h"
#include "proxy/proxy_memory.h"
#include "server/render_protocol.h"
#include "util/anon_file.h"
#include "virtgpu_drm.h"

static int tests_run = 0;
static int tests_failed = 0;

#define RUN_TEST(fn)                                     \
   do {                                                  \
      tests_run++;                                       \
      printf("  %-50s ", #fn);                           \
      fflush(stdout);                                    \
      if (fn()) {                                        \
         printf("PASS\n");                               \
      } else {                                           \
         printf("FAIL\n");                               \
         tests_failed++;                                 \
      }                                                  \
   } while (0)

#define EXPECT(cond)                                     \
   do {                                                  \
      if (!(cond)) {                                     \
         fprintf(stderr, "    EXPECT failed: %s:%d: %s\n", \
                 __FILE__, __LINE__, #cond);             \
         return 0;                                       \
      }                                                  \
   } while (0)

#if RENDER_CONTEXT_MEMORY_SOCKET

#define MB (1024ull * 1024)
#define LIMIT (64 * MB)
#define SHORT_TIMEOUT_MS 200

struct peer {
   struct virgl_context *base;
   int fd;
   int shmem_fd;
   int memory_fd;
   int event_fd;
};

static int server_fds[2] = { -1, -1 };
static int made_context_fd = -1;
/* the proxy's end, kept open until the proxy has it */
static _Atomic int sent_context_fd = -1;
/* the process the server names for the next context */
static atomic_int next_pid;
static atomic_bool server_silent;
static atomic_int retired_fences;

static int64_t
now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int
open_fd_count(void)
{
   int count = 0;
   for (int fd = 0; fd < 1024; fd++)
      count += fcntl(fd, F_GETFD) >= 0;
   return count;
}

static bool
read_full(int fd, void *data, size_t size)
{
   char *cur = data;
   while (size) {
      const ssize_t s = read(fd, cur, size);
      if (s <= 0)
         return false;
      cur += s;
      size -= (size_t)s;
   }
   return true;
}

/* A message's first bytes with descriptors. */
static bool
send_with_fds(int socket, const void *data, size_t size, const int *fds, int fd_count)
{
   union {
      struct cmsghdr header;
      char bytes[CMSG_SPACE(sizeof(int) * PROXY_SOCKET_MAX_RECEIVED_FD_COUNT)];
   } control = { 0 };
   struct msghdr msg = {
      .msg_iov = &(struct iovec){ .iov_base = (void *)data, .iov_len = size },
      .msg_iovlen = 1,
   };
   if (fd_count) {
      msg.msg_control = &control;
      msg.msg_controllen = CMSG_SPACE(sizeof(int) * fd_count);
      struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
      cmsg->cmsg_level = SOL_SOCKET;
      cmsg->cmsg_type = SCM_RIGHTS;
      cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fd_count);
      memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * fd_count);
   }
   return sendmsg(socket, &msg, 0) == (ssize_t)size;
}

/* A framed message that claims to be claimed bytes long. */
static bool
send_framed(int socket,
            const void *data,
            size_t size,
            uint32_t claimed,
            const int *fds,
            int fd_count)
{
   const uint32_t header = htonl(claimed);
   return send_with_fds(socket, &header, sizeof(header), fds, fd_count) &&
          (!size || write(socket, data, size) == (ssize_t)size);
}

static void *
server_thread(UNUSED void *arg)
{
   uint32_t length;
   while (read_full(server_fds[1], &length, sizeof(length))) {
      union render_client_op_request req;
      if (!read_full(server_fds[1], &req, ntohl(length)))
         break;
      if (req.header.op != RENDER_CLIENT_OP_CREATE_CONTEXT || server_silent)
         continue;

      int fds[2];
      socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
      const int one = 1;
      setsockopt(fds[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
      made_context_fd = fds[0];
      sent_context_fd = fds[1];
      const struct render_client_op_create_context_reply reply = { .ok = true, .pid = next_pid };
      send_framed(server_fds[1], &reply, sizeof(reply), sizeof(reply), &fds[1], 1);
   }
   return NULL;
}

static int
get_server_fd(UNUSED uint32_t version)
{
   socketpair(AF_UNIX, SOCK_STREAM, 0, server_fds);
   return server_fds[0];
}

static void
fence_retire(UNUSED struct virgl_context *ctx,
             UNUSED uint32_t ring_idx,
             UNUSED uint64_t fence_id)
{
   retired_fences++;
}

static struct proxy_context *
proxy_of(const struct peer *peer)
{
   return (struct proxy_context *)peer->base;
}

static bool
peer_make(struct peer *peer)
{
   static uint32_t next_id = 1;
   peer->base = proxy_context_create(next_id++, VIRTGPU_DRM_CAPSET_NEPTUNE, 4, "test");
   const int sent_fd = atomic_exchange(&sent_context_fd, -1);
   if (sent_fd >= 0)
      close(sent_fd);
   if (!peer->base)
      return false;
   peer->base->fence_retire = fence_retire;
   peer->fd = made_context_fd;
   return true;
}

/* A request of the proxy's with the descriptors due. */
static bool
take_request(const struct peer *peer, void *req, size_t size, int *fds, int fd_count)
{
   uint32_t length;
   int count = 0;
   return proxy_socket_recv(peer->fd, &length, sizeof(length), MSG_WAITALL, fds, fd_count,
                            &count) == sizeof(length) &&
          count == fd_count && ntohl(length) == size && read_full(peer->fd, req, size);
}

static bool
peer_take_init(struct peer *peer)
{
   struct render_context_op_init_request req;
   int fds[3];
   if (!take_request(peer, &req, sizeof(req), fds, 3))
      return false;
   peer->shmem_fd = fds[0];
   peer->memory_fd = fds[1];
   peer->event_fd = fds[2];
   return req.header.op == RENDER_CONTEXT_OP_INIT && req.memory_limit == LIMIT;
}

static bool
peer_start(struct peer *peer)
{
   return peer_make(peer) && peer_take_init(peer);
}

static void
peer_close(struct peer *peer)
{
   close(peer->fd);
   close(peer->shmem_fd);
   close(peer->memory_fd);
   close(peer->event_fd);
}

static void
peer_stop(struct peer *peer)
{
   peer->base->destroy(peer->base);
   peer_close(peer);
}

static bool
ask(const struct peer *peer, uint32_t op, uint64_t size)
{
   const struct render_memory_request req = { .op = op, .size = size };
   return send(peer->memory_fd, &req, sizeof(req), MSG_NOSIGNAL) == sizeof(req);
}

/* The descriptor, -1 for a refusal and -2 for a channel that has ended. */
static int
answer(const struct peer *peer)
{
   struct render_memory_reply reply;
   int fd = -1, fd_count = 0;
   const ssize_t s = proxy_socket_recv(peer->memory_fd, &reply, sizeof(reply),
                                       MSG_WAITALL, &fd, 1, &fd_count);
   if (s != sizeof(reply))
      return -2;
   if (fd_count != (int)reply.ok)
      return -3;
   return fd;
}

/* What the contexts hold in shared memory, with nothing else counted. */
static uint64_t
held(void)
{
   return proxy_renderer_count_memory(NULL, 0);
}

static uint64_t
share(const struct peer *peer)
{
   struct render_memory_reply reply;
   int fd_count = 0;
   if (!ask(peer, RENDER_MEMORY_OP_SHARE, 0) ||
       proxy_socket_recv(peer->memory_fd, &reply, sizeof(reply), MSG_WAITALL, NULL, 0,
                         &fd_count) != sizeof(reply) || !reply.ok)
      return UINT64_MAX;
   return reply.share;
}

static int
allocate(const struct peer *peer, uint64_t size)
{
   return ask(peer, RENDER_MEMORY_OP_ALLOCATE, size) ? answer(peer) : -2;
}

static int
test_memory_is_shared(void)
{
   const uint64_t page = getpagesize();
   struct peer peer;
   EXPECT(peer_start(&peer));

   const int fd = allocate(&peer, 3 * page + 1);
   EXPECT(fd >= 0);
   struct stat st;
   EXPECT(!fstat(fd, &st) && (uint64_t)st.st_size == 4 * page);
   EXPECT(held() == 4 * page);
   int *map = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   EXPECT(map != MAP_FAILED);
   EXPECT(map[0] == 0 && map[4 * page / sizeof(int) - 1] == 0);
   munmap(map, 4 * page);
   EXPECT(ftruncate(fd, 0) && errno == EINVAL);

   close(fd);
   EXPECT(held() == 0);
   peer_stop(&peer);
   return 1;
}

/* Memory counts as long as anybody has it, whatever a context says. */
static int
test_memory_counts_while_anyone_has_it(void)
{
   const int before = open_fd_count();
   struct peer peer;
   EXPECT(peer_start(&peer));
   int fd = allocate(&peer, MB);
   EXPECT(fd >= 0);
   EXPECT(ask(&peer, RENDER_MEMORY_OP_RELEASE, MB));
   usleep(50000);
   EXPECT(held() == MB);

   /* a mapping without a descriptor, of any part */
   for (int i = 0; i < 2; i++) {
      const int page = getpagesize();
      void *map = mmap(NULL, page, i ? PROT_READ : PROT_READ | PROT_WRITE, MAP_SHARED, fd, i * page);
      EXPECT(map != MAP_FAILED);
      close(fd);
      EXPECT(held() == MB);
      munmap(map, getpagesize());
      EXPECT(held() == 0);
      fd = allocate(&peer, MB);
      EXPECT(fd >= 0);
   }

   /* a memory entry, which outlives the mapping it was made of */
   void *map = mmap(NULL, MB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   memory_object_size_t entry_size = MB;
   mach_port_t entry;
   EXPECT(mach_make_memory_entry_64(mach_task_self(), &entry_size, (uintptr_t)map,
                                    VM_PROT_READ | VM_PROT_WRITE, &entry,
                                    MACH_PORT_NULL) == KERN_SUCCESS);
   munmap(map, MB);
   close(fd);
   EXPECT(held() == MB);
   mach_port_deallocate(mach_task_self(), entry);
   EXPECT(held() == 0);

   /* a message nobody took */
   fd = allocate(&peer, MB);
   int pair[2];
   EXPECT(fd >= 0 && !socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
   EXPECT(send_with_fds(pair[0], "", 1, &fd, 1));
   close(fd);
   EXPECT(held() == MB);
   close(pair[0]);
   close(pair[1]);
   for (int i = 0; i < 100 && held(); i++)
      usleep(10000);
   EXPECT(held() == 0);

   /* a release alone has the proxy look, without a count */
   fd = allocate(&peer, MB);
   const int open = open_fd_count();
   close(fd);
   EXPECT(ask(&peer, RENDER_MEMORY_OP_RELEASE, MB));
   for (int i = 0; i < 100 && open_fd_count() > open - 2; i++)
      usleep(10000);
   EXPECT(open_fd_count() == open - 2);
   peer_stop(&peer);
   EXPECT(open_fd_count() == before);
   return 1;
}

/* Each process's shared memory, and what is left of a context that ended. */
static int
test_memory_is_told_per_process(void)
{
   struct peer a, b;
   next_pid = 100;
   EXPECT(peer_start(&a));
   next_pid = 200;
   EXPECT(peer_start(&b));
   next_pid = 0;
   const int first = allocate(&a, 2 * MB);
   const int second = allocate(&b, MB);
   EXPECT(first >= 0 && second >= 0);

   struct virgl_renderer_context_memory contexts[] = {
      { .pid = 200 }, { .pid = 300, .shared = 5 }, { .pid = 100 },
   };
   EXPECT(proxy_renderer_count_memory(contexts, 3) == 3 * MB);
   EXPECT(contexts[0].shared == MB && contexts[1].shared == 0 && contexts[2].shared == 2 * MB);

   peer_stop(&a);
   EXPECT(proxy_renderer_count_memory(contexts, 3) == 3 * MB);
   EXPECT(contexts[0].shared == MB && contexts[2].shared == 0);
   EXPECT(allocate(&b, LIMIT - 2 * MB) == -1);
   close(first);
   const int third = allocate(&b, LIMIT - 2 * MB);
   EXPECT(third >= 0);
   close(second);
   close(third);
   EXPECT(held() == 0);
   peer_stop(&b);
   return 1;
}

/* Contexts that each stay in their share stay under the limit together. */
static int
test_free_memory_is_shared(void)
{
   struct peer a, b, idle;
   EXPECT(peer_start(&a) && peer_start(&b) && peer_start(&idle));
   EXPECT(share(&a) == LIMIT);
   EXPECT(share(&b) == LIMIT / 2 && share(&a) == LIMIT / 2);

   struct virgl_renderer_context_memory context = { .pid = 100, .own = 2 * MB };
   EXPECT(proxy_renderer_count_memory(&context, 1) == 0);
   const uint64_t each = (LIMIT - 2 * MB) / 2;
   EXPECT(share(&a) == each && share(&b) == each);
   const int first = allocate(&a, each);
   const int second = allocate(&b, each);
   EXPECT(first >= 0 && second >= 0);
   EXPECT(share(&a) == 0 && allocate(&a, 1) == -1);
   peer_stop(&b);
   close(second);
   EXPECT(proxy_renderer_count_memory(&context, 1) == each);
   EXPECT(share(&a) == each);

   close(first);
   EXPECT(held() == 0);
   peer_stop(&a);
   peer_stop(&idle);
   return 1;
}

/* Half of the descriptors this process sets aside, however small the objects. */
static int
test_one_context_leaves_objects_to_others(void)
{
   struct peer a, b;
   EXPECT(peer_start(&a) && peer_start(&b));
   int fds[256];
   int count = 0;
   while (count < 256 && (fds[count] = allocate(&a, 1)) >= 0)
      count++;
   EXPECT(count == 128);
   const int other = allocate(&b, 1);
   EXPECT(other >= 0);
   close(other);
   close(fds[0]);
   fds[0] = allocate(&a, 1);
   EXPECT(fds[0] >= 0);
   for (int i = 0; i < count; i++)
      close(fds[i]);
   peer_stop(&a);
   peer_stop(&b);
   EXPECT(held() == 0);
   return 1;
}

/* macOS empties what it takes for unreachable sockets as any Unix socket closes. */
static void
collect_sockets(void)
{
   int fds[2];
   socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
   close(fds[0]);
   close(fds[1]);
   usleep(50000);
}

static int
test_sockets_in_flight_arrive_whole(void)
{
   struct peer peer;
   EXPECT(peer_make(&peer));
   collect_sockets();
   EXPECT(peer_take_init(&peer));
   const int fd = allocate(&peer, MB);
   EXPECT(fd >= 0);
   close(fd);

   struct proxy_context *ctx = proxy_of(&peer);
   const uint32_t event_ring = PROXY_CONTEXT_TIMELINE_COUNT / 2;
   EXPECT(!peer.base->submit_fence(peer.base, 0, event_ring, 0));
   collect_sockets();
   struct render_context_op_attach_fence_socket_request attach;
   int fence_fd;
   EXPECT(take_request(&peer, &attach, sizeof(attach), &fence_fd, 1));
   struct render_context_op_submit_fence_request fence;
   EXPECT(read_full(fence_fd, &fence, sizeof(fence)) && fence.ring_index == event_ring);

   EXPECT(write(fence_fd, "", 1) == 1);
   EXPECT(!peer.base->submit_fence(peer.base, 0, event_ring, 1));
   EXPECT(read_full(fence_fd, &fence, sizeof(fence)) && fence.seqno == 2);
   close(fence_fd);
   EXPECT(!peer.base->submit_fence(peer.base, 0, event_ring, 2));
   EXPECT(ctx->fence_socket.fd < 0 && ctx->fence_context_fd < 0);
   EXPECT(take_request(&peer, &fence, sizeof(fence), NULL, 0) && fence.seqno == 3);
   peer_stop(&peer);
   return 1;
}

/* A context that ends before it took its fence socket leaves no fence waiting there. */
static int
test_fences_of_a_gone_context_fail(void)
{
   struct peer peer;
   EXPECT(peer_start(&peer));
   const uint32_t event_ring = PROXY_CONTEXT_TIMELINE_COUNT / 2;
   retired_fences = 0;
   EXPECT(!peer.base->submit_fence(peer.base, 0, event_ring, 0));
   peer_close(&peer);
   for (int i = 0; i < 200 && !retired_fences; i++)
      usleep(10000);
   EXPECT(retired_fences == 1);
   EXPECT(peer.base->submit_fence(peer.base, 0, event_ring, 1));
   peer.base->destroy(peer.base);
   return 1;
}

static int
test_memory_sizes_are_bounded(void)
{
   struct peer a, b;
   EXPECT(peer_start(&a) && peer_start(&b));

   const uint64_t refused[] = { 0,          LIMIT + 1,      1ull << 40, INT64_MAX,
                                1ull << 63, UINT64_MAX - 1, UINT64_MAX };
   for (unsigned i = 0; i < ARRAY_SIZE(refused); i++)
      EXPECT(allocate(&a, refused[i]) == -1);
   EXPECT(held() == 0);

   const int first = allocate(&a, LIMIT - MB);
   const int second = allocate(&b, MB);
   EXPECT(first >= 0 && second >= 0);
   EXPECT(allocate(&a, 1) == -1 && allocate(&b, 1) == -1);
   close(second);
   const int third = allocate(&a, MB);
   EXPECT(third >= 0);
   close(first);
   close(third);
   peer_stop(&a);
   peer_stop(&b);
   EXPECT(held() == 0);
   return 1;
}

static int
test_counted_memory_leaves_less(void)
{
   struct peer peer;
   EXPECT(peer_start(&peer));
   const int first = allocate(&peer, MB);
   EXPECT(first >= 0);

   struct virgl_renderer_context_memory contexts[] = {
      { .pid = 100, .own = LIMIT - 3 * MB }, { .pid = 200, .own = MB },
   };
   EXPECT(proxy_renderer_count_memory(contexts, 2) == MB);
   const int second = allocate(&peer, MB);
   EXPECT(second >= 0);
   EXPECT(allocate(&peer, 1) == -1);

   /* past the limit it keeps what it holds */
   contexts[0].own = UINT64_MAX;
   EXPECT(proxy_renderer_count_memory(contexts, 2) == 2 * MB);
   EXPECT(allocate(&peer, 1) == -1);

   EXPECT(held() == 2 * MB);
   const int third = allocate(&peer, MB);
   EXPECT(third >= 0);

   close(first);
   close(second);
   close(third);
   peer_stop(&peer);
   return 1;
}

static int
test_bad_memory_requests_end_the_channel(void)
{
   for (int i = 0; i < 2; i++) {
      const int before = open_fd_count();
      struct peer peer;
      EXPECT(peer_start(&peer));
      const int fd = allocate(&peer, MB);
      EXPECT(fd >= 0);
      close(fd);

      switch (i) {
      case 0:
         EXPECT(ask(&peer, 7, MB));
         break;
      case 1: {
         const struct render_memory_request req = { .size = MB };
         int fds[100];
         for (int j = 0; j < 100; j++)
            fds[j] = peer.shmem_fd;
         EXPECT(send_with_fds(peer.memory_fd, &req, sizeof(req), fds, 100));
         break;
      }
      }
      EXPECT(answer(&peer) == -2);
      peer_stop(&peer);
      EXPECT(held() == 0);
      EXPECT(open_fd_count() == before);
   }
   return 1;
}

/* One context asks without end and reads nothing. */
static int
test_unread_memory_holds_up_no_one(void)
{
   const int before = open_fd_count();
   struct peer deaf, other;
   EXPECT(peer_start(&deaf) && peer_start(&other));
   fcntl(deaf.memory_fd, F_SETFL, O_NONBLOCK);

   int stalled = 0;
   while (stalled < 50) {
      if (ask(&deaf, RENDER_MEMORY_OP_ALLOCATE, 1)) {
         stalled = 0;
      } else {
         stalled++;
         usleep(1000);
      }
   }
   const int fd = allocate(&other, MB);
   EXPECT(fd >= 0);
   close(fd);

   const int64_t start = now_ms();
   peer_stop(&deaf);
   EXPECT(now_ms() - start < 2000);
   peer_stop(&other);
   EXPECT(held() == 0);
   EXPECT(open_fd_count() == before);
   return 1;
}

static int
get_blob(const struct peer *peer, uint64_t size, struct virgl_context_blob *blob)
{
   static uint32_t next_id = 1;
   return peer->base->get_blob(peer->base, next_id++, 1, size, 0, blob);
}

static struct render_context_op_create_resource_reply
shm_reply(void)
{
   return (struct render_context_op_create_resource_reply){
      .fd_type = VIRGL_RESOURCE_FD_SHM,
      .map_info = VIRGL_RENDERER_MAP_CACHE_CACHED,
   };
}

static int
test_memory_channels_end_at_once(void)
{
   for (int i = 0; i < 10000; i++) {
      struct proxy_memory memory;
      int context_fd;
      EXPECT(proxy_memory_init(&memory, 0, &context_fd));
      /* up to the moment its thread begins to wait */
      for (volatile int left = i % 64 * 1000; left; left--)
         ;
      proxy_memory_fini(&memory);
   }
   return 1;
}

static int
test_blob_of_the_workers_memory(void)
{
   struct peer peer;
   EXPECT(peer_start(&peer));
   const int fd = allocate(&peer, MB);
   EXPECT(fd >= 0);

   const struct render_context_op_create_resource_reply reply = shm_reply();
   EXPECT(send_framed(peer.fd, &reply, sizeof(reply), sizeof(reply), &fd, 1));
   struct virgl_context_blob blob = { 0 };
   EXPECT(!get_blob(&peer, MB, &blob));
   EXPECT(blob.type == VIRGL_RESOURCE_FD_SHM &&
          blob.map_info == VIRGL_RENDERER_MAP_CACHE_CACHED);
   struct stat st;
   EXPECT(!fstat(blob.u.fd, &st) && st.st_size == MB);
   close(blob.u.fd);
   close(fd);
   peer_stop(&peer);
   return 1;
}

/* What a context may not hand out as a blob.  It stays in service. */
static int
test_wrong_blobs_are_refused(void)
{
   char path[] = "/tmp/proxy-context-XXXXXX";
   const int file = mkstemp(path);
   unlink(path);
   EXPECT(!ftruncate(file, MB));
   int pipe_fds[2], socket_fds[2];
   EXPECT(!pipe(pipe_fds) && !socketpair(AF_UNIX, SOCK_STREAM, 0, socket_fds));
   const int shm = os_create_anonymous_file(MB, "test");
   const int small_shm = os_create_anonymous_file(MB - 1, "test");
   const int tiny_shm = os_create_anonymous_file(1, "test");

   struct peer peer;
   EXPECT(peer_start(&peer));
   const int before = open_fd_count();

   const struct {
      uint32_t type;
      uint32_t map_info;
      int fd;
      uint64_t size;
   } wrong[] = {
      /* a file can shrink under the worker's mapping */
      { VIRGL_RESOURCE_FD_SHM, 1, file, MB },
      { VIRGL_RESOURCE_FD_SHM, 1, pipe_fds[0], MB },
      { VIRGL_RESOURCE_FD_SHM, 1, socket_fds[0], MB },
      { VIRGL_RESOURCE_FD_SHM, 1, tiny_shm, MB },
      { VIRGL_RESOURCE_FD_SHM, 1, small_shm, 2 * MB },
      { VIRGL_RESOURCE_FD_SHM, 1, shm, UINT64_MAX },
      { VIRGL_RESOURCE_FD_SHM, 4, shm, MB },
      { VIRGL_RESOURCE_FD_SHM, UINT32_MAX, shm, MB },
      { VIRGL_RESOURCE_FD_SHM, 1, -1, MB },
      { VIRGL_RESOURCE_FD_DMABUF, 1, shm, MB },
      { VIRGL_RESOURCE_FD_OPAQUE, 1, shm, MB },
      { VIRGL_RESOURCE_OPAQUE_HANDLE, 1, shm, MB },
      { VIRGL_RESOURCE_FD_INVALID, 1, shm, MB },
      { 12345, 1, shm, MB },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(wrong); i++) {
      const struct render_context_op_create_resource_reply reply = {
         .fd_type = wrong[i].type,
         .map_info = wrong[i].map_info,
      };
      EXPECT(send_framed(peer.fd, &reply, sizeof(reply), sizeof(reply), &wrong[i].fd,
                         wrong[i].fd >= 0));
      struct virgl_context_blob blob = { 0 };
      if (!get_blob(&peer, wrong[i].size, &blob)) {
         fprintf(stderr, "    blob %u was taken\n", i);
         return 0;
      }
      EXPECT(open_fd_count() == before);
   }

   const struct render_context_op_create_resource_reply reply = shm_reply();
   EXPECT(send_framed(peer.fd, &reply, sizeof(reply), sizeof(reply), &shm, 1));
   struct virgl_context_blob blob = { 0 };
   EXPECT(!get_blob(&peer, MB, &blob));
   close(blob.u.fd);

   close(file);
   close(shm);
   close(small_shm);
   close(tiny_shm);
   for (int i = 0; i < 2; i++) {
      close(pipe_fds[i]);
      close(socket_fds[i]);
   }
   peer_stop(&peer);
   return 1;
}

/* Replies of another length, and with more descriptors than are due, end the
 * context's socket. */
static int
test_misframed_replies_end_the_context(void)
{
   const size_t due = sizeof(struct render_context_op_create_resource_reply);
   const struct {
      uint32_t claimed;
      size_t sent;
      int fd_count;
   } wrong[] = {
      { 0, 0, 0 },
      { (uint32_t)due - 1, due - 1, 0 },
      { (uint32_t)due + 1, due + 1, 0 },
      { 4096, 4096, 0 },
      { INT32_MAX, 4096, 0 },
      { UINT32_MAX, 4096, 0 },
      { (uint32_t)due, due, 2 },
      { (uint32_t)due, due, 8 },
      { (uint32_t)due, due, PROXY_SOCKET_MAX_RECEIVED_FD_COUNT },
   };
   static const char junk[4096];
   int fds[PROXY_SOCKET_MAX_RECEIVED_FD_COUNT];
   for (unsigned i = 0; i < ARRAY_SIZE(fds); i++)
      fds[i] = STDIN_FILENO;

   for (unsigned i = 0; i < ARRAY_SIZE(wrong); i++) {
      struct peer peer;
      EXPECT(peer_start(&peer));
      const int before = open_fd_count();
      EXPECT(send_framed(peer.fd, junk, wrong[i].sent, wrong[i].claimed, fds,
                         wrong[i].fd_count));
      struct virgl_context_blob blob = { 0 };
      EXPECT(get_blob(&peer, MB, &blob));
      EXPECT(open_fd_count() == before);

      const struct render_context_op_create_resource_reply reply = shm_reply();
      send_framed(peer.fd, &reply, sizeof(reply), sizeof(reply), &peer.shmem_fd, 1);
      EXPECT(get_blob(&peer, 1, &blob));
      EXPECT(open_fd_count() == before);
      peer_stop(&peer);
   }
   return 1;
}

/* Descriptors that come with a later part of the message count as well. */
static int
test_late_descriptors_are_counted(void)
{
   struct peer peer;
   EXPECT(peer_start(&peer));
   const int before = open_fd_count();
   const struct render_context_op_create_resource_reply reply = shm_reply();
   EXPECT(send_framed(peer.fd, NULL, 0, sizeof(reply), &peer.shmem_fd, 1));
   const int fds[2] = { peer.shmem_fd, peer.shmem_fd };
   EXPECT(send_with_fds(peer.fd, &reply, sizeof(reply), fds, 2));
   struct virgl_context_blob blob = { 0 };
   EXPECT(get_blob(&peer, 1, &blob));
   EXPECT(open_fd_count() == before);
   peer_stop(&peer);
   return 1;
}

static void *
drip_thread(void *arg)
{
   const struct peer *peer = arg;
   const struct render_context_op_create_resource_reply reply = shm_reply();
   const uint32_t header = htonl(sizeof(reply));
   write(peer->fd, &header, sizeof(header));
   for (unsigned i = 0; i < sizeof(reply); i++) {
      if (write(peer->fd, (const char *)&reply + i, 1) != 1)
         break;
      usleep(SHORT_TIMEOUT_MS * 1000 / 4);
   }
   return NULL;
}

/* No reply, a reply of a byte at a time, and commands no one reads. */
static int
test_slow_contexts_are_cut_off(void)
{
   for (int i = 0; i < 3; i++) {
      struct peer peer;
      EXPECT(peer_start(&peer));
      proxy_of(&peer)->socket.timeout_ms = SHORT_TIMEOUT_MS;

      pthread_t thread;
      if (i == 1)
         pthread_create(&thread, NULL, drip_thread, &peer);

      const int64_t start = now_ms();
      if (i < 2) {
         struct virgl_context_blob blob = { 0 };
         EXPECT(get_blob(&peer, 1, &blob));
      } else {
         static const char commands[1 << 20];
         EXPECT(peer.base->submit_cmd(peer.base, commands, sizeof(commands)));
      }
      const int64_t took = now_ms() - start;
      EXPECT(took >= SHORT_TIMEOUT_MS - 10 && took < SHORT_TIMEOUT_MS * 5);
      EXPECT(!proxy_socket_is_connected(&proxy_of(&peer)->socket));

      if (i == 1)
         pthread_join(thread, NULL);
      peer_stop(&peer);
   }
   return 1;
}

static atomic_bool stop_flood;

static void *
flood_thread(void *arg)
{
   static const char junk[65536];
   const int fd = *(int *)arg;
   while (!stop_flood)
      write(fd, junk, sizeof(junk));
   return NULL;
}

/* Event rings' fences go over a socket of their own, which a context may leave unread. */
static int
test_unread_fences_are_cut_off(void)
{
   struct peer peer;
   EXPECT(peer_start(&peer));
   struct proxy_context *ctx = proxy_of(&peer);
   const uint32_t event_ring = PROXY_CONTEXT_TIMELINE_COUNT / 2;
   EXPECT(!peer.base->submit_fence(peer.base, 0, event_ring, 0));
   EXPECT(ctx->fence_socket.fd >= 0);
   ctx->fence_socket.timeout_ms = SHORT_TIMEOUT_MS;
   ctx->socket.timeout_ms = SHORT_TIMEOUT_MS;

   const int64_t start = now_ms();
   int submitted = 1;
   while (submitted < 100000 &&
          !peer.base->submit_fence(peer.base, 0, event_ring, submitted))
      submitted++;
   EXPECT(submitted < 100000);
   EXPECT(now_ms() - start < SHORT_TIMEOUT_MS * 10);
   EXPECT(ctx->fence_socket.fd < 0 && !proxy_socket_is_connected(&ctx->socket));
   peer_stop(&peer);
   return 1;
}

struct racer {
   atomic_uint *seqno;
   int event_fd;
};

static void *
race_thread(void *arg)
{
   const struct racer *racer = arg;
   const uint64_t one = 1;
   /* ahead of every fence there will be, and never the same, which would be no progress */
   for (uint32_t seqno = 1u << 30; !stop_flood; seqno++) {
      atomic_store(racer->seqno, seqno);
      write(racer->event_fd, &one, sizeof(one));
   }
   return NULL;
}

/* A context that moves its seqnos ahead retires a fence whose request never went out. */
static int
test_early_fences_retire_once(void)
{
   struct peer peer;
   EXPECT(peer_start(&peer));
   struct proxy_context *ctx = proxy_of(&peer);
   ctx->socket.timeout_ms = SHORT_TIMEOUT_MS;
   retired_fences = 0;
   atomic_uint *seqnos = mmap(NULL, sizeof(*seqnos) * PROXY_CONTEXT_TIMELINE_COUNT,
                              PROT_READ | PROT_WRITE, MAP_SHARED, peer.shmem_fd, 0);
   EXPECT(seqnos != MAP_FAILED);
   struct racer racer = { .seqno = &seqnos[0], .event_fd = peer.event_fd };
   stop_flood = false;
   pthread_t thread;
   pthread_create(&thread, NULL, race_thread, &racer);

   int submitted = 0;
   while (submitted < 100000 && proxy_socket_is_connected(&ctx->socket)) {
      EXPECT(!peer.base->submit_fence(peer.base, 0, 0, submitted));
      submitted++;
   }
   EXPECT(submitted < 100000);
   for (int i = 0; i < 200 && retired_fences < submitted; i++)
      usleep(10000);
   stop_flood = true;
   pthread_join(thread, NULL);
   munmap(seqnos, sizeof(*seqnos) * PROXY_CONTEXT_TIMELINE_COUNT);
   peer_stop(&peer);
   EXPECT(retired_fences == submitted);
   return 1;
}

/* An import and a destroy are counted before they go out, from the proxy's own
 * count, whatever the context writes. */
static int
test_resource_ops_are_counted_first(void)
{
   struct peer peer;
   EXPECT(peer_start(&peer));
   const size_t timelines = sizeof(atomic_uint) * PROXY_CONTEXT_TIMELINE_COUNT;
   uint8_t *page = mmap(NULL, timelines + sizeof(struct render_context_resource_ops),
                        PROT_READ | PROT_WRITE, MAP_SHARED, peer.shmem_fd, 0);
   EXPECT(page != MAP_FAILED);
   struct render_context_resource_ops *ops = (void *)(page + timelines);
   EXPECT(ops->sent == 0 && ops->handled == 0);

   const int fd = allocate(&peer, MB);
   EXPECT(fd >= 0);
   struct virgl_resource res = {
      .res_id = 7, .fd_type = VIRGL_RESOURCE_FD_SHM, .fd = fd, .map_size = MB
   };
   struct render_context_op_import_resource_request import;
   int import_fd;
   peer.base->attach_resource(peer.base, &res);
   EXPECT(ops->sent == 1);
   EXPECT(take_request(&peer, &import, sizeof(import), &import_fd, 1));
   EXPECT(import.header.op == RENDER_CONTEXT_OP_IMPORT_RESOURCE && import.res_id == 7);
   close(import_fd);

   ops->sent = 1000;
   struct render_context_op_destroy_resource_request destroy;
   peer.base->detach_resource(peer.base, &res);
   EXPECT(ops->sent == 2);
   EXPECT(take_request(&peer, &destroy, sizeof(destroy), NULL, 0));
   EXPECT(destroy.header.op == RENDER_CONTEXT_OP_DESTROY_RESOURCE && destroy.res_id == 7);

   munmap(page, timelines + sizeof(*ops));
   close(fd);
   peer_stop(&peer);
   return 1;
}

static int
test_waiting_replies_are_taken_past_the_deadline(void)
{
   int fds[2];
   EXPECT(!socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
   struct proxy_socket sockets[2];
   for (int i = 0; i < 2; i++)
      proxy_socket_init(&sockets[i], fds[i]);
   sockets[0].timeout_ms = 0;

   const uint32_t sent[2] = { 1, 2 };
   uint32_t received[2] = { 0 };
   EXPECT(proxy_socket_send_request(&sockets[1], sent, sizeof(sent)));
   EXPECT(proxy_socket_receive_reply(&sockets[0], received, sizeof(received)));
   EXPECT(!memcmp(sent, received, sizeof(sent)));
   EXPECT(!proxy_socket_receive_reply(&sockets[0], received, sizeof(received)));

   for (int i = 0; i < 2; i++)
      proxy_socket_fini(&sockets[i]);
   return 1;
}

static int
test_silent_server_makes_no_context(void)
{
   struct proxy_socket *socket = &proxy_renderer.client->socket;
   socket->timeout_ms = SHORT_TIMEOUT_MS;
   server_silent = true;
   const int64_t start = now_ms();
   EXPECT(!proxy_context_create(1000, VIRTGPU_DRM_CAPSET_NEPTUNE, 4, "test"));
   EXPECT(now_ms() - start < SHORT_TIMEOUT_MS * 5);
   EXPECT(!proxy_context_create(1001, VIRTGPU_DRM_CAPSET_NEPTUNE, 4, "test"));
   return 1;
}

static int64_t
cpu_ms(void)
{
   struct rusage usage;
   getrusage(RUSAGE_SELF, &usage);
   return (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000 +
          (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000;
}

/* Its fences retire, and nothing spins on its closed socket. */
static int
test_gone_context_leaves_the_proxy_idle(void)
{
   struct peer peer;
   EXPECT(peer_start(&peer));
   retired_fences = 0;
   for (int i = 0; i < 3; i++)
      EXPECT(!peer.base->submit_fence(peer.base, 0, i, i));
   peer_close(&peer);
   for (int i = 0; i < 200 && retired_fences < 3; i++)
      usleep(10000);
   EXPECT(retired_fences == 3);

   const int64_t cpu = cpu_ms();
   usleep(500000);
   EXPECT(cpu_ms() - cpu < 100);

   EXPECT(peer.base->submit_fence(peer.base, 0, 0, 9));
   struct virgl_context_blob blob = { 0 };
   EXPECT(get_blob(&peer, 1, &blob));
   peer.base->destroy(peer.base);
   return 1;
}

static int
test_flooded_eventfd_ends_with_the_context(void)
{
   struct peer peer;
   EXPECT(peer_start(&peer));
   stop_flood = false;
   /* the flag is the context's to clear, as both ends of its passing share it */
   fcntl(peer.event_fd, F_SETFL, 0);
   pthread_t threads[4];
   for (int i = 0; i < 4; i++)
      pthread_create(&threads[i], NULL, flood_thread, &peer.event_fd);
   usleep(100000);

   const int64_t start = now_ms();
   peer.base->destroy(peer.base);
   const int64_t took = now_ms() - start;
   stop_flood = true;
   for (int i = 0; i < 4; i++)
      pthread_join(threads[i], NULL);
   peer_close(&peer);
   EXPECT(took < 2000);
   return 1;
}

int
main(void)
{
   printf("proxy context tests:\n");

   const struct rlimit files = { 1024, 1024 };
   setrlimit(RLIMIT_NOFILE, &files);
   static const struct proxy_renderer_cbs cbs = { .get_server_fd = get_server_fd };
   if (proxy_renderer_init(&cbs, VIRGL_RENDERER_NO_VIRGL | VIRGL_RENDERER_THREAD_SYNC |
                                    VIRGL_RENDERER_ASYNC_FENCE_CB))
      return 1;
   pthread_t server;
   pthread_create(&server, NULL, server_thread, NULL);
   proxy_renderer_set_memory_limit(LIMIT);

   RUN_TEST(test_memory_is_shared);
   RUN_TEST(test_memory_counts_while_anyone_has_it);
   RUN_TEST(test_memory_is_told_per_process);
   RUN_TEST(test_free_memory_is_shared);
   RUN_TEST(test_one_context_leaves_objects_to_others);
   RUN_TEST(test_sockets_in_flight_arrive_whole);
   RUN_TEST(test_fences_of_a_gone_context_fail);
   RUN_TEST(test_memory_sizes_are_bounded);
   RUN_TEST(test_counted_memory_leaves_less);
   RUN_TEST(test_bad_memory_requests_end_the_channel);
   RUN_TEST(test_unread_memory_holds_up_no_one);
   RUN_TEST(test_memory_channels_end_at_once);
   RUN_TEST(test_blob_of_the_workers_memory);
   RUN_TEST(test_wrong_blobs_are_refused);
   RUN_TEST(test_misframed_replies_end_the_context);
   RUN_TEST(test_late_descriptors_are_counted);
   RUN_TEST(test_slow_contexts_are_cut_off);
   RUN_TEST(test_waiting_replies_are_taken_past_the_deadline);
   RUN_TEST(test_unread_fences_are_cut_off);
   RUN_TEST(test_early_fences_retire_once);
   RUN_TEST(test_resource_ops_are_counted_first);
   RUN_TEST(test_gone_context_leaves_the_proxy_idle);
   RUN_TEST(test_flooded_eventfd_ends_with_the_context);
   RUN_TEST(test_silent_server_makes_no_context);

   proxy_renderer_fini();
   pthread_join(server, NULL);

   printf("\n%d/%d tests passed\n", tests_run - tests_failed, tests_run);
   return tests_failed ? 1 : 0;
}

#else /* RENDER_CONTEXT_MEMORY_SOCKET */

int
main(void)
{
   printf("proxy context tests: no memory socket here\n");
   return 77;
}

#endif /* RENDER_CONTEXT_MEMORY_SOCKET */
