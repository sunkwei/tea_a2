// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ws_client.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <cerrno>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <sys/select.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <unistd.h>
#endif

#include "net_compat.h"

namespace tea {
namespace {

#ifdef _WIN32
using sock_t = SOCKET;
const sock_t kBadSocket = INVALID_SOCKET;
bool sock_valid(sock_t s) { return s != INVALID_SOCKET; }
int sock_last_error() { return WSAGetLastError(); }
void sock_close(sock_t s) { ::closesocket(s); }
int sock_send(sock_t s, const char* data, int len) {
  return ::send(s, data, len, TEA_SEND_FLAGS);
}
int sock_recv(sock_t s, char* data, int len) { return ::recv(s, data, len, 0); }
int sock_connect(sock_t s, const sockaddr* addr, int len) { return ::connect(s, addr, len); }
int sock_wait(sock_t s, bool want_write, int timeout_ms) {
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(s, &fds);
  const int ms = timeout_ms < 0 ? 0 : timeout_ms;
  timeval tv;
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  return ::select(0, want_write ? nullptr : &fds, want_write ? &fds : nullptr, nullptr, &tv);
}
void sock_get_error(sock_t s, int* out) {
  int v = 0;
  int n = static_cast<int>(sizeof(v));
  ::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&v), &n);
  *out = v;
}
void sock_set_nodelay(sock_t s) {
  char one = 1;
  ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, static_cast<int>(sizeof(one)));
}
void sock_set_nonblocking(sock_t s) {
  u_long nb = 1;
  ::ioctlsocket(s, FIONBIO, &nb);
}
bool error_in_progress(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINVAL; }
bool error_would_block(int e) { return e == WSAEWOULDBLOCK; }
bool error_interrupted(int) { return false; }
void sockets_startup() {
  static bool once = [] {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    return true;
  }();
  (void)once;
}
std::string socket_error_text(int e) {
  return "winsock error " + std::to_string(e) + " (0x" + [&] {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%x", static_cast<unsigned>(e));
    return std::string(buf);
  }() + ")";
}
#else
using sock_t = int;
const sock_t kBadSocket = -1;
bool sock_valid(sock_t s) { return s >= 0; }
int sock_last_error() { return errno; }
void sock_close(sock_t s) { ::close(s); }
int sock_send(sock_t s, const char* data, int len) {
  return static_cast<int>(::send(s, data, static_cast<std::size_t>(len), TEA_SEND_FLAGS));
}
int sock_recv(sock_t s, char* data, int len) { return static_cast<int>(::recv(s, data, static_cast<std::size_t>(len), 0)); }
int sock_connect(sock_t s, const sockaddr* addr, int len) {
  return ::connect(s, addr, static_cast<socklen_t>(len));
}
int sock_wait(sock_t s, bool want_write, int timeout_ms) {
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(s, &fds);
  const int ms = timeout_ms < 0 ? 0 : timeout_ms;
  timeval tv;
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  return ::select(s + 1, want_write ? nullptr : &fds, want_write ? &fds : nullptr, nullptr, &tv);
}
void sock_get_error(sock_t s, int* out) {
  int v = 0;
  socklen_t n = sizeof(v);
  ::getsockopt(s, SOL_SOCKET, SO_ERROR, &v, &n);
  *out = v;
}
void sock_set_nodelay(sock_t s) {
  int one = 1;
  ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}
void sock_set_nonblocking(sock_t s) {
  const int flags = fcntl(s, F_GETFL, 0);
  if (flags >= 0) fcntl(s, F_SETFL, flags | O_NONBLOCK);
}
bool error_in_progress(int e) { return e == EINPROGRESS || e == EAGAIN || e == EWOULDBLOCK; }
bool error_would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
bool error_interrupted(int e) { return e == EINTR; }
void sockets_startup() {}
std::string socket_error_text(int e) { return std::strerror(e); }
#endif

std::int64_t steady_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct WsUrl {
  bool tls = false;
  std::string host;
  int port = 0;
  std::string path = "/";
  bool valid = false;
  std::string error;
};

WsUrl parse_ws_url(const std::string& url) {
  WsUrl out;
  const std::size_t scheme_end = url.find("://");
  if (scheme_end == std::string::npos) {
    out.error = "not a ws:// or wss:// URL";
    return out;
  }
  const std::string scheme = url.substr(0, scheme_end);
  if (scheme == "wss") out.tls = true;
  else if (scheme == "ws") out.tls = false;
  else {
    out.error = "unsupported scheme '" + scheme + "' (expected ws:// or wss://)";
    return out;
  }
  const std::size_t auth_start = scheme_end + 3;
  std::size_t auth_end = url.find_first_of("/?#", auth_start);
  if (auth_end == std::string::npos) auth_end = url.size();
  std::string hostport = url.substr(auth_start, auth_end - auth_start);
  const std::size_t at = hostport.rfind('@');
  if (at != std::string::npos) hostport = hostport.substr(at + 1);
  if (hostport.empty()) {
    out.error = "the URL has no host";
    return out;
  }
  if (hostport[0] == '[') {
    const std::size_t close = hostport.find(']');
    if (close == std::string::npos) {
      out.error = "malformed IPv6 host";
      return out;
    }
    out.host = hostport.substr(1, close - 1);
    if (close + 1 < hostport.size() && hostport[close + 1] == ':') {
      out.port = std::atoi(hostport.c_str() + close + 2);
    }
  } else {
    const std::size_t colon = hostport.rfind(':');
    if (colon != std::string::npos) {
      out.host = hostport.substr(0, colon);
      out.port = std::atoi(hostport.c_str() + colon + 1);
    } else {
      out.host = hostport;
    }
  }
  if (out.host.empty()) {
    out.error = "the URL has no host";
    return out;
  }
  if (out.port <= 0) out.port = out.tls ? 443 : 80;
  if (out.port > 65535) {
    out.error = "the port is out of range";
    return out;
  }
  std::string tail = url.substr(auth_end);
  const std::size_t hash = tail.find('#');
  if (hash != std::string::npos) tail = tail.substr(0, hash);
  if (tail.empty() || tail[0] != '/') tail = "/" + tail;
  out.path = tail;
  out.valid = true;
  return out;
}

sock_t tcp_connect(const std::string& host, int port, int timeout_ms, std::string* err) {
  sockets_startup();
  addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* list = nullptr;
  const std::string port_text = std::to_string(port);
  if (::getaddrinfo(host.c_str(), port_text.c_str(), &hints, &list) != 0 || list == nullptr) {
    *err = "cannot resolve " + host;
    return kBadSocket;
  }
  sock_t result = kBadSocket;
  for (addrinfo* ai = list; ai != nullptr && !sock_valid(result); ai = ai->ai_next) {
    sock_t s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (!sock_valid(s)) continue;
    sock_set_nonblocking(s);
    const int cr = sock_connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
    bool ok = (cr == 0);
    if (!ok && error_in_progress(sock_last_error())) {
      const int ready = sock_wait(s, true, timeout_ms);
      if (ready > 0) {
        int so_err = 0;
        sock_get_error(s, &so_err);
        ok = (so_err == 0);
        if (!ok) *err = "connect failed: " + socket_error_text(so_err);
      } else if (ready == 0) {
        *err = "connect to " + host + ":" + port_text + " timed out";
      } else {
        *err = "connect wait failed: " + socket_error_text(sock_last_error());
      }
    } else if (!ok) {
      *err = "connect failed: " + socket_error_text(sock_last_error());
    }
    if (ok) result = s;
    else sock_close(s);
  }
  ::freeaddrinfo(list);
  if (!sock_valid(result)) {
    if (err->empty()) *err = "cannot connect to " + host;
    return kBadSocket;
  }
  tea_disable_sigpipe(static_cast<std::intptr_t>(result));
  sock_set_nodelay(result);
  return result;
}

std::string base64_encode(const unsigned char* data, std::size_t len) {
  static const char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (std::size_t i = 0; i < len; i += 3) {
    const unsigned v = (static_cast<unsigned>(data[i]) << 16) |
                       (i + 1 < len ? static_cast<unsigned>(data[i + 1]) << 8 : 0u) |
                       (i + 2 < len ? static_cast<unsigned>(data[i + 2]) : 0u);
    out.push_back(kTable[(v >> 18) & 63]);
    out.push_back(kTable[(v >> 12) & 63]);
    out.push_back(i + 1 < len ? kTable[(v >> 6) & 63] : '=');
    out.push_back(i + 2 < len ? kTable[v & 63] : '=');
  }
  return out;
}

void random_bytes(unsigned char* dst, std::size_t n) {
  static thread_local std::mt19937 rng([] {
    std::random_device rd;
    std::seed_seq seq{rd(), rd(), rd(), rd()};
    return std::mt19937(seq);
  }());
  for (std::size_t i = 0; i < n; ++i) dst[i] = static_cast<unsigned char>(rng() & 0xff);
}

}  // namespace

WsClient::WsClient() = default;

WsClient::~WsClient() { close(); }

void WsClient::close() {
  tls_.reset();
  if (fd_ != -1) {
    sock_close(static_cast<sock_t>(fd_));
    fd_ = -1;
  }
  rx_.clear();
}

bool WsClient::connect(const std::string& url, int timeout_ms, std::string* err) {
  close();
  const WsUrl u = parse_ws_url(url);
  if (!u.valid) {
    *err = u.error;
    return false;
  }
  const int budget = timeout_ms > 0 ? timeout_ms : 5000;
  const sock_t sock = tcp_connect(u.host, u.port, budget, err);
  if (!sock_valid(sock)) return false;
  fd_ = static_cast<std::intptr_t>(sock);

  if (u.tls) {
    if (!tls_available()) {
      *err = "wss:// needs a TLS backend, and this build has none";
      close();
      return false;
    }
    std::string tls_err;
    tls_ = tls_wrap_socket(fd_, &tls_err);
    if (!tls_) {
      *err = "cannot wrap the socket for TLS: " + tls_err;
      close();
      return false;
    }
    tls_->set_wait_policy(nullptr, budget);
    if (!tls_->handshake(u.host, &tls_err)) {
      *err = tls_err;
      close();
      return false;
    }
  }

  unsigned char key_bytes[16];
  random_bytes(key_bytes, sizeof(key_bytes));
  const std::string key = base64_encode(key_bytes, sizeof(key_bytes));
  std::string host_header = u.host.find(':') != std::string::npos ? ("[" + u.host + "]") : u.host;
  if (u.port != (u.tls ? 443 : 80)) host_header += ":" + std::to_string(u.port);
  const std::string request = "GET " + u.path + " HTTP/1.1\r\n" +
                              "Host: " + host_header + "\r\n" +
                              "Upgrade: websocket\r\n" +
                              "Connection: Upgrade\r\n" +
                              "Sec-WebSocket-Key: " + key + "\r\n" +
                              "Sec-WebSocket-Version: 13\r\n\r\n";
  if (!write_all(request.data(), request.size(), budget, err)) {
    close();
    return false;
  }

  // The upgrade answer is plain HTTP text up to the blank line.
  const std::int64_t deadline = steady_ms() + budget;
  for (;;) {
    const std::size_t end = rx_.find("\r\n\r\n");
    if (end != std::string::npos) {
      const std::string head = rx_.substr(0, end);
      rx_.erase(0, end + 4);
      const std::size_t line_end = head.find("\r\n");
      const std::string status_line = head.substr(0, line_end);
      const std::size_t sp = status_line.find(' ');
      const int code = sp == std::string::npos ? 0 : std::atoi(status_line.c_str() + sp + 1);
      if (code != 101) {
        *err = "the websocket upgrade was refused (" + status_line + ")";
        close();
        return false;
      }
      return true;
    }
    if (rx_.size() > 16384) {
      *err = "the websocket upgrade answer is too large";
      close();
      return false;
    }
    const std::int64_t left = deadline - steady_ms();
    if (left <= 0) {
      *err = "the websocket upgrade timed out";
      close();
      return false;
    }
    std::string read_err;
    const int n = fill(static_cast<int>(std::min<std::int64_t>(left, 1000)), &read_err);
    if (n < 0) {
      *err = read_err.empty() ? "the server closed before upgrading" : read_err;
      close();
      return false;
    }
  }
}

int WsClient::fill(int timeout_ms, std::string* err) {
  if (fd_ == -1 && !tls_) return -1;
  const int wait_ms = timeout_ms > 0 ? timeout_ms : 0;
  char buffer[4096];
  if (tls_) {
    tls_->set_wait_policy(nullptr, wait_ms > 0 ? wait_ms : 1);
    const int ready = tls_->wait_readable(wait_ms);
    if (ready == 0) return 0;
    if (ready < 0) {
      *err = "socket wait failed";
      return -1;
    }
    if (!tls_->has_pending() && ready <= 0) return 0;
    std::string read_err;
    const int n = tls_->read(buffer, sizeof(buffer), &read_err);
    if (n > 0) {
      rx_.append(buffer, static_cast<std::size_t>(n));
      return 1;
    }
    if (n == 0) return -1;  // orderly close
    if (read_err.find("timed out") != std::string::npos) return 0;
    *err = read_err;
    return -1;
  }
  const sock_t s = static_cast<sock_t>(fd_);
  const int ready = sock_wait(s, false, wait_ms);
  if (ready == 0) return 0;
  if (ready < 0) {
    *err = "socket wait failed: " + socket_error_text(sock_last_error());
    return -1;
  }
  for (;;) {
    const int n = sock_recv(s, buffer, static_cast<int>(sizeof(buffer)));
    if (n > 0) {
      rx_.append(buffer, static_cast<std::size_t>(n));
      return 1;
    }
    if (n == 0) return -1;
    const int e = sock_last_error();
    if (error_would_block(e)) return 0;
    if (error_interrupted(e)) continue;
    *err = "recv failed: " + socket_error_text(e);
    return -1;
  }
}

bool WsClient::write_all(const char* data, std::size_t len, int timeout_ms, std::string* err) {
  if (fd_ == -1 && !tls_) {
    *err = "the websocket is not connected";
    return false;
  }
  if (tls_) {
    tls_->set_wait_policy(nullptr, timeout_ms > 0 ? timeout_ms : 5000);
    return tls_->write(data, len, err);
  }
  const sock_t s = static_cast<sock_t>(fd_);
  std::size_t sent = 0;
  const std::int64_t deadline = steady_ms() + (timeout_ms > 0 ? timeout_ms : 5000);
  while (sent < len) {
    const int n = sock_send(s, data + sent, static_cast<int>(len - sent));
    if (n > 0) {
      sent += static_cast<std::size_t>(n);
      continue;
    }
    const int e = sock_last_error();
    if (n < 0 && error_would_block(e)) {
      const std::int64_t left = deadline - steady_ms();
      if (left <= 0) {
        *err = "send timed out";
        return false;
      }
      const int ready = sock_wait(s, true, static_cast<int>(left));
      if (ready > 0) continue;
      *err = ready == 0 ? "send timed out" : ("send wait failed: " + socket_error_text(sock_last_error()));
      return false;
    }
    if (n < 0 && error_interrupted(e)) continue;
    *err = "send failed: " + socket_error_text(e);
    return false;
  }
  return true;
}

bool WsClient::send_frame(std::uint8_t opcode, const char* data, std::size_t len, std::string* err) {
  std::string frame;
  frame.reserve(len + 14);
  frame.push_back(static_cast<char>(0x80 | opcode));  // FIN + opcode
  if (len < 126) {
    frame.push_back(static_cast<char>(0x80 | len));
  } else if (len <= 0xffff) {
    frame.push_back(static_cast<char>(0x80 | 126));
    frame.push_back(static_cast<char>((len >> 8) & 0xff));
    frame.push_back(static_cast<char>(len & 0xff));
  } else {
    frame.push_back(static_cast<char>(0x80 | 127));
    for (int i = 7; i >= 0; --i) {
      frame.push_back(static_cast<char>((static_cast<std::uint64_t>(len) >> (i * 8)) & 0xff));
    }
  }
  unsigned char mask[4];
  random_bytes(mask, sizeof(mask));
  frame.append(reinterpret_cast<const char*>(mask), 4);
  const std::size_t head = frame.size();
  frame.resize(head + len);
  for (std::size_t i = 0; i < len; ++i) {
    frame[head + i] = static_cast<char>(static_cast<unsigned char>(data[i]) ^ mask[i % 4]);
  }
  return write_all(frame.data(), frame.size(), 5000, err);
}

bool WsClient::send_text(const std::string& text, std::string* err) {
  return send_frame(0x1, text.data(), text.size(), err);
}

bool WsClient::send_binary(const std::string& data, std::string* err) {
  return send_frame(0x2, data.data(), data.size(), err);
}

int WsClient::recv_message(std::string* payload, bool* binary, int timeout_ms, std::string* err) {
  payload->clear();
  if (binary) *binary = false;
  const std::int64_t deadline = steady_ms() + (timeout_ms > 0 ? timeout_ms : 0);
  std::string fragments;
  bool frag_binary = false;
  bool in_fragments = false;

  for (;;) {
    // Try to parse one frame from what is already buffered.
    while (rx_.size() >= 2) {
      const unsigned char* b = reinterpret_cast<const unsigned char*>(rx_.data());
      const bool fin = (b[0] & 0x80) != 0;
      const std::uint8_t opcode = b[0] & 0x0f;
      const bool masked = (b[1] & 0x80) != 0;
      std::uint64_t len = b[1] & 0x7f;
      std::size_t off = 2;
      if (len == 126) {
        if (rx_.size() < 4) break;
        len = (static_cast<std::uint64_t>(b[2]) << 8) | b[3];
        off = 4;
      } else if (len == 127) {
        if (rx_.size() < 10) break;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | b[2 + i];
        off = 10;
      }
      if (len > (64u << 20)) {
        *err = "the websocket frame is too large";
        return -1;
      }
      unsigned char mask[4] = {0, 0, 0, 0};
      if (masked) {
        if (rx_.size() < off + 4) break;
        std::memcpy(mask, b + off, 4);
        off += 4;
      }
      if (rx_.size() < off + len) break;
      std::string body = rx_.substr(off, static_cast<std::size_t>(len));
      rx_.erase(0, off + static_cast<std::size_t>(len));
      if (masked) {
        for (std::size_t i = 0; i < body.size(); ++i) {
          body[i] = static_cast<char>(static_cast<unsigned char>(body[i]) ^ mask[i % 4]);
        }
      }
      if (opcode == 0x8) {  // close
        *err = "the server closed the websocket";
        return -1;
      }
      if (opcode == 0x9) {  // ping -> pong
        std::string ignored;
        send_frame(0xa, body.data(), body.size(), &ignored);
        continue;
      }
      if (opcode == 0xa) continue;  // pong
      if (opcode == 0x1 || opcode == 0x2) {
        fragments = body;
        frag_binary = (opcode == 0x2);
        in_fragments = !fin;
        if (fin) {
          *payload = std::move(fragments);
          if (binary) *binary = frag_binary;
          return 1;
        }
        continue;
      }
      if (opcode == 0x0) {  // continuation
        if (!in_fragments) continue;
        fragments += body;
        if (fin) {
          in_fragments = false;
          *payload = std::move(fragments);
          if (binary) *binary = frag_binary;
          return 1;
        }
        continue;
      }
      // Unknown opcode: skip it.
    }

    const std::int64_t left = deadline - steady_ms();
    if (left <= 0) return 0;
    std::string fill_err;
    const int n = fill(static_cast<int>(std::min<std::int64_t>(left, 200)), &fill_err);
    if (n < 0) {
      if (!fill_err.empty() && err) *err = fill_err;
      else if (err && err->empty()) *err = "the websocket connection closed";
      return -1;
    }
  }
}

}  // namespace tea
