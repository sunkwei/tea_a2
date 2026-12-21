// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "trajectory.h"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <map>

#include "gzip.h"
#include "log.h"
#include "util.h"
#include "workspace.h"

namespace tea {
namespace {

/// Never read more than this much of one session file into memory. The default
/// trajectory_max_bytes is 8 MB, so this only matters when an operator raises
/// the cap far beyond what an embedded device should hold.
constexpr size_t kTrajectoryReadCap = 32u * 1024u * 1024u;

/// Serialises every trajectory file write in this process. A turn owns its own
/// recorder, but two turns in the same session (a cancelled turn finishing while
/// the next one starts) must not interleave their in-place rewrites.
std::mutex& trajectory_file_mutex() {
  static std::mutex mu;
  return mu;
}

nlohmann::json usage_object(const ChatUsage& usage, bool estimated) {
  nlohmann::json j = nlohmann::json::object();
  j["prompt_tokens"] = usage.present ? usage.prompt_tokens : 0;
  j["completion_tokens"] = usage.present ? usage.completion_tokens : 0;
  j["total_tokens"] = usage.present ? usage.total_tokens : 0;
  j["cached_tokens"] = usage.present ? usage.cached_tokens : 0;
  // true => the provider sent no usage; these numbers are local estimates.
  j["estimated"] = estimated || !usage.present;
  return j;
}

std::string step_started_at(long long started_ms) {
  return iso8601_from_unix(started_ms / 1000);
}

long long meta_int(const nlohmann::json& meta, const char* key, bool* found = nullptr) {
  if (found) *found = false;
  if (!meta.is_object()) return 0;
  auto it = meta.find(key);
  if (it == meta.end() || !it->is_number_integer()) return 0;
  if (found) *found = true;
  return it->get<long long>();
}

const std::string kOutputDroppedMarker = "\n... [trajectory: tool output dropped to stay within "
                                         "trajectory_step_max_bytes]";

/// Older first. The timestamps are ISO-8601 UTC, so the strings compare like
/// times - except that a second-precision stamp ("...:00Z") sorts after a
/// millisecond one ("...:00.500Z") of the same second. That half second does
/// not matter, but the epoch does: compare the parsed times when they parse.
bool trajectory_turn_started_before(const TrajectoryTurn& a, const TrajectoryTurn& b) {
  int64_t ta = 0;
  int64_t tb = 0;
  const bool oka = iso8601_to_unix_ms(a.started_at, &ta);
  const bool okb = iso8601_to_unix_ms(b.started_at, &tb);
  if (oka && okb) return ta < tb;
  return a.started_at < b.started_at;
}

/// Read the raw bytes of a trajectory file (or its compressed twin).
///
/// Takes the writer's lock: the recorder refreshes its newest line *in place*
/// (to keep the file append-only instead of rewriting it every step), so a
/// reader that raced it would see a half-written last record. Readers are HTTP
/// requests and writers are turns, so the wait is a file read long.
///
/// A file over the read cap keeps its tail - the newest turns - and the first
/// (partial) line of that tail is dropped, so parsing starts at a record
/// boundary.
bool read_trajectory_bytes(const std::string& path, std::string* data, std::string* err) {
  std::lock_guard<std::mutex> lock(trajectory_file_mutex());
  // The cleaner may have compressed a cold trajectory: same turns, fewer
  // bytes. The compressed twin is only consulted when the plain file is gone.
  const std::string gz_path = path + ".gz";
  const bool plain = path_is_file(path);
  const bool packed = !plain && path_is_file(gz_path);
  if (!plain && !packed) {
    if (err) *err = "trajectory file not found: " + path;
    return false;
  }
  data->clear();
  const uint64_t size = file_size(plain ? path : gz_path);
  if (size > kTrajectoryReadCap) {
    if (!read_file_tail(plain ? path : gz_path, kTrajectoryReadCap, data)) {
      if (err) *err = "cannot read " + path;
      return false;
    }
    // The tail starts mid-line; drop it so parsing begins at a record boundary.
    const std::size_t nl = data->find('\n');
    if (nl == std::string::npos) data->clear();
    else data->erase(0, nl + 1);
  } else if (plain) {
    if (!read_file(path, data)) {
      if (err) *err = "cannot read " + path;
      return false;
    }
  } else {
    std::string gz_err;
    if (!read_file_maybe_gzip(gz_path, data, &gz_err)) {
      if (err) *err = gz_err;
      return false;
    }
    if (data->size() > kTrajectoryReadCap) {
      // A compressed file can still be big when it is opened. Keep the tail,
      // which holds the newest turns.
      data->erase(0, data->size() - kTrajectoryReadCap);
      const std::size_t nl = data->find('\n');
      if (nl == std::string::npos) data->clear();
      else data->erase(0, nl + 1);
    }
  }
  return true;
}

/// The records of a trajectory file, one per turn.
///
/// The recorder rewrites a turn's line in place, so a turn can show up more
/// than once; the later line is the newer snapshot and wins. The order is the
/// order of the file.
bool read_trajectory_records(const std::string& path, std::vector<nlohmann::json>* out,
                             std::string* err) {
  out->clear();
  std::string data;
  if (!read_trajectory_bytes(path, &data, err)) return false;

  std::vector<nlohmann::json> records;
  std::map<std::string, std::size_t> by_turn;
  std::size_t pos = 0;
  while (pos < data.size()) {
    std::size_t nl = data.find('\n', pos);
    if (nl == std::string::npos) nl = data.size();
    const std::string line = trim(data.substr(pos, nl - pos));
    pos = nl + 1;
    if (line.empty()) continue;
    nlohmann::json record;
    try {
      record = nlohmann::json::parse(line);
    } catch (const std::exception&) {
      // A crash can leave the last line half written; a reader must still be
      // able to use everything before it.
      LOG_DEBUG("trajectory: skipping an unparsable line in ", path);
      continue;
    }
    if (!record.is_object()) continue;
    const std::string id = record.value("turn_id", std::string());
    if (id.empty()) continue;
    std::map<std::string, std::size_t>::iterator it = by_turn.find(id);
    if (it == by_turn.end()) {
      by_turn[id] = records.size();
      records.push_back(record);
    } else {
      records[it->second] = record;
    }
  }
  out->assign(records.begin(), records.end());
  return true;
}

}  // namespace

TrajectoryLimits trajectory_limits_from_settings(const Settings& settings) {
  TrajectoryLimits limits;
  limits.enabled = settings.enable_trajectory;
  limits.step_max_bytes = settings.trajectory_step_max_bytes;
  limits.max_turns = settings.trajectory_max_turns;
  limits.max_bytes = settings.trajectory_max_bytes;
  // Clamp defensively: a negative or nonsensical value must not delete the turn
  // that was just written, and one step must not be able to fill the flash.
  if (limits.step_max_bytes < 0) limits.step_max_bytes = 0;
  if (limits.step_max_bytes > 1024ll * 1024ll) limits.step_max_bytes = 1024ll * 1024ll;
  if (limits.max_turns < 1) limits.max_turns = 1;
  if (limits.max_bytes < 1024) limits.max_bytes = 1024;
  return limits;
}

std::string trajectory_file_path(const std::string& run_dir, const std::string& session_id) {
  return path_join(path_join(run_dir, "trajectories"), session_id + ".jsonl");
}

bool trajectory_id_is_safe(const std::string& id) {
  if (id.empty() || id.size() > 128) return false;
  for (std::size_t i = 0; i < id.size(); ++i) {
    const char c = id[i];
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

bool load_trajectories(const std::string& path, std::vector<nlohmann::json>* out,
                       std::string* err) {
  out->clear();
  std::vector<nlohmann::json> records;
  if (!read_trajectory_records(path, &records, err)) return false;
  out->assign(records.rbegin(), records.rend());  // newest first
  return true;
}

bool load_trajectory_turns(const std::string& path, std::vector<TrajectoryTurn>* out,
                           std::string* err) {
  out->clear();
  std::vector<nlohmann::json> records;
  if (!read_trajectory_records(path, &records, err)) return false;

  // Only the few fields are kept: a trajectory line also carries every tool
  // output, and the whole file can be megabytes. Keeping the records would
  // turn an 8 MB file into tens of megabytes of JSON DOM.
  std::vector<TrajectoryTurn> turns;
  turns.reserve(records.size());
  for (std::size_t i = 0; i < records.size(); ++i) {
    const nlohmann::json& record = records[i];
    TrajectoryTurn turn;
    turn.turn_id = record.value("turn_id", std::string());
    turn.started_at = record.value("started_at", std::string());
    turn.finished_at = record.value("finished_at", std::string());
    turn.cancelled = record.value("cancelled", false);
    turn.partial = record.value("partial", false);
    turn.stop_reason = record.value("stop_reason", std::string());
    turns.push_back(turn);
  }

  // Oldest first. A turn whose line was appended after another turn had
  // started (the fallback path) would otherwise sit at the end of the file.
  std::sort(turns.begin(), turns.end(), trajectory_turn_started_before);
  out->assign(turns.begin(), turns.end());
  return true;
}

bool load_trajectory_tokens(const std::string& path, TrajectoryTokens* out,
                            std::string* err) {
  *out = TrajectoryTokens();
  std::vector<nlohmann::json> records;
  if (!read_trajectory_records(path, &records, err)) return false;
  for (std::size_t i = 0; i < records.size(); ++i) {
    const nlohmann::json& record = records[i];
    if (!record.is_object()) continue;
    ++out->turns;
    bool estimated = false;
    auto steps = record.find("steps");
    if (steps != record.end() && steps->is_array()) {
      for (nlohmann::json::const_iterator it = steps->begin(); it != steps->end(); ++it) {
        if (!it->is_object()) continue;
        if (it->value("kind", std::string()) != "model") continue;
        auto tokens = it->find("tokens");
        if (tokens != it->end() && tokens->is_object()) {
          out->prompt_tokens += tokens->value("prompt", static_cast<long long>(0));
          out->cached_tokens += tokens->value("cached", static_cast<long long>(0));
          out->completion_tokens += tokens->value("completion", static_cast<long long>(0));
        }
        if (it->value("usage_estimated", false)) estimated = true;
      }
    }
    if (record.value("usage_estimated", false)) estimated = true;
    auto usage = record.find("usage");
    if (usage != record.end() && usage->is_object() &&
        usage->value("estimated", false)) {
      estimated = true;
    }
    if (estimated) ++out->estimated_turns;
  }
  return true;
}

nlohmann::json trajectory_summary(const nlohmann::json& turn) {
  nlohmann::json s = nlohmann::json::object();
  if (!turn.is_object()) return s;
  s["turn_id"] = turn.value("turn_id", std::string());
  s["started_at"] = turn.value("started_at", std::string());
  s["elapsed_ms"] = turn.value("elapsed_ms", static_cast<long long>(0));
  s["ok"] = turn.value("ok", false);
  s["cancelled"] = turn.value("cancelled", false);
  s["repeated_output"] = turn.value("repeated_output", false);
  // Which task this turn was working on (empty => an ordinary chat), and how
  // it ended ("budget" = a ceiling was reached).
  s["task_id"] = turn.value("task_id", std::string());
  s["stop_reason"] = turn.value("stop_reason", std::string());
  s["iterations"] = turn.value("iterations", 0);
  s["steps"] = (turn.contains("steps") && turn["steps"].is_array())
                   ? static_cast<int>(turn["steps"].size())
                   : 0;
  s["usage"] = (turn.contains("usage") && turn["usage"].is_object()) ? turn["usage"]
                                                                    : nlohmann::json::object();
  // Only real paths count as a file change; exec entries carry a command instead.
  long long files = 0;
  if (turn.contains("files_changed") && turn["files_changed"].is_array()) {
    for (nlohmann::json::const_iterator it = turn["files_changed"].begin();
         it != turn["files_changed"].end(); ++it) {
      if (!it->is_object()) continue;
      if (!it->contains("path") || !(*it)["path"].is_string()) continue;
      if ((*it)["path"].get<std::string>().empty()) continue;
      ++files;
    }
  }
  s["files_changed"] = files;
  s["partial"] = turn.value("partial", false);
  return s;
}

/// When the cleaner compressed a cold trajectory and the session becomes
/// active again, the compressed copy is unpacked back into the working file.
/// Without this the new turn would start a fresh file and the older turns
/// (sitting in the ".gz") would drop out of the audit trail.
void restore_compressed_trajectory(const std::string& path) {
  if (path_is_file(path)) return;
  const std::string gz_path = path + ".gz";
  if (!path_is_file(gz_path)) return;
  std::string data;
  std::string err;
  if (!read_file_maybe_gzip(gz_path, &data, &err)) {
    LOG_WARN("trajectory: cannot unpack ", gz_path, ": ", err);
    return;
  }
  if (!write_file_atomic(path, data, &err)) {
    LOG_WARN("trajectory: cannot restore ", path, ": ", err);
    return;
  }
  remove_path(gz_path, false, nullptr);
  LOG_INFO("trajectory: restored ", path_filename(path), " from its compressed copy");
}

// ---------------------------------------------------------------------------
// TrajectoryRecorder
// ---------------------------------------------------------------------------
bool TrajectoryRecorder::begin(Workspace& workspace, const std::string& session_id,
                               const std::string& workspace_id, const std::string& provider,
                               const std::string& model, const std::string& turn_id) {
  const TrajectoryLimits limits = trajectory_limits_from_settings(workspace.settings());
  if (!limits.enabled) {
    LOG_DEBUG("trajectory: disabled by settings");
    return false;
  }
  if (!trajectory_id_is_safe(session_id)) {
    LOG_WARN("trajectory: unusable session id, not recording: ", session_id);
    return false;
  }

  workspace_ = &workspace;
  limits_ = limits;
  session_id_ = session_id;
  workspace_id_ = workspace_id;
  provider_ = provider;
  model_ = model;
  path_ = trajectory_file_path(workspace.run_dir(), session_id);
  // The session was cold and the cleaner compressed its turns; it is hot again
  // now, so the old turns go back into the working file.
  restore_compressed_trajectory(path_);
  // The caller may have handed out the id already (the HTTP layer does: the
  // handle it gives back is the audit id). An id that cannot be a file name is
  // ignored - a handle has to be safe to put in a URL and in a file name.
  if (!turn_id.empty() && trajectory_id_is_safe(turn_id)) {
    turn_id_ = turn_id;
  } else {
    turn_id_ = make_id("t_");
  }
  started_ms_ = now_ms();
  started_at_ = now_iso8601_ms();
  finished_ = false;
  ok_ = false;
  error_.clear();
  detail_.clear();
  usage_ = ChatUsage();
  usage_estimated_ = false;
  steps_ = nlohmann::json::array();
  files_changed_ = nlohmann::json::array();
  range_valid_ = false;
  range_offset_ = 0;
  range_len_ = 0;
  active_ = true;

  // Write the header line immediately: a device that loses power mid-turn still
  // leaves proof that the turn started and how far it got.
  flush();
  return true;
}

nlohmann::json TrajectoryRecorder::build() const {
  nlohmann::json turn = nlohmann::json::object();
  turn["version"] = 1;
  turn["turn_id"] = turn_id_;
  turn["session_id"] = session_id_;
  turn["workspace_id"] = workspace_id_;
  turn["provider"] = provider_;
  turn["model"] = model_;
  turn["started_at"] = started_at_;
  turn["elapsed_ms"] = now_ms() - started_ms_;
  turn["ok"] = finished_ ? ok_ : false;
  turn["cancelled"] = cancelled_;
  if (repeated_output_) turn["repeated_output"] = true;
  if (!stop_reason_.empty()) turn["stop_reason"] = stop_reason_;
  if (!task_id_.empty()) turn["task_id"] = task_id_;
  if (budget_.any()) turn["budget"] = turn_budget_json(budget_);
  turn["iterations"] = iterations_;
  turn["usage"] = usage_object(usage_, usage_estimated_);
  turn["steps"] = steps_;
  turn["files_changed"] = files_changed_;
  if (finished_) turn["finished_at"] = finished_at_;
  else turn["partial"] = true;
  if (!error_.empty()) turn["error"] = error_;
  if (!detail_.empty()) turn["detail"] = detail_;
  return turn;
}

void TrajectoryRecorder::flush() {
  if (!active_) return;

  nlohmann::json turn = build();
  std::string line = dump_json(turn);

  // Whole-turn byte cap: shed the oldest tool output bodies (the biggest part)
  // until the record fits, and say so instead of silently losing context.
  if (static_cast<long long>(line.size()) > limits_.max_bytes) {
    bool shed = false;
    for (std::size_t i = 0; i < steps_.size() && static_cast<long long>(line.size()) > limits_.max_bytes;
         ++i) {
      nlohmann::json& step = steps_[i];
      if (!step.is_object() || step.value("kind", std::string()) != "tool") continue;
      if (!step.contains("output") || !step["output"].is_string()) continue;
      const std::string body = step["output"].get<std::string>();
      if (body.empty() || body == kOutputDroppedMarker) continue;
      step["output"] = kOutputDroppedMarker;
      step["output_truncated"] = true;
      shed = true;
      turn = build();
      line = dump_json(turn);
    }
    if (shed) {
      turn["turn_truncated"] = true;
      line = dump_json(turn);
      LOG_WARN("trajectory: turn ", turn_id_, " exceeded trajectory_max_bytes; tool output shed");
    }
  }

  std::lock_guard<std::mutex> lock(trajectory_file_mutex());
  const uint64_t size = file_size(path_);
  if (range_valid_ && range_offset_ + range_len_ == size) {
    // Our line is still the tail: refresh it in place and truncate the rest.
    if (write_file_at(path_, range_offset_, line + "\n")) {
      range_len_ = static_cast<uint64_t>(line.size()) + 1;
      return;
    }
    LOG_WARN("trajectory: in-place update failed for ", path_, "; appending instead");
    range_valid_ = false;
  }
  range_offset_ = size;
  range_len_ = static_cast<uint64_t>(line.size()) + 1;
  range_valid_ = write_file(path_, line + "\n", true, nullptr);
}

void TrajectoryRecorder::record_compaction(long long covered_messages, long long summary_bytes) {
  if (!active_) return;
  nlohmann::json step = nlohmann::json::object();
  step["index"] = static_cast<int>(steps_.size());
  step["kind"] = "compaction";
  const long long now = now_ms();
  step["started_at"] = step_started_at(now);
  step["elapsed_ms"] = 0;
  step["covered_messages"] = covered_messages;
  step["summary_bytes"] = summary_bytes;
  steps_.push_back(step);
  flush();
}

void TrajectoryRecorder::record_model(long long started_ms, const std::string& reasoning,
                                      const std::string& content,
                                      const std::vector<ToolCall>& tool_calls,
                                      const ChatUsage& usage, bool usage_estimated,
                                      long long ttft_ms) {
  if (!active_) return;
  const long long now = now_ms();
  nlohmann::json step = nlohmann::json::object();
  step["index"] = static_cast<int>(steps_.size());
  step["kind"] = "model";
  step["started_at"] = step_started_at(started_ms);
  step["elapsed_ms"] = now > started_ms ? now - started_ms : 0;
  step["reasoning_chars"] = static_cast<long long>(utf8_length(reasoning));
  step["content_chars"] = static_cast<long long>(utf8_length(content));
  nlohmann::json names = nlohmann::json::array();
  for (std::size_t i = 0; i < tool_calls.size(); ++i) names.push_back(tool_calls[i].name);
  step["tool_calls"] = names;
  nlohmann::json tokens = nlohmann::json::object();
  tokens["prompt"] = usage.present ? usage.prompt_tokens : 0;
  tokens["completion"] = usage.present ? usage.completion_tokens : 0;
  tokens["cached"] = usage.present ? usage.cached_tokens : 0;
  step["tokens"] = tokens;
  step["usage_estimated"] = usage_estimated || !usage.present;
  if (ttft_ms > 0) step["ttft_ms"] = ttft_ms;
  steps_.push_back(step);
  flush();
}

void TrajectoryRecorder::record_tool(const std::string& name, const std::string& raw_arguments,
                                     const ToolResult& result, long long elapsed_ms) {
  if (!active_) return;
  const long long now = now_ms();
  nlohmann::json step = nlohmann::json::object();
  step["index"] = static_cast<int>(steps_.size());
  step["kind"] = "tool";
  step["started_at"] = step_started_at(now - (elapsed_ms > 0 ? elapsed_ms : 0));
  step["elapsed_ms"] = elapsed_ms > 0 ? elapsed_ms : 0;
  step["name"] = name;
  // Exactly what the model emitted (may be invalid JSON), so the audit trail
  // shows the real call rather than a re-serialised guess.
  step["arguments"] = raw_arguments;
  step["ok"] = result.ok;
  // The diagnosis of a failed call, with the code a program branches on.
  if (result.meta.is_object() && result.meta.contains("error")) {
    step["error"] = result.meta["error"];
  }
  bool has_exit_code = false;
  const long long exit_code = meta_int(result.meta, "exit_code", &has_exit_code);
  if (has_exit_code) step["exit_code"] = exit_code;
  step["truncated"] = result.truncated;

  step["output_bytes"] = static_cast<long long>(result.output.size());
  std::string body = result.output;
  bool body_truncated = false;
  const long long cap = limits_.step_max_bytes;
  if (cap <= 0) {
    if (!body.empty()) {
      body_truncated = true;
      body.clear();
      body = "[trajectory: tool output not recorded (trajectory_step_max_bytes=0)]";
    }
  } else if (static_cast<long long>(body.size()) > cap) {
    const long long dropped = static_cast<long long>(body.size()) - cap;
    body = truncate_utf8(body, static_cast<std::size_t>(cap));
    body_truncated = true;
    body += "\n... [trajectory: " + std::to_string(dropped) + " bytes of tool output dropped]";
  }
  step["output"] = body;
  step["output_truncated"] = body_truncated;

  if (result.meta.is_object()) {
    if (result.meta.contains("output_filter") && result.meta["output_filter"].is_string()) {
      step["output_filter"] = result.meta["output_filter"];
      const long long dropped = meta_int(result.meta, "dropped_lines");
      if (dropped > 0) step["dropped_lines"] = dropped;
    }
  }
  steps_.push_back(step);

  // --- file changes: only what the tool itself reported -------------------
  const nlohmann::json& meta = result.meta;
  const bool has_file_op = meta.is_object() && meta.contains("file_op") && meta["file_op"].is_string();
  if (has_file_op) {
    const std::string op = meta["file_op"].get<std::string>();
    nlohmann::json fc = nlohmann::json::object();
    fc["op"] = op;
    if (meta.contains("path") && meta["path"].is_string()) fc["path"] = meta["path"];
    if (op == "write" || op == "append") {
      fc["bytes"] = meta_int(meta, "bytes");
      fc["size"] = meta_int(meta, "size");
    }
    if (op == "move" && meta.contains("dest") && meta["dest"].is_string()) {
      fc["dest"] = meta["dest"];
    }
    fc["tool"] = name;
    fc["ok"] = result.ok;
    files_changed_.push_back(fc);
  }
  // toolkit_exec cannot know which paths it touched, so record the command --
  // nothing more, and never a guessed path list.
  if (meta.is_object() && meta.contains("command") && meta["command"].is_string()) {
    nlohmann::json fc = nlohmann::json::object();
    fc["op"] = "exec";
    fc["command"] = meta["command"];
    bool has_code = false;
    const long long code = meta_int(meta, "exit_code", &has_code);
    if (has_code) fc["exit_code"] = code;
    fc["ok"] = result.ok;
    files_changed_.push_back(fc);
  }

  flush();
}

void TrajectoryRecorder::finish(bool ok, const std::string& error, const std::string& detail,
                                int iterations, const ChatUsage& usage, bool usage_estimated) {
  if (!active_) return;
  finished_ = true;
  finished_at_ = now_iso8601_ms();
  ok_ = ok;
  error_ = error;
  detail_ = detail;
  iterations_ = iterations;
  usage_ = usage;
  usage_estimated_ = usage_estimated;
  flush();
  prune();
}

void TrajectoryRecorder::prune() {
  // Refuse to rewrite a file we cannot read completely: read_file() would leave
  // the tail out and dropping the newest turn is worse than skipping retention
  // for one turn (which the next turn will retry).
  if (file_size(path_) > static_cast<uint64_t>(kTrajectoryReadCap)) {
    LOG_WARN("trajectory: ", path_, " is larger than ", kTrajectoryReadCap,
             " bytes; skipping retention");
    return;
  }
  std::string data;
  if (!read_file(path_, &data)) return;

  // Collapse the file into one record per turn (last occurrence wins), dropping
  // lines a crash left unparsable.
  std::vector<std::string> lines;
  std::vector<nlohmann::json> records;
  std::map<std::string, std::size_t> by_turn;
  std::size_t pos = 0;
  while (pos < data.size()) {
    std::size_t nl = data.find('\n', pos);
    if (nl == std::string::npos) nl = data.size();
    const std::string line = trim(data.substr(pos, nl - pos));
    pos = nl + 1;
    if (line.empty()) continue;
    nlohmann::json record;
    try {
      record = nlohmann::json::parse(line);
    } catch (const std::exception&) {
      continue;
    }
    if (!record.is_object()) continue;
    const std::string id = record.value("turn_id", std::string());
    if (id.empty()) continue;
    std::map<std::string, std::size_t>::iterator it = by_turn.find(id);
    if (it == by_turn.end()) {
      by_turn[id] = lines.size();
      lines.push_back(line);
      records.push_back(record);
    } else {
      lines[it->second] = line;
      records[it->second] = record;
    }
  }
  if (records.empty()) return;

  uint64_t total = 0;
  for (std::size_t i = 0; i < lines.size(); ++i) total += lines[i].size() + 1;

  std::size_t first = 0;
  while (records.size() - first > 1) {
    const bool too_many_turns =
        static_cast<long long>(records.size() - first) > static_cast<long long>(limits_.max_turns);
    const bool too_many_bytes = total > static_cast<uint64_t>(limits_.max_bytes);
    if (!too_many_turns && !too_many_bytes) break;
    total -= lines[first].size() + 1;
    ++first;
  }
  if (first == 0) return;

  std::string out;
  for (std::size_t i = first; i < lines.size(); ++i) {
    out += lines[i];
    out += '\n';
  }
  {
    std::lock_guard<std::mutex> lock(trajectory_file_mutex());
    // Atomic: the pruning rewrite is the one time the whole file is replaced, and
    // a reader that is already holding the (previous) contents must not be able to
    // open a truncated file in between.
    if (!write_file_atomic(path_, out, nullptr)) {
      LOG_WARN("trajectory: cannot rewrite ", path_, " after pruning");
      return;
    }
  }
  range_valid_ = false;
  const std::size_t pruned = first;
  const std::size_t kept = records.size() - first;
  LOG_INFO("trajectory: pruned ", pruned, " turn(s) from ", path_, " (kept ", kept, " turn(s), ",
           total, " bytes; limits: ", limits_.max_turns, " turns / ", limits_.max_bytes, " bytes)");
  if (workspace_) {
    workspace_->log("info", "trajectory: pruned " + std::to_string(pruned) + " turn(s) from " +
                                path_filename(path_) + " (kept " + std::to_string(kept) +
                                " turn(s), " + std::to_string(total) + " bytes; limits " +
                                std::to_string(limits_.max_turns) + " turns / " +
                                std::to_string(limits_.max_bytes) + " bytes)");
  }
}

}  // namespace tea
