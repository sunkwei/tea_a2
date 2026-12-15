// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_routes_dirs.cpp -- what is on this machine's disk.
#include "server_internal.h"

namespace tea {
void ApiServer::Impl::install_dirs_routes(httplib::Server& svr) {
  // The web UI draws its own folder picker, so it needs to know what this
  // machine has on disk. It asks **us**, not the browser: a path the browser
  // hands back belongs to the browser's machine, and the agent has to open
  // the workspace on *this* machine. (On WSL2 the two are not even the same
  // filesystem - the browser sees C:\Users\me, the agent sees
  // /mnt/c/Users/me - so a browser-side path would simply not open here.)
  svr.Get("/api/dirs", [this](const httplib::Request& req, httplib::Response& res) {
    handle_dirs_root(req, res);
  });
}

void ApiServer::Impl::handle_dirs_root(const httplib::Request& req, httplib::Response& res) {
  // `path` is a directory on this machine. Empty means the home directory -
  // that is where projects usually are, and it is the one path that is
  // spelled the same way everywhere.
  const std::string raw = trim(req.has_param("path") ? req.get_param_value("path") : std::string());
  const std::string dir = raw.empty() ? home_dir() : expand_user(raw);
  if (!path_is_absolute(dir)) {
    send_error(res, 400, "bad_path",
     "the directory must be a full path on this machine, e.g. /home/me/project (got '" + raw + "')");
    return;
  }
  if (!path_exists(dir)) {
    send_error(res, 404, "not_found", "no such directory: " + dir);
    return;
  }
  if (!path_is_dir(dir)) {
    send_error(res, 400, "not_a_directory", "not a directory: " + dir);
    return;
  }
  std::vector<DirEntryInfo> entries;
  std::string err;
  if (!list_directory(dir, &entries, &err)) {
    send_error(res, 400, "list_failed", err);
    return;
  }
  // Only the sub-directories: this list is a folder picker, and a file is
  // not something one can become a workspace with.
  const std::size_t kMaxDirs = 500;
  nlohmann::json dirs = nlohmann::json::array();
  bool truncated = false;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (!entries[i].is_dir) continue;
    if (dirs.size() >= kMaxDirs) {
      truncated = true;
      break;
    }
    nlohmann::json one = nlohmann::json::object();
    one["name"] = entries[i].name;
    one["path"] = entries[i].path;
    dirs.push_back(one);
  }
  // The parent of the root is the root itself - say "no parent" instead, so
  // the picker does not offer an endless "up".
  const std::string parent = path_parent(dir);
  nlohmann::json j = nlohmann::json::object();
  j["path"] = dir;
  j["parent"] = (parent == dir) ? std::string() : parent;
  j["home"] = home_dir();
  j["dirs"] = dirs;
  j["truncated"] = truncated;
  send_json(res, j);
}

}  // namespace tea
