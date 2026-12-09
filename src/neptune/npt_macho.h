/*
 * Copyright 2026 Ngo Quoc Dat
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_MACHO_H
#define NPT_MACHO_H

#include <stdbool.h>

/* Whether the Mach-O library at `path`, or its slice for this process's
 * architecture, exports `symbol` (with its leading underscore), read from
 * its export trie without loading it. */
bool
npt_macho_exports(const char *path, const char *symbol);

#endif /* NPT_MACHO_H */
