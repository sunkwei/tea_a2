// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// log_event.h -- the Windows event log mirror.
//
// On Windows the same lines also go into the Event Viewer's "Application"
// group, so an operator sees them without opening a terminal - and Windows'
// own tools (the event log, a SIEM collector, Task Scheduler) can watch them.
//
// There is no installation step and no administrator right involved:
// RegisterEventSourceW() hands out a handle for a source that was never
// registered, and the event log service puts the events of an unknown source
// into the Application log anyway (MS-EVEN 3.1.1.3: "If a client attempts
// to register an event source that does not exist in the registry under any
// of the event logs, the event log service still allows the client to
// succeed and writes these events to the application event log").
//
// What that costs is the message table: a registered source points at one,
// and without it the "Description" column stays empty and the text is only
// in the event's data.  Registering the source needs an administrator (the
// key lives under HKLM), which this program does not have - so the text is
// written as the event's data and read from there.
#pragma once

#include <string>

#include "log.h"

namespace tea {

/// Can this build write to the event log at all?  True on Windows, false
/// everywhere else (where the calls below do nothing).
bool event_log_available();

/// The lowest level that is mirrored into the event log.  LogLevel::Off
/// switches the mirror off.  The default is LogLevel::Warn: the event log is
/// a machine-wide resource of a limited size, and the file log keeps the
/// whole story.
void event_log_set_level(LogLevel level);

/// The level the mirror is set to.
LogLevel event_log_level();

/// Would a line of this level be mirrored?
bool event_log_wants(LogLevel level);

/// Write one line into the Application group.  `line` is the whole line as
/// it goes into the log file (timestamp, level, tag, message), because the
/// event log has no message table to put the parts into.
void event_log_write(LogLevel level, const std::string& line);

}  // namespace tea
