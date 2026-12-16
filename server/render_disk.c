/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#include "render_disk.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <limits.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "c11/threads.h"

#define RENDER_DISK_LOOK_MS 250
#define RENDER_DISK_FALL (256ull << 20)
#define RENDER_DISK_MEASURE_MS 30000

struct render_disk_folders {
   char home[PATH_MAX];
   char cache[PATH_MAX];
   char user[PATH_MAX];
   char temp[PATH_MAX];
};

static bool
render_disk_ends_with(const char *path, const char *end)
{
   const size_t path_len = strlen(path);
   const size_t end_len = strlen(end);
   return path_len > end_len && !strcmp(path + path_len - end_len, end) &&
          path[path_len - end_len - 1] == '/';
}

static bool
render_disk_get_folder(int name, char *folder)
{
   const size_t len = confstr(name, folder, PATH_MAX);
   if (!len || len > PATH_MAX)
      return false;
   if (len > 2 && folder[len - 2] == '/')
      folder[len - 2] = '\0';
   return true;
}

/* Only a container's, where App Sandbox lets a program write: its home
 * …/Library/Containers/<id>/Data, and …/C/<id>, …/0/<id> and …/T/<id> in the
 * account's folder under /var/folders. */
static bool
render_disk_get_folders(struct render_disk_folders *folders)
{
   const char *home = getenv("HOME");
   const char *id = getenv("APP_SANDBOX_CONTAINER_ID");
   if (!home || !id || !*id || strchr(id, '/') ||
       strlcpy(folders->home, home, PATH_MAX) >= PATH_MAX ||
       !render_disk_get_folder(_CS_DARWIN_USER_CACHE_DIR, folders->cache) ||
       !render_disk_get_folder(_CS_DARWIN_USER_DIR, folders->user)) {
      render_log("not in a container of App Sandbox");
      return false;
   }

   char end[PATH_MAX];
   snprintf(end, sizeof(end), "Library/Containers/%s/Data", id);
   bool ok = render_disk_ends_with(folders->home, end);
   snprintf(end, sizeof(end), "C/%s", id);
   ok &= render_disk_ends_with(folders->cache, end);
   snprintf(end, sizeof(end), "0/%s", id);
   ok &= render_disk_ends_with(folders->user, end);
   if (!ok) {
      render_log("not in a container of App Sandbox");
      return false;
   }
   const size_t base_len = strlen(folders->user) - strlen(end);
   snprintf(folders->temp, sizeof(folders->temp), "%.*sT/%s", (int)base_len, folders->user, id);
   return true;
}

/* Visits every file under the folders, not following links. */
static bool
render_disk_walk(const struct render_disk_folders *folders, bool remove, uint64_t *out_size)
{
   char *const roots[] = { (char *)folders->home, (char *)folders->cache, (char *)folders->user,
                           (char *)folders->temp, NULL };
   FTS *fts = fts_open(roots, FTS_PHYSICAL | FTS_XDEV | FTS_NOCHDIR, NULL);
   if (!fts)
      return false;

   bool ok = true;
   uint64_t size = 0;
   while (true) {
      errno = 0;
      FTSENT *ent = fts_read(fts);
      if (!ent) {
         ok &= !errno;
         break;
      }
      switch (ent->fts_info) {
      case FTS_D:
      case FTS_DP:
      case FTS_SL:
      case FTS_SLNONE:
         break;
      case FTS_DNR:
      case FTS_ERR:
      case FTS_NS:
         /* a root the container doesn't have yet */
         ok &= ent->fts_level == FTS_ROOTLEVEL && ent->fts_errno == ENOENT;
         break;
      default:
         size += (uint64_t)ent->fts_statp->st_blocks * 512;
         if (remove && unlink(ent->fts_accpath) && errno != ENOENT)
            ok = false;
         break;
      }
   }
   fts_close(fts);
   if (out_size)
      *out_size = size;
   return ok;
}

/* cfprefsd keeps a domain's values in memory after its file went. */
static void
render_disk_forget_preferences(const struct render_disk_folders *folders)
{
   char path[PATH_MAX];
   snprintf(path, sizeof(path), "%s/Library/Preferences", folders->home);
   DIR *dir = opendir(path);
   if (!dir)
      return;

   struct dirent *ent;
   while ((ent = readdir(dir))) {
      const size_t len = strlen(ent->d_name);
      if (len <= 6 || strcmp(ent->d_name + len - 6, ".plist"))
         continue;
      CFStringRef name = CFStringCreateWithBytes(NULL, (const UInt8 *)ent->d_name, len - 6,
                                                 kCFStringEncodingUTF8, false);
      if (!name)
         continue;
      CFStringRef domain = CFEqual(name, CFSTR(".GlobalPreferences"))
                              ? kCFPreferencesAnyApplication
                              : name;
      CFStringRef hosts[] = { kCFPreferencesAnyHost, kCFPreferencesCurrentHost };
      for (size_t i = 0; i < ARRAY_SIZE(hosts); i++) {
         CFArrayRef keys = CFPreferencesCopyKeyList(domain, kCFPreferencesCurrentUser, hosts[i]);
         if (keys) {
            CFPreferencesSetMultiple(NULL, keys, domain, kCFPreferencesCurrentUser, hosts[i]);
            CFRelease(keys);
         }
         CFPreferencesSynchronize(domain, kCFPreferencesCurrentUser, hosts[i]);
      }
      CFRelease(name);
   }
   closedir(dir);
}

bool
render_disk_empty(void)
{
   struct render_disk_folders folders;
   if (!render_disk_get_folders(&folders))
      return false;

   render_disk_forget_preferences(&folders);
   if (!render_disk_walk(&folders, true, NULL)) {
      render_log("failed to empty the container: %s", strerror(errno));
      return false;
   }
   return true;
}

uint64_t
render_disk_size(void)
{
   struct render_disk_folders folders;
   uint64_t size;
   if (!render_disk_get_folders(&folders) || !render_disk_walk(&folders, false, &size))
      return UINT64_MAX;
   return size;
}

struct render_disk_watch {
   uint64_t limit;
   char home[PATH_MAX];
   int fd;
};

static uint64_t
render_disk_free(const char *path)
{
   struct statfs st;
   return statfs(path, &st) ? 0 : (uint64_t)st.f_bavail * st.f_bsize;
}

static int64_t
render_disk_now_ms(void)
{
   return (int64_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000);
}

static int
render_disk_watch_thread(void *arg)
{
   struct render_disk_watch *watch = arg;
   uint64_t last_free = render_disk_free(watch->home);
   int64_t last_measure = render_disk_now_ms();

   while (true) {
      thrd_sleep(&(struct timespec){ .tv_nsec = RENDER_DISK_LOOK_MS * 1000000 }, NULL);
      const uint64_t free = render_disk_free(watch->home);
      const int64_t now = render_disk_now_ms();
      if (free + RENDER_DISK_FALL > last_free && now - last_measure < RENDER_DISK_MEASURE_MS)
         continue;

      last_measure = now;
      const uint64_t size = render_disk_size();
      if (size != UINT64_MAX && size > watch->limit) {
         if (write(watch->fd, "", 1) < 0 && errno != EAGAIN)
            break;
      }
      last_free = render_disk_free(watch->home);
   }
   return 0;
}

int
render_disk_watch(uint64_t limit)
{
   struct render_disk_folders folders;
   if (!render_disk_get_folders(&folders))
      return -1;

   struct render_disk_watch *watch = calloc(1, sizeof(*watch));
   int fds[2];
   if (!watch || pipe(fds)) {
      free(watch);
      return -1;
   }
   for (int i = 0; i < 2; i++)
      fcntl(fds[i], F_SETFD, FD_CLOEXEC);
   fcntl(fds[1], F_SETFL, O_NONBLOCK);
   watch->limit = limit;
   watch->fd = fds[1];
   memcpy(watch->home, folders.home, sizeof(watch->home));

   thrd_t thread;
   if (thrd_create(&thread, render_disk_watch_thread, watch) != thrd_success) {
      close(fds[0]);
      close(fds[1]);
      free(watch);
      return -1;
   }
   /* it lives as long as the server */
   thrd_detach(thread);
   return fds[0];
}
