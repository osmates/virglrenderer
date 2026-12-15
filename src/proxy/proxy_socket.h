/*
 * Copyright 2021 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef PROXY_SOCKET_H
#define PROXY_SOCKET_H

#include "proxy_common.h"

#include <sys/types.h>

/* The most descriptors a message carries: 254 on macOS, 253 on Linux. */
#define PROXY_SOCKET_MAX_RECEIVED_FD_COUNT 254

/* A context answers only after the commands queued before the request, which
 * takes seconds at worst on a busy machine. */
#define PROXY_SOCKET_TIMEOUT_MS 60000

struct proxy_socket {
   int fd;
   int timeout_ms;
};

/* One recvmsg from a peer that may be hostile.  The first max_fd_count
 * descriptors go to fds and the others are closed; *fd_count, which starts
 * at 0 and adds up over a message's parts, counts them all. */
ssize_t
proxy_socket_recv(int fd,
                  void *data,
                  size_t size,
                  int flags,
                  int *fds,
                  int max_fd_count,
                  int *fd_count);

bool
proxy_socket_pair(int out_fds[static 2]);

bool
proxy_socket_is_valid(int fd);

void
proxy_socket_init(struct proxy_socket *socket, int fd);

void
proxy_socket_fini(struct proxy_socket *socket);

void
proxy_socket_shutdown(struct proxy_socket *socket);

bool
proxy_socket_is_connected(const struct proxy_socket *socket);

bool
proxy_socket_receive_reply(struct proxy_socket *socket, void *data, size_t size);

bool
proxy_socket_receive_reply_with_fds(struct proxy_socket *socket,
                                    void *data,
                                    size_t size,
                                    int *fds,
                                    int max_fd_count,
                                    int *out_fd_count);

bool
proxy_socket_send_request(struct proxy_socket *socket, const void *data, size_t size);

/* With no header, for a socket whose peer reads records of one size. */
bool
proxy_socket_send_record(struct proxy_socket *socket, const void *data, size_t size);

bool
proxy_socket_send_request_with_fds(struct proxy_socket *socket,
                                   const void *data,
                                   size_t size,
                                   const int *fds,
                                   int fd_count);

#endif /* PROXY_SOCKET_H */
