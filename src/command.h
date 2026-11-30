// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// command.h -- run a shell command and capture merged stdout/stderr.
#pragma once

#include <atomic>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace tea {

struct CommandOptions {
  std::string command;
  std::string cwd;          // empty => inherit
  std::string tmp_dir;      // where the generated script file is written
  std::string shell;        // "cmd" | "powershell" | "pwsh" | "bash" | "sh" | "" => auto
  int timeout_ms = 180000;
  size_t max_output_bytes = 131072;
  bool utf8_console = true;
  /// Extra environment variables for the command (name, value), on top of the
  /// environment this process was started with. Written into the generated
  /// script, so it works the same in sh, cmd.exe and PowerShell.
  std::vector<std::pair<std::string, std::string>> env;
  /// Interrupt the command when this flag is set.
  ///
  /// The whole process group is killed (SIGTERM first, SIGKILL if the command
  /// does not go), so a command that spawned children does not leave them
  /// behind. The result then says `cancelled`: the command may have done half
  /// of its work, and whatever it wrote is still on disk.
  ///
  /// Null => the command runs to completion (or until the timeout).
  const std::atomic<bool>* cancel = nullptr;
};

struct CommandResult {
  bool ok = false;               // process started and produced a result
  bool timed_out = false;
  /// The command was interrupted (the cancel flag was set while it ran).
  bool cancelled = false;
  bool output_truncated = false;
  int exit_code = -1;
  std::string output;            // stdout + stderr, merged, UTF-8
  long long elapsed_ms = 0;
  std::string error;             // spawn/pipe level failure
  std::string shell_used;
};

CommandResult run_command(const CommandOptions& opts);

/// Platform default interactive shell: "cmd" on Windows, "sh" elsewhere.
std::string default_shell();

/// Directory suitable for short-lived scratch files (always exists).
std::string system_temp_dir();

}  // namespace tea
