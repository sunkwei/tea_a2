// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_routes_workspace.cpp -- the workspace: its files, its settings and its logs.
#include "server_internal.h"

namespace tea {
void ApiServer::Impl::install_workspace_routes(httplib::Server& svr) {
  // ---- workspaces --------------------------------------------------------
  svr.Get("/api/workspaces", [this](const httplib::Request&, httplib::Response& res) {
    nlohmann::json list = nlohmann::json::array();
    {
      std::lock_guard<std::mutex> lock(mu);
      registry->refresh_flags();
      // The order is the **registration** order (the order the user built the
      // list in) - on purpose. The "most recently used" order is the
      // dropdown's business: it is a list to pick from, and the project you
      // just worked in belongs at the top of it.
      //
      // The API keeps the registration order because it is also what a cold
      // browser lands on: a fresh profile must not be dragged into somebody
      // else's running turn just because that turn is the most recent one.
      // Every entry carries `last_used_at`, so a client can sort it itself.
      for (std::size_t i = 0; i < registry->entries().size(); ++i) {
        list.push_back(registry->entries()[i].to_json());
      }
    }
    nlohmann::json j = nlohmann::json::object();
    j["index_path"] = registry->index_path();
    j["tea_home"] = config->tea_home;
    j["workspaces"] = list;
    send_json(res, j);
  });

  svr.Post("/api/workspaces", [this](const httplib::Request& req, httplib::Response& res) {
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    const std::string path = json_string(body, "path");
    if (path.empty()) {
      send_error(res, 400, "bad_request", "'path' is required");
      return;
    }
    // The UI asks the user for a complete path. A relative one would silently
    // resolve against the server's cwd (and `create` would happily mkdir there),
    // which is not something the person typing it can see, so refuse it up front
    // with a message that shows the expected shape.
    //
    // `~` and `$HOME` are expanded first (expand_user), so they count as
    // complete paths: they name the **server's** home directory, which is the
    // one the agent can actually work in.
    const std::string expanded_path = expand_user(trim(path));
    if (!path_is_absolute(expanded_path)) {
      send_error(res, 400, "bad_request",
                 "workspace path must be a full path, e.g. /home/me/project or "
                 "C:\\Users\\me\\project (got '" + trim(path) + "'; ~ and $HOME are "
                 "expanded to the server's home directory)");
      return;
    }
    // `create: true` lets the UI offer "the directory does not exist, create
    // it?" instead of dead-ending on a typo-free new project path.
    nlohmann::json::const_iterator create_it = body.find("create");
    if (create_it != body.end() && create_it->is_boolean() && create_it->get<bool>()) {
      const std::string expanded = path_absolute(expanded_path);
      if (!path_exists(expanded)) {
        if (!make_dirs(expanded)) {
          send_error(res, 400, "workspace_error", "cannot create directory " + expanded);
          return;
        }
        LOG_INFO("workspace: created directory ", expanded);
      }
    }
    std::string err;
    WorkspaceEntry* entry = nullptr;
    {
      std::lock_guard<std::mutex> lock(mu);
      entry = registry->add(path, json_string(body, "name"), &err);
      if (!entry) {
        send_error(res, 400, "workspace_error", err);
        return;
      }
      registry->refresh_flags();
      // Materialise .tea_agent_run/ right away, like the CLI does.
      Workspace ws;
      std::string open_err;
      if (!ws.open(*entry, config->settings, &open_err)) {
        LOG_WARN("workspace: ", open_err);
      }
      nlohmann::json out = entry->to_json();
      // Two things can go wrong that do not show up on their own later, so
      // they are reported here, where the user is looking:
      //   * the workspace cannot be written to (a sandbox, a read-only mount):
      //     every session in it would fail;
      //   * the index could not be written: the registration is gone after
      //     the next restart.
      std::string warning;
      if (!entry->writable && !entry->write_error.empty()) {
        warning = "the workspace cannot be written to: " + entry->write_error;
      }
      if (!registry->last_save_error().empty()) {
        if (!warning.empty()) warning += "; ";
        warning += "the workspace index could not be saved (" + registry->index_path() +
                   "): " + registry->last_save_error() +
                   " - the registration is lost when the app restarts";
      }
      if (!warning.empty()) out["warning"] = warning;
      send_json(res, out);
    }
  });

  // "这个工作区现在在用" —— 列表按「最近用过的在前」排，这个路由就是那个信号。
  // 切到哪个工作区，网页就调它一下；一轮在里面跑起来时也会记一次。
  svr.Post(R"(/api/workspaces/([^/]+)/touch)",
           [this](const httplib::Request& req, httplib::Response& res) {
             const std::string id = req.matches[1].str();
             bool ok = false;
             {
               std::lock_guard<std::mutex> lock(mu);
               ok = registry->touch(id);
             }
             if (!ok) {
               send_error(res, 404, "not_found", "no workspace with this id: " + id);
               return;
             }
             send_ok(res);
           });

  svr.Delete(R"(/api/workspaces/([^/]+))",
             [this](const httplib::Request& req, httplib::Response& res) {
               const std::string id = req.matches[1].str();
               std::string err;
               {
                 std::lock_guard<std::mutex> lock(mu);
                 if (!registry->remove(id, &err)) {
                   send_error(res, 404, "not_found", err);
                   return;
                 }
               }
               send_ok(res);
             });

  svr.Get(R"(/api/workspaces/([^/]+)/tree)",
          [this](const httplib::Request& req, httplib::Response& res) {
            const std::string id = req.matches[1].str();
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(id, &ws, res, &err)) return;
            const std::string rel = req.has_param("path") ? req.get_param_value("path") : "";
            const std::string target = rel.empty() ? ws.root() : ws.resolve_path(rel, &err);
            if (target.empty()) {
              send_error(res, 400, "bad_path", err);
              return;
            }
            if (!path_is_dir(target)) {
              send_error(res, 400, "not_a_directory", "not a directory: " + rel);
              return;
            }
            std::vector<DirEntryInfo> entries;
            if (!list_directory(target, &entries, &err)) {
              send_error(res, 400, "list_failed", err);
              return;
            }
            nlohmann::json list = nlohmann::json::array();
            for (std::size_t i = 0; i < entries.size(); ++i) {
              nlohmann::json e = nlohmann::json::object();
              e["name"] = entries[i].name;
              e["path"] = ws.display_path(entries[i].path);
              e["type"] = entries[i].is_dir ? "dir" : "file";
              e["size"] = entries[i].size;
              e["mtime"] = entries[i].mtime;
              list.push_back(e);
            }
            nlohmann::json j = nlohmann::json::object();
            j["path"] = (target == ws.root()) ? std::string() : ws.display_path(target);
            j["root"] = ws.root();
            j["entries"] = list;
            send_json(res, j);
          });

  // ---- workspace search ----------------------------------------------------
  // A literal-string search over the workspace: file names and file content.
  // The query is compared byte for byte (no regex, no glob) - see SearchQuery.
  svr.Get(R"(/api/workspaces/([^/]+)/search)",
          [this](const httplib::Request& req, httplib::Response& res) {
            const std::string id = req.matches[1].str();
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(id, &ws, res, &err)) return;
            const std::string q = trim(req.has_param("q") ? req.get_param_value("q") : "");
            if (q.empty()) {
              send_error(res, 400, "bad_request", "'q' is required");
              return;
            }

            SearchQuery query;
            query.text = q;
            query.subpath = req.has_param("path") ? req.get_param_value("path") : "";

            // scope: name | content | both (default both)
            const std::string scope =
                to_lower(trim(req.has_param("scope") ? req.get_param_value("scope") : "both"));
            if (scope == "name" || scope == "names" || scope == "path") {
              query.names = true;
              query.content = false;
            } else if (scope == "content" || scope == "text" || scope == "body") {
              query.names = false;
              query.content = true;
            } else if (scope == "both" || scope.empty()) {
              query.names = true;
              query.content = true;
            } else {
              send_error(res, 400, "bad_request",
                         "scope must be one of: name, content, both (got '" + scope + "')");
              return;
            }

            // exact=1 => 完全匹配: the whole string has to be equal.
            query.whole = req.has_param("exact") &&
                          (req.get_param_value("exact") == "1" ||
                           req.get_param_value("exact") == "true");
            // case=1 => case sensitive (default: not).
            query.case_sensitive = req.has_param("case") &&
                                   (req.get_param_value("case") == "1" ||
                                    req.get_param_value("case") == "true");
            // regex=1 => the query is a pattern (ECMAScript syntax). A
            // pattern matches file content only - the scope asked for is
            // ignored on purpose.
            query.regex = req.has_param("regex") &&
                          (req.get_param_value("regex") == "1" ||
                           req.get_param_value("regex") == "true");
            if (query.regex) {
                query.names = false;
                query.content = true;
            }
            if (req.has_param("limit")) {
              const long long limit = atoll(req.get_param_value("limit").c_str());
              if (limit > 0) {
                query.max_results = static_cast<std::size_t>(
                    limit > 500 ? 500 : limit);
              }
            }

            const SearchResults found = ws.search(query);
            if (!found.error.empty()) {
                // A pattern that does not compile is the caller's mistake:
                // say so instead of answering "no matches".
                send_error(res, 400, "bad_request", found.error);
                return;
            }
            nlohmann::json list = nlohmann::json::array();
            for (std::size_t i = 0; i < found.hits.size(); ++i) {
              list.push_back(found.hits[i].to_json());
            }
            nlohmann::json j = nlohmann::json::object();
            j["query"] = q;
            j["scope"] = scope.empty() ? "both" : scope;
            j["exact"] = query.whole;
            j["case_sensitive"] = query.case_sensitive;
            j["regex"] = query.regex;
            j["path"] = query.subpath;
            j["root"] = ws.root();
            j["results"] = list;
            j["count"] = found.hits.size();
            j["files_scanned"] = found.files_scanned;
            j["truncated"] = found.truncated;
            j["files_skipped"] = found.files_skipped;
            send_json(res, j);
          });

  svr.Get(R"(/api/workspaces/([^/]+)/file)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            const std::string rel = req.has_param("path") ? req.get_param_value("path") : "";
            if (rel.empty()) {
              send_error(res, 400, "bad_request", "'path' is required");
              return;
            }
            const std::string target = ws.resolve_path(rel, &err);
            if (target.empty()) {
              send_error(res, 400, "bad_path", err);
              return;
            }
            if (!path_is_file(target)) {
              send_error(res, 404, "not_found",
                         path_exists(target) ? "not a regular file" : "file not found");
              return;
            }
            std::string content;
            bool truncated = false;
            if (!read_file(target, &content, kFileReadLimit, &truncated)) {
              send_error(res, 400, "read_failed", "cannot read " + rel);
              return;
            }
            nlohmann::json j = nlohmann::json::object();
            j["path"] = ws.display_path(target);
            j["size"] = file_size(target);
            j["truncated"] = truncated;
            j["content"] = content;
            // 二进制文件没有"内容"可言：把它们当文本显示出来只是一屏乱码，
            // 预览页据此改成「这是二进制文件」加一个下载入口。
            j["binary"] = looks_binary(content);
            send_json(res, j);
          });

  // ---- raw file bytes ----------------------------------------------------
  // Images/PDFs referenced from assistant markdown are loaded by the browser
  // directly, so they need a binary route; `/file` stays JSON-only.
  svr.Get(R"(/api/workspaces/([^/]+)/raw)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            const std::string rel = req.has_param("path") ? req.get_param_value("path") : "";
            if (rel.empty()) {
              send_error(res, 400, "bad_request", "'path' is required");
              return;
            }
            const std::string target = ws.resolve_path(rel, &err);
            if (target.empty()) {
              // resolve_path enforces the workspace boundary: ../.. is refused
              // here and never reaches the read below.
              send_error(res, 403, "forbidden", err);
              return;
            }
            if (!path_is_file(target)) {
              send_error(res, 404, "not_found",
                         path_exists(target) ? "not a regular file" : "file not found");
              return;
            }
            const uint64_t size = file_size(target);
            if (size > kRawReadLimit) {
              send_error(res, 413, "too_large",
                         "file is larger than 16 MB; use /file for a truncated view");
              return;
            }
            std::string bytes;
            // The bytes of a picture go to the browser as they are: trimming
            // them would hand out a file the browser cannot decode.
            if (!read_file_binary(target, &bytes)) {
              send_error(res, 400, "read_failed", "cannot read " + rel);
              return;
            }
            res.set_header("Cache-Control", "no-store");
            res.set_header("Access-Control-Allow-Origin", "*");
            res.set_content(bytes, raw_mime_for(target));
          });

  // ---- download (attachment, streamed) -----------------------------------
  // /raw is for showing a file in the browser (images, PDFs) and reads it into
  // memory with a 16 MB cap. Artifacts can be a 200 MB video, so this route
  // hands the file to the client as an attachment and streams it from disk.
  svr.Get(R"(/api/workspaces/([^/]+)/download)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            const std::string rel = req.has_param("path") ? req.get_param_value("path") : "";
            if (rel.empty()) {
              send_error(res, 400, "bad_request", "'path' is required");
              return;
            }
            const std::string target = ws.resolve_path(rel, &err);
            if (target.empty()) {
              send_error(res, 403, "forbidden", err);
              return;
            }
            if (!path_is_file(target)) {
              send_error(res, 404, "not_found",
                         path_exists(target) ? "not a regular file" : "file not found");
              return;
            }
            const uint64_t size = file_size(target);
            // `inline=1` renders in place (a video, a PDF) instead of saving.
            const bool inline_file = req.has_param("inline") &&
                                     (req.get_param_value("inline") == "1" ||
                                      req.get_param_value("inline") == "true");
            const std::string mime = raw_mime_for(target);
            LOG_INFO("download: ", ws.display_path(target), " (", human_size(size), ", ",
                     mime, ")");
            if (!stream_file_attachment(res, target, inline_file)) {
              send_error(res, 500, "io_error", "cannot open " + rel);
              return;
            }
          });

  svr.Put(R"(/api/workspaces/([^/]+)/file)",
          [this](const httplib::Request& req, httplib::Response& res) {
            nlohmann::json body;
            if (!parse_json_body(req, &body, res)) return;
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            const std::string rel = json_string(body, "path");
            if (rel.empty()) {
              send_error(res, 400, "bad_request", "'path' is required");
              return;
            }
            const std::string target = ws.resolve_path(rel, &err);
            if (target.empty()) {
              send_error(res, 400, "bad_path", err);
              return;
            }
            const std::string content = json_string(body, "content");
            if (!write_file(target, content, false, &err)) {
              send_error(res, 400, "write_failed", err);
              return;
            }
            nlohmann::json j = nlohmann::json::object();
            j["ok"] = true;
            j["bytes"] = static_cast<long long>(content.size());
            j["size"] = file_size(target);
            send_json(res, j);
          });

  // ---- destroy: delete every trace ---------------------------------------
  // Deletes the tea home (provider.yaml, tea_agent.yaml, workspaces.json, the
  // global log) and every indexed workspace's `.tea_agent_run`. Irreversible, so
  // GET only previews the list and POST requires an explicit confirmation in the
  // body - a stray POST with no payload must not be able to do this.
  svr.Get("/api/destroy", [this](const httplib::Request&, httplib::Response& res) {
    send_json(res, destroy_targets());
  });

  svr.Post("/api/destroy", [this](const httplib::Request& req, httplib::Response& res) {
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    const bool confirmed = (body.contains("confirm") &&
                            ((body["confirm"].is_boolean() && body["confirm"].get<bool>()) ||
                             (body["confirm"].is_string() &&
                              body["confirm"].get<std::string>() == "destroy")));
    if (!confirmed) {
      send_error(res, 400, "not_confirmed",
                 "this deletes the tea home and every workspace's .tea_agent_run; "
                 "send {\"confirm\": \"destroy\"} to proceed");
      return;
    }
    // A running turn would keep writing sessions/trajectories into directories
    // that no longer exist (and could recreate them).
    {
      std::lock_guard<std::mutex> lock(mu);
      for (auto it = turns.begin(); it != turns.end(); ++it) {
        if (it->second && !it->second->finished()) {
          send_error(res, 409, "turn_running",
                     "a chat turn is still running; stop it before destroying the state");
          return;
        }
      }
    }
    nlohmann::json result = destroy_all();
    LOG_WARN("destroy: removed ", result["removed"].size(), " path(s), skipped ",
             result["skipped"].size(), ", failed ", result["failed"].size(),
             "; the agent is back to its unconfigured state");
    send_json(res, result);
  });

  // ---- system prompt (per workspace) -------------------------------------
  // The persona lives in `<run_dir>/system_prompt.md` and is re-read on every
  // request, so a save here reaches the next turn - no restart, no session
  // rewrite. An empty file means "use the default" (settings.yaml's
  // system_prompt, then the built-in rules).
  svr.Get(R"(/api/workspaces/([^/]+)/system-prompt)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            send_json(res, system_prompt_info(ws));
          });

  svr.Put(R"(/api/workspaces/([^/]+)/system-prompt)",
          [this](const httplib::Request& req, httplib::Response& res) {
            nlohmann::json body;
            if (!parse_json_body(req, &body, res)) return;
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            std::string content = json_string(body, "content");
            // The editor is seeded with the persona that is currently in effect,
            // so "saved without touching it" arrives as a copy of the default.
            // Storing that copy would silently pin the workspace to today's
            // default (a later change to the machine-level prompt would no
            // longer reach it), so it is normalised back to "no override".
            if (trim(content) == default_persona(ws)) content.clear();
            if (!ws.save_system_prompt(content, &err)) {
              send_error(res, 400, "bad_request", err);
              return;
            }
            LOG_INFO("system prompt: rewritten from the web UI (", content.size(),
                     " bytes; ", trim(content).empty() ? "using the default" : "workspace override",
                     ")");
            nlohmann::json j = system_prompt_info(ws);
            j["ok"] = true;
            send_json(res, j);
          });

  // ---- prompt preview ----------------------------------------------------
  // Shows exactly the system prompt this workspace produces, which is what
  // operators need in order to reason about device probing and cache stability.
  svr.Get(R"(/api/workspaces/([^/]+)/prompt)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            Agent agent(config, tools);
            Session session;
            session.info.created_at = now_iso8601();
            // The preview shows what the next turn really sends, so it has to
            // carry the role the next turn would run under.
            const RoleSet roles = ws.load_roles();
            const Role* role = nullptr;
            const std::string current_role = ws.current_role_id();
            if (!current_role.empty()) role = roles.find(current_role);
            const std::string prompt = agent.build_system_prompt(ws, session, std::string(),
                                                                std::string(), role);
            nlohmann::json j = nlohmann::json::object();
    // The blocks that change during the conversation are not in the system
    // prompt any more - they are sent as one message at the end of the
    // context. The preview shows both, because both are what the model gets.
    const std::string tail = agent.build_tail_block(ws, session);
            j["system_prompt"] = prompt;
    j["tail_context"] = tail;
    j["tail_bytes"] = static_cast<long long>(tail.size());
            j["role"] = role ? role->to_json() : nlohmann::json();
            j["role_id"] = role ? role->id : std::string();
            j["bytes"] = static_cast<long long>(prompt.size());
            j["estimated_tokens"] = Agent::estimate_tokens(prompt);
            j["settings_file"] = ws.settings_file();
            j["instructions_file"] = ws.instructions_file();
            j["system_prompt_file"] = ws.system_prompt_file();
            j["has_instructions"] = !ws.instructions().empty();
            bool custom_prompt = false;
            ws.load_system_prompt(&custom_prompt);
            j["has_system_prompt"] = custom_prompt;
            send_json(res, j);
          });
}
void ApiServer::Impl::install_workspace_files_routes(httplib::Server& svr) {
  // ---- workspace access (the 受限工作区 / 全局 switch) ----------------------
  // `--allow-outside-workspace` used to be a start-up-only decision: changing your
  // mind meant restarting the process (and, if the agent runs headless on a
  // device, finding a shell). The switch below persists the same setting into the
  // workspace's own settings.yaml, which is exactly the file the layered config
  // already reads, so it survives a restart and is visible to whoever reads the
  // project next. Two rules keep it honest:
  //
  //   * the CLI flag is a floor - the UI may tighten, never loosen it;
  //   * the response always says what is in effect *now*, read back from the
  //     freshly updated Workspace rather than echoed from the request.
  svr.Get(R"(/api/workspaces/([^/]+)/settings)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            nlohmann::json j = nlohmann::json::object();
            j["allow_outside_workspace"] = ws.settings().allow_outside_workspace;
            j["fixed_by_cli"] = config->cli_allow_outside_workspace;
            j["workspace_root"] = ws.root();
            j["settings_file"] = ws.settings_file();
            j["relative_settings_file"] = ws.display_path(ws.settings_file());
            send_json(res, j);
          });

  svr.Put(R"(/api/workspaces/([^/]+)/settings)",
          [this](const httplib::Request& req, httplib::Response& res) {
            nlohmann::json body;
            if (!parse_json_body(req, &body, res)) return;
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;

            auto want = body.find("allow_outside_workspace");
            if (want == body.end() || !want->is_boolean()) {
              send_error(res, 400, "bad_request",
                         "'allow_outside_workspace' must be a boolean");
              return;
            }
            const bool value = want->get<bool>();

            if (!value && config->cli_allow_outside_workspace) {
              send_error(res, 409, "fixed_by_cli",
                          "this process was started with --allow-outside-workspace, which "
                          "cannot be switched off from the web UI; restart it without the "
                          "flag to restore the workspace boundary");
              return;
            }

            if (!ws.write_setting_bool("allow_outside_workspace", value, &err)) {
              send_error(res, 400, "settings_error", err);
              return;
            }
            if (value) {
              // Worth a WARN of its own: from now on the tools (and the file page)
              // reach the whole machine, not just this directory.
              LOG_WARN("workspace ", ws.id(), ": file access widened to the whole machine "
                                              "(allow_outside_workspace = true) via the web UI");
            } else {
              LOG_INFO("workspace ", ws.id(),
                       ": file access restricted to the workspace again (allow_outside_workspace "
                       "= false)");
            }

            nlohmann::json j = nlohmann::json::object();
            j["ok"] = true;
            j["allow_outside_workspace"] = ws.settings().allow_outside_workspace;
            j["fixed_by_cli"] = config->cli_allow_outside_workspace;
            j["workspace_root"] = ws.root();
            j["settings_file"] = ws.settings_file();
            j["relative_settings_file"] = ws.display_path(ws.settings_file());
            send_json(res, j);
          });

  // ---- logs --------------------------------------------------------------
  svr.Get(R"(/api/workspaces/([^/]+)/logs)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            std::size_t tail = 300;
            if (req.has_param("tail")) {
              try {
                const long long v = std::stoll(req.get_param_value("tail"));
                if (v > 0) tail = static_cast<std::size_t>(v > 5000 ? 5000 : v);
              } catch (const std::exception&) {
              }
            }
            const std::vector<std::string> lines = ws.tail_log(tail);
            nlohmann::json list = nlohmann::json::array();
            for (std::size_t i = 0; i < lines.size(); ++i) list.push_back(lines[i]);
            nlohmann::json j = nlohmann::json::object();
            j["path"] = ws.log_file();
            j["lines"] = list;
            send_json(res, j);
          });

  // ---- workspace archive download ----------------------------------------
  // One ZIP with a whole directory of *this device*, so an operator can take the
  // run data (sessions, trajectories, logs, memory, agent.md) with them without
  // shelling into the machine. Assembled in memory by src/archive.cpp; the limits
  // there are what keeps a single request from exhausting the device, and files
  // that do not fit are reported in X-Archive-Skipped instead of failing the
  // whole download.
  svr.Get(R"(/api/workspaces/([^/]+)/archive)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            // The default is the run directory: that is what "download this
            // workspace's tea_agent data" means. Any other directory inside the
            // workspace works the same way - resolve_path is what refuses to
            // leave the sandbox, so `../..` never reaches the zipper.
            std::string rel = req.has_param("path") ? trim(req.get_param_value("path")) : "";
            if (rel.empty()) rel = ".tea_agent_run";
            const std::string target = ws.resolve_path(rel, &err);
            if (target.empty()) {
              send_error(res, 403, "forbidden", err);
              return;
            }
            if (!path_exists(target)) {
              send_error(res, 404, "not_found", "no such directory: " + rel);
              return;
            }
            if (!path_is_dir(target)) {
              send_error(res, 400, "not_a_directory",
                         "not a directory: " + rel + " (a single file is /raw)");
              return;
            }
            const ArchiveResult archive = zip_directory(target, rel);
            if (!archive.ok) {
              send_error(res, 500, "archive_failed", archive.error);
              return;
            }
            const std::string ascii = ascii_archive_name(path_filename(ws.root()), rel);
            res.set_header("Content-Disposition",
                           "attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" +
                               rfc5987_name(ascii));
            res.set_header("Cache-Control", "no-store");
            res.set_header("Access-Control-Allow-Origin", "*");
            // Lets a caller say what it got without unpacking: how much went in
            // and how much the limits left out.
            res.set_header("Access-Control-Expose-Headers",
                           "Content-Disposition, X-Archive-Entries, X-Archive-Skipped, "
                           "X-Archive-Uncompressed");
            res.set_header("X-Archive-Entries", std::to_string(archive.entries));
            res.set_header("X-Archive-Skipped", std::to_string(archive.skipped.size()));
            res.set_header("X-Archive-Uncompressed", std::to_string(archive.uncompressed));
            LOG_INFO("archive: ", ws.display_path(target), " -> ", ascii, " (", archive.bytes.size(),
                     " B, ", archive.entries, " entries, ", archive.skipped.size(), " skipped)");
            res.set_content(archive.bytes, "application/zip");
          });

  // ---- workspace bundle ---------------------------------------------------
  // One ZIP with everything a workspace needs to be *the same workspace* on
  // another device: every topic (session) with its transcript, the trajectory
  // of every turn, the pictures that were pasted into the conversations, the
  // memory notes and the workspace's agent.md.
  //
  // The import on the other side keeps whatever is already there: a topic that
  // exists locally is not overwritten. So a bundle can be carried around and
  // merged into a device that has data of its own, and importing the same
  // bundle twice changes nothing the second time.
  svr.Get(R"(/api/workspaces/([^/]+)/bundle)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            const BundleExport bundle = export_workspace_bundle(ws);
            if (!bundle.ok) {
              send_error(res, 500, "bundle_failed", bundle.error);
              return;
            }
            const std::string ascii = ascii_archive_name(path_filename(ws.root()), "bundle");
            res.set_header("Content-Disposition",
                           "attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" +
                               rfc5987_name(ascii));
            res.set_header("Cache-Control", "no-store");
            res.set_header("Access-Control-Allow-Origin", "*");
            // Lets a caller say what it got without unpacking: how many
            // topics, trajectories, pictures and notes went in.
            res.set_header("Access-Control-Expose-Headers",
                           "Content-Disposition, X-Bundle-Sessions, X-Bundle-Trajectories, "
                           "X-Bundle-Images, X-Bundle-Notes");
            res.set_header("X-Bundle-Sessions", std::to_string(bundle.sessions));
            res.set_header("X-Bundle-Trajectories", std::to_string(bundle.trajectories));
            res.set_header("X-Bundle-Images", std::to_string(bundle.images));
            res.set_header("X-Bundle-Notes", std::to_string(bundle.notes));
            LOG_INFO("bundle: ", ws.id(), " -> ", ascii, " (", bundle.bytes.size(), " B, ",
                     bundle.sessions, " topic(s))");
            res.set_content(bundle.bytes, "application/zip");
          });

  // Import: the body is the .zip file itself. The answer says what was
  // restored and what was kept, because "the local data wins" means the
  // caller has to be told which ones those were.
  svr.Post(R"(/api/workspaces/([^/]+)/bundle/import)",
           [this](const httplib::Request& req, httplib::Response& res) {
             Workspace ws;
             std::string err;
             if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
             if (req.body.empty()) {
               send_error(res, 400, "bad_bundle", "send the .zip file as the body");
               return;
             }
             if (req.body.size() > 256u * 1024u * 1024u) {
               send_error(res, 413, "too_large", "the bundle must be smaller than 256 MB");
               return;
             }
             BundleImport report;
             if (!import_workspace_bundle(ws, req.body, &report, &err)) {
               send_error(res, 400, "bad_bundle", err);
               return;
             }
             nlohmann::json j = report.to_json();
             j["ok"] = true;
             j["workspace_id"] = ws.id();
             LOG_INFO("bundle: imported into ", ws.id(), ": ", report.sessions,
                      " topic(s) restored, ", report.sessions_conflict, " kept (local)");
             send_json(res, j);
           });

}
}  // namespace tea
