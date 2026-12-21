// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// workspace_sessions.cpp -- the sessions of a workspace: their files, their todos,
/// their history, and the cleaner that prunes it.
#include "workspace.h"
#include "workspace_internal.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "gzip.h"
#include "state_lock.h"
#include "trajectory.h"
#include "util.h"

namespace tea {
namespace {
/// One file the cleaner may act on.
struct GcEntry {
  std::string id;
  std::string path;
  std::string mtime;   // ISO-8601 UTC; empty when the file has no timestamp
  int64_t size = 0;
  bool compressed = false;
};

/// The session id behind a transcript file name ("<id>.json" or
/// "<id>.json.gz"). Empty for anything else (index.json included).
std::string session_id_from_file(const std::string& name) {
  if (name.size() > 8 && name.compare(name.size() - 8, 8, ".json.gz") == 0) {
    return name.substr(0, name.size() - 8);
  }
  if (name != "index.json" && path_extension(name) == ".json") return path_stem(name);
  return std::string();
}

/// The session id behind a trajectory file name ("<id>.jsonl" or
/// "<id>.jsonl.gz").
std::string trajectory_id_from_file(const std::string& name) {
  if (name.size() > 10 && name.compare(name.size() - 10, 10, ".jsonl.gz") == 0) {
    return name.substr(0, name.size() - 10);
  }
  if (path_extension(name) == ".jsonl") return path_stem(name);
  return std::string();
}
}  // namespace
std::vector<SessionInfo> Workspace::list_sessions() const {
  std::vector<SessionInfo> out;
  const std::string dir = sessions_dir();
  const std::string index = path_join(dir, "index.json");
  bool from_index = false;
  if (path_exists(index)) {
    bool ok = false;
    nlohmann::json j = read_json_file(index, &ok);
    if (ok && j.is_array()) {
      for (auto it = j.begin(); it != j.end(); ++it) {
        SessionInfo s = SessionInfo::from_json(*it);
        if (s.id.empty()) continue;
        if (!session_file_exists(dir, s.id)) continue;
        out.push_back(s);
      }
      from_index = true;
    }
  }
  if (!from_index) {
    out.clear();
    std::vector<DirEntryInfo> files;
    std::string err;
    if (list_directory(dir, &files, &err)) {
      for (std::size_t i = 0; i < files.size(); ++i) {
        if (files[i].is_dir) continue;
        if (files[i].name == "index.json") continue;
        // A compressed session is "<id>.json.gz": the id is the stem without
        // the ".json" part.
        std::string id;
        const std::string ext = path_extension(files[i].name);
        if (ext == ".json") {
          id = path_stem(files[i].name);
        } else if (files[i].name.size() > 8 &&
                   files[i].name.compare(files[i].name.size() - 8, 8, ".json.gz") == 0) {
          id = files[i].name.substr(0, files[i].name.size() - 8);
        } else {
          continue;
        }
        bool ok = false;
        nlohmann::json j = read_json_file_maybe_gzip(files[i].path, &ok);
        if (!ok || !j.is_object()) continue;
        SessionInfo s;
        s.id = id;
        auto title_it = j.find("title");
        if (title_it != j.end() && title_it->is_string()) s.title = title_it->get<std::string>();
        auto created_it = j.find("created_at");
        if (created_it != j.end() && created_it->is_string())
          s.created_at = created_it->get<std::string>();
        auto updated_it = j.find("updated_at");
        if (updated_it != j.end() && updated_it->is_string())
          s.updated_at = updated_it->get<std::string>();
        auto msgs = j.find("messages");
        if (msgs != j.end() && msgs->is_array()) s.message_count = static_cast<int>(msgs->size());
        auto from_it = j.find("forked_from");
        if (from_it != j.end() && from_it->is_string()) {
          s.forked_from = from_it->get<std::string>();
        }
        auto turn_it = j.find("fork_turn");
        if (turn_it != j.end() && turn_it->is_number()) s.fork_turn = turn_it->get<int>();
        auto sub_it = j.find("subagent_parent");
        if (sub_it != j.end() && sub_it->is_string()) {
          s.subagent_parent = sub_it->get<std::string>();
        }
        auto run_it = j.find("subagent_run");
        if (run_it != j.end() && run_it->is_string()) {
          s.subagent_run = run_it->get<std::string>();
        }
        auto run_idx_it = j.find("subagent_index");
        if (run_idx_it != j.end() && run_idx_it->is_number()) {
          s.subagent_index = run_idx_it->get<int>();
        }
        if (s.title.empty()) s.title = "会话 " + s.id;
        if (s.updated_at.empty()) s.updated_at = files[i].mtime;
        if (s.created_at.empty()) s.created_at = s.updated_at;
        out.push_back(s);
      }
    }
  }
  std::sort(out.begin(), out.end(), [](const SessionInfo& a, const SessionInfo& b) {
    return a.updated_at > b.updated_at;
  });
  return out;
}

bool Workspace::load_session(const std::string& id, Session* out, std::string* err) const {
  const std::string path = session_file_for(sessions_dir(), id);
  bool ok = false;
  nlohmann::json j = read_json_file_maybe_gzip(path, &ok);
  if (!ok) {
    if (err) *err = "session not found: " + id;
    return false;
  }
  out->info = SessionInfo();
  out->messages.clear();
  out->summary.clear();
  out->summary_upto = 0;
  out->todos.clear();
  out->todo_carry.clear();
  out->artifacts.clear();
  out->info.id = id;
  auto title_it = j.find("title");
  if (title_it != j.end() && title_it->is_string()) out->info.title = title_it->get<std::string>();
  auto created_it = j.find("created_at");
  if (created_it != j.end() && created_it->is_string())
    out->info.created_at = created_it->get<std::string>();
  auto updated_it = j.find("updated_at");
  if (updated_it != j.end() && updated_it->is_string())
    out->info.updated_at = updated_it->get<std::string>();
  auto from_it = j.find("forked_from");
  if (from_it != j.end() && from_it->is_string()) {
    out->info.forked_from = from_it->get<std::string>();
  }
  auto turn_it = j.find("fork_turn");
  if (turn_it != j.end() && turn_it->is_number()) out->info.fork_turn = turn_it->get<int>();
  auto sub_it = j.find("subagent_parent");
  if (sub_it != j.end() && sub_it->is_string()) {
    out->info.subagent_parent = sub_it->get<std::string>();
  }
  auto run_it = j.find("subagent_run");
  if (run_it != j.end() && run_it->is_string()) {
    out->info.subagent_run = run_it->get<std::string>();
  }
  auto run_idx_it = j.find("subagent_index");
  if (run_idx_it != j.end() && run_idx_it->is_number()) {
    out->info.subagent_index = run_idx_it->get<int>();
  }
  auto summary_it = j.find("summary");
  if (summary_it != j.end() && summary_it->is_string()) {
    out->summary = summary_it->get<std::string>();
  }
  auto upto_it = j.find("summary_upto");
  if (upto_it != j.end() && upto_it->is_number_integer()) {
    out->summary_upto = upto_it->get<std::size_t>();
  }
  if (out->summary_upto > 0 && out->summary.empty()) out->summary_upto = 0;
  auto artifacts_it = j.find("artifacts");
  if (artifacts_it != j.end() && artifacts_it->is_array()) {
    for (auto it = artifacts_it->begin(); it != artifacts_it->end(); ++it) {
      SessionArtifact a = SessionArtifact::from_json(*it);
      if (a.path.empty()) continue;
      out->artifacts.push_back(a);
    }
  }
  auto carry_it = j.find("todo_carry");
  if (carry_it != j.end() && carry_it->is_array()) {
    for (auto it = carry_it->begin(); it != carry_it->end(); ++it) {
      TodoItem item = TodoItem::from_json(*it);
      if (trim(item.text).empty()) continue;
      out->todo_carry.push_back(item);
    }
  }
  auto todos_it = j.find("todos");
  if (todos_it != j.end() && todos_it->is_array()) {
    for (auto it = todos_it->begin(); it != todos_it->end(); ++it) {
      TodoItem item = TodoItem::from_json(*it);
      if (trim(item.text).empty()) continue;
      out->todos.push_back(item);
    }
  }
  auto msgs = j.find("messages");
  if (msgs != j.end() && msgs->is_array()) {
    for (auto it = msgs->begin(); it != msgs->end(); ++it) {
      out->messages.push_back(Message::from_store(*it));
    }
  }
  out->info.message_count = static_cast<int>(out->messages.size());
  return true;
}

bool Workspace::save_session(const Session& session, std::string* err) const {
  // The transcript write plus the index.json read-modify-write below have to be
  // one critical section: two turns finishing at once would otherwise each build
  // the index from their own snapshot and drop the other's entry.
  StateLock lock(state_mutex());
  nlohmann::json j = nlohmann::json::object();
  j["id"] = session.info.id;
  j["title"] = session.info.title;
  j["created_at"] = session.info.created_at;
  j["updated_at"] = session.info.updated_at;
  if (!session.info.forked_from.empty()) j["forked_from"] = session.info.forked_from;
  if (session.info.fork_turn > 0) j["fork_turn"] = session.info.fork_turn;
  if (!session.info.subagent_parent.empty()) {
    j["subagent_parent"] = session.info.subagent_parent;
  }
  if (!session.info.subagent_run.empty()) {
    j["subagent_run"] = session.info.subagent_run;
  }
  if (session.info.subagent_index > 0) {
    j["subagent_index"] = session.info.subagent_index;
  }
  nlohmann::json msgs = nlohmann::json::array();
  for (std::size_t i = 0; i < session.messages.size(); ++i) {
    msgs.push_back(session.messages[i].to_store());
  }
  j["messages"] = msgs;
  if (!session.summary.empty()) j["summary"] = session.summary;
  if (session.summary_upto > 0) j["summary_upto"] = session.summary_upto;
  // The steps the last turn left open: the next turn takes them back as its
  // plan and continues where the last one stopped.
  if (!session.todo_carry.empty()) {
    nlohmann::json carry = nlohmann::json::array();
    for (std::size_t i = 0; i < session.todo_carry.size(); ++i) {
      carry.push_back(session.todo_carry[i].to_json());
    }
    j["todo_carry"] = carry;
  }
  if (!session.artifacts.empty()) {
    nlohmann::json arts = nlohmann::json::array();
    for (std::size_t i = 0; i < session.artifacts.size(); ++i) {
      arts.push_back(session.artifacts[i].to_json());
    }
    j["artifacts"] = arts;
  }
  // The task list belongs to whoever changed it (save_todos), not to the
  // session save: a turn writes its own copy of the session back at the end,
  // and that copy can be older than the list on disk. So the list is taken from
  // the file, not from this copy. A brand new session has no list yet - there
  // the copy is the only one there is.
  const std::string dir = sessions_dir();
  const std::string session_path = session_file_for(dir, session.info.id);
  const bool fresh_session = !path_exists(session_path);
  if (fresh_session) {
    if (!session.todos.empty()) {
      nlohmann::json todos = nlohmann::json::array();
      for (std::size_t i = 0; i < session.todos.size(); ++i) {
        todos.push_back(session.todos[i].to_json());
      }
      j["todos"] = todos;
    }
  } else {
    bool existing_ok = false;
    const nlohmann::json existing = read_json_file(session_path, &existing_ok);
    if (existing_ok && existing.is_object()) {
      auto todos_it = existing.find("todos");
      if (todos_it != existing.end()) j["todos"] = *todos_it;
    }
  }
  if (!write_file_atomic(session_path, dump_json(j, 2) + "\n", err)) {
    return false;
  }
  // The cleaner may have compressed this session while it was cold. It is hot
  // again now, so the plain file is the truth and the compressed twin goes.
  {
    const std::string gz_path = session_path + ".gz";
    if (path_exists(gz_path)) remove_path(gz_path, false, nullptr);
  }

  // Keep the lightweight index in sync. Progress is part of it: the session
  // list shows "3/7" without opening every session file.
  SessionInfo info = session.info;
  info.message_count = static_cast<int>(session.messages.size());
  if (fresh_session) {
    todo_counts(session.todos, &info.todo_total, &info.todo_done);
  }
  const std::string index_path = path_join(dir, "index.json");
  bool ok = false;
  nlohmann::json index = read_json_file(index_path, &ok);
  nlohmann::json list = nlohmann::json::array();
  if (ok && index.is_array()) list = index;
  bool replaced = false;
  for (auto it = list.begin(); it != list.end(); ++it) {
    if (it->is_object()) {
      auto id_it = it->find("id");
      if (id_it != it->end() && id_it->is_string() && id_it->get<std::string>() == info.id) {
        // The progress in the index belongs to the task list, and the task list
        // is written elsewhere (save_todos). Carry the counts over instead of
        // resetting them to zero.
        nlohmann::json entry = info.to_json();
        if (!fresh_session) {
          auto total_it = it->find("todo_total");
          auto done_it = it->find("todo_done");
          if (total_it != it->end() && total_it->is_number()) entry["todo_total"] = *total_it;
          if (done_it != it->end() && done_it->is_number()) entry["todo_done"] = *done_it;
        }
        *it = entry;
        replaced = true;
        break;
      }
    }
  }
  if (!replaced) list.push_back(info.to_json());
  return write_file_atomic(index_path, dump_json(list, 2) + "\n", err);
}

bool Workspace::load_todos(const std::string& session_id, std::vector<TodoItem>* out,
                           std::string* err) const {
  StateLock lock(state_mutex());
  out->clear();
  const std::string path = session_file_for(sessions_dir(), session_id);
  if (!session_file_exists(sessions_dir(), session_id)) {
    if (err) *err = "session not found: " + session_id;
    return false;
  }
  bool ok = false;
  const nlohmann::json j = read_json_file_maybe_gzip(path, &ok);
  if (!ok || !j.is_object()) {
    if (err) *err = "cannot read the session file: " + path;
    return false;
  }
  auto todos_it = j.find("todos");
  if (todos_it != j.end() && todos_it->is_array()) {
    for (auto it = todos_it->begin(); it != todos_it->end(); ++it) {
      TodoItem item = TodoItem::from_json(*it);
      if (trim(item.text).empty()) continue;
      out->push_back(item);
    }
  }
  return true;
}

bool Workspace::save_todos(const std::string& session_id, const std::vector<TodoItem>& todos,
                            std::string* err) const {
  StateLock lock(state_mutex());
  const std::string dir = sessions_dir();
  const std::string path = session_file_for(dir, session_id);
  if (!session_file_exists(dir, session_id)) {
    if (err) *err = "session not found: " + session_id;
    return false;
  }
  bool ok = false;
  nlohmann::json j = read_json_file_maybe_gzip(path, &ok);
  if (!ok || !j.is_object()) {
    if (err) *err = "cannot read the session file: " + path;
    return false;
  }
  nlohmann::json items = nlohmann::json::array();
  for (std::size_t i = 0; i < todos.size(); ++i) {
    items.push_back(todos[i].to_json());
  }
  j["todos"] = items;
  if (!write_file_atomic(path, dump_json(j, 2) + "\n", err)) {
    return false;
  }
  {
    const std::string gz_path = path + ".gz";
    if (path_exists(gz_path)) remove_path(gz_path, false, nullptr);
  }

  // The index carries the progress ("3/7" in the session list).
  int total = 0, done = 0;
  todo_counts(todos, &total, &done);
  const std::string index_path = path_join(dir, "index.json");
  bool index_ok = false;
  nlohmann::json index = read_json_file(index_path, &index_ok);
  nlohmann::json list = nlohmann::json::array();
  if (index_ok && index.is_array()) list = index;
  bool replaced = false;
  for (auto it = list.begin(); it != list.end(); ++it) {
    if (!it->is_object()) continue;
    auto id_it = it->find("id");
    if (id_it != it->end() && id_it->is_string() && id_it->get<std::string>() == session_id) {
      (*it)["todo_total"] = total;
      (*it)["todo_done"] = done;
      replaced = true;
      break;
    }
  }
  if (!replaced) return true;   // not in the index (a foreign file): leave it alone
  return write_file_atomic(index_path, dump_json(list, 2) + "\n", err);
}

bool Workspace::create_session(const std::string& title, Session* out, std::string* err,
                               const std::string& subagent_parent,
                               const std::string& subagent_run,
                               int subagent_index) const {
  StateLock lock(state_mutex());
  Session s;
  s.info.id = make_id("s_");
  s.info.title = title.empty() ? "新会话" : title;
  s.info.created_at = now_iso8601();
  s.info.updated_at = s.info.created_at;
  s.info.message_count = 0;
  s.info.subagent_parent = subagent_parent;
  s.info.subagent_run = subagent_run;
  s.info.subagent_index = subagent_index;
  if (!save_session(s, err)) return false;
  *out = s;
  return true;
}

bool Workspace::delete_session(const std::string& id, std::string* err) const {
  StateLock lock(state_mutex());
  const std::string dir = sessions_dir();
  const std::string path = session_file_for(dir, id);
  const std::string gz_path = session_gzip_file_for(dir, id);
  if (!path_exists(path) && !path_exists(gz_path)) {
    if (err) *err = "session not found: " + id;
    return false;
  }
  remove_path(path, false, nullptr);
  remove_path(gz_path, false, nullptr);
  // The trajectory is the audit trail of the very same session. Deleting the
  // conversation and leaving its turns behind on disk would keep the history
  // (and the search index) pointing at a conversation that no longer exists.
  const std::string traj = trajectory_file_path(run_dir_, id);
  remove_path(traj, false, nullptr);
  remove_path(traj + ".gz", false, nullptr);
  const std::string index_path = path_join(dir, "index.json");
  bool ok = false;
  nlohmann::json index = read_json_file(index_path, &ok);
  if (ok && index.is_array()) {
    nlohmann::json list = nlohmann::json::array();
    for (auto it = index.begin(); it != index.end(); ++it) {
      if (!it->is_object()) continue;
      auto id_it = it->find("id");
      if (id_it != it->end() && id_it->is_string() && id_it->get<std::string>() == id) continue;
      list.push_back(*it);
    }
    write_file_atomic(index_path, dump_json(list, 2) + "\n");
  }
  return true;
}

bool Workspace::gc_history(const HistoryGcLimits& limits, HistoryGcReport* report,
                            std::string* err) const {
  // The state lock for the whole run: the compression replaces a file with
  // its compressed twin, and a turn writing that session at the same moment
  // would lose its newest words ("the old file was compressed, the new one
  // was removed"). The lock is the same one the session writes use, so the
  // two cannot overlap. It is recursive, so delete_session() below may take
  // it again.
  StateLock lock(state_mutex());
  HistoryGcReport local;
  if (!report) report = &local;
  report->dry_run = limits.dry_run;

  const std::string dir = sessions_dir();
  const std::string traj_dir = path_join(run_dir_, "trajectories");
  const int64_t now_s = now_ms() / 1000;
  const bool do_it = !limits.dry_run;
  // Both passes remove a session the same way: delete it unless this is a dry
  // run; a failure is a note and the file is kept.
  auto gc_remove_session = [&](const std::string& id) {
    if (!do_it) return true;
    std::string del_err;
    if (delete_session(id, &del_err)) return true;
    report->notes.push_back("cannot delete session " + id + ": " + del_err);
    return false;
  };

  // ---- what is there ----------------------------------------------------
  // One entry per session: the plain file wins over a stale compressed copy.
  std::map<std::string, GcEntry> by_id;
  std::vector<DirEntryInfo> files;
  std::string list_err;
  if (list_directory(dir, &files, &list_err)) {
    for (std::size_t i = 0; i < files.size(); ++i) {
      if (files[i].is_dir) continue;
      const std::string id = session_id_from_file(files[i].name);
      if (id.empty()) continue;
      GcEntry e;
      e.id = id;
      e.path = files[i].path;
      e.mtime = files[i].mtime;
      e.size = static_cast<int64_t>(files[i].size);
      e.compressed = path_is_gzip(files[i].path);
      std::map<std::string, GcEntry>::iterator it = by_id.find(id);
      if (it == by_id.end() || (!it->second.compressed && e.compressed)) by_id[id] = e;
    }
  }
  std::vector<GcEntry> sessions;
  for (std::map<std::string, GcEntry>::const_iterator it = by_id.begin(); it != by_id.end(); ++it) {
    sessions.push_back(it->second);
  }
  // Newest first: the first `keep_recent` ones are the ones being worked on.
  std::sort(sessions.begin(), sessions.end(), [](const GcEntry& a, const GcEntry& b) {
    if (a.mtime != b.mtime) return a.mtime > b.mtime;
    return a.id < b.id;
  });

  std::map<std::string, GcEntry> traj_by_id;
  files.clear();
  if (list_directory(traj_dir, &files, &list_err)) {
    for (std::size_t i = 0; i < files.size(); ++i) {
      if (files[i].is_dir) continue;
      const std::string id = trajectory_id_from_file(files[i].name);
      if (id.empty()) continue;
      GcEntry e;
      e.id = id;
      e.path = files[i].path;
      e.mtime = files[i].mtime;
      e.size = static_cast<int64_t>(files[i].size);
      e.compressed = path_is_gzip(files[i].path);
      std::map<std::string, GcEntry>::iterator it = traj_by_id.find(id);
      if (it == traj_by_id.end() || (!it->second.compressed && e.compressed)) traj_by_id[id] = e;
    }
  }

  report->bytes_before = tree_size(run_dir_);

  // ---- 1. what is too old ----------------------------------------------
  const std::string age_cutoff =
      limits.max_age_days > 0
          ? iso8601_from_unix(now_s - static_cast<int64_t>(limits.max_age_days) * 86400)
          : std::string();
  const std::string cold_cutoff =
      limits.compress_after_days > 0
          ? iso8601_from_unix(now_s - static_cast<int64_t>(limits.compress_after_days) * 86400)
          : std::string();

  // What the age pass takes away: the compression pass must not count the
  // same file twice (a dry run would say "1 removed, 1 compressed" for one
  // file).
  std::vector<std::string> removed_ids;
  if (!age_cutoff.empty()) {
    // The age limit is an explicit statement about what is stale, so it does
    // not spare the newest sessions: a session nobody touched for 40 days is
    // 40 days old, whether it is the last one or not. (A session in use has a
    // fresh mtime - every save rewrites the file.)
    for (std::size_t i = 0; i < sessions.size(); ++i) {
      const GcEntry& e = sessions[i];
      if (e.mtime.empty() || e.mtime >= age_cutoff) continue;
      if (!gc_remove_session(e.id)) continue;
      report->sessions_removed++;
      report->removed_sessions.push_back(e.id);
      removed_ids.push_back(e.id);
      if (traj_by_id.count(e.id)) {
        report->trajectories_removed++;
        removed_ids.push_back(e.id);
      }
    }
    // A trajectory whose session is gone is an orphan: it belongs to a
    // conversation that was deleted, and it is pure disk.
    for (std::map<std::string, GcEntry>::const_iterator it = traj_by_id.begin();
         it != traj_by_id.end(); ++it) {
      if (by_id.count(it->first)) continue;
      const GcEntry& e = it->second;
      if (e.mtime.empty() || e.mtime >= age_cutoff) continue;
      if (do_it) remove_path(e.path, false, nullptr);
      report->trajectories_removed++;
      removed_ids.push_back(e.id);
    }
  }

  // ---- 2. what is cold: gzip it, do not lose it ------------------------
  if (!cold_cutoff.empty()) {
    for (std::size_t i = 0; i < sessions.size(); ++i) {
      const GcEntry& e = sessions[i];
      if (e.compressed) continue;
      if (e.mtime.empty() || e.mtime >= cold_cutoff) continue;
      if (std::find(removed_ids.begin(), removed_ids.end(), e.id) != removed_ids.end()) continue;
      if (!do_it) {
        report->sessions_compressed++;
        report->compressed_sessions.push_back(e.id);
        continue;
      }
      int64_t saved = 0;
      std::string gz_err;
      if (!gzip_file_in_place(e.path, &gz_err, &saved)) continue;
      report->sessions_compressed++;
      report->compressed_sessions.push_back(e.id);
      report->compressed_saved += saved;
    }
    for (std::map<std::string, GcEntry>::const_iterator it = traj_by_id.begin();
         it != traj_by_id.end(); ++it) {
      const GcEntry& e = it->second;
      if (e.compressed) continue;
      if (e.mtime.empty() || e.mtime >= cold_cutoff) continue;
      if (std::find(removed_ids.begin(), removed_ids.end(), e.id) != removed_ids.end()) continue;
      if (!do_it) {
        report->trajectories_compressed++;
        continue;
      }
      int64_t saved = 0;
      std::string gz_err;
      if (!gzip_file_in_place(e.path, &gz_err, &saved)) continue;
      report->trajectories_compressed++;
      report->compressed_saved += saved;
    }
  }

  // ---- 3. the day pages that are old enough ----------------------------
  // The day pages are memory, but they cannot grow for ever: the ones that
  // document a day older than the retention leave the working set. They are
  // MOVED to journal_archive/, never deleted - the day is still on disk, it
  // just stops being part of what the agent reads.
  {
    std::string archive_err;
    report->journal_pages_archived +=
        gc_journal_pages(kJournalRetentionDays, limits.dry_run, &archive_err);
    if (!archive_err.empty()) {
      report->notes.push_back("cannot archive the old day pages: " + archive_err);
    }
  }

  // ---- 4. over budget: the oldest sessions go --------------------------
  if (limits.max_bytes > 0) {
    // The budget is about the *history*: the roles are the user's own files
    // (like settings.yaml), the cleaner never removes them, so
    // counting them here would only make it delete sessions it cannot make
    // room for.
    int64_t size = tree_size(run_dir_);
    const int64_t roles_size = tree_size(roles_dir());
    if (roles_size > 0) size -= roles_size;
    if (size < 0) size = 0;
    for (std::size_t i = sessions.size(); i > static_cast<std::size_t>(limits.keep_recent); --i) {
      if (size <= limits.max_bytes) break;
      const GcEntry& e = sessions[i - 1];
      bool already_removed = false;
      for (std::size_t k = 0; k < report->removed_sessions.size(); ++k) {
        if (report->removed_sessions[k] == e.id) already_removed = true;
      }
      if (already_removed) continue;
      if (!gc_remove_session(e.id)) continue;
      report->sessions_removed++;
      report->removed_sessions.push_back(e.id);
      size -= e.size;
    }
    if (size > limits.max_bytes) {
      report->notes.push_back(
          "the run_dir is still over its budget: the rest is not history (logs, artifacts, "
          "indexes) and was left alone");
    }
  }

  report->bytes_after = do_it ? tree_size(run_dir_) : report->bytes_before;
  report->freed_bytes = report->bytes_before - report->bytes_after;
  return true;
}

bool Workspace::rename_session(const std::string& id, const std::string& title,
                               std::string* err) const {
  StateLock lock(state_mutex());
  Session s;
  if (!load_session(id, &s, err)) return false;
  s.info.title = title;
  s.info.updated_at = now_iso8601();
  return save_session(s, err);
}

bool Workspace::fork_session(const std::string& id, long long message_index,
                             const std::string& title, Session* out, std::string* err) const {
  // Snapshot the parent and write the child as one step: a turn appending to the
  // parent meanwhile would otherwise be half-copied or lost from the index.
  StateLock lock(state_mutex());
  Session parent;
  if (!load_session(id, &parent, err)) return false;
  if (parent.messages.empty()) {
    if (err) *err = "session has no messages to fork: " + id;
    return false;
  }

  // A fork point is a *turn*, not a bare message: everything through the
  // assistant (and tool) messages that answer the selected user message is
  // copied, so the child starts with a complete exchange instead of an
  // assistant turn whose tool calls have no results.
  std::size_t end = parent.messages.size();
  if (message_index >= 0) {
    // Compare as unsigned before narrowing: a huge index must not wrap into a
    // valid slot on a 32-bit build.
    const unsigned long long at_wide = static_cast<unsigned long long>(message_index);
    if (at_wide >= parent.messages.size()) {
      if (err) {
        *err = "message_index " + std::to_string(message_index) +
               " is past the end of the session (" +
               std::to_string(parent.messages.size()) + " messages)";
      }
      return false;
    }
    const std::size_t at = static_cast<std::size_t>(at_wide);
    if (parent.messages[at].role != "user") {
      if (err) {
        *err = "message " + std::to_string(message_index) + " is not a user message (role: " +
               parent.messages[at].role + ")";
      }
      return false;
    }
    end = parent.messages.size();
    for (std::size_t i = at + 1; i < parent.messages.size(); ++i) {
      if (parent.messages[i].role == "user") {
        end = i;
        break;
      }
    }
  }

  int turn = 0;
  for (std::size_t i = 0; i < end; ++i) {
    if (parent.messages[i].role == "user") ++turn;
  }

  Session child;
  child.info.id = make_id("s_");
  child.info.created_at = now_iso8601();
  child.info.updated_at = child.info.created_at;
  child.info.forked_from = id;
  child.info.fork_turn = turn;
  std::string chosen = trim(title);
  if (chosen.empty()) {
    std::string parent_title = parent.info.title.empty() ? std::string("会话") : parent.info.title;
    bool shortened = false;
    parent_title = truncate_utf8(parent_title, 48, &shortened);
    if (shortened) parent_title += "…";
    chosen = "分叉 " + std::to_string(turn) + " · " + parent_title;
  }
  child.info.title = derive_title(chosen);
  child.messages.assign(parent.messages.begin(), parent.messages.begin() + end);
  // A rolling summary that reaches past the fork describes messages the child
  // does not have, so it is dropped rather than replayed as a partial truth.
  if (parent.summary_upto > 0 && parent.summary_upto <= end) {
    child.summary = parent.summary;
    child.summary_upto = parent.summary_upto;
  }
  child.info.message_count = static_cast<int>(child.messages.size());
  if (!save_session(child, err)) return false;
  if (out) *out = child;
  return true;
}

bool Workspace::record_artifact(Session* session, const std::string& relative_path,
                                const std::string& tool, int turn) const {
  if (!session) return false;
  std::string rel = trim(relative_path);
  if (rel.empty()) return false;
  // Accept an absolute path inside the workspace too (tools report in both forms).
  if (!rel.empty() && (rel[0] == '/' || rel.find(':') == 1)) rel = display_path(rel);
  while (!rel.empty() && rel[0] == '.') {
    if (starts_with(rel, "./")) rel = rel.substr(2);
    else break;
  }
  // Internal state is not an output; listing sessions and trajectories would
  // bury the one report the user actually asked for.
  if (starts_with(rel, ".tea_agent_run/")) return false;
  if (artifact_is_build_noise(rel)) return false;

  const std::string absolute = resolve_path(rel, nullptr);
  if (absolute.empty() || !path_is_file(absolute)) return false;
  const uint64_t size = file_size(absolute);
  if (size == 0) return false;

  for (std::size_t i = 0; i < session->artifacts.size(); ++i) {
    SessionArtifact& a = session->artifacts[i];
    if (a.path != rel) continue;
    a.bytes = static_cast<long long>(size);
    a.created_at = now_iso8601();
    if (!tool.empty()) a.tool = tool;
    if (turn > 0) a.turn = turn;
    if (a.kind.empty()) a.kind = artifact_kind_for(rel);
    return true;
  }
  SessionArtifact a;
  a.path = rel;
  a.bytes = static_cast<long long>(size);
  a.kind = artifact_kind_for(rel);
  a.tool = tool;
  a.created_at = now_iso8601();
  a.turn = turn;
  session->artifacts.push_back(a);
  return true;
}

std::vector<std::string> Workspace::recent_artifacts(long long since_ms,
                                                    bool* truncated) const {
  if (truncated) *truncated = false;
  // A command cannot report what it wrote, so after one runs we look for files
  // that appeared or changed. The walk is bounded and filters by extension, so
  // a build (thousands of .o/.a/.d) produces nothing here.
  constexpr int kMaxDepth = 8;
  constexpr std::size_t kMaxVisited = 20000;
  // A command can produce far more than a handful of files (a render, an
  // export, a test run). 20 was low enough to silently hide results, so the
  // cap is higher; when it bites, the caller is told (see `truncated`).
  constexpr std::size_t kMaxResults = 200;
  static const char* const kSkipDirs[] = {
      ".git",      ".tea_agent_run", "node_modules", ".venv",        "venv",
      "__pycache__", "target",       "dist",         ".cache",       ".idea",
      ".vscode",   "build",          "build-arm64",  "build-win64",  "build-mingw",
      "build-msvc", "cmake-build-debug", "obj",      ".gradle",      "3rd",
  };

  std::vector<std::string> out;
  std::size_t visited = 0;
  // DirEntryInfo carries an ISO-8601 string; those sort lexicographically, so
  // converting the cut-off once is cheaper than parsing every mtime.
  const std::string since_iso = iso8601_from_unix(since_ms / 1000);

  struct Frame {
    std::string dir;
    int depth;
  };
  std::vector<Frame> stack;
  stack.push_back({root_, 0});
  while (!stack.empty() && visited < kMaxVisited && out.size() < kMaxResults) {
    const Frame frame = stack.back();
    stack.pop_back();
    std::vector<DirEntryInfo> entries;
    if (!list_directory(frame.dir, &entries, nullptr)) continue;
    for (std::size_t i = 0; i < entries.size() && visited < kMaxVisited; ++i) {
      ++visited;
      const DirEntryInfo& e = entries[i];
      if (e.is_dir) {
        if (frame.depth + 1 > kMaxDepth) continue;
        bool skip = false;
        for (std::size_t k = 0; k < sizeof(kSkipDirs) / sizeof(kSkipDirs[0]); ++k) {
          if (e.name == kSkipDirs[k]) {
            skip = true;
            break;
          }
        }
        if (!skip) stack.push_back({e.path, frame.depth + 1});
        continue;
      }
      if (artifact_is_build_noise(e.name)) continue;
      if (!e.mtime.empty() && e.mtime < since_iso) continue;
      out.push_back(display_path(e.path));
      if (out.size() >= kMaxResults) {
        // More may be hiding: the caller must say "and more" rather than
        // presenting a truncated list as the whole truth.
        if (truncated) *truncated = true;
        break;
      }
    }
  }
  return out;
}

}  // namespace tea
