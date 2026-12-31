// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "server.h"

#include "server_internal.h"

#include "mem_tune.h"

namespace tea {

namespace {

// ---------------------------------------------------------------------------
// The port guard
// ---------------------------------------------------------------------------
//
// httplib sets SO_REUSEADDR on its listener, and on Windows that option lets a
// *second* process bind a port that is already being listened on: both listen,
// the kernel hands each new connection to one of them, and what the user sees
// is "the web UI does not save" instead of "the port is taken".
//
// So the port is probed before httplib is allowed to take it: a socket with
// SO_EXCLUSIVEADDRUSE binds it, and if that fails somebody else owns it. The
// instance that does get the port writes <tea_home>/tea_agent.port, so the
// second one can name the holder instead of guessing.

#ifdef _WIN32
typedef SOCKET tea_socket_t;
const tea_socket_t kBadSocket = INVALID_SOCKET;
void close_tea_socket(tea_socket_t s) { ::closesocket(s); }
std::string socket_error_text() {
  return "winsock error " + std::to_string(static_cast<long>(::WSAGetLastError()));
}
#else
typedef int tea_socket_t;
const tea_socket_t kBadSocket = -1;
void close_tea_socket(tea_socket_t s) { ::close(s); }
std::string socket_error_text() { return std::strerror(errno); }
#endif

long current_pid() {
#ifdef _WIN32
  return static_cast<long>(::_getpid());
#else
  return static_cast<long>(::getpid());
#endif
}

bool pid_is_alive(long pid) {
  if (pid <= 0) return false;
#ifdef _WIN32
  HANDLE handle =
      ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
  if (!handle) return ::GetLastError() == ERROR_ACCESS_DENIED;
  DWORD code = 0;
  const bool alive = ::GetExitCodeProcess(handle, &code) && code == STILL_ACTIVE;
  ::CloseHandle(handle);
  return alive;
#else
  if (::kill(static_cast<pid_t>(pid), 0) == 0) return true;
  return errno == EPERM;
#endif
}

std::string port_file_path(const std::string& tea_home) {
  if (tea_home.empty()) return std::string();
  return path_join(tea_home, "tea_agent.port");
}

/// What the instance that holds the port wrote down. An empty object when the
/// file is missing or unreadable.
nlohmann::json read_port_file(const std::string& path) {
  nlohmann::json empty = nlohmann::json::object();
  if (path.empty()) return empty;
  std::string text;
  if (!read_file(path, &text, 64 * 1024)) return empty;
  nlohmann::json j = nlohmann::json::parse(text, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return empty;
  return j;
}

long pid_of(const nlohmann::json& j) {
  if (!j.contains("pid") || !j["pid"].is_number()) return 0;
  return static_cast<long>(j["pid"].get<long long>());
}

/// True when (host, port) can be bound. The socket is closed right away: this
/// is a probe, not the listener - httplib binds it for real a moment later.
bool port_is_free(const std::string& host, int port, std::string* why) {
  struct addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  struct addrinfo* found = nullptr;
  const std::string service = std::to_string(port);
  const char* node = host.empty() ? nullptr : host.c_str();
  if (::getaddrinfo(node, service.c_str(), &hints, &found) != 0 || !found) {
    if (why) *why = "cannot resolve " + host;
    return true;  // let httplib report the real problem
  }
  bool any_tried = false;
  bool any_ok = false;
  std::string os_error;
  for (struct addrinfo* ai = found; ai; ai = ai->ai_next) {
    tea_socket_t fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd == kBadSocket) continue;
    any_tried = true;
#ifdef _WIN32
    const BOOL exclusive = TRUE;
    ::setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                 reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#else
    const int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
                 reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#endif
    if (::bind(fd, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0) {
      any_ok = true;
    } else {
      os_error = socket_error_text();
    }
    close_tea_socket(fd);
    if (any_ok) break;
  }
  ::freeaddrinfo(found);
  if (any_ok || !any_tried) return true;
  if (why) *why = os_error;
  return false;
}

#ifdef _WIN32
/// Is somebody listening on this port right now?
///
/// The exclusive bind cannot answer that: on Windows it also fails when the
/// port only holds the sockets of a crashed instance in TIME_WAIT, and those
/// do not accept connections. A crashed agent therefore looked like a running
/// one - and the restart after a crash was refused. So the two questions are
/// asked separately: the exclusive bind says "the port may not be taken", and
/// a connect says "somebody is there".
bool port_has_listener(int port) {
  struct addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* found = nullptr;
  const std::string service = std::to_string(port);
  if (::getaddrinfo("127.0.0.1", service.c_str(), &hints, &found) != 0 || !found) {
    return false;
  }
  bool listening = false;
  for (struct addrinfo* ai = found; ai; ai = ai->ai_next) {
    tea_socket_t fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd == kBadSocket) continue;
    u_long nonblock = 1;
    ::ioctlsocket(fd, FIONBIO, &nonblock);
    const int rc = ::connect(fd, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
    if (rc == 0) {
      listening = true;
    } else {
      const int err = ::WSAGetLastError();
      if (err == WSAEWOULDBLOCK) {
        fd_set writable;
        FD_ZERO(&writable);
        FD_SET(fd, &writable);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 300000;      // a local answer is instant; a filtered one is not
        const int sel = ::select(0, NULL, &writable, NULL, &tv);
        if (sel > 0) {
          int so_error = 0;
          int len = sizeof(so_error);
          if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &len) == 0
              && so_error == 0) {
            listening = true;
          }
        } else if (sel == 0) {
          listening = true;       // no answer: assume the worst
        }
      } else if (err != WSAECONNREFUSED) {
        listening = true;         // unknown: assume the worst
      }
    }
    close_tea_socket(fd);
    if (listening) break;
  }
  ::freeaddrinfo(found);
  return listening;
}
#else
/// On POSIX the probe binds with SO_REUSEADDR, exactly like httplib does, so
/// it already fails only when another socket is listening on the port.
inline bool port_has_listener(int port) {
  (void)port;
  return false;
}
#endif

/// Record who is serving this port, so the next instance can say it.
void write_port_file(const std::string& path, const std::string& host, int port) {
  if (path.empty()) return;
  nlohmann::json j = nlohmann::json::object();
  j["pid"] = current_pid();
  j["port"] = port;
  j["host"] = host;
  j["version"] = std::string(version_string());
  j["since"] = now_iso8601();
  std::string err;
  if (!write_file_atomic(path, j.dump(2) + "\n", &err)) {
    LOG_WARN("port: cannot write ", path, ": ", err);
  }
}

/// Remove the record when this process wrote it. Two instances with one tea
/// home must not delete each other's file.
void remove_port_file(const std::string& path) {
  if (path.empty()) return;
  const nlohmann::json j = read_port_file(path);
  if (pid_of(j) != current_pid()) return;
  std::string err;
  remove_path(path, false, &err);
}

}  // namespace

std::vector<std::string> reachable_urls(const std::string& bind_host, int port) {
  std::vector<std::string> urls;
  const std::string port_text = std::to_string(port);
  const std::string host = bind_host.empty() ? std::string("127.0.0.1") : bind_host;
  const bool wildcard = host == "0.0.0.0" || host == "::" || host == "[::]" || host == "*";
  if (!wildcard) {
    // An explicit bind address is exactly what a browser has to type (an IPv6
    // literal needs brackets in a URL).
    const bool ipv6 = host.find(':') != std::string::npos;
    urls.push_back("http://" + (ipv6 ? "[" + host + "]" : host) + ":" + port_text);
    return urls;
  }
  // Wildcard: every interface is bound, so the useful answer is this machine's
  // address on the LAN, not the loopback the banner used to print. Loopback is
  // still listed last, because it is the one that always works.
  const std::vector<std::string> addresses = local_ipv4_addresses();
  for (std::size_t i = 0; i < addresses.size(); ++i) {
    urls.push_back("http://" + addresses[i] + ":" + port_text);
  }
  urls.push_back("http://127.0.0.1:" + port_text);
  return urls;
}

// ---------------------------------------------------------------------------
// Recovery: what the records say about the turns that did not end normally
// ---------------------------------------------------------------------------
//
// The handle of a turn is the audit id: `GET /api/turns/<id>` and the
// trajectory of that turn are the same string. The promise used to break the
// moment the process went away - the handle lived in memory only, so a
// caller that came back after a restart was told "no turn with this id is
// known", even though the trajectory of that very turn was sitting on the
// disk.
//
// The scan below reads the trajectory files and keeps what they say. A turn
// that was cut off (the process went away while it was working) and a turn
// that failed (the provider gave up) are what the recovery list is made of;
// the ones that ended normally are kept too, so their handle still answers.

void ApiServer::Impl::scan_recovery(bool refresh) {
  {
    std::lock_guard<std::mutex> lock(mu);
    if (recovery_scanned && !refresh) return;
  }
  {
    // One scan at a time: the second one would read the same files again.
    std::unique_lock<std::mutex> lock(recovery_mu);
    while (recovery_running) recovery_cv.wait(lock);
    if (recovery_scanned && !refresh) return;
    recovery_running = true;
  }

  std::vector<WorkspaceEntry> entries = snapshot_entries();

  std::map<std::string, RecoveredTurn> found;
  std::size_t budget = kRecoveryScanBytes;
  for (std::size_t i = 0; i < entries.size() && budget > 0; ++i) {
    if (entries[i].path.empty() || !path_is_dir(entries[i].path)) continue;
    Workspace ws;
    std::string err;
    if (!ws.open(entries[i], config->settings, &err)) continue;
    const std::string dir = path_join(ws.run_dir(), "trajectories");
    std::vector<DirEntryInfo> files;
    if (!list_directory(dir, &files, &err)) continue;
    // The newest files first: a turn that was cut off is a recent one.
    std::sort(files.begin(), files.end(),
              [](const DirEntryInfo& a, const DirEntryInfo& b) { return a.mtime > b.mtime; });
    std::size_t taken = 0;
    for (std::size_t k = 0; k < files.size() && taken < kRecoveryScanFiles; ++k) {
      if (files[k].is_dir) continue;
      const std::string ext = path_extension(files[k].name);
      if (ext != ".jsonl" && ext != ".gz") continue;
      ++taken;
      if (files[k].size > budget) continue;
      budget -= files[k].size;
      std::vector<RecoveredTurn> turns;
      if (!read_trajectory_states(files[k].path, ws.id(), &turns, &err)) continue;
      for (std::size_t t = 0; t < turns.size(); ++t) {
        const RecoveredTurn& turn = turns[t];
        if (turn.turn_id.empty()) continue;
        found[turn.turn_id] = turn;
      }
    }
  }

  std::size_t abnormal = 0;
  for (std::map<std::string, RecoveredTurn>::const_iterator it = found.begin();
       it != found.end(); ++it) {
    if (it->second.abnormal()) ++abnormal;
  }
  {
    std::lock_guard<std::mutex> lock(mu);
    recovered_turns.swap(found);
    recovery_scanned = true;
  }
  {
    std::lock_guard<std::mutex> lock(recovery_mu);
    recovery_running = false;
    recovery_cv.notify_all();
  }
  if (abnormal > 0) {
    LOG_INFO("recovery: ", abnormal, " turn(s) did not end normally; the records know what "
             "happened to them");
  }
  // The scan parsed trajectory files (up to kRecoveryScanBytes) on this
  // thread: the parsed trees are gone, release their pages.
  memory_release_free();
}

bool ApiServer::Impl::find_recovered_turn(const std::string& turn_id, RecoveredTurn* out) {
  scan_recovery(false);
  std::lock_guard<std::mutex> lock(mu);
  std::map<std::string, RecoveredTurn>::const_iterator it = recovered_turns.find(turn_id);
  if (it == recovered_turns.end()) return false;
  // Only the turns that did **not** end normally are answered from the
  // records. A turn that ended normally was "dropped after it finished" -
  // and its answer is not in the audit trail (it is in the session
  // transcript), so answering "done" with an empty result would be worse
  // than not answering at all.
  if (!it->second.abnormal()) return false;
  *out = it->second;
  return true;
}

bool ApiServer::Impl::recover_session_state(const std::string& session_id,
                                            nlohmann::json* out) {
  Workspace ws;
  std::string err;
  if (!find_session_workspace(session_id, &ws, &err)) return false;
  // The fingerprint of the two files the answer comes from. While they do not
  // change, the answer does not either - and the trajectory file can be
  // megabytes, so reading it every couple of seconds (the UI does) is worth
  // avoiding.
  const std::string traj = trajectory_file_path(ws.run_dir(), session_id);
  const std::string sess = path_join(ws.sessions_dir(), session_id + ".json");
  const std::string stamp = file_stamp(traj) + "|" + file_stamp(sess) + "|" +
                            file_stamp(sess + ".gz");
  {
    std::lock_guard<std::mutex> lock(mu);
    std::map<std::string, SessionRecovery>::const_iterator it =
        session_recovery.find(session_id);
    if (it != session_recovery.end() && it->second.stamp == stamp) {
      if (it->second.value.is_null()) return false;
      *out = it->second.value;
      return true;
    }
  }
  RecoveredTurn turn;
  const bool recovered = recover_session(ws, session_id, &turn, &err);
  nlohmann::json value;
  if (recovered) value = turn.to_json();
  {
    std::lock_guard<std::mutex> lock(mu);
    SessionRecovery& entry = session_recovery[session_id];
    entry.stamp = stamp;
    entry.value = value;
  }
  if (!recovered) return false;
  *out = value;
  return true;
}

bool ApiServer::Impl::run_web_tools(ChatRequest* req, ChatResult* result,
                                   const ProviderInfo* provider, const ModelInfo* model_info,
                                   bool echo_reasoning, int* web_calls, nlohmann::json* trail,
                                   bool enabled) {
  // The caller did not ask for the web tools: nothing is executed. This check
  // lives here, not at the call site, because the streaming route calls it
  // from a lambda that runs after the route handler returned.
  if (!enabled) return false;
  if (!req || !result || !result->ok || result->tool_calls.empty()) return false;
  // A call to anything but a web tool belongs to the caller.
  for (std::size_t i = 0; i < result->tool_calls.size(); ++i) {
    if (!ToolRegistry::is_web_tool(result->tool_calls[i].name)) return false;
  }
  // The assistant's message (with the tool calls) goes back to the model.
  Message assistant;
  assistant.role = "assistant";
  assistant.content = result->content;
  assistant.reasoning = result->reasoning;
  assistant.tool_calls = result->tool_calls;
  req->messages.push_back(assistant.to_wire(echo_reasoning));

  ToolContext ctx;
  ctx.config = config;
  ctx.provider = provider;
  ctx.model = model_info;
  ctx.web_tool_calls = web_calls;
  for (std::size_t i = 0; i < result->tool_calls.size(); ++i) {
    const ToolCall& call = result->tool_calls[i];
    nlohmann::json args = call.arguments;
    if (!call.raw_arguments.empty()) {
      try {
        args = nlohmann::json::parse(call.raw_arguments);
      } catch (const std::exception& e) {
        // A malformed argument object is reported to the model, not to the
        // caller: the model is the one who has to fix it.
        args = nlohmann::json::object();
        args["__invalid_arguments__"] = e.what();
      }
    }
    const int64_t started = now_ms();
    const ToolResult tr = tools->execute(call.name, args, ctx);
    Message tool_message;
    tool_message.role = "tool";
    tool_message.tool_call_id = call.id;
    tool_message.name = call.name;
    tool_message.content = tr.output;
    req->messages.push_back(tool_message.to_wire(false));

    if (trail) {
      nlohmann::json entry = nlohmann::json::object();
      entry["tool"] = call.name;
      entry["ok"] = tr.ok;
      entry["elapsed_ms"] = now_ms() - started;
      entry["arguments"] = args;
      entry["output"] = tr.output;
      trail->push_back(entry);
    }
  }
  return true;
}

/// What happens before the router runs: the request gets its id, and the
/// path a machine-to-machine caller used to have its own copy of is answered
/// with a pointer to the ordinary routes.
///
/// Both live in one function because cpp-httplib has a single pre-routing
/// hook: a second registration would silently replace the first (and the
/// request id would quietly stop being set).
httplib::Server::HandlerResponse ApiServer::Impl::pre_route(const httplib::Request& req,
                                                             httplib::Response& res) {
  // Every answer carries the id of the request that caused it: the caller's
  // own if it sent a sane one, a fresh one otherwise. The id sits on the
  // response, so a handler that needs it (the one that starts a turn, for
  // example) reads the very same one back - that is what ties a call, the
  // turn it started and the log lines in between together.
  res.set_header(kRequestIdHeader, request_id_of(req));

  // Who answered, and the chain so far. Every response says both, so a caller
  // that drives another instance can put the chain in its next request without
  // asking anybody first.
  res.set_header(kA2InstanceHeader, tea::a2_instance_id());
  res.set_header(kA2ChainHeader, request_chain_with_self(req));

  // A request that has already been served by this instance is a loop: A -> A,
  // or A -> B -> A. It is refused here, before the router runs, because running
  // it is exactly the expensive part: the model starts a turn, that turn drives
  // another a2, and every hop holds an SSE connection until the whole thing
  // unwinds (measured: 128 such connections make every ordinary API call time
  // out). The chain travels in a header and survives any number of hops, so a
  // loop is recognised at the first request that closes it.
  const std::vector<std::string> hops = chain_hops(req.get_header_value(kA2ChainHeader));
  for (std::size_t i = 0; i < hops.size(); ++i) {
    if (hops[i] != tea::a2_instance_id()) continue;
    send_error(res, 409, "loop_detected",
               "this request has already been here: '" + tea::a2_instance_id() +
                   "' is in its X-A2-Chain, so serving it would drive this instance from "
                   "inside its own turn. The chain is: " + trim(req.get_header_value(kA2ChainHeader)));
    return httplib::Server::HandlerResponse::Handled;
  }
  if (hops.size() >= kMaxChainDepth) {
    send_error(res, 409, "loop_detected",
               "the X-A2-Chain of this request already names " + std::to_string(hops.size()) +
                   " tea_a2 instances; that is not a cascade any more. Forgetting the header "
                   "on one hop is the usual cause, and it makes the chain start over.");
    return httplib::Server::HandlerResponse::Handled;
  }

  // The peer channel is gone. /api/peer/<route> used to be a token-guarded
  // mirror of a handful of ordinary routes; a machine-to-machine caller now
  // uses the ordinary routes themselves and names the conversation with
  // ?s=<session_id>. The path is still answered - with a 404 that says where
  // it went - so a script written against the old build learns what to do
  // instead of guessing.
  const std::string peer_prefix = "/api/peer";
  if (req.path.compare(0, peer_prefix.size(), peer_prefix) == 0 &&
      (req.path.size() == peer_prefix.size() || req.path[peer_prefix.size()] == '/')) {
    send_error(res, 404, "not_found",
               "the peer channel is gone: use the ordinary routes (POST /api/chat, "
               "POST /api/chat/stop, GET /api/status, POST /api/exec) and name the "
               "conversation with ?s=<session_id>");
    return httplib::Server::HandlerResponse::Handled;
  }
  return httplib::Server::HandlerResponse::Unhandled;
}

// ---------------------------------------------------------------------------
// Starting a turn
// ---------------------------------------------------------------------------

std::shared_ptr<ChatTurn> ApiServer::Impl::launch_turn(const TurnSpec& spec, TurnError* err) {
  auto fail = [&](int status, const std::string& code, const std::string& message) {
    if (err) {
      err->status = status;
      err->code = code;
      err->message = message;
    }
    return std::shared_ptr<ChatTurn>();
  };

  // The ceiling on the turns this server carries. A turn that cannot be
  // started is refused with a reason, not silently dropped.
  {
    const int active = active_turn_count();
    if (active >= max_active_turns()) {
      return fail(429, "too_many_turns",
                  "this server is already running " + std::to_string(active) + " turns (limit " +
                      std::to_string(max_active_turns()) +
                      "); wait for one to finish or stop it first");
    }
  }

  auto turn = std::make_shared<ChatTurn>();
  turn->started_at = now_iso8601();
  turn->started_ms = now_ms();
  // The handle: the caller gets it back (202) and can ask how the turn went
  // later, long after the connection is gone. The trajectory uses the same
  // id, so the audit trail of this turn is at /api/turns/<handle>/trajectory.
  turn->turn_id = make_id("t_");
  // The id of this request: it goes on every frame of the turn.
  turn->request_id = spec.request_id;

  std::string e;
  if (!open_workspace(spec.workspace_id, &turn->workspace, &e)) {
    return fail(404, "not_found", e);
  }
  turn->workspace_id = turn->workspace.id();
  // The workspace was used: remember when, so the list of workspaces can be
  // ordered by "most recently used" (the one you just worked in comes
  // first). It is a small write (the index), once per turn.
  registry->touch(turn->workspace_id);

  // The stage profile of this turn. It is resolved here, before the worker
  // starts, and frozen into the turn: switching the role applies to the
  // next turn, so a running turn never changes its own rules.
  std::shared_ptr<const Role> role;
  if (!spec.skip_role) {
    std::string role_err;
    role = role_for_turn(turn->workspace, spec.role_id, &role_err);
    if (!role_err.empty()) return fail(400, "bad_request", role_err);
  }
  if (role) LOG_INFO("chat: the turn runs under the role '", role->id, "'");

  // The role tightens the turn; it never widens it. The caller's own choice
  // wins where the two disagree (the caller is the more specific one), the
  // role decides where the caller said nothing.
  std::string provider = spec.provider;
  std::string model = spec.model;
  std::vector<std::string> allowed_tools = spec.tools;
  bool tools_given = spec.tools_given;
  TurnBudget budget = spec.budget;
  if (role) {
    if (provider.empty() && !role->provider.empty()) provider = role->provider;
    if (model.empty() && !role->model.empty()) model = role->model;
    if (!role->tools.empty()) {
      std::vector<std::string> narrowed;
      if (tools_given) {
        for (std::size_t i = 0; i < allowed_tools.size(); ++i) {
          for (std::size_t k = 0; k < role->tools.size(); ++k) {
            if (allowed_tools[i] == role->tools[k]) {
              narrowed.push_back(allowed_tools[i]);
              break;
            }
          }
        }
      } else {
        narrowed = role->tools;
      }
      allowed_tools = narrowed;
      tools_given = true;
    }
    if (role->limits.any()) budget = role->limits.tightened_by(budget);
  }

  // The session this turn belongs to. An unknown session id simply starts a
  // fresh conversation.
  if (!spec.session_id.empty()) {
    turn->workspace.load_session(spec.session_id, &turn->session, nullptr);
  }
  if (turn->session.info.id.empty()) {
    Session created;
    if (!turn->workspace.create_session(spec.session_title, &created, &e)) {
      return fail(500, "session_error", e);
    }
    turn->session = created;
  } else if (!spec.session_title.empty() && turn->session.info.title != spec.session_title) {
    // An explicit title names the session the caller is forwarding a task
    // into, even when it addressed an existing (idle) session by id.
    turn->session.info.title = spec.session_title;
  }
  turn->session_id = turn->session.info.id;
  // Where the audit trail of this turn will be written: the status reports
  // the files it changed, and it reads them from there.
  turn->trajectory_path = trajectory_file_path(turn->workspace.run_dir(), turn->session_id);

  // ---- image attachments ------------------------------------------------
  std::vector<ImageAttachment> images;
  {
    const std::size_t count = spec.image_payloads.size();
    if (count > 0) {
      const std::string artifacts = turn->workspace.artifacts_dir();
      if (!make_dirs(artifacts)) {
        return fail(500, "io_error", "cannot create " + artifacts);
      }
      for (std::size_t i = 0; i < count; ++i) {
        std::string bytes;
        std::string decode_err;
        if (!decode_image_payload(spec.image_payloads[i], &bytes, &decode_err)) {
          return fail(400, "bad_image",
                      "image " + std::to_string(i + 1) + ": " + decode_err);
        }
        if (bytes.size() > kMaxImageBytes) {
          return fail(413, "image_too_large",
                      "image " + std::to_string(i + 1) + " is " + human_size(bytes.size()) +
                          "; the limit is " + human_size(kMaxImageBytes));
        }
        const char* mime = sniff_image_mime(bytes);
        if (!mime) {
          return fail(400, "bad_image",
                      "image " + std::to_string(i + 1) +
                          " is not a PNG, JPEG, GIF or WebP (identified by content, not by name)");
        }
        // Stored by the fingerprint of its bytes: the same picture is stored
        // once, and the fingerprint is how the memory layers point at it.
        std::string stored_path;
        std::string stored_sha;
        int stored_width = 0;
        int stored_height = 0;
        std::string io_err;
        if (!turn->workspace.store_picture("", bytes, mime, &stored_path, &stored_sha,
                                            &stored_width, &stored_height, &io_err)) {
          return fail(500, "io_error", "cannot store the image: " + io_err);
        }
        ImageAttachment att;
        att.mime = mime;
        // Workspace-relative, so the session file stays portable and the /raw
        // route can serve it back to the UI.
        att.path = stored_path;
        att.sha256 = stored_sha;
        att.width = stored_width;
        att.height = stored_height;
        att.bytes = static_cast<long long>(bytes.size());
        images.push_back(att);
      }
      LOG_INFO("chat: ", images.size(), " image attachment(s) stored under ", artifacts);
    }
  }

  // The queue of the session: the messages that are waiting for a turn.
  {
    std::lock_guard<std::mutex> lock(mu);
    turn->queue = queue_for_locked(turn->session_id);
  }

  // What this turn was asked to do. The hand-over to the next turn copies it.
  TurnSpec turn_spec = spec;
  turn_spec.workspace_id = turn->workspace_id;
  turn_spec.session_id = turn->session_id;
  turn_spec.provider = provider;
  turn_spec.model = model;
  turn_spec.tools = allowed_tools;
  turn_spec.tools_given = tools_given;
  turn_spec.budget = budget;
  turn_spec.role = role;
  turn_spec.image_payloads.clear();
  turn->spec = std::make_shared<const TurnSpec>(turn_spec);
  {
    std::lock_guard<std::mutex> lock(mu);
    session_specs[turn->session_id] = turn->spec;
  }

  // ---- register and run -------------------------------------------------
  std::vector<std::shared_ptr<ChatTurn>> graveyard;
  {
    std::lock_guard<std::mutex> lock(mu);
    prune_turns_locked(&graveyard);
    auto it = turns.find(turn->session_id);
    if (it != turns.end() && it->second) {
      // A turn that is still running on this id was either queued into
      // (the default) or interrupted and waited for. The one exception is the
      // hand-over: that turn is done and is on its way out.
      if (!it->second->finished() && !it->second->handing_over.load()) {
        LOG_WARN("chat: replacing a still-running turn on session ", turn->session_id,
                 " without an explicit interrupt");
        it->second->cancel.store(true);
        retired.push_back(it->second);  // destroyed after the lock is released
      }
      turns.erase(it);
    }
    turns[turn->session_id] = turn;
    // The handle index: the turn stays queryable by its id after it finished,
    // so a caller that walked away can still ask how it went.
    turns_by_id[turn->turn_id] = turn;
    turn_handles.push_back(turn->turn_id);
    prune_handles_locked(&graveyard);
  }
  // Joining a finished worker is immediate; doing it here keeps `mu` free.
  graveyard.clear();

  AppConfig* cfg = config;
  ToolRegistry* reg = tools;
  std::shared_ptr<const TurnSpec> turn_spec_ptr = turn->spec;
  turn->worker = std::thread([this, turn, cfg, reg, turn_spec_ptr, images]() {
    Agent agent(cfg, reg);
    TurnOptions options;
    options.provider = turn_spec_ptr->provider;
    options.model = turn_spec_ptr->model;
    options.stream = true;
    options.queue = turn->queue.get();
    options.system_prompt = turn_spec_ptr->system_prompt;
    options.tools = turn_spec_ptr->tools;
    options.tools_given = turn_spec_ptr->tools_given;
    options.role = turn_spec_ptr->role;
    options.task_id = turn_spec_ptr->task_id;
    options.task_context = turn_spec_ptr->task_context;
    options.allow_paths = turn_spec_ptr->allow_paths;
    options.exec_policy = turn_spec_ptr->exec_policy;
    options.budget = turn_spec_ptr->budget;
    // The approval gate: the rules travel with the turn; the gate holds the
    // action at the turn's handle until a person answers.
    options.approval_policy = turn_spec_ptr->approval_policy;
    if (options.approval_policy.enforces()) {
      options.approval_gate = [turn](const ApprovalRequest& request) {
        return turn->await_approval(request);
      };
    }
    options.knob_overrides = turn_spec_ptr->knob_overrides;
    // The audit trail is written under the handle's id, so one string
    // identifies this turn everywhere.
    options.turn_id = turn->turn_id;
    options.queue_id = turn_spec_ptr->queue_id;
    options.a2_chain = turn_spec_ptr->a2_chain;
    EventEmitter emit = [turn](const nlohmann::json& event) {
      turn->observe_event(event);
      turn->emit_event(event);
    };
    try {
      agent.run_turn(turn->workspace, &turn->session, turn_spec_ptr->message, images, options,
                     emit, &turn->cancel);
    } catch (const std::exception& e) {
      nlohmann::json event = nlohmann::json::object();
      event["type"] = "error";
      event["message"] = std::string("agent crashed: ") + e.what();
      turn->emit_event(event);
    }
    // The turn is over: the history it left behind is what the cleaner
    // gets to look at.
    maybe_gc_history(turn->workspace);
    // The queue belongs to the session, not to this turn. What happens to the
    // messages in it depends on how this turn ended:
    //   * the user stopped it -> they go back to the caller (the browser puts
    //     them into the composer), and nothing starts by itself;
    //   * the turn ended by itself -> the next message starts a turn of its
    //     own (the hand-over).
    if (turn->cancel.load()) {
      std::vector<QueuedPrompt> leftover;
      if (turn->queue) leftover = turn->queue->drain();
      if (!leftover.empty()) {
        nlohmann::json items = nlohmann::json::array();
        for (std::size_t i = 0; i < leftover.size(); ++i) {
          nlohmann::json item = nlohmann::json::object();
          item["id"] = leftover[i].id;
          item["content"] = leftover[i].text;
          item["created_at"] = leftover[i].created_at;
          item["insert"] = insert_mode_name(leftover[i].mode);
          items.push_back(item);
        }
        nlohmann::json event = nlohmann::json::object();
        event["type"] = "queue_unconsumed";
        event["items"] = items;
        turn->emit_event(event);
        LOG_INFO("queue: ", leftover.size(),
                 " queued message(s) handed back (the turn was stopped)");
      }
    } else if (turn->queue) {
      // A message that asked to be inserted *now* but was not adopted (the
      // turn ended first) waits for the next turn like any other message.
      turn->queue->downgrade_now();
    }
    // The hand-over: the next message starts a turn of its own. It happens
    // before the close, so the client learns about it on this stream.
    start_next_queued_turn(turn->session_id, turn);
    turn->close();
    // The turn is over: whoever asked to be told gets the answer now, not
    // when it starts. The nightly journal round writes its accounting here.
    if (turn_spec_ptr->on_complete) {
      nlohmann::json summary = turn->handle_json(false);
      try {
        turn_spec_ptr->on_complete(summary);
      } catch (const std::exception& e) {
        LOG_WARN("chat: the turn's completion callback failed: ", e.what());
      }
    }
    // A message that arrived while the turn was winding down would otherwise
    // sit in the queue with nobody to run it.
    start_queued_turn_if_idle(turn->session_id);
    // A session whose queue is empty and has no turn running does not need one
    // any more. (Not while a turn runs: that turn adopts from this very
    // queue, and a second queue object would hide the messages from it.)
    {
      std::lock_guard<std::mutex> lock(mu);
      drop_empty_queue_locked(turn->session_id);
    }
    // The turn's messages, prompts and tool outputs are done with: return
    // the heap pages this worker thread is holding to the OS.
    memory_release_free();
  });

  return turn;
}

std::shared_ptr<ChatTurn> ApiServer::Impl::start_next_queued_turn(
    const std::string& session_id, const std::shared_ptr<ChatTurn>& previous) {
  // One hand-over at a time: two of them would start two turns for one
  // session.
  std::lock_guard<std::mutex> handover_lock(handover_mu);

  // The turn this one follows: it carries the spec to copy.
  std::shared_ptr<const TurnSpec> base;
  {
    std::lock_guard<std::mutex> lock(mu);
    auto it = session_specs.find(session_id);
    if (it != session_specs.end()) base = it->second;
  }
  if (!base && previous) base = previous->spec;
  if (!base) return nullptr;

  // The oldest waiting message becomes the next turn.
  std::shared_ptr<InsertQueue> queue = session_queue(session_id);
  if (!queue) return nullptr;
  QueuedPrompt next;
  if (!queue->pop_next(&next)) return nullptr;

  TurnSpec spec = *base;
  spec.message = next.text;
  spec.queue_id = next.id;
  // The role of the workspace applies to the next turn: switching the role
  // while a turn was running was meant for the turn that follows it.
  spec.role_id.clear();
  spec.role.reset();
  // The same for the model: a message that named one (the UI's model menu
  // sends it with every message) runs on it. Without this the hand-over
  // copied the previous turn's model and the queued message answered with a
  // model nobody asked for. A message that named none keeps the session's.
  if (!next.provider.empty()) spec.provider = next.provider;
  if (!next.model.empty()) spec.model = next.model;
  // The thinking level, likewise: the message named one, so that turn thinks
  // with it. A message that named none leaves the model's own configuration
  // in charge - the previous turn's override was that turn's business, not
  // this message's.
  spec.knob_overrides.erase("reasoning_effort");
  if (next.reasoning_effort_given) spec.knob_overrides["reasoning_effort"] = next.reasoning_effort;
  spec.image_payloads.clear();
  spec.request_id.clear();
  // The hand-over is a different turn: the round's accounting belongs to
  // the round, not to whatever comes after it on the same session.
  spec.on_complete = nullptr;

  if (previous) previous->handing_over.store(true);
  TurnError err;
  std::shared_ptr<ChatTurn> next_turn = launch_turn(spec, &err);
  if (!next_turn) {
    if (previous) previous->handing_over.store(false);
    // The message could not start a turn: put it back, it still waits.
    queue->push_front(next);
    LOG_WARN("chat: cannot start the next turn for session ", session_id, ": ", err.message);
    if (previous) {
      nlohmann::json event = nlohmann::json::object();
      event["type"] = "queue_dropped";
      event["id"] = next.id;
      event["reason"] = err.message;
      previous->emit_event(event);
    }
    return nullptr;
  }

  if (previous) {
    // Tell the client on the old stream: the next turn is on its way, and this
    // is the message it was started for.
    nlohmann::json event = nlohmann::json::object();
    event["type"] = "turn_handover";
    event["next_turn_id"] = next_turn->turn_id;
    event["queue_id"] = next.id;
    event["session_id"] = session_id;
    event["remaining"] = static_cast<int>(queue->size());
    previous->emit_event(event);
    LOG_INFO("chat: handed session ", session_id, " over to turn ", next_turn->turn_id,
             " (queued message ", next.id, ")");
  } else {
    LOG_INFO("chat: started turn ", next_turn->turn_id, " for the queued message ", next.id,
             " of session ", session_id);
  }
  return next_turn;
}

void ApiServer::Impl::start_queued_turn_if_idle(const std::string& session_id) {
  std::shared_ptr<ChatTurn> running = find_turn(session_id);
  if (running && !running->finished()) return;
  std::shared_ptr<InsertQueue> queue = session_queue(session_id);
  if (!queue || queue->empty()) return;
  start_next_queued_turn(session_id, nullptr);
}

// ---------------------------------------------------------------------------
// The nightly journal round (docs/memory-design.md R1).
//
// The round is a turn like any other: the agent is asked to write the day
// down, and it writes the page with its file tools. It runs in the
// background of the server, because nobody is there at 23:00 to press a
// button - the point of the round is that the day gets written down even
// when the person has already gone to bed.
//
// It costs one model call per workspace that was used that day, so a
// workspace nobody touched is not given a round: there is no day to write
// down. The hour is a setting (23 by default, -1 switches the round off).
// ---------------------------------------------------------------------------

/// Is the day's page there? Two places can hold it: the journal layer's
/// directory (where the memory layers read it) and the path the round is
/// told to write (.tea_agent_run/journal/<day>.md under the workspace root).
/// Both are checked - and the page counts whoever wrote it: the sessions of
/// the day write it as they go, and what matters is that the day's record
/// exists.
bool journal_day_page_exists(const std::string& journal_dir, const std::string& root,
                              const std::string& day) {
  if (path_exists(path_join(journal_dir, day + ".md"))) return true;
  if (root.empty()) return false;
  const std::string alt = path_join(path_join(path_join(root, ".tea_agent_run"), "journal"),
                                    day + ".md");
  return path_exists(alt);
}

// How many times the nightly round may try one day. The first round is
// the round; the second is the retry for a round that was cut off and left
// no page. A day that fails twice is a day the machine could not write down -
// it is reported, not retried for ever.
constexpr int kNightlyMaxAttempts = 2;

// The nightly round's ceiling in model rounds (iterations): 100. The prompt
// states the same number before the model starts, and the turn's budget uses
// it - one constant so the declaration and the ceiling cannot drift apart.
constexpr int kNightlyMaxIterations = 100;

// The nightly round's ceiling in wall-clock time: 15 minutes. The prompt
// states it as well, for the same reason as the round count above: a limit
// the model was never told about is a limit it cannot respect on purpose.
constexpr int kNightlyMaxWallMs = 15 * 60 * 1000;

int ApiServer::Impl::journal_nightly_attempts(const std::string& workspace_id,
                                              const std::string& day,
                                              const NightlyJournalState& state) {
  int attempts = 0;
  if (state.date == day) attempts = state.attempts;
  std::lock_guard<std::mutex> lock(journal_mu);
  // The record is the truth - unless it could not be written, in which case
  // this process is the only one that knows what the day had.
  if (journal_record_broken.count(workspace_id) == 0) return attempts;
  auto fired = journal_fired.find(workspace_id);
  if (fired == journal_fired.end()) return attempts;
  if (fired->second.day != day) return attempts;
  return std::max(attempts, fired->second.attempts);
}

bool ApiServer::Impl::journal_nightly_record(const std::string& workspace_id,
                                             const std::string& run_dir,
                                             const NightlyJournalState& state) {
  const bool ok = Workspace::journal_nightly_mark_at(run_dir, state);
  std::lock_guard<std::mutex> lock(journal_mu);
  if (ok) {
    journal_record_broken.erase(workspace_id);
  } else {
    journal_record_broken.insert(workspace_id);
  }
  return ok;
}

void ApiServer::Impl::journal_nightly_loop() {
  while (true) {
    // The check comes before the wait: a machine that was off when the hour
    // came back on writes the day down as soon as it is up - the round is
    // about the day, not about the minute it was supposed to start.
    if (!draining.load()) {
      try {
        journal_nightly_check();
      } catch (const std::exception& e) {
        LOG_WARN("journal: the nightly round failed: ", e.what());
      }
    }
    {
      std::unique_lock<std::mutex> lock(journal_mu);
      if (journal_cv.wait_for(lock, std::chrono::seconds(60),
                              [this] { return journal_stop; })) {
        break;
      }
    }
  }
}

int ApiServer::Impl::journal_nightly_hour_for(const WorkspaceEntry& entry) const {
  Settings effective = config->settings;
  const std::string run_dir =
      entry.run_dir.empty() ? path_join(entry.path, ".tea_agent_run") : entry.run_dir;
  std::string err;
  if (!apply_settings_yaml(&effective, path_join(run_dir, "settings.yaml"), &err)) {
    // No file (or a broken one): the machine's setting stands (apply_settings_yaml
    // leaves `effective` untouched on failure).
  }
  // Off unless switched on (journal_nightly_enabled, default false): the nightly
  // round is a whole model turn for every workspace used that day.
  if (!effective.journal_nightly_enabled) return -1;
  return effective.journal_nightly_hour;
}

void ApiServer::Impl::journal_nightly_check() {
  const int64_t now = now_ms();
  const int hour_now = local_hour_of_day(now);
  const std::string today = local_date_string(now);

  std::vector<WorkspaceEntry> entries = snapshot_entries();

  for (std::size_t i = 0; i < entries.size(); ++i) {
    // The day pages that are old enough leave the working set - once a day
    // per workspace, and whether the nightly round is switched on or not
    // (the sessions of the day write the page as they go).
    {
      bool sweep = false;
      {
        std::lock_guard<std::mutex> lock(journal_mu);
        std::map<std::string, std::string>::iterator it = journal_archived.find(entries[i].id);
        sweep = (it == journal_archived.end() || it->second != today);
      }
      if (sweep) {
        const std::string sweep_run_dir =
            entries[i].run_dir.empty() ? path_join(entries[i].path, ".tea_agent_run")
                                       : entries[i].run_dir;
        std::string sweep_err;
        const int archived = Workspace::gc_journal_pages_at(
            sweep_run_dir, kJournalRetentionDays, false, &sweep_err);
        if (archived > 0) {
          LOG_INFO("journal: archived ", archived, " old day page(s) in workspace ",
                   entries[i].id);
        }
        if (!sweep_err.empty()) {
          LOG_WARN("journal: cannot archive the old day pages of workspace ",
                   entries[i].id, ": ", sweep_err);
        }
        std::lock_guard<std::mutex> lock(journal_mu);
        journal_archived[entries[i].id] = today;
      }
    }
    const int hour = journal_nightly_hour_for(entries[i]);
    if (hour < 0 || hour > 23) continue;   // the round is switched off
    if (hour_now < hour) continue;         // not yet today
    const std::string run_dir =
        entries[i].run_dir.empty() ? path_join(entries[i].path, ".tea_agent_run")
                                   : entries[i].run_dir;
    const NightlyJournalState state = Workspace::journal_nightly_state_at(run_dir);
    // How many rounds this day has had. The durable record knows them; when
    // it could not be written, this process is the only one that knows.
    const int attempts = journal_nightly_attempts(entries[i].id, today, state);
    if (state.date == today) {
      // The day already had a round. It is tried again only when that round
      // left no page behind - and only a couple of times.
      bool retry = false;
      if (state.outcome == "missing") {
        // A round that ended without a page: the day is not written down -
        // unless the sessions of the day wrote it themselves.
        retry = !journal_day_page_exists(path_join(run_dir, "journal"), entries[i].path, today);
      } else if (state.outcome == "running") {
        // The round has not accounted for itself yet. A turn that is still
        // working is a round in progress - not a failed one. A turn that is
        // gone means the process died mid-round: the day may be tried again,
        // but only if its page is not there.
        std::shared_ptr<ChatTurn> t =
            state.turn_id.empty() ? nullptr : find_turn_by_id(state.turn_id);
        if (!t || t->finished()) {
          // The trajectory still says how far the round got.
          std::string reason;
          if (!state.session_id.empty() && !state.turn_id.empty()) {
            std::vector<TrajectoryTurn> turns;
            std::string terr;
            if (load_trajectory_turns(trajectory_file_path(run_dir, state.session_id), &turns,
                                       &terr)) {
              for (std::size_t k = 0; k < turns.size(); ++k) {
                if (turns[k].turn_id != state.turn_id) continue;
                reason = turns[k].stop_reason;
                break;
              }
            }
          }
          LOG_WARN("journal: the round for ", today, " in workspace ", entries[i].id,
                   " ended without an account of itself (stop_reason=",
                   reason.empty() ? std::string("unknown") : reason, ")");
          retry = !journal_day_page_exists(path_join(run_dir, "journal"), entries[i].path, today);
        }
      }
      if (!retry || attempts >= kNightlyMaxAttempts) continue;
    } else if (attempts >= kNightlyMaxAttempts) {
      // The record does not know about today, but this process ran rounds for
      // today already and could not write them down.
      continue;
    }
    {
      // The durable record is the truth; this is the backstop for when it
      // cannot be written. Without it a read-only run_dir means a round (and a
      // model call) every minute.
      std::lock_guard<std::mutex> lock(journal_mu);
      auto fired = journal_fired.find(entries[i].id);
      if (fired != journal_fired.end() && fired->second.day == today &&
          state.date != today) {
        continue;
      }
    }
    const nlohmann::json result = journal_nightly_fire(entries[i].id, today);
    if (result.value("ok", false)) {
      LOG_INFO("journal: the nightly round started for ", today, " in workspace ",
               entries[i].id, " (turn ", result.value("turn_id", std::string()),
               "); it accounts for itself when it ends");
    } else {
      LOG_INFO("journal: no nightly round for workspace ", entries[i].id, ": ",
               result.value("skipped", result.value("error", std::string("unknown"))));
    }
  }
}

nlohmann::json ApiServer::Impl::journal_nightly_fire(const std::string& workspace_id,
                                                     const std::string& day) {
  nlohmann::json out = nlohmann::json::object();
  out["workspace_id"] = workspace_id;
  out["date"] = day;

  Workspace ws;
  std::string err;
  if (!open_workspace(workspace_id, &ws, &err)) {
    out["ok"] = false;
    out["error"] = err;
    return out;
  }

  const NightlyJournalState state = ws.journal_nightly_state();
  // How many rounds this day has had (see journal_nightly_attempts).
  const int attempts_so_far = journal_nightly_attempts(workspace_id, day, state);
  if (state.date == day) {
    // The day already had a round. A round that ended without a page may be
    // tried again - a couple of times, not for ever. A round that is still
    // working, or one whose account is unknown (a record from before this
    // was tracked), is left alone.
    bool failed = (state.outcome == "missing") &&
                  !journal_day_page_exists(ws.journal_dir(), ws.root(), day);
    if (!failed && state.outcome == "running") {
      // The round has not accounted for itself yet. A turn that is still
      // working is a round in progress - not a failed one. A turn that is
      // gone means the process died mid-round: the day may be tried again,
      // but only if its page is not there.
      std::shared_ptr<ChatTurn> t =
          state.turn_id.empty() ? nullptr : find_turn_by_id(state.turn_id);
      if (!t || t->finished()) {
        failed = !journal_day_page_exists(ws.journal_dir(), ws.root(), day);
      }
    }
    if (!failed) {
      out["ok"] = false;
      out["skipped"] = "the round already ran today";
      return out;
    }
  }
  // The cap is about the day: the round, and one more when the first left
  // no page behind. A day that fails twice is a day the machine could not
  // write down - it is reported, not retried for ever.
  if (attempts_so_far >= kNightlyMaxAttempts) {
    out["ok"] = false;
    out["skipped"] = "the round already ran today and left no page";
    return out;
  }
  const int attempts = attempts_so_far + 1;
  // A day nobody worked on is a day with nothing to write down.
  if (!ws.active_on(day)) {
    out["ok"] = false;
    out["skipped"] = "the workspace was not used that day";
    return out;
  }

  // The session the rounds run in: one per workspace, so the nights follow
  // each other instead of piling up a session a day.
  std::string session_id = state.session_id;
  if (session_id.empty()) {
    Session created;
    if (!ws.create_session("夜间日记", &created, &err)) {
      out["ok"] = false;
      out["error"] = err;
      return out;
    }
    session_id = created.info.id;
  } else {
    // A round that is still working is not a round to replace: starting a
    // second one on the same session would cancel the first (launch_turn
    // replaces a running turn), and the two would fight over the same page.
    const std::shared_ptr<ChatTurn> running = find_turn(session_id);
    if (running && !running->finished()) {
      out["ok"] = false;
      out["skipped"] = "the round of " + day + " is still running";
      return out;
    }
    // The transcript of the previous round is not the day's material - it is
    // last night's thinking (tool calls, memory reads, half-written notes).
    // Carrying it over made the second night's first frame 187k tokens of the
    // first night's work, and the model spent the round reading itself instead
    // of the day. The page is the record; the transcript starts empty.
    Session prior;
    if (ws.load_session(session_id, &prior, nullptr) && !prior.messages.empty()) {
      prior.messages.clear();
      prior.summary.clear();
      prior.summary_upto = 0;
      prior.todos.clear();
      prior.todo_carry.clear();
      prior.artifacts.clear();
      prior.info.updated_at = now_iso8601();
      std::string reset_err;
      if (!ws.save_session(prior, &reset_err)) {
        LOG_WARN("journal: cannot start the round with an empty transcript: ", reset_err);
      }
    }
  }

  // The window of the day in UTC - the conversation layer is stamped in UTC,
  // and the day is a local one.
  int64_t from_ms = 0;
  int64_t to_ms = 0;
  if (!local_day_bounds_ms(day, &from_ms, &to_ms)) {
    out["ok"] = false;
    out["error"] = "a day is YYYY-MM-DD";
    return out;
  }
  const std::string from = iso8601_from_unix(from_ms / 1000);
  const std::string to = iso8601_from_unix(to_ms / 1000);

  TurnSpec spec;
  spec.workspace_id = workspace_id;
  spec.session_id = session_id;
  spec.message =
      "Nightly journal round: write down the day.\n"
      "Today is " + day + " (local time); the conversations of today are between " + from +
      " and " + to + ".\n"
      "Look at what happened today in this workspace - toolkit_memory_find with "
      "kinds=[\"conversation\"], from=\"" + from + "\", to=\"" + to +
      "\", and toolkit_history_search for what was said - and write the day's page: "
      ".tea_agent_run/journal/" + day + ".md. What was done, what came of it, what got in the "
      "way: the process, not the conclusion. Write only what happened; if there is nothing worth "
      "remembering, write one line saying so.\n"
      "Two things this round must know, or it will spend its whole budget looking:\n"
      "- The day's page is usually ALREADY there: the sessions of the day write it as they go. "
      "Read it first. If it already covers the day, append only what is missing (usually "
      "nothing) and stop - do not go back and re-verify what the page already says.\n"
      "- There is no shell and no git in this round, and the repository history is not "
      "searchable here, so a commit id cannot be looked up. Do not try to find one.\n"
      "The page itself has a size: keep it around 8 KB, and under 64 KB - the file "
      "tool refuses a bigger one. What belongs in it is what happened and what got in "
      "the way, not a transcript of the day.\n"
      "Hard limit: this round MUST finish within " + std::to_string(kNightlyMaxIterations) +
      " rounds (model calls) and within " + std::to_string(kNightlyMaxWallMs / 60000) +
      " minutes of wall clock. Write the page and stop before the limit is reached - do not keep "
      "exploring once the page is there. Spend the rounds on what happened, not on checking.";
  // The round is not a stage of the operator's work: it runs under the
  // machine's provider, with the tools it needs and no shell.
  spec.skip_role = true;
  // The round's instruments are the day's conversations (memory_find /
  // history_search), the pages themselves (file) and the memory layers
  // (memory_read). It does NOT get toolkit_workspace_search: it searches file
  // *contents* by literal string, and the repository history is not in the
  // working tree, so a search for a commit id can never match. The 2026-12-08
  // rounds spent a quarter of their calls on those empty probes.
  spec.tools = {"toolkit_file", "toolkit_memory_find", "toolkit_memory_read",
                "toolkit_history_search"};
  spec.tools_given = true;
  spec.request_id = "nightly-journal-" + day;
  // A round has a life of its own: it writes one page and stops. Without a
  // ceiling the 2026-12-01 round was still calling tools after 116 steps, and
  // the check that runs every minute had to keep out of its way.
  spec.budget.max_wall_ms = kNightlyMaxWallMs;
  spec.budget.max_iterations = kNightlyMaxIterations;
  spec.budget.max_tool_calls = kNightlyMaxIterations * 2;

  // The round's account: written when the round ENDS. The day's page may be
  // written by the round, by the sessions of the day, or by nobody - and the
  // page is the only thing that counts as "the day is written down".
  const std::string run_dir = ws.run_dir();
  const std::string page_path = path_join(ws.journal_dir(), day + ".md");
  const std::string alt_page_path =
      path_join(path_join(path_join(ws.root(), ".tea_agent_run"), "journal"), day + ".md");
  spec.on_complete = [this, workspace_id, run_dir, day, session_id, attempts, page_path,
                       alt_page_path](const nlohmann::json& summary) {
    const std::string turn_state = summary.value("state", std::string());
    const std::string stop_reason = summary.value("stop_reason", std::string());
    NightlyJournalState done;
    done.date = day;
    done.session_id = session_id;
    done.turn_id = summary.value("turn_id", std::string());
    done.at = now_iso8601();
    done.attempts = attempts;
    done.stop_reason = stop_reason;
    done.outcome = (path_exists(page_path) || path_exists(alt_page_path)) ? "written" : "missing";
    // A newer round may have taken the record over (the day was tried again
    // while this one was winding down): its account is the current one.
    const NightlyJournalState current = Workspace::journal_nightly_state_at(run_dir);
    if (current.outcome == "running" && !current.turn_id.empty() &&
        current.turn_id != done.turn_id) {
      LOG_INFO("journal: the round for ", day, " ended after another round took over - ",
               "its account is not written");
      return;
    }
    if (!journal_nightly_record(workspace_id, run_dir, done)) {
      LOG_ERROR("journal: the round for ", day, " ended, but its account could not be written (",
                run_dir, ")");
      return;
    }
    if (done.outcome == "written") {
      LOG_INFO("journal: the nightly round for ", day, " wrote the day's page");
    } else {
      LOG_WARN("journal: the nightly round for ", day, " ended without a page (state=",
               turn_state, ", stop_reason=",
               stop_reason.empty() ? std::string("none") : stop_reason,
               ") - the day will be tried again");
    }
  };

  TurnError terr;
  std::shared_ptr<ChatTurn> turn = launch_turn(spec, &terr);
  if (!turn) {
    out["ok"] = false;
    out["error"] = terr.message;
    return out;
  }

  NightlyJournalState next;
  next.date = day;
  next.session_id = session_id;
  next.turn_id = turn->turn_id;
  next.at = now_iso8601();
  next.attempts = attempts;
  next.outcome = "running";   // the round has not said anything yet
  {
    std::lock_guard<std::mutex> lock(journal_mu);
    journal_fired[workspace_id].day = day;
    journal_fired[workspace_id].attempts = attempts;
  }
  // A fast round can end (and account for itself) before this line runs: the
  // verdict is the truth then, and the start marker must not overwrite it.
  const NightlyJournalState settled = ws.journal_nightly_state();
  if (settled.turn_id != turn->turn_id || settled.outcome == "running") {
    if (!journal_nightly_record(workspace_id, run_dir, next)) {
      // The round is running and the in-memory guard keeps it to one per day
      // in this process; what was lost is the record that survives a restart.
      LOG_ERROR("journal: the round for ", day, " runs, but its state could not be written (",
                run_dir, "); a restart would run it again");
    }
  }

  out["ok"] = true;
  out["turn_id"] = turn->turn_id;
  out["session_id"] = session_id;
  out["from"] = from;
  out["to"] = to;
  return out;
}


void ApiServer::Impl::install_routes() {
  httplib::Server& svr = server;

  // The remembered answers live in the tea home, next to workspaces.json:
  // a queue that comes back after a crash and retries the same request has
  // to find the turn it already started.
  idempotency.reset(new IdempotencyStore(config->tea_home));

  svr.set_payload_max_length(64ull * 1024ull * 1024ull);
  svr.set_read_timeout(60, 0);
  // A streaming response owns this thread until it ends, so a dead-but-not-closed
  // socket must not be able to keep one for ten minutes. 20 minutes was the old
  // value and it is longer than any turn needs to produce a frame (the loop sends
  // a heartbeat every 15 s; a write that cannot complete in two minutes means the
  // peer is gone).
  svr.set_write_timeout(120, 0);
  svr.set_idle_interval(0, 200000);
  svr.set_keep_alive_max_count(1024);
  svr.set_tcp_nodelay(true);
  // Every answer goes through here on its way out: the bytes that do not
  // have to travel (the tunnel pays for every one of them) are compressed
  // when the client says it can take them back compressed.
  svr.set_post_routing_handler([](const httplib::Request& req, httplib::Response& res) {
    gzip_answer(req, res);
    // The handler's (possibly big: a session, a trajectory, a search result)
    // buffers are already destroyed here: give their heap pages back to the
    // OS now rather than keeping them until the process exits. The same
    // thread that made the allocations calls it - see mem_tune.h.
    memory_release_free();
  });
  // Base threads stay around; extra ones are spawned on demand (an attached SSE
  // stream keeps one for its whole life) and retire after a few idle seconds, so
  // a handful of tabs costs a handful of threads. `TEA_AGENT_HTTP_THREADS_MAX`
  // lowers the ceiling on a memory-constrained board.
  svr.new_task_queue = [] {
    std::size_t max_threads = kHttpThreadsMaxDefault;
    const char* env = std::getenv("TEA_AGENT_HTTP_THREADS_MAX");
    if (env && *env) {
      const long long parsed = std::atoll(env);
      if (parsed >= static_cast<long long>(kHttpThreadsBase)) {
        max_threads = static_cast<std::size_t>(parsed);
      } else {
        LOG_WARN("server: ignoring TEA_AGENT_HTTP_THREADS_MAX=", env, " (needs to be >= ",
                 kHttpThreadsBase, ")");
      }
    }
    LOG_INFO("server: http pool base=", kHttpThreadsBase, " max=", max_threads);
    return new httplib::ThreadPool(kHttpThreadsBase, max_threads, kHttpQueuedRequests);
  };


  install_meta_routes(svr);
  install_config_routes(svr);
  install_workspace_routes(svr);
  install_session_routes(svr);
  install_memory_routes(svr);
  install_workspace_files_routes(svr);
  install_chat_routes(svr);
  install_shell_routes(svr);
  install_dirs_routes(svr);

  // ---- fallback for unknown API routes ----------------------------------
  svr.Get(R"(/api/.*)", [](const httplib::Request& req, httplib::Response& res) {
    send_error(res, 404, "not_found", "no such endpoint: " + req.path);
  });
  svr.Post(R"(/api/.*)", [](const httplib::Request& req, httplib::Response& res) {
    send_error(res, 404, "not_found", "no such endpoint: " + req.path);
  });
  svr.Put(R"(/api/.*)", [](const httplib::Request& req, httplib::Response& res) {
    send_error(res, 404, "not_found", "no such endpoint: " + req.path);
  });
  svr.Delete(R"(/api/.*)", [](const httplib::Request& req, httplib::Response& res) {
    send_error(res, 404, "not_found", "no such endpoint: " + req.path);
  });

  svr.set_exception_handler([](const httplib::Request&, httplib::Response& res,
                               std::exception_ptr ep) {
    std::string what = "unknown error";
    try {
      if (ep) std::rethrow_exception(ep);
    } catch (const std::exception& e) {
      what = e.what();
    } catch (...) {
    }
    LOG_ERROR("server: unhandled exception: ", what);
    send_error(res, 500, "internal_error", what);
  });
}

// ---------------------------------------------------------------------------
// ApiServer
// ---------------------------------------------------------------------------
ApiServer::ApiServer(AppConfig* config, ToolRegistry* tools, WorkspaceRegistry* registry,
                     McpRegistry* mcp)
    : impl_(new Impl()) {
  impl_->config = config;
  impl_->tools = tools;
  impl_->registry = registry;
  impl_->mcp = mcp;
  // Probed once: the UI shows the verdict and the reason, because the
  // workspace index and the global log are lost silently when it cannot.
  {
    std::string reason;
    impl_->tea_home_writable = probe_dir_writable(config->tea_home, &reason);
    impl_->tea_home_error = reason;
  }
}

ApiServer::~ApiServer() { stop(); }

bool ApiServer::start(const ServerOptions& options, std::string* err) {
  options_ = options;
  impl_->web_dir = options.web_dir;
  impl_->api_token = options.api_token;
  impl_->started_ms = now_ms();
  // Route registration builds std::regex objects; on an old libstdc++ (GCC <= 6)
  // one of those used to throw and take the whole process down with no
  // diagnostic. Report it as a start error instead.
  try {
    impl_->install_routes();
  } catch (const std::exception& e) {
    if (err) *err = std::string("installing the routes threw: ") + e.what();
    return false;
  }

  const std::string host = options.host.empty() ? "127.0.0.1" : options.host;
  // The port is taken exclusively; see The port guard above. Without this two
  // instances listen on one port and split the connections between them.
  const std::string port_record =
      impl_->config ? port_file_path(impl_->config->tea_home) : std::string();
  {
    std::string why;
    // A handover waits for the port instead of refusing: the previous instance
    // is shutting down and lets go of it within a second or two.
    const int wait_seconds = options_.wait_for_port_seconds > 0 ? options_.wait_for_port_seconds : 0;
    const int64_t deadline = now_ms() + static_cast<int64_t>(wait_seconds) * 1000;
    bool taken = false;
    for (;;) {
      if (port_is_free(host, options_.port, &why)) { taken = false; break; }
      if (!port_has_listener(options_.port)) { taken = false; break; }  // only TIME_WAIT
      taken = true;
      if (now_ms() >= deadline) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (taken) {
      std::string message =
          "port " + std::to_string(options_.port) + " is already in use";
      const nlohmann::json holder = read_port_file(port_record);
      const long holder_pid = pid_of(holder);
      if (holder_pid > 0 && pid_is_alive(holder_pid)) {
        message += " by tea_agent (pid " + std::to_string(holder_pid);
        const std::string since = holder.value("since", std::string());
        if (!since.empty()) message += ", since " + since;
        message += ")";
      } else {
        message += " by another program";
      }
      message += " - stop it, or start this one on another port (--port " +
                 std::to_string(options_.port < 65535 ? options_.port + 1
                                                      : options_.port - 1) + ")";
      if (!why.empty()) message += " (" + why + ")";
      if (err) *err = message;
      return false;
    }
  }

  impl_->listen_thread = std::thread([this, host]() {
    // An exception escaping this thread used to call std::terminate straight
    // away ("terminate called without an active exception"), leaving nothing
    // but a core dump to debug with. Turn it into a reported start failure.
    try {
      impl_->listen_ok = impl_->server.listen(host, options_.port);
    } catch (const std::exception& e) {
      LOG_ERROR("server: listen threw: ", e.what());
      impl_->listen_ok = false;
    } catch (...) {
      LOG_ERROR("server: listen threw an unknown exception");
      impl_->listen_ok = false;
    }
    impl_->listen_returned.store(true);
  });

  // Wait for the listener to come up (or to fail fast).
  for (int i = 0; i < 500; ++i) {
    if (impl_->server.is_running()) break;
    if (impl_->listen_returned.load()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!impl_->server.is_running()) {
    if (impl_->listen_thread.joinable()) impl_->listen_thread.join();
    if (err) {
      *err = "cannot listen on " + host + ":" + std::to_string(options_.port) +
             " (address already in use?)";
    }
    return false;
  }
  LOG_INFO("server: listening on http://", host, ":", options_.port);
  write_port_file(port_record, host, options_.port);

  // ---- the MQTT control channel (opt-in) --------------------------------
  if (impl_->config && impl_->config->mqtt.enabled) {
    const MqttSettings& settings = impl_->config->mqtt;
    impl_->mqtt.reset(new MqttRuntime());

    // The tunnel sidecar is part of this binary: `tea_a2 --role agent ...`
    // (see main.cpp) runs it, so spawn ourselves.
    const std::string sidecar = executable_path();
    const std::string target = "127.0.0.1:" + std::to_string(options_.port);
    impl_->mqtt->tunnel.configure(sidecar, target);
    // A tunnel nobody uses gives up on its own; the sidecar is told how long
    // it may sit there without traffic.
    impl_->mqtt->tunnel.set_idle_timeout(settings.idle_timeout);

    CommandHandler::Options handler_options;
    handler_options.resp_topic = "mt_control/" + settings.client_name + "/resp";
    handler_options.default_target = target;
    handler_options.sidecar_path = sidecar;
    handler_options.tunnel_broker = settings.tunnel_broker;
    impl_->mqtt->handler.start(&impl_->mqtt->client, &impl_->mqtt->tunnel, handler_options);

    const std::string name = settings.client_name;
    const int a2_port = options_.port;
    auto registration = [name, a2_port, settings](bool online) {
      nlohmann::json j;
      j["name"] = name;
      j["version"] = std::string(tea::version_string());
      j["ip"] = settings.ip;
      j["mac"] = settings.mac;
      j["port"] = a2_port;
      // The operator account that may command this device. The broker falls
      // back to "zonekey" when it is not an operator account there.
      j["oper_name"] = settings.oper_name;
      // The description is only there when the operator gave one: a device
      // that does not set it registers exactly as it did before.
      if (!settings.show_name.empty()) j["show_name"] = settings.show_name;
      j["actions"] = {"tunnel.start", "tunnel.stop", "status"};
      j["online"] = online;
      j["ts"] = static_cast<long long>(std::time(nullptr));
      return j.dump();
    };

    MqttClient::Config client_config;
    client_config.host = settings.host;
    client_config.port = settings.port;
    client_config.user = settings.user;
    client_config.password = settings.password;
    client_config.client_id = settings.client_name;
    client_config.subscribe_topic = "mt_control/" + settings.client_name + "/cmd";
    client_config.will_topic = "mt_register/" + settings.client_name;
    client_config.will_payload = registration(false);
    client_config.register_payload = [registration]() { return registration(true); };

    MqttRuntime* runtime = impl_->mqtt.get();
    impl_->mqtt->client.start(
        client_config,
        [runtime](const std::string& topic, const std::string& payload) {
          runtime->handler.on_message(topic, payload);
        });
    LOG_INFO("server: mqtt control enabled as ", settings.client_name);
  }

  // The recovery scan: the process that ran the last turn may be gone (this
  // is a restart), and the records it left behind say what happened to it.
  // It reads files, so it runs in the background - the server is already
  // answering requests while it works, and a caller that asks before it is
  // done waits for it instead of reading the same files a second time.
  impl_->recovery_thread = std::thread([this]() { impl_->scan_recovery(false); });

  // The nightly journal round: the day gets written down even when nobody is
  // there to ask for it (docs/memory-design.md R1).
  impl_->journal_thread = std::thread([this]() { impl_->journal_nightly_loop(); });
  return true;
}

void ApiServer::stop() {
  if (!impl_) return;
  remove_port_file(port_file_path(impl_->config ? impl_->config->tea_home : std::string()));
  if (impl_->mqtt) impl_->mqtt->shutdown();
  // The shells are children of this process: they have to go with it.
  impl_->shells.close_all();
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    for (auto it = impl_->turns.begin(); it != impl_->turns.end(); ++it) {
      if (it->second) it->second->cancel.store(true);
    }
  }
  impl_->server.stop();
  if (impl_->listen_thread.joinable()) impl_->listen_thread.join();
  // The background scan touches the impl, so it has to be done before the
  // object goes away.
  if (impl_->recovery_thread.joinable()) impl_->recovery_thread.join();
  // The nightly round waits at most a minute between checks; it is woken up
  // so the server does not wait for it on the way out.
  {
    std::lock_guard<std::mutex> lock(impl_->journal_mu);
    impl_->journal_stop = true;
  }
  impl_->journal_cv.notify_all();
  if (impl_->journal_thread.joinable()) impl_->journal_thread.join();
}

bool ApiServer::is_running() const { return impl_ && impl_->server.is_running(); }

int ApiServer::active_turns() const { return impl_ ? impl_->active_turn_count() : 0; }

void ApiServer::begin_drain() {
  if (!impl_) return;
  impl_->draining.store(true);
  LOG_INFO("server: draining - new turns are refused, the running ones may finish");
}

bool ApiServer::draining() const { return impl_ && impl_->draining.load(); }

int ApiServer::port() const { return options_.port; }

std::string ApiServer::url() const {
  return "http://127.0.0.1:" + std::to_string(options_.port);
}

std::vector<std::string> ApiServer::urls() const {
  return reachable_urls(options_.host, options_.port);
}


}  // namespace tea
