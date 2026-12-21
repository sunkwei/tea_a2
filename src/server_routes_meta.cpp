// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_routes_meta.cpp -- the server itself: its meta, the catalog, the static files, the peer
/// channel, the fleet channel and the first-run configuration.
#include "server_internal.h"
#include "tool_diag.h"

namespace tea {
void ApiServer::Impl::install_meta_routes(httplib::Server& svr) {
  // ---- one web tool, without a model -------------------------------------
  //
  // The web tools (toolkit_search / toolkit_fetch) talk to the provider's own
  // search endpoint - DeepSeek's /v1/tools/search and its relatives. A script
  // that wants that result does not have to run a whole agent turn for it: it
  // asks for the tool here, gets the answer, and decides what to do with it.
  //
  // Only the web tools: the rest of the toolkit needs a workspace, a session
  // and sometimes a model - they belong to a turn, not to a single call.
  svr.Post("/api/tools/call", [this](const httplib::Request& req, httplib::Response& res) {
            handle_meta_call(req, res);
  });

  // ---- the API documentation ---------------------------------------------
  //
  // A device with no network and no repository still has to be able to read
  // what the API looks like - so docs/api.md goes into the binary at build
  // time and is served from there. The same copy the developer wrote is the
  // copy the reader sees; there is no second file to fall behind.
  //
  //   GET /api/doc             the reference, rendered as a web page
  //   GET /api/doc?format=md   the same text as Markdown
  //   GET /api/doc?format=json {version, title, markdown, html}
  //
  // `Accept: text/markdown` asks for the Markdown without the query string.
  svr.Get("/api/doc", [this](const httplib::Request& req, httplib::Response& res) {
            handle_meta_doc(req, res);
  });

  // ---- static ------------------------------------------------------------
  svr.Get("/", [this](const httplib::Request& req , httplib::Response& res) {
    handle_meta_root_2(req, res);
  });
  // NOTE: inside a bracket expression write the '-' LAST and unescaped:
  // libstdc++ up to GCC 6 throws std::regex_error("Invalid range in bracket
  // expression") for "\\-", which aborted the agent at startup on the
  // aarch64 target (Linaro GCC 6.5 runtime). The character set is identical.
  svr.Get(R"(/([A-Za-z0-9_.-]+))", [this](const httplib::Request& req, httplib::Response& res) {
            handle_meta_root(req, res);
  });

  // ---- the peer channel ---------------------------------------------------
  //
  // /api/peer/<route> is the token-guarded mirror of /api/<route>.
  //
  // Why a mirror at all: the fleet channel already guards /api/exec with the
  // token, but the route a cascade really needs - the agent loop itself -
  // was open, and a machine-to-machine caller had no route of its own. The
  // mirror gives it one: a route that only exists when the operator asked
  // for it (a token is configured) and that only answers a caller that has
  // the secret.
  //
  // The mirror is a whitelist. Everything else under /api/peer/ is a 404 that
  // says so - the peer channel is not a second copy of the whole API.
  // There is only **one** pre-routing hook in cpp-httplib, and registering a
  // second one replaces the first. So everything that has to happen before the
  // router runs lives in one place: `pre_route()`.
  svr.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
    return pre_route(req, res);
  });

  // ---- CORS preflight ----------------------------------------------------
  svr.Options(R"(/.*)", [](const httplib::Request&, httplib::Response& res) {
    res.status = 204;
    res.set_header("Access-Control-Allow-Origin", "*");
    res.set_header("Access-Control-Allow-Methods", "GET, POST, PUT, PATCH, DELETE, OPTIONS");
    res.set_header("Access-Control-Allow-Headers", "Content-Type, Authorization");
  });

  // ---- meta --------------------------------------------------------------
  svr.Get("/api/health", [this](const httplib::Request& req , httplib::Response& res) {
    handle_meta_health(req, res);
  });

  // ---- fleet channel -----------------------------------------------------
  //
  // Two routes a server-side fleet manager needs on every device:
  //
  //   GET  /api/status  a structured snapshot (version, uptime, os, cpu, mem,
  //                     disk, the model in use, how many workspaces there are)
  //   POST /api/exec    run one command here and get stdout+exit code back
  //
  // /api/exec deliberately does NOT go through the model: the point of the
  // fleet is that "restart this service on 40 devices" costs 40 HTTP calls
  // and nothing else - no tokens, no model, no waiting for an LLM to decide
  // that `systemctl restart` is what it meant.
  //
  // Both routes are guarded by the shared token. With no token configured
  // /api/exec does not exist (404) and /api/status is open like /api/health -
  // a default install therefore grows no new reachable surface.
  // ---- the catalog and the capabilities --------------------------------
  //
  // Two documents that let a caller know what this machine can do, without
  // reading the source and without guessing from an error message.

  svr.Get("/api/errors", [this](const httplib::Request& req , httplib::Response& res) {
    handle_meta_errors(req, res);
  });

  svr.Get("/api/capabilities", [this](const httplib::Request& req , httplib::Response& res) {
    handle_meta_capabilities(req, res);
  });

  svr.Get("/api/tool-errors", [this](const httplib::Request& req , httplib::Response& res) {
    handle_meta_tool_errors(req, res);
  });

  svr.Get("/api/status", [this](const httplib::Request& req, httplib::Response& res) {
            handle_meta_status(req, res);
  });

  svr.Post("/api/exec", [this](const httplib::Request& req, httplib::Response& res) {
            handle_meta_exec(req, res);
  });

}

void ApiServer::Impl::handle_meta_call(const httplib::Request& req, httplib::Response& res) {
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    // The idempotency key: the web tools are billed per call, so a retry
    // must not make a second one.
    nlohmann::json fingerprint_body = body;
    fingerprint_body.erase("idempotency_key");
    IdempotencyContext idem(
        idempotency.get(),
        idempotency_key_of(req.get_header_value("Idempotency-Key"),
                 json_string(body, "idempotency_key")),
        idempotency_fingerprint(req.path, dump_json(fingerprint_body)), res);
    if (idem.done()) return;          // the answer was replayed, or it conflicts
    const std::string tool_name = trim(json_string(body, "tool"));
    if (tool_name.empty()) {
      send_error(res, 400, "bad_request", "'tool' is required");
      return;
    }
    if (!ToolRegistry::is_web_tool(tool_name)) {
      send_error(res, 400, "bad_request",
       "'" + tool_name + "' is not a web tool - this endpoint calls "
       "toolkit_search and toolkit_fetch");
      return;
    }
    nlohmann::json arguments = nlohmann::json::object();
    auto args_it = body.find("arguments");
    if (args_it != body.end() && args_it->is_object()) arguments = *args_it;

    // Which provider serves it: the named one, else the active one. The
    // independent search provider from the `search:` section is used as a
    // fallback by the tool itself, exactly as in a turn.
    const ProviderInfo* provider = body_provider_or_error(body, res);
    if (!provider) return;

    ToolContext ctx;
    ctx.config = config;
    ctx.provider = provider;
    // The web tools are billed per request, so they carry a budget. One call
    // here is one call: the budget is 1 (the tool itself refuses a second).
    int web_calls = 0;
    ctx.web_tool_calls = &web_calls;

    const int64_t started = now_ms();
    const ToolResult result = tools->execute(tool_name, arguments, ctx);
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = result.ok;
    j["tool"] = tool_name;
    j["provider"] = provider->name;
    j["output"] = result.output;
    j["elapsed_ms"] = now_ms() - started;
    if (result.truncated) j["truncated"] = true;
    if (result.meta.is_object() && !result.meta.empty()) j["meta"] = result.meta;
    send_json(res, j);
}

void ApiServer::Impl::handle_meta_doc(const httplib::Request& req, httplib::Response& res) {
    const WebAsset* asset = find_embedded_asset("api.md");
    if (!asset) {
      send_error(res, 500, "no_assets", "the embedded API documentation is missing");
      return;
    }
    // The asset data is NUL-terminated; never trust a size that runs past the
    // terminator (same rule as the web assets).
    std::size_t n = asset->size;
    const std::size_t term = std::strlen(asset->data);
    if (n > term) n = term;
    const std::string markdown(asset->data, n);

    std::string format = "html";
    const std::string q = trim(req.get_param_value("format"));
    if (!q.empty()) format = to_lower(q);
    if (format == "markdown") format = "md";
    const std::string accept = req.get_header_value("Accept");
    if (accept.find("text/markdown") != std::string::npos) format = "md";

    if (format == "md") {
      res.set_content(markdown, "text/markdown; charset=utf-8");
      res.set_header("Cache-Control", "no-store");
      return;
    }
    if (format == "json") {
      nlohmann::json j = nlohmann::json::object();
      j["ok"] = true;
      j["version"] = version_string();
      j["title"] = "tea_a2 HTTP API";
      j["markdown"] = markdown;
      j["html"] = render_markdown_page("tea_a2 HTTP API", markdown);
      send_json(res, j);
      return;
    }
    if (format != "html") {
      send_error(res, 400, "bad_request", "'format' must be html, md or json");
      return;
    }
    res.set_content(render_markdown_page("tea_a2 HTTP API", markdown),
          "text/html; charset=utf-8");
    res.set_header("Cache-Control", "no-store");
}

void ApiServer::Impl::handle_meta_root(const httplib::Request& req, httplib::Response& res) {
    const std::string name = req.matches[1].str();
    if (name == "favicon.ico") {
      // 有图标就发（web/favicon.ico 在构建期嵌进去了）；没有也不算错：
      // 老浏览器天天来问这个路径，204 比 404 安静。
      if (!serve_asset("favicon.ico", res)) res.status = 204;
      return;
    }
    if (!serve_asset(name, res)) {
      send_error(res, 404, "not_found", "no such asset: " + name);
    }
}


void ApiServer::Impl::handle_meta_status(const httplib::Request& req, httplib::Response& res) {
    if (!api_token.empty() && !secret_equals(request_token(req), api_token)) {
      send_error(res, 401, "unauthorized",
       "this device's fleet channel needs the API token (Authorization: Bearer <token>)");
      return;
    }
    const EnvironmentInfo& env = machine_environment();
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["name"] = env.hostname;
    // The identity a cascade names: another a2 puts this in its X-A2-Chain, and
    // a request that comes back with it is refused as a loop.
    j["instance_id"] = tea::a2_instance_id();
    j["version"] = std::string(tea::version_string());
    j["git_hash"] = tea::version_git_hash();
    j["uptime_s"] = static_cast<double>(now_ms() - started_ms) / 1000.0;
    j["provider"] = config->active_provider;
    j["model"] = config->active_model;
    j["config_loaded"] = config->loaded;
    j["tea_home"] = config->tea_home;
    j["os"] = env.os_name;
    j["os_version"] = env.os_version;
    j["arch"] = env.arch;
    j["timezone"] = env.timezone;
    j["cpu_count"] = env.cpu_count;
    j["memory_total_bytes"] = static_cast<long long>(env.memory_total_bytes);
    j["disk_free_bytes"] = static_cast<long long>(free_space_bytes(config->tea_home));
    {
      std::lock_guard<std::mutex> lock(mu);
      j["workspaces"] = static_cast<long long>(registry->entries().size());
    }
    j["active_turns"] = static_cast<long long>(active_turn_count());
    // The fleet manager reads this to know whether it may use /api/exec here.
    j["exec_enabled"] = !api_token.empty();
    {
      nlohmann::json mqtt_status;
      if (mqtt) {
        mqtt_status["enabled"] = true;
        mqtt_status["connected"] = mqtt->client.connected();
        mqtt_status["name"] = mqtt->client.client_id();
        // One device may run several tunnels; the old single field stays and
        // says whether any of them is up.
        const std::vector<TunnelController::TunnelInfo> tunnels = mqtt->tunnel.list();
        const long long now = static_cast<long long>(std::time(nullptr));
        bool any_ready = false;
        nlohmann::json array = nlohmann::json::array();
        for (std::vector<TunnelController::TunnelInfo>::const_iterator it = tunnels.begin();
   it != tunnels.end(); ++it) {
if (it->state == "ready") any_ready = true;
nlohmann::json item;
item["session"] = it->session;
item["state"] = it->state;
item["wait_timeout"] = it->wait_timeout;
item["created_at"] = it->created_at;
item["expires_in"] = it->expires_at > now ? it->expires_at - now : 0;
array.push_back(item);
        }
        mqtt_status["tunnels"] = array;
        mqtt_status["tunnel"] = any_ready ? std::string("ready") : std::string("stopped");
        mqtt_status["last_exit_reason"] = mqtt->tunnel.last_exit_reason();
        mqtt_status["last_error"] = mqtt->client.last_error();
      } else {
        mqtt_status["enabled"] = false;
      }
      j["mqtt"] = mqtt_status;
    }
    send_json(res, j);
}

void ApiServer::Impl::handle_meta_exec(const httplib::Request& req, httplib::Response& res) {
    if (api_token.empty()) {
      // No token => no fleet channel. 404, not 403: the route is not part of
      // this build's surface at all.
      send_error(res, 404, "not_found",
       "this device has no fleet channel (start it with --api-token <token>)");
      return;
    }
    if (!secret_equals(request_token(req), api_token)) {
      send_error(res, 401, "unauthorized",
       "the fleet channel needs the API token (Authorization: Bearer <token>)");
      return;
    }
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    const std::string command = json_string(body, "command");
    if (trim(command).empty()) {
      send_error(res, 400, "bad_request", "'command' is required");
      return;
    }
    CommandOptions options;
    options.command = command;
    options.tmp_dir = system_temp_dir();
    options.shell = json_string(body, "shell");
    int timeout_ms = static_cast<int>(json_int(body, "timeout_ms", 60000));
    if (timeout_ms < 1000) timeout_ms = 1000;
    if (timeout_ms > 600000) timeout_ms = 600000;
    options.timeout_ms = timeout_ms;
    options.max_output_bytes = static_cast<std::size_t>(config->settings.max_tool_output);
    // A relative cwd is resolved against the tea home (the process cwd is
    // whatever the unit happened to use); an absolute one is taken as given,
    // because a fleet job may well run in /opt/something.
    const std::string cwd = json_string(body, "cwd");
    if (!cwd.empty()) {
      options.cwd = path_is_absolute(cwd) ? path_absolute(cwd)
                                 : path_join(config->tea_home, cwd);
    }
    LOG_INFO("fleet: exec \"", sanitize_for_terminal(command), "\"");
    const CommandResult run = run_command(options);
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = run.ok && run.exit_code == 0 && !run.timed_out;
    j["exit_code"] = run.exit_code;
    j["output"] = run.output;
    j["elapsed_ms"] = run.elapsed_ms;
    j["timed_out"] = run.timed_out;
    j["truncated"] = run.output_truncated;
    j["shell"] = run.shell_used;
    if (!run.ok) j["error"] = run.error;
    send_json(res, j);
}


void ApiServer::Impl::handle_meta_root_2(const httplib::Request& req, httplib::Response& res) {
  if (!serve_asset("index.html", res)) {
    send_error(res, 500, "no_assets", "the embedded web UI is missing");
  }
}

void ApiServer::Impl::handle_meta_health(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["version"] = std::string(tea::version_string());
  // Which commit this build came from, when the build info file is next to the
  // binary. Empty means "no build info here" - a single-file copy.
  j["git_hash"] = tea::version_git_hash();
  j["uptime_s"] = static_cast<double>(now_ms() - started_ms) / 1000.0;
  j["provider"] = config->active_provider;
  j["model"] = config->active_model;
  // Which provider and model the task queue should use for its work
  // (`task_model:` in provider.yaml). The queue asks the agent for this.
  if (!config->task_model.empty()) {
    j["task_model"] = config->task_model;
    j["task_provider"] = config->task_provider;
    j["task_model_name"] = config->task_model_name;
  }
  j["http_engine"] = http_engine();
  // Hosts where WinHTTP was given up on and the bundled TLS backend took over
  // (Windows only, empty otherwise). Makes the fallback visible from outside
  // instead of only in the log.
  const std::vector<std::string> fallback = http_socket_fallback_hosts();
  if (!fallback.empty()) j["http_socket_fallback"] = fallback;
  // The UI blocks on this: without a config there is nothing to chat with.
  j["config_loaded"] = config->loaded;
  if (!config->loaded) j["config_error"] = config->error;
  // Where the mutable state lives; the settings page shows it next to
  // "销毁" so it is obvious what that button is about to delete.
  // The budget of one turn: the ceilings this machine imposes. A caller
  // (the task queue) reads them and hands its own tasks a budget that fits
  // inside them.
  {
    TurnBudget machine_budget;
    machine_budget.max_iterations = config->settings.max_iterations;
    machine_budget.max_wall_ms = config->settings.max_wall_ms;
    machine_budget.max_tool_calls = config->settings.max_tool_calls;
    machine_budget.max_total_tokens = config->settings.max_total_tokens;
    j["limits"] = turn_budget_json(machine_budget);
  }
  j["tea_home"] = config->tea_home;
  // Can this process write into the tea home? The UI shows it, because the
  // workspace index and the global log are lost - silently - when it cannot.
  j["tea_home_writable"] = tea_home_writable;
  if (!tea_home_error.empty()) j["tea_home_error"] = tea_home_error;
  send_json(res, j);
}

void ApiServer::Impl::handle_meta_errors(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json list = nlohmann::json::array();
  const std::vector<ErrorInfo>& all = error_catalog();
  for (std::size_t i = 0; i < all.size(); ++i) {
    nlohmann::json item = nlohmann::json::object();
    item["code"] = all[i].code;
    item["http"] = all[i].http;
    item["retryable"] = all[i].retryable;
    item["retry_after"] = all[i].retry_after;
    item["meaning"] = std::string(all[i].meaning != nullptr ? all[i].meaning : "");
    item["hint"] = std::string(all[i].hint != nullptr ? all[i].hint : "");
    list.push_back(item);
  }
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["errors"] = list;
  send_json(res, j);
}

void ApiServer::Impl::handle_meta_tool_errors(const httplib::Request& req, httplib::Response& res) {
  // The catalog of the diagnostics a tool call can answer with - the same
  // shape as /api/errors, so a caller reads one table for both.
  nlohmann::json list = nlohmann::json::array();
  const std::vector<ToolError>& all = tool_error_catalog();
  for (std::size_t i = 0; i < all.size(); ++i) {
    nlohmann::json item = nlohmann::json::object();
    item["code"] = all[i].code;
    item["meaning"] = all[i].message;
    item["hint"] = all[i].hint;
    item["retryable"] = all[i].retryable;
    list.push_back(item);
  }
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["errors"] = list;
  send_json(res, j);
}

void ApiServer::Impl::handle_meta_capabilities(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["version"] = std::string(tea::version_string());
  j["git_hash"] = tea::version_git_hash();
  // What this machine can do. A caller (the task queue) reads it once and
  // picks its way: a feature that is false is one it must not use.
  nlohmann::json features = nlohmann::json::object();
  features["async_turns"] = true;    // POST /api/chat {"async":true} -> a handle
  features["turn_handles"] = true;   // GET /api/turns/{id}, .../events, .../stop
  features["limits"] = true;         // a turn may be given a budget
  features["policy"] = true;         // a turn may be given a tool whitelist
  features["approvals"] = true;      // approval_required: the turn holds an action until a person decides
  features["idempotency"] = true;    // idempotency_key / Idempotency-Key on /api/chat
  features["exec_fence"] = true;     // policy.exec allow/deny is enforced on toolkit_exec
  features["task_context"] = true;   // /api/chat takes task_id + task_context
  features["task_reports"] = true;   // toolkit_task calls arrive in tool_call arguments
  features["turn_artifacts"] = true; // the artifacts event carries items[]
  features["turn_checkpoint"] = true; // done carries trajectory_id; the handle says how it went
  features["mcp"] = true;            // MCP servers can add tools
  features["request_id"] = true;     // every answer carries X-Request-Id
  features["error_catalog"] = true;  // GET /api/errors
  features["tool_error_catalog"] = true;  // GET /api/tool-errors
  features["turn_recovery"] = true;  // GET /api/recovery, and the disk fallback
  j["features"] = features;
  // The ceilings this machine imposes, so a caller can plan inside them.
  nlohmann::json limits = nlohmann::json::object();
  limits["max_active_turns"] = static_cast<long long>(max_active_turns());
  limits["max_subscribers"] = static_cast<long long>(max_subscribers_per_turn());
  // The global stream ceiling: every attached SSE pins one HTTP worker
  // thread, so this is what keeps the pool from being exhausted (`503
  // too_many_streams` + Retry-After past it).
  limits["max_sse"] = static_cast<long long>(max_sse_connections());
  limits["max_tool_output"] = static_cast<long long>(config->settings.max_tool_output);
  j["limits"] = limits;
  // The routes a caller may rely on, and since when. The list is short on
  // purpose: it is the contract between the layers, not the whole API.
  nlohmann::json routes = nlohmann::json::array();
  const char* const kRoutes[][3] = {
      {"GET", "/api/health", "0.16.0"},
      {"GET", "/api/capabilities", "0.19.2"},
      {"GET", "/api/errors", "0.19.2"},
      {"GET", "/api/tool-errors", "1.13.5"},
      {"POST", "/api/chat", "0.16.0"},
      {"GET", "/api/turns", "0.19.0"},
      {"GET", "/api/turns/{turn_id}", "0.19.0"},
      {"GET", "/api/turns/{turn_id}/events", "0.19.0"},
      {"POST", "/api/turns/{turn_id}/stop", "0.19.0"},
      {"POST", "/api/turns/{turn_id}/approvals/{approval_id}", "0.19.1"},
      {"GET", "/api/turns/{turn_id}/trajectory", "0.18.5"},
      {"GET", "/api/recovery", "1.5.7"},
      {"POST", "/api/chat/stop", "0.16.0"},
      {"GET", "/api/workspaces", "0.16.0"},
      {"GET", "/api/providers/{name}/usage", "0.18.5"},
  };
  for (std::size_t i = 0; i < sizeof(kRoutes) / sizeof(kRoutes[0]); ++i) {
    nlohmann::json one = nlohmann::json::object();
    one["method"] = std::string(kRoutes[i][0]);
    one["path"] = std::string(kRoutes[i][1]);
    one["since"] = std::string(kRoutes[i][2]);
    routes.push_back(one);
  }
  j["routes"] = routes;
  send_json(res, j);
}

}  // namespace tea
