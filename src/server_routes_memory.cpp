// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_routes_memory.cpp -- the four memory layers: the notes, the day, the topic pages and the
/// search that covers all of them.
#include "server_internal.h"

namespace tea {
void ApiServer::Impl::install_memory_routes(httplib::Server& svr) {
  // ---- memory ------------------------------------------------------------
  svr.Get(R"(/api/workspaces/([^/]+)/memory)",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root(req, res);
          });

  svr.Post(R"(/api/workspaces/([^/]+)/memory)",
           [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_2(req, res);
           });

  svr.Delete(R"(/api/workspaces/([^/]+)/memory/([^/]+))",
             [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_3(req, res);
             });

  // ---- agent.md (workspace experience log) -------------------------------
  // The file is injected into the system prompt on every turn and maintained by
  // the agent through toolkit_agent_doc; these routes let a human read and fix it
  // from the web UI without shelling into the device.
  svr.Get(R"(/api/workspaces/([^/]+)/agent-doc)",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_4(req, res);
          });

  svr.Put(R"(/api/workspaces/([^/]+)/agent-doc)",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_5(req, res);
          });

  // ---- knowledge pages (L3) ----------------------------------------------
  // One page per thing this workspace understands. The agent writes them with
  // the file tools; these routes let a person read, fix and delete a page from
  // the web UI.
  svr.Get(R"(/api/workspaces/([^/]+)/knowledge)",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_6(req, res);
          });

  svr.Get(R"(/api/workspaces/([^/]+)/knowledge/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_7(req, res);
          });

  svr.Put(R"(/api/workspaces/([^/]+)/knowledge/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_8(req, res);
          });

  svr.Delete(R"(/api/workspaces/([^/]+)/knowledge/([^/]+))",
             [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_9(req, res);
             });

  // ---- the journal (L2) -------------------------------------------------
  // One page per day: what happened, in the order it happened. The agent
  // writes it; a person can read and fix it here.
  // The nightly round, on demand: the same turn the background job starts at
  // the configured hour, started now. A day that was not written down (the
  // machine was off, the round was switched off) can still be written down
  // without waiting for the next evening.
  svr.Post(R"(/api/workspaces/([^/]+)/journal/nightly)",
           [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_10(req, res);
           });

  // The nightly journal switch (off by default): GET queries it and PUT
  // {"enabled":true|false} writes journal_nightly_enabled into the workspace's
  // settings.yaml. The background loop only fires when it is on. Registered
  // before the /journal/{date} routes so "nightly" is not read as a day.
  svr.Get(R"(/api/workspaces/([^/]+)/journal/nightly)",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_20(req, res);
          });

  svr.Put(R"(/api/workspaces/([^/]+)/journal/nightly)",
           [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_21(req, res);
           });

  svr.Get(R"(/api/workspaces/([^/]+)/journal)",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_11(req, res);
          });

  svr.Get(R"(/api/workspaces/([^/]+)/journal/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_12(req, res);
          });

  svr.Put(R"(/api/workspaces/([^/]+)/journal/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_13(req, res);
          });

  // ---- roles (the stage profiles of a workspace) ---------------------------
  //
  // A role is a named way of working: a persona, the rules of the stage and
  // the boundaries it runs under (tools, command fence, model, budget). The
  // files live in <run_dir>/roles/<id>.yaml; the *current* role is a pointer
  // in the workspace's settings.yaml.
  //
  // Only the user switches the role - the operator in the web UI, or another
  // a2 driving this one over the API. The agent itself has no tool for it:
  // a stage that could promote itself could lift its own fences.
  //
  // A switch applies to the **next** turn: the role of a running turn is
  // frozen when the turn starts.
  svr.Get(R"(/api/workspaces/([^/]+)/roles)",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_14(req, res);
          });

  svr.Get(R"(/api/workspaces/([^/]+)/roles/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_15(req, res);
          });

  svr.Put(R"(/api/workspaces/([^/]+)/roles/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_16(req, res);
          });

  svr.Delete(R"(/api/workspaces/([^/]+)/roles/([^/]+))",
            [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_17(req, res);
            });

  // Copy a role into a new one: the copy is a normal, writable role on disk.
  //
  // This is how a built-in role (需求分析 / 项目设计 / 开发 / 测试 / 运维) is
  // made yours: the built-in lives in the program and is a template; the
  // copy is a file in the workspace's roles/ directory that you can edit.
  // Copying a built-in always takes the **pristine template**, so a copy is
  // never a copy of somebody's edit.
  svr.Post(R"(/api/workspaces/([^/]+)/roles/([^/]+)/copy)",
           [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_18(req, res);
           });

  // The switch itself: point the workspace at a role ("" clears it). The
  // change lands in the next turn - a running turn keeps its role.
  svr.Post(R"(/api/workspaces/([^/]+)/role)",
           [this](const httplib::Request& req, httplib::Response& res) {
            handle_memory_root_19(req, res);
           });

}

void ApiServer::Impl::handle_memory_root(const httplib::Request& req, httplib::Response& res) {
  Workspace ws;
  std::string err;
  if (!route_workspace(req, res, &ws, &err)) return;
  const std::vector<MemoryNote> notes = ws.load_memory_notes(&err);
  nlohmann::json list = nlohmann::json::array();
  std::size_t manual = 0, agent = 0;
  for (std::size_t i = 0; i < notes.size(); ++i) {
    const MemoryNote& n = notes[i];
    nlohmann::json j = n.raw.is_object() ? n.raw : nlohmann::json::object();
    j["id"] = n.id;
    j["text"] = n.text;
    j["source"] = n.source;
    j["tier"] = n.tier;
    j["weight_base"] = n.weight_base;
    // Three decimals: enough to see a note fade, short enough to read.
    j["weight_effective"] =
        std::round(n.weight_effective * 1000.0) / 1000.0;
    j["age_days"] = std::round(n.age_days * 10.0) / 10.0;
    j["created_at"] = n.created_at;
    j["last_write"] = n.last_write;
    j["merge_count"] = n.merge_count;
    list.push_back(j);
    if (n.source == "user") ++manual; else ++agent;
  }
  nlohmann::json j = nlohmann::json::object();
  j["notes"] = list;
  j["path"] = ws.memory_file();
  // The caps and budgets the rows above are measured against, so the
  // UI (and a script) can say "17/20" without hard-coding them.
  nlohmann::json limits = nlohmann::json::object();
  limits["manual_cap"] = 20;
  limits["agent_cap"] = 100;
  limits["manual_used"] = manual;
  limits["agent_used"] = agent;
  limits["strong_budget"] = 24;
  limits["medium_budget"] = 14;
  limits["weak_pick"] = 2;
  j["limits"] = limits;
  j["evicted"] = ws.recent_evictions(20);
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_2(const httplib::Request& req, httplib::Response& res) {
   nlohmann::json body;
   Workspace ws;
   std::string err;
   if (!route_input(req, res, &body, &ws, &err)) return;
   // This route is the human's way in: a note added here is
   // permanent (w=1) and never decays. The agent's own notes go
   // through toolkit_memory and are not.
   const MemoryWrite write = ws.add_memory_note(json_string(body, "text"), "user", &err);
   if (!write.ok()) {
     send_error(res, 400, "bad_request", err);
     return;
   }
   nlohmann::json j = nlohmann::json::object();
   j["note"] = write.note;
   j["merged_into"] = write.merged_into;
   j["evicted"] = write.evicted;
   send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_3(const httplib::Request& req, httplib::Response& res) {
     Workspace ws;
     std::string err;
     if (!route_workspace(req, res, &ws, &err)) return;
     if (!ws.delete_memory_note(req.matches[2].str(), &err)) {
       send_error(res, 404, "not_found", err);
       return;
     }
     send_ok(res);
}

void ApiServer::Impl::handle_memory_root_4(const httplib::Request& req, httplib::Response& res) {
  Workspace ws;
  std::string err;
  if (!route_workspace(req, res, &ws, &err)) return;
  bool truncated = false;
  const std::string content = ws.load_agent_doc(&truncated);
  std::vector<DirEntryInfo> scripts;
  list_directory(ws.scripts_dir(), &scripts, nullptr);
  nlohmann::json list = nlohmann::json::array();
  for (std::size_t i = 0; i < scripts.size(); ++i) {
    if (scripts[i].is_dir) continue;
    list.push_back({{"name", scripts[i].name},
                    {"size", static_cast<long long>(scripts[i].size)},
                    {"mtime", scripts[i].mtime}});
  }
  nlohmann::json j = nlohmann::json::object();
  j["path"] = ws.agent_doc_file();
  j["relative_path"] = ws.display_path(ws.agent_doc_file());
  j["scripts_dir"] = ws.display_path(ws.scripts_dir());
  j["content"] = content;
  j["bytes"] = static_cast<long long>(content.size());
  j["truncated"] = truncated;
  j["scripts"] = list;
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_5(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json body;
  Workspace ws;
  std::string err;
  if (!route_input(req, res, &body, &ws, &err)) return;
  const std::string content = json_string(body, "content");
  if (!ws.save_agent_doc(content, &err)) {
    send_error(res, 400, "bad_request", err);
    return;
  }
  LOG_INFO("agent.md: rewritten from the web UI (", content.size(), " bytes)");
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["path"] = ws.agent_doc_file();
  j["bytes"] = static_cast<long long>(file_size(ws.agent_doc_file()));
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_6(const httplib::Request& req, httplib::Response& res) {
  Workspace ws;
  std::string err;
  if (!route_workspace(req, res, &ws, &err)) return;
  nlohmann::json j = nlohmann::json::object();
  j["pages"] = ws.knowledge_pages();
  j["dir"] = ws.display_path(ws.knowledge_dir());
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_7(const httplib::Request& req, httplib::Response& res) {
  Workspace ws;
  std::string err;
  if (!route_workspace(req, res, &ws, &err)) return;
  std::string content;
  std::string title;
  if (!ws.knowledge_read(req.matches[2].str(), &content, &title, &err)) {
    send_error(res, 404, "not_found", err);
    return;
  }
  nlohmann::json j = nlohmann::json::object();
  j["slug"] = req.matches[2].str();
  j["title"] = title;
  j["content"] = content;
  j["bytes"] = static_cast<long long>(content.size());
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_8(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json body;
  Workspace ws;
  std::string err;
  if (!route_input(req, res, &body, &ws, &err)) return;
  const std::string content = json_string(body, "content");
  if (!ws.knowledge_write(req.matches[2].str(), content, &err)) {
    send_error(res, 400, "bad_request", err);
    return;
  }
  LOG_INFO("knowledge: page '", req.matches[2].str(), "' written from the web UI (",
           content.size(), " bytes)");
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["bytes"] = static_cast<long long>(content.size());
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_9(const httplib::Request& req, httplib::Response& res) {
     Workspace ws;
     std::string err;
     if (!route_workspace(req, res, &ws, &err)) return;
     if (!ws.knowledge_delete(req.matches[2].str(), &err)) {
       send_error(res, 404, "not_found", err);
       return;
     }
     LOG_INFO("knowledge: page '", req.matches[2].str(), "' deleted from the web UI");
     send_ok(res);
}

namespace {

/// The nightly journal's state as the API reports it: the switch (default off),
/// the hour, and the bookkeeping of the last round.
nlohmann::json journal_nightly_json(const Workspace& ws) {
  const Settings& s = ws.settings();
  const NightlyJournalState nightly = ws.journal_nightly_state();
  nlohmann::json j = nlohmann::json::object();
  j["enabled"] = s.journal_nightly_enabled && s.journal_nightly_hour >= 0 &&
                 s.journal_nightly_hour <= 23;
  j["hour"] = s.journal_nightly_hour;
  j["date"] = nightly.date;
  j["at"] = nightly.at;
  j["session_id"] = nightly.session_id;
  j["turn_id"] = nightly.turn_id;
  j["outcome"] = nightly.outcome;
  j["attempts"] = nightly.attempts;
  j["stop_reason"] = nightly.stop_reason;
  return j;
}

}  // namespace

void ApiServer::Impl::handle_memory_root_10(const httplib::Request& req, httplib::Response& res) {
   nlohmann::json body;
   if (!parse_json_body(req, &body, res)) return;
   const std::string day =
       body.is_object() && body.contains("date") && body["date"].is_string()
           ? body["date"].get<std::string>()
           : local_date_string(now_ms());
   if (day.size() != 10) {
     send_error(res, 400, "bad_request", "a day is YYYY-MM-DD");
     return;
   }
   const nlohmann::json result = journal_nightly_fire(req.matches[1].str(), day);
   if (!result.value("ok", false)) {
     // "skipped" is not an error: the round had nothing to do.
     nlohmann::json j = result;
     j["ok"] = false;
     send_json(res, j);
     return;
   }
   send_json(res, result);
}

void ApiServer::Impl::handle_memory_root_11(const httplib::Request& req, httplib::Response& res) {
  Workspace ws;
  std::string err;
  if (!route_workspace(req, res, &ws, &err)) return;
  nlohmann::json j = nlohmann::json::object();
  j["days"] = ws.journal_days();
  j["dir"] = ws.display_path(ws.journal_dir());
  j["nightly"] = journal_nightly_json(ws);
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_20(const httplib::Request& req, httplib::Response& res) {
  Workspace ws;
  std::string err;
  if (!route_workspace(req, res, &ws, &err)) return;
  nlohmann::json j = journal_nightly_json(ws);
  j["workspace_id"] = ws.id();
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_21(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json body;
  Workspace ws;
  std::string err;
  if (!route_input(req, res, &body, &ws, &err)) return;
  auto want = body.find("enabled");
  if (want == body.end() || !want->is_boolean()) {
    send_error(res, 400, "bad_request", "'enabled' must be a boolean");
    return;
  }
  const bool enabled = want->get<bool>();
  if (!ws.write_setting_bool("journal_nightly_enabled", enabled, &err)) {
    send_error(res, 400, "settings_error", err);
    return;
  }
  // Turning the switch on while an old `journal_nightly_hour: -1` is still in
  // force would leave it on and the round silent: put the hour back to 23.
  if (enabled &&
      (ws.settings().journal_nightly_hour < 0 || ws.settings().journal_nightly_hour > 23)) {
    std::string hour_err;
    if (!ws.write_setting_int("journal_nightly_hour", 23, &hour_err)) {
      send_error(res, 400, "settings_error", hour_err);
      return;
    }
  }
  LOG_INFO("workspace ", ws.id(), ": nightly journal ", enabled ? "enabled" : "disabled",
           " (journal_nightly_enabled = ", enabled ? "true" : "false", ")");
  nlohmann::json j = journal_nightly_json(ws);
  j["ok"] = true;
  j["workspace_id"] = ws.id();
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_12(const httplib::Request& req, httplib::Response& res) {
  Workspace ws;
  std::string err;
  if (!route_workspace(req, res, &ws, &err)) return;
  std::string content;
  if (!ws.journal_read(req.matches[2].str(), &content, &err)) {
    send_error(res, 404, "not_found", err);
    return;
  }
  nlohmann::json j = nlohmann::json::object();
  j["date"] = req.matches[2].str();
  j["content"] = content;
  j["bytes"] = static_cast<long long>(content.size());
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_13(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json body;
  Workspace ws;
  std::string err;
  if (!route_input(req, res, &body, &ws, &err)) return;
  const std::string content = json_string(body, "content");
  if (!ws.journal_write(req.matches[2].str(), content, &err)) {
    send_error(res, 400, "bad_request", err);
    return;
  }
  LOG_INFO("journal: ", req.matches[2].str(), " written from the web UI (",
           content.size(), " bytes)");
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["bytes"] = static_cast<long long>(content.size());
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_14(const httplib::Request& req, httplib::Response& res) {
  Workspace ws;
  std::string err;
  if (!route_workspace(req, res, &ws, &err)) return;
  send_json(res, roles_info(ws));
}

void ApiServer::Impl::handle_memory_root_15(const httplib::Request& req, httplib::Response& res) {
  Workspace ws;
  std::string err;
  if (!route_workspace(req, res, &ws, &err)) return;
  const std::string id = req.matches[2].str();
  if (!valid_role_id(id)) {
    send_error(res, 400, "bad_request", "'" + id + "' is not a usable role name");
    return;
  }
  // A built-in role has no file (it lives in the program); a
  // workspace file with the same id is the user's own version.
  Role role;
  std::string content;
  if (ws.role_has_file(id)) {
    if (!parse_role_file(ws.role_file(id), id, &role, &err)) {
      send_error(res, 404, "not_found", err);
      return;
    }
    read_file(ws.role_file(id), &content, 256u * 1024u);
  } else if (!builtin_role(id, &role, &err)) {
    send_error(res, 404, "not_found", "no such role in this workspace: " + id);
    return;
  } else {
    content = builtin_role_text(id);
  }
  nlohmann::json j = roles_info(ws);
  j["role"] = role.to_json();
  j["content"] = content;
  j["has_file"] = ws.role_has_file(id);
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_16(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json body;
  Workspace ws;
  std::string err;
  if (!route_input(req, res, &body, &ws, &err)) return;
  const std::string id = req.matches[2].str();
  if (!valid_role_id(id)) {
    send_error(res, 400, "bad_request", "'" + id + "' is not a usable role name");
    return;
  }
  const std::string content = json_string(body, "content");
  // The text is parsed before it is written: a role file that does
  // not load would be a stage that silently does nothing.
  Role role;
  if (!parse_role_text(content, id, &role, &err)) {
    send_error(res, 400, "bad_request", err);
    return;
  }
  std::string write_err;
  if (!make_dirs(ws.roles_dir(), &write_err)) {
    send_error(res, 500, "io_error", write_err);
    return;
  }
  if (!write_file_atomic(ws.role_file(id), content, &write_err)) {
    send_error(res, 500, "io_error", write_err);
    return;
  }
  role.path = ws.role_file(id);
  LOG_INFO("role ", id, ": written (", content.size(), " bytes)");
  nlohmann::json j = roles_info(ws);
  j["ok"] = true;
  j["role"] = role.to_json();
  send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_17(const httplib::Request& req, httplib::Response& res) {
    Workspace ws;
    std::string err;
    if (!route_workspace(req, res, &ws, &err)) return;
    const std::string id = req.matches[2].str();
    if (!valid_role_id(id)) {
      send_error(res, 400, "bad_request", "'" + id + "' is not a usable role name");
      return;
    }
    if (!ws.role_has_file(id)) {
      // A built-in role lives in the program: there is no file to
      // delete. Copy it to get your own version.
      const bool is_builtin = !builtin_role_text(id).empty();
      send_error(res, 404, "not_found",
                 is_builtin
                     ? ("'" + id + "' is a built-in role (part of the program); copy it "
                        "to make your own version")
                     : ("no such role in this workspace: " + id));
      return;
    }
    if (remove_path(ws.role_file(id), false, &err)) {
      LOG_INFO("role ", id, ": deleted");
    } else {
      send_error(res, 500, "io_error", err);
      return;
    }
    // A pointer to a role that is gone would leave every turn
    // without one: clear it.
    if (ws.current_role_id() == id) {
      std::string clear_err;
      ws.set_current_role("", &clear_err);
    }
    send_json(res, roles_info(ws));
}

void ApiServer::Impl::handle_memory_root_18(const httplib::Request& req, httplib::Response& res) {
   nlohmann::json body;
   Workspace ws;
   std::string err;
   if (!route_input(req, res, &body, &ws, &err)) return;
   const std::string id = req.matches[2].str();
   if (!valid_role_id(id)) {
     send_error(res, 400, "bad_request", "'" + id + "' is not a usable role name");
     return;
   }
   // The source: the workspace's own file, or the built-in template.
   std::string content;
   Role source;
   if (ws.role_has_file(id)) {
     if (!parse_role_file(ws.role_file(id), id, &source, &err)) {
       send_error(res, 400, "bad_request", err);
       return;
     }
     read_file(ws.role_file(id), &content, 256u * 1024u);
   } else if (builtin_role(id, &source, &err)) {
     content = builtin_role_text(id);
   } else {
     send_error(res, 404, "not_found", "no such role in this workspace: " + id);
     return;
   }
   // The name of the copy: what the caller asked for, or the first
   // free "<id>-copy", "<id>-copy2", ...
   std::string target = trim(json_string(body, "as"));
   if (target.empty()) {
     target = id + "-copy";
     int n = 2;
     while (ws.role_has_file(target)) {
       target = id + "-copy" + std::to_string(n);
       ++n;
     }
   }
   if (!valid_role_id(target)) {
     send_error(res, 400, "bad_request",
                "'" + target + "' is not a usable role name (letters, digits, dash, "
                "underscore, dot)");
     return;
   }
   if (ws.role_has_file(target)) {
     send_error(res, 409, "already_exists",
                "this workspace already has a role named '" + target + "'");
     return;
   }
   // The copy gets its own display name: two roles called 需求分析
   // are hard to tell apart in the list.
   std::string copy = copy_role_text(content, source.display_name + "（副本）");
   Role copy_role;
   if (!parse_role_text(copy, target, &copy_role, &err)) {
     send_error(res, 400, "bad_request", err);
     return;
   }
   std::string write_err;
   if (!make_dirs(ws.roles_dir(), &write_err)) {
     send_error(res, 500, "io_error", write_err);
     return;
   }
   if (!write_file_atomic(ws.role_file(target), copy, &write_err)) {
     send_error(res, 500, "io_error", write_err);
     return;
   }
   copy_role.path = ws.role_file(target);
   LOG_INFO("role ", id, ": copied to ", target, " (", copy.size(), " bytes)");
   nlohmann::json j = roles_info(ws);
   j["ok"] = true;
   j["role"] = copy_role.to_json();
   j["content"] = copy;
   j["copied_from"] = id;
   send_json(res, j);
}

void ApiServer::Impl::handle_memory_root_19(const httplib::Request& req, httplib::Response& res) {
   nlohmann::json body;
   Workspace ws;
   std::string err;
   if (!route_input(req, res, &body, &ws, &err)) return;
   const std::string id = trim(json_string(body, "role"));
   if (!ws.set_current_role(id, &err)) {
     send_error(res, 400, "bad_request", err);
     return;
   }
   nlohmann::json j = roles_info(ws);
   j["ok"] = true;
   send_json(res, j);
}


}  // namespace tea
