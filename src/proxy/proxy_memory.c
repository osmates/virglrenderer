/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
/* the kernel's list, whose name util/list.h takes */
#undef LIST_ENTRY
#endif

#include "proxy_memory.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include "server/render_protocol.h"
#include "util/anon_file.h"
#include "util/os_misc.h"
#include "util/u_math.h"
#include "util/u_thread.h"

/* A freed object's memory lives until the proxy looks, so it looks once the
 * context has been quiet for a moment, or has freed this many. */
#define PROXY_MEMORY_QUIET_MS 10
#define PROXY_MEMORY_RELEASES 64

struct proxy_memory_object {
   struct list_head head;
   int fd;
   uint64_t size;
   /* the references to its memory while only the proxy has it */
   uint32_t references;
};

static struct {
   mtx_t mutex;
   bool initialized;
   struct list_head channels;
   /* objects of ended contexts that someone still has */
   struct proxy_memory_objects left;
   /* of all objects */
   uint32_t count;
   uint64_t bytes;
   uint64_t limit;
   /* what the contexts hold besides shared memory */
   uint64_t counted;
} memory = { .mutex = _MTX_INITIALIZER_NP };

static void
proxy_memory_lock(void)
{
   mtx_lock(&memory.mutex);
   if (!memory.initialized) {
      list_inithead(&memory.channels);
      list_inithead(&memory.left.list);
      memory.initialized = true;
   }
}

static void
proxy_memory_unlock(void)
{
   mtx_unlock(&memory.mutex);
}

void
proxy_memory_set_limit(uint64_t limit)
{
   proxy_memory_lock();
   memory.limit = limit;
   proxy_memory_unlock();
}

uint64_t
proxy_memory_get_limit(void)
{
   proxy_memory_lock();
   const uint64_t limit = memory.limit;
   proxy_memory_unlock();
   return limit;
}

#ifdef __APPLE__

/* The most references any part of the object's memory has, 0 if that can't be told. */
static uint32_t
proxy_memory_object_references(int fd, uint64_t size)
{
   void *map = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
   if (map == MAP_FAILED)
      return 0;

   const mach_vm_address_t end = (mach_vm_address_t)(uintptr_t)map + size;
   mach_vm_address_t address = (mach_vm_address_t)(uintptr_t)map;
   uint32_t references = 0;
   while (address < end) {
      mach_vm_size_t region = 0;
      natural_t depth = 0;
      vm_region_submap_info_data_64_t info;
      mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
      if (mach_vm_region_recurse(mach_task_self(), &address, &region, &depth,
                                 (vm_region_recurse_info_t)&info, &count) != KERN_SUCCESS ||
          address >= end || !region) {
         references = 0;
         break;
      }
      references = MAX2(references, info.ref_count);
      address += region;
   }

   munmap(map, size);
   return references;
}

/* Whether anyone else has a descriptor of it, also one in a message, or its memory mapped. */
static bool
proxy_memory_object_is_held(const struct proxy_memory_object *object)
{
   struct pshm_fdinfo info;
   if (proc_pidfdinfo(getpid(), object->fd, PROC_PIDFDPSHMINFO, &info, sizeof(info)) != sizeof(info) ||
       info.pfi.fi_status & PROC_FP_SHARED)
      return true;
   const uint32_t references = proxy_memory_object_references(object->fd, object->size);
   return !references || references > object->references;
}

#else /* __APPLE__ */

static uint32_t
proxy_memory_object_references(UNUSED int fd, UNUSED uint64_t size)
{
   return 1;
}

static bool
proxy_memory_object_is_held(UNUSED const struct proxy_memory_object *object)
{
   return true;
}

#endif /* __APPLE__ */

/* Drops the objects nobody else has. */
static void
proxy_memory_sweep_locked(struct proxy_memory_objects *objects)
{
   list_for_each_entry_safe (struct proxy_memory_object, object, &objects->list, head) {
      if (proxy_memory_object_is_held(object))
         continue;
      objects->count--;
      objects->bytes -= object->size;
      memory.count--;
      memory.bytes -= object->size;
      close(object->fd);
      list_del(&object->head);
      free(object);
   }
}

static void
proxy_memory_sweep_all_locked(void)
{
   list_for_each_entry (struct proxy_memory, mem, &memory.channels, head)
      proxy_memory_sweep_locked(&mem->objects);
   proxy_memory_sweep_locked(&memory.left);
}

static void
proxy_memory_sweep(struct proxy_memory *mem)
{
   proxy_memory_lock();
   proxy_memory_sweep_locked(&mem->objects);
   proxy_memory_unlock();
   mem->releases = 0;
}

uint64_t
proxy_memory_count(struct virgl_renderer_context_memory *contexts, uint32_t count)
{
   proxy_memory_lock();
   proxy_memory_sweep_all_locked();

   memory.counted = 0;
   for (uint32_t i = 0; i < count; i++) {
      contexts[i].shared = 0;
      list_for_each_entry (struct proxy_memory, mem, &memory.channels, head) {
         if (mem->pid && mem->pid == contexts[i].pid)
            contexts[i].shared += mem->objects.bytes;
      }
      memory.counted += MIN2(contexts[i].own, UINT64_MAX - memory.counted);
   }

   const uint64_t bytes = memory.bytes;
   proxy_memory_unlock();
   return bytes;
}

/* An object takes one of this process's descriptors, and more where the guest maps it. */
static uint32_t
proxy_memory_max_count(void)
{
   struct rlimit files;
   if (getrlimit(RLIMIT_NOFILE, &files))
      return 64;
   return (uint32_t)CLAMP(files.rlim_cur / 4, 64, 16384);
}

static uint64_t
proxy_memory_free_locked(void)
{
   const uint64_t room = memory.counted < memory.limit ? memory.limit - memory.counted : 0;
   return memory.bytes < room ? room - memory.bytes : 0;
}

/* One context leaves the others half of the objects. */
static bool
proxy_memory_fits_locked(const struct proxy_memory *mem, uint64_t size)
{
   const uint32_t max_count = proxy_memory_max_count();
   return size <= proxy_memory_free_locked() && memory.count < max_count &&
          mem->objects.count < max_count / 2;
}

static int
proxy_memory_allocate(struct proxy_memory *mem, uint64_t size)
{
   struct proxy_memory_object *object = calloc(1, sizeof(*object));
   if (!object)
      return -1;

   proxy_memory_lock();
   if (!proxy_memory_fits_locked(mem, size))
      proxy_memory_sweep_all_locked();
   const bool fits = proxy_memory_fits_locked(mem, size);
   const uint64_t counted = memory.counted, bytes = memory.bytes, limit = memory.limit;
   const uint32_t count = memory.count;
   if (fits) {
      memory.count++;
      memory.bytes += size;
   }
   proxy_memory_unlock();

   if (!fits) {
      virgl_warn("refused process %d %" PRIu64 " bytes of shared memory: the contexts hold %" PRIu64
                 " MiB and %" PRIu64 " MiB in %u shared objects, and may hold %" PRIu64 " MiB\n",
                 (int)mem->pid, size, counted >> 20, bytes >> 20, count, limit >> 20);
      free(object);
      return -1;
   }

   object->size = size;
   object->fd = os_create_anonymous_file(size, "virgl-mem");
   if (object->fd >= 0)
      object->references = proxy_memory_object_references(object->fd, size);
   if (!object->references) {
      proxy_log("failed to create %" PRIu64 " bytes of shared memory", size);
      if (object->fd >= 0)
         close(object->fd);
      free(object);
      proxy_memory_lock();
      memory.count--;
      memory.bytes -= size;
      proxy_memory_unlock();
      return -1;
   }

   /* A descriptor in the reply, which counts from here until the context closes it. */
   const int fd = fcntl(object->fd, F_DUPFD_CLOEXEC, 0);
   proxy_memory_lock();
   list_addtail(&object->head, &mem->objects.list);
   mem->objects.count++;
   mem->objects.bytes += size;
   proxy_memory_unlock();
   return fd;
}

/* What is free, shared between the contexts that ask. */
static uint64_t
proxy_memory_share(struct proxy_memory *mem)
{
   proxy_memory_lock();
   mem->shares = true;
   uint32_t count = 0;
   list_for_each_entry (struct proxy_memory, other, &memory.channels, head)
      count += other->shares;
   const uint64_t share = proxy_memory_free_locked() / MAX2(count, 1);
   proxy_memory_unlock();
   return share;
}

/* Waits in poll, as macOS can lose the wakeup of a shutdown for a thread that is
 * about to sleep in recvmsg. */
static int
proxy_memory_wait(struct proxy_memory *mem, short events, int timeout)
{
   struct pollfd poll_fd = { .fd = mem->fd, .events = events };
   int ret;
   do {
      ret = poll(&poll_fd, 1, timeout);
   } while (ret < 0 && (errno == EINTR || errno == EAGAIN));
   return ret;
}

static bool
proxy_memory_reply(struct proxy_memory *mem, const struct render_memory_reply *reply, int fd)
{
   union {
      struct cmsghdr header;
      char bytes[CMSG_SPACE(sizeof(int))];
   } control = { 0 };
   struct msghdr msg = {
      .msg_iov = &(struct iovec){ .iov_base = (void *)reply, .iov_len = sizeof(*reply) },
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
      if (proxy_memory_wait(mem, POLLOUT, -1) <= 0)
         return false;
      s = sendmsg(mem->fd, &msg, MSG_NOSIGNAL);
   } while (s < 0 && (errno == EINTR || errno == EAGAIN));
   return s == sizeof(*reply);
}

static bool
proxy_memory_receive(struct proxy_memory *mem, struct render_memory_request *req)
{
   char *cur = (char *)req;
   size_t left = sizeof(*req);
   while (left) {
      const bool quiet = mem->releases && left == sizeof(*req);
      const int ready = proxy_memory_wait(mem, POLLIN, quiet ? PROXY_MEMORY_QUIET_MS : -1);
      if (ready < 0)
         return false;
      if (!ready) {
         proxy_memory_sweep(mem);
         continue;
      }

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

   switch (req.op) {
   case RENDER_MEMORY_OP_ALLOCATE: {
      /* the kernel rounds an object up to whole pages */
      const uint64_t page_size = getpagesize();
      const bool fits = req.size && req.size <= INT64_MAX - page_size;
      const int fd = fits ? proxy_memory_allocate(mem, align64(req.size, page_size)) : -1;
      const struct render_memory_reply reply = { .ok = fd >= 0 };
      const bool ok = proxy_memory_reply(mem, &reply, fd);
      if (fd >= 0)
         close(fd);
      return ok;
   }
   case RENDER_MEMORY_OP_RELEASE:
      if (++mem->releases >= PROXY_MEMORY_RELEASES)
         proxy_memory_sweep(mem);
      return true;
   case RENDER_MEMORY_OP_SHARE: {
      const struct render_memory_reply reply = { .ok = true, .share = proxy_memory_share(mem) };
      return proxy_memory_reply(mem, &reply, -1);
   }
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
proxy_memory_init(struct proxy_memory *mem, pid_t pid, int *out_context_fd)
{
   uint64_t physical;
   if (!proxy_memory_get_limit()) {
      if (!os_get_total_physical_memory(&physical))
         return false;
      proxy_memory_set_limit(physical);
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
   mem->releases = 0;
   mem->pid = pid;
   mem->shares = false;
   mem->objects = (struct proxy_memory_objects){ 0 };
   list_inithead(&mem->objects.list);
   proxy_memory_lock();
   list_addtail(&mem->head, &memory.channels);
   proxy_memory_unlock();
   if (thrd_create(&mem->thread, proxy_memory_thread, mem) != thrd_success) {
      proxy_log("failed to create a memory thread");
      proxy_memory_lock();
      list_del(&mem->head);
      proxy_memory_unlock();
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

   proxy_memory_lock();
   proxy_memory_sweep_locked(&mem->objects);
   list_splicetail(&mem->objects.list, &memory.left.list);
   memory.left.count += mem->objects.count;
   memory.left.bytes += mem->objects.bytes;
   list_del(&mem->head);
   proxy_memory_unlock();
}
