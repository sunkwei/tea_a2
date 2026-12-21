// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// log_event_posix.cpp -- the event log mirror, where there is no event log.
//
// The mirror is a Windows feature: the other platforms have their own
// logging (systemd on Linux, the console on macOS) and nothing to write
// into.  The calls are still there so the caller does not have to care.
#include "log_event.h"

namespace tea {

bool event_log_available() { return false; }

void event_log_set_level(LogLevel level) { (void)level; }

LogLevel event_log_level() { return LogLevel::Off; }

bool event_log_wants(LogLevel level) {
  (void)level;
  return false;
}

void event_log_write(LogLevel level, const std::string& line) {
  (void)level;
  (void)line;
}

}  // namespace tea
