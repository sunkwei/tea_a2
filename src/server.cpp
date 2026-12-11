// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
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

namespace {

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
std::string file_stamp(const std::string& path) {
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
const char* raw_mime_for(const std::string& file_path) {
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
int env_int_at_least(const char* name, int fallback, int minimum) {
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
int max_subscribers_per_turn() {
  static const int value = env_int_at_least("TEA_AGENT_MAX_SUBSCRIBERS", 8, 1);
  return value;
}

/// Turns are cheap to keep but every one of them streams into every subscriber;
/// this is the "one server, several topics" ceiling.
int max_active_turns() {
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
int max_sse_connections() {
  static const int value = env_int_at_least("TEA_AGENT_MAX_SSE", 64, 1);
  return value;
}

std::atomic<int>& sse_connections() {
  static std::atomic<int> count(0);
  return count;
}

/// Take one global stream slot; false when the ceiling is reached.
bool acquire_sse_connection() {
  const int limit = max_sse_connections();
  int current = sse_connections().load();
  while (current < limit) {
    if (sse_connections().compare_exchange_weak(current, current + 1)) return true;
  }
  return false;
}

void release_sse_connection() {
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

/// The header that carries the request's id from the caller to the answer.
const char* const kRequestIdHeader = "X-Request-Id";

/// True when an id is safe to put in a header and in a log line: letters,
/// digits, dash, underscore, dot and colon, up to 128 characters. An id that
/// comes from outside must never be able to inject a header or a newline.
bool request_id_is_safe(const std::string& id) {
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
std::string request_id_of(const httplib::Request& req) {
  const std::string given = trim(req.get_header_value(kRequestIdHeader));
  if (request_id_is_safe(given)) return given;
  return make_id("req_");
}

/// The request id of the answer being written (set by the pre-routing
/// handler). Empty when the answer did not go through it.
std::string response_request_id(const httplib::Response& res) {
  return res.get_header_value(kRequestIdHeader);
}

/// Told by `send_json` what the answer of the request being served was, so
/// the idempotency context can remember it. Defined further down (it needs
/// the context, which needs `send_error`).
void note_idempotency_answer(int status, const std::string& body);

void send_json(httplib::Response& res, const nlohmann::json& body, int status = 200) {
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
void send_error(httplib::Response& res, int status, const std::string& code,
                const std::string& message) {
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
  send_json(res, body, status);
}

// ---------------------------------------------------------------------------
// gzip answers
// ---------------------------------------------------------------------------
//
// The tunnel (a2_tunnel) carries these very bytes over a link that is often a
// phone or a VPN: the bytes that do not have to travel are the bytes that do
// not have to be paid for. So an answer is compressed when - and only when -
// the client says it can decompress it.

/// Replace a header instead of adding a second line with the same name.
///
/// httplib's set_header() adds a line - it does not replace the old one -
/// and two `Content-Length` lines are a broken answer: the client reads the
/// first one and waits for bytes that never come (the browser then says the
/// data is corrupt).
void replace_header(httplib::Response& res, const std::string& key,
                    const std::string& value) {
  auto range = res.headers.equal_range(key);
  res.headers.erase(range.first, range.second);
  res.set_header(key, value);
}

/// Remember that the answer depends on the coding the client asked for.
void add_vary(httplib::Response& res, const std::string& token) {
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

/// The gzip side of a live stream: the compressor, and the flag that says the
/// stream is over.
struct GzipStreamState {
  GzipStream stream;
  bool closed = false;
};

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
};

/// Hand the frames of a live stream through gzip - when the client can take
/// them back compressed.
///
/// The provider that comes in writes into a sink of its own; the bytes that
/// go out are the compressed ones.
httplib::ContentProviderWithoutLength gzip_stream(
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
thread_local IdempotencyContext* g_idempotency = nullptr;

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
};

void note_idempotency_answer(int status, const std::string& body) {
  if (g_idempotency != nullptr) g_idempotency->record(status, body);
}

void send_ok(httplib::Response& res) {
  nlohmann::json body = nlohmann::json::object();
  body["ok"] = true;
  send_json(res, body);
}

/// Compare two secrets without leaking how many characters matched.
/// A plain == returns as soon as the first byte differs, and the time it
/// takes is a (weak) oracle for the token itself.
bool secret_equals(const std::string& a, const std::string& b) {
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
std::string request_token(const httplib::Request& req) {
  const std::string auth = req.get_header_value("Authorization");
  const std::string prefix = "Bearer ";
  if (starts_with(auth, prefix)) return trim(auth.substr(prefix.size()));
  return trim(req.get_header_value("X-Api-Token"));
}

bool parse_json_body(const httplib::Request& req, nlohmann::json* out, httplib::Response& res) {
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

std::string json_string(const nlohmann::json& j, const char* key, const std::string& def = "") {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end() || !it->is_string()) return def;
  return it->get<std::string>();
}

/// The session a request names, in the spelling the caller used. "s" is the
/// short form a topic link carries ("/?s=<session_id>" - one address that
/// works in a browser and in a script); "session_id" is the long form the
/// older scripts use. Both are accepted.
std::string query_session_id(const httplib::Request& req) {
  if (req.has_param("s")) return trim(req.get_param_value("s"));
  if (req.has_param("session_id")) return trim(req.get_param_value("session_id"));
  return std::string();
}

/// The same, but a body that names the session wins over the query string:
/// the body is the more specific instruction of the two.
std::string request_session_id(const httplib::Request& req, const nlohmann::json& body) {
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
std::vector<std::string> chain_hops(const std::string& value) {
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
std::string request_chain_with_self(const httplib::Request& req) {
  std::string chain = trim(req.get_header_value(kA2ChainHeader));
  if (!chain.empty()) chain += ",";
  chain += tea::a2_instance_id();
  return chain;
}

int64_t json_int(const nlohmann::json& j, const char* key, int64_t def = 0) {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end() || !it->is_number()) return def;
  if (it->is_number_integer()) return it->get<int64_t>();
  return static_cast<int64_t>(it->get<double>());
}

double json_double(const nlohmann::json& j, const char* key, double def = 0.0) {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end() || !it->is_number()) return def;
  return it->get<double>();
}

bool json_bool(const nlohmann::json& j, const char* key, bool def = false) {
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

/// A NUL byte in the first chunk means "this is not text". The same rule the
/// workspace search uses (src/workspace.cpp): a file with a stray control
/// character is still worth showing, a file full of zero bytes is not.
bool looks_binary(const std::string& text) {
  const std::size_t limit = std::min<std::size_t>(text.size(), 8192);
  return text.substr(0, limit).find('\0') != std::string::npos;
}

/// One model of a provider, as the settings page needs it: everything the
/// user can tune. The "has_" flags say whether a value was set at all -
/// "not set" and "set to zero" are different things for a sampling knob
/// (an unset knob stays out of the request, a zero one does not).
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

/// Apply the fields a request carries to a model.
///
/// A field the request does not carry is left alone: a partial request must
/// not silently reset it. A `null` clears a value that was set - that is how
/// the settings page says "do not send a temperature any more".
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

/// One model, as the settings page needs it: the name, the configuration
/// tea_a2 would write for it, and where the numbers came from.
nlohmann::json model_to_json(const DiscoveredModel& m) {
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
};

/// Why a turn could not be started: the status and the code the HTTP layer
/// answers with.
struct TurnError {
  int status = 500;
  std::string code;
  std::string message;
};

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
};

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
};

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

/// ASCII-only fallback for a `Content-Disposition: attachment` name. The real
/// name travels in `filename*` (RFC 5987); this one exists for old clients and
/// must not contain quotes, separators or control bytes.
std::string ascii_download_name(const std::string& name) {
  std::string out;
  for (std::size_t i = 0; i < name.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(name[i]);
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    out += plain ? static_cast<char>(c) : '_';
  }
  if (out.empty() || out == "." || out == "..") out = "download";
  if (out.size() > 96) {
    // Keep the extension: it decides what the receiving OS does with the file.
    const std::string ext = path_extension(out);
    out = out.substr(0, 96 - ext.size()) + ext;
  }
  return out;
}

/// Percent-encode for `filename*=UTF-8''...`, so a non-ASCII workspace name still
/// arrives readable instead of as a row of underscores (RFC 5987/6266).
std::string rfc5987_name(const std::string& name) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  for (std::size_t i = 0; i < name.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(name[i]);
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    if (plain) {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 0x0F];
    }
  }
  return out;
}

/// Send a file to the client as an attachment (or inline), streamed from disk
/// so that a big file never has to sit in memory. Returns false when the file
/// cannot be opened; the caller sends the error then.
bool stream_file_attachment(httplib::Response& res, const std::string& path,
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
std::string yaml_single_quote(const std::string& value) {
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

/// The first-run "I only have an API key" config. One provider, one role: the
/// point is that a fresh install can start a conversation with nothing but a
/// key, and everything here stays visible and editable afterwards.
/// deepseek-flash is the default (the fast/cheap one); the two documented
/// alternatives are listed so the model picker has something to switch to
/// without editing the file by hand.
std::string deepseek_config_yaml(const std::string& api_key, const std::string& api_url) {
  std::ostringstream out;
  out << "# Generated by the tea_agent first-run quick setup.\n"
         "# Everything here can be edited: add providers, reorder the models list\n"
         "# enable the DeepSeek web tools, and so on.\n"
         "version: 1\n"
         "\n"
         "providers:\n"
         "  DeepSeek:\n"
         "    api_url: "
      << yaml_single_quote(api_url)
      << "\n"
         "    api_key: "
      << yaml_single_quote(api_key)
      << "\n"
         "    models:\n"
         "      deepseek-flash:\n"
         "        max_context_tokens: 128000\n"
         "        max_output_tokens: 8192\n"
         "        supports_tools: true\n"
         "      deepseek-chat:\n"
         "        max_context_tokens: 128000\n"
         "        max_output_tokens: 8192\n"
         "        supports_tools: true\n"
         "      deepseek-reasoner:\n"
         "        max_context_tokens: 128000\n"
         "        max_output_tokens: 65536\n"
         "        supports_tools: true\n"
         "        supports_reasoning: true\n"
         "\n"
         "# The default is the first provider here and the FIRST model in its models\n"
         "# list (deepseek-flash right now). Move something up to change it; the\n"
         "# order is the switch, there is no separate default to keep in sync.\n";
  return out.str();
}

/// The MiniMax flavour of the same one-key setup. The endpoint, the model and
/// the window sizes are the ones the project documents in provider.example.yaml:
/// api.minimax.cn/v1 (the global api.minimax.io/v1 works too - change api_url),
/// the M Plan subscription key (sk-cp-...) and MiniMax-M3.1-Flash with its 1M
/// window.
///
/// The quota query is **off** here on purpose. This file is what a fleet gets:
/// one key, copied to every device, and every device would then ask the
/// provider how much of the subscription is left - thousands of requests from
/// one account, which is exactly the pattern that gets the account flagged.
/// An uploaded provider.yaml is left alone (the operator wrote it); only the
/// generated one keeps the quota query closed.
std::string minimax_config_yaml(const std::string& api_key, const std::string& api_url) {
  std::ostringstream out;
  out << "# Generated by the tea_agent first-run quick setup.\n"
         "# Everything here can be edited: add providers, reorder the models list,\n"
         "# point api_url at another endpoint, and so on.\n"
         "version: 1\n"
         "\n"
         "providers:\n"
         "  minimax:\n"
         "    api_url: "
      << yaml_single_quote(api_url)
      << "\n"
         "    api_key: "
      << yaml_single_quote(api_key)
      << "\n"
         "    # The quota query (the badge in the top bar) is **off** here on\n"
         "    # purpose: this file is what a fleet gets, and every device asking\n"
         "    # the provider for the remaining quota is thousands of requests from\n"
         "    # one account - the pattern that gets the account flagged.\n"
         "    #\n"
         "    # To use it on a single machine, uncomment the two lines below. The\n"
         "    # key must be an M Plan subscription key (sk-cp-); a pay-as-you-go\n"
         "    # key answers 401.\n"
         "    # supports_usage: true\n"
         "    # usage_type: minimax_token_plan\n"
         "    #\n"
         "    # The console link works either way and sends no request at all.\n"
         "    usage_console_url: https://platform.minimax.cn/console/usage\n"
         "    models:\n"
         "      MiniMax-M3.1-Flash:\n"
         "        max_context_tokens: 1000000\n"
         "        max_output_tokens: 128000\n"
         "        supports_tools: true\n"
         "        supports_reasoning: true\n"
         "        supports_vision: true\n"
         "        reasoning_effort: auto\n"
         "\n"
         "# The default is the first provider here and the FIRST model in its models\n"
         "# list (MiniMax-M3.1-Flash right now). Move something up to change it; the\n"
         "# order is the switch, there is no separate default to keep in sync.\n";
  return out.str();
}

/// The Xiaomi MiMo flavour of the same one-key setup.
///
/// MiMo runs two gateways and they cannot be mixed: the pay-as-you-go API
/// (api.xiaomimimo.com, an `sk-` key) and the Token Plan subscription gateway
/// (token-plan-cn.xiaomimimo.com, a `tp-`/`ttp-` key). The key says which one
/// it is, so the endpoint follows the key - see the caller.
///
/// The quota query is **off** here, and it cannot be on: MiMo has no endpoint
/// that answers "how much is left" for an API key. The console's own endpoint
/// wants a logged-in Xiaomi session (401 for a key), and the Token Plan
/// gateway only speaks the OpenAI-compatible API. So the file carries the
/// console link instead, which sends no request at all.
///
/// `reasoning_content: keep` says out loud what the endpoint heuristic
/// already does: the v2.6 models think by default, and MiMo's docs ask for
/// the assistant's reasoning to be passed back on the next request in
/// thinking mode. Writing it down keeps the behaviour independent of the
/// "which endpoint wants it" guess (measured 2026-10-26 with a real Token
/// Plan key: the gateway accepts the request with *and* without it, as long
/// as the history is consistent - a history that has it on some assistant
/// messages and not on others is the one MiMo complains about).
std::string mimo_config_yaml(const std::string& api_key, const std::string& api_url,
                             const std::string& console_url) {
  std::ostringstream out;
  out << "# Generated by the tea_agent first-run quick setup.\n"
         "# Everything here can be edited: add providers, reorder the models list,\n"
         "# point api_url at another endpoint, and so on.\n"
         "version: 1\n"
         "\n"
         "providers:\n"
         "  mimo:\n"
         "    api_url: "
      << yaml_single_quote(api_url)
      << "\n"
         "    api_key: "
      << yaml_single_quote(api_key)
      << "\n"
         "    # MiMo has no quota endpoint an API key can use: the console's own\n"
         "    # usage API wants a logged-in Xiaomi session, and the gateway only\n"
         "    # speaks the OpenAI-compatible API. So the badge in the top bar is\n"
         "    # a link to the console (it sends no request at all), and there is\n"
         "    # no quota query to turn on.\n"
         "    usage_console_url: "
      << yaml_single_quote(console_url)
      << "\n"
         "    # The v2.6 models think by default, and MiMo asks for the assistant's\n"
         "    # reasoning_content to be passed back on the next request in thinking\n"
         "    # mode. The agent does that anyway; saying it here keeps the\n"
         "    # behaviour independent of the endpoint guess.\n"
         "    reasoning_content: keep\n"
         "    models:\n"
         "      mimo-v2.6-flash:\n"
         "        max_context_tokens: 1000000\n"
         "        max_output_tokens: 128000\n"
         "        supports_tools: true\n"
         "        supports_reasoning: true\n"
         "        supports_vision: true\n"
         "        reasoning_effort: auto\n"
         "      mimo-v2.6-pro:\n"
         "        max_context_tokens: 1000000\n"
         "        max_output_tokens: 128000\n"
         "        supports_tools: true\n"
         "        supports_reasoning: true\n"
         "        supports_vision: true\n"
         "        reasoning_effort: auto\n"
         "\n"
         "# The default is the first provider here and the FIRST model in its models\n"
         "# list (mimo-v2.6-flash right now). Move something up to change it; the\n"
         "# order is the switch, there is no separate default to keep in sync.\n";
  return out.str();
}

/// provider.yaml holds an API key. New files are created with the process umask

/// (usually 0644, world-readable); tighten it to owner-only where the OS has
/// POSIX permissions. Best effort: a filesystem without chmod is not an error.
void restrict_file_permissions(const std::string& path) {
#ifndef _WIN32
  ::chmod(path.c_str(), 0600);
#else
  (void)path;
#endif
}

/// Guard for the wipe (POST /api/destroy): never hand a filesystem root, an
/// empty string or a relative path to a recursive delete. The list of targets is
/// built by us, so this is the last line of defence rather than a policy.
bool is_wipeable_path(const std::string& path) {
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

const WebAsset* find_embedded_asset(const std::string& path) {
  for (std::size_t i = 0; i < kWebAssetCount; ++i) {
    if (path == kWebAssets[i].path) return &kWebAssets[i];
  }
  return nullptr;
}

}  // namespace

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



  // ---- helpers -----------------------------------------------------------
  void install_routes();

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
  /// the workspace itself uses).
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
  /// agent.md, per-workspace log). Project directories are never touched.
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
    // 0 字节处截断（图标发出去就是半张图）。图片的尺寸有构建期的 static_assert
    // 保证，不需要再算一次。
    if (std::strncmp(asset->mime, "image/", 6) != 0) {
      const std::size_t term = std::strlen(asset->data);
      if (n > term) n = term;
    }
    res.set_content(std::string(asset->data, n), asset->mime);
    res.set_header("Cache-Control", "no-store");
    return true;
  }
};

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

  std::vector<WorkspaceEntry> entries;
  {
    std::lock_guard<std::mutex> lock(mu);
    for (std::size_t i = 0; i < registry->entries().size(); ++i) {
      entries.push_back(registry->entries()[i]);
    }
  }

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
    if (!turn->workspace.create_session("", &created, &e)) {
      return fail(500, "session_error", e);
    }
    turn->session = created;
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
    // No file (or a broken one): the machine's setting stands.
    return config->settings.journal_nightly_hour;
  }
  return effective.journal_nightly_hour;
}

void ApiServer::Impl::journal_nightly_check() {
  const int64_t now = now_ms();
  const int hour_now = local_hour_of_day(now);
  const std::string today = local_date_string(now);

  std::vector<WorkspaceEntry> entries;
  {
    std::lock_guard<std::mutex> lock(mu);
    for (std::size_t i = 0; i < registry->entries().size(); ++i) {
      entries.push_back(registry->entries()[i]);
    }
  }

  for (std::size_t i = 0; i < entries.size(); ++i) {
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
      "The round has a bounded budget: spend it on what happened, not on checking.";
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
  spec.budget.max_wall_ms = 15 * 60 * 1000;
  spec.budget.max_iterations = 40;
  spec.budget.max_tool_calls = 80;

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
    const std::string provider_name =
        trim(json_string(body, "provider", config->active_provider));
    const ProviderInfo* provider = config->provider(provider_name);
    if (!provider) {
      send_error(res, 400, "unknown_provider", "no provider named '" + provider_name + "'");
      return;
    }
    if (!provider->has_key()) {
      send_error(res, 409, "no_api_key",
                 "provider '" + provider->name + "' has no api_key configured");
      return;
    }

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
  });

  // ---- static ------------------------------------------------------------
  svr.Get("/", [this](const httplib::Request&, httplib::Response& res) {
    if (!serve_asset("index.html", res)) {
      send_error(res, 500, "no_assets", "the embedded web UI is missing");
    }
  });
  // NOTE: inside a bracket expression write the '-' LAST and unescaped:
  // libstdc++ up to GCC 6 throws std::regex_error("Invalid range in bracket
  // expression") for "\\-", which aborted the agent at startup on the
  // aarch64 target (Linaro GCC 6.5 runtime). The character set is identical.
  svr.Get(R"(/([A-Za-z0-9_.-]+))", [this](const httplib::Request& req, httplib::Response& res) {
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
  svr.Get("/api/health", [this](const httplib::Request&, httplib::Response& res) {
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

  svr.Get("/api/errors", [this](const httplib::Request&, httplib::Response& res) {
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
  });

  svr.Get("/api/capabilities", [this](const httplib::Request&, httplib::Response& res) {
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
    features["approvals"] = false;     // the agent cannot stop a turn and ask
    features["idempotency"] = false;   // no Idempotency-Key on the turn level
    features["exec_fence"] = false;    // the command tool is not fenced
    features["mcp"] = true;            // MCP servers can add tools
    features["request_id"] = true;     // every answer carries X-Request-Id
    features["error_catalog"] = true;  // GET /api/errors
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
        {"POST", "/api/chat", "0.16.0"},
        {"GET", "/api/turns", "0.19.0"},
        {"GET", "/api/turns/{turn_id}", "0.19.0"},
        {"GET", "/api/turns/{turn_id}/events", "0.19.0"},
        {"POST", "/api/turns/{turn_id}/stop", "0.19.0"},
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
  });

  svr.Get("/api/status", [this](const httplib::Request& req, httplib::Response& res) {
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
  });

  svr.Post("/api/exec", [this](const httplib::Request& req, httplib::Response& res) {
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
  });

  // ---- first-run configuration -------------------------------------------
  // A missing provider.yaml is not fatal any more: the server comes up in setup
  // mode, the UI uploads the file, and the config is reloaded in place.
  svr.Get("/api/config/status", [this](const httplib::Request&, httplib::Response& res) {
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
  });

  svr.Post("/api/config", [this](const httplib::Request& req, httplib::Response& res) {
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
  svr.Post("/api/config/reload", [this](const httplib::Request&, httplib::Response& res) {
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
    const std::string provider_name =
        trim(json_string(body, "provider", config->active_provider));
    const ProviderInfo* provider = config->provider(provider_name);
    if (!provider) {
      send_error(res, 400, "unknown_provider", "no provider named '" + provider_name + "'");
      return;
    }
    if (!provider->has_key()) {
      send_error(res, 409, "no_api_key",
                 "provider '" + provider->name + "' has no api_key configured");
      return;
    }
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
      nlohmann::json calls = nlohmann::json::array();
      for (std::size_t i = 0; i < result.tool_calls.size(); ++i) {
        const ToolCall& call = result.tool_calls[i];
        nlohmann::json c = nlohmann::json::object();
        c["id"] = call.id;
        c["name"] = call.name;
        c["arguments"] = call.raw_arguments;
        calls.push_back(c);
      }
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
          nlohmann::json calls = nlohmann::json::array();
          for (std::size_t i = 0; i < result.tool_calls.size(); ++i) {
            const ToolCall& call = result.tool_calls[i];
            nlohmann::json c = nlohmann::json::object();
            c["id"] = call.id;
            c["name"] = call.name;
            c["arguments"] = call.raw_arguments;
            calls.push_back(c);
          }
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
  });

  // ---- first-run quick setup: a key is the whole config -------------------
  // The upload gate normally asks for a complete provider.yaml, which is a lot
  // to type on a phone or a headless board. This route builds the file from an
  // API key alone - DeepSeek (default model deepseek-flash), MiniMax (default
  // model MiniMax-M3.1-Flash) or Xiaomi MiMo (default model mimo-v2.6-flash) -
  // and applies it with the same validation as an upload. The key is written to
  // provider.yaml and never echoed back: the response describes the result, not
  // the config.
  svr.Post("/api/config/quickstart", [this](const httplib::Request& req,
                                            httplib::Response& res) {
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    const std::string provider = to_lower(trim(json_string(body, "provider", "deepseek")));
    if (provider != "deepseek" && provider != "minimax" && provider != "mimo") {
      send_error(res, 400, "unsupported_provider",
                 "quick setup supports: deepseek, minimax, mimo (got '" + provider + "')");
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
    std::string yaml_text;
    if (provider == "minimax") {
      // api.minimax.cn is the endpoint the project documents; the global
      // api.minimax.io works the same way and can be passed as api_url.
      if (api_url.empty()) api_url = "https://api.minimax.cn/v1";
      yaml_text = minimax_config_yaml(api_key, api_url);
    } else if (provider == "mimo") {
      // MiMo runs two gateways and the key says which one it is: the
      // pay-as-you-go API (sk-...) and the Token Plan subscription
      // (tp-... / ttp-...). They cannot be mixed - a Token Plan key on the
      // pay-as-you-go gateway answers 401, and the other way round too. The
      // key shape is the only hint we get, so it picks the endpoint; an
      // explicit api_url always wins.
      const bool token_plan = starts_with(api_key, "tp-") || starts_with(api_key, "ttp-");
      if (api_url.empty()) {
        api_url = token_plan ? "https://token-plan-cn.xiaomimimo.com/v1"
                             : "https://api.xiaomimimo.com/v1";
      }
      const std::string console_url =
          token_plan ? "https://platform.xiaomimimo.com/#/console/plan-manage"
                     : "https://platform.xiaomimimo.com/#/console/usage";
      yaml_text = mimo_config_yaml(api_key, api_url, console_url);
    } else {
      if (api_url.empty()) api_url = "https://api.deepseek.com";
      yaml_text = deepseek_config_yaml(api_key, api_url);
    }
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
  });

  svr.Get("/api/providers", [this](const httplib::Request&, httplib::Response& res) {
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
    asr_info["configured"] = config->asr.configured && !config->asr.url.empty();
    asr_info["model"] = config->asr.model;
    if (!config->asr.error.empty()) asr_info["error"] = config->asr.error;
    j["asr"] = asr_info;

    j["warnings"] = config->warnings;
    send_json(res, j);
  });

  // How much of a provider's subscription is left. The endpoint is provider
  // specific (MiniMax M Plan: a 5-hour window and a weekly window), so the
  // server makes the call with the provider's own key - the browser never
  // sees it.
  svr.Get(R"(/api/providers/([^/]+)/usage)", [this](const httplib::Request& req, httplib::Response& res) {
    const std::string name = req.matches[1];
    const ProviderInfo* p = config->provider(name);
    if (!p) {
      send_error(res, 404, "not_found", "no provider named '" + name + "'");
      return;
    }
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
    const std::string name = req.matches[1];
    const ProviderInfo* p = config->provider(name);
    if (!p) {
      send_error(res, 404, "not_found", "no provider named '" + name + "'");
      return;
    }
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
  });

  // Write the confirmed model list into provider.yaml. Only the `models:`
  // block of this one provider is rewritten - the other providers, the
  // comments and the settings block stay exactly as they were.
  svr.Post(R"(/api/providers/([^/]+)/models)", [this](const httplib::Request& req, httplib::Response& res) {
    const std::string name = req.matches[1];
    const ProviderInfo* p = config->provider(name);
    if (!p) {
      send_error(res, 404, "not_found", "no provider named '" + name + "'");
      return;
    }
    // The config is reloaded below, which frees the provider table: keep the
    // name, not the pointer.
    const std::string provider_name = p->name;

    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    auto it = body.find("models");
    if (it == body.end() || !it->is_array()) {
      send_error(res, 400, "bad_request", "'models' must be an array of model objects");
      return;
    }
    if (it->size() > 512) {
      send_error(res, 400, "too_many_models",
                 "a provider with more than 512 models is not a provider");
      return;
    }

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
    if (!read_file(config->path, &yaml_text)) {
      send_error(res, 500, "io_error", "cannot read " + config->path);
      return;
    }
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
    const std::string name = req.matches[1];
    const ProviderInfo* p = config->provider(name);
    if (!p) {
      send_error(res, 404, "not_found", "no provider named '" + name + "'");
      return;
    }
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
    if (!parse_json_body(req, &body, res)) return;
    auto it = body.find("models");
    if (it == body.end() || !it->is_array()) {
      send_error(res, 400, "bad_request", "'models' must be an array of model objects");
      return;
    }
    if (it->size() > 512) {
      send_error(res, 400, "too_many_models",
                 "a provider with more than 512 models is not a provider");
      return;
    }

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
    if (!read_file(config->path, &yaml_text)) {
      send_error(res, 500, "io_error", "cannot read " + config->path);
      return;
    }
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
  });

  svr.Get("/api/tools", [this](const httplib::Request&, httplib::Response& res) {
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
  svr.Get("/api/mcp/servers", [this](const httplib::Request&, httplib::Response& res) {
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
  });

  svr.Post("/api/mcp/refresh", [this](const httplib::Request&, httplib::Response& res) {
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
  });

  svr.Post(R"(/api/mcp/servers/([^/]+)/call)", [this](const httplib::Request& req,
                                                      httplib::Response& res) {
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
  svr.Get("/api/asr/status", [this](const httplib::Request&, httplib::Response& res) {
    nlohmann::json j = nlohmann::json::object();
    j["configured"] = config->asr.configured && !config->asr.url.empty();
    j["url"] = config->asr.url;
    j["model"] = config->asr.model;
    if (!config->asr.error.empty()) j["error"] = config->asr.error;
    send_json(res, j);
  });

  svr.Post("/api/asr/transcribe", [this](const httplib::Request& req, httplib::Response& res) {
    if (!config->asr.configured || config->asr.url.empty()) {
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
    const AsrResult r = asr_transcribe(config->asr, req.body);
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
  });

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
            if (!open_workspace(id, &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(id, &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            send_json(res, system_prompt_info(ws));
          });

  svr.Put(R"(/api/workspaces/([^/]+)/system-prompt)",
          [this](const httplib::Request& req, httplib::Response& res) {
            nlohmann::json body;
            if (!parse_json_body(req, &body, res)) return;
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
  // ---- sessions ----------------------------------------------------------
  // ---- history search ------------------------------------------------------
  // Search the workspace's conversations: the titles, what was said, what was
  // thought, what was called - and the trajectory, where a command's output
  // lives. The query is a literal string (完全字符串匹配), like the file search.
  svr.Get(R"(/api/workspaces/([^/]+)/sessions/search)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
             if (!open_workspace(req.matches[1].str(), &ws, &err)) {
               send_error(res, 404, "not_found", err);
               return;
             }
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
             if (!open_workspace(req.matches[1].str(), &ws, &err)) {
               send_error(res, 404, "not_found", err);
               return;
             }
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
             if (!open_workspace(req.matches[1].str(), &ws, &err)) {
               send_error(res, 404, "not_found", err);
               return;
             }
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

  // ---- memory ------------------------------------------------------------
  svr.Get(R"(/api/workspaces/([^/]+)/memory)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
          });

  svr.Post(R"(/api/workspaces/([^/]+)/memory)",
           [this](const httplib::Request& req, httplib::Response& res) {
             nlohmann::json body;
             if (!parse_json_body(req, &body, res)) return;
             Workspace ws;
             std::string err;
             if (!open_workspace(req.matches[1].str(), &ws, &err)) {
               send_error(res, 404, "not_found", err);
               return;
             }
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
           });

  svr.Delete(R"(/api/workspaces/([^/]+)/memory/([^/]+))",
             [this](const httplib::Request& req, httplib::Response& res) {
               Workspace ws;
               std::string err;
               if (!open_workspace(req.matches[1].str(), &ws, &err)) {
                 send_error(res, 404, "not_found", err);
                 return;
               }
               if (!ws.delete_memory_note(req.matches[2].str(), &err)) {
                 send_error(res, 404, "not_found", err);
                 return;
               }
               send_ok(res);
             });

  // ---- agent.md (workspace experience log) -------------------------------
  // The file is injected into the system prompt on every turn and maintained by
  // the agent through toolkit_agent_doc; these routes let a human read and fix it
  // from the web UI without shelling into the device.
  svr.Get(R"(/api/workspaces/([^/]+)/agent-doc)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
          });

  svr.Put(R"(/api/workspaces/([^/]+)/agent-doc)",
          [this](const httplib::Request& req, httplib::Response& res) {
            nlohmann::json body;
            if (!parse_json_body(req, &body, res)) return;
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
          });

  // ---- knowledge pages (L3) ----------------------------------------------
  // One page per thing this workspace understands. The agent writes them with
  // the file tools; these routes let a person read, fix and delete a page from
  // the web UI.
  svr.Get(R"(/api/workspaces/([^/]+)/knowledge)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            nlohmann::json j = nlohmann::json::object();
            j["pages"] = ws.knowledge_pages();
            j["dir"] = ws.display_path(ws.knowledge_dir());
            send_json(res, j);
          });

  svr.Get(R"(/api/workspaces/([^/]+)/knowledge/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
          });

  svr.Put(R"(/api/workspaces/([^/]+)/knowledge/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            nlohmann::json body;
            if (!parse_json_body(req, &body, res)) return;
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
          });

  svr.Delete(R"(/api/workspaces/([^/]+)/knowledge/([^/]+))",
             [this](const httplib::Request& req, httplib::Response& res) {
               Workspace ws;
               std::string err;
               if (!open_workspace(req.matches[1].str(), &ws, &err)) {
                 send_error(res, 404, "not_found", err);
                 return;
               }
               if (!ws.knowledge_delete(req.matches[2].str(), &err)) {
                 send_error(res, 404, "not_found", err);
                 return;
               }
               LOG_INFO("knowledge: page '", req.matches[2].str(), "' deleted from the web UI");
               send_ok(res);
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
           });

  svr.Get(R"(/api/workspaces/([^/]+)/journal)",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            nlohmann::json j = nlohmann::json::object();
            j["days"] = ws.journal_days();
            j["dir"] = ws.display_path(ws.journal_dir());
            const NightlyJournalState nightly = ws.journal_nightly_state();
            j["nightly"] = nlohmann::json::object();
            j["nightly"]["hour"] = ws.settings().journal_nightly_hour;
            j["nightly"]["date"] = nightly.date;
            j["nightly"]["at"] = nightly.at;
            j["nightly"]["session_id"] = nightly.session_id;
            j["nightly"]["turn_id"] = nightly.turn_id;
            j["nightly"]["outcome"] = nightly.outcome;
            j["nightly"]["attempts"] = nightly.attempts;
            j["nightly"]["stop_reason"] = nightly.stop_reason;
            send_json(res, j);
          });

  svr.Get(R"(/api/workspaces/([^/]+)/journal/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
          });

  svr.Put(R"(/api/workspaces/([^/]+)/journal/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            nlohmann::json body;
            if (!parse_json_body(req, &body, res)) return;
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
            send_json(res, roles_info(ws));
          });

  svr.Get(R"(/api/workspaces/([^/]+)/roles/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
          });

  svr.Put(R"(/api/workspaces/([^/]+)/roles/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            nlohmann::json body;
            if (!parse_json_body(req, &body, res)) return;
            Workspace ws;
            std::string err;
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
          });

  svr.Delete(R"(/api/workspaces/([^/]+)/roles/([^/]+))",
            [this](const httplib::Request& req, httplib::Response& res) {
              Workspace ws;
              std::string err;
              if (!open_workspace(req.matches[1].str(), &ws, &err)) {
                send_error(res, 404, "not_found", err);
                return;
              }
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
             nlohmann::json body;
             if (!parse_json_body(req, &body, res)) return;
             Workspace ws;
             std::string err;
             if (!open_workspace(req.matches[1].str(), &ws, &err)) {
               send_error(res, 404, "not_found", err);
               return;
             }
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
           });

  // The switch itself: point the workspace at a role ("" clears it). The
  // change lands in the next turn - a running turn keeps its role.
  svr.Post(R"(/api/workspaces/([^/]+)/role)",
           [this](const httplib::Request& req, httplib::Response& res) {
             nlohmann::json body;
             if (!parse_json_body(req, &body, res)) return;
             Workspace ws;
             std::string err;
             if (!open_workspace(req.matches[1].str(), &ws, &err)) {
               send_error(res, 404, "not_found", err);
               return;
             }
             const std::string id = trim(json_string(body, "role"));
             if (!ws.set_current_role(id, &err)) {
               send_error(res, 400, "bad_request", err);
               return;
             }
             nlohmann::json j = roles_info(ws);
             j["ok"] = true;
             send_json(res, j);
           });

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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }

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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
            if (!open_workspace(req.matches[1].str(), &ws, &err)) {
              send_error(res, 404, "not_found", err);
              return;
            }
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
             if (!open_workspace(req.matches[1].str(), &ws, &err)) {
               send_error(res, 404, "not_found", err);
               return;
             }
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

  // ---- chat (SSE) --------------------------------------------------------
  svr.Post("/api/chat", [this](const httplib::Request& req, httplib::Response& res) {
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
    const std::string workspace_id = json_string(body, "workspace_id");
    if (workspace_id.empty()) {
      send_error(res, 400, "bad_request", "'workspace_id' is required");
      return;
    }
    const std::string requested_session = request_session_id(req, body);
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
    {
      nlohmann::json::const_iterator it = body.find("insert");
      if (it != body.end() && !it->is_null()) {
        if (!it->is_string() || !parse_insert_mode(it->get<std::string>(), &insert_mode)) {
          send_error(res, 400, "bad_request",
                     "'insert' must be \"after\" (the message waits for the running turn to "
                     "end) or \"now\" (the running turn takes it before its next tool call)");
          return;
        }
      }
    }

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
            return;
          }
          QueuedPrompt queued;
          queued.id = make_id("q_");
          queued.text = trim(message);
          queued.created_at = now_iso8601();
          queued.mode = insert_mode;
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
            return;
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
            return;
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

    // ---- what the turn is asked to do -------------------------------------
    TurnSpec spec;
    spec.workspace_id = workspace_id;
    spec.session_id = requested_session;
    spec.message = message;
    spec.a2_chain = request_chain_with_self(req);
    spec.request_id = response_request_id(res);
    spec.provider = json_string(body, "provider");
    spec.model = json_string(body, "model");
    // The agent loop as a primitive: a caller that keeps its own policy may hand
    // in the persona it wants and the tools it is willing to let the model use.
    spec.system_prompt = trim(json_string(body, "system_prompt"));
    // The stage profile: the one the caller named, or the workspace's current
    // one. It is resolved when the turn starts.
    spec.role_id = trim(json_string(body, "role"));
    // The task this turn works on (the task queue lives in the task
    // server, so the caller says what the work is; this side only tells the
    // model "this turn works on that task").
    spec.task_id = trim(json_string(body, "task_id"));
    spec.task_context = trim(json_string(body, "task_context"));

    // The tools this turn may use. The caller may name them at the top level
    // or inside the policy block (the task queue puts them there). Naming an
    // empty list means "no tools at all" - that is different from saying
    // nothing about them.
    {
      auto tools_it = body.find("tools");
      if (tools_it != body.end() && tools_it->is_array()) {
        spec.tools_given = true;
        for (std::size_t i = 0; i < tools_it->size(); ++i) {
          if ((*tools_it)[i].is_string()) spec.tools.push_back((*tools_it)[i].get<std::string>());
        }
      } else {
        nlohmann::json::const_iterator policy_it = body.find("policy");
        if (policy_it != body.end() && policy_it->is_object()) {
          nlohmann::json::const_iterator pol_tools = policy_it->find("tools");
          if (pol_tools != policy_it->end() && !pol_tools->is_null() &&
              !(pol_tools->is_array() && pol_tools->empty()) &&
              !(pol_tools->is_string() && trim(pol_tools->get<std::string>()).empty())) {
            spec.tools_given = true;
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
              if (!names[i].empty()) spec.tools.push_back(names[i]);
            }
          }
        }
      }
    }
    // The budget of the turn. The request may only tighten the machine's
    // ceilings - see TurnBudget::tightened_by.
    {
      std::string limits_err;
      if (!parse_turn_limits(body, &spec.budget, &limits_err)) {
        send_error(res, 400, "bad_request", limits_err);
        return;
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
        if (known) spec.knob_overrides[key] = k.value();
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
          if (!one.empty()) spec.allow_paths.push_back(one);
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
          std::vector<std::string>* targets[2] = {&spec.exec_policy.allow,
                                                   &spec.exec_policy.deny};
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
  svr.Get(R"(/api/turns)", [this](const httplib::Request&, httplib::Response& res) {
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
  });

  // ---- what was cut off ---------------------------------------------------
  //
  // The turns that did not end normally, as the durable records describe
  // them: the ones the process went away in the middle of, and the ones the
  // provider gave up on. It is the operator's view after a restart - "what
  // did I lose, and how far did it get?".
  svr.Get("/api/recovery", [this](const httplib::Request& req, httplib::Response& res) {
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
  });

  svr.Get(R"(/api/turns/([^/]+))", [this](const httplib::Request& req, httplib::Response& res) {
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
  });

  svr.Post(R"(/api/turns/([^/]+)/stop)", [this](const httplib::Request& req, httplib::Response& res) {
    const std::string turn_id = req.matches[1].str();
    if (!trajectory_id_is_safe(turn_id)) {
      send_error(res, 400, "bad_request", "that is not a turn id");
      return;
    }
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
  });

  svr.Get(R"(/api/turns/([^/]+)/events)", [this](const httplib::Request& req, httplib::Response& res) {
    const std::string turn_id = req.matches[1].str();
    if (!trajectory_id_is_safe(turn_id)) {
      send_error(res, 400, "bad_request", "that is not a turn id");
      return;
    }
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
  });

  // ---- re-attaching to a turn that is still running -----------------------
  // "Is this session's turn still running, and from which sequence number can I
  // replay it?" The UI asks when it opens a session - a reload, a second tab, a
  // laptop waking up - so a turn that outlived its connection is picked up
  // instead of being shown as a conversation that stopped mid-sentence.
  svr.Get("/api/chat/turn", [this](const httplib::Request& req, httplib::Response& res) {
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
  });

  // Every turn that is still running, newest first. A browser that opens cold -
  // another machine, another profile, no localStorage - has no idea what it was
  // looking at, so this is how it finds work in progress instead of landing on
  // the first workspace in the index and showing an empty chat.
  svr.Get("/api/chat/turns", [this](const httplib::Request&, httplib::Response& res) {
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
  });

  // Re-attach: replay everything after `since` (0 or omitted = the whole buffer),
  // then follow live. This is what a reopened browser calls.
  svr.Post("/api/chat/attach", [this](const httplib::Request& req, httplib::Response& res) {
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
  });

  svr.Post("/api/chat/stop", [this](const httplib::Request& req, httplib::Response& res) {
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
    {
      nlohmann::json::const_iterator it = body.find("insert");
      if (it != body.end() && !it->is_null()) {
        if (!it->is_string() || !parse_insert_mode(it->get<std::string>(), &insert_mode)) {
          send_error(res, 400, "bad_request",
                     "'insert' must be \"after\" (the message waits for the running turn to "
                     "end) or \"now\" (the running turn takes it before its next tool call)");
          return;
        }
      }
    }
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
  });

  svr.Post("/api/chat/queue/cancel", [this](const httplib::Request& req,
                                            httplib::Response& res) {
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
  });

  svr.Get("/api/chat/queue", [this](const httplib::Request& req, httplib::Response& res) {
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
  });

  // ---- shell (a real terminal on this machine) ---------------------------
  //
  // No model and no agent are involved: the browser drives a shell (bash on
  // Linux, PowerShell on Windows) that runs on this device. The output is
  // read with a cursor, so a browser that reloads - or opens the page on
  // another machine - picks up where it left off.
  svr.Get("/api/shell", [this](const httplib::Request&, httplib::Response& res) {
    const ShellCapability cap = shell_capability();
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["available"] = cap.available;
    j["platform"] = cap.platform;
    j["backend"] = cap.backend;
    j["shell"] = cap.shell;
    j["reason"] = cap.reason;
    // The UI refuses a too-big file before sending it, and says why. The same
    // number the upload route enforces, from the one place that defines it.
    j["upload_max_bytes"] = static_cast<long long>(upload_max_bytes());
    j["upload_max_text"] = upload_max_text();
    send_json(res, j);
  });

  svr.Get("/api/shell/sessions", [this](const httplib::Request&, httplib::Response& res) {
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["sessions"] = shells.list_json();
    send_json(res, j);
  });

  svr.Post("/api/shell/session", [this](const httplib::Request& req, httplib::Response& res) {
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    const std::string shell = json_string(body, "shell");
    int cols = 80;
    int rows = 24;
    if (body.contains("cols") && body["cols"].is_number_integer()) {
      cols = body["cols"].get<int>();
    }
    if (body.contains("rows") && body["rows"].is_number_integer()) {
      rows = body["rows"].get<int>();
    }
    // The shell starts in the workspace the browser is looking at, so "ls"
    // means the project and not the server's own directory.
    std::string cwd;
    const std::string workspace_id = json_string(body, "workspace_id");
    if (!workspace_id.empty()) {
      WorkspaceEntry copy;
      bool found = false;
      {
        std::lock_guard<std::mutex> lock(mu);
        const WorkspaceEntry* entry = registry->find(workspace_id);
        if (entry) {
          copy = *entry;
          found = true;
        }
      }
      if (found && !copy.path.empty() && path_is_dir(copy.path)) cwd = copy.path;
    }
    std::string id;
    std::string err;
    if (!shells.create(shell, cwd, cols, rows, &id, &err)) {
      send_error(res, 400, "shell_unavailable", err);
      return;
    }
    std::shared_ptr<ShellSession> session = shells.find(id);
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["id"] = id;
    if (session) j["session"] = session->status_json();
    send_json(res, j);
  });

  svr.Get(R"(/api/shell/session/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["id"] = id;
    j["session"] = session->status_json();
    send_json(res, j);
  });

  // What the user typed. `data` is plain text (the browser sends the keys it
  // got, control characters included); `data_b64` is the same thing for a
  // client that has raw bytes.
  svr.Post(R"(/api/shell/session/([^/]+)/input)",
           [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    std::string data;
    const std::string b64 = json_string(body, "data_b64");
    if (!b64.empty()) {
      if (!base64_decode(b64, &data)) {
        send_error(res, 400, "bad_request", "'data_b64' is not valid base64");
        return;
      }
    } else {
      data = json_string(body, "data");
    }
    std::string err;
    if (!session->write(data, &err)) {
      send_error(res, 409, "write_failed", err);
      return;
    }
    send_ok(res);
  });

  // The output, as bytes since `cursor`. `wait` makes the request block until
  // there is something to read (or the timeout expires), so an idle terminal
  // costs no traffic at all.
  svr.Get(R"(/api/shell/session/([^/]+)/output)",
          [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    // A shell nobody touched for an hour is closed: a forgotten tab must not
    // keep a process (and its memory) alive forever.
    shells.reap(60 * 60 * 1000);
    std::size_t cursor = 0;
    if (req.has_param("cursor")) {
      const std::string raw = req.get_param_value("cursor");
      try {
        cursor = static_cast<std::size_t>(std::stoull(raw));
      } catch (...) {
        cursor = 0;
      }
    }
    int wait_ms = 0;
    if (req.has_param("wait")) {
      const std::string raw = req.get_param_value("wait");
      try {
        wait_ms = std::stoi(raw);
      } catch (...) {
        wait_ms = 0;
      }
    }
    if (wait_ms < 0) wait_ms = 0;
    if (wait_ms > 30000) wait_ms = 30000;
    if (wait_ms > 0) session->wait_for_output(cursor, wait_ms);

    std::string data;
    std::size_t next = cursor;
    bool resync = false;
    session->read_since(cursor, &data, &next, &resync);
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["id"] = id;
    j["data_b64"] = base64_encode(data);
    j["cursor"] = static_cast<long long>(next);
    j["resync"] = resync;
    j["ended"] = session->ended();
    j["running"] = session->running();
    j["exit_code"] = session->exit_code();
    send_json(res, j);
  });

  svr.Post(R"(/api/shell/session/([^/]+)/resize)",
           [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    int cols = 0;
    int rows = 0;
    if (body.contains("cols") && body["cols"].is_number_integer()) {
      cols = body["cols"].get<int>();
    }
    if (body.contains("rows") && body["rows"].is_number_integer()) {
      rows = body["rows"].get<int>();
    }
    if (cols <= 0 || rows <= 0) {
      send_error(res, 400, "bad_request", "'cols' and 'rows' are required");
      return;
    }
    std::string err;
    if (!session->resize(cols, rows, &err)) {
      send_error(res, 409, "resize_failed", err);
      return;
    }
    send_ok(res);
  });

  svr.Delete(R"(/api/shell/session/([^/]+))",
             [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    if (!shells.close(id)) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    send_ok(res);
  });

  // The same thing, but as a POST: a browser that goes away can only say so
  // with a beacon (navigator.sendBeacon), and a beacon is always a POST.
  // Without this, every reload of the page leaves a shell behind, and after
  // eight reloads the terminal says "too many shell sessions are open".
  svr.Post(R"(/api/shell/session/([^/]+)/close)",
           [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    if (!shells.close(id)) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    send_ok(res);
  });

  // ---- files to and from the terminal -----------------------------------
  //
  // Upload: the body is the file, the name is in the query. It lands in the
  // session's directory (the one the shell started in), or in `dir` when the
  // caller names one (absolute, or relative to that directory). The name is
  // reduced to its last component, so "../../etc/passwd" cannot walk out.
  //
  // It goes through httplib's content-reader path on purpose: the body is
  // streamed to disk chunk by chunk, so a 100 MB file costs a 16 KB buffer and
  // not 100 MB of RAM. The `Post(pattern, handler, limit)` overload gives this
  // one route its own body limit; every other route keeps the server-wide
  // in-memory cap.
  svr.Post(
      R"(/api/shell/session/([^/]+)/upload)",
      [this](const httplib::Request& req, httplib::Response& res,
             const httplib::ContentReader& reader) {
        const std::string id = req.matches[1].str();
        std::shared_ptr<ShellSession> session = shells.find(id);
        if (!session) {
          send_error(res, 404, "not_found", "no such shell session: " + id);
          return;
        }
        const std::size_t limit = upload_max_bytes();
        // Refuse a too-big file before its body is sent: the browser knows the
        // size, so telling it now saves a transfer that can only end in 413.
        // A 4xx answer closes the connection (httplib does that for every
        // error status), so the unread body cannot be mistaken for the next
        // request on a kept-alive socket.
        if (req.get_header_value_u64("Content-Length") > limit) {
          send_error(res, 413, "too_large",
                     "the file is larger than " + upload_max_text() +
                         " (raise TEA_AGENT_UPLOAD_MB to allow more)");
          return;
        }
        std::string name = req.has_param("name") ? req.get_param_value("name") : "";
        name = path_filename(name);
        if (name.empty() || name == "." || name == "..") {
          send_error(res, 400, "bad_request", "'name' is required");
          return;
        }
        std::string dir = session->cwd();
        if (dir.empty()) dir = path_absolute(".");
        const std::string want = req.has_param("dir") ? trim(req.get_param_value("dir")) : "";
        if (!want.empty()) {
          dir =
              path_is_absolute(want) ? path_absolute(want) : path_absolute(path_join(dir, want));
        }
        if (!make_dirs(dir)) {
          send_error(res, 500, "io_error", "cannot create " + dir);
          return;
        }
        const std::string target = path_join(dir, name);
        // The file appears under its final name only when the last byte is in:
        // a reader (another turn, the shell, a human) never sees a half file.
        tea::AtomicFileWriter writer(target);
        std::string err;
        if (!writer.open(&err)) {
          send_error(res, 500, "io_error", "cannot write " + target + ": " + err);
          return;
        }
        const bool read_ok = reader([&writer](const char* data, std::size_t len) {
          return writer.write(data, len);
        });
        if (!read_ok) {
          writer.abort();
          // The body stopped early: either the client went away, the disk gave
          // up, or the route limit was hit (httplib answers 413 itself then and
          // clears whatever we put in the response, so setting one here would
          // be pointless - but a JSON error for a plain disconnect still is).
          if (res.status != 413) {
            send_error(res, 500, "io_error",
                       "the upload stopped before the whole file arrived");
          }
          return;
        }
        if (!writer.commit(&err)) {
          send_error(res, 500, "io_error", "cannot finish " + target + ": " + err);
          return;
        }
        const uint64_t bytes = writer.bytes();
        LOG_INFO("shell: uploaded ", name, " (", human_size(static_cast<long long>(bytes)),
                 ") to ", target);
        nlohmann::json j = nlohmann::json::object();
        j["ok"] = true;
        j["path"] = target;
        j["name"] = name;
        j["dir"] = dir;
        j["bytes"] = static_cast<long long>(bytes);
        send_json(res, j);
      },
      upload_max_bytes());

  // Download: the file the path names, sent as an attachment. A relative path
  // is resolved against the session's directory. The shell sees the whole
  // machine, so the download does too - it is the same privilege the session
  // already has.
  svr.Get(R"(/api/shell/session/([^/]+)/file)",
          [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    const std::string raw = req.has_param("path") ? req.get_param_value("path") : "";
    if (raw.empty()) {
      send_error(res, 400, "bad_request", "'path' is required");
      return;
    }
    std::string base = session->cwd();
    if (base.empty()) base = path_absolute(".");
    const std::string target = path_is_absolute(raw) ? path_absolute(raw)
                                                     : path_absolute(path_join(base, raw));
    if (!path_is_file(target)) {
      send_error(res, 404, "not_found",
                 path_exists(target) ? "not a regular file" : "file not found: " + target);
      return;
    }
    LOG_INFO("shell: downloading ", target, " (", human_size(file_size(target)), ")");
    if (!stream_file_attachment(res, target, false)) {
      send_error(res, 500, "io_error", "cannot open " + target);
      return;
    }
  });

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

    // a2_tunnel sits next to this binary.
    std::string sidecar = executable_path();
    const std::size_t slash = sidecar.find_last_of("/\\");
    const std::string directory =
        slash == std::string::npos ? std::string() : sidecar.substr(0, slash + 1);
#ifdef _WIN32
    sidecar = directory + "a2_tunnel.exe";
#else
    sidecar = directory + "a2_tunnel";
#endif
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
