// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// mem_tune.cpp -- see mem_tune.h.
#include "mem_tune.h"

#include <cstdlib>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace tea {

#if defined(__GLIBC__)
namespace {

/// See mem_tune.h: the cap that turns "every thread that once allocated" into
/// a bounded cost. glibc's default is 8 x cores, and each arena keeps its own
/// freed heap. 1 (all threads on the main arena) was chosen over 2: the two
/// measured the same steady RSS here, so memory-first picks the smaller one.
/// An operator who sets MALLOC_ARENA_MAX in the service file still wins.
constexpr int kArenaMax = 1;

/// The glibc default value, pinned so the dynamic adjustment stays off.
constexpr int kMmapThresholdBytes = 128 * 1024;

}  // namespace
#endif

void memory_tune_startup() {
#if defined(__GLIBC__)
  // An explicit MALLOC_ARENA_MAX from the service file is the operator's
  // call and wins: glibc has already read it, mallopt would overwrite it.
  if (std::getenv("MALLOC_ARENA_MAX") == nullptr) mallopt(M_ARENA_MAX, kArenaMax);
  mallopt(M_MMAP_THRESHOLD, kMmapThresholdBytes);
#endif
}

void memory_release_free() {
#if defined(__GLIBC__)
  malloc_trim(0);
#endif
}

}  // namespace tea
