/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#include "npt_macho.h"

#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__aarch64__)
#define NPT_MACHO_CPU_TYPE CPU_TYPE_ARM64
#elif defined(__x86_64__)
#define NPT_MACHO_CPU_TYPE CPU_TYPE_X86_64
#else
#error "no Mach-O CPU type for this architecture"
#endif

#define NPT_MACHO_MAX_FAT_ARCHS 64u
#define NPT_MACHO_MAX_COMMANDS (1u << 20)
#define NPT_MACHO_MAX_TRIE (16u << 20)

static bool
npt_macho_read(int fd, void *data, size_t size, uint64_t offset)
{
   uint8_t *cur = data;
   while (size) {
      const ssize_t n = pread(fd, cur, size, (off_t)offset);
      if (n < 0 && errno == EINTR)
         continue;
      if (n <= 0)
         return false;
      cur += n;
      size -= (size_t)n;
      offset += (uint64_t)n;
   }
   return true;
}

/* Where this architecture's slice starts: 0 in a thin file. */
static bool
npt_macho_slice(int fd, uint64_t *offset)
{
   struct fat_header fat;
   if (!npt_macho_read(fd, &fat, sizeof(fat), 0))
      return false;

   const uint32_t magic = OSSwapBigToHostInt32(fat.magic);
   if (magic != FAT_MAGIC && magic != FAT_MAGIC_64) {
      *offset = 0;
      return true;
   }

   const uint32_t count = OSSwapBigToHostInt32(fat.nfat_arch);
   if (count > NPT_MACHO_MAX_FAT_ARCHS)
      return false;
   for (uint32_t i = 0; i < count; i++) {
      cpu_type_t type;
      uint64_t slice;
      if (magic == FAT_MAGIC_64) {
         struct fat_arch_64 arch;
         if (!npt_macho_read(fd, &arch, sizeof(arch),
                             sizeof(fat) + (uint64_t)i * sizeof(arch)))
            return false;
         type = (cpu_type_t)OSSwapBigToHostInt32((uint32_t)arch.cputype);
         slice = OSSwapBigToHostInt64(arch.offset);
      } else {
         struct fat_arch arch;
         if (!npt_macho_read(fd, &arch, sizeof(arch),
                             sizeof(fat) + (uint64_t)i * sizeof(arch)))
            return false;
         type = (cpu_type_t)OSSwapBigToHostInt32((uint32_t)arch.cputype);
         slice = OSSwapBigToHostInt32(arch.offset);
      }
      if (type == NPT_MACHO_CPU_TYPE) {
         *offset = slice;
         return true;
      }
   }
   return false;
}

static bool
npt_macho_uleb128(const uint8_t **cur, const uint8_t *end, uint64_t *value)
{
   uint64_t result = 0;
   for (unsigned shift = 0; *cur < end && shift < 64; shift += 7) {
      const uint8_t byte = *(*cur)++;
      result |= (uint64_t)(byte & 0x7f) << shift;
      if (!(byte & 0x80)) {
         *value = result;
         return true;
      }
   }
   return false;
}

/* dyld's export trie: a node is its terminal size, its export info when that
 * is not 0, a child count, and per child the edge's label, which the name
 * continues with, and the child's offset. */
static bool
npt_macho_trie_has(const uint8_t *trie, size_t size, const char *name)
{
   const uint8_t *end = trie + size;
   uint64_t node = 0;

   /* Every edge takes a character, so a walk longer than the name loops. */
   for (size_t steps = strlen(name) + 1; steps; steps--) {
      if (node >= size)
         return false;
      const uint8_t *cur = trie + node;
      uint64_t terminal;
      if (!npt_macho_uleb128(&cur, end, &terminal) ||
          terminal >= (uint64_t)(end - cur))
         return false;
      if (!*name)
         return terminal != 0;
      cur += terminal;

      uint8_t children = *cur++;
      bool next = false;
      while (children-- && !next) {
         const uint8_t *label = cur;
         const uint8_t *nul = memchr(label, 0, (size_t)(end - label));
         if (!nul)
            return false;
         cur = nul + 1;
         uint64_t child;
         if (!npt_macho_uleb128(&cur, end, &child))
            return false;
         const size_t length = (size_t)(nul - label);
         if (length && !strncmp((const char *)label, name, length)) {
            name += length;
            node = child;
            next = true;
         }
      }
      if (!next)
         return false;
   }
   return false;
}

/* The export trie's place in the slice, from LC_DYLD_EXPORTS_TRIE or the
 * older LC_DYLD_INFO. */
static bool
npt_macho_find_trie(const uint8_t *commands, uint32_t size, uint32_t count,
                    uint32_t *offset, uint32_t *length)
{
   const uint8_t *cur = commands;
   const uint8_t *end = commands + size;
   *length = 0;
   for (uint32_t i = 0; i < count; i++) {
      struct load_command command;
      if ((size_t)(end - cur) < sizeof(command))
         return false;
      memcpy(&command, cur, sizeof(command));
      if (command.cmdsize < sizeof(command) || command.cmdsize > (size_t)(end - cur))
         return false;
      if (command.cmd == LC_DYLD_EXPORTS_TRIE &&
          command.cmdsize >= sizeof(struct linkedit_data_command)) {
         struct linkedit_data_command data;
         memcpy(&data, cur, sizeof(data));
         *offset = data.dataoff;
         *length = data.datasize;
      } else if ((command.cmd == LC_DYLD_INFO || command.cmd == LC_DYLD_INFO_ONLY) &&
                 command.cmdsize >= sizeof(struct dyld_info_command)) {
         struct dyld_info_command info;
         memcpy(&info, cur, sizeof(info));
         *offset = info.export_off;
         *length = info.export_size;
      }
      cur += command.cmdsize;
   }
   return *length && *length <= NPT_MACHO_MAX_TRIE;
}

static bool
npt_macho_slice_exports(int fd, uint64_t slice, const char *symbol)
{
   struct mach_header_64 header;
   if (!npt_macho_read(fd, &header, sizeof(header), slice) ||
       header.magic != MH_MAGIC_64 || header.cputype != NPT_MACHO_CPU_TYPE ||
       (header.filetype != MH_DYLIB && header.filetype != MH_BUNDLE) ||
       header.sizeofcmds > NPT_MACHO_MAX_COMMANDS)
      return false;

   uint8_t *commands = malloc(header.sizeofcmds);
   if (!commands)
      return false;
   uint32_t offset, length;
   const bool has_trie =
      npt_macho_read(fd, commands, header.sizeofcmds, slice + sizeof(header)) &&
      npt_macho_find_trie(commands, header.sizeofcmds, header.ncmds, &offset, &length);
   free(commands);
   if (!has_trie)
      return false;

   uint8_t *trie = malloc(length);
   if (!trie)
      return false;
   const bool found = npt_macho_read(fd, trie, length, slice + offset) &&
                      npt_macho_trie_has(trie, length, symbol);
   free(trie);
   return found;
}

bool
npt_macho_exports(const char *path, const char *symbol)
{
   const int fd = open(path, O_RDONLY | O_CLOEXEC);
   if (fd < 0)
      return false;

   uint64_t slice;
   const bool found =
      npt_macho_slice(fd, &slice) && npt_macho_slice_exports(fd, slice, symbol);
   close(fd);
   return found;
}
