/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#include "proxy_memory.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "server/render_protocol.h"
#include "util/anon_file.h"
#include "util/os_misc.h"
#include "util/u_math.h"
#include "util/u_thread.h"

static atomic_uint_fast64_t proxy_memory_held;
static atomic_uint_fast64_t proxy_memory_limit;
static atomic_uint_fast64_t proxy_memory_counted;

void
proxy_memory_set_limit(uint64_t limit)
{
   atomic_store(&proxy_memory_limit, limit);
}

uint64_t
proxy_memory_get_limit(void)
{
   return atomic_load(&proxy_memory_limit);
}

void
proxy_memory_count(uint64_t bytes)
{
   atomic_store(&proxy_memory_counted, bytes);
}

uint64_t
proxy_memory_get_held(void)
{
   return atomic_load(&proxy_memory_held);
}

static bool
proxy_memory_take(struct proxy_memory *mem, uint64_t size)
{
   const uint64_t most = atomic_load(&proxy_memory_limit);
   const uint64_t counted = atomic_load(&proxy_memory_counted);
   const uint64_t limit = counted < most ? most - counted : 0;
   uint_fast64_t held = atomic_load(&proxy_memory_held);
   do {
      if (held > limit || size > limit - held)
         return false;
   } while (!atomic_compare_exchange_weak(&proxy_memory_held, &held, held + size));

   mem->held += size;
   return true;
}

static void
proxy_memory_give_back(struct proxy_memory *mem, uint64_t size)
{
   mem->held -= size;
   atomic_fetch_sub(&proxy_memory_held, size);
}

static int
proxy_memory_allocate(struct proxy_memory *mem, uint64_t size)
{
   if (!proxy_memory_take(mem, size)) {
      proxy_log("refused a context %" PRIu64 " bytes of shared memory", size);
      return -1;
   }

   const int fd = os_create_anonymous_file(size, "virgl-mem");
   if (fd < 0) {
      proxy_log("failed to create %" PRIu64 " bytes of shared memory", size);
      proxy_memory_give_back(mem, size);
   }
   return fd;
}

/* Waits in poll, as macOS can lose the wakeup of a shutdown for a thread that is
 * about to sleep in recvmsg. */
static bool
proxy_memory_wait(struct proxy_memory *mem, short events)
{
   struct pollfd poll_fd = { .fd = mem->fd, .events = events };
   int ret;
   do {
      ret = poll(&poll_fd, 1, -1);
   } while (ret < 0 && (errno == EINTR || errno == EAGAIN));
   return ret > 0;
}

static bool
proxy_memory_reply(struct proxy_memory *mem, int fd)
{
   const struct render_memory_reply reply = { .ok = fd >= 0 };
   union {
      struct cmsghdr header;
      char bytes[CMSG_SPACE(sizeof(int))];
   } control = { 0 };
   struct msghdr msg = {
      .msg_iov = &(struct iovec){ .iov_base = (void *)&reply, .iov_len = sizeof(reply) },
      .msg_iovlen = 1,
   };
   if (fd >= 0) {
      msg.msg_control = &control;
      msg.msg_controllen = sizeof(control);
      struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
      cmsg->cmsg_level = SOL_SOCKET;
      cmsg->cmsg_type = SCM_RIGHTS;
      cmsg->cmsg_len = CMSG_LEN(sizeof(int));
      memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));
   }

   ssize_t s;
   do {
      if (!proxy_memory_wait(mem, POLLOUT))
         return false;
      s = sendmsg(mem->fd, &msg, MSG_NOSIGNAL);
   } while (s < 0 && (errno == EINTR || errno == EAGAIN));
   return s == sizeof(reply);
}

static bool
proxy_memory_receive(struct proxy_memory *mem, struct render_memory_request *req)
{
   char *cur = (char *)req;
   size_t left = sizeof(*req);
   while (left) {
      if (!proxy_memory_wait(mem, POLLIN))
         return false;

      int fd_count = 0;
      const ssize_t s = proxy_socket_recv(mem->fd, cur, left, 0, NULL, 0, &fd_count);
      if (s < 0 && (errno == EINTR || errno == EAGAIN))
         continue;
      if (s <= 0 || fd_count)
         return false;
      cur += s;
      left -= (size_t)s;
   }
   return true;
}

static bool
proxy_memory_serve(struct proxy_memory *mem)
{
   struct render_memory_request req;
   if (!proxy_memory_receive(mem, &req))
      return false;

   if (mem->context_fd >= 0) {
      close(mem->context_fd);
      mem->context_fd = -1;
   }

   /* the kernel rounds an object up to whole pages */
   const uint64_t page_size = getpagesize();
   const bool fits = req.size && req.size <= UINT64_MAX - page_size;
   const uint64_t size = fits ? align64(req.size, page_size) : 0;

   switch (req.op) {
   case RENDER_MEMORY_OP_ALLOCATE: {
      const int fd = fits ? proxy_memory_allocate(mem, size) : -1;
      const bool ok = proxy_memory_reply(mem, fd);
      if (fd >= 0)
         close(fd);
      return ok;
   }
   case RENDER_MEMORY_OP_RELEASE:
      if (!fits || size > mem->held) {
         proxy_log("a context gave back shared memory it does not hold");
         return false;
      }
      proxy_memory_give_back(mem, size);
      return true;
   default:
      proxy_log("invalid shared memory op %u", req.op);
      return false;
   }
}

static int
proxy_memory_thread(void *arg)
{
   struct proxy_memory *mem = arg;

   u_thread_setname("virgl-memory");
   while (proxy_memory_serve(mem))
      ;
   /* a context that waits for an answer gets none from here on */
   shutdown(mem->fd, SHUT_RDWR);

   return 0;
}

bool
proxy_memory_init(struct proxy_memory *mem, int *out_context_fd)
{
   uint64_t physical;
   if (!atomic_load(&proxy_memory_limit)) {
      if (!os_get_total_physical_memory(&physical))
         return false;
      uint_fast64_t unset = 0;
      atomic_compare_exchange_strong(&proxy_memory_limit, &unset, physical);
   }

   int fds[2];
   if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) {
      proxy_log("failed to create a memory socket pair");
      return false;
   }
   for (int i = 0; i < 2; i++)
      fcntl(fds[i], F_SETFD, FD_CLOEXEC);
   fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

   mem->fd = fds[0];
   mem->context_fd = fds[1];
   mem->held = 0;
   if (thrd_create(&mem->thread, proxy_memory_thread, mem) != thrd_success) {
      proxy_log("failed to create a memory thread");
      close(fds[0]);
      close(fds[1]);
      mem->fd = -1;
      return false;
   }

   *out_context_fd = fds[1];
   return true;
}

void
proxy_memory_fini(struct proxy_memory *mem)
{
   if (mem->fd < 0)
      return;

   shutdown(mem->fd, SHUT_RDWR);
   thrd_join(mem->thread, NULL);
   close(mem->fd);
   mem->fd = -1;
   if (mem->context_fd >= 0)
      close(mem->context_fd);
   proxy_memory_give_back(mem, mem->held);
}
