// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// workspace_core.cpp -- the workspace itself: the index of the workspaces, the
/// settings of one, its roles, its system prompt and its experience log.
#include "workspace.h"
#include "workspace_internal.h"

#include <cstddef>
#include <utility>
#include <vector>

#include "env.h"
#include "log.h"
#include "state_lock.h"
#include "util.h"
#include "yaml-cpp/yaml.h"

namespace tea {
namespace {
const char* const kRunDirName = ".tea_agent_run";

/// The format of the workspace index (workspaces.json).
///
///   1 - "last_used_at" was stamped when the workspace was **added**;
///   2 - "last_used_at" means "when it was used" (a turn ran there, or
///       somebody switched to it in the UI).
///
/// An index of version 1 is migrated on load: those stamps are registration
/// times, not usage times.
const int kIndexVersion = 2;

const char* const kMemoryFileName = "memory.json";

/// Hard ceiling for `<run_dir>/agent.md`. The file is injected into the system
/// prompt of every turn, so an unbounded append would silently eat the context
/// window (and invalidate the prompt cache with every byte). 32 KB is far more
/// experience than a single project needs; past it the tool tells the model to
/// compact the file with op=replace.
constexpr std::size_t kAgentDocMaxBytes = 32u * 1024u;

/// Hard ceiling for `<run_dir>/system_prompt.md`. The file replaces the built-in
/// persona in every request, so a runaway paste would inflate every turn (and
/// swallow the context budget) instead of failing once. 64 KB is far more than
/// a real persona needs.
constexpr std::size_t kSystemPromptMaxBytes = 64u * 1024u;

/// What a brand-new agent.md starts as. The headings are a suggestion for both
/// the model and the human editing it; the guidance block above them explains
/// what belongs here (and what belongs in memory.json instead).
const char* const kAgentDocTemplate =
    "# agent.md - workspace experience (an index)\n"
    "\n"
    "Maintained with `toolkit_agent_doc`; edited by hand is fine too.\n"
    "\n"
    "It is an INDEX, not a document: one line per topic - a short description and\n"
    "**where the detail lives** (a file, a section, a memory note). This file is\n"
    "injected into the system prompt of every turn, so a paragraph written here is\n"
    "paid for on every turn - the detail belongs in the place the line points at:\n"
    "  * project-level (code, build, release, design) -> the repo's dev notes (in git)\n"
    "  * this machine / deployment / channel facts -> workspace memory\n"
    "  * what happened on a given day -> journal/YYYY-MM-DD.md\n"
    "  * reusable scripts -> .tea_agent_run/scripts/ (record the path, not the code)\n"
    "\n"
    "Keep it short: one line per entry, delete what is no longer true instead of piling\n"
    "up history.\n"
    "\n"
    "## Overview\n"
    "\n"
    "## Commands & scripts worth reusing\n"
    "\n"
    "## Pitfalls\n"
    "\n"
    "## Conventions\n";

/// The template as it was before 2026-12-08. A workspace opened with an
/// older binary still carries this text; it says just as little as the new
/// one, so it must still count as pristine (otherwise importing a workspace
/// bundle would report a conflict over a file that holds nothing).
const char* const kAgentDocTemplateLegacy =
    "# agent.md - workspace experience\n"
    "\n"
    "Accumulated by the agent for THIS workspace. Maintained with `toolkit_agent_doc`;\n"
    "edited by hand is fine too. Keep it short: one line per entry, delete what is no\n"
    "longer true instead of piling up history. Reusable scripts live in `.tea_agent_run/scripts/`.\n"
    "\n"
    "## Overview\n"
    "\n"
    "## Commands & scripts worth reusing\n"
    "\n"
    "## Pitfalls\n"
    "\n"
    "## Conventions\n";
}  // namespace
// ---------------------------------------------------------------------------
// WorkspaceEntry
// ---------------------------------------------------------------------------
nlohmann::json WorkspaceEntry::to_json() const {
  nlohmann::json j = nlohmann::json::object();
  j["id"] = id;
  j["name"] = name;
  j["path"] = path;
  j["run_dir"] = run_dir.empty() ? path_join(path, kRunDirName) : run_dir;
  j["created_at"] = created_at;
  j["last_used_at"] = last_used_at;
  if (!last_session_id.empty()) j["last_session_id"] = last_session_id;
  j["exists"] = exists;
  j["sessions"] = sessions;
  j["writable"] = writable;
  if (!write_error.empty()) j["write_error"] = write_error;
  return j;
}

WorkspaceEntry WorkspaceEntry::from_json(const nlohmann::json& j) {
  WorkspaceEntry e;
  if (!j.is_object()) return e;
  auto str_of = [&](const char* key) -> std::string {
    auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return std::string();
    return it->get<std::string>();
  };
  e.id = str_of("id");
  e.name = str_of("name");
  e.path = str_of("path");
  e.run_dir = str_of("run_dir");
  e.created_at = str_of("created_at");
  e.last_used_at = str_of("last_used_at");
  e.last_session_id = str_of("last_session_id");
  e.exists = path_is_dir(e.path);
  if (e.run_dir.empty() && !e.path.empty()) e.run_dir = path_join(e.path, kRunDirName);
  // The flags on disk are only a cache: refresh_flags() re-probes them, so a
  // workspace that was read-only yesterday and is writable today is reported
  // as writable.
  auto writable_it = j.find("writable");
  if (writable_it != j.end() && writable_it->is_boolean()) e.writable = writable_it->get<bool>();
  e.write_error = str_of("write_error");
  return e;
}

// ---------------------------------------------------------------------------
// WorkspaceRegistry
// ---------------------------------------------------------------------------
bool WorkspaceRegistry::load(const std::string& tea_home, std::string* err) {
  index_path_ = path_join(tea_home, "workspaces.json");
  entries_.clear();
  if (!path_exists(index_path_)) return true;

  std::string text;
  if (!read_file(index_path_, &text)) {
    if (err) *err = "cannot read workspace index: " + index_path_;
    return false;
  }
  // The index format:
  //   1 - "last_used_at" was stamped when the workspace was **added** (and
  //       again when it was registered a second time), so the field said
  //       "when it was registered", not "when it was used";
  //   2 - "last_used_at" means what it says: the last time a turn ran there
  //       or somebody switched to it.
  //
  // An index of version 1 therefore carries registration times in that field.
  // They are dropped on load (the registration time is in `created_at`
  // anyway), and the index is written back as version 2.
  int version = 1;
  bool migrate = false;
  try {
    nlohmann::json j = nlohmann::json::parse(text);
    const nlohmann::json* list = nullptr;
    if (j.is_object()) {
      if (j.contains("version") && j["version"].is_number_integer()) {
        version = j["version"].get<int>();
      }
      auto it = j.find("workspaces");
      if (it != j.end() && it->is_array()) list = &(*it);
    } else if (j.is_array()) {
      list = &j;
    }
    migrate = version < kIndexVersion;
    if (list) {
      for (auto it = list->begin(); it != list->end(); ++it) {
        WorkspaceEntry e = WorkspaceEntry::from_json(*it);
        if (e.id.empty() && !e.path.empty()) e.id = make_id("ws_");
        if (migrate) e.last_used_at.clear();
        if (!e.path.empty()) entries_.push_back(e);
      }
    }
  } catch (const std::exception& e) {
    if (err) *err = std::string("cannot parse workspace index ") + index_path_ + ": " + e.what();
    return false;
  }
  refresh_flags();
  LOG_INFO("workspaces: loaded ", entries_.size(), " entr(ies) from ", index_path_);
  if (migrate) {
    LOG_INFO("workspaces: the index is from an older version - the \"last used\" stamps in it "
             "were registration times; they are dropped");
    std::string save_err;
    if (!save(&save_err)) LOG_WARN("workspaces: cannot write the migrated index: ", save_err);
  }
  return true;
}

bool WorkspaceRegistry::save(std::string* err) const {
  StateLock lock(state_mutex());
  nlohmann::json root = nlohmann::json::object();
  root["version"] = kIndexVersion;
  root["updated_at"] = now_iso8601();
  nlohmann::json list = nlohmann::json::array();
  for (std::size_t i = 0; i < entries_.size(); ++i) list.push_back(entries_[i].to_json());
  root["workspaces"] = list;
  const std::string parent = path_parent(index_path_);
  if (!parent.empty()) make_dirs(parent);
  std::string write_err;
  if (!write_file_atomic(index_path_, dump_json(root, 2) + "\n", &write_err)) {
    // Remember it: the caller has to tell the user that the registration is
    // not on disk, because it is gone after a restart.
    last_save_error_ = write_err;
    if (err) *err = write_err;
    return false;
  }
  last_save_error_.clear();
  return true;
}

void WorkspaceRegistry::refresh_flags() {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    WorkspaceEntry& e = entries_[i];
    e.exists = path_is_dir(e.path);
    if (e.run_dir.empty()) e.run_dir = path_join(e.path, kRunDirName);
    e.writable = true;
    e.write_error.clear();
    if (!e.exists) {
      e.writable = false;
      e.write_error = "workspace directory does not exist: " + e.path;
    } else {
      // A real write, so the answer is the truth and not a guess.
      std::string reason;
      if (!probe_dir_writable(e.run_dir, &reason)) {
        e.writable = false;
        e.write_error = reason;
      }
    }
    e.sessions = 0;
    const std::string sessions_dir = path_join(e.run_dir, "sessions");
    if (path_is_dir(sessions_dir)) {
      std::vector<DirEntryInfo> files;
      std::string err;
      if (list_directory(sessions_dir, &files, &err)) {
        for (std::size_t k = 0; k < files.size(); ++k) {
          if (files[k].is_dir) continue;
          if (files[k].name == "index.json") continue;
          if (path_extension(files[k].name) != ".json") continue;
          ++e.sessions;
        }
      }
    }
  }
}

WorkspaceEntry* WorkspaceRegistry::find(const std::string& id) {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    if (entries_[i].id == id) return &entries_[i];
  }
  return nullptr;
}

const WorkspaceEntry* WorkspaceRegistry::find(const std::string& id) const {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    if (entries_[i].id == id) return &entries_[i];
  }
  return nullptr;
}

WorkspaceEntry* WorkspaceRegistry::find_by_path(const std::string& path) {
  const std::string want = path_canonical(path);
#ifdef _WIN32
  const std::string want_l = to_lower(want);
#else
  const std::string& want_l = want;
#endif
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    const std::string have = path_canonical(entries_[i].path);
#ifdef _WIN32
    if (to_lower(have) == want_l) return &entries_[i];
#else
    if (have == want_l) return &entries_[i];
#endif
  }
  return nullptr;
}

WorkspaceEntry* WorkspaceRegistry::add(const std::string& path_in, const std::string& name,
                                       std::string* err) {
  std::string path = expand_user(trim(path_in));
  if (path.empty()) {
    if (err) *err = "workspace path is empty";
    return nullptr;
  }
  path = path_absolute(path);
  if (!path_exists(path)) {
    if (err) *err = "workspace path does not exist: " + path;
    return nullptr;
  }
  if (!path_is_dir(path)) {
    if (err) *err = "workspace path is not a directory: " + path;
    return nullptr;
  }
  path = path_canonical(path);

  if (WorkspaceEntry* existing = find_by_path(path)) {
    if (!name.empty()) existing->name = name;
    if (existing->id.empty()) existing->id = make_id("ws_");
    if (existing->created_at.empty()) existing->created_at = now_iso8601();
    // Registering a workspace is **not** using it: the "last used" stamp is
    // for the people who work in it (see touch()). Overwriting it here would
    // put every freshly added project on top of the list - the opposite of
    // what the list is for.
    refresh_flags();
    std::string save_err;
    if (!save(&save_err)) LOG_WARN("workspaces: cannot update the index: ", save_err);
    return existing;
  }

  WorkspaceEntry e;
  e.id = make_id("ws_");
  e.name = name.empty() ? path_filename(path) : name;
  if (e.name.empty()) e.name = path;
  e.path = path;
  e.run_dir = path_join(path, kRunDirName);
  e.created_at = now_iso8601();
  // Empty until it is used: a workspace nobody worked in yet keeps its place
  // in the registration order.
  e.last_used_at.clear();
  e.exists = true;
  entries_.push_back(e);
  refresh_flags();
  std::string save_err;
  if (!save(&save_err)) LOG_WARN("workspaces: cannot update the index: ", save_err);
  return &entries_.back();
}

bool WorkspaceRegistry::touch(const std::string& id) {
  // The state lock covers the change **and** the write: the index is one file
  // that every workspace shares, and a half-written one loses a registration.
  // (save() takes the same lock; it is recursive on purpose.)
  StateLock lock(state_mutex());
  WorkspaceEntry* e = find(id);
  if (e == nullptr) return false;
  const std::string stamp = now_iso8601_ms();
  if (e->last_used_at == stamp) return true;
  e->last_used_at = stamp;
  std::string save_err;
  if (!save(&save_err)) LOG_WARN("workspaces: cannot update the index: ", save_err);
  return true;
}

bool WorkspaceRegistry::set_run_dir(const std::string& id, const std::string& dir) {
  WorkspaceEntry* e = find(id);
  if (!e) return false;
  e->run_dir = dir;
  std::string save_err;
  if (!save(&save_err)) LOG_WARN("workspaces: cannot update the index: ", save_err);
  return true;
}

bool WorkspaceRegistry::remove(const std::string& id, std::string* err) {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    if (entries_[i].id != id) continue;
    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
    return save(err);
  }
  if (err) *err = "workspace not found: " + id;
  return false;
}

// ---------------------------------------------------------------------------
// Workspace
// ---------------------------------------------------------------------------
std::string Workspace::sessions_dir() const { return path_join(run_dir_, "sessions"); }

std::string Workspace::memory_file() const {
  return path_join(path_join(run_dir_, "memory"), kMemoryFileName);
}

std::string Workspace::log_file() const {
  return path_join(path_join(run_dir_, "logs"), "agent.log");
}

std::string Workspace::tmp_dir() const { return path_join(run_dir_, "tmp"); }

std::string Workspace::meta_file() const { return path_join(run_dir_, "meta.json"); }

std::string Workspace::artifacts_dir() const { return path_join(run_dir_, "artifacts"); }

bool Workspace::open(const WorkspaceEntry& entry, const Settings& base_settings, std::string* err) {
  // Seeding the run directory is also a read-modify-write ("create it if missing");
  // two threads opening the same workspace at once would otherwise race on it.
  StateLock lock(state_mutex());
  entry_ = entry;
  settings_ = base_settings;
  root_ = path_canonical(entry.path);
  if (root_.empty() || !path_is_dir(root_)) {
    if (err) *err = "workspace directory does not exist: " + entry.path;
    return false;
  }
  entry_.path = root_;
  // The runtime data normally lives inside the project, but it may point
  // elsewhere: a project the process may not write to is still a usable
  // workspace, with its sessions, log and memory in the tea home.
  run_dir_ = entry_.run_dir.empty() ? path_join(root_, kRunDirName) : entry_.run_dir;

  // NOTE: keep these as owned strings - taking c_str() from temporaries here
  // used to leave the array full of dangling pointers.
  std::vector<std::string> dirs;
  dirs.push_back(run_dir_);
  dirs.push_back(sessions_dir());
  dirs.push_back(tmp_dir());
  dirs.push_back(artifacts_dir());
  dirs.push_back(path_parent(log_file()));
  dirs.push_back(path_parent(memory_file()));
  dirs.push_back(scripts_dir());
  dirs.push_back(roles_dir());
  for (std::size_t i = 0; i < dirs.size(); ++i) {
    if (dirs[i].empty()) continue;
    std::string reason;
    if (!make_dirs(dirs[i], &reason)) {
      // The OS reason travels with the message: "Access is denied" points at
      // the sandbox or the read-only mount, a bare path does not.
      if (err) *err = "cannot create " + dirs[i] + (reason.empty() ? "" : ": " + reason);
      return false;
    }
  }

  if (!path_exists(meta_file())) {
    nlohmann::json meta = nlohmann::json::object();
    meta["schema"] = 1;
    meta["id"] = entry_.id;
    meta["name"] = entry_.name;
    meta["path"] = root_;
    meta["created_at"] = entry_.created_at.empty() ? now_iso8601() : entry_.created_at;
    write_file_atomic(meta_file(), dump_json(meta, 2) + "\n");
  }
  if (!path_exists(memory_file())) {
    nlohmann::json mem = nlohmann::json::object();
    mem["notes"] = nlohmann::json::array();
    write_file_atomic(memory_file(), dump_json(mem, 2) + "\n");
  }
  // agent.md is the workspace's experience log (see load_agent_doc). Seeded so
  // the file is discoverable - by the model (it is injected into the prompt)
  // and by whoever opens .tea_agent_run/ - instead of appearing only after the
  // first append.
  if (!path_exists(agent_doc_file())) {
    write_file_atomic(agent_doc_file(), kAgentDocTemplate);
  }
  // Per-workspace overrides land on top of the machine-level settings, so a
  // project can pin its own shell/timeouts/system prompt. Loaded once here and
  // kept for the process lifetime to keep the prompt prefix stable.
  if (path_exists(settings_file())) {
    std::string load_err;
    if (!apply_settings_yaml(&settings_, settings_file(), &load_err)) {
      LOG_WARN("workspace ", entry_.id, ": ignoring ", settings_file(), ": ", load_err);
    } else {
      LOG_DEBUG("workspace ", entry_.id, ": applied ", settings_file());
    }
  }
  // The CLI flag is a floor: a workspace settings.yaml may tighten the boundary
  // but not re-open a lift the operator asked for on the command line.
  if (settings_.force_allow_outside_workspace) settings_.allow_outside_workspace = true;

  instructions_.clear();
  if (path_exists(instructions_file())) {
    std::string text;
    if (read_file(instructions_file(), &text, 64u * 1024u)) {
      instructions_ = trim(text);
      if (!instructions_.empty()) {
        LOG_INFO("workspace ", entry_.id, ": loaded ", instructions_file(), " (",
                 instructions_.size(), " bytes)");
      }
    }
  }

  free_bytes_ = free_space_bytes(root_);

  Logger::instance().add_sink(entry_.id, log_file());
  return true;
}

std::string Workspace::settings_file() const {
  return path_join(run_dir_, "settings.yaml");
}

std::string Workspace::instructions_file() const {
  return path_join(run_dir_, "instructions.md");
}

std::string Workspace::system_prompt_file() const {
  return path_join(run_dir_, "system_prompt.md");
}

std::string Workspace::agent_doc_file() const {
  return path_join(run_dir_, "agent.md");
}

std::size_t Workspace::system_prompt_max_bytes() const {
  return kSystemPromptMaxBytes;
}

std::string Workspace::roles_dir() const {
  return path_join(run_dir_, "roles");
}

std::string Workspace::role_file(const std::string& id) const {
  return path_join(roles_dir(), id + ".yaml");
}

RoleSet Workspace::load_roles() const {
  RoleSet set = RoleSet::load(roles_dir());
  // The built-in templates are part of the program, not files here: the
  // workspace holds the roles the user made. A workspace file with the same
  // id wins - it is the user's own version of that role, and deleting the
  // file brings the template back.
  const std::vector<std::pair<std::string, std::string>>& builtins = builtin_roles();
  for (std::size_t i = 0; i < builtins.size(); ++i) {
    if (set.find(builtins[i].first) != nullptr) continue;
    Role role;
    std::string err;
    if (!builtin_role(builtins[i].first, &role, &err)) {
      LOG_WARN("workspace ", entry_.id, ": ", err);
      continue;
    }
    set.add(role);
  }
  return set;
}

bool Workspace::role_has_file(const std::string& id) const {
  return path_exists(role_file(id));
}

std::string Workspace::current_role_id() const {
  // Fresh on purpose: the pointer is what the user switches, and the switch
  // has to reach the next turn without reopening the workspace. The settings
  // of the workspace itself are read once (the prompt prefix must stay
  // stable), so this one file is parsed again here.
  std::string text;
  if (path_exists(settings_file()) && read_file(settings_file(), &text, 1024u * 1024u)) {
    try {
      const YAML::Node root = YAML::Load(text);
      if (root && root.IsMap()) {
        const YAML::Node block = root["settings"] ? root["settings"] : root;
        if (block && block.IsMap()) {
          const YAML::Node value = block["role"];
          if (value && value.IsScalar()) return trim(value.as<std::string>());
        }
      }
    } catch (const std::exception&) {
      // A settings.yaml that does not parse keeps the value it had when the
      // workspace was opened; the workspace already logged the reason.
    }
  }
  return trim(settings_.role);
}

bool Workspace::set_current_role(const std::string& id, std::string* err) {
  const std::string clean = trim(id);
  if (!clean.empty()) {
    if (!valid_role_id(clean)) {
      if (err) *err = "'" + clean + "' is not a usable role name";
      return false;
    }
    // The role must exist: a file of this workspace, or one of the built-in
    // templates (they live in the program, not in a file).
    if (!role_has_file(clean) && builtin_role_text(clean).empty()) {
      if (err) *err = "no such role in this workspace: " + clean;
      return false;
    }
  }
  if (!write_setting_string("role", clean, err)) return false;
  settings_.role = clean;
  LOG_INFO("workspace ", entry_.id, ": the role is now ", clean.empty() ? "(none)" : clean,
           " (applies from the next turn on)");
  return true;
}

bool Workspace::write_setting_bool(const std::string& key, bool value, std::string* err) {
  return write_setting_line(key, value ? "true" : "false", err);
}

bool Workspace::write_setting_int(const std::string& key, int value, std::string* err) {
  return write_setting_line(key, std::to_string(value), err);
}

bool Workspace::write_setting_string(const std::string& key, const std::string& value,
                                     std::string* err) {
  // YAML-quoted: an id may hold characters a bare scalar would read as
  // something else (a colon, a hash, a leading quote).
  std::string quoted = "\"";
  for (std::size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (c == '"' || c == '\\') quoted += '\\';
    quoted += c;
  }
  quoted += "\"";
  return write_setting_line(key, quoted, err);
}

bool Workspace::write_setting_line(const std::string& key, const std::string& value_literal,
                                   std::string* err) {
  StateLock lock(state_mutex());
  const std::string path = settings_file();
  const std::string literal = std::string(key) + ": " + value_literal;
  const std::string indent_unit = "  ";

  std::string text;
  if (path_exists(path)) {
    if (!read_file(path, &text, 1024u * 1024u)) {
      if (err) *err = "cannot read " + path;
      return false;
    }
  }

  // Refuse to edit something we cannot understand: a hand-written settings.yaml
  // with a syntax error should keep failing loudly (the workspace already logs a
  // WARN for it) instead of being quietly replaced by a file we generated.
  bool has_settings_block = false;
  if (!trim(text).empty()) {
    try {
      const YAML::Node root = YAML::Load(text);
      if (!root || !root.IsMap()) {
        if (err) *err = path + " is not a YAML mapping";
        return false;
      }
      const YAML::Node block = root["settings"];
      if (block) {
        if (!block.IsMap()) {
          if (err) *err = path + ": 'settings' is not a mapping";
          return false;
        }
        has_settings_block = true;
      }
    } catch (const std::exception& e) {
      if (err) *err = std::string("cannot parse ") + path + ": " + e.what();
      return false;
    }
  }

  const bool crlf = text.find("\r\n") != std::string::npos;
  const std::string nl = crlf ? "\r\n" : "\n";
  std::vector<std::string> lines;
  {
    std::string cur;
    for (std::size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\n') {
        if (!cur.empty() && cur.back() == '\r') cur.pop_back();
        lines.push_back(cur);
        cur.clear();
      } else {
        cur.push_back(text[i]);
      }
    }
    if (!cur.empty()) lines.push_back(cur);
  }

  // Indentation of a line, tabs counted as one column (every settings.yaml in the
  // wild uses spaces, and a mixed file is not worth being clever about).
  // Returns npos for blank and comment-only lines, which take no part in the
  // structure but must be kept.
  const auto content_indent = [](const std::string& line) -> std::size_t {
    std::size_t k = 0;
    while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
    if (k >= line.size() || line[k] == '#') return std::string::npos;
    return k;
  };
  const auto trimmed = [](const std::string& line) -> std::string {
    std::size_t a = 0;
    while (a < line.size() && (line[a] == ' ' || line[a] == '\t')) ++a;
    std::size_t b = line.size();
    while (b > a && (line[b - 1] == ' ' || line[b - 1] == '\r' || line[b - 1] == '\t')) --b;
    return line.substr(a, b - a);
  };

  bool written = false;

  if (has_settings_block) {
    // Locate the top-level `settings:` line, then walk its direct children.
    std::size_t start = lines.size();
    std::size_t child_indent = std::string::npos;
    for (std::size_t i = 0; i < lines.size(); ++i) {
      if (content_indent(lines[i]) != 0) continue;
      if (trimmed(lines[i]) == "settings:") {
        start = i;
        break;
      }
    }
    if (start == lines.size()) {
      // Parsed as a block but the key is spelled differently (flow style, or
      // `settings :`); refuse rather than guess where to put the line.
      if (err) *err = path + ": cannot locate the 'settings:' line to edit";
      return false;
    }
    std::size_t end = lines.size();
    for (std::size_t i = start + 1; i < lines.size(); ++i) {
      const std::size_t ind = content_indent(lines[i]);
      if (ind == std::string::npos) continue;                 // blank / comment
      if (ind == 0) { end = i; break; }                       // next top-level key
      if (child_indent == std::string::npos) child_indent = ind;
    }
    if (child_indent == std::string::npos) child_indent = indent_unit.size();

    std::size_t replace_at = lines.size();
    for (std::size_t i = start + 1; i < end; ++i) {
      const std::size_t ind = content_indent(lines[i]);
      if (ind != child_indent) continue;                      // nested deeper
      const std::string t = trimmed(lines[i]);
      if (t.compare(0, key.size(), key) != 0) continue;
      if (t.size() <= key.size() || t[key.size()] != ':') continue;
      replace_at = i;
      break;
    }

    const std::string body = std::string(child_indent, ' ') + literal;
    if (replace_at != lines.size()) {
      lines[replace_at] = body;
    } else {
      // Insert after the last non-blank line of the block so a trailing comment
      // stays attached to whatever it was commenting on.
      std::size_t insert_at = end;
      while (insert_at > start + 1 && content_indent(lines[insert_at - 1]) == std::string::npos) {
        --insert_at;
      }
      lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at), body);
    }
    written = true;
  } else if (trim(text).empty()) {
    lines.clear();
    lines.push_back("# Per-workspace overrides; see README「按工作区覆盖设置」.");
    lines.push_back("settings:");
    lines.push_back(indent_unit + literal);
    written = true;
  } else {
    // A flat settings file: apply_settings_yaml accepts `key: value` at the top
    // level too, so edit it in place rather than reshaping the file into a
    // `settings:` block the operator never wrote.
    std::size_t replace_at = lines.size();
    for (std::size_t i = 0; i < lines.size(); ++i) {
      if (content_indent(lines[i]) != 0) continue;
      const std::string t = trimmed(lines[i]);
      if (t.compare(0, key.size(), key) != 0) continue;
      if (t.size() <= key.size() || t[key.size()] != ':') continue;
      replace_at = i;
      break;
    }
    if (replace_at != lines.size()) {
      lines[replace_at] = literal;
    } else {
      std::size_t insert_at = lines.size();
      while (insert_at > 0 && content_indent(lines[insert_at - 1]) == std::string::npos) {
        --insert_at;
      }
      lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at), literal);
    }
    written = true;
  }

  if (!written) {
    if (err) *err = "could not locate a place for '" + std::string(key) + "' in " + path;
    return false;
  }

  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    out += lines[i];
    out += nl;
  }
  if (!write_file_atomic(path, out, err)) return false;

  // Reflect the change in this object so the caller does not have to reopen the
  // workspace to see it. Everything the file does not mention keeps whatever the
  // CLI / machine-level settings gave it.
  std::string apply_err;
  if (!apply_settings_yaml(&settings_, path, &apply_err)) {
    if (err) *err = apply_err;
    return false;
  }
  if (settings_.force_allow_outside_workspace) settings_.allow_outside_workspace = true;
  LOG_INFO("workspace ", entry_.id, ": ", key, " = ", value_literal, " written to ",
           display_path(path));
  return true;
}

std::string Workspace::load_system_prompt(bool* custom) const {
  if (custom) *custom = false;
  if (!path_exists(system_prompt_file())) return std::string();
  std::string text;
  if (!read_file(system_prompt_file(), &text, kSystemPromptMaxBytes)) return std::string();
  if (custom) *custom = !trim(text).empty();
  return text;
}

bool Workspace::save_system_prompt(const std::string& content, std::string* err) const {
  StateLock lock(state_mutex());
  if (content.size() > kSystemPromptMaxBytes) {
    if (err) {
      *err = "system_prompt.md would be " + std::to_string(content.size()) + " bytes; the limit is " +
             std::to_string(kSystemPromptMaxBytes) + ". Shorten it and write it again.";
    }
    return false;
  }
  // An empty file is the documented "use the default" state, so whitespace-only
  // input is normalised to an empty file rather than a file full of blanks.
  std::string body = trim(content);
  if (!body.empty()) body += "\n";
  return write_file_atomic(system_prompt_file(), body, err);
}

std::string Workspace::scripts_dir() const {
  return path_join(run_dir_, "scripts");
}

std::string Workspace::load_agent_doc(bool* truncated) const {
  if (truncated) *truncated = false;
  std::string text;
  bool cut = false;
  if (!read_file(agent_doc_file(), &text, kAgentDocMaxBytes, &cut)) return std::string();
  if (truncated) *truncated = cut;
  return text;
}

bool Workspace::agent_doc_is_pristine() const {
  std::string text;
  if (!read_file(agent_doc_file(), &text)) return true;  // no file at all
  const std::string body = trim(text);
  return body == trim(kAgentDocTemplate) || body == trim(kAgentDocTemplateLegacy);
}

bool Workspace::save_agent_doc(const std::string& content, std::string* err) const {
  StateLock lock(state_mutex());
  if (content.size() > kAgentDocMaxBytes) {
    if (err) {
      *err = "agent.md would be " + std::to_string(content.size()) + " bytes; the limit is " +
             std::to_string(kAgentDocMaxBytes) + ". Compact it (merge or drop stale entries) " +
             "and write it again.";
    }
    return false;
  }
  // Normalise the tail: exactly one trailing newline, and a whitespace-only
  // document becomes an empty file instead of a lone blank line.
  std::string body = content;
  while (!body.empty() && (body.back() == '\n' || body.back() == '\r' || body.back() == ' ' ||
                           body.back() == '\t')) {
    body.pop_back();
  }
  if (!body.empty()) body += "\n";
  return write_file_atomic(agent_doc_file(), body, err);
}

bool Workspace::append_agent_doc(const std::string& text, std::string* err) const {
  // Read-modify-write on a file the model appends to from several turns at once.
  StateLock lock(state_mutex());
  const std::string body = trim(text);
  if (body.empty()) {
    if (err) *err = "text is empty";
    return false;
  }
  std::string current;
  bool existing = path_exists(agent_doc_file());
  if (existing) {
    bool cut = false;
    if (!read_file(agent_doc_file(), &current, 0, &cut)) {
      if (err) *err = "cannot read " + agent_doc_file();
      return false;
    }
  } else {
    current = std::string(kAgentDocTemplate);
  }
  if (!current.empty() && current.back() != '\n') current += "\n";
  // A dated bullet, not a heading: entries stay one glance apart and the file
  // does not grow a new section for every single observation.
  current += "- " + now_iso8601() + " " + replace_all(body, "\n", "\n  ") + "\n";
  if (current.size() > kAgentDocMaxBytes) {
    if (err) {
      *err = "agent.md is at its " + std::to_string(kAgentDocMaxBytes) + " byte limit; read it, " +
             "merge or drop stale entries, and rewrite it with toolkit_agent_doc op=replace";
    }
    return false;
  }
  return write_file_atomic(agent_doc_file(), current, err);
}

void Workspace::set_allowed_roots(const std::vector<std::string>& roots) {
  allowed_roots_.clear();
  for (std::size_t i = 0; i < roots.size(); ++i) {
    const std::string trimmed = trim(roots[i]);
    if (trimmed.empty()) continue;
    allowed_roots_.push_back(path_absolute(expand_user(trimmed)));
  }
}

std::string Workspace::resolve_path(const std::string& path_in, std::string* err) const {
  std::string p = trim(path_in);
  if (p.size() >= 2 && ((p.front() == '"' && p.back() == '"') || (p.front() == '\'' && p.back() == '\''))) {
    p = p.substr(1, p.size() - 2);
  }
  p = expand_user(p);
  if (p.empty()) {
    if (err) *err = "path is empty";
    return std::string();
  }
  const std::string full =
      path_is_absolute(p) ? path_absolute(p) : path_absolute(path_join(root_, p));
  if (!settings_.allow_outside_workspace && !path_is_within(full, root_)) {
    // A turn may be granted extra directories (the task queue does it per
    // task). They count as inside the boundary.
    for (std::size_t i = 0; i < allowed_roots_.size(); ++i) {
      if (path_is_within(full, allowed_roots_[i])) return full;
    }
    if (err) {
      std::string extra;
      for (std::size_t i = 0; i < allowed_roots_.size(); ++i) {
        extra += (extra.empty() ? "" : ", ");
        extra += allowed_roots_[i];
      }
      *err = "path escapes the workspace: '" + p + "' (workspace root: " + root_ +
             (extra.empty() ? "" : ("; allowed in this turn: " + extra)) + ")";
    }
    return std::string();
  }
  return full;
}

std::string Workspace::display_path(const std::string& absolute) const {
  if (path_is_within(absolute, root_)) {
    std::string rel = absolute.substr(root_.size());
    while (!rel.empty() && (rel.front() == '/' || rel.front() == '\\')) rel.erase(0, 1);
    if (rel.empty()) return ".";
    std::string out;
    for (std::size_t i = 0; i < rel.size(); ++i) out += (rel[i] == '\\') ? '/' : rel[i];
    return out;
  }
  return absolute;
}

std::vector<std::string> Workspace::tail_log(std::size_t max_lines) const {
  std::vector<std::string> lines;
  const std::string path = log_file();
  if (!path_exists(path)) return lines;
  std::string data;
  if (!read_file_tail(path, 512u * 1024u, &data)) return lines;
  lines = split_lines(data);
  // The first line is probably cut in half when we started mid-file.
  if (data.size() >= 512u * 1024u && !lines.empty()) lines.erase(lines.begin());
  if (max_lines > 0 && lines.size() > max_lines) {
    lines.erase(lines.begin(),
                lines.begin() + static_cast<std::ptrdiff_t>(lines.size() - max_lines));
  }
  return lines;
}

void Workspace::log(const std::string& level, const std::string& message) const {
  const std::string tag = entry_.id.empty() ? entry_.name : entry_.id;
  Logger::instance().write(log_level_from_string(level), tag, message);
}

std::string Workspace::derive_title(const std::string& text) {
  std::string t = trim(text);
  const std::size_t nl = t.find_first_of("\r\n");
  if (nl != std::string::npos) t = t.substr(0, nl);
  t = trim(t);
  bool truncated = false;
  std::string out = truncate_utf8(t, 80, &truncated);
  if (truncated) out += "...";
  if (out.empty()) out = "新会话";
  return out;
}

}  // namespace tea
