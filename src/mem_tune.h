// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// mem_tune.h -- allocator settings for a long-running server on a memory-tight
// box (embedded boards). Everything is a no-op where glibc's malloc is not the
// allocator (Windows, musl, bionic).
//
// Priority here is memory over speed: the settings below cost a little time
// (one arena lock, more mmap/munmap, a trim after work) and save RSS.
#pragma once

namespace tea {

/// Apply the process-wide allocator settings. Call once, first thing in main,
/// before any thread starts.
///
/// On glibc this pins two knobs the default policy gets wrong for us:
///   * M_ARENA_MAX = 1: a per-thread arena keeps its freed chunks until the
///     process exits. Measured on an 8-thread burst of small allocations:
///     43 MB of freed heap stayed resident with the default (8 x cores) cap,
///     2 MB with the arenas capped (1 and 2 measured the same steady RSS).
///   * M_MMAP_THRESHOLD = 128 KiB: a big buffer is mmap()ed and returned on
///     free. Pinning the value also stops glibc's dynamic threshold from
///     creeping up to 32 MB after the first big free (after which big
///     buffers stay in a heap again).
void memory_tune_startup();

/// Give the free heap pages back to the OS (glibc: malloc_trim(0)).
///
/// Cheap (measured ~0.1 us on an idle heap) and safe from any thread, but the
/// pages of an arena come back most reliably when the thread that made the
/// allocation calls it - so the server calls this where the big buffers die
/// (after an HTTP answer, after a turn iteration, after a recovery scan)
/// instead of from a timer.
void memory_release_free();

}  // namespace tea
