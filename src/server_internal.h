// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_internal.h -- what the route modules of the HTTP server share: the
// helpers they call, the types they pass around, and the state they live in.
// Not a public header: it is the seam between the server and its routes.
#pragma once

#include "server.h"

#include "mqtt_client.h"
#include "mqtt_tunnel.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <ctime>

#include <cerrno>

#ifdef _WIN32
#include <process.h>
#else
#include <netdb.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "httplib.h"

#include "agent.h"
#include "asr.h"
#include "asr_funasr.h"
#include "tts.h"
#include "archive.h"
#include "command.h"
#include "env.h"
#include "gzip.h"
#include "gzip_stream.h"
#include "errors.h"
#include "html_export.h"
#include "http.h"
#include "http_gzip.h"
#include "idempotency.h"
#include "log.h"
#include "model_discovery.h"
#include "provider_yaml.h"
#include "recovery.h"
#include "shell.h"
#include "trajectory.h"
#include "usage.h"
#include "util.h"
#include "version.h"
#include "workspace_bundle.h"
#include "web_assets.h"

namespace tea {

// ---------------------------------------------------------------------------
// The shared layer
// ---------------------------------------------------------------------------


constexpr size_t kFileReadLimit = 2u * 1024u * 1024u;


/// Replay buffer for one running turn. A client that disconnected comes back and
/// asks for everything after the last frame it saw, so the frames have to be
/// kept for as long as the turn runs; 8 MB is far more than a long agent turn
/// streams, and the oldest frames are dropped past it (the client is then told
/// to resync from the persisted session rather than shown a silent gap).
constexpr std::size_t kTurnLogMaxBytes = 8u * 1024u * 1024u;


/// A cheap fingerprint of a file: when it last changed and how big it is.
/// Two equal stamps mean the file did not change, so whatever was computed
/// from it is still true - and it is much cheaper than reading the file.
inline std::string file_stamp(const std::string& path) {
  if (path.empty() || !path_is_file(path)) return std::string();
  return file_mtime_iso(path) + ":" + std::to_string(file_size(path));
}


/// How many **finished** turns stay queryable by their handle. A caller that
/// submitted a turn asynchronously comes back later to ask how it went; the
/// answer has to still be there. A finished turn is cheap (it holds a bounded
/// replay buffer), so this is generous for a queue and still bounded.
constexpr std::size_t kTurnHandleRetention = 64;


/// The replay memory the finished handles may hold **together**. One turn is
/// capped at kTurnLogMaxBytes (8 MB), but 64 of them would be half a gigabyte
/// of text nobody reads. When the sum crosses this, the oldest finished handle
/// is dropped - the same eviction the count-based retention does, driven by
/// bytes as well. Running turns are never dropped.
constexpr std::size_t kTurnHandleTotalBytes = 64u * 1024u * 1024u;


/// ---- the recovery scan ----------------------------------------------------
///
/// A turn that was cut off (the process went away while it was working) or
/// that failed (the provider gave up) is gone from memory as soon as the
/// process that ran it is gone. The records it left behind are not: the
/// trajectory file, the session transcript, the log.
///
/// The scan reads the trajectory files of the registered workspaces and
/// remembers what it finds, so a handle answers again after a restart. It is
/// bounded on purpose - a device has little flash and little patience: the
/// newest files of every workspace, and a cap on how much is read in all.
constexpr std::size_t kRecoveryScanFiles = 64;

constexpr std::size_t kRecoveryScanBytes = 32u * 1024u * 1024u;


/// Images and PDFs are fetched verbatim by the browser, so the raw route needs a
/// much higher ceiling than the JSON `/file` view. 16 MB is generous for a
/// screenshot yet small enough that one request cannot exhaust the device.
constexpr uint64_t kRawReadLimit = 16u * 1024u * 1024u;


/// A session trajectory file is already bounded by `trajectory_max_bytes`
/// (8 MB by default); this is only a guard against an operator raising that cap
/// on a device that cannot serve it.
constexpr size_t kTrajectoryReadLimit = 32u * 1024u * 1024u;


/// Content type for the raw route. A fixed allow-list instead of sniffing: an
/// unknown extension is served as opaque bytes, never as HTML, so a crafted file
/// cannot execute script in the UI's origin.
inline const char* raw_mime_for(const std::string& file_path) {
  const std::string ext = path_extension(file_path);  // lower-case, includes the dot
  if (ext == ".png") return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".gif") return "image/gif";
  if (ext == ".webp") return "image/webp";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".bmp") return "image/bmp";
  if (ext == ".ico") return "image/x-icon";
  if (ext == ".pdf") return "application/pdf";
  if (ext == ".txt") return "text/plain; charset=utf-8";
  if (ext == ".md" || ext == ".markdown") return "text/markdown; charset=utf-8";
  return "application/octet-stream";
}


/// Limits for pasted images. A screenshot is well under 1 MB; the caps exist so
/// one request cannot exhaust memory or fill the artifacts directory.
constexpr std::size_t kMaxImagesPerMessage = 4;

constexpr std::size_t kMaxImageBytes = 8u * 1024u * 1024u;


/// The largest file the terminal accepts is `upload_max_bytes()` (100 MB by
/// default, `TEA_AGENT_UPLOAD_MB` overrides it). It is not a constant here
/// because the tunnel sidecar's terminal must accept exactly the same files,
/// and the two are separate binaries: the number lives in util.cpp.

/// ---- how many clients the process is willing to carry ----------------------
///
/// Every attached SSE response owns one HTTP worker thread for as long as it
/// lives (cpp-httplib hands a streaming response the thread that started it), so
/// these numbers are not abstract: with the old fixed pool of 32 threads, the
/// 32nd open stream made GET /api/health time out, i.e. the UI could not even
/// ask "are you alive?" or press stop. The pool now grows on demand, and the
/// spectators of one turn are bounded so a forgotten tab that reconnects in a
/// loop cannot take the whole server down with it.
constexpr std::size_t kHttpThreadsBase = 16;

constexpr std::size_t kHttpThreadsMaxDefault = 128;

constexpr std::size_t kHttpQueuedRequests = 1024;


/// Positive integer from the environment, or `fallback`. A malformed or too
/// small value is reported once and ignored: a typo in an env var must not take
/// the server down.
inline int env_int_at_least(const char* name, int fallback, int minimum) {
  const char* raw = std::getenv(name);
  if (!raw || !*raw) return fallback;
  char* end = nullptr;
  const long parsed = std::strtol(raw, &end, 10);
  if (end == raw || parsed < minimum || parsed > 100000) {
    LOG_WARN("server: ignoring ", name, "=", raw, " (needs an integer >= ", minimum, ")");
    return fallback;
  }
  LOG_INFO("server: ", name, "=", parsed);
  return static_cast<int>(parsed);
}


/// How many browsers may follow one turn. 3 browsers is the intended setup; 8
/// leaves room for a reload race or two. Every follower pins an HTTP worker
/// thread, so this is the knob that protects the server from a tab that
/// reconnects in a loop.
inline int max_subscribers_per_turn() {
  static const int value = env_int_at_least("TEA_AGENT_MAX_SUBSCRIBERS", 8, 1);
  return value;
}


/// Turns are cheap to keep but every one of them streams into every subscriber;
/// this is the "one server, several topics" ceiling.
inline int max_active_turns() {
  static const int value = env_int_at_least("TEA_AGENT_MAX_ACTIVE_TURNS", 24, 1);
  return value;
}


/// How many event streams may be open **in the whole server**. Every attached
/// stream pins one HTTP worker thread for its whole life, and the pool is
/// 32 base / 128 max: the per-turn cap alone (8 subscribers x 24 turns) can
/// exceed the pool, and then even /api/hello times out. The global ceiling
/// fails fast instead (503 + Retry-After) and the UI backs off; 64 leaves half
/// the pool for ordinary requests. See the HTTP-concurrency note in
/// tea_a2_agent.md.
inline int max_sse_connections() {
  static const int value = env_int_at_least("TEA_AGENT_MAX_SSE", 64, 1);
  return value;
}


inline std::atomic<int>& sse_connections() {
  static std::atomic<int> count(0);
  return count;
}


/// Take one global stream slot; false when the ceiling is reached.
inline bool acquire_sse_connection() {
  const int limit = max_sse_connections();
  int current = sse_connections().load();
  while (current < limit) {
    if (sse_connections().compare_exchange_weak(current, current + 1)) return true;
  }
  return false;
}


inline void release_sse_connection() {
  // Never let a bookkeeping slip turn into a permanent -1 (which would allow
  // one stream more than the cap forever).
  if (sse_connections().fetch_sub(1) <= 0) sse_connections().store(0);
}

/// How long an explicit `{"interrupt": true}` waits for the replaced worker to
/// finish writing. Long enough for a tool call that is just returning, short
/// enough that the browser is not left hanging.
constexpr int kInterruptWaitMs = 15000;


/// Split a `data:<mime>;base64,<payload>` URL. Also accepts a bare base64
/// payload (the UI always sends the full URL, but curl users often do not).
bool decode_image_payload(const std::string& raw, std::string* bytes, std::string* err);


/// The header that carries the request's id from the caller to the answer.
const char* const kRequestIdHeader = "X-Request-Id";


/// True when an id is safe to put in a header and in a log line: letters,
/// digits, dash, underscore, dot and colon, up to 128 characters. An id that
/// comes from outside must never be able to inject a header or a newline.
inline bool request_id_is_safe(const std::string& id) {
  if (id.empty() || id.size() > 128) return false;
  for (std::size_t i = 0; i < id.size(); ++i) {
    const char c = id[i];
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == ':';
    if (!ok) return false;
  }
  return true;
}


/// The id of the request being answered: the caller's own if it sent a sane
/// one, a fresh one otherwise. Every answer carries it, every frame of a
/// turn carries it, and the error body carries it - so one id ties a call, the
/// turn it started and the log lines in between together.
inline std::string request_id_of(const httplib::Request& req) {
  const std::string given = trim(req.get_header_value(kRequestIdHeader));
  if (request_id_is_safe(given)) return given;
  return make_id("req_");
}


/// The request id of the answer being written (set by the pre-routing
/// handler). Empty when the answer did not go through it.
inline std::string response_request_id(const httplib::Response& res) {
  return res.get_header_value(kRequestIdHeader);
}


/// Told by `send_json` what the answer of the request being served was, so
/// the idempotency context can remember it. Defined further down (it needs
/// the context, which needs `send_error`).
inline void note_idempotency_answer(int status, const std::string& body);


inline void send_json(httplib::Response& res, const nlohmann::json& body, int status = 200) {
  res.status = status;
  res.set_header("Access-Control-Allow-Origin", "*");
  res.set_header("Cache-Control", "no-store");
  const std::string text = dump_json(body);
  // The answer of a request that carries an idempotency key is remembered
  // before it goes out: a retry that arrives a moment later must find it,
  // not start the work a second time.
  note_idempotency_answer(status, text);
  res.set_content(text, "application/json; charset=utf-8");
}


/// An error, with what the catalog knows about it.
///
/// The message is for a human; `retryable` and `hint` are for the caller:
/// a client should not have to read English to find out whether it may try
/// again. `request_id` ties the answer to the log and to the turn.
/// An error plus extra top-level fields the caller needs to recover from it
/// (a 409 from a chunked upload carries how many bytes the far end really
/// has, so the client knows where to continue).
void send_error(httplib::Response& res, int status, const std::string& code,
                const std::string& message, const nlohmann::json& extra);

void send_error(httplib::Response& res, int status, const std::string& code,
                const std::string& message);


// ---------------------------------------------------------------------------
// gzip answers
// ---------------------------------------------------------------------------
//
// The tunnel sidecar carries these very bytes over a link that is often a
// phone or a VPN: the bytes that do not have to travel are the bytes that do
// not have to be paid for. So an answer is compressed when - and only when -
// the client says it can decompress it.

/// Replace a header instead of adding a second line with the same name.
///
/// httplib's set_header() adds a line - it does not replace the old one -
/// and two `Content-Length` lines are a broken answer: the client reads the
/// first one and waits for bytes that never come (the browser then says the
/// data is corrupt).
inline void replace_header(httplib::Response& res, const std::string& key,
                    const std::string& value) {
  auto range = res.headers.equal_range(key);
  res.headers.erase(range.first, range.second);
  res.set_header(key, value);
}


/// Remember that the answer depends on the coding the client asked for.
inline void add_vary(httplib::Response& res, const std::string& token) {
  const std::string current = res.get_header_value("Vary");
  if (current.empty()) {
    replace_header(res, "Vary", token);
    return;
  }
  std::size_t pos = 0;
  while (pos < current.size()) {
    std::size_t comma = current.find(',', pos);
    if (comma == std::string::npos) comma = current.size();
    if (trim(current.substr(pos, comma - pos)) == token) return;
    pos = comma + 1;
  }
  replace_header(res, "Vary", current + ", " + token);
}


/// Compress the answer in place, when the client can take it back compressed.
///
/// This runs for every answer (the post-routing hook), so it has to leave
/// the answer alone whenever it is not sure.
void gzip_answer(const httplib::Request& req, httplib::Response& res);


/// The gzip side of a live stream: the compressor, and the flag that says the
/// stream is over.
struct GzipStreamState {
  GzipStream stream;
  bool closed = false;
}
;


/// A sink that compresses what is written into it.
///
/// The provider writes its frames into this sink; they leave as gzip, one
/// frame at a time, so the stream stays live: a turn that is running is still
/// watchable over a slow link.
class GzipSink {
 public:
  GzipSink(httplib::DataSink& out, GzipStreamState& state);

  /// The sink the provider writes into.
  httplib::DataSink& sink();

 private:
  httplib::DataSink& out_;
  httplib::DataSink sink_;
  GzipStreamState& state_;
}
;


/// Hand the frames of a live stream through gzip - when the client can take
/// them back compressed.
///
/// The provider that comes in writes into a sink of its own; the bytes that
/// go out are the compressed ones.
inline httplib::ContentProviderWithoutLength gzip_stream(
    const httplib::Request& req, httplib::Response& res,
    httplib::ContentProviderWithoutLength inner) {
  if (!accepts_gzip(req.get_header_value("Accept-Encoding"))) return inner;
  res.set_header("Content-Encoding", "gzip");
  add_vary(res, "Accept-Encoding");
  auto state = std::make_shared<GzipStreamState>();
  return [inner, state](std::size_t offset, httplib::DataSink& sink) {
    GzipSink gz(sink, *state);
    return inner(offset, gz.sink());
  };
}


class IdempotencyContext;


/// The context of the request being served on this thread, if it has one.
inline thread_local IdempotencyContext* g_idempotency = nullptr;


/// The idempotency context of the request being served.
///
/// One per request that carries an idempotency key. It holds the store's lock
/// for the whole request, so two requests with the same key cannot both do
/// the work: the second one finds the answer of the first.
///
/// The answer is remembered **before** it goes out (see `note_idempotency_answer`),
/// so a retry that arrives a moment later finds it. Only a good answer
/// (2xx) is remembered: a failed attempt has to be retryable, and a retry
/// with the same key has to be able to try again.
class IdempotencyContext {
 public:
  IdempotencyContext(IdempotencyStore* store, const std::string& key,
                      const std::string& fingerprint, httplib::Response& res);

  /// The remembered answer (empty when there is none).
  const std::string& replay_body() const;
  int replay_status() const;

  ~IdempotencyContext();

  /// True when the answer is already known and has been sent (replayed), or
  /// when the request conflicts with an earlier one. The caller must stop.
  bool done() const;

  /// The turn an earlier request with this key started (the stream path).
  const std::string& replay_turn_id() const;

  /// The turn this request started. The answer itself is remembered by
  /// `send_json` (which knows the body), so this only notes the turn.
  void remember_turn(const std::string& turn_id);

  /// Remember the turn of a request whose answer was a **stream**: there is
  /// no body to remember, only the turn a retry has to follow.
  void save_turn(const std::string& turn_id);

  /// The answer of this request. Called by `send_json` before the answer
  /// goes out.
  void record(int status, const std::string& body);

 private:
  IdempotencyStore* store_ = nullptr;
  std::string key_;
  std::string fingerprint_;
  httplib::Response& res_;
  std::unique_ptr<std::lock_guard<std::mutex> > lock_;
  IdempotencyContext* previous_ = nullptr;
  bool done_ = false;
  bool saved_ = false;
  std::string turn_id_;
  std::string replay_turn_id_;
  std::string replay_body_;
  int replay_status_ = 200;
}
;


inline void note_idempotency_answer(int status, const std::string& body) {
  if (g_idempotency != nullptr) g_idempotency->record(status, body);
}


inline void send_ok(httplib::Response& res) {
  nlohmann::json body = nlohmann::json::object();
  body["ok"] = true;
  send_json(res, body);
}


/// Compare two secrets without leaking how many characters matched.
/// A plain == returns as soon as the first byte differs, and the time it
/// takes is a (weak) oracle for the token itself.
inline bool secret_equals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
  }
  return diff == 0;
}


/// The secret the caller presented, if any. Two spellings: the standard
/// Authorization header and a plain X-Api-Token header (easier to write from
/// a shell script that talks to a device).
inline std::string request_token(const httplib::Request& req) {
  const std::string auth = req.get_header_value("Authorization");
  const std::string prefix = "Bearer ";
  if (starts_with(auth, prefix)) return trim(auth.substr(prefix.size()));
  return trim(req.get_header_value("X-Api-Token"));
}


inline bool parse_json_body(const httplib::Request& req, nlohmann::json* out, httplib::Response& res) {
  if (req.body.empty()) {
    *out = nlohmann::json::object();
    return true;
  }
  try {
    *out = nlohmann::json::parse(req.body);
  } catch (const std::exception& e) {
    send_error(res, 400, "bad_json", std::string("request body is not valid JSON: ") + e.what());
    return false;
  }
  if (!out->is_object()) {
    send_error(res, 400, "bad_json", "request body must be a JSON object");
    return false;
  }
  return true;
}


inline std::string json_string(const nlohmann::json& j, const char* key, const std::string& def = "") {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end() || !it->is_string()) return def;
  return it->get<std::string>();
}


/// The session a request names, in the spelling the caller used. "s" is the
/// short form a topic link carries ("/?s=<session_id>" - one address that
/// works in a browser and in a script); "session_id" is the long form the
/// older scripts use. Both are accepted.
inline std::string query_session_id(const httplib::Request& req) {
  if (req.has_param("s")) return trim(req.get_param_value("s"));
  if (req.has_param("session_id")) return trim(req.get_param_value("session_id"));
  return std::string();
}


/// The same, but a body that names the session wins over the query string:
/// the body is the more specific instruction of the two.
inline std::string request_session_id(const httplib::Request& req, const nlohmann::json& body) {
  const std::string from_body = json_string(body, "session_id");
  if (!from_body.empty()) return from_body;
  return query_session_id(req);
}


/// The header a cascade carries: the ids of the tea_a2 instances a request has
/// already passed through, in the order it met them. A caller that drives
/// another a2 puts this there (see docs/peer.md); the receiving side appends
/// its own id, so A -> B -> A comes back with A already in it - and that is a
/// loop, not a cascade.
const char* const kA2ChainHeader = "X-A2-Chain";

/// The id of the instance that answered. Every response carries it, so a
/// caller can start a chain without asking /api/status first.
const char* const kA2InstanceHeader = "X-A2-Instance";


/// How long a chain may get. A real cascade is two or three hops; a chain this
/// long is a loop that keeps changing hands, and every hop is a held connection.
const std::size_t kMaxChainDepth = 8;


/// The ids in a chain header value: commas and whitespace both separate them,
/// because both spellings are natural when a script builds the header.
inline std::vector<std::string> chain_hops(const std::string& value) {
  std::vector<std::string> out;
  std::string current;
  for (char c : value) {
    if (c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      const std::string hop = trim(current);
      if (!hop.empty()) out.push_back(hop);
      current.clear();
      continue;
    }
    current.push_back(c);
  }
  const std::string hop = trim(current);
  if (!hop.empty()) out.push_back(hop);
  return out;
}


/// The chain this request carries, with this instance on the end: what a
/// command run by the turn must send as X-A2-Chain when it drives another a2.
inline std::string request_chain_with_self(const httplib::Request& req) {
  std::string chain = trim(req.get_header_value(kA2ChainHeader));
  if (!chain.empty()) chain += ",";
  chain += tea::a2_instance_id();
  return chain;
}


inline int64_t json_int(const nlohmann::json& j, const char* key, int64_t def = 0) {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end() || !it->is_number()) return def;
  if (it->is_number_integer()) return it->get<int64_t>();
  return static_cast<int64_t>(it->get<double>());
}


inline double json_double(const nlohmann::json& j, const char* key, double def = 0.0) {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end() || !it->is_number()) return def;
  return it->get<double>();
}


inline bool json_bool(const nlohmann::json& j, const char* key, bool def = false) {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end() || !it->is_boolean()) return def;
  return it->get<bool>();
}


/// The budget of one turn, as a request may ask for it:
///
///   "limits":{"max_iterations":8,"max_wall_ms":300000,
///             "max_tool_calls":40,"max_total_tokens":200000}
///
/// A request may only *tighten* the machine's ceilings (the clamp happens in
/// TurnBudget::tightened_by), so the values are only checked for shape here.
/// A key nobody knows is an error, never a silent no-op - the same rule the
/// model knobs follow.
bool parse_turn_limits(const nlohmann::json& body, TurnBudget* out, std::string* err);


/// A NUL byte in the first chunk means "this is not text". The same rule the
/// workspace search uses (src/workspace.cpp): a file with a stray control
/// character is still worth showing, a file full of zero bytes is not.
inline bool looks_binary(const std::string& text) {
  const std::size_t limit = std::min<std::size_t>(text.size(), 8192);
  return text.substr(0, limit).find('\0') != std::string::npos;
}


/// One model of a provider, as the settings page needs it: everything the
/// user can tune. The "has_" flags say whether a value was set at all -
/// "not set" and "set to zero" are different things for a sampling knob
/// (an unset knob stays out of the request, a zero one does not).
nlohmann::json model_info_to_json(const ModelInfo& m);


/// Apply the fields a request carries to a model.
///
/// A field the request does not carry is left alone: a partial request must
/// not silently reset it. A `null` clears a value that was set - that is how
/// the settings page says "do not send a temperature any more".
bool apply_model_json(const nlohmann::json& e, ModelInfo* m, std::string* err);


/// One model, as the settings page needs it: the name, the configuration
/// tea_a2 would write for it, and where the numbers came from.
inline nlohmann::json model_to_json(const DiscoveredModel& m) {
  nlohmann::json j = nlohmann::json::object();
  j["id"] = m.id;
  j["max_context_tokens"] = m.max_context_tokens;
  j["max_output_tokens"] = m.max_output_tokens;
  j["supports_tools"] = m.supports_tools;
  j["supports_reasoning"] = m.supports_reasoning;
  j["supports_vision"] = m.supports_vision;
  j["note"] = m.note;
  j["source"] = m.source;
  j["in_config"] = m.in_config;
  return j;
}


// ---------------------------------------------------------------------------
// What one turn is asked to do.
//
// The HTTP handler fills it from the request; the hand-off (a message that
// waited for the running turn to end) copies the spec of that turn and swaps
// in the new message. Keeping it in one struct is what makes the hand-off
// possible at all: the next turn has to run under the same provider, the same
// tools and the same fences as the turn it follows.
// ---------------------------------------------------------------------------
struct TurnSpec {
  std::string workspace_id;
  /// The session the turn belongs to. Empty => a new session is created.
  std::string session_id;
  /// The title of a new session created for this turn ("自检"). Empty => the
  /// title is derived from the message, as before.
  std::string session_title;
  std::string message;
  /// The attachments of the message, as the data URLs the caller sent. They
  /// are decoded and stored when the turn starts (the workspace is not open
  /// before that).
  std::vector<std::string> image_payloads;
  std::string provider;
  std::string model;
  std::string system_prompt;
  std::vector<std::string> tools;
  bool tools_given = false;
  /// The role the caller named (empty => the workspace's current role).
  std::string role_id;
  /// Run the turn **without** a role. The nightly journal round is not a
  /// stage of the operator's work: it is the machine writing the day down,
  /// and a read-only stage must not be able to stop that.
  bool skip_role = false;
  /// The role this turn runs under, resolved when the turn started and frozen
  /// for the turn: switching the role applies to the *next* turn.
  std::shared_ptr<const Role> role;
  std::string task_id;
  std::string task_context;
  std::vector<std::string> allow_paths;
  ExecPolicy exec_policy;
  /// The approval rules of this turn (see approval.h). Empty => nothing is
  /// gated.
  ApprovalPolicy approval_policy;
  nlohmann::json knob_overrides = nlohmann::json::object();
  TurnBudget budget;
  /// The chain of tea_a2 instances this turn belongs to, ending with this one.
  /// It reaches toolkit_exec as $TEA_A2_CHAIN, so a command that drives
  /// another a2 carries the chain back and a loop is refused (see pre_route).
  std::string a2_chain;
  /// The id of the request that started the turn. Every frame of the turn
  /// carries it.
  std::string request_id;
  /// The queued message this turn was started for (empty => the user sent it
  /// directly). The UI uses it to take that message off its queue strip.
  std::string queue_id;
  /// Called once, when the turn is over, with the turn's last word (its
  /// handle json: the state, the stop reason, the turn id). The nightly
  /// journal round uses it to account for itself AFTER it ended - a round
  /// that was cut off by the budget is not a round that wrote the day down.
  /// It runs in the turn's own worker thread, so it must be quick and must
  /// not touch the turn's own locks.
  std::function<void(const nlohmann::json&)> on_complete;
}
;


/// Why a turn could not be started: the status and the code the HTTP layer
/// answers with.
struct TurnError {
  int status = 500;
  std::string code;
  std::string message;
}
;


// ---------------------------------------------------------------------------
// One streaming chat turn.
//
// The turn outlives the connection that started it. Every event is kept in a
// bounded log with a sequence number, so a browser that is closed, put to sleep
// or reopened on another machine can ask whether the session still has a turn
// running (GET /api/chat/turn) and re-attach (POST /api/chat/attach): it gets
// the frames it missed and then follows live. A disconnect therefore *detaches*
// one subscriber; only /api/chat/stop, a newer turn on the same session, or
// shutting the server down cancels the work.
// ---------------------------------------------------------------------------
struct ChatTurn {
  std::string session_id;
  std::string workspace_id;
  std::string started_at;
  /// The handle: the id the caller keeps when it submitted the turn and walked
  /// away. It is the same id the trajectory uses, so one string answers both
  /// "how did it go?" and "what did it do?".
  std::string turn_id;
  /// When the turn started (ms since the epoch): the status says how long it
  /// has been going.
  int64_t started_ms = 0;
  /// Where the audit trail of this turn lives, so the status can report the
  /// files it changed without making the caller look it up.
  std::string trajectory_path;
  /// The id of the request that started this turn. Every frame of the turn
  /// carries it, so a frame can be traced back to the call that caused it.
  std::string request_id;
  Workspace workspace;
  Session session;

  mutable std::mutex mu;
  std::condition_variable cv;
  /// Every frame this turn produced, verbatim (`data: {...}\n\n`), oldest first.
  /// This is both the write buffer for attached clients and the replay log.
  std::deque<std::string> log;
  /// Sequence number of `log.front()`. Dropping frames from the front raises it.
  long long log_base = 1;
  std::size_t log_bytes = 0;
  /// Frames dropped from the front. A client that asks for one of them is told to
  /// resync from the persisted session instead of being shown a silent gap.
  long long log_dropped = 0;
  /// Sequence number the next event will carry.
  long long next_seq = 1;
  bool closed = false;
  /// The state of the turn: "running" while the worker works, then "done",
  /// "failed", "stopped" (the caller asked it to stop) or "budget" (a ceiling
  /// was reached - that is not a failure, see agent.cpp).
  std::string state = "running";
  /// The frame that says how the turn ended (the `done` one, or the `error`
  /// one). It carries the answer, the usage, the metrics and the stop reason,
  /// so the status can answer without replaying the stream.
  nlohmann::json outcome = nlohmann::json::object();
  std::atomic<bool> cancel{false};
  /// The messages the user typed while this turn was running. The queue belongs
  /// to the **session**, not to this turn: a message that waits for the turn to
  /// end has to outlive it. This turn adopts the ones that ask to be inserted
  /// *now*; the others start a turn of their own once this one is over. See
  /// insert_queue.h.
  std::shared_ptr<InsertQueue> queue;
  /// What this turn was asked to do. The hand-off to the next turn copies it.
  std::shared_ptr<const TurnSpec> spec;
  /// True while this turn is handing the session over to the next one: the
  /// next turn takes the slot of this one in the server's table, and this turn
  /// is on its way out. It is not "a turn that is being replaced" - nothing is
  /// cancelled, the work is already done.
  std::atomic<bool> handing_over{false};
  std::thread worker;

  /// One attached HTTP response: which frame it wants next.
  struct Subscriber {
    long long cursor = 1;
  };

  /// Live attached responses. Bounded, because each one pins an HTTP worker
  /// thread for its whole life (see max_subscribers_per_turn()): a page that
  /// reconnects in a loop must be refused, not allowed to starve every other
  /// request of the server.
  int subscribers = 0;

  /// Attach one more reader.
  ///
  /// `replay_only` is for a turn that already finished: its frames are still
  /// in the buffer, and a caller that comes back later is exactly who should
  /// read them. Only the number of readers is capped - each one pins an HTTP
  /// worker thread for as long as it lives.
  bool add_subscriber(bool replay_only = false);

  void remove_subscriber();

  int subscriber_count() const;

  /// How much replay memory this turn holds. The server keeps the sum of the
  /// finished handles under a ceiling (see kTurnHandleTotalBytes).
  std::size_t buffered_bytes() const;

  ~ChatTurn();

  void emit_event(const nlohmann::json& event);

  void close();

  bool finished() const;

  /// What GET /api/chat/turn reports. `running` is the only field the UI needs in
  /// order to decide whether to re-attach; the rest explains the replay window.
  nlohmann::json status_json() const;

  /// Watch the frames as they go by. The one that says how the turn ended
  /// decides the state and fills in the outcome, so the status endpoint can
  /// answer "how did it go?" without replaying the stream.
  void observe_event(const nlohmann::json& event);

  /// The files this turn actually changed, taken from the audit trail. Read
  /// from disk and **outside** the lock: the recorder writes that file, and
  /// the worker needs this mutex for every frame it emits.
  nlohmann::json changed_files() const;

  /// One approval this turn is waiting for: the action is held at the gate
  /// until a person decides it. See approval.h.
  struct PendingApproval {
    std::string approval_id;
    std::string tool;
    std::string rule_id;
    std::string reason;
    nlohmann::json arguments;
    long long timeout_ms = 0;
    std::string expires_at;
    bool decided = false;
    ApprovalOutcome outcome = ApprovalOutcome::kDeny;
  };
  mutable std::mutex approval_mu;
  std::condition_variable approval_cv;
  std::map<std::string, std::shared_ptr<PendingApproval>> pending_approvals;

  /// The gate the turn waits at. The request is already published as a
  /// frame by the agent; here it is registered, waits for a person, and
  /// returns what they decided. No answer before the deadline => kTimeout;
  /// the turn being stopped => kCancelled. Either way the action does not
  /// run.
  ApprovalOutcome await_approval(const ApprovalRequest& request);

  /// The decision of a person (or of whoever drives the turn): 200 when this
  /// call decided it, 404 when no such approval is waiting, 409 when it was
  /// already decided. `rule_id` is the rule that asked (for "always allow").
  int resolve_approval(const std::string& approval_id, ApprovalOutcome outcome,
                       std::string* rule_id);

  /// The approvals a turn is waiting for right now (for the status handle).
  nlohmann::json pending_approvals_json() const;

  /// The handle's status: what `GET /api/turns/<id>` answers. It is the
  /// answer to "how did it go?" without replaying the stream: the state, the
  /// result, the usage, the metrics and the files that changed.
  nlohmann::json handle_json(bool with_files = true) const;

  /// Called repeatedly by httplib for one attached response; returns false to end
  /// it. Frames are copied out under the lock and written outside it, so a slow
  /// client cannot stall the worker or the other subscribers.
  bool pump(httplib::DataSink& sink, const std::shared_ptr<Subscriber>& sub);
}
;


/// Reserves one subscriber slot on a turn and releases it when the owning HTTP
/// response is destroyed - which also happens when httplib gives up on a client
/// that vanished without a FIN.
struct SubscriberSlot {
  std::shared_ptr<ChatTurn> turn;
  bool global_slot = false;
  SubscriberSlot(std::shared_ptr<ChatTurn> t, bool sse_slot);
  ~SubscriberSlot();
}
;


/// Set the answer up to follow a turn: the frames after `since`, then the
/// live ones.
///
/// Used by /api/chat/attach and by the idempotent replay (a retry of a
/// request whose answer was a stream finds the turn it started and follows
/// that one). `replay_only` allows a turn that already finished: its frames
/// are still in the buffer, and a caller that comes back later is exactly
/// who should read them.
bool follow_turn(const httplib::Request& req, httplib::Response& res,
                  const std::shared_ptr<ChatTurn>& turn, long long since,
                  bool replay_only);


/// A download name that survives every browser, shell and filesystem: ASCII only,
/// no separators, and a UTC stamp so two downloads do not collide.
std::string ascii_archive_name(const std::string& workspace, const std::string& rel);


/// Send a file to the client as an attachment (or inline), streamed from disk
/// so that a big file never has to sit in memory. Returns false when the file
/// cannot be opened; the caller sends the error then.
bool stream_file_attachment(httplib::Response& res, const std::string& path,
                             bool inline_file);


/// Quote one scalar for the YAML we generate. Single quotes are literal in YAML
/// (the only escape is '' for a quote), so a pasted API key cannot inject a new
/// mapping key or a new document node into the config.
inline std::string yaml_single_quote(const std::string& value) {
  std::string out = "'";
  for (std::size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (c == '\'') {
      out += "''";
    } else {
      out += c;
    }
  }
  out += "'";
  return out;
}


/// The first-run "quick setup": pick a well-known provider, paste its API
/// key, and the server asks that provider for its model list. That single
/// request both checks the key (401/403 means the key is wrong and nothing is
/// written) and says what to put into the generated provider.yaml.

/// One model of a generated provider.yaml: its name and the literal lines
/// under it (the window sizes and the capability flags).
struct QuickstartModel {
  std::string name;
  std::vector<std::string> lines;
};

/// A model name as a YAML key: plain when it can be, single-quoted when the
/// name carries a character YAML gives a meaning to (Ollama's `llama3:latest`
/// has a colon; a name that is only digits would be read as a number).
std::string quickstart_yaml_key(const std::string& key);

/// The first-run "I only have an API key" config: a header, one provider, its
/// models and a footer. The text is written out as it is, because the point
/// of the file is that the user can read it and edit it afterwards.
std::string quickstart_config_yaml(const std::string& header,
                                   const std::string& provider,
                                   const std::string& api_url,
                                   const std::string& api_key,
                                   const std::vector<std::string>& provider_lines,
                                   const std::vector<QuickstartModel>& models);


/// One well-known provider the first-run quick setup offers.
///
/// `id` is what POST /api/config/quickstart takes and the provider key in the
/// generated provider.yaml; `name` is what the picker shows. `api_url` is the
/// default endpoint; an empty one means the key decides (Xiaomi MiMo runs two
/// gateways, see quickstart_api_url). `preferred_model` - when the provider
/// offers it - is moved to the front of the discovered list, because the
/// first model is the default one.
struct QuickstartProvider {
  std::string id;
  std::string name;
  std::string api_url;
  std::string key_hint;
  std::string hint;
  std::string preferred_model;
};

const std::vector<QuickstartProvider>& quickstart_providers();

const QuickstartProvider* find_quickstart_provider(const std::string& id);

std::string quickstart_provider_ids();

std::vector<std::string> quickstart_provider_lines(const QuickstartProvider& p,
                                                          const std::string& api_key);

/// The endpoint for this provider. Xiaomi MiMo runs two gateways and the key
/// says which one it is: the pay-as-you-go API (api.xiaomimimo.com, an
/// `sk-…` key) and the Token Plan subscription gateway
/// (token-plan-cn.xiaomimimo.com, a `tp-…`/`ttp-…` key). They cannot be
/// mixed - a Token Plan key on the pay-as-you-go gateway answers 401, and the
/// other way round too.
std::string quickstart_api_url(const QuickstartProvider& p, const std::string& api_key);

/// The discovered models as the `models:` block of provider.yaml. The lines
/// are what the provider said (or what tea_a2 knows about the name), and the
/// provider's preferred model - if it offers it - is moved to the front: the
/// first model in the file is the default one.
std::vector<QuickstartModel> quickstart_models_from_discovery(
    const QuickstartProvider& p, const std::vector<DiscoveredModel>& found);

/// provider.yaml holds an API key. New files are created with the process umask

/// (usually 0644, world-readable); tighten it to owner-only where the OS has
/// POSIX permissions. Best effort: a filesystem without chmod is not an error.
inline void restrict_file_permissions(const std::string& path) {
#ifndef _WIN32
  ::chmod(path.c_str(), 0600);
#else
  (void)path;
#endif
}


/// Guard for the wipe (POST /api/destroy): never hand a filesystem root, an
/// empty string or a relative path to a recursive delete. The list of targets is
/// built by us, so this is the last line of defence rather than a policy.
inline bool is_wipeable_path(const std::string& path) {
  const std::string p = trim(path);
  if (p.size() < 2) return false;                    // "", "/", "."
  if (p == "/" || p == "\\") return false;
#ifdef _WIN32
  // "C:\", "C:/", "C:" - a drive root, not a directory inside it.
  if (p.size() <= 3 && p[1] == ':') return false;
  if (p.compare(0, 2, "\\\\") == 0 && p.find('\\', 2) == std::string::npos) return false;
#else
  if (p[0] != '/') return false;                     // relative: resolved against cwd
#endif
  return true;
}


inline const WebAsset* find_embedded_asset(const std::string& path) {
  for (std::size_t i = 0; i < kWebAssetCount; ++i) {
    if (path == kWebAssets[i].path) return &kWebAssets[i];
  }
  return nullptr;
}

// ---------------------------------------------------------------------------
// The MQTT control channel, and the state the routes live in
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
/// Everything the MQTT control channel owns, in one place so the teardown
/// order is explicit: the client stops first (no more callbacks), then the
/// command worker, then the sidecar.
struct MqttRuntime {
  MqttClient client;
  TunnelController tunnel;
  CommandHandler handler;

  void shutdown();
};

struct ApiServer::Impl {
  AppConfig* config = nullptr;
  ToolRegistry* tools = nullptr;
  WorkspaceRegistry* registry = nullptr;
  /// The MCP servers of the `mcp:` section (null => none configured).
  McpRegistry* mcp = nullptr;

  httplib::Server server;
  std::thread listen_thread;
  std::atomic<bool> listen_returned{false};
  bool listen_ok = false;
  int64_t started_ms = 0;
  std::string web_dir;
  /// The shared secret for /api/exec (see ServerOptions::api_token).
  std::string api_token;
  /// The MQTT control channel; null when --mqtt was not given.
  std::unique_ptr<MqttRuntime> mqtt;

  /// Can this process write into the tea home? Probed once at start-up: the
  /// workspace index and the global log live there, and they are lost - with
  /// no error anywhere - when it cannot.
  bool tea_home_writable = true;
  std::string tea_home_error;

  /// The answers of the requests that carried an idempotency key, so a
  /// retry gets the same answer instead of making the machine work twice.
  std::unique_ptr<IdempotencyStore> idempotency;

  /// Set when the process is on its way out and the running turns are being
  /// given time to finish (see main.cpp). New turns are refused while it is
  /// set: a turn that starts now would be killed by the exit anyway.
  std::atomic<bool> draining{false};

  std::mutex mu;  // guards registry access and `turns`
  std::map<std::string, std::shared_ptr<ChatTurn>> turns;
  /// The same turns, by their handle. A turn stays here after it finished, so
  /// a caller that submitted it asynchronously can still ask "how did it go?"
  /// long after the connection is gone.
  std::map<std::string, std::shared_ptr<ChatTurn>> turns_by_id;
  /// The handles in the order they were created (oldest first), so the oldest
  /// finished turn can be dropped when the retention limit is reached.
  std::deque<std::string> turn_handles;
  /// Turns displaced by a newer turn on the same session. ~ChatTurn joins its
  /// worker, so these are kept alive here and only destroyed outside `mu`:
  /// joining under the lock would freeze every other request for as long as
  /// the old worker is still stuck (e.g. in a long tool call).
  std::vector<std::shared_ptr<ChatTurn>> retired;

  /// The turns the durable records know about, by handle. A turn that ended
  /// normally is here too - the audit trail outlives the process, so the
  /// handle still answers after a restart. The ones that did **not** end
  /// normally (cut off, failed) are what the recovery list is made of.
  std::map<std::string, RecoveredTurn> recovered_turns;
  /// The scan ran already. The records do not change while the process runs,
  /// so it is done once - unless a caller asks for a fresh one.
  bool recovery_scanned = false;
  /// The recovery state of the sessions that were asked about, with the
  /// fingerprint of the records it was computed from. The UI asks about the
  /// last turn of the open session every couple of seconds; re-reading the
  /// trajectory file (which can be megabytes) that often is wasteful, and the
  /// answer only changes when the records do.
  struct SessionRecovery {
    std::string stamp;     // the fingerprint of the records
    nlohmann::json value;  // null => there is nothing to recover
  };
  std::map<std::string, SessionRecovery> session_recovery;
  /// The scan's own lock: it reads files (slow) and it must not run twice at
  /// the same time. A caller that arrives while the background scan is
  /// running waits for it instead of reading the same files again.
  std::mutex recovery_mu;
  std::condition_variable recovery_cv;
  bool recovery_running = false;
  /// The background scan (started with the server). Joined in stop().
  std::thread recovery_thread;

  /// The nightly journal round (docs/memory-design.md R1): at the hour the
  /// operator set, the agent is asked to write the day down. The check runs
  /// in the background - the server answers requests while it waits - and it
  /// costs one model call for a workspace that was used that day.
  std::thread journal_thread;
  std::mutex journal_mu;
  /// The local day each workspace's old day pages were archived on. The
  /// sweep runs once a day: the pages are the memory, and moving them is not
  /// something to do every minute.
  std::map<std::string, std::string> journal_archived;
  std::condition_variable journal_cv;
  bool journal_stop = false;
  /// The nightly rounds this process started, per workspace: the day they
  /// ran for and how many attempts that day had. The state file is the
  /// durable record; this map is what keeps a run_dir that cannot be written
  /// (a read-only mount, a full disk) from turning the check into one round
  /// per minute - the failure that made the nightly session pile up - and
  /// what bounds the retries when the record could not be written at all.
  /// Guarded by `journal_mu`.
  struct JournalFired {
    std::string day;
    int attempts = 0;
  };
  std::map<std::string, JournalFired> journal_fired;
  /// The workspaces whose nightly record could not be written. For those the
  /// in-process count is the only thing that knows how many rounds a day had
  /// - so it is the one that is believed.
  std::set<std::string> journal_record_broken;

  /// The messages that are waiting for a turn, per session. The queue belongs
  /// to the **session**, not to the turn: a message that waits for the turn to
  /// end has to outlive it.
  std::map<std::string, std::shared_ptr<InsertQueue>> session_queues;
  /// How the last turn of a session was configured. A message that waited for
  /// that turn to end starts its own turn under the same provider, the same
  /// tools and the same fences - the caller said nothing about them.
  std::map<std::string, std::shared_ptr<const TurnSpec>> session_specs;
  /// Serialises the hand-over (a queued message starting the next turn). Two
  /// of them at once would start two turns for one session. Taken before
  /// `mu`, never the other way round.
  std::mutex handover_mu;

  /// The shells this server hands out (the web terminal). Independent of the
  /// agent: no model, no tools, no sessions.
  ShellRegistry shells;

  /// Live voice-input streams (one FunASR 2pass websocket per recording), by
  /// session id. Guarded by `asr_mu`; a session is dropped when it finished and
  /// the browser stopped asking, or when a new one starts and it is long idle.
  std::mutex asr_mu;
  std::map<std::string, std::shared_ptr<FunasrStream>> asr_sessions;
  unsigned long long asr_session_seq = 0;
  /// Cached answer of "is the FunASR websocket server reachable" - the UI asks
  /// through /api/providers and /api/asr/status, and probing on every call
  /// would add a handshake to a page load. Guarded by `asr_probe_mu`.
  std::mutex asr_probe_mu;
  std::string asr_probe_url;
  int64_t asr_probe_at_ms = 0;
  bool asr_probe_ok = false;
  std::string asr_probe_err;
  /// Is `funasr_ws` reachable right now (cached for a couple of seconds)?
  bool asr_funasr_reachable(const AsrConfig& asr, std::string* err);

  /// Cached answer of "is the TTS websocket server reachable" (the UI asks
  /// through /api/providers before offering the speak toggle). Guarded by
  /// `tts_probe_mu`.
  std::mutex tts_probe_mu;
  std::string tts_probe_url;
  int64_t tts_probe_at_ms = 0;
  bool tts_probe_ok = false;
  std::string tts_probe_err;
  bool tts_ws_reachable(const TtsConfig& tts, std::string* err);

  /// Workspace token usage, summed from the trajectory files. One entry per
  /// file, keyed by name and validated by size + mtime: a request only re-reads
  /// the trajectory that changed (the session that just finished), so the
  /// totals stay cheap enough to refresh after every turn. Guarded by
  /// `tokens_mu`; a workspace that no longer exists is dropped on the next GC
  /// of the map.
  struct WorkspaceTokenFile {
    uint64_t size = 0;
    std::string mtime;
    TrajectoryTokens tokens;
  };
  struct WorkspaceTokensCache {
    std::map<std::string, WorkspaceTokenFile> files;
  };
  std::mutex tokens_mu;
  std::map<std::string, WorkspaceTokensCache> tokens_cache;



  // ---- helpers -----------------------------------------------------------
  void install_routes();

  void install_meta_routes(httplib::Server& svr);
  void install_config_routes(httplib::Server& svr);
  void install_workspace_routes(httplib::Server& svr);
  void install_session_routes(httplib::Server& svr);
  void install_memory_routes(httplib::Server& svr);
  void install_workspace_data_routes(httplib::Server& svr);
  void install_chat_routes(httplib::Server& svr);
  void install_shell_routes(httplib::Server& svr);
  void install_dirs_routes(httplib::Server& svr);
  void handle_config_status(const httplib::Request& req, httplib::Response& res);
  void handle_config_reload(const httplib::Request& req, httplib::Response& res);
  void handle_config_quickstart_list(const httplib::Request& req, httplib::Response& res);
  void handle_config_quickstart(const httplib::Request& req, httplib::Response& res);
  void handle_config_providers(const httplib::Request& req, httplib::Response& res);
  void handle_config_tools(const httplib::Request& req, httplib::Response& res);
  void handle_config_servers(const httplib::Request& req, httplib::Response& res);
  void handle_config_refresh(const httplib::Request& req, httplib::Response& res);
  void handle_config_root_5(const httplib::Request& req, httplib::Response& res);
  void handle_config_status_2(const httplib::Request& req, httplib::Response& res);
  void handle_chat_root_4(const httplib::Request& req, httplib::Response& res);
  void handle_chat_turns(const httplib::Request& req, httplib::Response& res);
  void handle_chat_cancel(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_workspaces_2(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_destroy_2(const httplib::Request& req, httplib::Response& res);
  void handle_meta_root_2(const httplib::Request& req, httplib::Response& res);
  void handle_meta_health(const httplib::Request& req, httplib::Response& res);
  void handle_meta_errors(const httplib::Request& req, httplib::Response& res);
  void handle_meta_capabilities(const httplib::Request& req, httplib::Response& res);
  void handle_meta_tool_errors(const httplib::Request& req, httplib::Response& res);
  void handle_shell_shell(const httplib::Request& req, httplib::Response& res);
  void handle_shell_sessions(const httplib::Request& req, httplib::Response& res);
  void handle_config_config(const httplib::Request& req, httplib::Response& res);
  void handle_config_chat(const httplib::Request& req, httplib::Response& res);
  void handle_config_root(const httplib::Request& req, httplib::Response& res);
  void handle_config_root_2(const httplib::Request& req, httplib::Response& res);
  void handle_config_root_3(const httplib::Request& req, httplib::Response& res);
  void handle_config_root_4(const httplib::Request& req, httplib::Response& res);
  void handle_config_transcribe(const httplib::Request& req, httplib::Response& res);
  void handle_asr_stream_start(const httplib::Request& req, httplib::Response& res);
  void handle_asr_stream_chunk(const httplib::Request& req, httplib::Response& res);
  void handle_asr_stream_finish(const httplib::Request& req, httplib::Response& res);
  void handle_asr_stream_events(const httplib::Request& req, httplib::Response& res);
  void handle_asr_stream_cancel(const httplib::Request& req, httplib::Response& res);
  void handle_tts_status(const httplib::Request& req, httplib::Response& res);
  void handle_tts_synthesize(const httplib::Request& req, httplib::Response& res);
  void handle_chat_chat(const httplib::Request& req, httplib::Response& res);
  bool chat_same_session_policy(httplib::Response& res, const std::string& message,
                                    const nlohmann::json& images_json,
                                    const std::string& requested_session, bool interrupt,
                                    InsertMode insert_mode, bool async_submit,
                                    const std::string& provider,
                                    const std::string& model,
                                    bool effort_given,
                                    const std::string& effort);
  bool chat_build_turn_spec(const httplib::Request& req, httplib::Response& res,
                              const nlohmann::json& body, const std::string& message,
                              const std::string& workspace_id,
                              const std::string& requested_session, TurnSpec* spec);
  void handle_chat_recovery(const httplib::Request& req, httplib::Response& res);
  void handle_chat_root(const httplib::Request& req, httplib::Response& res);
  void handle_chat_root_2(const httplib::Request& req, httplib::Response& res);
  void handle_chat_root_3(const httplib::Request& req, httplib::Response& res);
  void handle_chat_turn(const httplib::Request& req, httplib::Response& res);
  void handle_chat_attach(const httplib::Request& req, httplib::Response& res);
  void handle_chat_approval(const httplib::Request& req, httplib::Response& res);
  void handle_chat_stop(const httplib::Request& req, httplib::Response& res);
  void handle_chat_queue(const httplib::Request& req, httplib::Response& res);
  void handle_chat_queue_2(const httplib::Request& req, httplib::Response& res);
  void handle_session_root(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_2(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_3(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_4(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_5(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_6(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_7(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_8(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_9(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_10(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_11(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_12(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_13(const httplib::Request& req, httplib::Response& res);
  void handle_session_root_14(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_workspaces(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root_2(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root_3(const httplib::Request& req, httplib::Response& res);
  void handle_dirs_root(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root_4(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root_5(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root_6(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root_7(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root_8(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_destroy(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root_9(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root_10(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_root_11(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_settings(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_settings_update(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_logs(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_archive(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_bundle(const httplib::Request& req, httplib::Response& res);
  void handle_workspace_bundle_import(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_2(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_3(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_6(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_7(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_8(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_9(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_10(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_11(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_12(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_13(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_14(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_15(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_16(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_17(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_18(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_19(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_20(const httplib::Request& req, httplib::Response& res);
  void handle_memory_root_21(const httplib::Request& req, httplib::Response& res);
  void handle_meta_call(const httplib::Request& req, httplib::Response& res);
  void handle_meta_doc(const httplib::Request& req, httplib::Response& res);
  void handle_meta_root(const httplib::Request& req, httplib::Response& res);
  void handle_meta_status(const httplib::Request& req, httplib::Response& res);
  void handle_meta_exec(const httplib::Request& req, httplib::Response& res);
  void handle_shell_session(const httplib::Request& req, httplib::Response& res);
  void handle_shell_root(const httplib::Request& req, httplib::Response& res);
  void handle_shell_root_2(const httplib::Request& req, httplib::Response& res);
  void handle_shell_root_3(const httplib::Request& req, httplib::Response& res);
  void handle_shell_root_4(const httplib::Request& req, httplib::Response& res);
  void handle_shell_root_5(const httplib::Request& req, httplib::Response& res);
  void handle_shell_root_6(const httplib::Request& req, httplib::Response& res);
  void handle_shell_root_7(const httplib::Request& req, httplib::Response& res);

  /// Read the durable records and remember the turns they describe.
  ///
  /// The scan runs once per process - the records do not change while it runs
  /// - and `refresh` forces another one. The file reads happen outside `mu`;
  /// only the result is stored under it.
  void scan_recovery(bool refresh);

  /// The turn with this handle, as the records describe it. False when the
  /// records never heard of it.
  bool find_recovered_turn(const std::string& turn_id, RecoveredTurn* out);

  /// The nightly journal round: the background loop that asks the workspaces
  /// that were used today to write the day down.
  void journal_nightly_loop();
  void journal_nightly_check();
  /// The hour at which this workspace wants its nightly round: the machine's
  /// setting, overridden by the workspace's own settings.yaml (the layering
  /// the workspace itself uses). -1 when the round is switched off
  /// (journal_nightly_enabled, default false) or the hour is out of range.
  int journal_nightly_hour_for(const WorkspaceEntry& entry) const;
  /// The round itself: a turn that writes the day down. The answer says what
  /// happened - "fired" with the turn id, or why it did not run.
  nlohmann::json journal_nightly_fire(const std::string& workspace_id, const std::string& day);
  /// How many rounds this day has already had. The durable record knows them;
  /// when it could not be written (a read-only run_dir, a full disk), this
  /// process is the only one that knows - so its count is used then, and only
  /// then.
  int journal_nightly_attempts(const std::string& workspace_id, const std::string& day,
                                const NightlyJournalState& state);
  /// Write the round's account down: the durable record and, when that could
  /// not be written, the note that this process is now the only one who knows.
  bool journal_nightly_record(const std::string& workspace_id, const std::string& run_dir,
                              const NightlyJournalState& state);

  /// What the records say about the last turn of a session. False when the
  /// last turn ended normally (or the user stopped it).
  bool recover_session_state(const std::string& session_id, nlohmann::json* out);

  /// The pre-routing hook: the request gets its id, and the peer channel is
  /// kept behind its token. See the definition for why it is one function.
  httplib::Server::HandlerResponse pre_route(const httplib::Request& req,
                                             httplib::Response& res);

  /// Start a turn: build it, register it and let it work. The HTTP handler
  /// and the hand-off (a queued message starting the next turn) both come
  /// here, so a turn looks the same whoever started it.
  std::shared_ptr<ChatTurn> launch_turn(const TurnSpec& spec, TurnError* err);

  /// Start the next turn of a session's queue: the oldest waiting message
  /// becomes a turn of its own. `previous` is the turn that just ended (it
  /// carries the spec to copy); null means "use the session's last spec".
  std::shared_ptr<ChatTurn> start_next_queued_turn(const std::string& session_id,
                                                    const std::shared_ptr<ChatTurn>& previous);

  /// The queue of a session has messages and no turn is running for it: start
  /// the next one. The safety net for a message that arrived while the turn
  /// was winding down.
  void start_queued_turn_if_idle(const std::string& session_id);

  /// Run the web tools the model asked for, put the results back into the
  /// request and let the caller ask the model again.
  ///
  /// Returns true when a round was run. Only the web tools are executed here:
  /// a call to anything else belongs to the caller, who asked for a model call
  /// and not for an agent.
  ///
  /// It is a method (and not a lambda in the route) because the streaming
  /// route runs it *after* the route handler returned - everything it touches
  /// has to outlive that, so it is passed in explicitly.
  bool run_web_tools(ChatRequest* req, ChatResult* result, const ProviderInfo* provider,
                     const ModelInfo* model_info, bool echo_reasoning, int* web_calls,
                     nlohmann::json* trail, bool enabled);

  /// The turn currently owning `session_id`, if any. Never prunes and never
  /// joins: callers must not hold `mu` while a ChatTurn dies (its destructor
  /// joins the worker, which may still be inside a long tool call).
  std::shared_ptr<ChatTurn> find_turn(const std::string& session_id);

  /// The turn with this handle, if it is still known. Never prunes and never
  /// joins: callers must not hold `mu` while a ChatTurn dies (its destructor
  /// joins the worker, which may still be inside a long tool call).
  std::shared_ptr<ChatTurn> find_turn_by_id(const std::string& turn_id);

  /// Keep the handles of the finished turns queryable for a while: a caller
  /// that submitted a turn asynchronously comes back later to ask how it went.
  /// The oldest finished ones are dropped first; a running turn is never
  /// dropped, however old it is.
  /// With `mu` held: drop the oldest finished handle (running handles are
  /// rotated to the back untouched, a stale id is dropped on the way). False
  /// when every handle still has a turn that is running.
  bool drop_oldest_finished_locked(std::vector<std::shared_ptr<ChatTurn>>* graveyard);

  /// The replay memory of the finished handles, in bytes. At most
  /// kTurnHandleRetention turns, and only read when a handle is added.
  std::size_t finished_handle_bytes_locked() const;

  void prune_handles_locked(std::vector<std::shared_ptr<ChatTurn>>* graveyard);

  /// The queue of one session (created on demand). Callers must hold `mu`.
  std::shared_ptr<InsertQueue> queue_for_locked(const std::string& session_id);

  /// The queue of one session, or null when the session never had one.
  std::shared_ptr<InsertQueue> session_queue(const std::string& session_id);

  /// Put a message into the session's queue. Returns false when no turn is
  /// running for that session: the caller then starts a turn for the message
  /// instead of queueing it.
  ///
  /// The check and the push are one step: a message must not slip into a
  /// queue that nobody will ever read.
  bool queue_message(const std::string& session_id, const QueuedPrompt& prompt);

  /// Drop the queue of a session when nothing is waiting in it any more.
  ///
  /// Not while a turn is running for that session: the turn adopts "insert
  /// now" messages from **this** queue, and a second queue object would hide
  /// them from it.
  void drop_empty_queue_locked(const std::string& session_id);

  bool session_turn_running(const std::string& session_id);

  /// Number of turns that are still working. Every one of them keeps a worker
  /// thread and a replay buffer alive, so the total is capped.
  int active_turn_count();

  /// Open a workspace by id, or answer 404. Every route that works on one
  /// workspace does the same two steps, so they share this helper.
  bool open_workspace_or_404(const std::string& id, Workspace* out, httplib::Response& res,
                             std::string* err);

  /// The workspace of a route, without a JSON body. Every route that works on
  /// one workspace did these two steps the same way; this is that, once.
  bool route_workspace(const httplib::Request& req, httplib::Response& res, Workspace* ws,
                       std::string* err);

  /// The JSON body and the workspace of a route, in one step: the 400/404 is
  /// sent here and the route stops.
  bool route_input(const httplib::Request& req, httplib::Response& res, nlohmann::json* body,
                   Workspace* ws, std::string* err);

  /// The shell session named by the route id, or a 404 and nullptr.
  std::shared_ptr<ShellSession> shell_session_or_404(const std::string& id,
                                                     httplib::Response& res);

  /// The workspace that holds the session named in the route's matches[1], or
  /// a 404. Every session route starts with these two steps.
  bool route_session_workspace(const httplib::Request& req, httplib::Response& res, Workspace* ws,
                               std::string* err);

  /// Load the session named in the route's matches[1] from its workspace, or
  /// answer 404.
  bool load_session_or_404(Workspace* ws, const std::string& id, Session* session,
                           httplib::Response& res, std::string* err);

  /// The session named in the route's matches[1] and the workspace it lives
  /// in, in one step - or a 404 and the route stops.
  bool route_session(const httplib::Request& req, httplib::Response& res, Workspace* ws,
                     Session* session, std::string* err);

  /// The provider with this name, or a 404 and nullptr.
  const ProviderInfo* route_provider_or_404(const std::string& name, httplib::Response& res);

  /// The provider a request body names (or the active one), checked for a
  /// key: the 400/409 is sent here and the route stops.
  const ProviderInfo* body_provider_or_error(const nlohmann::json& body,
                                             httplib::Response& res);

  /// The tool calls of a chat result, in the shape the API returns them.
  nlohmann::json tool_calls_json(const ChatResult& result);

  /// The workspace registry's entries, copied under `mu`.
  std::vector<WorkspaceEntry> snapshot_entries();

  /// Resolve the required 'path' of a workspace route inside `ws`: a 400 for a
  /// missing path and resolve_code/resolve_tag for a path outside the
  /// workspace are sent here, and the route stops.
  bool workspace_target(const std::string& rel, Workspace* ws, httplib::Response& res,
                        std::string* target, std::string* err, int resolve_code,
                        const char* resolve_tag);

  /// A resolved workspace path has to be a regular file; otherwise 404 is sent
  /// and the route stops.
  bool require_regular_file(const std::string& target, httplib::Response& res);

  /// The provider.yaml text, or 500 and the route stops.
  bool read_config_yaml(std::string* out, httplib::Response& res);

  /// The request body and its 'models' array, or the 400 is sent.
  bool route_models_body(const httplib::Request& req, httplib::Response& res,
                         nlohmann::json* body, nlohmann::json::const_iterator* it);

  /// A turn id that is safe to use in a path, or 400 and the route stops.
  bool require_turn_id(const std::string& turn_id, httplib::Response& res);

  /// The optional "insert" field of a chat request; 400 and false when it is
  /// not a known mode.
  bool parse_insert_mode_field(const nlohmann::json& body, InsertMode* mode,
                               httplib::Response& res);

  bool open_workspace(const std::string& id, Workspace* out, std::string* err);

  /// The history cleaner, run after a turn: it keeps the run_dir inside the
  /// budget the settings ask for and compresses what has gone cold.
  ///
  /// Silent and throttled on purpose: walking a run_dir is not free, and the
  /// person using the agent should not have to hear about it. The throttling is
  /// per workspace, so a busy workspace does not starve a quiet one.
  void maybe_gc_history(const Workspace& ws);

  /// The persona a workspace falls back to when `system_prompt.md` is empty:
  /// its own settings.yaml, else the machine-level default (tea_agent.yaml or
  /// the built-in rules). Trimmed, so it compares and displays predictably.
  std::string default_persona(const Workspace& ws) const;

  /// Everything the settings page needs to show and edit the workspace's
  /// system prompt: the override on disk (if any), the persona actually in
  /// effect (`current_prompt` - the editor shows that, not an empty box), what
  /// it falls back to, and the size/token cost of the prompt the next turn
  /// will really send.
  nlohmann::json system_prompt_info(const Workspace& ws);

  /// The role a turn runs under: the one the request names, or the one the
  /// workspace points at.
  ///
  /// The workspace pointer is read fresh, so a switch reaches the *next*
  /// turn - a turn that is already running keeps the role it started with.
  /// A request that names a role must name one that exists; the pointer may
  /// dangle (the role file was deleted), and then the turn runs without a
  /// role and says so in the log.
  /// The role a turn runs under. `named` is the role the caller asked for
  /// (empty => the workspace's current one, read fresh: switching the role
  /// applies to the next turn).
  std::shared_ptr<const Role> role_for_turn(const Workspace& ws, const std::string& named_in,
                                             std::string* err) const;

  /// Everything the role page needs: the roles of this workspace, the one the
  /// workspace is in, and the files that could not be parsed.
  nlohmann::json roles_info(const Workspace& ws);

  /// Write `yaml_text` as provider.yaml and reload it in place. Validation
  /// happens against a scratch file, so a bad config never replaces a working
  /// one (and never leaves the server without a config). On failure `res` is
  /// filled with the error and false is returned. `origin` only labels the log
  /// line; the YAML itself is never echoed back to the client.
  bool apply_config_yaml(const std::string& yaml_text, const std::string& origin,
                         httplib::Response& res);

  /// Make sure there is somewhere to work.
  ///
  /// A fresh install has no workspace: the person configures a provider (one
  /// API key through the quick setup, or an uploaded provider.yaml) and the
  /// UI then has nowhere to put the conversation - it asks for a workspace
  /// before the first chat. The home directory is the obvious default: it
  /// always exists, it is where the person already is, and it can be replaced
  /// by a real project later.
  ///
  /// Only ever used when the index is **empty**. An existing workspace is
  /// never touched, and the new one goes into the index, so the choice
  /// survives a restart.
  ///
  /// Returns the new entry as JSON; an empty object when nothing was done
  /// (there already is a workspace) or when it failed. A failure is not
  /// fatal: the provider is configured either way, and the UI still asks for
  /// a workspace - it just says why the default was not used.
  nlohmann::json ensure_default_workspace();

  /// What a wipe would delete, in the order it deletes them: the tea home
  /// (provider.yaml, tea_agent.yaml, workspaces.json, the global log) and each
  /// registered workspace's `.tea_agent_run` (sessions, trajectories, memory,
  /// per-workspace log). Project directories are never touched.
  nlohmann::json destroy_targets();

  /// Delete one target, recording the outcome instead of stopping at the first
  /// failure: a half-wiped tree is worse than a report that names what survived.
  static void wipe_one(const std::string& path, nlohmann::json* removed,
                       nlohmann::json* skipped, nlohmann::json* failed);

  /// Irreversible: remove every trace this agent left on the machine and drop
  /// the in-memory state, so the process behaves like a freshly started one
  /// without a provider.yaml (the UI then shows its first-run setup gate).
  nlohmann::json destroy_all();

  bool find_session_workspace(const std::string& session_id, Workspace* out, std::string* err);

  /// With `mu` held: move finished turns into `graveyard`. The caller destroys
  /// them after unlocking, because the destructor joins the worker thread.
  void prune_turns_locked(std::vector<std::shared_ptr<ChatTurn>>* graveyard);

  bool serve_asset(const std::string& relative, httplib::Response& res);
};
}  // namespace tea
