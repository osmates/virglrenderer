/*
 * Copyright 2021 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "proxy_socket.h"
#include "server/render_protocol.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define PROXY_SOCKET_MAX_FD_COUNT 8

#ifdef __APPLE__
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif /* MSG_CMSG_CLOEXEC */
#endif /* __APPLE__ */

/* this is only used when the render server is started on demand */
bool
proxy_socket_pair(int out_fds[static 2])
{
   int type = SOCK_SEQPACKET;
#ifdef __APPLE__
   type = SOCK_STREAM;
#endif
   int ret = socketpair(AF_UNIX, type, 0, out_fds);
   if (ret) {
      proxy_log("failed to create socket pair");
      return false;
   }

   return true;
}

bool
proxy_socket_is_valid(int fd)
{
   int type;
   socklen_t len = sizeof(type);
   if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len)) {
      proxy_log("fd %d err %s", fd, strerror(errno));
      return false;
   }
#ifdef __APPLE__
   return type == SOCK_STREAM;
#else
   return type == SOCK_SEQPACKET;
#endif
}

void
proxy_socket_init(struct proxy_socket *socket, int fd)
{
   assert(fd >= 0);
#ifdef __APPLE__
   /* macOS ignores MSG_DONTWAIT in a send */
   fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
#endif
   *socket = (struct proxy_socket){
      .fd = fd,
      .timeout_ms = PROXY_SOCKET_TIMEOUT_MS,
   };
}

void
proxy_socket_fini(struct proxy_socket *socket)
{
   close(socket->fd);
}

void
proxy_socket_shutdown(struct proxy_socket *socket)
{
   shutdown(socket->fd, SHUT_RDWR);
}

bool
proxy_socket_is_connected(const struct proxy_socket *socket)
{
   struct pollfd poll_fd = {
      .fd = socket->fd,
      /* macOS reports a hangup only when asked */
      .events = POLLHUP,
   };

   while (true) {
      const int ret = poll(&poll_fd, 1, 0);
      if (ret == 0) {
         return true;
      } else if (ret < 0) {
         if (errno == EINTR || errno == EAGAIN)
            continue;

         proxy_log("failed to poll socket");
         return false;
      }

      if (poll_fd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
         proxy_log("socket disconnected");
         return false;
      }

      return true;
   }
}

/* Until when a peer may keep a message waiting.  The clock stops while the
 * machine sleeps. */
static int64_t
proxy_socket_now_ms(void)
{
#ifdef __APPLE__
   const clockid_t clock = CLOCK_UPTIME_RAW;
#else
   const clockid_t clock = CLOCK_MONOTONIC;
#endif
   struct timespec ts;
   clock_gettime(clock, &ts);
   return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool
proxy_socket_wait(const struct proxy_socket *socket, short events, int64_t deadline)
{
   struct pollfd poll_fd = {
      .fd = socket->fd,
      .events = events,
   };

   while (true) {
      /* A worker that got no processor time looks once more past the deadline. */
      const int64_t left = deadline - proxy_socket_now_ms();
      const int ret = poll(&poll_fd, 1, left > 0 ? (int)left : 0);
      if (ret > 0)
         return true;
      if (!ret) {
         proxy_log("the render server kept a message waiting for %d ms",
                   socket->timeout_ms);
         return false;
      }
      if (errno != EINTR && errno != EAGAIN) {
         proxy_log("failed to poll socket: %s", strerror(errno));
         return false;
      }
   }
}

ssize_t
proxy_socket_recv(int fd,
                  void *data,
                  size_t size,
                  int flags,
                  int *fds,
                  int max_fd_count,
                  int *fd_count)
{
   /* The kernel installs every descriptor of a message, also those the buffer
    * has no room for, so it has room for the most a message carries. */
   union {
      struct cmsghdr header;
      char bytes[CMSG_SPACE(sizeof(int) * PROXY_SOCKET_MAX_RECEIVED_FD_COUNT)];
   } control;
   struct msghdr msg = {
      .msg_iov =
         &(struct iovec){
            .iov_base = data,
            .iov_len = size,
         },
      .msg_iovlen = 1,
      .msg_control = &control,
      .msg_controllen = sizeof(control),
   };

   ssize_t s = recvmsg(fd, &msg, flags | MSG_CMSG_CLOEXEC);
   if (s < 0)
      return s;

   for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg;
        cmsg = CMSG_NXTHDR(&msg, cmsg)) {
      if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
         continue;

      const char *cur = (const char *)CMSG_DATA(cmsg);
      const char *end = MIN2((const char *)cmsg + cmsg->cmsg_len,
                             control.bytes + msg.msg_controllen);
      for (; cur + sizeof(int) <= end; cur += sizeof(int)) {
         int received_fd;
         memcpy(&received_fd, cur, sizeof(int));
         if (*fd_count < max_fd_count)
            fds[*fd_count] = received_fd;
         else
            close(received_fd);
         (*fd_count)++;
      }
   }

   if (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) {
      errno = EMSGSIZE;
      s = -1;
   }
   return s;
}

/* Exactly size bytes, and no more descriptors than max_fd_count, or nothing. */
static bool
proxy_socket_receive_part(struct proxy_socket *socket,
                          void *data,
                          size_t size,
                          int64_t deadline,
                          int *fds,
                          int max_fd_count,
                          int *fd_count)
{
   char *cur = data;
   while (size) {
      if (!proxy_socket_wait(socket, POLLIN, deadline))
         return false;

      const ssize_t s = proxy_socket_recv(socket->fd, cur, size, MSG_DONTWAIT, fds,
                                          max_fd_count, fd_count);
      if (s < 0) {
         if (errno == EAGAIN || errno == EINTR)
            continue;

         proxy_log("failed to receive message: %s", strerror(errno));
         return false;
      }
      if (!s) {
         proxy_log("socket disconnected");
         return false;
      }
      if (*fd_count > max_fd_count) {
         proxy_log("failed to receive message: received %d fds, max %d", *fd_count,
                   max_fd_count);
         return false;
      }
#ifndef __APPLE__
      if ((size_t)s != size) {
         proxy_log("failed to receive message: incomplete");
         return false;
      }
#endif
      cur += s;
      size -= (size_t)s;
   }
   return true;
}

static bool
proxy_socket_receive_message(struct proxy_socket *socket,
                             void *data,
                             size_t size,
                             int *fds,
                             int max_fd_count,
                             int *fd_count)
{
   const int64_t deadline = proxy_socket_now_ms() + socket->timeout_ms;

#ifdef __APPLE__
   struct render_context_socket_header hdr;
   if (!proxy_socket_receive_part(socket, &hdr, sizeof(hdr), deadline, fds,
                                  max_fd_count, fd_count))
      return false;
   if (ntohl(hdr.length) != size) {
      proxy_log("failed to receive message: %u bytes where %zu are due",
                ntohl(hdr.length), size);
      return false;
   }
#endif

   return proxy_socket_receive_part(socket, data, size, deadline, fds, max_fd_count,
                                    fd_count);
}

static bool
proxy_socket_receive_reply_internal(struct proxy_socket *socket,
                                    void *data,
                                    size_t size,
                                    int *fds,
                                    int max_fd_count,
                                    int *out_fd_count)
{
   assert(data && size);

   int fd_count = 0;
   if (!proxy_socket_receive_message(socket, data, size, fds, max_fd_count, &fd_count)) {
      for (int i = 0; i < MIN2(fd_count, max_fd_count); i++)
         close(fds[i]);
      proxy_socket_shutdown(socket);
      return false;
   }

   if (out_fd_count)
      *out_fd_count = fd_count;

   return true;
}

bool
proxy_socket_receive_reply(struct proxy_socket *socket, void *data, size_t size)
{
   return proxy_socket_receive_reply_internal(socket, data, size, NULL, 0, NULL);
}

bool
proxy_socket_receive_reply_with_fds(struct proxy_socket *socket,
                                    void *data,
                                    size_t size,
                                    int *fds,
                                    int max_fd_count,
                                    int *out_fd_count)
{
   return proxy_socket_receive_reply_internal(socket, data, size, fds, max_fd_count,
                                              out_fd_count);
}

/* The descriptors go with the first byte. */
static bool
proxy_socket_send_part(struct proxy_socket *socket,
                       const void *data,
                       size_t size,
                       int64_t deadline,
                       const int *fds,
                       int fd_count)
{
   assert(fd_count <= PROXY_SOCKET_MAX_FD_COUNT);

   union {
      struct cmsghdr header;
      char bytes[CMSG_SPACE(sizeof(*fds) * PROXY_SOCKET_MAX_FD_COUNT)];
   } control = { 0 };
   struct iovec iov = {
      .iov_base = (void *)data,
      .iov_len = size,
   };
   struct msghdr msg = {
      .msg_iov = &iov,
      .msg_iovlen = 1,
   };
   if (fd_count) {
      msg.msg_control = &control;
      msg.msg_controllen = CMSG_SPACE(sizeof(*fds) * fd_count);

      struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
      cmsg->cmsg_level = SOL_SOCKET;
      cmsg->cmsg_type = SCM_RIGHTS;
      cmsg->cmsg_len = CMSG_LEN(sizeof(*fds) * fd_count);
      memcpy(CMSG_DATA(cmsg), fds, sizeof(*fds) * fd_count);
   }

   while (iov.iov_len) {
      if (!proxy_socket_wait(socket, POLLOUT, deadline))
         return false;

      const ssize_t s = sendmsg(socket->fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
      if (s < 0) {
         if (errno == EAGAIN || errno == EINTR)
            continue;

         proxy_log("failed to send message: %s", strerror(errno));
         return false;
      }

      iov.iov_base = (char *)iov.iov_base + s;
      iov.iov_len -= (size_t)s;
      msg.msg_control = NULL;
      msg.msg_controllen = 0;
   }
   return true;
}

static bool
proxy_socket_send_request_internal(struct proxy_socket *socket,
                                   const void *data,
                                   size_t size,
                                   const int *fds,
                                   int fd_count)
{
   assert(data && size);
   const int64_t deadline = proxy_socket_now_ms() + socket->timeout_ms;

#ifdef __APPLE__
   const struct render_context_socket_header hdr = { .length = htonl(size) };
   const bool ok =
      proxy_socket_send_part(socket, &hdr, sizeof(hdr), deadline, fds, fd_count) &&
      proxy_socket_send_part(socket, data, size, deadline, NULL, 0);
#else
   /* SOCK_SEQPACKET sends all of it or nothing */
   const bool ok = proxy_socket_send_part(socket, data, size, deadline, fds, fd_count);
#endif
   /* the peer would take what comes next for the rest of this message */
   if (!ok)
      proxy_socket_shutdown(socket);
   return ok;
}

bool
proxy_socket_send_request(struct proxy_socket *socket, const void *data, size_t size)
{
   return proxy_socket_send_request_internal(socket, data, size, NULL, 0);
}

bool
proxy_socket_send_request_with_fds(struct proxy_socket *socket,
                                   const void *data,
                                   size_t size,
                                   const int *fds,
                                   int fd_count)
{
   return proxy_socket_send_request_internal(socket, data, size, fds, fd_count);
}

bool
proxy_socket_send_record(struct proxy_socket *socket, const void *data, size_t size)
{
   const int64_t deadline = proxy_socket_now_ms() + socket->timeout_ms;
   const bool ok = proxy_socket_send_part(socket, data, size, deadline, NULL, 0);
   if (!ok)
      proxy_socket_shutdown(socket);
   return ok;
}
