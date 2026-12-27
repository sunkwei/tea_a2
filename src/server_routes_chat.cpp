// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_routes_chat.cpp -- the chat (SSE) and the turn handles.
#include "server_internal.h"

namespace tea {
void ApiServer::Impl::install_chat_routes(httplib::Server& svr) {
  // ---- chat (SSE) --------------------------------------------------------
  svr.Post("/api/chat", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_chat(req, res);
  });

  // ---- the turn handle ---------------------------------------------------
  //
  // A caller that submits a turn asynchronously gets a handle back and walks
  // away: the turn keeps working, and the handle is how it finds out how it
  // went. These routes are that handle:
  //
  //   GET  /api/turns                the recent handles, newest first
  //   GET  /api/turns/{id}           the state, the result, the usage
  //   POST /api/turns/{id}/stop      stop exactly this turn
  //   GET  /api/turns/{id}/events    the frames (replay + live)
  //
  // The handle is the same id the trajectory uses, so the audit trail of the
  // turn is at GET /api/turns/{id}/trajectory.
  svr.Get(R"(/api/turns)", [this](const httplib::Request& req , httplib::Response& res) {
    handle_chat_root_4(req, res);
  });

  // ---- what was cut off ---------------------------------------------------
  //
  // The turns that did not end normally, as the durable records describe
  // them: the ones the process went away in the middle of, and the ones the
  // provider gave up on. It is the operator's view after a restart - "what
  // did I lose, and how far did it get?".
  svr.Get("/api/recovery", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_recovery(req, res);
  });

  svr.Get(R"(/api/turns/([^/]+))", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_root(req, res);
  });

  svr.Post(R"(/api/turns/([^/]+)/stop)", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_root_2(req, res);
  });

  svr.Get(R"(/api/turns/([^/]+)/events)", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_root_3(req, res);
  });

  // The answer to an approval request: the turn is held at the gate of one
  // action (see approval.h), and this is how a person lets it through
  // (allow_once / allow_always) or stops it (deny).
  svr.Post(R"(/api/turns/([^/]+)/approvals/([^/]+))", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_approval(req, res);
  });

  // ---- re-attaching to a turn that is still running -----------------------
  // "Is this session's turn still running, and from which sequence number can I
  // replay it?" The UI asks when it opens a session - a reload, a second tab, a
  // laptop waking up - so a turn that outlived its connection is picked up
  // instead of being shown as a conversation that stopped mid-sentence.
  svr.Get("/api/chat/turn", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_turn(req, res);
  });

  // Every turn that is still running, newest first. A browser that opens cold -
  // another machine, another profile, no localStorage - has no idea what it was
  // looking at, so this is how it finds work in progress instead of landing on
  // the first workspace in the index and showing an empty chat.
  svr.Get("/api/chat/turns", [this](const httplib::Request& req , httplib::Response& res) {
    handle_chat_turns(req, res);
  });

  // Re-attach: replay everything after `since` (0 or omitted = the whole buffer),
  // then follow live. This is what a reopened browser calls.
  svr.Post("/api/chat/attach", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_attach(req, res);
  });

  svr.Post("/api/chat/stop", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_stop(req, res);
  });

  // ---- queued messages ---------------------------------------------------
  // A message typed while a turn is still running does not start a second turn:
  // it goes into the **session's** queue. By default it waits for the running
  // turn to end and then starts a turn of its own ("insert": "after"); with
  // {"insert": "now"} the running turn adopts it before its next model
  // request.
  //
  // The queue belongs to the session, so it outlives the turn: stopping the
  // turn hands the remaining messages back to the caller (`queue_unconsumed`
  // on the SSE stream) instead of firing them later in an unrelated turn.
  svr.Post("/api/chat/queue", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_queue(req, res);
  });

  svr.Post("/api/chat/queue/cancel", [this](const httplib::Request& req,
                                            httplib::Response& res) {
                                              handle_chat_cancel(req, res);
  });

  svr.Get("/api/chat/queue", [this](const httplib::Request& req, httplib::Response& res) {
            handle_chat_queue_2(req, res);
  });

}

void ApiServer::Impl::handle_chat_chat(const httplib::Request& req, httplib::Response& res) {
    // The process is restarting: the turns that are already running are being
    // finished first. A new one would die with the process, so it is refused
    // with a reason instead of pretending to work.
    if (draining.load()) {
      send_error(res, 503, "shutting_down",
       "the agent is restarting; the running turns are being finished first - "
       "try again in a moment");
      return;
    }
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;

    // "async": the caller submits the turn and walks away. It gets a handle
    // back (202) and asks later how it went. Without the flag the route
    // behaves exactly as before: one SSE stream, held until the turn ends.
    bool async_submit = false;
    if (body.contains("async")) {
      if (!body["async"].is_boolean()) {
        send_error(res, 400, "bad_request", "'async' must be true or false");
        return;
      }
      async_submit = body["async"].get<bool>();
    }

    // ---- the idempotency key -------------------------------------------
    // The same request asked twice is one request: the answer is remembered
    // (in the tea home, so it survives a restart), and a retry gets it back
    // instead of starting a second turn. The key may come in the header or
    // in the body - the task queue sends both.
    nlohmann::json fingerprint_body = body;
    fingerprint_body.erase("idempotency_key");
    IdempotencyContext idem(
        idempotency.get(),
        idempotency_key_of(req.get_header_value("Idempotency-Key"),
                 json_string(body, "idempotency_key")),
        idempotency_fingerprint(req.path, dump_json(fingerprint_body)), res);
    if (idem.done()) return;          // the answer was replayed, or it conflicts
    if (!idem.replay_turn_id().empty()) {
      // The same request: the turn it started is still known. Follow it
      // instead of starting a new one.
      std::shared_ptr<ChatTurn> earlier = find_turn_by_id(idem.replay_turn_id());
      if (earlier) {
        LOG_INFO("chat: the idempotency key names a turn that already exists: ",
       idem.replay_turn_id());
        if (async_submit) {
// The same answer as the first time: the same turn, the same
// handle, the same 202.
if (!idem.replay_body().empty()) {
  res.status = idem.replay_status();
  res.set_header("Access-Control-Allow-Origin", "*");
  res.set_header("Cache-Control", "no-store");
  res.set_content(idem.replay_body(), "application/json; charset=utf-8");
}
return;
        }
        follow_turn(req, res, earlier, 0, true);
        return;
      }
      // The turn is gone (the server restarted): the work died with it, so
      // it has to be done again. The remembered answer is replaced below.
      LOG_INFO("chat: the turn of the idempotency key is gone: ", idem.replay_turn_id());
    }

    if (!config->loaded) {
      send_error(res, 409, "config_missing",
       "no provider.yaml is configured yet; upload it in the web UI");
      return;
    }
    const std::string message = json_string(body, "message");
    // A message may be image-only ("look at this"), so emptiness is checked
    // after the attachments are parsed below.
    nlohmann::json::const_iterator images_it = body.find("images");
    const nlohmann::json images_json =
        images_it != body.end() ? *images_it : nlohmann::json();
    // An empty "images": [] must not turn into an empty turn.
    if (trim(message).empty() && (!images_json.is_array() || images_json.empty())) {
      send_error(res, 400, "bad_request", "'message' is required");
      return;
    }
    std::string workspace_id = json_string(body, "workspace_id");
    if (workspace_id.empty()) {
      // A caller that knows the workspace by name ("工作区 video_analyse") or
      // path, rather than by the id the web UI uses, can say so in
      // "workspace": the device resolves it against its own registry. The id
      // stays the canonical reference; this just saves the caller a lookup.
      const std::string workspace_ref = trim(json_string(body, "workspace"));
      if (!workspace_ref.empty()) {
        std::vector<WorkspaceEntry> known;
        {
          std::lock_guard<std::mutex> lock(mu);
          known = registry->entries();
        }
        auto strip_slashes = [](std::string v) {
          while (!v.empty() && (v.back() == '/' || v.back() == '\\')) v.pop_back();
          return v;
        };
        const std::string ref_trim = strip_slashes(workspace_ref);
        const std::string ref_lower = to_lower(ref_trim);
        const WorkspaceEntry* hit = nullptr;
        for (std::size_t i = 0; i < known.size() && !hit; ++i)
          if (known[i].id == workspace_ref) hit = &known[i];
        for (std::size_t i = 0; i < known.size() && !hit; ++i)
          if (known[i].name == workspace_ref) hit = &known[i];
        for (std::size_t i = 0; i < known.size() && !hit; ++i)
          if (to_lower(known[i].name) == ref_lower) hit = &known[i];
        for (std::size_t i = 0; i < known.size() && !hit; ++i)
          if (strip_slashes(known[i].path) == ref_trim) hit = &known[i];
        for (std::size_t i = 0; i < known.size() && !hit; ++i)
          if (to_lower(strip_slashes(known[i].path)) == ref_lower) hit = &known[i];
        if (!hit) {
          std::string names;
          for (std::size_t i = 0; i < known.size(); ++i) {
            if (!names.empty()) names += ", ";
            names += known[i].name.empty() ? known[i].id : known[i].name;
          }
          send_error(res, 404, "not_found",
             "no workspace named '" + workspace_ref + "' on this device; " +
                 (names.empty() ? std::string("it has no registered workspaces yet")
                                : "known workspaces: " + names));
          return;
        }
        workspace_id = hit->id;
      }
    }
    if (workspace_id.empty()) {
      send_error(res, 400, "bad_request", "'workspace_id' is required (or 'workspace': a name/path/id)");
      return;
    }
    const std::string requested_session = request_session_id(req, body);
    // The thinking level for this turn, if the caller named one. "auto" and
    // "not given" are different answers, so the flag is kept separately:
    // "auto" means "do not send the field at all", not given means "the
    // model's own configuration decides".
    bool effort_given = false;
    std::string effort_value;
    if (body.contains("reasoning_effort") && body["reasoning_effort"].is_string()) {
      effort_given = true;
      effort_value = trim(body["reasoning_effort"].get<std::string>());
      if (effort_value.empty()) effort_value = "auto";
    }
    bool interrupt = false;
    if (body.contains("interrupt")) {
      if (!body["interrupt"].is_boolean()) {
        send_error(res, 400, "bad_request", "'interrupt' must be true or false");
        return;
      }
      interrupt = body["interrupt"].get<bool>();
    }

    // "insert": when the message takes effect.
    //   "after" (the default): the message waits for the running turn to end
    //     and then starts a turn of its own - the running turn is not
    //     disturbed at all.
    //   "now": the running turn adopts the message before its next model
    //     request, so the tool calls it decides next already know about it.
    InsertMode insert_mode = InsertMode::kAfter;
    if (!parse_insert_mode_field(body, &insert_mode, res)) return;

    if (chat_same_session_policy(res, message, images_json, requested_session, interrupt,
                           insert_mode, async_submit,
                           json_string(body, "provider"), json_string(body, "model"),
                           effort_given, effort_value)) return;
    TurnSpec spec;
    if (!chat_build_turn_spec(req, res, body, message, workspace_id, requested_session, &spec)) return;
    // ---- image attachments ------------------------------------------------
    if (images_json.is_array() && !images_json.empty()) {
      if (images_json.size() > kMaxImagesPerMessage) {
        send_error(res, 400, "too_many_images",
         "at most " + std::to_string(kMaxImagesPerMessage) + " images per message");
        return;
      }
      // Reject before doing any work if the target model cannot see images:
      // otherwise the provider answers with a confusing 400, or silently
      // ignores them and the user believes the model looked at the picture.
      const ProviderInfo* pinfo =
config->provider(spec.provider.empty() ? config->active_provider : spec.provider);
      std::string model_name = spec.model.empty() ? (pinfo ? pinfo->primary_model() : std::string())
                                        : spec.model;
      const ModelInfo* minfo = pinfo ? pinfo->find_model(model_name) : nullptr;
      // Mirror the agent's fallback: an unknown model name resolves to the
      // provider's default, so a stale id in the UI must not look like "this
      // model cannot see images".
      if (pinfo && !minfo && !pinfo->models.empty()) {
        model_name = pinfo->primary_model();
        minfo = pinfo->find_model(model_name);
      }
      if (!pinfo || !minfo || !minfo->supports_vision) {
        send_error(res, 400, "vision_unsupported",
         "model '" + (pinfo ? pinfo->name : std::string("?")) + " / " + model_name +
             "' does not declare supports_vision; set it in provider.yaml or pick a "
             "vision model before attaching images");
        return;
      }
      for (std::size_t i = 0; i < images_json.size(); ++i) {
        const nlohmann::json& item = images_json[i];
        std::string raw;
        if (item.is_string()) raw = item.get<std::string>();
        else if (item.is_object()) raw = json_string(item, "data");
        if (raw.empty()) {
send_error(res, 400, "bad_request", "image " + std::to_string(i + 1) + " has no data");
return;
        }
        spec.image_payloads.push_back(raw);
      }
    }

    // ---- start the turn ---------------------------------------------------
    TurnError launch_err;
    std::shared_ptr<ChatTurn> turn = launch_turn(spec, &launch_err);
    if (!turn) {
      send_error(res, launch_err.status, launch_err.code, launch_err.message);
      return;
    }

    // The turn this request started: a retry with the same idempotency key
    // finds it here and follows it instead of starting a new one. The answer
    // (the 202 body) is remembered by `send_json`; a stream has no body, so
    // the turn itself is what is remembered.
    if (async_submit) {
      idem.remember_turn(turn->turn_id);
    } else {
      idem.save_turn(turn->turn_id);
    }

    if (async_submit) {
      // 202: the turn is under way and the caller may walk away. The handle
      // is how it finds out how it went (GET /api/turns/<id>), how far it got
      // (GET /api/turns/<id>/events) and how to stop it
      // (POST /api/turns/<id>/stop).
      nlohmann::json j = nlohmann::json::object();
      j["ok"] = true;
      j["turn_id"] = turn->turn_id;
      j["session_id"] = turn->session_id;
      j["workspace_id"] = turn->workspace_id;
      if (!turn->session.info.title.empty()) j["title"] = turn->session.info.title;
      j["state"] = "running";
      j["started_at"] = turn->started_at;
      j["status_url"] = "/api/turns/" + turn->turn_id;
      j["events_url"] = "/api/turns/" + turn->turn_id + "/events";
      send_json(res, j, 202);
      return;
    }

    res.set_header("Cache-Control", "no-cache");
    res.set_header("X-Accel-Buffering", "no");
    res.set_header("Access-Control-Allow-Origin", "*");
    // No resource releaser here on purpose: the response ending (tab closed,
    // laptop asleep, network dropped) must not cancel the work. Only
    // /api/chat/stop, an explicit interrupt, or shutting the server down does
    // that. Whoever comes back re-attaches below.
    if (!acquire_sse_connection()) {
      // The server is already streaming more turns than the HTTP pool can
      // carry. The turn was created above, but a turn nobody can watch still
      // costs model calls and replay memory, so it is stopped rather than
      // left running blind. (The idempotency key, when the caller sent one,
      // makes the retry the same request.)
      turn->cancel.store(true);
      res.set_header("Retry-After", "5");
      send_error(res, 503, "too_many_streams",
       "the server is already streaming " +
           std::to_string(max_sse_connections()) +
           " turn(s); close a window and retry");
      return;
    }
    if (!turn->add_subscriber()) {
      // Cannot happen for a turn created a few lines above, but do not write an
      // SSE response without a slot if the cap ever moves.
      release_sse_connection();
      send_error(res, 429, "too_many_subscribers",
       "too many windows are already following this turn (limit " +
           std::to_string(max_subscribers_per_turn()) + ")");
      return;
    }
    auto sub = std::make_shared<ChatTurn::Subscriber>();
    auto slot = std::make_shared<SubscriberSlot>(turn, true);
    res.set_chunked_content_provider(
        "text/event-stream; charset=utf-8",
        gzip_stream(req, res, [turn, sub, slot](std::size_t, httplib::DataSink& sink) {
return turn->pump(sink, sub);
        }));
}

void ApiServer::Impl::handle_chat_recovery(const httplib::Request& req, httplib::Response& res) {
    const bool refresh = req.has_param("refresh") && req.get_param_value("refresh") != "0";
    scan_recovery(refresh);
    std::vector<RecoveredTurn> found;
    {
      std::lock_guard<std::mutex> lock(mu);
      for (std::map<std::string, RecoveredTurn>::const_iterator it = recovered_turns.begin();
 it != recovered_turns.end(); ++it) {
        found.push_back(it->second);
      }
    }
    // The sessions whose last turn never got an answer - the one case the
    // trajectory cannot cover: the turn was cut before it wrote a single
    // line, so only the transcript knows about it.
    std::vector<WorkspaceEntry> entries = snapshot_entries();
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (entries[i].path.empty() || !path_is_dir(entries[i].path)) continue;
      Workspace ws;
      std::string err;
      if (!ws.open(entries[i], config->settings, &err)) continue;
      std::vector<SessionInfo> sessions = ws.list_sessions();
      // The newest sessions first, and only a few of them: this reads the
      // transcript of every session it looks at.
      std::sort(sessions.begin(), sessions.end(),
      [](const SessionInfo& a, const SessionInfo& b) {
        return a.updated_at > b.updated_at;
      });
      std::size_t taken = 0;
      for (std::size_t k = 0; k < sessions.size() && taken < 20; ++k) {
        ++taken;
        RecoveredTurn turn;
        if (!recover_session(ws, sessions[k].id, &turn, &err)) continue;
        if (!turn.turn_id.empty()) continue;   // the trajectory already has it
        found.push_back(turn);
      }
    }
    // Newest first.
    std::sort(found.begin(), found.end(),
    [](const RecoveredTurn& a, const RecoveredTurn& b) {
      return a.started_at > b.started_at;
    });
    nlohmann::json list = nlohmann::json::array();
    for (std::size_t i = 0; i < found.size(); ++i) {
      if (!found[i].abnormal()) continue;
      list.push_back(found[i].to_json());
    }
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["turns"] = list;
    j["count"] = static_cast<long long>(list.size());
    send_json(res, j);
}

void ApiServer::Impl::handle_chat_root(const httplib::Request& req, httplib::Response& res) {
    const std::string turn_id = req.matches[1].str();
    // The handle is a file name in the audit trail, so it is held to the same
    // rule: no separators, no dots, nothing that could walk out of a folder.
    if (!trajectory_id_is_safe(turn_id)) {
      send_error(res, 400, "bad_request", "that is not a turn id");
      return;
    }
    std::shared_ptr<ChatTurn> turn = find_turn_by_id(turn_id);
    if (turn) {
      send_json(res, turn->handle_json());
      return;
    }
    // Not in memory: the process that ran it is gone (a restart, a crash, a
    // power cut). The records it left behind still know what happened to it -
    // the handle is the audit id, and the audit trail outlives the process.
    RecoveredTurn recovered;
    if (find_recovered_turn(turn_id, &recovered)) {
      send_json(res, recovered.to_json());
      return;
    }
    send_error(res, 404, "unknown_turn",
     "no turn with this id is known; it was never submitted here, or it "
     "was dropped after it finished");
}

void ApiServer::Impl::handle_chat_root_2(const httplib::Request& req, httplib::Response& res) {
    const std::string turn_id = req.matches[1].str();
    if (!require_turn_id(turn_id, res)) return;
    std::shared_ptr<ChatTurn> turn = find_turn_by_id(turn_id);
    if (!turn) {
      send_error(res, 404, "unknown_turn", "no turn with this id is known");
      return;
    }
    // The stop is a request, not a promise: the agent checks the flag at the
    // next model or tool boundary, so a turn that is inside a long tool keeps
    // running until that tool returns. The state says so.
    const bool was_running = !turn->finished();
    turn->cancel.store(true);
    nlohmann::json j = turn->handle_json(false);
    j["ok"] = true;
    j["cancelled"] = was_running;
    if (was_running) j["state"] = "stopping";
    send_json(res, j);
}

void ApiServer::Impl::handle_chat_approval(const httplib::Request& req, httplib::Response& res) {
    const std::string turn_id = req.matches[1].str();
    const std::string approval_id = req.matches[2].str();
    if (!require_turn_id(turn_id, res)) return;
    std::shared_ptr<ChatTurn> turn = find_turn_by_id(turn_id);
    if (!turn) {
      send_error(res, 404, "unknown_turn", "no turn with this id is known");
      return;
    }
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    std::string decision = trim(json_string(body, "decision"));
    if (decision.empty()) decision = trim(json_string(body, "outcome"));
    ApprovalOutcome outcome = ApprovalOutcome::kDeny;
    if (decision == "allow_once" || decision == "allow" || decision == "approve" ||
        decision == "approve_once") {
      outcome = ApprovalOutcome::kAllowOnce;
    } else if (decision == "allow_always" || decision == "always") {
      outcome = ApprovalOutcome::kAllowAlways;
    } else if (decision == "deny" || decision == "reject") {
      outcome = ApprovalOutcome::kDeny;
    } else {
      send_error(res, 400, "bad_request",
                 "decision must be allow_once, allow_always or deny");
      return;
    }
    std::string rule_id;
    const int status = turn->resolve_approval(approval_id, outcome, &rule_id);
    if (status == 404) {
      send_error(res, 404, "unknown_approval",
                 "no approval with this id is waiting on this turn");
      return;
    }
    if (status == 409) {
      send_error(res, 409, "already_decided", "this approval was already decided");
      return;
    }
    if (outcome == ApprovalOutcome::kAllowAlways && !rule_id.empty() && config) {
      const std::string path = path_join(config->tea_home, "approvals_always.json");
      if (!remember_always_allowed_rule(path, rule_id)) {
        LOG_WARN("chat: could not remember the always-allow rule ", rule_id, " in ", path);
      }
    }
    nlohmann::json j = turn->handle_json(false);
    j["ok"] = true;
    j["approval_id"] = approval_id;
    j["decision"] = approval_outcome_name(outcome);
    send_json(res, j);
}

void ApiServer::Impl::handle_chat_root_3(const httplib::Request& req, httplib::Response& res) {
    const std::string turn_id = req.matches[1].str();
    if (!require_turn_id(turn_id, res)) return;
    std::shared_ptr<ChatTurn> turn = find_turn_by_id(turn_id);
    if (!turn) {
      send_error(res, 404, "unknown_turn", "no turn with this id is known");
      return;
    }
    // A finished turn can still be read: its frames are in the buffer, and the
    // caller that comes back later is the one who wants them.
    if (!acquire_sse_connection()) {
      res.set_header("Retry-After", "5");
      send_error(res, 503, "too_many_streams",
       "the server is already streaming " +
           std::to_string(max_sse_connections()) +
           " turn(s); close a window and retry");
      return;
    }
    if (!turn->add_subscriber(true)) {
      release_sse_connection();
      send_error(res, 429, "too_many_subscribers",
       "already " + std::to_string(max_subscribers_per_turn()) +
           " windows are following this turn; close one of them and reload");
      return;
    }
    auto sub = std::make_shared<ChatTurn::Subscriber>();
    auto slot = std::make_shared<SubscriberSlot>(turn, true);
    // `since` is the last seq the client saw: the frames after it are
    // replayed, then the stream follows live. A client that was disconnected
    // for a while asks for the last seq it has and picks up where it left.
    if (req.has_param("since")) {
      const std::string raw = trim(req.get_param_value("since"));
      if (!raw.empty() && raw.find_first_not_of("0123456789") == std::string::npos) {
        const long long since = std::strtoll(raw.c_str(), nullptr, 10);
        if (since > 0) sub->cursor = since + 1;
      }
    }
    LOG_INFO("chat: following the turn ", turn_id, " (from seq ", sub->cursor, ")");
    res.set_header("Cache-Control", "no-cache");
    res.set_header("X-Accel-Buffering", "no");
    res.set_header("Access-Control-Allow-Origin", "*");
    res.set_chunked_content_provider(
        "text/event-stream; charset=utf-8",
        gzip_stream(req, res, [turn, sub, slot](std::size_t, httplib::DataSink& sink) {
return turn->pump(sink, sub);
        }));
}

void ApiServer::Impl::handle_chat_turn(const httplib::Request& req, httplib::Response& res) {
    const std::string session_id = query_session_id(req);
    if (session_id.empty()) {
      send_error(res, 400, "bad_request", "'session_id' is required (as ?s= or ?session_id=)");
      return;
    }
    std::shared_ptr<ChatTurn> turn;
    std::vector<std::shared_ptr<ChatTurn>> graveyard;
    {
      std::lock_guard<std::mutex> lock(mu);
      // Reap turns whose worker already finished. With no client left to notice
      // them they would otherwise hold their replay log until the next /api/chat.
      prune_turns_locked(&graveyard);
      auto it = turns.find(session_id);
      if (it != turns.end()) turn = it->second;
    }
    graveyard.clear();  // ~ChatTurn joins the worker: never under `mu`
    nlohmann::json j = turn ? turn->status_json() : nlohmann::json::object();
    if (turn) {
      // The messages that are waiting for a turn of this session.
      std::shared_ptr<InsertQueue> queue = session_queue(session_id);
      j["pending"] = static_cast<long long>(queue ? queue->size() : 0);
    } else {
      j["running"] = false;
      j["session_id"] = session_id;
      // The process that ran the last turn may be gone. The records still
      // know what happened to it, and saying so is the difference between
      // "the answer is still coming" and "that turn never finished".
      nlohmann::json recovered;
      if (recover_session_state(session_id, &recovered)) j["recovered"] = recovered;
    }
    j["ok"] = true;
    send_json(res, j);
}

void ApiServer::Impl::handle_chat_attach(const httplib::Request& req, httplib::Response& res) {
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    const std::string session_id = request_session_id(req, body);
    if (session_id.empty()) {
      send_error(res, 400, "bad_request", "'session_id' is required (in the body, or as ?s=)");
      return;
    }
    std::shared_ptr<ChatTurn> turn;
    {
      std::lock_guard<std::mutex> lock(mu);
      auto it = turns.find(session_id);
      if (it != turns.end()) turn = it->second;
    }
    if (!turn) {
      send_error(res, 404, "no_active_turn", "this session has no turn to attach to");
      return;
    }
    if (turn->finished()) {
      // It ended while this request was in flight; the persisted session is the
      // final state, exactly like the 404 below.
      send_error(res, 404, "no_active_turn", "this session's turn has already finished");
      return;
    }
    // `since` is the last seq the client saw. A seq older than the buffer (or no
    // seq at all) replays from the oldest frame still held; when frames were
    // dropped, pump() sends a `resync` event first so the client reloads the
    // persisted session instead of showing a hole.
    long long since = 0;
    nlohmann::json::const_iterator since_it = body.find("since");
    if (since_it != body.end() && since_it->is_number_integer()) {
      since = since_it->get<long long>();
    }
    LOG_INFO("chat: re-attaching to the running turn of session ", session_id, " (replay from seq ",
   since + 1, ", ", turn->subscriber_count(), " subscriber(s))");
    follow_turn(req, res, turn, since, false);
}

void ApiServer::Impl::handle_chat_stop(const httplib::Request& req, httplib::Response& res) {
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    const std::string session_id = request_session_id(req, body);
    bool found = false;
    {
      std::lock_guard<std::mutex> lock(mu);
      auto it = turns.find(session_id);
      if (it != turns.end() && it->second) {
        it->second->cancel.store(true);
        found = true;
      }
    }
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["cancelled"] = found;
    send_json(res, j);
}

void ApiServer::Impl::handle_chat_queue(const httplib::Request& req, httplib::Response& res) {
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    const std::string session_id = request_session_id(req, body);
    const std::string message = json_string(body, "message");
    if (session_id.empty()) {
      send_error(res, 400, "bad_request", "'session_id' is required");
      return;
    }
    if (trim(message).empty()) {
      send_error(res, 400, "bad_request", "'message' is required");
      return;
    }
    // "insert": when the message takes effect.
    InsertMode insert_mode = InsertMode::kAfter;
    if (!parse_insert_mode_field(body, &insert_mode, res)) return;
    // Queued messages are text-only. An image must be decoded, size-checked and
    // written into the workspace before it can be referenced, which /api/chat
    // does for the request that starts a turn; silently dropping them here would
    // be worse than refusing.
    auto images_it = body.find("images");
    if (images_it != body.end() && images_it->is_array() && !images_it->empty()) {
      send_error(res, 400, "images_not_queued",
       "a queued message cannot carry images; wait for the running turn to finish");
      return;
    }

    QueuedPrompt prompt;
    prompt.id = make_id("q_");
    prompt.text = trim(message);
    prompt.created_at = now_iso8601();
    prompt.mode = insert_mode;
    // The model this message asks for. It waits for a turn of its own, and
    // that turn must run on the model the caller named - switching the model
    // while a turn was running was meant for the turn that follows it.
    prompt.provider = json_string(body, "provider");
    prompt.model = json_string(body, "model");
    // The thinking level this message asked for. It waits for a turn of its
    // own, and that turn thinks with the level that was chosen for the message.
    if (body.contains("reasoning_effort") && body["reasoning_effort"].is_string()) {
      prompt.reasoning_effort_given = true;
      prompt.reasoning_effort = trim(body["reasoning_effort"].get<std::string>());
      if (prompt.reasoning_effort.empty()) prompt.reasoning_effort = "auto";
    }

    // No pruning here: this endpoint must stay fast, and destroying a retired
    // turn joins its worker (which can be stuck in a long tool call). A finished
    // turn is reaped by the next /api/chat for that session.
    std::shared_ptr<ChatTurn> turn = find_turn(session_id);
    const bool running = turn && !turn->finished();
    bool queued = false;
    if (running) {
      queued = queue_message(session_id, prompt);
      if (!queued) {
        // The turn closed between the check and the push: fall through and
        // start a turn for the message instead of dropping it.
        LOG_INFO("chat: session ", session_id,
       " finished just as the message was queued; starting a turn for it");
        turn.reset();
      }
    }

    if (!queued) {
      // No turn is running for this session: the message starts a turn of its
      // own. That needs the workspace the session lives in - the one of the
      // last turn of this session.
      std::string workspace_id;
      {
        std::lock_guard<std::mutex> lock(mu);
        auto it = session_specs.find(session_id);
        if (it != session_specs.end() && it->second) workspace_id = it->second->workspace_id;
      }
      if (workspace_id.empty()) {
        send_error(res, 404, "not_found",
         "this session has no running turn and this server does not know it either; "
         "send the message with POST /api/chat");
        return;
      }
      // Into the queue first, so the hand-over picks it up (and keeps the
      // order when there are older messages waiting).
      {
        std::lock_guard<std::mutex> lock(mu);
        queue_for_locked(session_id)->push(prompt);
      }
      std::shared_ptr<ChatTurn> started = start_next_queued_turn(session_id, nullptr);
      if (!started) {
        // A turn is running for this session after all (it started while this
        // request was on its way): the message waits for it.
        started = find_turn(session_id);
        if (!started || started->finished()) {
send_error(res, 409, "no_active_turn",
           "this session has no running turn and the message could not start one; "
           "send it with POST /api/chat");
return;
        }
      }
      std::shared_ptr<InsertQueue> queue = session_queue(session_id);
      nlohmann::json j = nlohmann::json::object();
      j["ok"] = true;
      j["queued"] = {{"id", prompt.id},
           {"content", prompt.text},
           {"created_at", prompt.created_at},
           {"insert", insert_mode_name(insert_mode)}};
      j["pending"] = static_cast<int>(queue ? queue->size() : 0);
      j["session_id"] = started->session_id;
      j["workspace_id"] = started->workspace_id;
      j["turn_running"] = true;
      j["turn_id"] = started->turn_id;
      j["state"] = "running";
      j["status_url"] = "/api/turns/" + started->turn_id;
      j["events_url"] = "/api/turns/" + started->turn_id + "/events";
      LOG_INFO("chat: started turn ", started->turn_id, " for the queued message ", prompt.id,
     " of session ", session_id);
      send_json(res, j, 200);
      return;
    }

    std::shared_ptr<InsertQueue> queue = session_queue(session_id);
    const int pending = queue ? static_cast<int>(queue->size()) : 0;
    LOG_INFO("chat: queued message ", prompt.id, " (", insert_mode_name(insert_mode),
   ") for session ", session_id, " (", pending, " pending)");
    // The other windows of this session show the queue strip too.
    nlohmann::json queued_event = nlohmann::json::object();
    queued_event["type"] = "queue_queued";
    queued_event["id"] = prompt.id;
    queued_event["content"] = prompt.text;
    queued_event["insert"] = insert_mode_name(insert_mode);
    queued_event["created_at"] = prompt.created_at;
    queued_event["pending"] = pending;
    turn->emit_event(queued_event);

    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["queued"] = {{"id", prompt.id},
         {"content", prompt.text},
         {"created_at", prompt.created_at},
         {"insert", insert_mode_name(insert_mode)}};
    j["pending"] = pending;
    j["session_id"] = session_id;
    j["workspace_id"] = turn->workspace_id;
    j["turn_running"] = true;
    j["turn_id"] = turn->turn_id;
    j["state"] = "running";
    j["status_url"] = "/api/turns/" + turn->turn_id;
    j["events_url"] = "/api/turns/" + turn->turn_id + "/events";
    send_json(res, j);
}

void ApiServer::Impl::handle_chat_queue_2(const httplib::Request& req, httplib::Response& res) {
    const std::string session_id = query_session_id(req);
    if (session_id.empty()) {
      send_error(res, 400, "bad_request", "'session_id' is required (as ?s= or ?session_id=)");
      return;
    }
    std::shared_ptr<InsertQueue> queue = session_queue(session_id);
    std::vector<QueuedPrompt> items;
    if (queue) items = queue->snapshot();
    nlohmann::json arr = nlohmann::json::array();
    for (std::size_t i = 0; i < items.size(); ++i) {
      arr.push_back({{"id", items[i].id},
           {"content", items[i].text},
           {"created_at", items[i].created_at},
           {"insert", insert_mode_name(items[i].mode)}});
    }
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["pending"] = static_cast<int>(items.size());
    j["items"] = arr;
    send_json(res, j);
}


void ApiServer::Impl::handle_chat_root_4(const httplib::Request& req, httplib::Response& res) {
  std::vector<std::shared_ptr<ChatTurn>> graveyard;
  std::vector<std::shared_ptr<ChatTurn>> live;
  {
    std::lock_guard<std::mutex> lock(mu);
    prune_handles_locked(&graveyard);
    // Newest first: the caller that just submitted wants its own turn at
    // the top, not the one from an hour ago.
    for (auto it = turn_handles.rbegin(); it != turn_handles.rend(); ++it) {
      auto found = turns_by_id.find(*it);
      if (found == turns_by_id.end() || !found->second) continue;
      live.push_back(found->second);
    }
  }
  graveyard.clear();  // ~ChatTurn joins the worker: never under `mu`
  nlohmann::json list = nlohmann::json::array();
  for (std::size_t i = 0; i < live.size(); ++i) {
    // No file lookup here: the list is a summary, and reading the
    // trajectory of every turn would turn one request into a hundred reads.
    list.push_back(live[i]->handle_json(false));
  }
  // The turns that did not end normally, as the records describe them: the
  // process that ran them is gone, and a caller that asks about them has
  // to get an answer. The ones that ended normally are not repeated here -
  // this list is about what is going on and what was lost.
  scan_recovery(false);
  std::vector<RecoveredTurn> recovered;
  {
    std::lock_guard<std::mutex> lock(mu);
    for (std::map<std::string, RecoveredTurn>::const_iterator it = recovered_turns.begin();
         it != recovered_turns.end(); ++it) {
      if (!it->second.abnormal()) continue;
      recovered.push_back(it->second);
    }
  }
  // Newest first.
  std::sort(recovered.begin(), recovered.end(),
            [](const RecoveredTurn& a, const RecoveredTurn& b) {
              return a.started_at > b.started_at;
            });
  for (std::size_t i = 0; i < recovered.size(); ++i) {
    bool known = false;
    for (std::size_t k = 0; k < live.size(); ++k) {
      if (live[k]->turn_id != recovered[i].turn_id) continue;
      known = true;
      break;
    }
    if (known) continue;
    list.push_back(recovered[i].to_json());
  }
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["turns"] = list;
  send_json(res, j);
}

void ApiServer::Impl::handle_chat_turns(const httplib::Request& req, httplib::Response& res) {
  std::vector<std::shared_ptr<ChatTurn>> live;
  std::vector<std::shared_ptr<ChatTurn>> graveyard;
  {
    std::lock_guard<std::mutex> lock(mu);
    prune_turns_locked(&graveyard);
    for (auto it = turns.begin(); it != turns.end(); ++it) {
      if (it->second) live.push_back(it->second);
    }
  }
  graveyard.clear();  // ~ChatTurn joins the worker: never under `mu`
  nlohmann::json list = nlohmann::json::array();
  for (std::size_t i = 0; i < live.size(); ++i) {
    nlohmann::json t = live[i]->status_json();
    std::shared_ptr<InsertQueue> queue = session_queue(live[i]->session_id);
    t["pending"] = static_cast<long long>(queue ? queue->size() : 0);
    list.push_back(t);
  }
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["turns"] = list;
  send_json(res, j);
}

void ApiServer::Impl::handle_chat_cancel(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json body;
  if (!parse_json_body(req, &body, res)) return;
  const std::string session_id = request_session_id(req, body);
  const std::string id = json_string(body, "id");
  if (session_id.empty()) {
    send_error(res, 400, "bad_request", "'session_id' is required");
    return;
  }
  std::shared_ptr<InsertQueue> queue = session_queue(session_id);
  int cancelled = 0;
  int pending = 0;
  if (queue) {
    if (id.empty()) {
      cancelled = static_cast<int>(queue->drain().size());
    } else {
      cancelled = queue->remove(id) ? 1 : 0;
    }
    pending = static_cast<int>(queue->size());
  }
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["cancelled"] = cancelled;
  j["pending"] = pending;
  send_json(res, j);
}


bool ApiServer::Impl::chat_same_session_policy(httplib::Response& res,
                                            const std::string& message,
                                            const nlohmann::json& images_json,
                                            const std::string& requested_session,
                                            bool interrupt, InsertMode insert_mode,
                                            bool async_submit,
                                            const std::string& provider,
                                            const std::string& model,
                                            bool effort_given,
                                            const std::string& effort) {
  // ---- same-session policy: queue by default, replace only on request -----
  //
  // Two windows on one topic are a feature, so a second message must not
  // silently throw away what the other window (or the other machine) is
  // watching. Default: the message joins the **session's** queue. By default
  // it waits for the running turn to end and then starts a turn of its own;
  // with {"insert": "now"} the running turn adopts it before its next model
  // request. POST /api/chat/queue does the same, so this route answers with
  // the same shape and the UI shows the queue strip.
  //
  // Replacing the turn needs `{"interrupt": true}`, and even then the old
  // worker is waited for: it owns its own Session copy and writes it wholesale,
  // so starting the replacement before it finished used to wipe the new
  // question and answer off disk (reproducible with
  // .tea_agent_run/scripts/same_session_race.py). Waiting also means the
  // replacement loads the session the old turn actually left behind.
  if (!requested_session.empty()) {
    std::shared_ptr<ChatTurn> running = find_turn(requested_session);
    if (running && !running->finished()) {
      if (!interrupt) {
if (images_json.is_array() && !images_json.empty()) {
send_error(res, 409, "images_not_queued",
           "this session's turn is still running, and a queued message cannot carry "
           "images; wait for it to finish, or send {\"interrupt\": true} to replace it");
return true;
}
QueuedPrompt queued;
queued.id = make_id("q_");
queued.text = trim(message);
queued.created_at = now_iso8601();
queued.mode = insert_mode;
// The model this message asks for (see the other queueing site): the turn
// that starts for it later runs on it.
queued.provider = provider;
queued.model = model;
// The thinking level of the message (see QueuedPrompt): the turn that starts
// for it later thinks with the level that was chosen for the message.
queued.reasoning_effort_given = effort_given;
queued.reasoning_effort = effort;
if (!queue_message(requested_session, queued)) {
// The turn closed between the check and the push: fall through and
// start a fresh turn instead of dropping the message.
LOG_INFO("chat: session ", requested_session,
         " finished just as the message was queued; starting a new turn");
} else {
std::shared_ptr<InsertQueue> queue = session_queue(requested_session);
const int pending = queue ? static_cast<int>(queue->size()) : 0;
LOG_INFO("chat: queued message ", queued.id, " (", insert_mode_name(insert_mode),
         ") for the running turn of session ", requested_session, " (", pending,
         " pending)");
// The other windows of this session show the queue strip too.
nlohmann::json queued_event = nlohmann::json::object();
queued_event["type"] = "queue_queued";
queued_event["id"] = queued.id;
queued_event["content"] = queued.text;
queued_event["insert"] = insert_mode_name(insert_mode);
queued_event["created_at"] = queued.created_at;
queued_event["pending"] = pending;
running->emit_event(queued_event);
nlohmann::json j = nlohmann::json::object();
j["ok"] = true;
j["queued"] = {{"id", queued.id},
               {"content", queued.text},
               {"created_at", queued.created_at},
               {"insert", insert_mode_name(insert_mode)}};
j["pending"] = pending;
j["session_id"] = requested_session;
j["workspace_id"] = running->workspace_id;
// The client uses this to say "another window is answering; your
// message waits its turn" instead of pretending it started a turn.
j["turn_running"] = true;
// The handle of the turn that is already running: the queued
// message joins it, so that is the turn to watch.
j["turn_id"] = running->turn_id;
j["state"] = "running";
j["status_url"] = "/api/turns/" + running->turn_id;
j["events_url"] = "/api/turns/" + running->turn_id + "/events";
// 202 when the caller asked for a handle: the work is under way,
// whether it started now or joined a turn that was already running.
send_json(res, j, async_submit ? 202 : 200);
return true;
}
      } else {
running->cancel.store(true);
LOG_INFO("chat: interrupt requested for the running turn of session ",
       requested_session, "; waiting up to ", kInterruptWaitMs, " ms for it to stop");
const int64_t deadline = now_ms() + kInterruptWaitMs;
while (!running->finished() && now_ms() < deadline) {
std::this_thread::sleep_for(std::chrono::milliseconds(25));
}
if (!running->finished()) {
send_error(res, 409, "turn_still_running",
           "the running turn did not stop within " +
               std::to_string(kInterruptWaitMs / 1000) +
               " s (it may be inside a long tool call); it was asked to cancel - "
               "retry once it has stopped");
return true;
}
// The worker is done, so dropping the entry joins immediately. Do it
// outside `mu`: the destructor joins, and joining under the lock would
// freeze every other request.
std::vector<std::shared_ptr<ChatTurn>> reaped;
{
std::lock_guard<std::mutex> lock(mu);
auto it = turns.find(requested_session);
if (it != turns.end() && it->second == running) {
  reaped.push_back(it->second);
  turns.erase(it);
}
}
reaped.clear();
      }
    }
  }

  return false;
}

bool ApiServer::Impl::chat_build_turn_spec(const httplib::Request& req,
                                          httplib::Response& res, const nlohmann::json& body,
                                          const std::string& message,
                                          const std::string& workspace_id,
                                          const std::string& requested_session, TurnSpec* spec) {
  // ---- what the turn is asked to do -------------------------------------
  spec->workspace_id = workspace_id;
  spec->session_id = requested_session;
  spec->message = message;
  spec->a2_chain = request_chain_with_self(req);
  spec->request_id = response_request_id(res);
  spec->provider = json_string(body, "provider");
  spec->model = json_string(body, "model");
  // The agent loop as a primitive: a caller that keeps its own policy may hand
  // in the persona it wants and the tools it is willing to let the model use.
  spec->system_prompt = trim(json_string(body, "system_prompt"));
  // The stage profile: the one the caller named, or the workspace's current
  // one. It is resolved when the turn starts.
  spec->role_id = trim(json_string(body, "role"));
  // The task this turn works on (the task queue lives in the task
  // server, so the caller says what the work is; this side only tells the
  // model "this turn works on that task").
  spec->task_id = trim(json_string(body, "task_id"));
  spec->task_context = trim(json_string(body, "task_context"));
  // The name of the topic this turn opens. A new session created for the turn
  // is titled with it instead of the first line of the message ("自检"), so a
  // caller forwarding a named task can find it again by its title.
  spec->session_title = trim(json_string(body, "title"));

  // The tools this turn may use. The caller may name them at the top level
  // or inside the policy block (the task queue puts them there). Naming an
  // empty list means "no tools at all" - that is different from saying
  // nothing about them.
  {
    auto tools_it = body.find("tools");
    if (tools_it != body.end() && tools_it->is_array()) {
      spec->tools_given = true;
      for (std::size_t i = 0; i < tools_it->size(); ++i) {
if ((*tools_it)[i].is_string()) spec->tools.push_back((*tools_it)[i].get<std::string>());
      }
    } else {
      nlohmann::json::const_iterator policy_it = body.find("policy");
      if (policy_it != body.end() && policy_it->is_object()) {
nlohmann::json::const_iterator pol_tools = policy_it->find("tools");
if (pol_tools != policy_it->end() && !pol_tools->is_null() &&
  !(pol_tools->is_array() && pol_tools->empty()) &&
  !(pol_tools->is_string() && trim(pol_tools->get<std::string>()).empty())) {
spec->tools_given = true;
std::vector<std::string> names;
if (pol_tools->is_array()) {
  for (std::size_t i = 0; i < pol_tools->size(); ++i) {
    if (pol_tools->at(i).is_string()) names.push_back(trim(pol_tools->at(i).get<std::string>()));
  }
} else if (pol_tools->is_string()) {
  // "a, b; c" - the queue accepts that spelling too.
  const std::string raw = trim(pol_tools->get<std::string>());
  std::string current;
  for (std::size_t i = 0; i <= raw.size(); ++i) {
    const char c = i < raw.size() ? raw[i] : ',';
    if (c == ',' || c == ';' || c == ' ') {
      if (!current.empty()) names.push_back(current);
      current.clear();
    } else {
      current += c;
    }
  }
}
for (std::size_t i = 0; i < names.size(); ++i) {
  if (!names[i].empty()) spec->tools.push_back(names[i]);
}
}
      }
    }
  }
  // The budget of the turn. The request may only tighten the machine's
  // ceilings - see TurnBudget::tightened_by.
  {
    std::string limits_err;
    if (!parse_turn_limits(body, &spec->budget, &limits_err)) {
      send_error(res, 400, "bad_request", limits_err);
      return false;
    }
  }
  // The model knobs for this turn (`reasoning_effort`, `temperature`, ...).
  // The same overrides /api/llm/chat takes: a caller that drives its own
  // policy can say "this turn thinks less" without touching the config.
  {
    static const char* const kKnobKeys[] = {
"reasoning_effort", "temperature", "top_p", "top_k",
"frequency_penalty", "presence_penalty", "seed", "max_tokens"};
    for (nlohmann::json::const_iterator k = body.begin(); k != body.end(); ++k) {
      const std::string key = k.key();
      bool known = false;
      for (std::size_t i = 0; i < sizeof(kKnobKeys) / sizeof(kKnobKeys[0]); ++i) {
if (key == kKnobKeys[i]) { known = true; break; }
      }
      if (known) spec->knob_overrides[key] = k.value();
    }
  }
  // Extra directories the file tools may touch in this turn. A caller that
  // drives its own policy says per task what it may work in; the grant lasts
  // this turn only.
  {
    auto allow_it = body.find("allow_paths");
    if (allow_it != body.end() && allow_it->is_array()) {
      for (std::size_t i = 0; i < allow_it->size(); ++i) {
if (!(*allow_it)[i].is_string()) continue;
std::string one = trim((*allow_it)[i].get<std::string>());
if (!one.empty()) spec->allow_paths.push_back(one);
      }
    }
  }
  // The approval rules of this turn: what needs a person before it runs.
  // Empty => nothing is gated - a policy is opt-in, as is the exec fence.
  {
    nlohmann::json::const_iterator policy_it = body.find("policy");
    if (policy_it != body.end() && policy_it->is_object()) {
      nlohmann::json::const_iterator ap_it = policy_it->find("approvals");
      if (ap_it != policy_it->end() && !ap_it->is_null()) {
        std::string approval_error;
        if (!parse_approval_policy(*ap_it, &spec->approval_policy, &approval_error)) {
          send_error(res, 400, "invalid_policy", approval_error);
          return false;
        }
        // A rule a person already said "always allow" to on this machine
        // does not ask again. An explicit deny stays a deny.
        if (!spec->approval_policy.rules.empty() && config) {
          const std::vector<std::string> always = load_always_allowed_rules(
              path_join(config->tea_home, "approvals_always.json"));
          for (std::size_t r = 0; r < spec->approval_policy.rules.size(); ++r) {
            ApprovalRule& rule = spec->approval_policy.rules[r];
            if (rule.action != ApprovalAction::kAsk) continue;
            for (std::size_t k = 0; k < always.size(); ++k) {
              if (always[k] == rule.id) {
                rule.action = ApprovalAction::kAllow;
                break;
              }
            }
          }
        }
      }
    }
  }
  // The exec fence of this turn: which commands it may run. Empty => the
  // open semantics (nothing is fenced) - a policy is opt-in.
  {
    nlohmann::json::const_iterator policy_it = body.find("policy");
    if (policy_it != body.end() && policy_it->is_object()) {
      nlohmann::json::const_iterator exec_it = policy_it->find("exec");
      if (exec_it != policy_it->end() && exec_it->is_object()) {
static const char* const kLists[2] = {"allow", "deny"};
std::vector<std::string>* targets[2] = {&spec->exec_policy.allow,
                                       &spec->exec_policy.deny};
for (int k = 0; k < 2; ++k) {
nlohmann::json::const_iterator list_it = exec_it->find(kLists[k]);
if (list_it == exec_it->end() || !list_it->is_array()) continue;
for (std::size_t i = 0; i < list_it->size(); ++i) {
  if (!(*list_it)[i].is_string()) continue;
  const std::string pattern = trim((*list_it)[i].get<std::string>());
  if (!pattern.empty()) targets[k]->push_back(pattern);
}
}
      }
    }
  }

  return true;
}

}  // namespace tea
