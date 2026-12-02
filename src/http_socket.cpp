// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// http_socket.cpp -- portable plain-HTTP/1.1 backend (TCP sockets).
#include "http.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

#include "log.h"
#include "net_nss.h"
#include "tls.h"
#include "util.h"
#include "version.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "net_compat.h"

namespace tea {
namespace {

#ifdef _WIN32
using tea_socket_t = SOCKET;
const tea_socket_t kInvalidSocket = INVALID_SOCKET;
void close_socket(tea_socket_t s) {
  if (s != INVALID_SOCKET) closesocket(s);
}
int last_socket_error() { return WSAGetLastError(); }
bool error_is_timeout(int e) { return e == WSAETIMEDOUT || e == WSAEWOULDBLOCK; }
std::string socket_error_text(int e) {
  char* buffer = nullptr;
  const DWORD n = FormatMessageA(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, static_cast<DWORD>(e), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
      reinterpret_cast<char*>(&buffer), 0, nullptr);
  std::string text = (n && buffer) ? std::string(buffer, n) : ("socket error " + std::to_string(e));
  if (buffer) LocalFree(buffer);
  return trim(text);
}
void ensure_winsock() {
  static std::once_flag once;
  std::call_once(once, [] {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
  });
}
#else  // ---------------------------------------------------------------------
using tea_socket_t = int;
const tea_socket_t kInvalidSocket = -1;
void close_socket(tea_socket_t s) {
  if (s >= 0) ::close(s);
}
int last_socket_error() { return errno; }
bool error_is_timeout(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS; }
std::string socket_error_text(int e) { return std::strerror(e); }
void ensure_winsock() {}
int select_nfds(tea_socket_t s) { return static_cast<int>(s) + 1; }
#endif

int wait_ready(tea_socket_t s, bool want_write, int timeout_ms) {
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(s, &fds);
  timeval tv;
  int ms = timeout_ms < 0 ? 0 : timeout_ms;
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
#ifdef _WIN32
  return ::select(0, want_write ? nullptr : &fds, want_write ? &fds : nullptr, nullptr, &tv);
#else
  return ::select(select_nfds(s), want_write ? nullptr : &fds, want_write ? &fds : nullptr, nullptr,
                  &tv);
#endif
}

void set_nonblocking(tea_socket_t s, bool nonblocking) {
#ifdef _WIN32
  u_long mode = nonblocking ? 1 : 0;
  ioctlsocket(s, FIONBIO, &mode);
#else
  int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return;
  if (nonblocking) {
    fcntl(s, F_SETFL, flags | O_NONBLOCK);
  } else {
    fcntl(s, F_SETFL, flags & ~O_NONBLOCK);
  }
#endif
}

/// A statically linked glibc cannot load NSS modules safely: getaddrinfo
/// dlopen()s libnss_resolve.so.2 / libnss_mdns*.so.2 from /etc/nsswitch.conf,
/// and mixing a shared module into a static binary segfaults (verified with a
/// 20-line static repro on a systemd-resolved host). Pinning the "hosts"
/// database to the two implementations glibc compiles in keeps DNS working.
///
/// The trade-off, which only applies to static builds: systemd-resolved's
/// module and mDNS are bypassed. Plain DNS still works - on such hosts
/// /etc/resolv.conf points at the 127.0.0.53 stub, so names still resolve
/// through systemd-resolved, just without its NSS front end.
void configure_nss_for_static_build() {
#if defined(TEA_STATIC_LIBC) && defined(__GLIBC__)
  static std::once_flag once;
  std::call_once(once, [] {
    if (!tea::configure_nss_for_static_build()) {
      LOG_WARN("nss: cannot restrict the hosts database to 'files dns'; "
               "name resolution may crash in this statically linked build");
    } else {
      LOG_DEBUG("nss: hosts lookups restricted to 'files dns' (static build)");
    }
  });
#endif
}

tea_socket_t tcp_connect(const std::string& host, int port, int timeout_ms,
                         const std::atomic<bool>* cancel, std::string* err) {
  ensure_winsock();
  configure_nss_for_static_build();
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  addrinfo* list = nullptr;
  char port_text[16];
  std::snprintf(port_text, sizeof(port_text), "%d", port);
  const int rc = getaddrinfo(host.c_str(), port_text, &hints, &list);
  if (rc != 0 || !list) {
    *err = "cannot resolve host '" + host + "'";
    return kInvalidSocket;
  }

  tea_socket_t fd = kInvalidSocket;
  std::string last_error;
  for (addrinfo* ai = list; ai != nullptr; ai = ai->ai_next) {
    tea_socket_t s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (s == kInvalidSocket) continue;

    set_nonblocking(s, true);
    const int cr = ::connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
    bool connected = (cr == 0);
    if (!connected) {
      const int e = last_socket_error();
      if (error_is_timeout(e)) {
        // Wait in slices when a stop flag exists, so pressing 中断 while the
        // provider's host is unreachable does not sit in connect() for the
        // whole connect timeout.
        const int64_t deadline = timeout_ms > 0 ? now_ms() + timeout_ms : 0;
        for (;;) {
          if (cancel != nullptr && cancel->load()) {
            last_error = "cancelled by user";
            break;
          }
          int slice = timeout_ms;
          if (cancel != nullptr) {
            slice = 200;
            if (deadline > 0) {
              const int64_t left = deadline - now_ms();
              if (left <= 0) {
                last_error = "connection timed out";
                break;
              }
              if (left < slice) slice = static_cast<int>(left);
            }
          }
          const int ready = wait_ready(s, true, slice);
          if (ready > 0) {
            int so_error = 0;
#ifdef _WIN32
            int len = sizeof(so_error);
#else
            socklen_t len = sizeof(so_error);
#endif
            if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &len) ==
                    0 &&
                so_error == 0) {
              connected = true;
            } else {
              last_error = socket_error_text(so_error);
            }
            break;
          }
          if (ready < 0) {
            last_error = socket_error_text(last_socket_error());
            break;
          }
          if (cancel == nullptr) {
            last_error = "connection timed out";
            break;
          }
        }
      } else {
        last_error = socket_error_text(e);
      }
    }
    if (!connected) {
      close_socket(s);
      continue;
    }

    set_nonblocking(s, false);
    tea_disable_sigpipe(static_cast<std::intptr_t>(s));
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
#ifdef _WIN32
    DWORD rcv = static_cast<DWORD>(timeout_ms > 0 ? timeout_ms : 60000);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
#else
    timeval tv;
    tv.tv_sec = (timeout_ms > 0 ? timeout_ms : 60000) / 1000;
    tv.tv_usec = ((timeout_ms > 0 ? timeout_ms : 60000) % 1000) * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    fd = s;
    break;
  }
  freeaddrinfo(list);
  if (fd == kInvalidSocket) *err = last_error.empty() ? "connection failed" : last_error;
  return fd;
}

bool send_all_fd(tea_socket_t fd, const std::string& data, int timeout_ms,
                 const std::atomic<bool>* cancel, std::string* err) {
  size_t sent = 0;
  while (sent < data.size()) {
    if (cancel != nullptr && cancel->load()) {
      *err = "cancelled by user";
      return false;
    }
    const int n = ::send(fd, data.data() + sent, static_cast<int>(data.size() - sent),
                         TEA_SEND_FLAGS);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    const int e = last_socket_error();
    if (error_is_timeout(e)) {
      if (cancel == nullptr) {
        if (wait_ready(fd, true, timeout_ms) > 0) continue;
        *err = "send timed out";
        return false;
      }
      // With a stop flag, wait in slices (a provider that stops reading the
      // request must not make "stop" wait for the whole send timeout).
      const int64_t deadline = timeout_ms > 0 ? now_ms() + timeout_ms : 0;
      for (;;) {
        if (cancel->load()) {
          *err = "cancelled by user";
          return false;
        }
        int slice = 200;
        if (deadline > 0) {
          const int64_t left = deadline - now_ms();
          if (left <= 0) {
            *err = "send timed out";
            return false;
          }
          if (left < slice) slice = static_cast<int>(left);
        }
        const int ready = wait_ready(fd, true, slice);
        if (ready > 0) break;
        if (ready < 0) {
          *err = "send failed: " + socket_error_text(last_socket_error());
          return false;
        }
      }
      continue;
    }
    *err = "send failed: " + socket_error_text(e);
    return false;
  }
  return true;
}

/// How long a single socket read may block. Short values are used when the
/// caller wants to look at a stop flag between reads (see Conn::fill);
/// otherwise the value chosen at connect time stands.
void set_recv_timeout_ms(tea_socket_t s, int ms) {
#ifdef _WIN32
  DWORD value = static_cast<DWORD>(ms > 0 ? ms : 1);
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&value), sizeof(value));
#else
  timeval tv;
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

/// A connection that transparently adds TLS when the URL is https://.
struct Conn {
  tea_socket_t fd = kInvalidSocket;
  std::unique_ptr<TlsStream> tls;
  std::string buf;
  bool eof = false;
  std::string err;
  /// The turn's stop flag, when there is one (see HttpRequest::cancel).
  const std::atomic<bool>* cancel = nullptr;
  /// What the socket layer blocks on at most before the loop looks at
  /// `cancel` again. Only used when `cancel` is set: with no stop button in
  /// play the caller's read timeout is the deadline, as it always was.
  int poll_slice_ms = 200;

  ~Conn() { close_socket(fd); }

  bool cancelled() const { return cancel != nullptr && cancel->load(); }

  /// How long the next wait may block: the slice, or what is left of the
  /// caller's deadline when that is shorter.
  int next_slice(int64_t deadline) const {
    if (deadline <= 0) return poll_slice_ms;
    const int64_t left = deadline - now_ms();
    if (left <= 0) return 0;
    return left < poll_slice_ms ? static_cast<int>(left) : poll_slice_ms;
  }

  bool send_all(const std::string& data, int timeout_ms, std::string* out_err) {
    if (tls) return tls->write(data.data(), data.size(), out_err);
    return send_all_fd(fd, data, timeout_ms, cancel, out_err);
  }

  /// Pull more bytes into `buf`. Returns false on fatal error (err set).
  ///
  /// With a cancel flag the wait happens in small slices: a turn that was
  /// stopped while the provider was "thinking" must end in a moment, not
  /// after `read_timeout_ms` (ten minutes).
  bool fill(int timeout_ms) {
    if (eof) return true;
    const int64_t deadline = timeout_ms > 0 ? now_ms() + timeout_ms : 0;
    char tmp[16384];
    if (tls) {
      // The TLS layer waits for the peer itself: it watches the stop flag and
      // its own deadline (TlsStream::set_wait_policy), including while a
      // half-received record sits inside mbedTLS. Slicing the wait out here
      // would only hide the flag from the one place that can see it.
      if (cancelled()) {
        err = "cancelled by user";
        return false;
      }
      std::string tls_err;
      const int n = tls->read(tmp, sizeof(tmp), &tls_err);
      if (n > 0) {
        buf.append(tmp, static_cast<size_t>(n));
        return true;
      }
      if (n == 0) {
        eof = true;
        return true;
      }
      err = tls_err.empty() ? "TLS read failed" : tls_err;
      return false;
    }
    for (;;) {
      if (cancelled()) {
        err = "cancelled by user";
        return false;
      }
      const int slice = cancel != nullptr ? next_slice(deadline) : (timeout_ms > 0 ? timeout_ms : 0);
      if (cancel != nullptr && slice == 0) {
        err = "read timed out after " + std::to_string(timeout_ms) + "ms";
        return false;
      }
      const int ready = wait_ready(fd, false, slice);
      if (ready < 0) {
        err = "recv failed: " + socket_error_text(last_socket_error());
        return false;
      }
      if (ready == 0) {
        if (cancel != nullptr) {
          if (deadline > 0 && now_ms() >= deadline) {
            err = "read timed out after " + std::to_string(timeout_ms) + "ms";
            return false;
          }
          continue;  // a slice passed; the cancel check happens at the top
        }
        err = "read timed out after " + std::to_string(timeout_ms) + "ms";
        return false;
      }
      const int n = ::recv(fd, tmp, sizeof(tmp), 0);
      if (n > 0) {
        buf.append(tmp, static_cast<size_t>(n));
        return true;
      }
      if (n == 0) {
        eof = true;
        return true;
      }
      const int e = last_socket_error();
      if (error_is_timeout(e) && cancel != nullptr) continue;  // a slice passed
      err = "recv failed: " + socket_error_text(e);
      return false;
    }
  }

  bool ensure(size_t need, int timeout_ms) {
    while (buf.size() < need && !eof) {
      if (!fill(timeout_ms)) return false;
    }
    return true;
  }

  /// Read one CRLF/LF terminated line (line returned without the terminator).
  bool read_line(std::string* line, int timeout_ms) {
    for (;;) {
      const size_t nl = buf.find('\n');
      if (nl != std::string::npos) {
        std::string out = buf.substr(0, nl);
        buf.erase(0, nl + 1);
        if (!out.empty() && out.back() == '\r') out.pop_back();
        *line = out;
        return true;
      }
      if (eof) {
        if (buf.empty()) return false;
        *line = buf;
        buf.clear();
        return true;
      }
      if (!fill(timeout_ms)) return false;
    }
  }
};

size_t find_header_end(const std::string& buf, size_t* sep_len) {
  const size_t crlf = buf.find("\r\n\r\n");
  const size_t lf = buf.find("\n\n");
  if (crlf == std::string::npos && lf == std::string::npos) return std::string::npos;
  if (crlf != std::string::npos && (lf == std::string::npos || crlf <= lf)) {
    *sep_len = 4;
    return crlf;
  }
  *sep_len = 2;
  return lf;
}

std::string resolve_redirect(const ParsedUrl& base, const std::string& location) {
  if (location.empty()) return std::string();
  if (location.find("://") != std::string::npos) return location;
  std::string origin = base.scheme + "://" + base.host_header();
  if (location.front() == '/') return origin + location;
  std::string dir = base.path;
  const size_t slash = dir.rfind('/');
  dir = (slash == std::string::npos) ? std::string("/") : dir.substr(0, slash + 1);
  return origin + dir + location;
}

struct BodySink {
  HttpResponse* res;
  const HttpChunkCallback* cb;
  size_t limit;
  bool stop = false;

  void push(const char* data, size_t len) {
    if (stop || len == 0) return;
    if (limit == 0 || res->body.size() < limit) {
      const size_t room = (limit == 0) ? len : (limit - res->body.size());
      res->body.append(data, len < room ? len : room);
    }
    if (*cb) {
      if (!(*cb)(data, len)) {
        stop = true;
        res->aborted = true;
      }
    }
  }
};

HttpResponse perform_once(const HttpRequest& req, const HttpChunkCallback& on_chunk) {
  HttpResponse res;
  res.effective_url = req.url;
  const ParsedUrl url = parse_url(req.url);
  if (!url.valid) {
    res.error = url.error;
    return res;
  }
  if (url.scheme != "http" && url.scheme != "https") {
    res.error = "socket engine only supports http:// and https:// URLs";
    return res;
  }

  std::string err;
  Conn conn;
  conn.cancel = req.cancel;
  conn.fd = tcp_connect(url.host, url.port, req.connect_timeout_ms, req.cancel, &err);
  if (conn.fd == kInvalidSocket) {
    res.error = err;
    return res;
  }
  // tcp_connect used the connect timeout for both socket directions (it is the
  // only number it has). A read is governed by the read timeout instead: the
  // connect timeout as the cap on recv() was an accident, and it is what made
  // a slow provider look like a dead one after 30 seconds.
  {
    const int read_ms = req.read_timeout_ms > 0 ? req.read_timeout_ms : 600000;
    set_recv_timeout_ms(conn.fd, read_ms);
  }

  if (url.is_https()) {
    if (!tls_available()) {
      res.error =
          "https:// support is not compiled into this build (no TLS backend, and WinHTTP is not "
          "available)";
      return res;
    }
    std::string tls_err;
    conn.tls = tls_wrap_socket(static_cast<std::intptr_t>(conn.fd), &tls_err);
    if (!conn.tls) {
      res.error = tls_err;
      return res;
    }
    // The handshake is bounded by the connect timeout, the reads that follow
    // by the read timeout; both watch the turn's stop flag, so 中断 is seen
    // even while the provider says nothing at all.
    if (req.cancel != nullptr) set_recv_timeout_ms(conn.fd, conn.poll_slice_ms);
    conn.tls->set_wait_policy(req.cancel, req.connect_timeout_ms);
    if (!conn.tls->handshake(url.host, &tls_err)) {
      res.error = tls_err;
      return res;
    }
    conn.tls->set_wait_policy(req.cancel, req.read_timeout_ms);
    LOG_DEBUG("http: TLS established with ", url.host, " (", conn.tls->description(), ")");
  }

  std::string head;
  head.reserve(512);
  head += req.method;
  head += ' ';
  head += url.request_target();
  head += " HTTP/1.1\r\nHost: ";
  head += url.host_header();
  head += "\r\nUser-Agent: tea_agent/" + std::string(tea::version_string()) + "\r\nAccept: */*\r\nAccept-Encoding: identity\r\nConnection: close\r\n";
  bool has_content_type = false;
  bool has_content_length = false;
  for (const auto& h : req.headers) {
    const std::string lname = to_lower(h.name);
    if (lname == "content-type") has_content_type = true;
    if (lname == "content-length") has_content_length = true;
    head += h.name;
    head += ": ";
    head += h.value;
    head += "\r\n";
  }
  if (!req.body.empty()) {
    if (!has_content_type) {
      head += "Content-Type: ";
      head += req.content_type;
      head += "\r\n";
    }
    if (!has_content_length) {
      head += "Content-Length: ";
      head += std::to_string(req.body.size());
      head += "\r\n";
    }
  }
  head += "\r\n";

  if (!conn.send_all(head, req.connect_timeout_ms, &err) ||
      (!req.body.empty() && !conn.send_all(req.body, req.connect_timeout_ms, &err))) {
    res.error = err;
    return res;
  }

  // ---- status line + headers ----
  size_t sep_len = 0;
  while (find_header_end(conn.buf, &sep_len) == std::string::npos) {
    if (conn.buf.size() > 512 * 1024) {
      res.error = "response headers too large";
      return res;
    }
    if (!conn.fill(req.read_timeout_ms)) {
      res.error = conn.err.empty() ? "connection closed before response headers" : conn.err;
      return res;
    }
    if (conn.eof && find_header_end(conn.buf, &sep_len) == std::string::npos) {
      res.error = "connection closed before response headers";
      return res;
    }
  }
  const size_t header_end = find_header_end(conn.buf, &sep_len);
  const std::string header_block = conn.buf.substr(0, header_end);
  conn.buf.erase(0, header_end + sep_len);

  const std::vector<std::string> lines = split_lines(header_block);
  if (lines.empty()) {
    res.error = "empty response";
    return res;
  }
  {
    const std::vector<std::string> parts = split(lines[0], ' ');
    if (parts.size() < 2) {
      res.error = "malformed status line: " + lines[0];
      return res;
    }
    res.status = std::atoi(parts[1].c_str());
    res.ok = res.status > 0;
  }
  for (size_t i = 1; i < lines.size(); ++i) {
    const size_t colon = lines[i].find(':');
    if (colon == std::string::npos) continue;
    HttpHeader h;
    h.name = trim(lines[i].substr(0, colon));
    h.value = trim(lines[i].substr(colon + 1));
    res.headers.push_back(h);
  }

  // ---- body ----
  BodySink sink{&res, &on_chunk, req.body_limit, false};
  const std::string transfer_encoding = to_lower(res.header("transfer-encoding"));
  const bool chunked = transfer_encoding.find("chunked") != std::string::npos;
  long long content_length = -1;
  const std::string cl = res.header("content-length");
  if (!cl.empty()) content_length = std::atoll(cl.c_str());

  if (chunked) {
    for (;;) {
      if (sink.stop) break;
      std::string size_line;
      if (!conn.read_line(&size_line, req.read_timeout_ms)) {
        if (!conn.err.empty()) res.error = conn.err;
        break;
      }
      const size_t semi = size_line.find(';');
      if (semi != std::string::npos) size_line = size_line.substr(0, semi);
      const long long chunk_size = std::strtoll(trim(size_line).c_str(), nullptr, 16);
      if (chunk_size < 0) {
        res.error = "malformed chunk size";
        break;
      }
      if (chunk_size == 0) {
        // consume optional trailers
        std::string trailer;
        while (conn.read_line(&trailer, req.read_timeout_ms) && !trailer.empty()) {
        }
        break;
      }
      if (!conn.ensure(static_cast<size_t>(chunk_size) + 2, req.read_timeout_ms)) {
        if (!conn.err.empty()) res.error = conn.err;
        break;
      }
      sink.push(conn.buf.data(), static_cast<size_t>(chunk_size));
      conn.buf.erase(0, static_cast<size_t>(chunk_size) + 2);
    }
  } else if (content_length >= 0) {
    size_t remaining = static_cast<size_t>(content_length);
    if (!conn.buf.empty()) {
      const size_t take = conn.buf.size() < remaining ? conn.buf.size() : remaining;
      sink.push(conn.buf.data(), take);
      conn.buf.erase(0, take);
      remaining -= take;
    }
    while (remaining > 0 && !sink.stop) {
      if (!conn.fill(req.read_timeout_ms)) {
        if (!conn.err.empty()) res.error = conn.err;
        break;
      }
      if (conn.buf.empty()) {
        if (conn.eof) {
          res.error = "connection closed before the full body was received";
          break;
        }
        continue;
      }
      const size_t take = conn.buf.size() < remaining ? conn.buf.size() : remaining;
      sink.push(conn.buf.data(), take);
      conn.buf.erase(0, take);
      remaining -= take;
    }
  } else {
    if (!conn.buf.empty()) {
      sink.push(conn.buf.data(), conn.buf.size());
      conn.buf.clear();
    }
    while (!sink.stop && !conn.eof) {
      if (!conn.fill(req.read_timeout_ms)) {
        if (!conn.err.empty()) res.error = conn.err;
        break;
      }
      if (!conn.buf.empty()) {
        sink.push(conn.buf.data(), conn.buf.size());
        conn.buf.clear();
      }
    }
  }
  return res;
}

}  // namespace

HttpResponse http_perform_socket(const HttpRequest& req, const HttpChunkCallback& on_chunk) {
  HttpRequest current = req;
  const int64_t start = now_ms();
  HttpResponse res;
  for (int hop = 0; hop <= 5; ++hop) {
    res = perform_once(current, on_chunk);
    res.effective_url = current.url;
    if (!req.follow_redirects || !res.ok) break;
    if (res.status != 301 && res.status != 302 && res.status != 303 && res.status != 307 &&
        res.status != 308) {
      break;
    }
    const std::string location = res.header("location");
    if (location.empty()) break;
    const ParsedUrl base = parse_url(current.url);
    const std::string next = resolve_redirect(base, location);
    if (next.empty()) break;
    LOG_DEBUG("http: redirect ", res.status, " -> ", next);
    HttpResponse redirect_body;  // discard the redirect body
    current.url = next;
    if (res.status == 303 || ((res.status == 301 || res.status == 302) && current.method == "POST")) {
      current.method = "GET";
      current.body.clear();
    }
  }
  res.elapsed_ms = now_ms() - start;
  return res;
}

}  // namespace tea
