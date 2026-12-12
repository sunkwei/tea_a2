// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_routes_session.cpp -- the sessions of a workspace and their history.
#include "server_internal.h"

namespace tea {
void ApiServer::Impl::install_session_routes(httplib::Server& svr) {
  // ---- sessions ----------------------------------------------------------
  // ---- history search ------------------------------------------------------
  // Search the workspace's conversations: the titles, what was said, what was
  // thought, what was called - and the trajectory, where a command's output
  // lives. The query is a literal string (完全字符串匹配), like the file search.
  svr.Get(R"(/api/workspaces/([^/]+)/sessions/search)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            const std::string q = trim(req.has_param("q") ? req.get_param_value("q") : "");
            if (q.empty()) {
              send_error(res, 400, "bad_request", "'q' is required");
              return;
            }

            HistoryQuery query;
            query.text = q;
            // scope: all | title | messages | trajectory
            const std::string scope =
                to_lower(trim(req.has_param("scope") ? req.get_param_value("scope") : "all"));
            if (scope == "title" || scope == "titles") {
              query.titles = true;
              query.messages = false;
              query.trajectory = false;
            } else if (scope == "messages" || scope == "message" || scope == "transcript") {
              query.titles = false;
              query.messages = true;
              query.trajectory = false;
            } else if (scope == "trajectory" || scope == "trace") {
              query.titles = false;
              query.messages = false;
              query.trajectory = true;
            } else if (scope == "all" || scope.empty()) {
              query.titles = true;
              query.messages = true;
              query.trajectory = true;
            } else {
              send_error(res, 400, "bad_request",
                         "scope must be one of: all, title, messages, trajectory (got '" + scope +
                             "')");
              return;
            }

            query.whole = req.has_param("exact") &&
                          (req.get_param_value("exact") == "1" ||
                           req.get_param_value("exact") == "true");
            query.case_sensitive = req.has_param("case") &&
                                   (req.get_param_value("case") == "1" ||
                                    req.get_param_value("case") == "true");
            if (req.has_param("limit")) {
              const long long limit = atoll(req.get_param_value("limit").c_str());
              if (limit > 0) query.max_results = static_cast<std::size_t>(limit > 200 ? 200 : limit);
            }

            const HistoryResults found = ws.search_history(query);
            nlohmann::json list = nlohmann::json::array();
            for (std::size_t i = 0; i < found.hits.size(); ++i) {
              list.push_back(found.hits[i].to_json());
            }
            nlohmann::json j = nlohmann::json::object();
            j["query"] = q;
            j["scope"] = scope.empty() ? "all" : scope;
            j["exact"] = query.whole;
            j["case_sensitive"] = query.case_sensitive;
            j["results"] = list;
            j["count"] = found.hits.size();
            j["sessions_scanned"] = found.sessions_scanned;
            j["truncated"] = found.truncated;
            j["sessions_skipped"] = found.sessions_skipped;
            send_json(res, j);
          });

  svr.Get(R"(/api/workspaces/([^/]+)/sessions)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
            const std::vector<SessionInfo> sessions = ws.list_sessions();
            nlohmann::json list = nlohmann::json::array();
            for (std::size_t i = 0; i < sessions.size(); ++i) list.push_back(sessions[i].to_json());
            nlohmann::json j = nlohmann::json::object();
            j["sessions"] = list;
            send_json(res, j);
          });

  // ---- history cleaner --------------------------------------------------
  // POST /api/workspaces/{id}/gc
  //   {}                          -> the limits from the settings
  //   {"dry_run": true}           -> only report what would happen
  //   {"max_age_days": 30, ...}   -> override the limits for this call
  svr.Post(R"(/api/workspaces/([^/]+)/gc)",
           [this](const httplib::Request& req, httplib::Response& res) {
             Workspace ws;
             std::string err;
             if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
             const Settings& s = ws.settings();
             HistoryGcLimits limits;
             limits.max_age_days = s.history_max_age_days;
             limits.max_bytes = s.history_max_bytes;
             limits.compress_after_days = s.history_compress_after_days;
             limits.keep_recent = s.history_keep_recent;
             if (!trim(req.body).empty()) {
               nlohmann::json body;
               if (!parse_json_body(req, &body, res)) return;
               if (body.contains("dry_run") && body["dry_run"].is_boolean())
                 limits.dry_run = body["dry_run"].get<bool>();
               if (body.contains("max_age_days") && body["max_age_days"].is_number_integer())
                 limits.max_age_days = body["max_age_days"].get<int>();
               if (body.contains("max_bytes") && body["max_bytes"].is_number_integer())
                 limits.max_bytes = body["max_bytes"].get<int64_t>();
               if (body.contains("compress_after_days") &&
                   body["compress_after_days"].is_number_integer())
                 limits.compress_after_days = body["compress_after_days"].get<int>();
               if (body.contains("keep_recent") && body["keep_recent"].is_number_integer())
                 limits.keep_recent = body["keep_recent"].get<int>();
             }
             HistoryGcReport report;
             if (!ws.gc_history(limits, &report, &err)) {
               send_error(res, 500, "gc_failed", err);
               return;
             }
             nlohmann::json j = report.to_json();
             // Where the bytes are: the history is what the cleaner can move,
             // the rest is the workspace's own business.
             const int64_t session_bytes = tree_size(ws.sessions_dir());
             const int64_t trajectory_bytes = tree_size(path_join(ws.run_dir(), "trajectories"));
             nlohmann::json usage = nlohmann::json::object();
             usage["sessions_bytes"] = session_bytes;
             usage["trajectories_bytes"] = trajectory_bytes;
             usage["run_dir_bytes"] = report.bytes_before;
             usage["other_bytes"] = report.bytes_before - session_bytes - trajectory_bytes;
             j["usage"] = usage;
             j["limits"] = {{"max_age_days", limits.max_age_days},
                            {"max_bytes", limits.max_bytes},
                            {"compress_after_days", limits.compress_after_days},
                            {"keep_recent", limits.keep_recent}};
             send_json(res, j);
           });

  svr.Post(R"(/api/workspaces/([^/]+)/sessions)",
           [this](const httplib::Request& req, httplib::Response& res) {
             nlohmann::json body;
             if (!parse_json_body(req, &body, res)) return;
             Workspace ws;
             std::string err;
             if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
             Session session;
             if (!ws.create_session(json_string(body, "title"), &session, &err)) {
               send_error(res, 400, "session_error", err);
               return;
             }
             send_json(res, session.info.to_json());
           });

  svr.Get(R"(/api/sessions/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!find_session_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            Session session;
            if (!ws.load_session(req.matches[1].str(), &session, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            nlohmann::json messages = nlohmann::json::array();
            for (std::size_t i = 0; i < session.messages.size(); ++i) {
              messages.push_back(session.messages[i].to_store());
            }
            nlohmann::json todos = nlohmann::json::array();
            for (std::size_t i = 0; i < session.todos.size(); ++i) {
              todos.push_back(session.todos[i].to_json());
            }
            nlohmann::json artifacts = nlohmann::json::array();
            for (std::size_t i = 0; i < session.artifacts.size(); ++i) {
              artifacts.push_back(session.artifacts[i].to_json());
            }
            nlohmann::json j = nlohmann::json::object();
            j["session"] = session.info.to_json();
            j["workspace_id"] = ws.id();
            // How much of the history is already folded into the summary: the UI
            // shows it, so a long session says what the model no longer sees.
            j["summary_upto"] = session.summary_upto;
            j["summary_bytes"] = session.summary.size();
            j["messages"] = messages;
            j["todos"] = todos;
            // The steps the last turn left open (the plan itself is closed).
            if (!session.todo_carry.empty()) {
              nlohmann::json carry = nlohmann::json::array();
              for (std::size_t i = 0; i < session.todo_carry.size(); ++i) {
                carry.push_back(session.todo_carry[i].to_json());
              }
              j["todo_carry"] = carry;
            }
            j["artifacts"] = artifacts;
            send_json(res, j);
          });

  // ---- export / import a session -----------------------------------------
  // Export is one self-contained HTML file: CSS inlined, images inlined as
  // data: URLs, no network, no sidecar directory. Double-click it on any
  // machine and the conversation is there. The same file carries the session as
  // JSON, so it can be imported back (here or on another device) instead of
  // only being read.
  svr.Get(R"(/api/sessions/([^/]+)/export)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!find_session_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            Session session;
            if (!ws.load_session(req.matches[1].str(), &session, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            // The download menu asks for a slice of the conversation: one turn
            // ("会话") or the whole topic ("主题"), with the questions and the
            // answers or with everything in between. Without those parameters
            // the export is the full transcript, exactly as it always was.
            const std::string scope = to_lower(trim(req.get_param_value("scope")));
            const std::string detail = to_lower(trim(req.get_param_value("detail")));
            ExportSelection selection;
            if (!scope.empty() || !detail.empty()) {
              selection.scope = (scope == "turn") ? ExportSelection::Scope::kTurn
                                                  : ExportSelection::Scope::kTopic;
              selection.detail = (detail == "brief") ? ExportSelection::Detail::kBrief
                                                     : ExportSelection::Detail::kFull;
              selection.turn = atoi(req.get_param_value("turn").c_str());
            }
            std::map<std::string, std::string> image_data;
            std::string html;
            std::string name;
            std::size_t messages = session.messages.size();
            if (selection.scope == ExportSelection::Scope::kLegacy) {
              html = export_session_html(ws, session, std::string(tea::version_string()),
                                         ExportLimits(), &image_data);
              name = export_file_name(session.info.title);
            } else {
              // "turn 0" means the last turn: the newest thing said.
              if (selection.scope == ExportSelection::Scope::kTurn) {
                const std::size_t turns = session_turn_count(session);
                if (selection.turn < 1) selection.turn = static_cast<int>(turns);
                if (turns == 0 || static_cast<std::size_t>(selection.turn) > turns) {
                  send_error(res, 404, "not_found", "no such turn in this session");
                  return;
                }
              }
              // Which turns were interrupted: only the trajectory knows, the
              // session file does not say. A turn that was interrupted and the
              // turns that continued it are shown as ONE session in the file.
              std::vector<TurnVerdict> verdicts;
              {
                std::vector<TrajectoryTurn> trajectory;
                std::string terr;
                if (!load_trajectory_turns(trajectory_file_path(ws.run_dir(), session.info.id),
                                           &trajectory, &terr)) {
                  LOG_WARN("export: no trajectory for session ", session.info.id, " (", terr,
                           "); only the transcript's own marks are used");
                }
                // Without a trajectory the transcript may still say: a tool
                // result that was cancelled is the mark of an interrupted turn.
                verdicts = session_turn_verdicts(session, trajectory);
              }
              html = export_conversation_html(ws, session, std::string(tea::version_string()),
                                              selection, ExportLimits(), &image_data,
                                              &messages, verdicts);
              std::string tag =
                  (selection.scope == ExportSelection::Scope::kTurn) ? "turn" : "topic";
              if (selection.scope == ExportSelection::Scope::kTurn) {
                tag += "-" + std::to_string(selection.turn);
              }
              tag += (selection.detail == ExportSelection::Detail::kBrief) ? "-brief" : "-full";
              name = export_file_name_for(session.info.title, tag);
            }
            res.set_header("Content-Disposition",
                           "attachment; filename=\"" + name + "\"; filename*=UTF-8''" +
                               rfc5987_name(name));
            res.set_header("Cache-Control", "no-store");
            res.set_header("Access-Control-Allow-Origin", "*");
            res.set_header("X-Session-Messages",
                           std::to_string(static_cast<long long>(messages)));
            res.set_header("X-Export-Images", std::to_string(image_data.size()));
            if (selection.scope != ExportSelection::Scope::kLegacy) {
              res.set_header("X-Export-Scope",
                             selection.scope == ExportSelection::Scope::kTurn ? "turn" : "topic");
              res.set_header("X-Export-Detail",
                             selection.detail == ExportSelection::Detail::kBrief ? "brief"
                                                                                 : "full");
            }
            LOG_INFO("export: session ", session.info.id, " -> ", name, " (", html.size(),
                     " B, ", image_data.size(), " image(s))");
            res.set_content(html, "text/html; charset=utf-8");
          });

  // Import: the body may be an exported HTML file (raw, or {"html": "..."}) or
  // the session JSON on its own ({"messages": [...]}). A new session is always
  // created - importing twice must not overwrite the conversation it came from.
  svr.Post(R"(/api/workspaces/([^/]+)/sessions/import)",
           [this](const httplib::Request& req, httplib::Response& res) {
             Workspace ws;
             std::string err;
             if (!open_workspace_or_404(req.matches[1].str(), &ws, res, &err)) return;
             if (trim(req.body).empty()) {
               send_error(res, 400, "bad_request",
                          "send the exported .html file, {\"html\": \"...\"} or the session "
                          "JSON");
               return;
             }
             if (req.body.size() > 64u * 1024u * 1024u) {
               send_error(res, 413, "too_large", "the export must be smaller than 64 MB");
               return;
             }
             std::string source = req.body;
             // A JSON wrapper ({"html": "..."} or the payload itself) is unwrapped
             // here; anything else is treated as the HTML file itself.
             if (trim(source)[0] == '{') {
               nlohmann::json body = nlohmann::json::parse(source, nullptr, false);
               if (body.is_object()) {
                 const std::string wrapped = json_string(body, "html");
                 if (!wrapped.empty()) {
                   source = wrapped;
                 } else if (body.contains("messages")) {
                   Session session;
                   if (!import_session_payload(ws, body, &session, &err)) {
                     send_error(res, 400, "bad_request", err);
                     return;
                   }
                   nlohmann::json j = session.info.to_json();
                   j["imported"] = true;
                   send_json(res, {{"ok", true}, {"session", j},
                                   {"messages", session.messages.size()}});
                   return;
                 }
               }
             }
             nlohmann::json payload;
             if (!extract_session_json_from_html(source, &payload, &err)) {
               send_error(res, 400, "bad_export", err);
               return;
             }
             Session session;
             if (!import_session_payload(ws, payload, &session, &err)) {
               send_error(res, 400, "bad_export", err);
               return;
             }
             nlohmann::json j = session.info.to_json();
             j["imported"] = true;
             LOG_INFO("import: created session ", session.info.id, " from an export (",
                      session.messages.size(), " messages)");
             send_json(res, {{"ok", true}, {"session", j},
                             {"messages", session.messages.size()}});
           });

  // The task list is writeable from outside as well: the UI ticks items off, and
  // a controlling agent can drive the plan without going through a chat turn.
  // Body: {"items": [...]} replaces the list, or {"index": n | "id": "t1",
  // "status": "...", "text": "..."} updates one entry.
  svr.Put(R"(/api/sessions/([^/]+)/todos)",
          [this](const httplib::Request& req, httplib::Response& res) {
            nlohmann::json body;
            if (!parse_json_body(req, &body, res)) return;
            Workspace ws;
            std::string err;
            if (!find_session_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            // A running turn owns its Session copy and writes it back wholesale,
            // so an edit made here would be undone by the worker's next save -
            // or, worse, the worker's save would be undone by this one. Refuse
            // and say why instead of silently losing the click.
            if (session_turn_running(req.matches[1].str())) {
              send_error(res, 409, "turn_running",
                         "this session's turn is still running and owns the task list; "
                         "tick items off after it finishes (the agent updates the list itself "
                         "while it works)");
              return;
            }
            Session session;
            if (!ws.load_session(req.matches[1].str(), &session, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            if (body.contains("items")) {
              if (!body["items"].is_array()) {
                send_error(res, 400, "bad_request", "'items' must be an array");
                return;
              }
              std::vector<TodoItem> next;
              for (auto it = body["items"].begin(); it != body["items"].end(); ++it) {
                TodoItem item = TodoItem::from_json(*it);
                if (trim(item.text).empty()) continue;
                if (item.id.empty()) item.id = "t" + std::to_string(next.size() + 1);
                next.push_back(item);
              }
              session.todos = next;
            } else {
              // The plan the user is working on: the live list, or - when the
              // plan was closed with the last turn - the steps it left. Ticking
              // one of them takes the plan over: it becomes the live list
              // again, and the next turn continues it.
              bool from_carry = false;
              if (session.todos.empty() && !session.todo_carry.empty()) {
                session.todos = session.todo_carry;
                session.todo_carry.clear();
                from_carry = true;
              }
              const std::string id = json_string(body, "id");
              const long long index = body.contains("index") && body["index"].is_number()
                                          ? body["index"].get<long long>()
                                          : 0;
              std::size_t at = session.todos.size();
              for (std::size_t i = 0; i < session.todos.size(); ++i) {
                if ((!id.empty() && session.todos[i].id == id) ||
                    (id.empty() && index >= 1 &&
                     static_cast<std::size_t>(index) == i + 1)) {
                  at = i;
                  break;
                }
              }
              if (at >= session.todos.size()) {
                if (from_carry) {
                  // Nothing was found: put the steps back where they were.
                  session.todo_carry = session.todos;
                  session.todos.clear();
                }
                send_error(res, 404, "not_found", "no such todo item");
                return;
              }
              const std::string status = to_lower(trim(json_string(body, "status")));
              const std::string text = json_string(body, "text");
              if (!status.empty()) {
                if (!TodoItem::valid_status(status)) {
                  send_error(res, 400, "bad_request", "status must be pending, active or done");
                  return;
                }
                if (status == "active") {
                  for (std::size_t i = 0; i < session.todos.size(); ++i) {
                    if (i != at && session.todos[i].status == "active") {
                      session.todos[i].status = "pending";
                    }
                  }
                }
                session.todos[at].status = status;
              }
              if (!trim(text).empty()) session.todos[at].text = trim(text);
            }
            // A plan the user has ticked off completely is finished: drop it
            // instead of carrying it into the next turn.
            if (todos_finished(session.todos)) session.todos.clear();
            // The user edits the plan, so the leftover of the last turn is
            // theirs now: the next turn does not take it over any more.
            session.todo_carry.clear();
            session.info.updated_at = now_iso8601();
            if (!ws.save_session(session, &err)) {
              send_error(res, 500, "io_error", err);
              return;
            }
            // The list has its own write path (a running turn writes its own
            // copy of the session back; the list is not part of that).
            if (!ws.save_todos(req.matches[1].str(), session.todos, &err)) {
              send_error(res, 500, "io_error", err);
              return;
            }
            int total = 0, done = 0;
            todo_counts(session.todos, &total, &done);
            nlohmann::json items = nlohmann::json::array();
            for (std::size_t i = 0; i < session.todos.size(); ++i) {
              items.push_back(session.todos[i].to_json());
            }
            nlohmann::json carry = nlohmann::json::array();
            for (std::size_t i = 0; i < session.todo_carry.size(); ++i) {
              carry.push_back(session.todo_carry[i].to_json());
            }
            send_json(res, {{"ok", true}, {"items", items}, {"total", total}, {"done", done},
                            {"todo_carry", carry}});
          });

  svr.Delete(R"(/api/sessions/([^/]+))",
             [this](const httplib::Request& req, httplib::Response& res) {
               Workspace ws;
               std::string err;
               if (!find_session_workspace(req.matches[1].str(), &ws, &err)) {
                 send_error(res, 404, "not_found", err);
                 return;
               }
               // The worker would keep saving the transcript it holds and
               // resurrect the file (with an index entry) after the delete.
               if (session_turn_running(req.matches[1].str())) {
                 send_error(res, 409, "turn_running",
                            "this session's turn is still running; stop it before deleting the "
                            "session, otherwise the worker would write it back");
                 return;
               }
               if (!ws.delete_session(req.matches[1].str(), &err)) {
                 send_error(res, 400, "session_error", err);
                 return;
               }
               send_ok(res);
             });

  // Renaming is what the sidebar's session index calls; the title is display-only.
  svr.Patch(R"(/api/sessions/([^/]+))",
            [this](const httplib::Request& req, httplib::Response& res) {
              nlohmann::json body;
              if (!parse_json_body(req, &body, res)) return;
              Workspace ws;
              std::string err;
              if (!find_session_workspace(req.matches[1].str(), &ws, &err)) {
                send_error(res, 404, "not_found", err);
                return;
              }
              const std::string title = json_string(body, "title");
              if (trim(title).empty()) {
                send_error(res, 400, "bad_request", "'title' is required");
                return;
              }
              // The running turn saves the whole Session, title included, so a
              // rename now would flicker back at its next iteration.
              if (session_turn_running(req.matches[1].str())) {
                send_error(res, 409, "turn_running",
                           "this session's turn is still running and will write the old title "
                           "back; rename it after the turn finishes");
                return;
              }
              if (!ws.rename_session(req.matches[1].str(), title, &err)) {
                send_error(res, 400, "session_error", err);
                return;
              }
              send_ok(res);
            });

  // ---- forking a session -------------------------------------------------
  // A branch starts as a copy of the parent's transcript through the end of the
  // selected turn; the next message sent to it becomes that branch's next turn
  // while the parent keeps going its own way. `message_index` addresses a user
  // message of the parent (the child also gets the assistant/tool messages that
  // answered it), omitted or negative forks at the end, and `title` overrides
  // the generated "分叉 <turn> · <parent title>".
  svr.Post(R"(/api/sessions/([^/]+)/fork)",
           [this](const httplib::Request& req, httplib::Response& res) {
             nlohmann::json body;
             if (!parse_json_body(req, &body, res)) return;
             const std::string session_id = req.matches[1].str();
             Workspace ws;
             std::string err;
             if (!find_session_workspace(session_id, &ws, &err)) {
               send_error(res, 404, "not_found", err);
               return;
             }
             long long message_index = -1;
             auto idx_it = body.find("message_index");
             if (idx_it != body.end() && !idx_it->is_null()) {
               if (idx_it->is_number_unsigned()) {
                 const unsigned long long v = idx_it->get<unsigned long long>();
                 if (v > 1000000000ull) {
                   send_error(res, 400, "bad_request", "'message_index' is out of range");
                   return;
                 }
                 message_index = static_cast<long long>(v);
               } else if (idx_it->is_number_integer()) {
                 message_index = idx_it->get<long long>();
               } else {
                 send_error(res, 400, "bad_request", "'message_index' must be an integer");
                 return;
               }
             }
             // Copying a transcript that a running turn is still appending to
             // would freeze a half-finished answer into the branch. The UI does
             // not arm a fork point while streaming; this covers direct callers.
             {
               std::lock_guard<std::mutex> lock(mu);
               auto it = turns.find(session_id);
               if (it != turns.end() && it->second && !it->second->finished()) {
                 send_error(res, 409, "turn_running",
                            "this session has a turn in progress; it must finish before it "
                            "can be forked");
                 return;
               }
             }
             Session child;
             if (!ws.fork_session(session_id, message_index, json_string(body, "title"), &child,
                                  &err)) {
               send_error(res, 400, "fork_failed", err);
               return;
             }
             nlohmann::json messages = nlohmann::json::array();
             for (std::size_t i = 0; i < child.messages.size(); ++i) {
               messages.push_back(child.messages[i].to_store());
             }
             nlohmann::json j = nlohmann::json::object();
             j["ok"] = true;
             j["workspace_id"] = ws.id();
             j["session"] = child.info.to_json();
             j["messages"] = messages;
             send_json(res, j);
           });

  // ---- trajectories (the per-turn audit trail) ---------------------------
  // One JSONL file per session (`<run_dir>/trajectories/<session_id>.jsonl`,
  // one line per turn). The default view is the newest turn summaries first;
  // `?full=1` adds steps and file changes, `?format=jsonl` hands the raw bytes
  // to a controlling agent, and `/api/turns/<id>/trajectory` addresses exactly
  // the turn the SSE `done` event announced as `trajectory_id`.
  svr.Get(R"(/api/sessions/([^/]+)/trajectory)",
          [this](const httplib::Request& req, httplib::Response& res) {
            const std::string session_id = req.matches[1].str();
            // The id becomes a file name further down; refuse anything that is
            // not a plain id so a crafted path cannot escape the run directory.
            if (!trajectory_id_is_safe(session_id)) {
              send_error(res, 400, "bad_request", "invalid session id");
              return;
            }
            Workspace ws;
            std::string err;
            if (!find_session_workspace(session_id, &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            const std::string path = trajectory_file_path(ws.run_dir(), session_id);
            // The cleaner may have compressed a cold trajectory.
            if (!path_is_file(path) && !path_is_file(path + ".gz")) {
              send_error(res, 404, "not_found",
                         "no trajectory recorded for session " + session_id);
              return;
            }
            if (req.has_param("format") &&
                to_lower(req.get_param_value("format")) == "jsonl") {
              std::string bytes;
              if (!read_file_maybe_gzip(path, &bytes, nullptr, kTrajectoryReadLimit)) {
                send_error(res, 400, "read_failed", "cannot read " + path);
                return;
              }
              res.status = 200;
              res.set_header("Access-Control-Allow-Origin", "*");
              res.set_header("Cache-Control", "no-store");
              res.set_content(bytes, "application/x-ndjson; charset=utf-8");
              return;
            }
            std::vector<nlohmann::json> turns;
            if (!load_trajectories(path, &turns, &err)) {
              send_error(res, 400, "trajectory_error", err);
              return;
            }
            const bool full = req.has_param("full") && req.get_param_value("full") != "0";
            nlohmann::json list = nlohmann::json::array();
            for (std::size_t i = 0; i < turns.size(); ++i) {
              list.push_back(full ? turns[i] : trajectory_summary(turns[i]));
            }
            send_json(res, list);
          });

  svr.Get(R"(/api/turns/([^/]+)/trajectory)",
          [this](const httplib::Request& req, httplib::Response& res) {
            const std::string turn_id = req.matches[1].str();
            if (!trajectory_id_is_safe(turn_id)) {
              send_error(res, 400, "bad_request", "invalid turn id");
              return;
            }
            // Turn ids are not indexed, so scan the registered workspaces'
            // session files and stop at the first hit (which is what a caller
            // polling right after `done` gets).
            std::vector<WorkspaceEntry> entries;
            {
              std::lock_guard<std::mutex> lock(mu);
              for (std::size_t i = 0; i < registry->entries().size(); ++i) {
                entries.push_back(registry->entries()[i]);
              }
            }
            for (std::size_t i = 0; i < entries.size(); ++i) {
              if (entries[i].path.empty() || !path_is_dir(entries[i].path)) continue;
              Workspace ws;
              std::string err;
              if (!ws.open(entries[i], config->settings, &err)) continue;
              const std::string dir = path_join(ws.run_dir(), "trajectories");
              if (!path_is_dir(dir)) continue;
              std::vector<DirEntryInfo> files;
              if (!list_directory(dir, &files, &err)) continue;
              for (std::size_t k = 0; k < files.size(); ++k) {
                if (files[k].is_dir) continue;
                if (path_extension(files[k].name) != ".jsonl") continue;
                std::vector<nlohmann::json> turns;
                if (!load_trajectories(files[k].path, &turns, &err)) continue;
                for (std::size_t t = 0; t < turns.size(); ++t) {
                  if (turns[t].value("turn_id", std::string()) != turn_id) continue;
                  send_json(res, turns[t]);
                  return;
                }
              }
            }
            send_error(res, 404, "not_found", "no trajectory recorded for turn " + turn_id);
          });

}
}  // namespace tea
