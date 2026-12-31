// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_routes_config.cpp -- the providers: the model list of one, the MCP servers and speech to
/// text.
#include "server_internal.h"

namespace tea {
void ApiServer::Impl::install_config_routes(httplib::Server& svr) {
  // ---- first-run configuration -------------------------------------------
  // A missing provider.yaml is not fatal any more: the server comes up in setup
  // mode, the UI uploads the file, and the config is reloaded in place.
  svr.Get("/api/config/status", [this](const httplib::Request& req , httplib::Response& res) {
    handle_config_status(req, res);
  });

  svr.Post("/api/config", [this](const httplib::Request& req, httplib::Response& res) {
            handle_config_config(req, res);
  });

  // Re-read provider.yaml from disk and apply it in place.
  //
  // The file may have been written by hand while the server was running: the
  // web terminal can write it, or it arrives over scp. A device that is
  // deployed headless cannot always be restarted, so the UI asks the server
  // to look at the file again ("重新检测").
  //
  // A broken file never takes a working configuration down with it: the file
  // is validated into a scratch config first, and only a file that parses
  // is applied.
  svr.Post("/api/config/reload", [this](const httplib::Request& req , httplib::Response& res) {
    handle_config_reload(req, res);
  });

  // ---- the primitives -----------------------------------------------------
  //
  // Everything above this line is a *product*: a chat that runs an agent loop, a
  // task queue with a fixed lifecycle, a UI. Everything below is a *primitive*:
  // one model call, one tool call, one record, one event. A policy - "check the
  // quota, then work the queue, then tell the user" - is a script that composes
  // them, not a mode the server has to grow.
  //
  //   POST /api/llm/chat    one model call: no agent loop, no tools executed
  //   PATCH /api/tasks/{id} write any field of a task record
  //   GET  /api/events      the lifecycle events, as they happen

  // One model call. The messages go in, the assistant message comes out; no
  // agent loop is run and no tool is executed - the caller decides what to do
  // with the answer, which is what makes it usable as a building block.
  svr.Post("/api/llm/chat", [this](const httplib::Request& req, httplib::Response& res) {
            handle_config_chat(req, res);
  });

  // ---- first-run quick setup: a key is the whole config -------------------
  // The upload gate normally asks for a complete provider.yaml, which is a lot
  // to type on a phone or a headless board. This route builds the file from an
  // API key alone - DeepSeek (default model deepseek-flash), MiniMax (default
  // model MiniMax-M3.1-Flash) or Xiaomi MiMo (default model mimo-v2.6-flash) -
  // and applies it with the same validation as an upload. The key is written to
  // provider.yaml and never echoed back: the response describes the result, not
  // the config.
  svr.Get("/api/config/quickstart", [this](const httplib::Request& req,
                                           httplib::Response& res) {
                                             handle_config_quickstart_list(req, res);
  });
  svr.Post("/api/config/quickstart", [this](const httplib::Request& req,
                                            httplib::Response& res) {
                                              handle_config_quickstart(req, res);
  });

  svr.Get("/api/providers", [this](const httplib::Request& req , httplib::Response& res) {
    handle_config_providers(req, res);
  });

  // How much of a provider's subscription is left. The endpoint is provider
  // specific (MiniMax M Plan: a 5-hour window and a weekly window), so the
  // server makes the call with the provider's own key - the browser never
  // sees it.
  svr.Get(R"(/api/providers/([^/]+)/usage)", [this](const httplib::Request& req, httplib::Response& res) {
            handle_config_root(req, res);
  });

  // ---- the model list of a provider --------------------------------------
  //
  // The "更新模型" button in the settings page: ask the provider what it
  // offers right now, show the list together with the configuration tea_a2
  // would write for every model, and - once the user confirmed it - put the
  // result into provider.yaml.
  //
  // The query is made by the server with the provider's own key: the browser
  // never sees it, and the answer never has to travel through the client to
  // be written back.
  svr.Get(R"(/api/providers/([^/]+)/models)", [this](const httplib::Request& req, httplib::Response& res) {
            handle_config_root_2(req, res);
  });

  // Write the confirmed model list into provider.yaml. Only the `models:`
  // block of this one provider is rewritten - the other providers, the
  // comments and the settings block stay exactly as they were.
  svr.Post(R"(/api/providers/([^/]+)/models)", [this](const httplib::Request& req, httplib::Response& res) {
            handle_config_root_3(req, res);
  });

  // Edit the model configuration of a provider - the settings page's
  // 「模型配置」.
  //
  // Unlike the POST above (which REPLACES the list with what the provider
  // offers), this one edits in place: a model that is not mentioned stays
  // where it was, a field that is not mentioned keeps its value, and
  // `null` clears a value that was set. That is what a form needs: the
  // browser sends what the user typed, not the whole file.
  //
  //   PUT /api/providers/{name}/models
  //   { "models": [ { "id": "deepseek-chat",
  //                   "max_context_tokens": 128000,
  //                   "reasoning_effort": "high",
  //                   "temperature": null,          // <- clear it
  //                   "default": true },            // <- the default model
  //                 { "id": "old-model", "remove": true } ] }
  //
  // The first model of a provider is its default one, so `default: true`
  // moves that model to the front.
  svr.Put(R"(/api/providers/([^/]+)/models)", [this](const httplib::Request& req, httplib::Response& res) {
            handle_config_root_4(req, res);
  });

  svr.Get("/api/tools", [this](const httplib::Request& req , httplib::Response& res) {
    handle_config_tools(req, res);
  });

  // ---- MCP ----------------------------------------------------------------
  //
  // The `mcp:` section of provider.yaml lists the MCP servers the agent may
  // talk to. These routes show what they offer and let a human check one by
  // hand - the same information the model gets, without a model in the loop.
  //
  //   GET  /api/mcp/servers           - the state of every server and its tools
  //   POST /api/mcp/refresh           - stop and start every server again
  //   POST /api/mcp/servers/{n}/call  - call one tool of one server
  svr.Get("/api/mcp/servers", [this](const httplib::Request& req , httplib::Response& res) {
    handle_config_servers(req, res);
  });

  svr.Post("/api/mcp/refresh", [this](const httplib::Request& req , httplib::Response& res) {
    handle_config_refresh(req, res);
  });

  svr.Post(R"(/api/mcp/servers/([^/]+)/call)", [this](const httplib::Request& req,
                                                      httplib::Response& res) {
                                                        handle_config_root_5(req, res);
  });

  // ---- speech to text ----------------------------------------------------
  // The browser records a clip and posts it here; the server forwards it to
  // the transcription service named in the `asr:` section of provider.yaml.
  //
  // Two endpoints, both deliberately small:
  //   GET  /api/asr/status     - is a service configured, and what is wrong
  //                               with it if not (the UI shows the mic button
  //                               only when this says "configured").
  //   POST /api/asr/transcribe - the audio in, the transcript out.
  //
  // The body of the POST is the raw WAV file (Content-Type: audio/wav). The
  // browser encodes 16 kHz mono PCM itself, which is exactly what SenseVoice
  // wants, so nothing has to be converted on the way in.
  svr.Get("/api/asr/status", [this](const httplib::Request& req , httplib::Response& res) {
    handle_config_status_2(req, res);
  });

  svr.Post("/api/asr/transcribe", [this](const httplib::Request& req, httplib::Response& res) {
            handle_config_transcribe(req, res);
  });

  // ---- live voice input (FunASR 2pass websocket) -------------------------
  // The browser streams 16 kHz mono s16le PCM while the user speaks:
  //   start   opens one websocket to the configured FunASR 2pass server
  //   chunk   forwards one piece of PCM (the binary frame)
  //   finish  says the audio ended; the corrected sentence follows
  //   events  polls the partial and final text ("since" = last seq seen)
  //   cancel  aborts early
  // The transcript stays a draft in the input box: the user sends it or
  // queues it. Nothing here submits a turn.
  svr.Post("/api/asr/stream/start", [this](const httplib::Request& req, httplib::Response& res) {
            handle_asr_stream_start(req, res);
  });

  svr.Post("/api/asr/stream/chunk", [this](const httplib::Request& req, httplib::Response& res) {
            handle_asr_stream_chunk(req, res);
  });

  svr.Post("/api/asr/stream/finish", [this](const httplib::Request& req, httplib::Response& res) {
            handle_asr_stream_finish(req, res);
  });

  svr.Get("/api/asr/stream/events", [this](const httplib::Request& req, httplib::Response& res) {
            handle_asr_stream_events(req, res);
  });

  svr.Post("/api/asr/stream/cancel", [this](const httplib::Request& req, httplib::Response& res) {
            handle_asr_stream_cancel(req, res);
  });

  // ---- text to speech ----------------------------------------------------
  // The UI speaks the assistant's final message through a sherpa-onnx voice
  // served as a websocket (`sched/tts_server.py`, the `tts:` section of
  // provider.yaml). Status says whether that server answers right now; the
  // synthesize route turns text into a WAV the browser can play.
  svr.Get("/api/tts/status", [this](const httplib::Request& req, httplib::Response& res) {
            handle_tts_status(req, res);
  });

  svr.Post("/api/tts/synthesize", [this](const httplib::Request& req, httplib::Response& res) {
            handle_tts_synthesize(req, res);
  });

}

void ApiServer::Impl::handle_config_config(const httplib::Request& req, httplib::Response& res) {
    // Body is the YAML text itself, or {"yaml": "..."} for JSON-only clients.
    // Decide by content rather than Content-Type: a browser File upload and a
    // curl --data-binary send the raw text, while the bundled UI wraps it.
    std::string yaml_text = req.body;
    if (!trim(req.body).empty() && trim(req.body)[0] == '{') {
      nlohmann::json body = nlohmann::json::parse(req.body, nullptr, false);
      if (body.is_object()) {
        const std::string wrapped = json_string(body, "yaml");
        if (!wrapped.empty()) yaml_text = wrapped;
        else {
const std::string alt = json_string(body, "content");
if (!alt.empty()) yaml_text = alt;
        }
      }
      // No wrapper key: the body is a YAML flow mapping, keep it verbatim.
    }
    if (!apply_config_yaml(yaml_text, "uploaded via the web UI", res)) return;
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["path"] = config->path;
    j["providers"] = config->provider_order;
    j["active"] = { {"provider", config->active_provider}, {"model", config->active_model} };
    // A fresh install has no workspace yet, and the conversation needs one:
    // the home directory becomes the default (an existing one is untouched).
    const nlohmann::json ws = ensure_default_workspace();
    if (!ws.empty()) j["workspace"] = ws;
    send_json(res, j);
}

void ApiServer::Impl::handle_config_chat(const httplib::Request& req, httplib::Response& res) {
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    // The idempotency key: a model call costs money, so a retry must not
    // make a second one. The streaming variant cannot have one: a stream
    // cannot be replayed, so there is nothing to remember.
    std::unique_ptr<IdempotencyContext> idem;
    if (!body.value("stream", false)) {
      nlohmann::json fingerprint_body = body;
      fingerprint_body.erase("idempotency_key");
      idem.reset(new IdempotencyContext(
idempotency.get(),
idempotency_key_of(req.get_header_value("Idempotency-Key"),
                   json_string(body, "idempotency_key")),
idempotency_fingerprint(req.path, dump_json(fingerprint_body)), res));
      if (idem->done()) return;      // the answer was replayed, or it conflicts
    }
    if (!config->loaded) {
      send_error(res, 409, "config_missing",
       "no provider.yaml is configured yet; upload it in the web UI");
      return;
    }
    const ProviderInfo* provider = body_provider_or_error(body, res);
    if (!provider) return;
    // An unknown model name falls back to the provider's primary model, the same
    // way the agent does it, so a stale id is not a hard error.
    std::string model_name = trim(json_string(body, "model"));
    if (model_name.empty()) model_name = provider->primary_model();
    const ModelInfo* model_info = provider->find_model(model_name);
    if (!model_info && !provider->models.empty()) {
      model_name = provider->primary_model();
      model_info = provider->find_model(model_name);
    }

    // ---- messages --------------------------------------------------------
    std::vector<Message> messages;
    auto it = body.find("messages");
    if (it != body.end() && it->is_array()) {
      for (std::size_t i = 0; i < it->size(); ++i) {
        const nlohmann::json& m = (*it)[i];
        if (!m.is_object()) continue;
        Message msg;
        msg.role = json_string(m, "role");
        msg.content = json_string(m, "content");
        if (msg.role.empty()) continue;
        messages.push_back(msg);
      }
    }
    const std::string system = trim(json_string(body, "system"));
    if (!system.empty()) {
      Message sys = Message::make("system", system);
      messages.insert(messages.begin(), sys);
    }
    const std::string prompt = trim(json_string(body, "prompt"));
    if (!prompt.empty()) {
      messages.push_back(Message::make("user", prompt));
    }
    if (messages.empty()) {
      send_error(res, 400, "bad_request", "'messages' or 'prompt' is required");
      return;
    }

    // ---- request ---------------------------------------------------------
    ChatRequest request;
    request.provider = provider->name;
    request.model = model_name;
    request.api_url = provider->api_url;
    request.api_key = provider->api_key;
    request.headers = provider->headers;
    // The provider's own request fields (MiniMax's `thinking`,
    // `reasoning_split`, ...), merged with the model's.
    request.extra_body = merged_extra_body(*provider, model_info);
    for (std::size_t i = 0; i < request.headers.size(); ++i) {
      request.headers[i].second =
replace_all(request.headers[i].second, "${session_id}", "");
    }
    request.stream = body.value("stream", false);
    // The caller asked for the numbers: without usage there is no way to bill or
    // to budget what just happened.
    request.include_usage = body.value("include_usage", true);
    // The knobs of this call: what the caller asked for, then the machine
    // settings, then the model's own configuration - the same order the agent
    // loop uses, so both routes make the same decision about what goes on the
    // wire. A knob nobody set stays out of the request.
    apply_default_knobs(&request, config->settings, model_info);
    std::string knob_err;
    if (!apply_knob_overrides(&request, body, &knob_err)) {
      // A mistyped knob is reported, not ignored: "I set temperature and it
      // did nothing" is the worst possible answer.
      send_error(res, 400, "bad_request", knob_err);
      return;
    }
    // Tool schemas are passed through untouched: the caller owns the protocol,
    // the server only carries it. Nothing is executed here.
    auto tools_it = body.find("tools");
    if (tools_it != body.end() && tools_it->is_array()) request.tools = *tools_it;

    // ---- the web tools ----------------------------------------------------
    //
    // With "web_tools": true the model may search the web: the provider's own
    // search endpoint (DeepSeek's /v1/tools/search and its relatives) is called
    // by the server, the result goes back to the model, and it answers.
    //
    // Only the web tools are executed here. Every other tool call comes back to
    // the caller as usual - a caller that asked for a model call did not ask
    // for an agent.
    const bool want_web_tools = body.value("web_tools", false);
    if (want_web_tools) {
      const nlohmann::json schemas = tools->web_tool_schemas(provider, config);
      if (schemas.empty()) {
        send_error(res, 400, "no_web_tools",
         "no provider can serve the web tools - set supports_search / supports_fetch "
         "in provider.yaml, or configure the 'search:' section");
        return;
      }
      for (std::size_t i = 0; i < schemas.size(); ++i) request.tools.push_back(schemas[i]);
    }

    for (std::size_t i = 0; i < messages.size(); ++i) {
      request.messages.push_back(messages[i].to_wire(false));
    }
    request.connect_timeout_ms = config->settings.http_connect_timeout_ms;
    request.read_timeout_ms = config->settings.http_read_timeout_ms;

    // The web tools the model asked for: the server runs them and asks again.
    // The trail is what the caller gets to see afterwards.
    nlohmann::json web_trail = nlohmann::json::array();
    int web_calls = 0;
    const bool echo_reasoning = resolve_reasoning_echo(*config, *provider);
    // How many times the model may ask for a web tool. The agent has no round
    // limit at all; here every round is a bill, so it gets one.
    const int kMaxWebRounds = 4;

    // ---- the call --------------------------------------------------------
    if (!request.stream) {
      ChatResult result = llm_chat(request, DeltaCallback(), nullptr);
      int rounds = 0;
      while (rounds < kMaxWebRounds &&
   run_web_tools(&request, &result, provider, model_info, echo_reasoning, &web_calls,
                 &web_trail, want_web_tools)) {
        ++rounds;
        result = llm_chat(request, DeltaCallback(), nullptr);
      }
      if (!result.ok) {
        std::string message = result.error.empty() ? "the model call failed" : result.error;
        if (!result.detail.empty()) message += ": " + result.detail;
        send_error(res, 502, "upstream_error", message);
        return;
      }
      nlohmann::json j = nlohmann::json::object();
      j["ok"] = true;
      j["provider"] = request.provider;
      j["model"] = request.model;
      j["content"] = result.content;
      j["reasoning"] = result.reasoning;
      j["finish_reason"] = result.finish_reason;
      j["elapsed_ms"] = result.elapsed_ms;
      j["usage"] = result.usage.to_json();
      // What the provider was actually told: a caller that asked for "no
      // thinking" can see that the field went out (and that it did not).
      j["knobs"] = knobs_to_json(request);
      if (!web_trail.empty()) j["web_tool_calls"] = web_trail;
      nlohmann::json calls = tool_calls_json(result);
      j["tool_calls"] = calls;
      send_json(res, j);
      return;
    }

    // Streaming: the deltas as they come, then one done event with the whole
    // answer (content, tool calls, usage) - the same shape the chat route uses.
    res.set_header("Cache-Control", "no-cache");
    res.set_header("X-Accel-Buffering", "no");
    res.set_chunked_content_provider(
        "text/event-stream; charset=utf-8",
        gzip_stream(req, res,
          [this, request, provider, model_info, echo_reasoning, kMaxWebRounds,
           want_web_tools](std::size_t, httplib::DataSink& sink) mutable {
ChatResult result;
DeltaCallback on_delta = [&sink, &result](DeltaKind kind, const std::string& text) {
  nlohmann::json e = nlohmann::json::object();
  e["type"] = (kind == DeltaKind::Reasoning) ? "reasoning_delta" : "content_delta";
  e["text"] = text;
  const std::string frame = "data: " + dump_json(e) + "\n\n";
  if (!sink.write(frame.data(), frame.size())) return;
};
// The route handler has returned by the time this runs, so the
// trail and the budget live here, not out there.
nlohmann::json web_trail = nlohmann::json::array();
int web_calls = 0;
result = llm_chat(request, on_delta, nullptr);
int rounds = 0;
while (rounds < kMaxWebRounds &&
       run_web_tools(&request, &result, provider, model_info, echo_reasoning,
                     &web_calls, &web_trail, want_web_tools)) {
  ++rounds;
  result = llm_chat(request, on_delta, nullptr);
}
nlohmann::json done = nlohmann::json::object();
done["type"] = "done";
done["ok"] = result.ok;
done["provider"] = request.provider;
done["model"] = request.model;
done["content"] = result.content;
done["reasoning"] = result.reasoning;
done["finish_reason"] = result.finish_reason;
done["elapsed_ms"] = result.elapsed_ms;
done["usage"] = result.usage.to_json();
done["knobs"] = knobs_to_json(request);
if (!web_trail.empty()) done["web_tool_calls"] = web_trail;
nlohmann::json calls = tool_calls_json(result);
done["tool_calls"] = calls;
if (!result.ok) {
  done["error"] = result.error;
  done["detail"] = result.detail;
}
const std::string frame = "data: " + dump_json(done) + "\n\n";
sink.write(frame.data(), frame.size());
// A chunked body is only terminated by done(). Without it httplib
// calls the provider again - and again - so the model would be asked
// the same question over and over (and billed for it) until the
// client hung up. Returning false instead would abort the transfer
// without the terminating "0\r\n\r\n" chunk, which browsers report
// as "Error in input stream".
sink.done();
return true;
        }));
}

void ApiServer::Impl::handle_config_root(const httplib::Request& req, httplib::Response& res) {
    const std::string name = req.matches[1];
    const ProviderInfo* p = route_provider_or_404(name, res);
    if (!p) return;
    if (!p->supports_usage) {
      send_error(res, 400, "usage_not_supported",
       "provider '" + name +
           "' does not declare supports_usage (set it in provider.yaml to query a quota)");
      return;
    }
    UsageQuota quota;
    query_usage(*p, &quota);
    if (!quota.ok) {
      send_error(res, 502, "usage_failed", quota.error);
      return;
    }
    send_json(res, quota.to_json());
}

void ApiServer::Impl::handle_config_root_2(const httplib::Request& req, httplib::Response& res) {
    const std::string name = req.matches[1];
    const ProviderInfo* p = route_provider_or_404(name, res);
    if (!p) return;
    ModelDiscovery discovery;
    if (!discover_provider_models(*p, &discovery)) {
      send_error(res, 502, "models_failed", discovery.error);
      return;
    }
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["provider"] = p->name;
    j["url"] = discovery.url;
    nlohmann::json models = nlohmann::json::array();
    for (std::size_t i = 0; i < discovery.models.size(); ++i) {
      models.push_back(model_to_json(discovery.models[i]));
    }
    j["models"] = models;
    nlohmann::json current = nlohmann::json::array();
    for (std::size_t i = 0; i < discovery.current.size(); ++i) {
      current.push_back(model_to_json(discovery.current[i]));
    }
    j["current"] = current;
    j["added"] = discovery.added;
    j["removed"] = discovery.removed;
    j["warnings"] = discovery.warnings;
    send_json(res, j);
}

void ApiServer::Impl::handle_config_root_3(const httplib::Request& req, httplib::Response& res) {
    const std::string name = req.matches[1];
    const ProviderInfo* p = route_provider_or_404(name, res);
    if (!p) return;
    // The config is reloaded below, which frees the provider table: keep the
    // name, not the pointer.
    const std::string provider_name = p->name;

    nlohmann::json body;
    nlohmann::json::const_iterator it;
    if (!route_models_body(req, res, &body, &it)) return;

    std::vector<ModelInfo> models;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < it->size(); ++i) {
      const nlohmann::json& e = (*it)[i];
      const std::string at = "model #" + std::to_string(i + 1);
      if (!e.is_object()) {
        send_error(res, 400, "bad_request", at + " is not an object");
        return;
      }
      ModelInfo m;
      m.name = trim(json_string(e, "id"));
      if (m.name.empty()) {
        send_error(res, 400, "bad_request", at + " has no id");
        return;
      }
      if (m.name.size() > 200) {
        send_error(res, 400, "bad_request", at + " has an implausibly long name");
        return;
      }
      if (!seen.insert(m.name).second) {
        send_error(res, 400, "bad_request", "model '" + m.name + "' is listed twice");
        return;
      }
      // What the file already says about this model is kept: the sampling
      // parameters and the reasoning effort are the user's own tuning, not
      // something a provider can answer. A field the request does not carry is
      // left alone as well - the settings page sends all of them, but a
      // partial request must not silently reset the flags.
      const ModelInfo* existing = p->find_model(m.name);
      if (existing) m = *existing;
      m.name = trim(json_string(e, "id"));
      std::string field_err;
      if (!apply_model_json(e, &m, &field_err)) {
        send_error(res, 400, "bad_request", field_err);
        return;
      }
      models.push_back(m);
    }
    if (models.empty()) {
      send_error(res, 400, "bad_request",
       "the model list is empty; a provider needs at least one model");
      return;
    }

    std::string yaml_text;
    if (!read_config_yaml(&yaml_text, res)) return;
    std::string patched, patch_err;
    if (!patch_provider_models(yaml_text, provider_name, models, &patched, &patch_err)) {
      send_error(res, 400, "patch_failed", patch_err);
      return;
    }
    // The normal path: validate the result against a scratch file, replace
    // provider.yaml and reload the config in place.
    if (!apply_config_yaml(patched, "model list update for provider '" + provider_name + "'",
                 res)) {
      return;
    }
    const ProviderInfo* updated = config->provider(provider_name);
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["path"] = config->path;
    j["provider"] = provider_name;
    j["models"] = updated ? updated->models : std::vector<std::string>();
    j["active"] = {{"provider", config->active_provider}, {"model", config->active_model}};
    send_json(res, j);
}

void ApiServer::Impl::handle_config_root_4(const httplib::Request& req, httplib::Response& res) {
    const std::string name = req.matches[1];
    const ProviderInfo* p = route_provider_or_404(name, res);
    if (!p) return;
    // The config is reloaded below, which frees the provider table: keep the
    // name and a copy of the model list, not the pointer.
    const std::string provider_name = p->name;
    std::vector<ModelInfo> models;
    std::vector<std::string> order = p->models;
    for (std::size_t i = 0; i < order.size(); ++i) {
      const ModelInfo* info = p->find_model(order[i]);
      ModelInfo m;
      if (info) m = *info;
      m.name = order[i];
      models.push_back(m);
    }

    nlohmann::json body;
    nlohmann::json::const_iterator it;
    if (!route_models_body(req, res, &body, &it)) return;

    // A model that is added by the request goes to the end of the list; the
    // ones that are already there keep their place.
    std::string default_model;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < it->size(); ++i) {
      const nlohmann::json& e = (*it)[i];
      const std::string at = "model #" + std::to_string(i + 1);
      if (!e.is_object()) {
        send_error(res, 400, "bad_request", at + " is not an object");
        return;
      }
      const std::string mname = trim(json_string(e, "id"));
      if (mname.empty()) {
        send_error(res, 400, "bad_request", at + " has no id");
        return;
      }
      if (mname.size() > 200) {
        send_error(res, 400, "bad_request", at + " has an implausibly long name");
        return;
      }
      if (!seen.insert(mname).second) {
        send_error(res, 400, "bad_request", "model '" + mname + "' is listed twice");
        return;
      }
      // Find the model in the list we are editing.
      std::size_t idx = models.size();
      for (std::size_t k = 0; k < models.size(); ++k) {
        if (models[k].name == mname) { idx = k; break; }
      }
      if (idx == models.size()) {
        ModelInfo fresh;
        fresh.name = mname;
        models.push_back(fresh);
        idx = models.size() - 1;
      }
      if (json_bool(e, "remove", false)) {
        models.erase(models.begin() + static_cast<long>(idx));
        continue;
      }
      std::string field_err;
      if (!apply_model_json(e, &models[idx], &field_err)) {
        send_error(res, 400, "bad_request", field_err);
        return;
      }
      if (json_bool(e, "default", false)) default_model = mname;
    }
    if (models.empty()) {
      send_error(res, 400, "bad_request",
       "a provider needs at least one model");
      return;
    }

    // The default model is the FIRST one in the list.
    if (!default_model.empty()) {
      std::size_t at = models.size();
      for (std::size_t k = 0; k < models.size(); ++k) {
        if (models[k].name == default_model) { at = k; break; }
      }
      if (at < models.size() && at != 0) {
        const ModelInfo picked = models[at];
        models.erase(models.begin() + static_cast<long>(at));
        models.insert(models.begin(), picked);
      }
    }

    std::string yaml_text;
    if (!read_config_yaml(&yaml_text, res)) return;
    std::string patched, patch_err;
    if (!patch_provider_models(yaml_text, provider_name, models, &patched, &patch_err)) {
      send_error(res, 400, "patch_failed", patch_err);
      return;
    }
    if (!apply_config_yaml(patched, "model configuration update for provider '" + provider_name + "'",
                 res)) {
      return;
    }
    const ProviderInfo* updated = config->provider(provider_name);
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["path"] = config->path;
    j["provider"] = provider_name;
    j["models"] = updated ? updated->models : std::vector<std::string>();
    nlohmann::json mi = nlohmann::json::object();
    if (updated) {
      for (std::size_t k = 0; k < updated->models.size(); ++k) {
        const ModelInfo* info = updated->find_model(updated->models[k]);
        if (info) mi[updated->models[k]] = model_info_to_json(*info);
      }
    }
    j["model_info"] = mi;
    j["active"] = {{"provider", config->active_provider}, {"model", config->active_model}};
    send_json(res, j);
}

void ApiServer::Impl::handle_config_transcribe(const httplib::Request& req, httplib::Response& res) {
    if (!config->asr.usable()) {
      send_error(res, 400, "asr_not_configured",
       config->asr.error.empty()
           ? "no speech-to-text service is configured; add an 'asr:' section to provider.yaml"
           : config->asr.error);
      return;
    }
    if (req.body.empty()) {
      send_error(res, 400, "bad_request", "the request body is empty; post the recorded audio");
      return;
    }
    // A clip longer than this is a bug or an abuse, not a sentence. 16 kHz mono
    // PCM is 32 kB per second, so this is about 5 minutes.
    if (req.body.size() > 16u * 1024u * 1024u) {
      send_error(res, 413, "too_large", "the audio clip is too large (max 16 MB)");
      return;
    }
    if (!is_wav_file(req.body)) {
      send_error(res, 400, "bad_request",
       "the audio must be a WAV file (the browser encodes 16 kHz mono PCM)");
      return;
    }
    // The OpenAI-compatible endpoint is the default path when it is configured;
    // without one, a FunASR 2pass websocket server still transcribes the clip
    // (stream the PCM through it and take the corrected sentence).
    const AsrResult r = config->asr.url.empty()
                            ? asr_transcribe_funasr(config->asr, req.body,
                                                    config->asr.timeout_ms > 0
                                                        ? config->asr.timeout_ms
                                                        : 30000)
                            : asr_transcribe(config->asr, req.body);
    if (!r.ok) {
      // The service is unreachable or refused: that is a gateway problem, not
      // a bad request, so it is a 502. The message says what went wrong.
      send_error(res, 502, "asr_failed", r.error);
      return;
    }
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["text"] = r.text;
    j["elapsed_ms"] = r.elapsed_ms;
    send_json(res, j);
}


void ApiServer::Impl::handle_config_status(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json j = nlohmann::json::object();
  j["loaded"] = config->loaded;
  j["path"] = config->path;
  j["tea_home"] = config->tea_home;
  if (!config->loaded) {
    j["needs_setup"] = config->file_missing;
    j["error"] = config->error;
  }
  j["providers"] = config->provider_order;
  send_json(res, j);
}

void ApiServer::Impl::handle_config_reload(const httplib::Request& req, httplib::Response& res) {
  // Same rule as the upload: reloading in place would pull the provider out
  // from under a running turn.
  {
    std::lock_guard<std::mutex> lock(mu);
    for (auto it = turns.begin(); it != turns.end(); ++it) {
      if (it->second && !it->second->finished()) {
        send_error(res, 409, "turn_running",
                   "a chat turn is still running; stop it before reloading the config");
        return;
      }
    }
  }
  if (!path_exists(config->path)) {
    send_error(res, 404, "config_missing", "there is no provider.yaml at " + config->path);
    return;
  }
  AppConfig probe;
  if (!probe.load(config->path, config->tea_home)) {
    send_error(res, 400, "invalid_config", probe.error);
    return;
  }
  if (probe.providers.empty()) {
    send_error(res, 400, "invalid_config",
               "the file parsed, but declares no usable provider (needs a `providers:` "
               "mapping with at least one api_url)");
    return;
  }
  if (!config->load(config->path, config->tea_home)) {
    send_error(res, 500, "reload_failed", config->error);
    return;
  }
  // The file holds an API key and a hand-written one usually has the
  // process umask (world-readable). Same tightening as the upload path.
  restrict_file_permissions(config->path);
  // The `mcp:` section may have changed with the file.
  if (mcp) mcp->configure(config->mcp);
  LOG_INFO("config: reloaded from disk (", config->providers.size(), " provider(s), active=",
           config->active_provider, "/", config->active_model, ")");
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["path"] = config->path;
  j["providers"] = config->provider_order;
  j["active"] = { {"provider", config->active_provider}, {"model", config->active_model} };
  send_json(res, j);
}

void ApiServer::Impl::handle_config_quickstart_list(const httplib::Request& req,
                                                   httplib::Response& res) {
  (void)req;
  const std::vector<QuickstartProvider>& all = quickstart_providers();
  nlohmann::json list = nlohmann::json::array();
  for (std::size_t i = 0; i < all.size(); ++i) {
    nlohmann::json j = nlohmann::json::object();
    j["id"] = all[i].id;
    j["name"] = all[i].name;
    j["api_url"] = all[i].api_url;
    j["key_hint"] = all[i].key_hint;
    j["hint"] = all[i].hint;
    list.push_back(j);
  }
  nlohmann::json out = nlohmann::json::object();
  out["ok"] = true;
  out["providers"] = list;
  send_json(res, out);
}

void ApiServer::Impl::handle_config_quickstart(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json body;
  if (!parse_json_body(req, &body, res)) return;
  const std::string provider = to_lower(trim(json_string(body, "provider", "deepseek")));
  const QuickstartProvider* spec = find_quickstart_provider(provider);
  if (!spec) {
    send_error(res, 400, "unsupported_provider",
               "quick setup supports: " + quickstart_provider_ids() + " (got '" + provider + "')");
    return;
  }
  std::string api_key = trim(json_string(body, "api_key"));
  if (api_key.empty()) api_key = trim(json_string(body, "key"));
  if (api_key.empty()) {
    send_error(res, 400, "missing_key", "api_key is required");
    return;
  }
  if (api_key.size() > 4096) {
    send_error(res, 400, "bad_key", "api_key is implausibly long");
    return;
  }
  for (std::size_t i = 0; i < api_key.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(api_key[i]);
    if (c < 0x20 || c == 0x7f) {
      send_error(res, 400, "bad_key",
                 "api_key contains a control character (was it pasted with a newline?)");
      return;
    }
  }
  std::string api_url = trim(json_string(body, "api_url"));
  if (api_url.empty()) api_url = quickstart_api_url(*spec, api_key);

  // Check the key and read the model list in one request: the provider's
  // GET {api_url}/models. The key is never echoed back; a rejected key
  // (HTTP 401/403) writes nothing at all.
  ProviderInfo probe;
  probe.name = spec->id;
  probe.api_url = api_url;
  probe.api_key = api_key;
  ModelDiscovery discovery;
  if (!discover_provider_models(probe, &discovery)) {
    if (discovery.http_status == 401 || discovery.http_status == 403) {
      send_error(res, 400, "invalid_key",
                 "the provider rejected the API key: " + discovery.error);
    } else {
      send_error(res, 502, "models_failed", discovery.error);
    }
    return;
  }
  const std::vector<QuickstartModel> models =
      quickstart_models_from_discovery(*spec, discovery.models);
  if (models.empty()) {
    send_error(res, 502, "models_failed",
               "the model list endpoint answered, but no model was in it");
    return;
  }
  const std::string yaml_text = quickstart_config_yaml(
      "# Everything here can be edited: add providers, reorder the models list,\n"
      "# point api_url at another endpoint, and so on.\n",
      spec->id, api_url, api_key, quickstart_provider_lines(*spec, api_key), models);
  if (!apply_config_yaml(yaml_text, "generated by the first-run quick setup", res)) return;

  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["path"] = config->path;
  j["provider"] = config->active_provider;
  j["model"] = config->active_model;
  j["models"] = config->active_provider_info() ? config->active_provider_info()->models
                                              : std::vector<std::string>();
  // The same default workspace as the upload path: a key is enough to get
  // from "nothing works" to "a workspace to talk in".
  const nlohmann::json ws = ensure_default_workspace();
  if (!ws.empty()) j["workspace"] = ws;
  send_json(res, j);
}

void ApiServer::Impl::handle_config_providers(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json j = nlohmann::json::object();
  j["config_path"] = config->path;
  if (!config->extra_path.empty() && path_exists(config->extra_path)) {
    j["extra_config_path"] = config->extra_path;
  }
  nlohmann::json active = nlohmann::json::object();
  active["provider"] = config->active_provider;
  active["model"] = config->active_model;
  // The UI divides prompt_tokens by the window to show "上下文 12%", so the
  // window has to be reachable without the client guessing it.
  const ModelInfo* active_info = config->active_model_info();
  active["max_context_tokens"] = active_info ? active_info->max_context_tokens : 0;
  j["active"] = active;

  nlohmann::json list = nlohmann::json::array();
  for (std::size_t i = 0; i < config->provider_order.size(); ++i) {
    const ProviderInfo* p = config->provider(config->provider_order[i]);
    if (!p) continue;
    nlohmann::json pj = nlohmann::json::object();
    pj["name"] = p->name;
    pj["api_url"] = p->api_url;
    pj["default_model"] = p->default_model;
    pj["models"] = p->models;
    // `models` stays a plain array of names (existing clients read it that
    // way); per-model capabilities live in a parallel map keyed by model name.
    nlohmann::json model_info = nlohmann::json::object();
    for (std::size_t m = 0; m < p->models.size(); ++m) {
      const ModelInfo* info = p->find_model(p->models[m]);
      if (info) {
        model_info[p->models[m]] = model_info_to_json(*info);
      } else {
        // A model the provider lists but the config does not describe:
        // the defaults, so the settings page has something to show.
        ModelInfo empty;
        empty.name = p->models[m];
        model_info[p->models[m]] = model_info_to_json(empty);
      }
    }
    pj["model_info"] = model_info;
    pj["has_key"] = p->has_key();  // never expose the key itself
    pj["supports_search"] = p->supports_search;
    pj["supports_fetch"] = p->supports_fetch;
    // A provider with a quota endpoint: the UI shows a badge for it, so it
    // needs to know *before* asking.
    pj["supports_usage"] = p->supports_usage;
    if (!p->usage_type.empty()) pj["usage_type"] = p->usage_type;
    // The page a human opens when the key alone cannot answer the question.
    if (!p->usage_console_url.empty()) pj["usage_console_url"] = p->usage_console_url;
    if (!p->description.empty()) pj["description"] = p->description;
    list.push_back(pj);
  }
  j["providers"] = list;

  // The independent search provider (the `search:` section of provider.yaml).
  // It is what makes the web tools available on a chat provider that has no
  // web access of its own, so the UI needs to know about it.
  nlohmann::json search_provider = nlohmann::json::object();
  search_provider["configured"] = config->search.configured;
  search_provider["provider"] = config->search.provider;
  search_provider["supports_search"] = config->search.supports_search;
  search_provider["supports_fetch"] = config->search.supports_fetch;
  search_provider["always"] = config->search.always;
  if (!config->search.error.empty()) search_provider["error"] = config->search.error;
  j["search_provider"] = search_provider;

  // The reasoning levels the settings page offers. The client draws its
  // dropdown from this list, so the values live in one place.
  nlohmann::json efforts = nlohmann::json::array();
  for (int i = 0; i < kReasoningEffortCount; ++i) {
    efforts.push_back(kReasoningEfforts[i]);
  }
  j["reasoning_efforts"] = efforts;

  nlohmann::json settings = nlohmann::json::object();
  settings["max_tool_output"] = config->settings.max_tool_output;
  settings["command_timeout_ms"] = config->settings.command_timeout_ms;
  // The guard against a model going in circles (0 = off).
  settings["max_identical_outputs"] = config->settings.max_identical_outputs;
  settings["allow_outside_workspace"] = config->settings.allow_outside_workspace;
  // The budget of one turn (the settings page shows it, and the queue reads
  // it to know what a task may spend).
  {
    TurnBudget machine_budget;
    machine_budget.max_iterations = config->settings.max_iterations;
    machine_budget.max_wall_ms = config->settings.max_wall_ms;
    machine_budget.max_tool_calls = config->settings.max_tool_calls;
    machine_budget.max_total_tokens = config->settings.max_total_tokens;
    settings["budget"] = turn_budget_json(machine_budget);
  }
  j["settings"] = settings;
  // The speech-to-text service (the `asr:` section of provider.yaml). The
  // UI needs to know before the user presses the mic button: without a
  // service there is nothing to transcribe with.
  nlohmann::json asr_info = nlohmann::json::object();
  asr_info["configured"] = config->asr.usable();
  asr_info["model"] = config->asr.model;
  asr_info["url"] = config->asr.url;
  asr_info["funasr_ws"] = config->asr.funasr_ws;
  // `streaming` is probed: the FunASR 2pass websocket server may be down
  // while the config names it, and the UI only offers live captions when it
  // actually answers.
  std::string stream_err;
  const bool streaming = !config->asr.funasr_ws.empty() &&
                         asr_funasr_reachable(config->asr, &stream_err);
  asr_info["streaming"] = streaming;
  if (!streaming && !config->asr.funasr_ws.empty() && !stream_err.empty()) {
    asr_info["streaming_error"] = stream_err;
  }
  if (!config->asr.error.empty() && !config->asr.usable()) asr_info["error"] = config->asr.error;
  j["asr"] = asr_info;

  // The text-to-speech service (the `tts:` section of provider.yaml). The UI
  // offers the "speak replies" toggle only while the websocket server
  // actually answers (`available` is probed, cached for two seconds).
  nlohmann::json tts_info = nlohmann::json::object();
  tts_info["configured"] = config->tts.usable();
  tts_info["ws"] = config->tts.ws;
  std::string tts_probe_err;
  const bool tts_ready = config->tts.usable() && tts_ws_reachable(config->tts, &tts_probe_err);
  tts_info["available"] = tts_ready;
  if (!tts_ready && config->tts.usable() && !tts_probe_err.empty()) {
    tts_info["probe_error"] = tts_probe_err;
  }
  if (!config->tts.error.empty() && !config->tts.usable()) tts_info["error"] = config->tts.error;
  j["tts"] = tts_info;

  j["warnings"] = config->warnings;
  send_json(res, j);
}

void ApiServer::Impl::handle_config_tools(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json list = nlohmann::json::array();
  const std::vector<ToolDef>& defs = tools->defs();
  for (std::size_t i = 0; i < defs.size(); ++i) {
    nlohmann::json t = nlohmann::json::object();
    t["name"] = defs[i].name;
    t["description"] = defs[i].description;
    t["parameters"] = defs[i].parameters;
    list.push_back(t);
  }
  // The tools of the MCP servers are part of the agent's tool set, so they
  // belong here too: the settings page shows what the model can call.
  if (mcp) {
    const std::vector<McpTool> mcp_tools = mcp->tools();
    for (std::size_t i = 0; i < mcp_tools.size(); ++i) {
      nlohmann::json t = nlohmann::json::object();
      t["name"] = mcp_tools[i].full_name;
      t["description"] = mcp_tool_description(mcp_tools[i]);
      t["parameters"] = mcp_tools[i].schema;
      t["mcp_server"] = mcp_tools[i].server;
      list.push_back(t);
    }
  }
  nlohmann::json j = nlohmann::json::object();
  j["tools"] = list;
  send_json(res, j);
}

void ApiServer::Impl::handle_config_servers(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json j = nlohmann::json::object();
  // Where the configuration lives: the `mcp.yaml` next to provider.yaml.
  // The UI shows it, because a server that is not there is usually a file
  // that was never written (or was written in the wrong place).
  j["path"] = config->mcp_path;
  j["file_exists"] = config->mcp.file_exists;
  if (!mcp) {
    j["configured"] = false;
    j["enabled"] = false;
    j["servers"] = nlohmann::json::array();
    send_json(res, j);
    return;
  }
  nlohmann::json state = mcp->status_json();
  j["configured"] = state.value("configured", false);
  j["enabled"] = state.value("enabled", false);
  j["servers"] = state.value("servers", nlohmann::json::array());
  if (!config->mcp.error.empty()) j["error"] = config->mcp.error;
  send_json(res, j);
}

void ApiServer::Impl::handle_config_refresh(const httplib::Request& req, httplib::Response& res) {
  if (!mcp) {
    send_error(res, 400, "mcp_not_configured",
               "this build has no MCP registry; write an mcp.yaml next to provider.yaml");
    return;
  }
  // The file is the truth: read it again before restarting the servers,
  // so "edit mcp.yaml and press refresh" is enough.
  std::string mcp_error;
  if (!config->reload_mcp(config->mcp_path, &mcp_error)) {
    // A broken file does not take the running servers down.
    send_error(res, 400, "invalid_mcp_config", mcp_error);
    return;
  }
  mcp->configure(config->mcp);
  nlohmann::json j = mcp->refresh();
  j["ok"] = true;
  j["path"] = config->mcp_path;
  send_json(res, j);
}

void ApiServer::Impl::handle_config_root_5(const httplib::Request& req, httplib::Response& res) {
  if (!mcp) {
    send_error(res, 400, "mcp_not_configured", "no MCP registry in this build");
    return;
  }
  nlohmann::json body;
  if (!parse_json_body(req, &body, res)) return;
  const std::string tool = trim(json_string(body, "tool"));
  if (tool.empty()) {
    send_error(res, 400, "bad_request",
               "the request needs a 'tool:' (the full name, e.g. mcp__uiautomation__TakeScreenshot)");
    return;
  }
  nlohmann::json arguments = nlohmann::json::object();
  if (body.contains("arguments") && body["arguments"].is_object()) {
    arguments = body["arguments"];
  }
  McpCallResult result;
  std::string err;
  if (!mcp->call(tool, arguments, &result, &err)) {
    send_error(res, 502, "mcp_call_failed", err);
    return;
  }
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["tool"] = tool;
  j["is_error"] = result.is_error;
  j["text"] = result.text;
  j["images"] = static_cast<int>(result.images.size());
  j["result"] = result.raw;
  send_json(res, j);
}

void ApiServer::Impl::handle_config_status_2(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json j = nlohmann::json::object();
  j["configured"] = config->asr.usable();
  j["url"] = config->asr.url;
  j["funasr_ws"] = config->asr.funasr_ws;
  j["model"] = config->asr.model;
  std::string stream_err;
  const bool streaming = !config->asr.funasr_ws.empty() &&
                         asr_funasr_reachable(config->asr, &stream_err);
  j["streaming"] = streaming;
  if (!streaming && !config->asr.funasr_ws.empty() && !stream_err.empty()) {
    j["streaming_error"] = stream_err;
  }
  if (!config->asr.error.empty() && !config->asr.usable()) j["error"] = config->asr.error;
  send_json(res, j);
}

bool ApiServer::Impl::asr_funasr_reachable(const AsrConfig& asr, std::string* err) {
  if (asr.funasr_ws.empty()) {
    if (err) *err = "no FunASR websocket server is configured";
    return false;
  }
  std::lock_guard<std::mutex> lk(asr_probe_mu);
  const int64_t now = now_ms();
  std::string probe_err;
  bool ok = false;
  if (asr_probe_url == asr.funasr_ws && asr_probe_at_ms > 0 &&
      now - asr_probe_at_ms < 2000) {
    ok = asr_probe_ok;
    probe_err = asr_probe_err;
  } else {
    ok = asr_funasr_probe(asr.funasr_ws, 800, &probe_err);
    if (ok) probe_err.clear();
    asr_probe_url = asr.funasr_ws;
    asr_probe_at_ms = now;
    asr_probe_ok = ok;
    asr_probe_err = probe_err;
  }
  if (!ok && err) *err = probe_err;
  return ok;
}

void ApiServer::Impl::handle_asr_stream_start(const httplib::Request& req, httplib::Response& res) {
  if (config->asr.funasr_ws.empty()) {
    send_error(res, 400, "asr_not_configured",
               config->asr.error.empty()
                   ? "no FunASR 2pass websocket server is configured; add `funasr_ws:` to the "
                     "`asr:` section of provider.yaml"
                   : config->asr.error);
    return;
  }
  std::string wav_name = "mic";
  const nlohmann::json body = nlohmann::json::parse(req.body, nullptr, false);
  if (body.is_object()) {
    auto it = body.find("wav_name");
    if (it != body.end() && it->is_string()) {
      const std::string v = trim(it->get<std::string>());
      if (!v.empty()) wav_name = truncate_utf8(sanitize_utf8(v), 64);
    }
  }
  auto stream = std::make_shared<FunasrStream>(config->asr.funasr_ws, wav_name);
  std::string err;
  if (!stream->start(&err)) {
    send_error(res, 502, "asr_failed",
               "cannot reach the FunASR server at " + config->asr.funasr_ws + ": " + err);
    return;
  }
  std::string id;
  std::vector<std::shared_ptr<FunasrStream> > retired;
  {
    std::lock_guard<std::mutex> lk(asr_mu);
    for (auto it = asr_sessions.begin(); it != asr_sessions.end();) {
      // Finished, or nobody came back for it for a while. The shared_ptr is
      // released outside the lock: the destructor joins the reader thread.
      if (it->second->done() || it->second->idle_ms() > 120000) {
        retired.push_back(it->second);
        it = asr_sessions.erase(it);
      } else {
        ++it;
      }
    }
    id = "asr-" + std::to_string(++asr_session_seq);
    asr_sessions[id] = stream;
  }
  retired.clear();
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["session"] = id;
  j["sample_rate"] = 16000;
  j["chunk_size"] = nlohmann::json::array({5, 10, 5});
  send_json(res, j);
}

void ApiServer::Impl::handle_asr_stream_chunk(const httplib::Request& req, httplib::Response& res) {
  const std::string id = req.get_param_value("session");
  if (id.empty()) {
    send_error(res, 400, "bad_request",
               "the request needs a ?session= id (the one /api/asr/stream/start returned)");
    return;
  }
  std::shared_ptr<FunasrStream> stream;
  {
    std::lock_guard<std::mutex> lk(asr_mu);
    auto it = asr_sessions.find(id);
    if (it != asr_sessions.end()) stream = it->second;
  }
  if (!stream) {
    send_error(res, 404, "not_found", "no live speech stream named '" + id + "'");
    return;
  }
  if (req.body.size() > 1024u * 1024u) {
    send_error(res, 413, "too_large", "one audio chunk is at most 1 MB");
    return;
  }
  std::string err;
  if (!stream->push_pcm(req.body, &err)) {
    send_error(res, 502, "asr_failed",
               err.empty() ? "the FunASR stream refused the audio" : err);
    return;
  }
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["bytes"] = static_cast<int>(req.body.size());
  send_json(res, j);
}

void ApiServer::Impl::handle_asr_stream_finish(const httplib::Request& req, httplib::Response& res) {
  const std::string id = req.get_param_value("session");
  if (id.empty()) {
    send_error(res, 400, "bad_request", "the request needs a ?session= id");
    return;
  }
  std::shared_ptr<FunasrStream> stream;
  {
    std::lock_guard<std::mutex> lk(asr_mu);
    auto it = asr_sessions.find(id);
    if (it != asr_sessions.end()) stream = it->second;
  }
  if (!stream) {
    send_error(res, 404, "not_found", "no live speech stream named '" + id + "'");
    return;
  }
  std::string err;
  if (!stream->finish(&err)) {
    send_error(res, 502, "asr_failed", err.empty() ? "the FunASR stream could not be ended" : err);
    return;
  }
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  send_json(res, j);
}

void ApiServer::Impl::handle_asr_stream_events(const httplib::Request& req, httplib::Response& res) {
  const std::string id = req.get_param_value("session");
  if (id.empty()) {
    send_error(res, 400, "bad_request", "the request needs a ?session= id");
    return;
  }
  int since = 0;
  const std::string since_text = req.get_param_value("since");
  if (!since_text.empty()) since = std::atoi(since_text.c_str());
  if (since < 0) since = 0;
  std::shared_ptr<FunasrStream> stream;
  {
    std::lock_guard<std::mutex> lk(asr_mu);
    auto it = asr_sessions.find(id);
    if (it != asr_sessions.end()) stream = it->second;
  }
  if (!stream) {
    send_error(res, 404, "not_found", "no live speech stream named '" + id + "'");
    return;
  }
  nlohmann::json j = stream->events_json(since);
  j["ok"] = true;
  j["session"] = id;
  send_json(res, j);
}

void ApiServer::Impl::handle_asr_stream_cancel(const httplib::Request& req, httplib::Response& res) {
  const std::string id = req.get_param_value("session");
  if (id.empty()) {
    send_error(res, 400, "bad_request", "the request needs a ?session= id");
    return;
  }
  std::shared_ptr<FunasrStream> stream;
  {
    std::lock_guard<std::mutex> lk(asr_mu);
    auto it = asr_sessions.find(id);
    if (it != asr_sessions.end()) {
      stream = it->second;
      asr_sessions.erase(it);
    }
  }
  if (stream) stream->cancel();
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  send_json(res, j);
}

bool ApiServer::Impl::tts_ws_reachable(const TtsConfig& tts, std::string* err) {
  if (tts.ws.empty()) {
    if (err) *err = "no TTS websocket server is configured";
    return false;
  }
  std::lock_guard<std::mutex> lk(tts_probe_mu);
  const int64_t now = now_ms();
  std::string probe_err;
  bool ok = false;
  if (tts_probe_url == tts.ws && tts_probe_at_ms > 0 && now - tts_probe_at_ms < 2000) {
    ok = tts_probe_ok;
    probe_err = tts_probe_err;
  } else {
    ok = tts_probe(tts.ws, 800, &probe_err);
    if (ok) probe_err.clear();
    tts_probe_url = tts.ws;
    tts_probe_at_ms = now;
    tts_probe_ok = ok;
    tts_probe_err = probe_err;
  }
  if (!ok && err) *err = probe_err;
  return ok;
}

void ApiServer::Impl::handle_tts_status(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json j = nlohmann::json::object();
  const TtsConfig& tts = config->tts;
  j["configured"] = tts.usable();
  j["ws"] = tts.ws;
  j["speed"] = tts.speed;
  j["sid"] = tts.sid;
  std::string probe_err;
  const bool available = tts.usable() && tts_ws_reachable(tts, &probe_err);
  j["available"] = available;
  if (!available && tts.usable() && !probe_err.empty()) j["probe_error"] = probe_err;
  if (!tts.error.empty() && !tts.usable()) j["error"] = tts.error;
  send_json(res, j);
}

void ApiServer::Impl::handle_tts_synthesize(const httplib::Request& req, httplib::Response& res) {
  if (!config->tts.usable()) {
    send_error(res, 400, "tts_not_configured",
               config->tts.error.empty()
                   ? "no text-to-speech service is configured; add a 'tts:' section (ws:) to "
                     "provider.yaml"
                   : config->tts.error);
    return;
  }
  const nlohmann::json body = nlohmann::json::parse(req.body, nullptr, false);
  std::string text;
  if (body.is_object()) {
    auto it = body.find("text");
    if (it != body.end() && it->is_string()) text = trim(it->get<std::string>());
  } else {
    // Raw text body is accepted too: curl --data-binary "你好" .../synthesize
    text = trim(req.body);
  }
  if (text.empty()) {
    send_error(res, 400, "bad_request",
               "the request needs a JSON {\"text\": \"...\"} body (or raw text)");
    return;
  }
  if (text.size() > 8000) {
    send_error(res, 400, "bad_request", "the text is too long to speak (max 8000 bytes)");
    return;
  }
  const TtsResult r = tts_synthesize(config->tts, text, config->tts.timeout_ms);
  if (!r.ok) {
    send_error(res, 502, "tts_failed", r.error);
    return;
  }
  res.set_header("X-Tts-Elapsed-Ms", std::to_string(r.elapsed_ms));
  res.set_header("X-Tts-Sample-Rate", std::to_string(r.sample_rate));
  res.set_content(r.wav, "audio/wav");
}

}  // namespace tea
