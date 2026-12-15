/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#include "virgl_shm.h"

#include <errno.h>
#include <string.h>

#include "util/anon_file.h"

#include "server/render_protocol.h"

#if RENDER_CONTEXT_MEMORY_SOCKET

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "c11/threads.h"

/* Set before the context's first command and unset after its last thread. */
static int channel_fd = -1;
static mtx_t channel_mutex;

static bool
channel_send(enum render_memory_op op, uint64_t size)
{
   const struct render_memory_request req = { .op = op, .size = size };
   const char *cur = (const char *)&req;
   size_t left = sizeof(req);
   while (left) {
      const ssize_t s = send(channel_fd, cur, left, MSG_NOSIGNAL);
      if (s < 0 && errno == EINTR)
         continue;
      if (s <= 0)
         return false;
      cur += s;
      left -= (size_t)s;
   }
   return true;
}

static int
channel_receive(void)
{
   struct render_memory_reply reply;
   union {
      struct cmsghdr header;
      char bytes[CMSG_SPACE(sizeof(int))];
   } control;
   struct msghdr msg = {
      .msg_iov = &(struct iovec){ .iov_base = &reply, .iov_len = sizeof(reply) },
      .msg_iovlen = 1,
      .msg_control = &control,
      .msg_controllen = sizeof(control),
   };

   ssize_t s;
   do {
      s = recvmsg(channel_fd, &msg, MSG_WAITALL);
   } while (s < 0 && errno == EINTR);
   if (s != sizeof(reply) || !reply.ok)
      return -1;

   const struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
   if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
       cmsg->cmsg_len != CMSG_LEN(sizeof(int)))
      return -1;

   int fd;
   memcpy(&fd, CMSG_DATA(cmsg), sizeof(fd));
   fcntl(fd, F_SETFD, FD_CLOEXEC);
   return fd;
}

int
virgl_shm_create(uint64_t size, const char *name)
{
   if (channel_fd < 0)
      return os_create_anonymous_file(size, name);

   mtx_lock(&channel_mutex);
   const int fd = channel_send(RENDER_MEMORY_OP_ALLOCATE, size) ? channel_receive() : -1;
   mtx_unlock(&channel_mutex);
   return fd;
}

void
virgl_shm_release(uint64_t size)
{
   if (channel_fd < 0)
      return;

   mtx_lock(&channel_mutex);
   channel_send(RENDER_MEMORY_OP_RELEASE, size);
   mtx_unlock(&channel_mutex);
}

void
virgl_shm_init_channel(int fd)
{
   mtx_init(&channel_mutex, mtx_plain);
   channel_fd = fd;
}

void
virgl_shm_fini_channel(void)
{
   if (channel_fd < 0)
      return;

   close(channel_fd);
   channel_fd = -1;
   mtx_destroy(&channel_mutex);
}

#else /* RENDER_CONTEXT_MEMORY_SOCKET */

int
virgl_shm_create(uint64_t size, const char *name)
{
   return os_create_anonymous_file(size, name);
}

void
virgl_shm_release(UNUSED uint64_t size)
{
}

#endif /* RENDER_CONTEXT_MEMORY_SOCKET */
