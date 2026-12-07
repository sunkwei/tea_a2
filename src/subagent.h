// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// subagent.h -- the kernel's subagent pool.
//
// A turn that is too big for one agent can hand it to a pool of subagents:
// the model decides (it has the whole conversation), this file does the rest
// - plan, dispatch, run the children in parallel, collect, merge.
//
// See docs/multi_agent.md §12 for the design and the rules it follows.
#pragma once

#include <nlohmann/json.hpp>

#include "tools.h"

namespace tea {

/// One subtask of a delegation.
///
/// A subtask is **closed**: its prompt says what to do, where and what a
/// finished result looks like, so the subagent does not need the
/// conversation it was split out of.
struct SubagentTask {
  std::string title;
  std::string prompt;
  /// "ro" = reads only (it may run beside other read-only subtasks).
  /// "rw" = writes files or runs commands that change something (it runs
  /// alone). The default is "rw": a read-only job marked "rw" only costs a
  /// slot, a writing job marked "ro" cannot write.
  std::string mode;
};

/// What one child turn came back with.
struct SubagentOutcome {
  bool started = false;
  bool ok = false;
  bool cancelled = false;
  /// The child's final answer.
  std::string content;
  std::string error;
  std::string stop_reason;
  /// The child's own session (its transcript and trajectory live there).
  std::string session_id;
  /// Files the child produced, relative to the workspace root.
  std::vector<std::string> artifacts;
  long long elapsed_ms = 0;
  int iterations = 0;
  /// What this subtask's own model calls cost. The parent's ceiling has to
  /// see it: a turn that buys itself a hundred model calls through the pool
  /// must not look cheap.
  long long prompt_tokens = 0;
  long long completion_tokens = 0;
  long long total_tokens = 0;
};

/// The `toolkit_subagent` tool: plan (unless the caller already split the
/// task), dispatch the subtasks to the pool, collect and merge their results.
///
/// `ctx.turn_options`, `ctx.emit` and `ctx.agent` come from the turn that
/// called the tool; without them the tool refuses (there is no turn to run
/// children in).
ToolResult tool_subagent(const nlohmann::json& arguments, const ToolContext& ctx);

}  // namespace tea
