// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// trajectory.h -- the structured, machine-readable record of ONE agent turn.
//
// A trajectory answers "what did the agent actually do this turn?" without
// replaying the chat transcript: which model iterations ran, which tools were
// called with which arguments and what came back, how much was compacted, and
// which files the tools actually touched. The operator of an embedded device
// that is driven by a larger agent over HTTP needs that audit trail.
//
// Storage: one JSONL file per session,
//
//     <workspace>/.tea_agent_run/trajectories/<session_id>.jsonl
//
// one line per turn. A turn's line is written when the turn starts and rewritten
// in place after every step (same byte offset, then truncate), so a process that
// is killed mid-turn still leaves the last complete snapshot on flash. Readers
// must therefore tolerate a torn trailing line and take the LAST record for a
// given turn_id (see load_trajectories()).
//
// The format is append-only in spirit: lines are ordered oldest -> newest, and
// retention (trajectory_max_turns / trajectory_max_bytes) drops whole lines from
// the head, logging what it pruned.
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "config.h"
#include "llm.h"
#include "message.h"
#include "tools.h"

namespace tea {

class Workspace;

/// Hard bounds applied to a trajectory. Embedded devices have very little flash,
/// so both the per-step body and the whole per-session file are capped.
struct TrajectoryLimits {
  bool enabled = true;
  long long step_max_bytes = 8192;
  int max_turns = 200;
  long long max_bytes = 8ll * 1024ll * 1024ll;
};

/// Read the trajectory knobs from a workspace's effective settings.
TrajectoryLimits trajectory_limits_from_settings(const Settings& settings);

/// `<run_dir>/trajectories/<session_id>.jsonl`.
std::string trajectory_file_path(const std::string& run_dir, const std::string& session_id);

/// True when `id` is usable as a file name (and therefore as a route parameter):
/// [A-Za-z0-9_-]{1,128}. Rejects "." / ".." / separators, which is what keeps the
/// trajectory routes inside the workspace.
bool trajectory_id_is_safe(const std::string& id);

/// Load one JSONL file as turn objects, newest first. Records are de-duplicated
/// by turn_id (last one wins, which is the in-place-updated line), and a torn or
/// otherwise unparsable line is skipped rather than failing the whole file.
bool load_trajectories(const std::string& path, std::vector<nlohmann::json>* out,
                       std::string* err);

/// One turn as the trajectory recorded it: when it ran and how it ended.
/// Only the fields the export needs - a trajectory line also carries every
/// tool output, which is megabytes.
struct TrajectoryTurn {
  std::string turn_id;
  std::string started_at;   // ISO8601, millisecond precision
  std::string finished_at;  // empty when the turn never finished
  bool cancelled = false;   // the user stopped it
  bool partial = false;     // it never wrote its final line
  /// Why the turn ended: "" (the model finished), "budget" (a ceiling was
  /// reached), "cancelled", "repeated_output". A turn that was cut off is
  /// not a turn that finished its work, and a reader has to be able to tell
  /// the two apart without parsing the whole record.
  std::string stop_reason;
};

/// Read the per-turn records of a trajectory file, oldest first. A turn's line
/// is rewritten in place while it runs, so the LAST record for a turn_id
/// wins; a torn line is skipped instead of failing the file.
///
/// Only the fields above are kept, so a multi-megabyte trajectory costs
/// kilobytes of memory (load_trajectories() keeps the whole records, tool
/// outputs included).
///
/// The file rules are the ones load_trajectories() uses: the compressed twin
/// is read when the plain file is gone, and a file over the read cap keeps
/// its tail - the newest turns.
bool load_trajectory_turns(const std::string& path, std::vector<TrajectoryTurn>* out,
                           std::string* err);

/// Token totals of one trajectory file, summed over every model step
/// (`steps[kind="model"].tokens`). The per-step numbers are the source of truth
/// rather than the turn-level `usage`: a turn that never finished (partial,
/// interrupted) keeps `usage` at all zeros while its steps already carry what
/// the provider reported. `cached_tokens` is a subset of `prompt_tokens`
/// (prefix-cache hits), so uncached input = prompt - cached.
struct TrajectoryTokens {
  long long prompt_tokens = 0;
  long long cached_tokens = 0;
  long long completion_tokens = 0;
  long long turns = 0;
  long long estimated_turns = 0;
};

/// Sum the token counts of one trajectory file (plain or compressed twin, the
/// same file rules as load_trajectories()). A missing file is an error.
bool load_trajectory_tokens(const std::string& path, TrajectoryTokens* out,
                            std::string* err);

/// The compact form returned by `GET /api/sessions/:id/trajectory`:
/// turn_id, started_at, elapsed_ms, ok, iterations, steps (count), usage,
/// files_changed (count), partial.
nlohmann::json trajectory_summary(const nlohmann::json& turn);

/// Records one turn. Not thread safe by itself (it is owned by one turn), but
/// every file write is serialised process-wide so two turns in the same session
/// cannot interleave their rewrites.
class TrajectoryRecorder {
 public:
  TrajectoryRecorder() {}

  /// Start recording. Returns false (and stays inactive) when recording is
  /// disabled in the settings, the session id is unusable, or the directory
  /// cannot be created -- callers keep working either way.
  ///
  /// `turn_id` may be empty (the recorder makes one) or an id the caller
  /// already handed out: the HTTP layer gives every turn a handle before the
  /// turn starts, and the handle **is** the audit id. One id, two jobs - the
  /// caller can ask "how did it go?" and "what did it do?" with the same
  /// string.
  bool begin(Workspace& workspace, const std::string& session_id,
             const std::string& workspace_id, const std::string& provider,
             const std::string& model, const std::string& turn_id = "");

  bool active() const { return active_; }
  const std::string& turn_id() const { return turn_id_; }
  const std::string& path() const { return path_; }

  /// A compaction folded `covered_messages` messages into a summary of
  /// `summary_bytes` bytes. Recorded from the emitted event, so both the
  /// pre-turn and the overflow-recovery compaction paths are covered.
  void record_compaction(long long covered_messages, long long summary_bytes);

  /// One model iteration: what came back and what it cost.
  void record_model(long long started_ms, const std::string& reasoning, const std::string& content,
                    const std::vector<ToolCall>& tool_calls, const ChatUsage& usage,
                    bool usage_estimated, long long ttft_ms);

  /// One executed tool call, with its raw (unparsed) arguments and the result.
  /// File paths and byte counts are taken from `result.meta`, i.e. only what the
  /// tool actually reported -- nothing is inferred from the arguments.
  void record_tool(const std::string& name, const std::string& raw_arguments,
                   const ToolResult& result, long long elapsed_ms);

  /// Close the turn: stamp finished_at/ok/usage, write the final line, prune.
  void finish(bool ok, const std::string& error, const std::string& detail, int iterations,
              const ChatUsage& usage, bool usage_estimated);

  /// The turn was interrupted (the user stopped it). Not a failure: the record
  /// says so, so the UI does not paint a stopped turn as a broken one.
  void set_cancelled(bool cancelled) { cancelled_ = cancelled; }

  /// The model gave the same call and the same result `max_identical_outputs`
  /// times in a row and the turn was stopped: it was going in circles, not
  /// working.
  void set_repeated_output(bool hit) { repeated_output_ = hit; }

  /// The task this turn works on (the task queue's task id). Empty => an
  /// ordinary chat. It ties the audit trail to the job: "which task did
  /// this?" is answerable from the record alone.
  void set_task_id(const std::string& task_id) { task_id_ = task_id; }

  /// The ceilings this turn ran under. Empty => no budget was in force.
  void set_budget(const TurnBudget& budget) { budget_ = budget; }

  /// Why the turn ended ("" = the model finished, "budget" = a ceiling was
  /// reached, "cancelled" = the user stopped it, "repeated_output" = the model
  /// gave the same call and the same result too many times in a row).
  void set_stop_reason(const std::string& reason) { stop_reason_ = reason; }

 private:
  nlohmann::json build() const;
  void flush();
  void prune();

  bool active_ = false;
  Workspace* workspace_ = nullptr;
  TrajectoryLimits limits_;
  std::string path_;
  std::string session_id_;
  std::string turn_id_;
  std::string workspace_id_;
  std::string provider_;
  std::string model_;
  std::string started_at_;
  std::string finished_at_;
  long long started_ms_ = 0;
  int iterations_ = 0;
  bool finished_ = false;
  bool ok_ = false;
  bool cancelled_ = false;
  bool repeated_output_ = false;
  bool usage_estimated_ = false;
  std::string task_id_;
  std::string stop_reason_;
  TurnBudget budget_;
  std::string error_;
  std::string detail_;
  ChatUsage usage_;

  nlohmann::json steps_ = nlohmann::json::array();
  nlohmann::json files_changed_ = nlohmann::json::array();

  // Byte range of this turn's line while it is the tail of the file. When the
  // range no longer matches (another writer appended), flush() appends a fresh
  // line instead of clobbering theirs.
  bool range_valid_ = false;
  uint64_t range_offset_ = 0;
  uint64_t range_len_ = 0;
};

}  // namespace tea
