// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// http.h -- minimal HTTP/1.1 client.
//
// Two interchangeable backends:
//   * "socket"  : plain HTTP/1.1 over TCP, portable, used for http:// URLs.
//   * "winhttp" : WinHTTP (schannel), handles both http:// and https://.
//
// The engine can be forced globally with http_set_engine(), which is what the
// --http-engine command line flag does.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <atomic>

namespace tea {

struct HttpHeader {
  std::string name;
  std::string value;
};

struct ParsedUrl {
  std::string scheme;
  std::string host;
  std::string path;   // includes the leading '/'
  std::string query;  // without the leading '?'
  int port = 0;
  bool valid = false;
  std::string error;
  bool is_https() const { return scheme == "https"; }
  std::string host_header() const;
  std::string request_target() const;
};

struct HttpRequest {
  std::string method = "POST";
  std::string url;
  std::vector<HttpHeader> headers;
  std::string body;
  std::string content_type = "application/json";
  int connect_timeout_ms = 30000;
  int read_timeout_ms = 600000;
  /// Stop appending to HttpResponse::body after this many bytes (0 = no limit).
  /// Streaming callers use this so a long SSE response does not grow unbounded.
  size_t body_limit = 0;
  bool follow_redirects = true;
  /// Stop waiting when this flag is set (the user pressed 中断).
  ///
  /// The transfer is not just abandoned between chunks: a backend that is
  /// waiting for bytes that never come (a provider that thought for five
  /// minutes before its first token, a half-open connection) wakes up at least
  /// every 200 ms and gives up. Without this, "stop" waited for the read
  /// timeout, which is ten minutes for a chat request - the turn looked like
  /// it had ignored the button.
  ///
  /// Null => the transfer runs to completion (or the read timeout).
  const std::atomic<bool>* cancel = nullptr;
};

struct HttpResponse {
  bool ok = false;  // got an HTTP status line
  bool aborted = false;
  int status = 0;
  std::string body;
  std::vector<HttpHeader> headers;
  std::string error;
  std::string effective_url;
  long long elapsed_ms = 0;
  std::string header(const std::string& name) const;  // case-insensitive, first match
};

/// Return false to abort the transfer early.
using HttpChunkCallback = std::function<bool(const char* data, std::size_t len)>;

ParsedUrl parse_url(const std::string& url);

/// Force a backend name ("auto", "socket", "winhttp", "tls"). Unknown names are
/// ignored. "tls" is an alias for "socket" (which performs TLS for https://).
void http_set_engine(const std::string& name);
std::string http_engine();
/// Human readable list of backends compiled into this binary.
std::string http_available_engines();
/// Hosts for which WinHTTP has been given up on this process: the bundled TLS
/// backend took over after WinHTTP failed at the connection level. Empty on
/// non-Windows builds and when WinHTTP works.
std::vector<std::string> http_socket_fallback_hosts();

HttpResponse http_perform(const HttpRequest& req, const HttpChunkCallback& on_chunk = nullptr);

// ---- backends (exported for direct use/testing) ----
HttpResponse http_perform_socket(const HttpRequest& req, const HttpChunkCallback& on_chunk);
#ifdef _WIN32
HttpResponse http_perform_winhttp(const HttpRequest& req, const HttpChunkCallback& on_chunk);
#endif

/// The absolute URL a `Location` header points at, resolved against the URL
/// that answered. Empty when the header is empty.
inline std::string resolve_redirect_url(const ParsedUrl& base, const std::string& location) {
  if (location.empty()) return std::string();
  if (location.find("://") != std::string::npos) return location;
  std::string origin = base.scheme + "://" + base.host_header();
  if (location.front() == '/') return origin + location;
  std::string dir = base.path;
  const std::size_t slash = dir.rfind('/');
  dir = (slash == std::string::npos) ? std::string("/") : dir.substr(0, slash + 1);
  return origin + dir + location;
}

}  // namespace tea
