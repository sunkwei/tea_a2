// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_impl.cpp -- the members of ApiServer::Impl and the bigger helpers
// the routes share (model JSON, turn limits, asset lookup).
//
// Moved out of server_internal.h: the header keeps the declarations.
#include "server_internal.h"

namespace tea {

bool decode_image_payload(const std::string& raw, std::string* bytes, std::string* err) {
  std::string payload = trim(raw);
  const std::string marker = ";base64,";
  if (starts_with(payload, "data:")) {
    const std::size_t at = payload.find(marker);
    if (at == std::string::npos) {
      *err = "image data URL must be base64-encoded (expected ';base64,')";
      return false;
    }
    payload = payload.substr(at + marker.size());
  }
  if (payload.empty()) {
    *err = "image payload is empty";
    return false;
  }
  if (!base64_decode(payload, bytes)) {
    *err = "image payload is not valid base64";
    return false;
  }
  return true;
}

void send_error(httplib::Response& res, int status, const std::string& code, const std::string& message, const nlohmann::json& extra) {
  nlohmann::json body = nlohmann::json::object();
  nlohmann::json error = nlohmann::json::object();
  error["code"] = code;
  error["message"] = message;
  const ErrorInfo* info = error_info(code, status);
  if (info != nullptr) {
    error["retryable"] = info->retryable;
    if (info->hint != nullptr && *info->hint != '\0') error["hint"] = info->hint;
    // "Come back later" needs to say when. 429 always does.
    if (info->retry_after > 0) {
      res.set_header("Retry-After", std::to_string(info->retry_after));
    }
  }
  const std::string req_id = response_request_id(res);
  if (!req_id.empty()) {
    error["request_id"] = req_id;
    body["request_id"] = req_id;
  }
  body["error"] = error;
  if (extra.is_object()) {
    for (auto it = extra.begin(); it != extra.end(); ++it) {
      if (it.key() != "error" && it.key() != "request_id") body[it.key()] = it.value();
    }
  }
  send_json(res, body, status);
}

void send_error(httplib::Response& res, int status, const std::string& code, const std::string& message) {
  send_error(res, status, code, message, nlohmann::json::object());
}

void gzip_answer(const httplib::Request& req, httplib::Response& res) {
  if (res.body.empty()) return;                      // nothing to compress
  if (res.has_header("Content-Encoding")) return;   // it is coded already
  if (res.has_header("Transfer-Encoding")) return;  // a streamed body
  const std::string type = res.get_header_value("Content-Type");
  if (!content_type_compressible(type)) return;
  if (!accepts_gzip(req.get_header_value("Accept-Encoding"))) return;
  // A body that is not the whole answer (something streams behind it) must
  // not be compressed: the length in the header would not match the bytes.
  const std::string length = res.get_header_value("Content-Length");
  if (!length.empty() && length != std::to_string(res.body.size())) return;
  std::string packed;
  std::string err;
  if (!gzip_compress(res.body, &packed, &err)) {
    LOG_WARN("server: cannot compress the answer: ", err);
    return;
  }
  if (packed.size() >= res.body.size()) return;   // no gain: keep it plain
  res.set_content(std::move(packed), type);
  res.set_header("Content-Encoding", "gzip");
  replace_header(res, "Content-Length", std::to_string(res.body.size()));
  add_vary(res, "Accept-Encoding");
}

bool parse_turn_limits(const nlohmann::json& body, TurnBudget* out, std::string* err) {
  out->max_iterations = 0;
  out->max_wall_ms = 0;
  out->max_tool_calls = 0;
  out->max_total_tokens = 0;
  auto it = body.find("limits");
  if (it == body.end() || it->is_null()) return true;
  if (!it->is_object()) {
    *err = "'limits' must be an object (max_iterations, max_wall_ms, max_tool_calls, max_total_tokens)";
    return false;
  }
  static const char* const kKeys[] = {"max_iterations", "max_wall_ms", "max_tool_calls",
                                      "max_total_tokens"};
  for (nlohmann::json::const_iterator k = it->begin(); k != it->end(); ++k) {
    const std::string key = k.key();
    bool known = false;
    for (std::size_t i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); ++i) {
      if (key == kKeys[i]) { known = true; break; }
    }
    if (!known) {
      *err = "unknown budget key '" + key + "' (known: max_iterations, max_wall_ms, "
             "max_tool_calls, max_total_tokens)";
      return false;
    }
    if (!k.value().is_number_integer()) {
      *err = "'" + key + "' must be a whole number";
      return false;
    }
    const long long value = k.value().get<long long>();
    if (value < 0) {
      *err = "'" + key + "' must not be negative";
      return false;
    }
    if (key == "max_iterations") out->max_iterations = static_cast<int>(value);
    else if (key == "max_wall_ms") out->max_wall_ms = static_cast<int>(value);
    else if (key == "max_tool_calls") out->max_tool_calls = static_cast<int>(value);
    else out->max_total_tokens = value;
  }
  return true;
}

nlohmann::json model_info_to_json(const ModelInfo& m) {
  nlohmann::json j = nlohmann::json::object();
  j["max_context_tokens"] = m.max_context_tokens;
  j["max_output_tokens"] = m.max_output_tokens;
  j["supports_tools"] = m.supports_tools;
  j["supports_reasoning"] = m.supports_reasoning;
  j["supports_vision"] = m.supports_vision;
  j["reasoning_effort"] = m.reasoning_effort;
  j["has_temperature"] = m.has_temperature;
  j["temperature"] = m.temperature;
  j["has_top_p"] = m.has_top_p;
  j["top_p"] = m.top_p;
  j["has_top_k"] = m.has_top_k;
  j["top_k"] = m.top_k;
  j["has_frequency_penalty"] = m.has_frequency_penalty;
  j["frequency_penalty"] = m.frequency_penalty;
  j["has_presence_penalty"] = m.has_presence_penalty;
  j["presence_penalty"] = m.presence_penalty;
  j["has_seed"] = m.has_seed;
  j["seed"] = m.seed;
  j["note"] = m.note;
  return j;
}

bool apply_model_json(const nlohmann::json& e, ModelInfo* m, std::string* err) {
  if (!e.is_object()) {
    if (err) *err = "a model must be an object";
    return false;
  }
  const std::string name = m->name.empty() ? std::string("?") : m->name;
  if (e.contains("max_context_tokens")) {
    m->max_context_tokens = json_int(e, "max_context_tokens", 0);
  }
  if (e.contains("max_output_tokens")) {
    m->max_output_tokens = json_int(e, "max_output_tokens", 0);
  }
  if (m->max_context_tokens < 0 || m->max_output_tokens < 0 ||
      m->max_context_tokens > 100000000LL || m->max_output_tokens > 100000000LL) {
    if (err) *err = "model '" + name + "' has an implausible token limit";
    return false;
  }
  if (e.contains("supports_tools")) {
    m->supports_tools = json_bool(e, "supports_tools", true);
  }
  if (e.contains("supports_reasoning")) {
    m->supports_reasoning = json_bool(e, "supports_reasoning", false);
  }
  if (e.contains("supports_vision")) {
    m->supports_vision = json_bool(e, "supports_vision", false);
  }
  if (e.contains("reasoning_effort")) {
    const std::string v = trim(json_string(e, "reasoning_effort", "auto"));
    m->reasoning_effort = v.empty() ? "auto" : v;
  }
  if (e.contains("note")) {
    m->note = trim(json_string(e, "note"));
  }
  // The sampling knobs. `null` => not set any more (the field leaves the
  // request); a number => set it.
  struct NumField {
    const char* key;
    bool* has;
    double* value;
    double lo;
    double hi;
    const char* range;  // how the range reads in the error message
  };
  const NumField nums[] = {
      {"temperature", &m->has_temperature, &m->temperature, 0.0, 2.0, "0 and 2"},
      {"top_p", &m->has_top_p, &m->top_p, 0.0, 1.0, "0 and 1"},
      {"frequency_penalty", &m->has_frequency_penalty, &m->frequency_penalty, -2.0, 2.0, "-2 and 2"},
      {"presence_penalty", &m->has_presence_penalty, &m->presence_penalty, -2.0, 2.0, "-2 and 2"},
  };
  for (std::size_t i = 0; i < sizeof(nums) / sizeof(nums[0]); ++i) {
    const NumField& f = nums[i];
    if (!e.contains(f.key)) continue;
    const nlohmann::json& v = e[f.key];
    if (v.is_null()) {
      *f.has = false;
      continue;
    }
    if (!v.is_number()) {
      if (err) *err = "model '" + name + "': " + f.key + " must be a number";
      return false;
    }
    const double d = json_double(e, f.key, f.lo);
    if (d < f.lo || d > f.hi) {
      if (err) {
        *err = "model '" + name + "': " + f.key + " must be between " + f.range;
      }
      return false;
    }
    *f.has = true;
    *f.value = d;
  }
  if (e.contains("top_k")) {
    const nlohmann::json& v = e["top_k"];
    if (v.is_null()) {
      m->has_top_k = false;
      m->top_k = 0;
    } else {
      if (!v.is_number()) {
        if (err) *err = "model '" + name + "': top_k must be a number";
        return false;
      }
      const int64_t k = json_int(e, "top_k", 0);
      if (k < 0 || k > 1000000) {
        if (err) *err = "model '" + name + "': top_k must be between 0 and 1000000";
        return false;
      }
      // top_k: 0 would mean "no token at all", so it is the same as "not
      // set": the field stays out of the request and out of the file.
      m->has_top_k = k > 0;
      m->top_k = static_cast<int>(k);
    }
  }
  if (e.contains("seed")) {
    const nlohmann::json& v = e["seed"];
    if (v.is_null()) {
      m->has_seed = false;
      m->seed = 0;
    } else {
      if (!v.is_number()) {
        if (err) *err = "model '" + name + "': seed must be a number";
        return false;
      }
      const int64_t sd = json_int(e, "seed", 0);
      if (sd < 0 || sd > 2147483647LL) {
        if (err) *err = "model '" + name + "': seed must be between 0 and 2147483647";
        return false;
      }
      m->has_seed = true;
      m->seed = sd;
    }
  }
  return true;
}

std::string ascii_archive_name(const std::string& workspace, const std::string& rel) {
  std::string out;
  for (std::size_t i = 0; i < workspace.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(workspace[i]);
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '-' || c == '_';
    out += plain ? static_cast<char>(c) : '_';
  }
  if (out.empty()) out = "workspace";
  if (out.size() > 48) out.resize(48);

  std::string dir;
  for (std::size_t i = 0; i < rel.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(rel[i]);
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '-' || c == '_';
    if (c == '.' && dir.empty()) continue;             // no leading dot
    dir += plain ? static_cast<char>(c) : '_';
  }
  if (dir.empty()) dir = "workspace";
  if (dir.size() > 48) dir.resize(48);

  // 2026-10-19T09:12:33Z -> 20261019-091233
  std::string digits;
  const std::string stamp = now_iso8601();
  for (std::size_t i = 0; i < stamp.size(); ++i) {
    if (stamp[i] >= '0' && stamp[i] <= '9') digits += stamp[i];
  }
  const std::string when =
      digits.size() >= 14 ? (digits.substr(0, 8) + "-" + digits.substr(8, 6)) : digits;
  return out + "-" + dir + (when.empty() ? "" : "-" + when) + ".zip";
}

bool stream_file_attachment(httplib::Response& res, const std::string& path, bool inline_file) {
  const uint64_t size = file_size(path);
  const std::string name = path_filename(path);
  const std::string mime = raw_mime_for(path);
  // Open before the headers go out: once they are sent, the body has to be the
  // file itself.
  auto file = std::make_shared<std::ifstream>();
#ifdef _WIN32
  file->open(utf8_to_wide(path).c_str(), std::ios::binary);
#else
  file->open(path.c_str(), std::ios::binary);
#endif
  if (!file->is_open()) return false;
  res.set_header("Content-Disposition",
                 std::string(inline_file ? "inline" : "attachment") +
                     "; filename=\"" + ascii_download_name(name) +
                     "\"; filename*=UTF-8''" + rfc5987_name(name));
  res.set_header("Cache-Control", "no-store");
  res.set_header("Access-Control-Allow-Origin", "*");
  res.set_header("Access-Control-Expose-Headers",
                 "Content-Disposition, Content-Length");
  if (size == 0) {
    res.set_content("", mime);
    return true;
  }
  // Streamed: random access via fseek, so a 500 MB video never has to sit in
  // memory. (Range requests are not supported; a download does not need them.)
  res.set_content_provider(
      static_cast<size_t>(size), mime,
      [file](size_t offset, size_t length, httplib::DataSink& sink) {
        file->clear();
        file->seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        std::vector<char> buf(64 * 1024);
        size_t remaining = length;
        while (remaining > 0) {
          const size_t chunk = remaining < buf.size() ? remaining : buf.size();
          file->read(buf.data(), static_cast<std::streamsize>(chunk));
          const std::streamsize got = file->gcount();
          if (got <= 0) return false;
          if (!sink.write(buf.data(), static_cast<std::size_t>(got))) return false;
          remaining -= static_cast<std::size_t>(got);
        }
        return true;
      },
      nullptr);
  return true;
}

void MqttRuntime::shutdown() {
    client.stop();
    handler.stop();
    tunnel.shutdown();
  }

std::shared_ptr<ChatTurn> ApiServer::Impl::find_turn(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = turns.find(session_id);
    return it == turns.end() ? nullptr : it->second;
  }

std::shared_ptr<ChatTurn> ApiServer::Impl::find_turn_by_id(const std::string& turn_id) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = turns_by_id.find(turn_id);
    return it == turns_by_id.end() ? nullptr : it->second;
  }

bool ApiServer::Impl::drop_oldest_finished_locked(std::vector<std::shared_ptr<ChatTurn>>* graveyard) {
    const std::size_t count = turn_handles.size();
    for (std::size_t i = 0; i < count; ++i) {
      const std::string id = turn_handles.front();
      turn_handles.pop_front();
      auto it = turns_by_id.find(id);
      if (it == turns_by_id.end()) continue;   // stale: nothing to keep
      if (it->second && !it->second->finished()) {
        turn_handles.push_back(id);            // still working: it stays
        continue;
      }
      graveyard->push_back(it->second);
      turns_by_id.erase(it);
      return true;
    }
    return false;
  }

std::size_t ApiServer::Impl::finished_handle_bytes_locked() const {
    std::size_t bytes = 0;
    for (std::size_t i = 0; i < turn_handles.size(); ++i) {
      auto it = turns_by_id.find(turn_handles[i]);
      if (it != turns_by_id.end() && it->second && it->second->finished()) {
        bytes += it->second->buffered_bytes();
      }
    }
    return bytes;
  }

void ApiServer::Impl::prune_handles_locked(std::vector<std::shared_ptr<ChatTurn>>* graveyard) {
    std::size_t finished = 0;
    for (std::size_t i = 0; i < turn_handles.size(); ++i) {
      auto it = turns_by_id.find(turn_handles[i]);
      if (it != turns_by_id.end() && it->second && it->second->finished()) ++finished;
    }
    std::size_t excess = finished > kTurnHandleRetention ? finished - kTurnHandleRetention : 0;
    while (excess > 0 && drop_oldest_finished_locked(graveyard)) --excess;
    // The second ceiling: the count above bounds the number of handles, this
    // bounds the memory behind them (64 x 8 MB would be half a gigabyte).
    while (finished_handle_bytes_locked() > kTurnHandleTotalBytes &&
           drop_oldest_finished_locked(graveyard)) {
    }
  }

std::shared_ptr<InsertQueue> ApiServer::Impl::queue_for_locked(const std::string& session_id) {
    auto it = session_queues.find(session_id);
    if (it != session_queues.end()) return it->second;
    std::shared_ptr<InsertQueue> queue = std::make_shared<InsertQueue>();
    session_queues[session_id] = queue;
    return queue;
  }

std::shared_ptr<InsertQueue> ApiServer::Impl::session_queue(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = session_queues.find(session_id);
    return it == session_queues.end() ? nullptr : it->second;
  }

bool ApiServer::Impl::queue_message(const std::string& session_id, const QueuedPrompt& prompt) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = turns.find(session_id);
    if (it == turns.end() || !it->second || it->second->finished()) return false;
    queue_for_locked(session_id)->push(prompt);
    return true;
  }

void ApiServer::Impl::drop_empty_queue_locked(const std::string& session_id) {
    auto it = session_queues.find(session_id);
    if (it == session_queues.end()) return;
    if (!it->second->empty()) return;
    auto turn_it = turns.find(session_id);
    if (turn_it != turns.end() && turn_it->second && !turn_it->second->finished()) return;
    session_queues.erase(it);
  }

bool ApiServer::Impl::session_turn_running(const std::string& session_id) {
    std::shared_ptr<ChatTurn> turn = find_turn(session_id);
    return turn && !turn->finished();
  }

int ApiServer::Impl::active_turn_count() {
    std::vector<std::shared_ptr<ChatTurn>> live;
    {
      std::lock_guard<std::mutex> lock(mu);
      for (auto it = turns.begin(); it != turns.end(); ++it) {
        if (it->second) live.push_back(it->second);
      }
    }
    int active = 0;
    for (std::size_t i = 0; i < live.size(); ++i) {
      if (!live[i]->finished()) ++active;
    }
    return active;
  }

bool ApiServer::Impl::open_workspace_or_404(const std::string& id, Workspace* out, httplib::Response& res, std::string* err) {
    if (open_workspace(id, out, err)) return true;
    send_error(res, 404, "not_found", *err);
    return false;
  }

bool ApiServer::Impl::route_workspace(const httplib::Request& req, httplib::Response& res, Workspace* ws, std::string* err) {
    return open_workspace_or_404(req.matches[1].str(), ws, res, err);
  }

bool ApiServer::Impl::route_input(const httplib::Request& req, httplib::Response& res, nlohmann::json* body, Workspace* ws, std::string* err) {
    if (!parse_json_body(req, body, res)) return false;
    return open_workspace_or_404(req.matches[1].str(), ws, res, err);
  }

std::shared_ptr<ShellSession> ApiServer::Impl::shell_session_or_404(const std::string& id, httplib::Response& res) {
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) send_error(res, 404, "not_found", "no such shell session: " + id);
    return session;
  }

bool ApiServer::Impl::route_session_workspace(const httplib::Request& req, httplib::Response& res, Workspace* ws, std::string* err) {
    if (find_session_workspace(req.matches[1].str(), ws, err)) return true;
    send_error(res, 404, "not_found", *err);
    return false;
  }

bool ApiServer::Impl::load_session_or_404(Workspace* ws, const std::string& id, Session* session, httplib::Response& res, std::string* err) {
    if (ws->load_session(id, session, err)) return true;
    send_error(res, 404, "not_found", *err);
    return false;
  }

bool ApiServer::Impl::route_session(const httplib::Request& req, httplib::Response& res, Workspace* ws, Session* session, std::string* err) {
    if (!route_session_workspace(req, res, ws, err)) return false;
    return load_session_or_404(ws, req.matches[1].str(), session, res, err);
  }

const ProviderInfo* ApiServer::Impl::route_provider_or_404(const std::string& name, httplib::Response& res) {
    const ProviderInfo* p = config->provider(name);
    if (!p) send_error(res, 404, "not_found", "no provider named '" + name + "'");
    return p;
  }

const ProviderInfo* ApiServer::Impl::body_provider_or_error(const nlohmann::json& body, httplib::Response& res) {
    const std::string provider_name =
        trim(json_string(body, "provider", config->active_provider));
    const ProviderInfo* provider = config->provider(provider_name);
    if (!provider) {
      send_error(res, 400, "unknown_provider", "no provider named '" + provider_name + "'");
      return nullptr;
    }
    if (!provider->has_key()) {
      send_error(res, 409, "no_api_key",
                 "provider '" + provider->name + "' has no api_key configured");
      return nullptr;
    }
    return provider;
  }

nlohmann::json ApiServer::Impl::tool_calls_json(const ChatResult& result) {
    nlohmann::json calls = nlohmann::json::array();
    for (std::size_t i = 0; i < result.tool_calls.size(); ++i) {
      const ToolCall& call = result.tool_calls[i];
      nlohmann::json c = nlohmann::json::object();
      c["id"] = call.id;
      c["name"] = call.name;
      c["arguments"] = call.raw_arguments;
      calls.push_back(c);
    }
    return calls;
  }

std::vector<WorkspaceEntry> ApiServer::Impl::snapshot_entries() {
    std::vector<WorkspaceEntry> entries;
    std::lock_guard<std::mutex> lock(mu);
    for (std::size_t i = 0; i < registry->entries().size(); ++i) {
      entries.push_back(registry->entries()[i]);
    }
    return entries;
  }

bool ApiServer::Impl::workspace_target(const std::string& rel, Workspace* ws, httplib::Response& res, std::string* target, std::string* err, int resolve_code, const char* resolve_tag) {
    if (rel.empty()) {
      send_error(res, 400, "bad_request", "'path' is required");
      return false;
    }
    *target = ws->resolve_path(rel, err);
    if (!target->empty()) return true;
    send_error(res, resolve_code, resolve_tag, *err);
    return false;
  }

bool ApiServer::Impl::require_regular_file(const std::string& target, httplib::Response& res) {
    if (path_is_file(target)) return true;
    send_error(res, 404, "not_found",
               path_exists(target) ? "not a regular file" : "file not found");
    return false;
  }

bool ApiServer::Impl::read_config_yaml(std::string* out, httplib::Response& res) {
    if (read_file(config->path, out)) return true;
    send_error(res, 500, "io_error", "cannot read " + config->path);
    return false;
  }

bool ApiServer::Impl::route_models_body(const httplib::Request& req, httplib::Response& res, nlohmann::json* body, nlohmann::json::const_iterator* it) {
    if (!parse_json_body(req, body, res)) return false;
    *it = body->find("models");
    if (*it == body->end() || !(*it)->is_array()) {
      send_error(res, 400, "bad_request", "'models' must be an array of model objects");
      return false;
    }
    if ((*it)->size() > 512) {
      send_error(res, 400, "too_many_models",
                 "a provider with more than 512 models is not a provider");
      return false;
    }
    return true;
  }

bool ApiServer::Impl::require_turn_id(const std::string& turn_id, httplib::Response& res) {
    if (trajectory_id_is_safe(turn_id)) return true;
    send_error(res, 400, "bad_request", "that is not a turn id");
    return false;
  }

bool ApiServer::Impl::parse_insert_mode_field(const nlohmann::json& body, InsertMode* mode, httplib::Response& res) {
    nlohmann::json::const_iterator it = body.find("insert");
    if (it == body.end() || it->is_null()) return true;
    if (!it->is_string() || !parse_insert_mode(it->get<std::string>(), mode)) {
      send_error(res, 400, "bad_request",
                 "'insert' must be \"after\" (the message waits for the running turn to "
                 "end) or \"now\" (the running turn takes it before its next tool call)");
      return false;
    }
    return true;
  }

bool ApiServer::Impl::open_workspace(const std::string& id, Workspace* out, std::string* err) {
    WorkspaceEntry copy;
    {
      std::lock_guard<std::mutex> lock(mu);
      const WorkspaceEntry* entry = registry->find(id);
      if (!entry) {
        *err = "workspace not found: " + id;
        return false;
      }
      copy = *entry;
    }
    if (out->open(copy, config->settings, err)) return true;

    // The project directory may not be writable (a sandbox, a read-only
    // mount, a deny ACE). The runtime data does not have to live inside the
    // project: the sessions, the log and the memory can live in the tea home,
    // and the workspace is usable all the same. The project files themselves
    // stay read-only for the agent - that is the operating system, not us.
    const std::string fallback = path_join(path_join(config->tea_home, "workspaces"), id);
    const std::string first_err = *err;
    copy.run_dir = fallback;
    if (!out->open(copy, config->settings, err)) {
      *err = first_err + "; the fallback (" + fallback + ") failed too: " + *err;
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(mu);
      registry->set_run_dir(id, fallback);
    }
    LOG_INFO("workspace ", id, ": the project directory is not writable, the runtime data ",
             "lives in ", fallback);
    return true;
  }

void ApiServer::Impl::maybe_gc_history(const Workspace& ws) {
    const Settings& s = ws.settings();
    if (s.history_max_age_days <= 0 && s.history_max_bytes <= 0 &&
        s.history_compress_after_days <= 0) {
      return;   // nobody asked for a cleaner: do not walk the disk
    }
    {
      static std::mutex gc_mu;
      static std::map<std::string, int64_t> gc_last;   // workspace id -> unix seconds
      std::lock_guard<std::mutex> lock(gc_mu);
      const int64_t now = now_ms() / 1000;
      std::map<std::string, int64_t>::iterator it = gc_last.find(ws.id());
      if (it != gc_last.end() && now - it->second < 600) return;
      gc_last[ws.id()] = now;
    }
    HistoryGcLimits limits;
    limits.max_age_days = s.history_max_age_days;
    limits.max_bytes = s.history_max_bytes;
    limits.compress_after_days = s.history_compress_after_days;
    limits.keep_recent = s.history_keep_recent;
    HistoryGcReport report;
    std::string err;
    if (!ws.gc_history(limits, &report, &err)) {
      LOG_WARN("history gc: ", err);
      return;
    }
    if (report.sessions_removed || report.trajectories_removed || report.sessions_compressed ||
        report.trajectories_compressed) {
      LOG_INFO("history gc: freed ", report.freed_bytes, " byte(s) - ", report.sessions_removed,
               " session(s), ", report.trajectories_removed, " trajectory file(s), ",
               report.sessions_compressed + report.trajectories_compressed, " compressed");
    }
    for (std::size_t i = 0; i < report.notes.size(); ++i) {
      LOG_INFO("history gc: ", report.notes[i]);
    }
  }

std::string ApiServer::Impl::default_persona(const Workspace& ws) const {
    const std::string& settings_prompt = ws.settings().system_prompt;
    return trim(settings_prompt.empty() ? config->default_system_prompt() : settings_prompt);
  }

nlohmann::json ApiServer::Impl::system_prompt_info(const Workspace& ws) {
    bool custom = false;
    const std::string content = ws.load_system_prompt(&custom);
    const std::string fallback = default_persona(ws);
    const std::string current = custom ? trim(content) : fallback;

    Agent agent(config, tools);
    Session session;
    session.info.created_at = now_iso8601();
    const std::string effective = agent.build_system_prompt(ws, session);

    nlohmann::json j = nlohmann::json::object();
    j["content"] = content;              // raw override on disk ("" = none)
    j["custom"] = custom;
    j["current_prompt"] = current;       // what the model starts every turn with
    j["source"] = custom ? "workspace"
                         : (ws.settings().system_prompt.empty() ? "builtin" : "settings.yaml");
    j["path"] = ws.system_prompt_file();
    j["relative_path"] = ws.display_path(ws.system_prompt_file());
    j["default_prompt"] = fallback;
    j["default_source"] = ws.settings().system_prompt.empty() ? "builtin" : "settings.yaml";
    j["bytes"] = static_cast<long long>(content.size());
    j["max_bytes"] = static_cast<long long>(ws.system_prompt_max_bytes());
    j["effective_bytes"] = static_cast<long long>(effective.size());
    j["estimated_tokens"] = Agent::estimate_tokens(effective);
    return j;
  }

std::shared_ptr<const Role> ApiServer::Impl::role_for_turn(const Workspace& ws, const std::string& named_in, std::string* err) const {
    const std::string named = trim(named_in);
    const std::string id = named.empty() ? ws.current_role_id() : named;
    if (id.empty()) return nullptr;
    const RoleSet roles = ws.load_roles();
    const Role* role = roles.find(id);
    if (!role) {
      if (!named.empty()) {
        if (err) *err = "no such role in this workspace: " + id;
        return nullptr;
      }
      LOG_WARN("workspace ", ws.id(), ": the role '", id,
               "' does not exist (any more); this turn runs without a role");
      return nullptr;
    }
    return std::make_shared<const Role>(*role);
  }

nlohmann::json ApiServer::Impl::roles_info(const Workspace& ws) {
    const RoleSet roles = ws.load_roles();
    nlohmann::json j = nlohmann::json::object();
    nlohmann::json list = nlohmann::json::array();
    for (std::size_t i = 0; i < roles.all().size(); ++i) list.push_back(roles.all()[i].to_json());
    j["roles"] = list;
    j["errors"] = roles.errors();
    j["dir"] = ws.roles_dir();
    j["relative_dir"] = ws.display_path(ws.roles_dir());
    const std::string current = ws.current_role_id();
    const Role* role = current.empty() ? nullptr : roles.find(current);
    j["current"] = role ? role->to_json() : nlohmann::json();
    j["current_id"] = current;
    j["current_exists"] = role != nullptr;
    // Which roles are files of this workspace (as opposed to the built-in
    // templates that live in the program).
    nlohmann::json files = nlohmann::json::array();
    for (std::size_t i = 0; i < roles.all().size(); ++i) {
      if (ws.role_has_file(roles.all()[i].id)) files.push_back(roles.all()[i].id);
    }
    j["files"] = files;
    return j;
  }

bool ApiServer::Impl::apply_config_yaml(const std::string& yaml_text, const std::string& origin, httplib::Response& res) {
    if (trim(yaml_text).empty()) {
      send_error(res, 400, "bad_request", "the request body is empty; send provider.yaml");
      return false;
    }
    if (yaml_text.size() > 4u * 1024u * 1024u) {
      send_error(res, 413, "too_large", "provider.yaml must be smaller than 4 MB");
      return false;
    }
    // Reject the upload while a turn is running: reloading the config in place
    // would pull the provider out from under the agent thread.
    {
      std::lock_guard<std::mutex> lock(mu);
      for (auto it = turns.begin(); it != turns.end(); ++it) {
        if (it->second && !it->second->finished()) {
          send_error(res, 409, "turn_running",
                     "a chat turn is still running; stop it before replacing the config");
          return false;
        }
      }
    }

    const std::string dir = path_parent(config->path);
    if (!dir.empty() && !make_dirs(dir)) {
      send_error(res, 500, "io_error", "cannot create " + dir);
      return false;
    }
    const std::string probe_path = config->path + ".upload.tmp";
    std::string io_err;
    if (!write_file(probe_path, yaml_text, false, &io_err)) {
      send_error(res, 500, "io_error", "cannot write " + probe_path + ": " + io_err);
      return false;
    }
    AppConfig probe;
    if (!probe.load(probe_path, config->tea_home)) {
      remove_path(probe_path, false, nullptr);
      send_error(res, 400, "invalid_config", probe.error);
      return false;
    }
    if (probe.providers.empty()) {
      remove_path(probe_path, false, nullptr);
      send_error(res, 400, "invalid_config",
                 "the file parsed, but declares no usable provider (needs a `providers:` "
                 "mapping with at least one api_url)");
      return false;
    }
    if (!move_path(probe_path, config->path, &io_err)) {
      remove_path(probe_path, false, nullptr);
      send_error(res, 500, "io_error", "cannot replace " + config->path + ": " + io_err);
      return false;
    }
    restrict_file_permissions(config->path);
    if (!config->load(config->path, config->tea_home)) {
      send_error(res, 500, "reload_failed", config->error);
      return false;
    }
    // The `mcp:` section may have changed with the file: the servers that were
    // running are stopped and the new ones are picked up.
    if (mcp) mcp->configure(config->mcp);
    LOG_INFO("config: provider.yaml replaced (", origin, "; ", config->providers.size(),
             " provider(s), active=", config->active_provider, "/", config->active_model, ")");
    return true;
  }

nlohmann::json ApiServer::Impl::ensure_default_workspace() {
    nlohmann::json out = nlohmann::json::object();
    // `home_dir()` falls back to "." when the environment says nothing about
    // where home is; the cwd is then the best guess there is (`add()` resolves
    // it to an absolute path).
    const std::string home = home_dir();
    if (home.empty() || !path_is_dir(home)) return out;
    std::string err;
    {
      std::lock_guard<std::mutex> lock(mu);
      if (!registry->entries().empty()) return out;  // never touch a real one
      WorkspaceEntry* entry = registry->add(home, std::string(), &err);
      if (!entry) {
        LOG_WARN("workspace: the home directory (", home, ") cannot be used: ", err);
        return out;
      }
      registry->refresh_flags();
      // Materialise .tea_agent_run/ right away, like the CLI does.
      Workspace ws;
      std::string open_err;
      if (!ws.open(*entry, config->settings, &open_err)) {
        LOG_WARN("workspace: ", open_err);
      }
      out = entry->to_json();
    }
    LOG_INFO("workspace: there was none, so the home directory became one: ",
             out["path"].is_string() ? out["path"].get<std::string>() : home);
    return out;
  }

nlohmann::json ApiServer::Impl::destroy_targets() {
    nlohmann::json list = nlohmann::json::array();
    list.push_back({{"kind", "tea_home"},
                    {"path", config->tea_home},
                    {"exists", path_is_dir(config->tea_home)}});
    {
      std::lock_guard<std::mutex> lock(mu);
      for (std::size_t i = 0; i < registry->entries().size(); ++i) {
        const WorkspaceEntry& e = registry->entries()[i];
        const std::string run_dir = path_join(e.path, ".tea_agent_run");
        list.push_back({{"kind", "workspace"},
                        {"workspace_id", e.id},
                        {"workspace", e.name},
                        {"path", run_dir},
                        {"exists", path_is_dir(run_dir)}});
      }
    }
    nlohmann::json j = nlohmann::json::object();
    j["tea_home"] = config->tea_home;
    j["targets"] = list;
    return j;
  }

void ApiServer::Impl::wipe_one(const std::string& path, nlohmann::json* removed, nlohmann::json* skipped, nlohmann::json* failed) {
    if (!is_wipeable_path(path)) {
      failed->push_back({{"path", path}, {"error", "refusing to delete this path"}});
      return;
    }
    if (!path_exists(path)) {
      skipped->push_back(path);
      return;
    }
    std::string err;
    if (remove_path(path, true, &err)) {
      removed->push_back(path);
    } else {
      failed->push_back({{"path", path}, {"error", err}});
    }
  }

nlohmann::json ApiServer::Impl::destroy_all() {
    nlohmann::json removed = nlohmann::json::array();
    nlohmann::json skipped = nlohmann::json::array();
    nlohmann::json failed = nlohmann::json::array();

    // Log files live inside the very directories being deleted. Close them
    // first: Windows refuses to unlink an open file, and on POSIX the space
    // would only come back when the process exits.
    Logger::instance().close_files();

    {
      std::lock_guard<std::mutex> lock(mu);
      for (std::size_t i = 0; i < registry->entries().size(); ++i) {
        wipe_one(path_join(registry->entries()[i].path, ".tea_agent_run"), &removed, &skipped,
                 &failed);
      }
      // The index itself is gone with the tea home; keep the in-memory list in
      // sync so the next request does not resurrect it by saving an entry.
      registry->mutable_entries().clear();
    }
    wipe_one(config->tea_home, &removed, &skipped, &failed);

    // Finished turns still replay from memory; there is nothing left to replay.
    std::vector<std::shared_ptr<ChatTurn>> graveyard;
    {
      std::lock_guard<std::mutex> lock(mu);
      for (auto it = turns.begin(); it != turns.end(); ++it) graveyard.push_back(it->second);
      turns.clear();
    }
    graveyard.clear();  // ~ChatTurn joins its worker; never do that under `mu`

    // Back to "no provider.yaml configured", exactly like a cold start.
    config->load(config->path, config->tea_home);
    config->active_provider.clear();
    config->active_model.clear();
    config->extra_path.clear();

    nlohmann::json j = nlohmann::json::object();
    j["ok"] = failed.empty();
    j["tea_home"] = config->tea_home;
    j["removed"] = removed;
    j["skipped"] = skipped;
    j["failed"] = failed;
    return j;
  }

bool ApiServer::Impl::find_session_workspace(const std::string& session_id, Workspace* out, std::string* err) {
    WorkspaceEntry copy;
    bool found = false;
    {
      std::lock_guard<std::mutex> lock(mu);
      for (std::size_t i = 0; i < registry->entries().size(); ++i) {
        const WorkspaceEntry& e = registry->entries()[i];
        // The runtime data may live outside the project (a read-only project
        // keeps it in the tea home), and the cleaner may have compressed the
        // transcript - both are still this session.
        const std::string run_dir =
            e.run_dir.empty() ? path_join(e.path, ".tea_agent_run") : e.run_dir;
        const std::string file = path_join(path_join(run_dir, "sessions"), session_id + ".json");
        if (path_exists(file) || path_exists(file + ".gz")) {
          copy = e;
          found = true;
          break;
        }
      }
    }
    if (!found) {
      *err = "session not found: " + session_id;
      return false;
    }
    return out->open(copy, config->settings, err);
  }

void ApiServer::Impl::prune_turns_locked(std::vector<std::shared_ptr<ChatTurn>>* graveyard) {
    for (auto it = turns.begin(); it != turns.end();) {
      if (it->second && it->second->finished()) {
        graveyard->push_back(it->second);
        it = turns.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = retired.begin(); it != retired.end();) {
      if (!*it || (*it)->finished()) {
        if (*it) graveyard->push_back(*it);
        it = retired.erase(it);
      } else {
        ++it;
      }
    }
  }

bool ApiServer::Impl::serve_asset(const std::string& relative, httplib::Response& res) {
    // 1. explicit --web-dir override (handy while developing the UI)
    if (!web_dir.empty()) {
      const std::string file = path_join(web_dir, relative);
      if (path_is_file(file)) {
        std::string content;
        bool truncated = false;
        if (read_file(file, &content, 0, &truncated)) {
          const WebAsset* asset = find_embedded_asset(relative);
          res.set_content(content, asset ? asset->mime : "application/octet-stream");
          res.set_header("Cache-Control", "no-store");
          return true;
        }
      }
    }
    // 2. assets embedded at build time
    const WebAsset* asset = find_embedded_asset(relative);
    if (!asset) return false;
    // kAssetData_N is NUL-terminated, so never trust a size that runs past the
    // terminator: a build where they disagree used to append the next asset to
    // app.js, which is a JS syntax error and left the UI stuck on 连接中.
    std::size_t n = asset->size;
    // 但这条兜底只对文本资产成立：png/ico 里本来就有 NUL，strlen 会把它从第一个
    // 0 字节处截断（图标发出去就是半张图）。woff2 字体也一样是二进制（NUL 遍地）⇒
    // font/ 同样豁免。二进制资产的尺寸有构建期的 static_assert 保证，不需要再算一次。
    if (std::strncmp(asset->mime, "image/", 6) != 0 &&
        std::strncmp(asset->mime, "font/", 5) != 0) {
      const std::size_t term = std::strlen(asset->data);
      if (n > term) n = term;
    }
    res.set_content(std::string(asset->data, n), asset->mime);
    res.set_header("Cache-Control", "no-store");
    return true;
  }

}  // namespace tea
