// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// log_event_win32.cpp -- the Windows event log mirror.
//
// The events go into the "Application" group of the Event Viewer, which is
// where Windows itself puts the events of an application that never
// registered a source.  RegisterEventSourceW() hands out a handle for the
// source name without touching the registry, so this needs neither an
// administrator nor an installation step - see log_event.h for the details.
//
// What the operator gets: the source name ("tea_agent"), the level (the
// Level column), the event id and the text of the line - the text as the
// event's data, because a source without a message table has no description
// to render.  Registering a message table would need an administrator (the
// key lives under HKLM), so the text is where it can be read.
#ifdef _WIN32

#include "log_event.h"

#include <windows.h>

#include <mutex>
#include <string>
#include <vector>

#include "util.h"

namespace tea {
namespace {

/// The source name the events show up under.
const wchar_t* const kSourceName = L"tea_agent";

/// The event id per level.  There is no message table to look the id up in,
/// so the id is only a label - but a distinct one per level, so an operator
/// can filter the Application log by it.
DWORD event_id_for(LogLevel level) {
  switch (level) {
    case LogLevel::Error: return 3;
    case LogLevel::Warn: return 2;
    default: return 1;
  }
}

/// The Windows event type.  These are the values the "Level" column is
/// built from: error (1), warning (2), information (4).
WORD event_type_for(LogLevel level) {
  switch (level) {
    case LogLevel::Error: return EVENTLOG_ERROR_TYPE;
    case LogLevel::Warn: return EVENTLOG_WARNING_TYPE;
    default: return EVENTLOG_INFORMATION_TYPE;
  }
}

/// The level the mirror is set to.
LogLevel g_level = LogLevel::Warn;

/// The handle every thread reports through.
///
/// The classic API wants one handle per reporting thread, so it lives in a
/// thread_local: the first line a thread writes registers the source, and
/// the thread gives the handle back when it ends.
struct SourceHandle {
  HANDLE handle = nullptr;
  /// The registration failed once (no event log on this machine, or the
  /// service is not running).  Trying again on every single line would
  /// turn a permanent condition into a syscall per log line.
  bool failed = false;

  ~SourceHandle() {
    if (handle != nullptr) DeregisterEventSource(handle);
  }
};

thread_local SourceHandle g_source;

/// How many events this process may write per minute.
///
/// The Application log is a machine-wide resource with a size limit (20 MB
/// by default), and everything in it is older than everything else when it
/// fills up.  A log line per request would push other programs' events out
/// of the log, so the mirror keeps a lid on itself.  The lines it drops are
/// not lost - they are in the log file - but they are counted, and the count
/// is written into the next event that does get through.
const ULONGLONG kEventsPerMinute = 120;

/// The limiter's state is shared by every thread, so it gets a lock of
/// its own - the logger's lock is not held here (the event log write
/// happens outside it).
std::mutex g_limiter_mu;
ULONGLONG g_window_start = 0;
unsigned g_window_count = 0;
unsigned g_dropped = 0;

/// The longest line that goes into an event.
///
/// The event log refuses a very large event, and a line that long is not
/// worth the trouble anyway.
const size_t kMaxLineBytes = 4000;

/// Is there room for one more event this minute?
///
/// `dropped` says how many lines the limiter turned away since the last
/// event that got through - the count travels with that event, so the
/// operator sees that lines are missing instead of the lines just being
/// absent.
bool claim_slot(unsigned* dropped) {
  std::lock_guard<std::mutex> lock(g_limiter_mu);
  const ULONGLONG now = GetTickCount64();
  if (now - g_window_start >= 60000ULL) {
    g_window_start = now;
    g_window_count = 0;
  }
  if (g_window_count >= kEventsPerMinute) {
    ++g_dropped;
    return false;
  }
  ++g_window_count;
  *dropped = g_dropped;
  g_dropped = 0;
  return true;
}

}  // namespace

bool event_log_available() { return true; }

void event_log_set_level(LogLevel level) { g_level = level; }

LogLevel event_log_level() { return g_level; }

bool event_log_wants(LogLevel level) {
  if (g_level == LogLevel::Off) return false;
  return static_cast<int>(level) >= static_cast<int>(g_level);
}

void event_log_write(LogLevel level, const std::string& line) {
  if (!event_log_wants(level)) return;
  if (g_source.handle == nullptr) {
    if (g_source.failed) return;
    // Registering the source is what makes the events land in the
    // Application group.  It writes nothing to the registry, so it works
    // without an administrator.
    g_source.handle = RegisterEventSourceW(nullptr, kSourceName);
    if (g_source.handle == nullptr) {
      g_source.failed = true;
      return;
    }
  }
  unsigned dropped = 0;
  if (!claim_slot(&dropped)) return;

  std::string text = line;
  if (text.size() > kMaxLineBytes) {
    text.resize(kMaxLineBytes);
    text += " ...(cut)";
  }
  if (dropped > 0) {
    text += " [+";
    text += std::to_string(dropped);
    text += " line(s) not written: the event log rate limit]";
  }

  const std::wstring wide = utf8_to_wide(text);
  const wchar_t* strings[1] = {wide.c_str()};
  // The event id, the level and the text.  The user side is left out: the
  // event log service fills it in.
  ReportEventW(g_source.handle, event_type_for(level), 0, event_id_for(level), nullptr, 1, 0, strings,
               nullptr);
}

}  // namespace tea

#endif  // _WIN32
