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
inline bool decode_image_payload(const std::string& raw, std::string* bytes, std::string* err) {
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
inline void send_error(httplib::Response& res, int status, const std::string& code,
                const std::string& message, const nlohmann::json& extra) {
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

inline void send_error(httplib::Response& res, int status, const std::string& code,
                const std::string& message) {
  send_error(res, status, code, message, nlohmann::json::object());
}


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
inline void gzip_answer(const httplib::Request& req, httplib::Response& res) {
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
  GzipSink(httplib::DataSink& out, GzipStreamState& state) : out_(out), state_(state) {
    sink_.write = [this](const char* data, std::size_t len) {
      if (state_.closed) return false;
      std::string packed;
      if (!state_.stream.write(data, len, &packed)) return false;
      if (packed.empty()) return true;
      return out_.write(packed.data(), packed.size());
    };
    sink_.is_writable = [this] { return !state_.closed && out_.is_writable(); };
    // The end of the body is the end of the gzip stream: the trailer has to
    // go out before the body is closed, or the reader gets a broken file.
    sink_.done = [this] {
      if (!state_.closed) {
        state_.closed = true;
        std::string packed;
        if (!state_.stream.finish(&packed) ||
            (packed.size() > 0 && !out_.write(packed.data(), packed.size()))) {
          LOG_WARN("server: the gzip stream did not end cleanly");
        }
      }
      out_.done();
    };
  }

  /// The sink the provider writes into.
  httplib::DataSink& sink() { return sink_; }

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
                      const std::string& fingerprint, httplib::Response& res)
      : store_(store), key_(key), fingerprint_(fingerprint), res_(res) {
    if (store_ == nullptr || key_.empty()) {
      store_ = nullptr;
      return;
    }
    // The lock is held until the context is destroyed: the whole "look, do
    // the work, remember" sequence has to be one.
    lock_.reset(new std::lock_guard<std::mutex>(store_->mutex()));
    previous_ = g_idempotency;
    g_idempotency = this;
    IdempotencyRecord remembered;
    if (!store_->load(key_, &remembered)) return;      // nothing known yet
    if (remembered.fingerprint != fingerprint_) {
      // The same key, a different question. That is a mistake, not a retry:
      // answering it would give the caller somebody else's answer.
      send_error(res_, 409, "idempotency_conflict",
                 "this idempotency key was already used for a different request");
      done_ = true;
      return;
    }
    replay_body_ = remembered.body;
    replay_status_ = remembered.status;
    if (!remembered.turn_id.empty()) {
      // The same question, and the answer was a turn: the turn it started is
      // what the caller gets. Whether that turn is still alive is the
      // caller's business (it knows what a turn is) - the route decides:
      // a turn that died with the server has to be done again.
      replay_turn_id_ = remembered.turn_id;
      return;
    }
    if (!remembered.body.empty()) {
      // The same question, and the answer was a plain answer: the same
      // answer, without doing the work again.
      res_.status = remembered.status;
      res_.set_header("Access-Control-Allow-Origin", "*");
      res_.set_header("Cache-Control", "no-store");
      res_.set_content(remembered.body, "application/json; charset=utf-8");
      done_ = true;
      return;
    }
  }

  /// The remembered answer (empty when there is none).
  const std::string& replay_body() const { return replay_body_; }
  int replay_status() const { return replay_status_; }

  ~IdempotencyContext() {
    if (g_idempotency == this) g_idempotency = previous_;
  }

  /// True when the answer is already known and has been sent (replayed), or
  /// when the request conflicts with an earlier one. The caller must stop.
  bool done() const { return done_; }

  /// The turn an earlier request with this key started (the stream path).
  const std::string& replay_turn_id() const { return replay_turn_id_; }

  /// The turn this request started. The answer itself is remembered by
  /// `send_json` (which knows the body), so this only notes the turn.
  void remember_turn(const std::string& turn_id) { turn_id_ = turn_id; }

  /// Remember the turn of a request whose answer was a **stream**: there is
  /// no body to remember, only the turn a retry has to follow.
  void save_turn(const std::string& turn_id) {
    if (store_ == nullptr || key_.empty() || saved_) return;
    turn_id_ = turn_id;
    IdempotencyRecord record;
    record.fingerprint = fingerprint_;
    record.turn_id = turn_id;
    record.created_ms = now_ms();
    store_->save(key_, record);
    saved_ = true;
  }

  /// The answer of this request. Called by `send_json` before the answer
  /// goes out.
  void record(int status, const std::string& body) {
    if (store_ == nullptr || key_.empty() || saved_) return;
    if (status < 200 || status >= 300) return;   // a failed attempt may be retried
    IdempotencyRecord record;
    record.fingerprint = fingerprint_;
    record.status = status;
    record.body = body;
    record.turn_id = turn_id_;
    record.created_ms = now_ms();
    store_->save(key_, record);
    saved_ = true;
  }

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
inline bool parse_turn_limits(const nlohmann::json& body, TurnBudget* out, std::string* err) {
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
inline nlohmann::json model_info_to_json(const ModelInfo& m) {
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


/// Apply the fields a request carries to a model.
///
/// A field the request does not carry is left alone: a partial request must
/// not silently reset it. A `null` clears a value that was set - that is how
/// the settings page says "do not send a temperature any more".
inline bool apply_model_json(const nlohmann::json& e, ModelInfo* m, std::string* err) {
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
  bool add_subscriber(bool replay_only = false) {
    std::lock_guard<std::mutex> lock(mu);
    if (!replay_only && closed) return false;
    if (subscribers >= max_subscribers_per_turn()) return false;
    ++subscribers;
    return true;
  }

  void remove_subscriber() {
    std::lock_guard<std::mutex> lock(mu);
    if (subscribers > 0) --subscribers;
  }

  int subscriber_count() const {
    std::lock_guard<std::mutex> lock(mu);
    return subscribers;
  }

  /// How much replay memory this turn holds. The server keeps the sum of the
  /// finished handles under a ceiling (see kTurnHandleTotalBytes).
  std::size_t buffered_bytes() const {
    std::lock_guard<std::mutex> lock(mu);
    return log_bytes;
  }

  ~ChatTurn() {
    if (worker.joinable()) worker.join();
  }

  void emit_event(const nlohmann::json& event) {
    nlohmann::json stamped = event;
    std::string frame;
    {
      std::lock_guard<std::mutex> lock(mu);
      // The sequence number is what makes a reconnect lossless: the client tells
      // us the last one it saw and we replay everything after it.
      stamped["seq"] = next_seq++;
      // The id of the request that started the turn: one string ties a frame
      // to the call, to the log and to the audit trail.
      if (!request_id.empty()) stamped["request_id"] = request_id;
      // The turn itself: a client that follows a stream learns which turn it
      // is watching (and can then ask for its status).
      if (!turn_id.empty()) stamped["turn_id"] = turn_id;
      frame = "data: " + dump_json(stamped) + "\n\n";
      log.push_back(frame);
      log_bytes += frame.size();
      // One turn cannot grow without bound: a long agent run streams a lot of
      // text. Drop the oldest frames once the cap is hit; `log_dropped` turns
      // that into an explicit resync for whoever asks for them.
      while (log_bytes > kTurnLogMaxBytes && log.size() > 1) {
        log_bytes -= log.front().size();
        log.pop_front();
        ++log_base;
        ++log_dropped;
      }
    }
    cv.notify_all();
  }

  void close() {
    {
      std::lock_guard<std::mutex> lock(mu);
      closed = true;
      // The worker ended without a frame that says how: the turn was stopped
      // on purpose, or it broke. Say which - "the turn ended" is not an answer.
      if (state == "running") state = cancel.load() ? "stopped" : "failed";
    }
    cv.notify_all();
  }

  bool finished() const {
    std::lock_guard<std::mutex> lock(mu);
    return closed;
  }

  /// What GET /api/chat/turn reports. `running` is the only field the UI needs in
  /// order to decide whether to re-attach; the rest explains the replay window.
  nlohmann::json status_json() const {
    std::lock_guard<std::mutex> lock(mu);
    nlohmann::json j = nlohmann::json::object();
    j["running"] = !closed;
    j["turn_id"] = turn_id;
    j["session_id"] = session_id;
    j["workspace_id"] = workspace_id;
    j["started_at"] = started_at;
    j["last_seq"] = next_seq - 1;
    j["oldest_seq"] = log_base;
    j["buffered"] = static_cast<long long>(log.size());
    j["dropped"] = log_dropped;
    // How many browsers are watching right now. The UI shows it so "someone
    // else is following this turn" is visible instead of guessed.
    j["subscribers"] = subscribers;
    return j;
  }

  /// Watch the frames as they go by. The one that says how the turn ended
  /// decides the state and fills in the outcome, so the status endpoint can
  /// answer "how did it go?" without replaying the stream.
  void observe_event(const nlohmann::json& event) {
    const std::string type = event.value("type", std::string());
    if (type == "budget") {
      // The budget notice comes before the final frame; the `done` frame that
      // follows carries stop_reason "budget" and decides the state for good.
      std::lock_guard<std::mutex> lock(mu);
      if (state == "running") state = "budget";
      return;
    }
    if (type != "done" && type != "error" && type != "stopped") return;
    std::lock_guard<std::mutex> lock(mu);
    outcome = event;
    if (type == "error") {
      state = "failed";
    } else if (type == "stopped") {
      state = "stopped";
    } else if (event.value("stop_reason", std::string()) == "budget") {
      state = "budget";
    } else if (event.value("repeated_output", false)) {
      // The model went in circles and the guard stopped it: stopped, not done.
      state = "stopped";
    } else {
      state = "done";
    }
  }

  /// The files this turn actually changed, taken from the audit trail. Read
  /// from disk and **outside** the lock: the recorder writes that file, and
  /// the worker needs this mutex for every frame it emits.
  nlohmann::json changed_files() const {
    nlohmann::json out = nlohmann::json::array();
    if (trajectory_path.empty()) return out;
    std::vector<nlohmann::json> records;
    std::string err;
    if (!load_trajectories(trajectory_path, &records, &err)) return out;
    for (std::size_t i = 0; i < records.size(); ++i) {
      if (records[i].value("turn_id", std::string()) != turn_id) continue;
      if (records[i].contains("files_changed") && records[i]["files_changed"].is_array()) {
        out = records[i]["files_changed"];
      }
      break;
    }
    return out;
  }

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
  ApprovalOutcome await_approval(const ApprovalRequest& request) {
    auto pending = std::make_shared<PendingApproval>();
    pending->approval_id = request.approval_id;
    pending->tool = request.tool;
    pending->rule_id = request.rule_id;
    pending->reason = request.reason;
    pending->arguments = request.arguments;
    pending->timeout_ms = request.timeout_ms;
    pending->expires_at =
        iso8601_from_unix((now_ms() + request.timeout_ms) / 1000);
    {
      std::lock_guard<std::mutex> lock(approval_mu);
      pending_approvals[request.approval_id] = pending;
    }
    const int64_t deadline = now_ms() + request.timeout_ms;
    ApprovalOutcome outcome = ApprovalOutcome::kTimeout;
    {
      std::unique_lock<std::mutex> lock(approval_mu);
      for (;;) {
        if (pending->decided) {
          outcome = pending->outcome;
          break;
        }
        if (cancel.load()) {
          outcome = ApprovalOutcome::kCancelled;
          break;
        }
        const int64_t left = deadline - now_ms();
        if (left <= 0) {
          outcome = ApprovalOutcome::kTimeout;
          break;
        }
        approval_cv.wait_for(lock, std::chrono::milliseconds(left < 100 ? left : 100));
      }
      pending_approvals.erase(request.approval_id);
    }
    return outcome;
  }

  /// The decision of a person (or of whoever drives the turn): 200 when this
  /// call decided it, 404 when no such approval is waiting, 409 when it was
  /// already decided. `rule_id` is the rule that asked (for "always allow").
  int resolve_approval(const std::string& approval_id, ApprovalOutcome outcome,
                       std::string* rule_id) {
    std::lock_guard<std::mutex> lock(approval_mu);
    auto it = pending_approvals.find(approval_id);
    if (it == pending_approvals.end()) return 404;
    const std::shared_ptr<PendingApproval>& pending = it->second;
    if (pending->decided) return 409;
    pending->decided = true;
    pending->outcome = outcome;
    if (rule_id != nullptr) *rule_id = pending->rule_id;
    approval_cv.notify_all();
    return 200;
  }

  /// The approvals a turn is waiting for right now (for the status handle).
  nlohmann::json pending_approvals_json() const {
    nlohmann::json list = nlohmann::json::array();
    std::lock_guard<std::mutex> lock(approval_mu);
    for (auto it = pending_approvals.begin(); it != pending_approvals.end(); ++it) {
      const std::shared_ptr<PendingApproval>& one = it->second;
      if (one->decided) continue;
      nlohmann::json j = nlohmann::json::object();
      j["approval_id"] = one->approval_id;
      j["tool"] = one->tool;
      j["rule_id"] = one->rule_id;
      j["reason"] = one->reason;
      j["arguments"] = one->arguments;
      j["timeout_ms"] = one->timeout_ms;
      j["expires_at"] = one->expires_at;
      list.push_back(j);
    }
    return list;
  }

  /// The handle's status: what `GET /api/turns/<id>` answers. It is the
  /// answer to "how did it go?" without replaying the stream: the state, the
  /// result, the usage, the metrics and the files that changed.
  nlohmann::json handle_json(bool with_files = true) const {
    nlohmann::json j = nlohmann::json::object();
    {
      std::lock_guard<std::mutex> lock(mu);
      j["ok"] = true;
      j["turn_id"] = turn_id;
      j["state"] = closed ? state : "running";
      j["running"] = !closed;
      j["session_id"] = session_id;
      j["workspace_id"] = workspace_id;
      j["started_at"] = started_at;
      j["elapsed_ms"] = started_ms > 0 ? (now_ms() - started_ms) : static_cast<long long>(0);
      j["last_seq"] = next_seq - 1;
      j["oldest_seq"] = log_base;
      j["dropped"] = log_dropped;
      j["subscribers"] = subscribers;
      if (outcome.is_object() && !outcome.empty()) {
        if (outcome.contains("content")) j["result"] = outcome["content"];
        if (outcome.contains("iterations")) j["iterations"] = outcome["iterations"];
        if (outcome.contains("usage")) j["usage"] = outcome["usage"];
        if (outcome.contains("metrics")) j["metrics"] = outcome["metrics"];
        if (outcome.contains("stop_reason")) j["stop_reason"] = outcome["stop_reason"];
        if (outcome.contains("budget")) j["budget"] = outcome["budget"];
        if (outcome.contains("budget_used")) j["budget_used"] = outcome["budget_used"];
        if (outcome.contains("trajectory_id")) j["trajectory_id"] = outcome["trajectory_id"];
        if (outcome.value("repeated_output", false)) j["repeated_output"] = true;
        // The error frame carries the message; the done frame does not.
        if (outcome.contains("message")) j["error"] = outcome["message"];
      }
    }
    {
      const nlohmann::json waiting = pending_approvals_json();
      if (!waiting.empty()) j["pending_approvals"] = waiting;
    }
    if (with_files) {
      const nlohmann::json changed = changed_files();
      if (!changed.empty()) j["files_changed"] = changed;
    }
    return j;
  }

  /// Called repeatedly by httplib for one attached response; returns false to end
  /// it. Frames are copied out under the lock and written outside it, so a slow
  /// client cannot stall the worker or the other subscribers.
  bool pump(httplib::DataSink& sink, const std::shared_ptr<Subscriber>& sub) {
    for (;;) {
      std::string frame;
      std::string resync_frame;
      bool done = false;
      {
        std::unique_lock<std::mutex> lock(mu);
        // Wait for the next frame, but never longer than the heartbeat interval:
        // writing a ping is also how a client that vanished without a FIN is
        // noticed. `closed` ends the wait for good.
        for (;;) {
          const long long end_seq = log_base + static_cast<long long>(log.size());
          if (closed || sub->cursor < end_seq) break;
          if (cv.wait_for(lock, std::chrono::seconds(15)) == std::cv_status::timeout) break;
        }
        if (sub->cursor < log_base) {
          // It missed frames that are already gone. Say so, then continue from
          // the oldest one still held: the client reloads the persisted session
          // and picks the live stream up from here.
          nlohmann::json ev = nlohmann::json::object();
          ev["type"] = "resync";
          ev["reason"] = "event_buffer_overflow";
          ev["dropped"] = log_dropped;
          ev["oldest_seq"] = log_base;
          resync_frame = "data: " + dump_json(ev) + "\n\n";
          sub->cursor = log_base;
        }
        const long long end_seq = log_base + static_cast<long long>(log.size());
        if (sub->cursor >= log_base && sub->cursor < end_seq) {
          frame = log[static_cast<std::size_t>(sub->cursor - log_base)];
          ++sub->cursor;
        }
        done = closed && sub->cursor >= end_seq;
      }
      if (!resync_frame.empty() && !sink.write(resync_frame.data(), resync_frame.size())) {
        return false;
      }
      if (!frame.empty()) {
        if (!sink.write(frame.data(), frame.size())) return false;  // this client is gone
        continue;
      }
      if (done) {
        // A chunked body is only terminated by done(): returning false here is
        // treated as a cancellation and aborts the transfer *without* the
        // terminating "0\r\n\r\n" chunk, which browsers report as "Error in
        // input stream" (curl silently tolerates it).
        sink.done();
        return true;
      }
      if (!sink.is_writable()) return false;
      char heartbeat[80];
      const int n = std::snprintf(heartbeat, sizeof(heartbeat),
                                  "data: {\"type\":\"ping\",\"t\":%lld}\n\n",
                                  static_cast<long long>(now_ms() / 1000));
      if (n <= 0 || !sink.write(heartbeat, static_cast<std::size_t>(n))) return false;
    }
  }
}
;


/// Reserves one subscriber slot on a turn and releases it when the owning HTTP
/// response is destroyed - which also happens when httplib gives up on a client
/// that vanished without a FIN.
struct SubscriberSlot {
  std::shared_ptr<ChatTurn> turn;
  bool global_slot = false;
  SubscriberSlot(std::shared_ptr<ChatTurn> t, bool sse_slot)
      : turn(std::move(t)), global_slot(sse_slot) {}
  ~SubscriberSlot() {
    if (turn) turn->remove_subscriber();
    if (global_slot) release_sse_connection();
  }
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
inline bool follow_turn(const httplib::Request& req, httplib::Response& res,
                  const std::shared_ptr<ChatTurn>& turn, long long since,
                  bool replay_only) {
  if (!acquire_sse_connection()) {
    res.set_header("Retry-After", "5");
    send_error(res, 503, "too_many_streams",
               "the server is already streaming " + std::to_string(max_sse_connections()) +
                   " turn(s); close a window and retry");
    return false;
  }
  if (!turn->add_subscriber(replay_only)) {
    release_sse_connection();
    send_error(res, 429, "too_many_subscribers",
               "already " + std::to_string(max_subscribers_per_turn()) +
                   " windows are following this turn; close one of them and reload");
    return false;
  }
  auto sub = std::make_shared<ChatTurn::Subscriber>();
  auto slot = std::make_shared<SubscriberSlot>(turn, true);
  if (since > 0) sub->cursor = since + 1;
  res.set_header("Cache-Control", "no-cache");
  res.set_header("X-Accel-Buffering", "no");
  res.set_header("Access-Control-Allow-Origin", "*");
  res.set_chunked_content_provider(
      "text/event-stream; charset=utf-8",
      gzip_stream(req, res, [turn, sub, slot](std::size_t, httplib::DataSink& sink) {
        return turn->pump(sink, sub);
      }));
  return true;
}


/// A download name that survives every browser, shell and filesystem: ASCII only,
/// no separators, and a UTC stamp so two downloads do not collide.
inline std::string ascii_archive_name(const std::string& workspace, const std::string& rel) {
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


/// Send a file to the client as an attachment (or inline), streamed from disk
/// so that a big file never has to sit in memory. Returns false when the file
/// cannot be opened; the caller sends the error then.
inline bool stream_file_attachment(httplib::Response& res, const std::string& path,
                             bool inline_file) {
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
inline std::string quickstart_yaml_key(const std::string& key) {
  if (key.empty()) return "''";
  static const std::string kSpecial = ":#{}[]&*!|>'\"%@`,";
  bool need_quotes = false;
  bool all_digits = true;
  for (std::size_t i = 0; i < key.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(key[i]);
    if (c < 0x20 || c == 0x7f) return yaml_single_quote(key);
    if (kSpecial.find(key[i]) != std::string::npos) need_quotes = true;
    if (c < '0' || c > '9') all_digits = false;
  }
  if (all_digits) need_quotes = true;
  if (key.front() == ' ' || key.back() == ' ') need_quotes = true;
  if (key.front() == '-' || key.front() == '?' || key.front() == '.') need_quotes = true;
  const std::string lower = to_lower(key);
  if (lower == "true" || lower == "false" || lower == "yes" || lower == "no" ||
      lower == "on" || lower == "off" || lower == "null" || lower == "~") {
    need_quotes = true;
  }
  if (!need_quotes) return key;
  return yaml_single_quote(key);
}

/// The first-run "I only have an API key" config: a header, one provider, its
/// models and a footer. The text is written out as it is, because the point
/// of the file is that the user can read it and edit it afterwards.
inline std::string quickstart_config_yaml(const std::string& header,
                                   const std::string& provider,
                                   const std::string& api_url,
                                   const std::string& api_key,
                                   const std::vector<std::string>& provider_lines,
                                   const std::vector<QuickstartModel>& models) {
  std::ostringstream out;
  out << "# Generated by the tea_agent first-run quick setup.\n"
      << header
      << "version: 1\n"
         "\n"
         "providers:\n"
      << "  " << provider << ":\n"
      << "    api_url: " << yaml_single_quote(api_url) << "\n"
      << "    api_key: " << yaml_single_quote(api_key) << "\n";
  for (std::size_t i = 0; i < provider_lines.size(); ++i) {
    out << provider_lines[i] << "\n";
  }
  out << "    models:\n";
  for (std::size_t i = 0; i < models.size(); ++i) {
    out << "      " << quickstart_yaml_key(models[i].name) << ":\n";
    for (std::size_t k = 0; k < models[i].lines.size(); ++k) {
      out << "        " << models[i].lines[k] << "\n";
    }
  }
  out << "\n"
         "# The default is the first provider here and the FIRST model in its models\n"
         "# list ("
      << (models.empty() ? std::string() : models[0].name)
      << " right now). Move something up to change it; the\n"
         "# order is the switch, there is no separate default to keep in sync.\n";
  return out.str();
}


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

inline const std::vector<QuickstartProvider>& quickstart_providers() {
  static const std::vector<QuickstartProvider> list = {
      {"deepseek", "DeepSeek", "https://api.deepseek.com", "sk-…",
       "DeepSeek 开放平台（platform.deepseek.com）。", "deepseek-flash"},
      {"minimax", "MiniMax", "https://api.minimax.cn/v1", "sk-cp-…",
       "MiniMax 开放平台（platform.minimax.cn）；M Plan 订阅 key 形如 sk-cp-…。",
       "MiniMax-M3.1-Flash"},
      {"mimo", "小米 MiMo", "", "sk-… / tp-…",
       "小米 MiMo 开放平台（platform.xiaomimimo.com）；sk-… 是按量付费，tp-…/ttp-… 是 Token Plan。",
       "mimo-v2.6-flash"},
      {"aliyun", "阿里云百炼（通义千问）", "https://dashscope.aliyuncs.com/compatible-mode/v1",
       "sk-…", "阿里云百炼（bailian.console.aliyun.com）；OpenAI 兼容端点。", ""},
      {"tencent", "腾讯云混元", "https://api.hunyuan.cloud.tencent.com/v1", "sk-…",
       "腾讯云混元（console.cloud.tencent.com/hunyuan）；OpenAI 兼容端点。", ""},
      {"opencode", "opencode Go（订阅）", "https://opencode.ai/inference/go/openai/v1", "sk-…",
       "opencode Go（opencode.ai/go）：固定月费订阅，只含开放权重模型；和 Zen 共用同一个账号的 key。",
       ""},
      {"opencode-zen", "opencode Zen（按量付费）",
       "https://opencode.ai/inference/v1", "sk-…",
       "opencode Zen（opencode.ai/console）：按 token 计费，含免费模型；和 Go 共用同一个账号的 key。",
       ""},
      {"baidu", "百度千帆（文心）", "https://qianfan.baidubce.com/v2", "bce-v3/…",
       "百度千帆（cloud.baidu.com/doc/qianfan）；OpenAI 兼容端点，API key 在每个应用/安全认证里创建（bce-v3/ALTAK-…/…）。",
       ""},
      {"ollama", "Ollama Cloud", "https://ollama.com/v1", "…",
       "Ollama Cloud（ollama.com）；API key 在账号设置里创建。", ""},
      {"openai", "OpenAI", "https://api.openai.com/v1", "sk-…",
       "OpenAI（platform.openai.com）。", ""},
      {"openrouter", "OpenRouter", "https://openrouter.ai/api/v1", "sk-or-…",
       "OpenRouter（openrouter.ai/keys）。", ""},
      {"moonshot", "月之暗面 Kimi", "https://api.moonshot.cn/v1", "sk-…",
       "月之暗面 Kimi 开放平台（platform.moonshot.cn）。", ""},
      {"zhipu", "智谱 GLM", "https://open.bigmodel.cn/api/paas/v4", "…",
       "智谱开放平台（open.bigmodel.cn）。", ""},
      {"siliconflow", "硅基流动", "https://api.siliconflow.cn/v1", "sk-…",
       "硅基流动（cloud.siliconflow.cn）。", ""},
  };
  return list;
}

inline const QuickstartProvider* find_quickstart_provider(const std::string& id) {
  const std::vector<QuickstartProvider>& all = quickstart_providers();
  for (std::size_t i = 0; i < all.size(); ++i) {
    if (all[i].id == id) return &all[i];
  }
  return nullptr;
}

inline std::string quickstart_provider_ids() {
  const std::vector<QuickstartProvider>& all = quickstart_providers();
  std::string out;
  for (std::size_t i = 0; i < all.size(); ++i) {
    if (i) out += ", ";
    out += all[i].id;
  }
  return out;
}

inline std::vector<std::string> quickstart_provider_lines(const QuickstartProvider& p,
                                                          const std::string& api_key) {
  std::vector<std::string> lines;
  if (p.id == "minimax") {
    // The quota query is **off** here on purpose. This file is what a fleet
    // gets: one key, copied to every device, and every device would then ask
    // the provider how much of the subscription is left - thousands of
    // requests from one account, which is exactly the pattern that gets the
    // account flagged. An uploaded provider.yaml is left alone (the operator
    // wrote it); only the generated one keeps the quota query closed.
    lines.push_back("    # The quota query (the badge in the top bar) is **off** here on");
    lines.push_back("    # purpose: this file is what a fleet gets, and every device asking");
    lines.push_back("    # the provider for the remaining quota is thousands of requests from");
    lines.push_back("    # one account - the pattern that gets the account flagged.");
    lines.push_back("    #");
    lines.push_back("    # To use it on a single machine, uncomment the two lines below. The");
    lines.push_back("    # key must be an M Plan subscription key (sk-cp-); a pay-as-you-go");
    lines.push_back("    # key answers 401.");
    lines.push_back("    # supports_usage: true");
    lines.push_back("    # usage_type: minimax_token_plan");
    lines.push_back("    #");
    lines.push_back("    # The console link works either way and sends no request at all.");
    lines.push_back("    usage_console_url: https://platform.minimax.cn/console/usage");
  } else if (p.id == "mimo") {
    const bool token_plan = starts_with(api_key, "tp-") || starts_with(api_key, "ttp-");
    const std::string console_url =
        token_plan ? "https://platform.xiaomimimo.com/#/console/plan-manage"
                   : "https://platform.xiaomimimo.com/#/console/usage";
    // MiMo has no quota endpoint an API key can use: the console's own usage
    // API wants a logged-in Xiaomi session, and the gateway only speaks the
    // OpenAI-compatible API. So the file carries the console link instead,
    // which sends no request at all.
    lines.push_back("    # MiMo has no quota endpoint an API key can use: the console's own");
    lines.push_back("    # usage API wants a logged-in Xiaomi session, and the gateway only");
    lines.push_back("    # speaks the OpenAI-compatible API. So the badge in the top bar is");
    lines.push_back("    # a link to the console (it sends no request at all), and there is");
    lines.push_back("    # no quota query to turn on.");
    lines.push_back("    usage_console_url: " + yaml_single_quote(console_url));
    // The v2.6 models think by default, and MiMo asks for the assistant's
    // reasoning_content to be passed back on the next request in thinking
    // mode. Writing it down keeps the behaviour independent of the endpoint
    // guess (measured 2026-10-26 with a real Token Plan key: the gateway
    // accepts the request with *and* without it, as long as the history is
    // consistent - a history that has it on some assistant messages and not
    // on others is the one MiMo complains about).
    lines.push_back("    # The v2.6 models think by default, and MiMo asks for the assistant's");
    lines.push_back("    # reasoning_content to be passed back on the next request in thinking");
    lines.push_back("    # mode. The agent does that anyway; saying it here keeps the");
    lines.push_back("    # behaviour independent of the endpoint guess.");
    lines.push_back("    reasoning_content: keep");
  }
  return lines;
}

/// The endpoint for this provider. Xiaomi MiMo runs two gateways and the key
/// says which one it is: the pay-as-you-go API (api.xiaomimimo.com, an
/// `sk-…` key) and the Token Plan subscription gateway
/// (token-plan-cn.xiaomimimo.com, a `tp-…`/`ttp-…` key). They cannot be
/// mixed - a Token Plan key on the pay-as-you-go gateway answers 401, and the
/// other way round too.
inline std::string quickstart_api_url(const QuickstartProvider& p, const std::string& api_key) {
  if (!p.api_url.empty()) return p.api_url;
  if (p.id == "mimo") {
    const bool token_plan = starts_with(api_key, "tp-") || starts_with(api_key, "ttp-");
    return token_plan ? "https://token-plan-cn.xiaomimimo.com/v1"
                      : "https://api.xiaomimimo.com/v1";
  }
  return std::string();
}

/// The discovered models as the `models:` block of provider.yaml. The lines
/// are what the provider said (or what tea_a2 knows about the name), and the
/// provider's preferred model - if it offers it - is moved to the front: the
/// first model in the file is the default one.
inline std::vector<QuickstartModel> quickstart_models_from_discovery(
    const QuickstartProvider& p, const std::vector<DiscoveredModel>& found) {
  std::vector<QuickstartModel> out;
  for (std::size_t i = 0; i < found.size(); ++i) {
    const DiscoveredModel& d = found[i];
    if (d.id.empty()) continue;
    QuickstartModel m;
    m.name = d.id;
    if (d.max_context_tokens > 0) {
      m.lines.push_back("max_context_tokens: " + std::to_string(d.max_context_tokens));
    }
    if (d.max_output_tokens > 0) {
      m.lines.push_back("max_output_tokens: " + std::to_string(d.max_output_tokens));
    }
    m.lines.push_back(std::string("supports_tools: ") + (d.supports_tools ? "true" : "false"));
    if (d.supports_reasoning) m.lines.push_back("supports_reasoning: true");
    if (d.supports_vision) m.lines.push_back("supports_vision: true");
    out.push_back(m);
  }
  if (!p.preferred_model.empty()) {
    for (std::size_t i = 1; i < out.size(); ++i) {
      if (out[i].name == p.preferred_model) {
        QuickstartModel first = out[i];
        out.erase(out.begin() + static_cast<long>(i));
        out.insert(out.begin(), first);
        break;
      }
    }
  }
  return out;
}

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

  void shutdown() {
    client.stop();
    handler.stop();
    tunnel.shutdown();
  }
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
  void install_workspace_files_routes(httplib::Server& svr);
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
  std::shared_ptr<ChatTurn> find_turn(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = turns.find(session_id);
    return it == turns.end() ? nullptr : it->second;
  }

  /// The turn with this handle, if it is still known. Never prunes and never
  /// joins: callers must not hold `mu` while a ChatTurn dies (its destructor
  /// joins the worker, which may still be inside a long tool call).
  std::shared_ptr<ChatTurn> find_turn_by_id(const std::string& turn_id) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = turns_by_id.find(turn_id);
    return it == turns_by_id.end() ? nullptr : it->second;
  }

  /// Keep the handles of the finished turns queryable for a while: a caller
  /// that submitted a turn asynchronously comes back later to ask how it went.
  /// The oldest finished ones are dropped first; a running turn is never
  /// dropped, however old it is.
  /// With `mu` held: drop the oldest finished handle (running handles are
  /// rotated to the back untouched, a stale id is dropped on the way). False
  /// when every handle still has a turn that is running.
  bool drop_oldest_finished_locked(std::vector<std::shared_ptr<ChatTurn>>* graveyard) {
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

  /// The replay memory of the finished handles, in bytes. At most
  /// kTurnHandleRetention turns, and only read when a handle is added.
  std::size_t finished_handle_bytes_locked() const {
    std::size_t bytes = 0;
    for (std::size_t i = 0; i < turn_handles.size(); ++i) {
      auto it = turns_by_id.find(turn_handles[i]);
      if (it != turns_by_id.end() && it->second && it->second->finished()) {
        bytes += it->second->buffered_bytes();
      }
    }
    return bytes;
  }

  void prune_handles_locked(std::vector<std::shared_ptr<ChatTurn>>* graveyard) {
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

  /// The queue of one session (created on demand). Callers must hold `mu`.
  std::shared_ptr<InsertQueue> queue_for_locked(const std::string& session_id) {
    auto it = session_queues.find(session_id);
    if (it != session_queues.end()) return it->second;
    std::shared_ptr<InsertQueue> queue = std::make_shared<InsertQueue>();
    session_queues[session_id] = queue;
    return queue;
  }

  /// The queue of one session, or null when the session never had one.
  std::shared_ptr<InsertQueue> session_queue(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = session_queues.find(session_id);
    return it == session_queues.end() ? nullptr : it->second;
  }

  /// Put a message into the session's queue. Returns false when no turn is
  /// running for that session: the caller then starts a turn for the message
  /// instead of queueing it.
  ///
  /// The check and the push are one step: a message must not slip into a
  /// queue that nobody will ever read.
  bool queue_message(const std::string& session_id, const QueuedPrompt& prompt) {
    std::lock_guard<std::mutex> lock(mu);
    auto it = turns.find(session_id);
    if (it == turns.end() || !it->second || it->second->finished()) return false;
    queue_for_locked(session_id)->push(prompt);
    return true;
  }

  /// Drop the queue of a session when nothing is waiting in it any more.
  ///
  /// Not while a turn is running for that session: the turn adopts "insert
  /// now" messages from **this** queue, and a second queue object would hide
  /// them from it.
  void drop_empty_queue_locked(const std::string& session_id) {
    auto it = session_queues.find(session_id);
    if (it == session_queues.end()) return;
    if (!it->second->empty()) return;
    auto turn_it = turns.find(session_id);
    if (turn_it != turns.end() && turn_it->second && !turn_it->second->finished()) return;
    session_queues.erase(it);
  }

  bool session_turn_running(const std::string& session_id) {
    std::shared_ptr<ChatTurn> turn = find_turn(session_id);
    return turn && !turn->finished();
  }

  /// Number of turns that are still working. Every one of them keeps a worker
  /// thread and a replay buffer alive, so the total is capped.
  int active_turn_count() {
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

  /// Open a workspace by id, or answer 404. Every route that works on one
  /// workspace does the same two steps, so they share this helper.
  bool open_workspace_or_404(const std::string& id, Workspace* out, httplib::Response& res,
                             std::string* err) {
    if (open_workspace(id, out, err)) return true;
    send_error(res, 404, "not_found", *err);
    return false;
  }

  /// The workspace of a route, without a JSON body. Every route that works on
  /// one workspace did these two steps the same way; this is that, once.
  bool route_workspace(const httplib::Request& req, httplib::Response& res, Workspace* ws,
                       std::string* err) {
    return open_workspace_or_404(req.matches[1].str(), ws, res, err);
  }

  /// The JSON body and the workspace of a route, in one step: the 400/404 is
  /// sent here and the route stops.
  bool route_input(const httplib::Request& req, httplib::Response& res, nlohmann::json* body,
                   Workspace* ws, std::string* err) {
    if (!parse_json_body(req, body, res)) return false;
    return open_workspace_or_404(req.matches[1].str(), ws, res, err);
  }

  /// The shell session named by the route id, or a 404 and nullptr.
  std::shared_ptr<ShellSession> shell_session_or_404(const std::string& id,
                                                     httplib::Response& res) {
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) send_error(res, 404, "not_found", "no such shell session: " + id);
    return session;
  }

  /// The workspace that holds the session named in the route's matches[1], or
  /// a 404. Every session route starts with these two steps.
  bool route_session_workspace(const httplib::Request& req, httplib::Response& res, Workspace* ws,
                               std::string* err) {
    if (find_session_workspace(req.matches[1].str(), ws, err)) return true;
    send_error(res, 404, "not_found", *err);
    return false;
  }

  /// Load the session named in the route's matches[1] from its workspace, or
  /// answer 404.
  bool load_session_or_404(Workspace* ws, const std::string& id, Session* session,
                           httplib::Response& res, std::string* err) {
    if (ws->load_session(id, session, err)) return true;
    send_error(res, 404, "not_found", *err);
    return false;
  }

  /// The session named in the route's matches[1] and the workspace it lives
  /// in, in one step - or a 404 and the route stops.
  bool route_session(const httplib::Request& req, httplib::Response& res, Workspace* ws,
                     Session* session, std::string* err) {
    if (!route_session_workspace(req, res, ws, err)) return false;
    return load_session_or_404(ws, req.matches[1].str(), session, res, err);
  }

  /// The provider with this name, or a 404 and nullptr.
  const ProviderInfo* route_provider_or_404(const std::string& name, httplib::Response& res) {
    const ProviderInfo* p = config->provider(name);
    if (!p) send_error(res, 404, "not_found", "no provider named '" + name + "'");
    return p;
  }

  /// The provider a request body names (or the active one), checked for a
  /// key: the 400/409 is sent here and the route stops.
  const ProviderInfo* body_provider_or_error(const nlohmann::json& body,
                                             httplib::Response& res) {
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

  /// The tool calls of a chat result, in the shape the API returns them.
  nlohmann::json tool_calls_json(const ChatResult& result) {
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

  /// The workspace registry's entries, copied under `mu`.
  std::vector<WorkspaceEntry> snapshot_entries() {
    std::vector<WorkspaceEntry> entries;
    std::lock_guard<std::mutex> lock(mu);
    for (std::size_t i = 0; i < registry->entries().size(); ++i) {
      entries.push_back(registry->entries()[i]);
    }
    return entries;
  }

  /// Resolve the required 'path' of a workspace route inside `ws`: a 400 for a
  /// missing path and resolve_code/resolve_tag for a path outside the
  /// workspace are sent here, and the route stops.
  bool workspace_target(const std::string& rel, Workspace* ws, httplib::Response& res,
                        std::string* target, std::string* err, int resolve_code,
                        const char* resolve_tag) {
    if (rel.empty()) {
      send_error(res, 400, "bad_request", "'path' is required");
      return false;
    }
    *target = ws->resolve_path(rel, err);
    if (!target->empty()) return true;
    send_error(res, resolve_code, resolve_tag, *err);
    return false;
  }

  /// A resolved workspace path has to be a regular file; otherwise 404 is sent
  /// and the route stops.
  bool require_regular_file(const std::string& target, httplib::Response& res) {
    if (path_is_file(target)) return true;
    send_error(res, 404, "not_found",
               path_exists(target) ? "not a regular file" : "file not found");
    return false;
  }

  /// The provider.yaml text, or 500 and the route stops.
  bool read_config_yaml(std::string* out, httplib::Response& res) {
    if (read_file(config->path, out)) return true;
    send_error(res, 500, "io_error", "cannot read " + config->path);
    return false;
  }

  /// The request body and its 'models' array, or the 400 is sent.
  bool route_models_body(const httplib::Request& req, httplib::Response& res,
                         nlohmann::json* body, nlohmann::json::const_iterator* it) {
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

  /// A turn id that is safe to use in a path, or 400 and the route stops.
  bool require_turn_id(const std::string& turn_id, httplib::Response& res) {
    if (trajectory_id_is_safe(turn_id)) return true;
    send_error(res, 400, "bad_request", "that is not a turn id");
    return false;
  }

  /// The optional "insert" field of a chat request; 400 and false when it is
  /// not a known mode.
  bool parse_insert_mode_field(const nlohmann::json& body, InsertMode* mode,
                               httplib::Response& res) {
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

  bool open_workspace(const std::string& id, Workspace* out, std::string* err) {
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

  /// The history cleaner, run after a turn: it keeps the run_dir inside the
  /// budget the settings ask for and compresses what has gone cold.
  ///
  /// Silent and throttled on purpose: walking a run_dir is not free, and the
  /// person using the agent should not have to hear about it. The throttling is
  /// per workspace, so a busy workspace does not starve a quiet one.
  void maybe_gc_history(const Workspace& ws) {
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

  /// The persona a workspace falls back to when `system_prompt.md` is empty:
  /// its own settings.yaml, else the machine-level default (tea_agent.yaml or
  /// the built-in rules). Trimmed, so it compares and displays predictably.
  std::string default_persona(const Workspace& ws) const {
    const std::string& settings_prompt = ws.settings().system_prompt;
    return trim(settings_prompt.empty() ? config->default_system_prompt() : settings_prompt);
  }

  /// Everything the settings page needs to show and edit the workspace's
  /// system prompt: the override on disk (if any), the persona actually in
  /// effect (`current_prompt` - the editor shows that, not an empty box), what
  /// it falls back to, and the size/token cost of the prompt the next turn
  /// will really send.
  nlohmann::json system_prompt_info(const Workspace& ws) {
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
                                             std::string* err) const {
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

  /// Everything the role page needs: the roles of this workspace, the one the
  /// workspace is in, and the files that could not be parsed.
  nlohmann::json roles_info(const Workspace& ws) {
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

  /// Write `yaml_text` as provider.yaml and reload it in place. Validation
  /// happens against a scratch file, so a bad config never replaces a working
  /// one (and never leaves the server without a config). On failure `res` is
  /// filled with the error and false is returned. `origin` only labels the log
  /// line; the YAML itself is never echoed back to the client.
  bool apply_config_yaml(const std::string& yaml_text, const std::string& origin,
                         httplib::Response& res) {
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
  nlohmann::json ensure_default_workspace() {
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

  /// What a wipe would delete, in the order it deletes them: the tea home
  /// (provider.yaml, tea_agent.yaml, workspaces.json, the global log) and each
  /// registered workspace's `.tea_agent_run` (sessions, trajectories, memory,
  /// per-workspace log). Project directories are never touched.
  nlohmann::json destroy_targets() {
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

  /// Delete one target, recording the outcome instead of stopping at the first
  /// failure: a half-wiped tree is worse than a report that names what survived.
  static void wipe_one(const std::string& path, nlohmann::json* removed,
                       nlohmann::json* skipped, nlohmann::json* failed) {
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

  /// Irreversible: remove every trace this agent left on the machine and drop
  /// the in-memory state, so the process behaves like a freshly started one
  /// without a provider.yaml (the UI then shows its first-run setup gate).
  nlohmann::json destroy_all() {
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

  bool find_session_workspace(const std::string& session_id, Workspace* out, std::string* err) {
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

  /// With `mu` held: move finished turns into `graveyard`. The caller destroys
  /// them after unlocking, because the destructor joins the worker thread.
  void prune_turns_locked(std::vector<std::shared_ptr<ChatTurn>>* graveyard) {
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

  bool serve_asset(const std::string& relative, httplib::Response& res) {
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
};
}  // namespace tea
