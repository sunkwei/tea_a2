// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_sidecar.cpp -- the tunnel sidecar, built into the tea_a2 binary.
//
// It runs as `tea_a2 tunnel ...` (and the same options work as
// `tea_a2 --role ...`).
//
//   agent side (next to the a2 inside the customer's network):
//     tea_a2 tunnel --role agent --broker <host:port> --room <name> --token <secret> \
//                --target 127.0.0.1:8383
//   client side (on the operator's machine):
//     tea_a2 tunnel --role client --broker <host:port> --room <name> --token <secret> \
//                --listen 127.0.0.1:9931
//
// The signalling carries the room token, so it should travel over TLS:
//     --tls                          (the broker's certificate is self-signed:
//                                     the TLS is for the encryption, the room
//                                     token is what gates the room)
// The usual arrangement is nginx terminating TLS on the public port and
// proxying the plain stream to the broker on 127.0.0.1.
//
// ## Waiting and timeouts
//
//   * The agent side waits for the other side **forever** (--wait-timeout 0,
//     the default): the peer may show up at any time, and giving up would
//     leave a device with a dead tunnel and no explanation. It says so every
//     minute, and reconnects to the broker by itself if the link drops.
//   * The client side opens its local port right away, but **refuses**
//     connections while the tunnel is not up (a caller gets an immediate
//     error instead of hanging until its own timeout).
//   * The a2 on the other end has its own budget: the peer tool connects with
//     a 10s timeout and reads with 60s, so a dead tunnel shows up as an error
//     there, not as a hang.
//
// What is inside the tunnel: raw TCP bytes. The client side is a plain TCP
// proxy, so an existing `peers:` entry (url: http://127.0.0.1:9931) works
// against it without changing anything.
//
// Frame format on the data channel: [u8 type][u32 length][payload]
//   1 OPEN  payload: u32 connection id
//   2 DATA  payload: u32 connection id + bytes
//   3 CLOSE payload: u32 connection id
//
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <rtc/rtc.hpp>

#ifndef TEA_TUNNEL_VERSION
#define TEA_TUNNEL_VERSION "unknown"
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;

#include "net_nss.h"
#include "tunnel_idle.h"
#include "tunnel_net.h"
#include "tunnel_paths.h"
#include "tunnel_control_service.h"
#include "tunnel_desktop_service.h"
#include "tunnel_screen.h"
#include "tunnel_term.h"
#include "tunnel_tls.h"
#include "tunnel_turn_db.h"

using tea_tunnel::read_token_file;
using tea_tunnel::token_file_path;

namespace {

// ---- the built-in TURN credentials -----------------------------------------
// The TURN relay is the broker's bandwidth, not a secret worth hiding: the
// credentials only decide who may push traffic through it. They are built in
// so that no configuration file has to be copied to every machine (the sidecar
// next to the a2, the operator's machine, the broker) - the CLI flags still
// override them.
constexpr const char* kDefaultTurnUser = "1hblsqt.";
constexpr const char* kDefaultTurnPass = "2ghlmcl,";

/// The file that says where the broker is.
///
/// The address of the broker can change (a machine is replaced, an IP moves).
/// Everything that has to follow it - the signalling address, the STUN and
/// TURN addresses, the certificate fingerprint - is in this one file, so
/// changing it is one edit and not three command lines.
///
///   address=203.0.113.5:8382
///   pin=3f9a...            (the fingerprint the broker printed)
///
std::string broker_config_path() {
  return tea_tunnel::tunnel_dir() + "/broker.txt";
}

struct BrokerConfig {
  std::string address;
  std::string pin;
};

/// Read the broker configuration file. A missing file is not an error: the
/// defaults (and the command line) still apply.
BrokerConfig read_broker_config() {
  BrokerConfig config;
  std::string text;
  if (!tea_tunnel::read_whole_file(broker_config_path(), &text)) return config;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t eol = text.find('\n', pos);
    if (eol == std::string::npos) eol = text.size();
    std::string line = text.substr(pos, eol - pos);
    pos = eol + 1;
    size_t hash = line.find('#');
    if (hash != std::string::npos) line = line.substr(0, hash);
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
      line.pop_back();
    }
    size_t start = 0;
    while (start < line.size() && (line[start] == ' ' || line[start] == '\t')) ++start;
    line = line.substr(start);
    if (line.empty()) continue;
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = line.substr(0, eq);
    std::string value = line.substr(eq + 1);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(0, 1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r')) {
      value.pop_back();
    }
    if (key == "address") {
      config.address = value;
    } else if (key == "pin") {
      config.pin = value;
    }
  }
  return config;
}

/// The session code is the one string that has to travel from the machine
/// next to the a2 to the machine outside. The room name and the token are
/// derived from it, so nobody has to remember or copy two things:
///   room  = "s" + the first 8 characters
///   token = the whole code
std::string room_of_session(const std::string& session) {
  return "s" + session.substr(0, 8);
}

/// A fresh room token: the agent side makes one on every start, so nothing
/// has to be configured on the machine and the operator gets it in the
/// connection details.
std::string generate_token() {
  std::random_device rd;
  static const char* hex = "0123456789abcdef";
  std::string out;
  out.reserve(32);
  for (int i = 0; i < 32; ++i) out.push_back(hex[rd() & 0xF]);
  return out;
}

/// One log line, with the time: the negotiation between two machines is
/// spread over several processes, and without a timestamp the order of the
/// lines is guesswork.
void log_line(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

void log_line(const char* fmt, ...) {
  char stamp[16];
  const std::time_t now = std::time(nullptr);
  std::tm tm_buf{};
#ifdef _WIN32
  localtime_s(&tm_buf, &now);
#else
  localtime_r(&now, &tm_buf);
#endif
  std::strftime(stamp, sizeof(stamp), "%H:%M:%S", &tm_buf);
  std::fprintf(stderr, "[%s] ", stamp);
  va_list args;
  va_start(args, fmt);
  std::vfprintf(stderr, fmt, args);
  va_end(args);
  std::fflush(stderr);
}

constexpr unsigned char kOpen = 1;
constexpr unsigned char kData = 2;
constexpr unsigned char kClose = 3;

/// How much unsent data the data channel may hold before the socket pump
/// stops reading. A relayed tunnel is often far slower than the local socket
/// it carries: without this cap, a big upload (the terminal takes 100 MB)
/// would be read from the browser as fast as the disk allows and pile up in
/// this process's memory. 8 MB is enough to keep the link busy and small
/// enough for a device.
constexpr std::size_t kMaxTunnelBuffered = 8u * 1024u * 1024u;

// ---- framing ---------------------------------------------------------------
void put_u32(std::string& out, unsigned int v) {
  out.push_back(static_cast<char>((v >> 24) & 0xFF));
  out.push_back(static_cast<char>((v >> 16) & 0xFF));
  out.push_back(static_cast<char>((v >> 8) & 0xFF));
  out.push_back(static_cast<char>(v & 0xFF));
}

unsigned int get_u32(const char* p) {
  return (static_cast<unsigned int>(static_cast<unsigned char>(p[0])) << 24) |
         (static_cast<unsigned int>(static_cast<unsigned char>(p[1])) << 16) |
         (static_cast<unsigned int>(static_cast<unsigned char>(p[2])) << 8) |
         static_cast<unsigned int>(static_cast<unsigned char>(p[3]));
}

std::string frame(unsigned char type, const std::string& payload) {
  std::string out;
  out.push_back(static_cast<char>(type));
  put_u32(out, static_cast<unsigned int>(payload.size()));
  out += payload;
  return out;
}

/// "host:port" -> host, port. A bare host means port 80 (the --target case).
///
/// An IPv6 address is written in brackets ("[::1]:8382"): the colons in the
/// address would otherwise be indistinguishable from the port's. A bare IPv6
/// address without a port ("::1") is taken as the address - the colons in it
/// belong to the address.
///
/// A port that is not a number keeps the caller's default instead of throwing:
/// the sidecar is started by scripts and units, and a typo in an address should
/// not abort the process with std::invalid_argument.
void split_hostport(const std::string& s, std::string& host, uint16_t& port) {
  if (!s.empty() && s.front() == '[') {
    const size_t close = s.find(']');
    if (close != std::string::npos) {
      host = s.substr(1, close - 1);
      const std::string tail = s.substr(close + 1);
      if (!tail.empty() && tail.front() == ':') {
        const std::string number = tail.substr(1);
        char* end = nullptr;
        const long value = std::strtol(number.c_str(), &end, 10);
        if (end != number.c_str() && *end == '\0' && value >= 1 && value <= 65535) {
          port = static_cast<uint16_t>(value);
        }
      }
      return;
    }
  }
  // A bare IPv6 address: several colons, and it parses as one.
  if (s.find(':') != std::string::npos && s.find(':') != s.rfind(':')) {
    in6_addr probe{};
    if (::inet_pton(AF_INET6, s.c_str(), &probe) == 1) {
      host = s;
      return;
    }
  }
  const size_t colon = s.rfind(':');
  if (colon == std::string::npos) {
    host = s;
    port = 80;
    return;
  }
  host = s.substr(0, colon);
  const std::string tail = s.substr(colon + 1);
  if (tail.empty()) return;  // "host:" keeps the caller's port
  char* end = nullptr;
  const long value = std::strtol(tail.c_str(), &end, 10);
  if (end == tail.c_str() || *end != '\0' || value < 1 || value > 65535) return;
  port = static_cast<uint16_t>(value);
}

/// The broker that is used when nothing says otherwise.
constexpr const char* kDefaultBrokerHost = "bjzk.zonekey.com.cn";
constexpr uint16_t kDefaultBrokerPort = 58382;

/// The broker's address from a string: "host:port", or just a host.
///
/// A host without a port means the standard broker port. The other
/// spelling ("host" alone) would land on port 80, which no broker
/// listens on.
void split_broker_address(const std::string& s, std::string& host, uint16_t& port) {
  if (s.find(':') == std::string::npos) {
    host = s;
    port = kDefaultBrokerPort;
    return;
  }
  split_hostport(s, host, port);
}

/// Are these the same broker? The host is compared without regard to case
/// (a name is not case sensitive) and the port has to match.
bool same_broker(const std::string& host_a, uint16_t port_a,
                  const std::string& host_b, uint16_t port_b) {
  if (port_a != port_b) return false;
  if (host_a.size() != host_b.size()) return false;
  for (std::size_t i = 0; i < host_a.size(); ++i) {
    char a = host_a[i];
    char b = host_b[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

/// The addresses a host stands for, in the order they should be tried.
///
/// A number is that one address (v4 or v6). A name is whatever the resolver
/// says - both families, in the order the resolver prefers them, so a peer
/// whose IPv4 path is broken still gets in over IPv6.
///
/// The v4 literal is tried through inet_pton and not through the resolver on
/// purpose: a statically linked binary has no NSS (glibc keeps it in shared
/// libraries), and a number never needs one.
std::vector<sockaddr_storage> resolve_addrs(const std::string& host, uint16_t port) {
  std::vector<sockaddr_storage> out;
  const std::string port_str = std::to_string(port);
  sockaddr_in v4{};
  v4.sin_family = AF_INET;
  v4.sin_port = htons(port);
  if (::inet_pton(AF_INET, host.c_str(), &v4.sin_addr) == 1) {
    sockaddr_storage ss{};
    std::memcpy(&ss, &v4, sizeof(v4));
    out.push_back(ss);
    return out;
  }
  sockaddr_in6 v6{};
  v6.sin6_family = AF_INET6;
  v6.sin6_port = htons(port);
  if (::inet_pton(AF_INET6, host.c_str(), &v6.sin6_addr) == 1) {
    sockaddr_storage ss{};
    std::memcpy(&ss, &v6, sizeof(v6));
    out.push_back(ss);
    return out;
  }
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* resolved = nullptr;
  if (::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &resolved) != 0 || !resolved) {
    return out;
  }
  for (addrinfo* it = resolved; it != nullptr; it = it->ai_next) {
    sockaddr_storage ss{};
    std::memcpy(&ss, it->ai_addr, it->ai_addrlen);
    out.push_back(ss);
  }
  ::freeaddrinfo(resolved);
  return out;
}

// ---- the signalling link to the broker -------------------------------------
// A socket that may be wrapped in TLS. The token travels over this link, so
// the TLS option is not decoration.
//
// The TLS client is mbedTLS (the same stack the rest of the project uses), so
// the sidecar needs nothing from the system: one file, no OpenSSL, no runtime
// dependency - it can be dropped onto a device that has nothing but libc.
class Link {
 public:
  ~Link() {
    if (tls_) {
      mbedtls_ssl_free(&ssl_);
      mbedtls_ssl_config_free(&conf_);
      mbedtls_x509_crt_free(&ca_);
      mbedtls_ctr_drbg_free(&drbg_);
      mbedtls_entropy_free(&entropy_);
    }
    if (fd_ != kTeaInvalidSocket) {
      tea_net_close(fd_);
    }
  }

  /// Plain TCP: the socket is already connected.
  void set_plain(tea_socket_t fd) { fd_ = fd; }

  /// TLS: mbedTLS does the connecting (it owns the socket afterwards).
  ///
  /// The broker's certificate is **self-signed**: the broker makes it itself
  /// and nobody signs it. So there is no chain to walk and no name to check
  /// (the address may have changed) - the TLS here is for the encryption,
  /// and **the room token is what actually gates the room**.
  ///
  /// A fingerprint is therefore **watched, never a gate**: when the broker's
  /// certificate is not the one that was pinned, the operator is told, but
  /// the tunnel is not broken over it. A fingerprint is one edit away from
  /// being stale (the broker was rebuilt, the certificate was replaced), and
  /// a broken tunnel is worse than a certificate nobody checked.
  ///
  /// The CA bundle is not used for the broker either - a public root store
  /// cannot contain a certificate that the broker signed itself. It is only
  /// kept so that an old command line does not fail.
  bool connect_tls(tea_socket_t fd, const std::string& host, const std::string& pin,
                    std::string* err) {
    mbedtls_ssl_init(&ssl_);
    mbedtls_ssl_config_init(&conf_);
    mbedtls_x509_crt_init(&ca_);
    mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                MBEDTLS_SSL_PRESET_DEFAULT);
    // mbedTLS 3.x has no implicit RNG: the entropy source and the DRBG have
    // to be handed to the configuration explicitly.
    mbedtls_entropy_init(&entropy_);
    mbedtls_ctr_drbg_init(&drbg_);
    mbedtls_ctr_drbg_seed(&drbg_, mbedtls_entropy_func, &entropy_, nullptr, 0);
    mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &drbg_);
    // mbedTLS 3.x: the verification callback comes second, and "required" is
    // a separate call (mbedtls_ssl_conf_authmode).
    mbedtls_ssl_conf_verify(&conf_, nullptr, nullptr);
    // The broker's certificate is self-signed: there is nothing to verify it
    // against, so the chain is not required.
    const bool pinned = !tea_tunnel::normalize_fingerprint(pin).empty();
    mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_NONE);

    // The socket is ours, not mbedTLS': a Windows socket handle does not fit
    // in the int that mbedTLS' own socket helpers use, so the connection is
    // made here and mbedTLS is handed the socket that is already open.
    fd_ = fd;
    // set_hostname is both the SNI and the name the certificate is checked
    // against. mbedTLS compares an IP literal against the certificate's
    // iPAddress SANs, so the same call works for "broker.example" and
    // "203.0.113.7".
    // mbedTLS 3.x needs the configuration applied before the handshake.
    const int setup = mbedtls_ssl_setup(&ssl_, &conf_);
    if (setup != 0) {
      char buf[160];
      mbedtls_strerror(setup, buf, sizeof(buf));
      *err = "cannot set up the TLS session: " + std::string(buf);
      return false;
    }
    mbedtls_ssl_set_hostname(&ssl_, host.c_str());
    mbedtls_ssl_set_bio(&ssl_, &fd_, &Link::bio_send, &Link::bio_recv, nullptr);

    const int hs = mbedtls_ssl_handshake(&ssl_);
    if (hs != 0) {
      char buf[160];
      mbedtls_strerror(hs, buf, sizeof(buf));
      *err = "the TLS handshake failed: " + std::string(buf);
      return false;
    }
    tls_ = true;

    if (pinned) {
      // The fingerprint of the certificate the broker just presented. It is
      // only watched: a different certificate is worth knowing about, but it
      // does not break the tunnel (the room token is the gate).
      const mbedtls_x509_crt* peer = mbedtls_ssl_get_peer_cert(&ssl_);
      if (peer == nullptr) {
        log_line("sidecar: the broker did not present a certificate\n");
      } else if (!tea_tunnel::fingerprint_matches(peer->raw.p, peer->raw.len, pin)) {
        log_line("sidecar: the broker's certificate is not the one that was pinned (%s)\n"
                 "sidecar:   continuing anyway - the room token is what gates the room\n",
                 tea_tunnel::normalize_fingerprint(pin).c_str());
      }
    }
    return true;
  }

  ssize_t read(char* buf, size_t len) {
    if (tls_) return mbedtls_ssl_read(&ssl_, reinterpret_cast<unsigned char*>(buf), len);
    return tea_net_recv(fd_, buf, len);
  }

  ssize_t write(const char* buf, size_t len) {
    if (tls_) {
      const int rc = mbedtls_ssl_write(&ssl_, reinterpret_cast<const unsigned char*>(buf), len);
      return rc < 0 ? -1 : rc;
    }
    // A line that goes out in pieces is a line the other end cannot parse.
    if (!tea_net_send_all(fd_, buf, len)) return -1;
    return static_cast<ssize_t>(len);
  }

 private:
  // The socket calls mbedTLS makes, done with our own socket type so that a
  // Windows socket handle is not squeezed into an int.
  static int bio_send(void* ctx, const unsigned char* buf, size_t len) {
    tea_socket_t fd = *static_cast<tea_socket_t*>(ctx);
    // mbedTLS wants the whole buffer or nothing: a short write would be
    // read as a broken record, not as "come back later".
    if (!tea_net_send_all(fd, buf, len)) {
      if (tea_net_would_block(tea_net_errno())) return MBEDTLS_ERR_SSL_WANT_WRITE;
      return MBEDTLS_ERR_NET_SEND_FAILED;
    }
    return static_cast<int>(len);
  }

  static int bio_recv(void* ctx, unsigned char* buf, size_t len) {
    tea_socket_t fd = *static_cast<tea_socket_t*>(ctx);
    const int n = tea_net_recv(fd, buf, len);
    if (n >= 0) return n;
    if (tea_net_would_block(tea_net_errno())) return MBEDTLS_ERR_SSL_WANT_READ;
    return MBEDTLS_ERR_NET_RECV_FAILED;
  }

 public:

 private:
  tea_socket_t fd_ = kTeaInvalidSocket;
  bool tls_ = false;
  mbedtls_ssl_context ssl_{};
  mbedtls_ssl_config conf_{};
  mbedtls_x509_crt ca_{};
  mbedtls_entropy_context entropy_{};
  mbedtls_ctr_drbg_context drbg_{};
};

class Signal {
 public:
  bool connect_to(const std::string& host, uint16_t port, const std::string& room,
                   const std::string& token, const std::string& role, bool use_tls,
                   const std::string& pin, bool registering) {
    tea_net_init();
    // The addresses to try: a name may stand for both families, and the one
    // whose path works is the one that answers.
    std::vector<sockaddr_storage> addrs = resolve_addrs(host, port);
    if (addrs.empty()) {
      log_line("sidecar: cannot resolve the broker address %s\n", host.c_str());
      return false;
    }
    // The connection is made here, TLS or not: the socket type is ours
    // (a Windows socket handle does not fit in mbedTLS' int).
    tea_socket_t fd = kTeaInvalidSocket;
    for (std::size_t i = 0; i < addrs.size(); ++i) {
      tea_socket_t s = ::socket(addrs[i].ss_family, SOCK_STREAM, 0);
      if (s == kTeaInvalidSocket) continue;
      if (::connect(s, reinterpret_cast<sockaddr*>(&addrs[i]),
                    static_cast<socklen_t>(addrs[i].ss_family == AF_INET6
                                               ? sizeof(sockaddr_in6)
                                               : sizeof(sockaddr_in))) == 0) {
        fd = s;
        break;
      }
      tea_net_close(s);
    }
    if (fd == kTeaInvalidSocket) {
      log_line("sidecar: cannot reach the broker %s:%u\n", host.c_str(), port);
      return false;
    }
    if (use_tls) {
      std::string err;
      if (!link_.connect_tls(fd, host, pin, &err)) {
        log_line("sidecar: %s\n", err.c_str());
        tea_net_close(fd);
        return false;
      }
    } else {
      link_.set_plain(fd);
    }
    json join;
    join["room"] = room;
    join["token"] = token;
    join["role"] = role;
    // The agent side registers the room's token (it just made a fresh one);
    // the client side has to present the very same token.
    join["register"] = registering;
    send_line(join);
    alive_ = true;
    std::thread([this] { reader(); }).detach();
    return true;
  }

  void send_line(const json& j) {
    std::string line = j.dump() + "\n";
    std::lock_guard<std::mutex> lock(out_);
    link_.write(line.data(), line.size());
  }

  void on_message(std::function<void(const json&)> cb) { on_message_ = std::move(cb); }
  void on_closed(std::function<void()> cb) { on_closed_ = std::move(cb); }
  bool alive() const { return alive_; }

 private:
  void reader() {
    std::string buf;
    char chunk[4096];
    while (true) {
      ssize_t n = link_.read(chunk, sizeof(chunk));
      if (n <= 0) break;
      buf.append(chunk, static_cast<size_t>(n));
      size_t pos;
      while ((pos = buf.find('\n')) != std::string::npos) {
        std::string line = buf.substr(0, pos);
        buf.erase(0, pos + 1);
        if (line.empty()) continue;
        try {
          if (on_message_) on_message_(json::parse(line));
        } catch (const std::exception&) {
        }
      }
    }
    alive_ = false;
    log_line("sidecar: the signalling link closed\n");
    if (on_closed_) on_closed_();
  }

  Link link_;
  std::atomic<bool> alive_{false};
  std::mutex out_;
  std::function<void(const json&)> on_message_;
  std::function<void()> on_closed_;
};

/// Connect to host:port. The host may be a name ("localhost") or an address.
///
/// The name matters: `inet_pton` only understands numbers, and a sidecar
/// pointed at "--target localhost:8383" would silently fail to reach its own
/// a2 (the tunnel would come up and then carry nothing).
///
/// `getaddrinfo` is the way - but a statically linked Linux binary has no NSS
/// (glibc keeps it in shared libraries), so "localhost" is answered from a
/// built-in table before we try the resolver.
int dial_tcp(const std::string& host, uint16_t port) {
  tea_net_init();
  const std::string port_str = std::to_string(port);

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  bool have_addr = (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) == 1);

  if (!have_addr) {
    std::string lowered = host;
    for (char& c : lowered) c = static_cast<char>(::tolower(c));
    if (lowered == "localhost" || lowered == "localhost.localdomain" ||
        lowered == "ip6-localhost" || lowered == "ip6-loopback") {
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      have_addr = true;
    }
  }

  if (have_addr) {
    tea_socket_t fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == kTeaInvalidSocket) return -1;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      tea_net_close(fd);
      return -1;
    }
    tea_net_set_nodelay(fd);
    return fd;
  }

  // A name (or an IPv6 literal): both families are on the table, and the
  // one whose path works is the one that answers.
  std::vector<sockaddr_storage> addrs = resolve_addrs(host, port);
  for (std::size_t i = 0; i < addrs.size(); ++i) {
    tea_socket_t fd = ::socket(addrs[i].ss_family, SOCK_STREAM, 0);
    if (fd == kTeaInvalidSocket) continue;
    const socklen_t len = static_cast<socklen_t>(addrs[i].ss_family == AF_INET6
                                                    ? sizeof(sockaddr_in6)
                                                    : sizeof(sockaddr_in));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addrs[i]), len) != 0) {
      tea_net_close(fd);
      continue;
    }
    tea_net_set_nodelay(fd);
    return fd;
  }
  return -1;
}

/// What answers on this port?
///
/// 1 = an SSH server: the identification line starts with "SSH-" (in the SSH
///     protocol the server speaks first).
/// 0 = something else answered; `said` keeps the first line it sent (an a2
///     answers an SSH banner with "HTTP/1.1 400 Bad Request").
/// -1 = nothing: nothing listening, or silence for `timeout_ms`.
///
/// It is a startup check, not a protocol client: the socket is closed right
/// after the banner. Without it a sidecar pointed at the wrong port comes up,
/// looks healthy and carries nothing - and the person who finds out is the one
/// trying to ssh into it.
int probe_ssh(const std::string& host, uint16_t port, int timeout_ms,
              std::string* said, std::string* why) {
  const int fd = dial_tcp(host, port);
  if (fd < 0) {
    if (why) *why = "nothing is listening on " + host + ":" + std::to_string(port);
    return -1;
  }
  tea_net_set_recv_timeout(static_cast<tea_socket_t>(fd), timeout_ms);
  std::string got;
  char buf[256];
  while (got.size() < 400 && got.find('\n') == std::string::npos) {
    const int n = tea_net_recv(static_cast<tea_socket_t>(fd), buf, sizeof(buf));
    if (n <= 0) break;
    got.append(buf, static_cast<std::size_t>(n));
  }
  if (got.empty()) {
    // Nothing said: sshd speaks first, so this is not sshd. Some servers only
    // answer once they are spoken to (an a2's HTTP server answers a banner
    // with "HTTP/1.1 400 Bad Request"), and that answer is worth more than
    // "silence": it names the service that is actually there.
    const char hello[] = "SSH-2.0-tea_a2_probe\r\n";
    tea_net_send(static_cast<tea_socket_t>(fd), hello, sizeof(hello) - 1);
    tea_net_set_recv_timeout(static_cast<tea_socket_t>(fd), timeout_ms);
    while (got.size() < 400 && got.find('\n') == std::string::npos) {
      const int n = tea_net_recv(static_cast<tea_socket_t>(fd), buf, sizeof(buf));
      if (n <= 0) break;
      got.append(buf, static_cast<std::size_t>(n));
    }
  }
  tea_net_close(static_cast<tea_socket_t>(fd));

  // RFC 4253 4.2 lets a server send a few lines of text before its
  // identification, so every line is looked at, not just the first one.
  std::size_t start = 0;
  while (start < got.size()) {
    const std::size_t nl = got.find('\n', start);
    std::string line =
        got.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.compare(0, 4, "SSH-") == 0) {
      if (said) *said = line;
      return 1;
    }
    if (line.empty()) break;
    if (said && said->empty()) *said = line;
    if (nl == std::string::npos) break;
    start = nl + 1;
  }
  if (!said || said->empty()) {
    // It accepted and said nothing: sshd speaks first, so silence is a "no".
    if (why) *why = host + ":" + std::to_string(port) + " accepted but said nothing";
    return -1;
  }
  return 0;
}

}  // namespace


// "100k", "500K", "2M", "1000000": how many bits per second.
namespace {

int parse_bitrate(const std::string& text) {
  if (text.empty()) return 0;
  std::size_t at = 0;
  while (at < text.size() && (std::isdigit(static_cast<unsigned char>(text[at])) ||
                              text[at] == '.')) {
    at++;
  }
  const double value = std::atof(text.substr(0, at).c_str());
  if (value <= 0.0) return 0;
  double scale = 1000.0;   // the default is kilobits
  if (at < text.size()) {
    const char suffix = static_cast<char>(std::tolower(static_cast<unsigned char>(text[at])));
    if (suffix == 'k') {
      scale = 1000.0;
    } else if (suffix == 'm') {
      scale = 1000000.0;
    } else if (suffix == 'b') {
      scale = 1.0;         // already bits
    }
  }
  return static_cast<int>(value * scale);
}

}  // namespace

namespace tea {

int tunnel_main(int argc, char** argv) {
  // A statically linked sidecar must pin the NSS "hosts" database before the
  // first getaddrinfo(): resolving a name would otherwise abort (glibc
  // dlopen()s the NSS modules named by /etc/nsswitch.conf). The broker
  // address may be a name ("--broker_addr tunnel.example.com:8382").
  if (!tea::configure_nss_for_static_build()) {
    log_line("sidecar: cannot pin the NSS hosts database to 'files dns'\n");
  }
  std::string role = "client";
  // The broker's address. It can come from four places, in this order:
  // the command line, the environment, the configuration file, and the
  // built-in default. The file is the one to edit when the broker moves
  // to another address; the environment is the same knob as --broker for
  // the places where a command line is awkward (a unit file, a script
  // that starts the sidecar for somebody else).
  const BrokerConfig config = read_broker_config();
  std::string broker_host = kDefaultBrokerHost;
  uint16_t broker_port = kDefaultBrokerPort;
  // The address the configuration file names: the pin in that file is
  // about this broker, so the two have to be compared later.
  std::string config_host = broker_host;
  uint16_t config_port = broker_port;
  if (!config.address.empty()) {
    split_broker_address(config.address, config_host, config_port);
    broker_host = config_host;
    broker_port = config_port;
  }
  const char* env_broker = std::getenv("TEA_TUNNEL_BROKER");
  if (env_broker != nullptr && *env_broker != '\0') {
    split_broker_address(env_broker, broker_host, broker_port);
  }
  std::string room;
  std::string token;
  std::string session;
  std::string listen_addr = "127.0.0.1:9931";
  std::string listen_host_override;
  uint16_t listen_port_override = 0;
  // What the tunnel carries. Four of the spellings are not addresses:
  //   auto      - the SSH server if one answers, the a2 otherwise (the default)
  //   ssh       - an SSH server on this machine, on --ssh-port (22)
  //   ssh:<n>   - the same on another port
  //   terminal  - a real shell on this machine (a PTY behind a small HTTP API)
  // Anything else is a "host:port" and is dialled as it is.
  std::string target = "auto";
  bool target_is_terminal = false;
  bool target_is_ssh = false;   // --target ssh[:port]
  bool target_is_a2 = false;    // --target a2 (the a2 on this machine)
  bool target_is_auto = true;   // --target auto (the default)
  // The port "ssh" and "auto" mean. --ssh-port moves the default, "ssh:<n>"
  // names it for one run.
  uint16_t ssh_port = 22;
  // Where "auto" goes when nothing answers on the SSH port: the a2 on this
  // machine. The MQTT path passes the a2's own address, so a summoned sidecar
  // never has to guess the port.
  std::string a2_target = "127.0.0.1:8383";
  // The STUN and the TURN server of the broker. They follow the broker's
  // address unless they are named explicitly: the customer's network is
  // usually a symmetric NAT, so the relay is the normal path - ICE picks
  // between direct and relayed on its own.
  std::string stun_host;
  uint16_t stun_port = 3478;
  std::string turn_host;
  uint16_t turn_port = 3478;
  std::string turn_user = kDefaultTurnUser;
  std::string turn_pass = kDefaultTurnPass;
  // The account book: the same file the broker reads. It holds the TURN
  // accounts a person can add by hand. When it has accounts and the command
  // line did not name one, the first account is used.
  std::string turn_db = tea_tunnel::turn_db_path();
  bool turn_user_given = false;
  bool turn_pass_given = false;
  // The fingerprint of the broker's certificate. When it is set, the
  // certificate is checked against it - the address of the broker may
  // change, the certificate stays the same.
  //
  // Where it comes from matters: the pin in the configuration file is
  // about the broker named in that same file. Point the sidecar at
  // another broker and that pin no longer describes it - checking the
  // certificate against it would cry wolf on every connection. So the
  // file's pin is only used while the file's address is the one in use.
  std::string tls_pin;
  bool pin_explicit = false;    // given by --tls-pin or the environment
  if (const char* env_pin = std::getenv("TEA_TUNNEL_BROKER_PIN");
      env_pin != nullptr && *env_pin != '\0') {
    tls_pin = env_pin;
    pin_explicit = true;
  }
  // The public broker port speaks TLS (the room token travels over it), so
  // TLS is on by default; --no-tls is for a plain internal broker.
  bool use_tls = true;
  bool verbose = false;
  // Only use the relay, never a direct connection. It is how the TURN
  // credentials get tested: a direct connection would not ask the broker
  // for anything.
  bool relay_only = false;
  // How long to wait for the peer before giving up. The sidecar is meant to be
  // started on demand (the field staff starts it when access is needed), so
  // the default is five minutes, not "forever".
  int wait_timeout = 300;  // seconds; 0 = wait forever
  // How long the tunnel may carry no data before the sidecar gives it up.
  // A tunnel nobody uses still holds a process, a broker room, a TURN
  // allocation and a relay port. 0 = never.
  int idle_timeout = 1800;  // seconds
  bool idle_timeout_given = false;

  // The role decides who does what: the agent side sits next to the a2 and
  // registers the room, the client side is the one that connects from the
  // outside.
  bool is_agent = (role == "agent");
  // The desktop role is the agent side with a screen instead of a service;
  // the control role is the client side with a viewer in front of it.
  bool is_desktop = (role == "desktop");
  bool is_control = (role == "control");
  // The picture: how wide it may be, how many a second, how good the JPEG
  // is. The default is the screen as it is (the whole desktop, at its real
  // pixels); --width caps it when the bandwidth matters.
  int desktop_max_width = 0;
  int desktop_max_height = 0;
  int desktop_bitrate = 200000;    // bits per second for the H.264 picture
  int desktop_keyint = 30;         // a key frame every this many seconds
  double desktop_fps = 2.0;
  int desktop_quality = 50;
  // The port the browser opens (the control side only).
  int viewer_port = 9932;

  auto usage = [&](const char* why) {
    if (why) std::fprintf(stderr, "sidecar: %s\n", why);
    std::fprintf(stderr,
          "tea_a2 tunnel --role agent|client|desktop|control [--session <code>]\n"
          "          [--version]\n"
          "          [--broker <host:port>] [--broker_addr <host:port>]\n"
          "          [--room <name>] [--token <secret>]\n"
          "          [--listen <host:port>] [--host <addr>] [--port <n>] [--target <host:port>]\n"
          "          [--stun <host:port>] [--turn <host:port> --turn-user u --turn-pass p]\n"
          "          [--turn-db <file>] [--ice-relay-only]\n"
          "          [--tls|--no-tls] [--tls-pin <sha256>]\n"
          "\n"
          "  --session <code>  the one string that travels between the two sides\n"
          "                   (the room name and the token are derived from it)\n"
          "  --port <n>        the local port to listen on (the default is 9931)\n"
          "  --target terminal serve a real shell on this machine and let the tunnel\n"
          "                   carry it (the agent side only). The browser on the\n"
          "                   other side opens http://127.0.0.1:<port>/\n"
          "  --target ssh      carry this machine's SSH server (127.0.0.1:<ssh-port>)\n"
          "                   instead (the agent side only). The other side then runs\n"
          "                   ssh -p <its port> <account>@127.0.0.1\n"
          "  --target ssh:<n>  the same, on port <n> for this run\n"
          "  --target auto     the default: the SSH server if one answers, the a2\n"
          "                   otherwise (see --a2)\n"
          "  --target a2       the a2 on this machine (where --a2 says) and\n"
          "                   nothing else - no ssh, no fallback\n"
          "  --ssh-port <n>    the port ssh and auto probe and carry (default 22)\n"
          "  --a2 <host:port>  where --target auto falls back to when no SSH server\n"
          "                   answers (default 127.0.0.1:8383)\n"
          "  --turn-db <file>  the account book with the TURN accounts (the same\n"
          "                   file the broker reads). When it has accounts and\n"
          "                   --turn-user/--turn-pass were not given, the first\n"
          "                   account is used.\n"
          "  --tls-pin <hex>   the fingerprint of the broker's certificate. It is\n"
          "                   only watched: if the broker presents another one,\n"
          "                   the sidecar says so and carries on (the room token\n"
          "                   is what gates the room).\n"
          "\n"
          "  The broker's address comes from four places, in this order: the\n"
          "  command line (--broker), the environment (TEA_TUNNEL_BROKER), the\n"
          "  file <home>/.tea_agent/tunnel/broker.txt (address= and pin=), and\n"
          "  the built-in default. The pin in that file belongs to the broker\n"
          "  named in that file: point the sidecar somewhere else and the pin is\n"
          "  not used (use --tls-pin or TEA_TUNNEL_BROKER_PIN for that one).\n"
          "  --wait-timeout    how long the agent side waits for the peer before giving\n"
          "                   up (default 300 seconds; 0 = wait forever)\n"
          "  --idle-timeout    how long the tunnel may carry no data before this side\n"
          "                   gives it up (default 1800 seconds; 0 = never)\n"
          "  --viewer-port <n> the port the browser opens on the control side\n"
          "                     (default 9932)\n"
          "  --width <n>       the widest picture the desktop role hands out\n"
          "                     (default 0 = the screen as it is, at its real\n"
          "                     pixels; a smaller number scales it down)\n"
          "  --resize <WxH>    the biggest picture the desktop role hands out\n"
          "                     (for example 1280x720; the shape is kept, so\n"
          "                     nothing is stretched)\n"
          "  --bitrate <rate>  how many bits per second the H.264 picture may\n"
          "                     use (100k, 500k, 2M; default 200k).  At 100k a\n"
          "                     2560x1440 picture is about 6 KB and the text\n"
          "                     on it is soft - the mouse and the keyboard are\n"
          "                     not affected.  --resize 1280x720 makes it much\n"
          "                     clearer for the same bitrate\n"
          "  --keyint <seconds> how often a key frame comes (default 30).  The\n"
          "                     pictures in between are much smaller (a quiet\n"
          "                     screen: a few KB), but they need the ones\n"
          "                     before them - the pictures travel as a\n"
          "                     stream and none of them may be lost\n"
          "  --fps <n>         how many pictures a second (default 2)\n"
          "  --quality <n>     the JPEG quality, 1..100 (default 50)\n"
          "\n"
          "  The broker's address (and its fingerprint, if you want to watch it)\n"
          "  can also be put in %s:\n"
          "      address=<host:port>\n"
          "      pin=<sha256>\n",
          broker_config_path().c_str());
    std::exit(2);
  };

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    // A missing value is an error, not an empty string: silently continuing
    // with an empty value is how you end up listening on the wrong port.
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) usage((a + " needs a value").c_str());
      return argv[++i];
    };
    if (a == "--role") {
      role = next();
      is_agent = (role == "agent" || role == "desktop");
      is_desktop = (role == "desktop");
      is_control = (role == "control");
    } else if (a == "--viewer-port") {
      viewer_port = std::atoi(next().c_str());
    } else if (a == "--fps") {
      desktop_fps = std::atof(next().c_str());
      if (desktop_fps <= 0.0) desktop_fps = 2.0;
    } else if (a == "--quality") {
      desktop_quality = std::atoi(next().c_str());
    } else if (a == "--width") {
      desktop_max_width = std::atoi(next().c_str());
    } else if (a == "--bitrate") {
      desktop_bitrate = parse_bitrate(next().c_str());
    } else if (a == "--keyint") {
      desktop_keyint = std::atoi(next().c_str());
    } else if (a == "--resize") {
      const std::string size = next().c_str();
      const std::size_t cross = size.find('x');
      if (cross == std::string::npos) {
        std::fprintf(stderr, "sidecar: --resize wants something like 1280x720\n");
        return 1;
      }
      desktop_max_width = std::atoi(size.substr(0, cross).c_str());
      desktop_max_height = std::atoi(size.substr(cross + 1).c_str());
      if (desktop_max_width <= 0 || desktop_max_height <= 0) {
        std::fprintf(stderr, "sidecar: --resize wants something like 1280x720\n");
        return 1;
      }
      // --resize also sets the width: the picture is scaled to fit inside.
      if (desktop_max_width <= desktop_max_height) {
        // keep the width, but the height is the limit now
      }
    } else if (a == "--broker" || a == "--broker_addr") {
      // --broker_addr is the name a2_broker advertises (a2_broker
      // --broker_addr); --broker is the older spelling of the same thing.
      // The value may be a name: split_hostport keeps the host as it is and
      // the connect path resolves it.
      std::string hp = next();
      split_broker_address(hp, broker_host, broker_port);
    } else if (a == "--room") room = next();
    else if (a == "--token") token = next();
    else if (a == "--session") session = next();
    else if (a == "--listen") listen_addr = next();
    else if (a == "--host") {
      // The address the local proxy listens on (client side). Same spelling
      // as the agent's own --host.
      listen_host_override = next();
    }
    else if (a == "--port") {
      // The local port to listen on - the same spelling the a2 itself uses.
      listen_port_override = static_cast<uint16_t>(std::stoi(next()));
    } else if (a == "--target") {
      const std::string raw = next();
      // One --target wins over another: the flags belong to the last one.
      target_is_terminal = false;
      target_is_ssh = false;
      target_is_a2 = false;
      target_is_auto = false;
      target = "auto";
      if (raw == "terminal") {
        target_is_terminal = true;
      } else if (raw == "ssh") {
        target_is_ssh = true;
      } else if (raw.compare(0, 4, "ssh:") == 0) {
        target_is_ssh = true;
        const int port = std::atoi(raw.c_str() + 4);
        if (port < 1 || port > 65535) usage(("bad port in '" + raw + "'").c_str());
        ssh_port = static_cast<uint16_t>(port);
      } else if (raw == "auto") {
        target_is_auto = true;
      } else if (raw == "a2") {
        // The a2 on this machine. Where it is comes from --a2, and that
        // option is read after this one, so the address is filled in below.
        target_is_a2 = true;
      } else {
        target = raw;   // an address, dialled as it is
      }
    } else if (a == "--ssh-port") {
      const int port = std::atoi(next().c_str());
      if (port < 1 || port > 65535) usage("--ssh-port wants 1..65535");
      ssh_port = static_cast<uint16_t>(port);
    } else if (a == "--a2") {
      a2_target = next();
    }
    else if (a == "--stun") {
      std::string hp = next();
      split_hostport(hp, stun_host, stun_port);
    } else if (a == "--turn") {
      std::string hp = next();
      split_hostport(hp, turn_host, turn_port);
    } else if (a == "--turn-user") { turn_user = next(); turn_user_given = true; }
    else if (a == "--turn-pass") { turn_pass = next(); turn_pass_given = true; }
    else if (a == "--turn-db") turn_db = next();
    else if (a == "--tls-pin") {
      tls_pin = next();
      pin_explicit = true;
    }
    else if (a == "--ice-relay-only") relay_only = true;
    else if (a == "--wait-timeout") wait_timeout = std::atoi(next().c_str());
    else if (a == "--idle-timeout") {
      idle_timeout = std::atoi(next().c_str());
      idle_timeout_given = true;
    }
    else if (a == "--tls") use_tls = true;
    else if (a == "--no-tls") use_tls = false;
    else if (a == "--verbose") verbose = true;
    else if (a == "--version") {
      // The same version the agent reports (src/version.cpp is the one
      // truth; the build puts it in).
      std::printf("tea_a2 tunnel %s\n", TEA_TUNNEL_VERSION);
      std::fflush(stdout);
      return 0;
    }
    else if (a == "--help" || a == "-h") usage(nullptr);
    else usage(("unknown option '" + a + "'").c_str());
  }
  // The pin in the configuration file belongs to the broker named in that
  // same file. When the address was changed (the command line or the
  // environment), that pin no longer describes the broker that is really
  // there - checking the certificate against it would complain about every
  // connection, and the complaint would be about the wrong broker. So the
  // file's pin is only used while the file's address is the one in use.
  if (!pin_explicit && !config.pin.empty() &&
      same_broker(broker_host, broker_port, config_host, config_port)) {
    tls_pin = config.pin;
  }

  // An unknown role used to be read as "not the agent, so the client side",
  // which turned a typo into a tunnel that listens in the wrong place. "ssh"
  // is the one people try: it is a target, not a side.
  if (role != "agent" && role != "client" && role != "desktop" && role != "control") {
    if (role == "ssh") {
      usage("there is no --role ssh: the side is the agent - say "
            "--role agent --target ssh");
    }
    usage(("unknown role '" + role + "'").c_str());
  }

  // --session is the one string that travels between the two sides: the room
  // name and the token are derived from it.
  if (!session.empty()) {
    if (room.empty()) room = room_of_session(session);
    if (token.empty()) token = session;
  }
  if (room.empty() && is_agent) {
    // The agent side invents the session on every start: nobody has to
    // configure anything, the operator just runs the command it prints.
    session = generate_token();
    room = room_of_session(session);
    token = session;
    log_line("sidecar: made a new session for this run\n");
  }
  if (room.empty()) room = "default";
  if (token.empty()) {
    std::string from_file;
    if (read_token_file(&from_file)) {
      token = from_file;
    } else {
      log_line("sidecar: no room token. Use the command the other side printed "
               "(--session <code>), or put it in %s\n",
               token_file_path().c_str());
      return 2;
    }
  }
  // The broker's certificate is self-signed, so it is not checked against a
  // root store and the CA bundle is not needed. The option is still
  // accepted (an old command line should not fail), it just does not
  // change anything.
  const bool pinned = !tea_tunnel::normalize_fingerprint(tls_pin).empty();
  if (verbose) rtc::InitLogger(rtc::LogLevel::Debug);
  else rtc::InitLogger(rtc::LogLevel::Warning);

  // The STUN and the TURN servers are the broker's, so they follow its
  // address: when the broker moves, one address changes and everything
  // else comes with it.
  if (stun_host.empty()) stun_host = broker_host;
  if (turn_host.empty()) turn_host = broker_host;

  // The TURN account: the command line first, then the account book (the
  // same file the broker reads), and the built-in pair as the last resort.
  // The file is only read, never written: the book belongs to the broker.
  if (!turn_user_given || !turn_pass_given) {
    std::vector<tea_tunnel::TurnAccount> accounts;
    std::string db_error;
    if (tea_tunnel::read_turn_accounts(turn_db, &accounts, &db_error) && !accounts.empty()) {
      if (!turn_user_given) turn_user = accounts.front().user;
      if (!turn_pass_given) turn_pass = accounts.front().pass;
      log_line("sidecar: using the TURN account \"%s\" from %s\n", turn_user.c_str(),
               turn_db.c_str());
    } else if (!db_error.empty()) {
      log_line("sidecar: %s\n", db_error.c_str());
    }
  }

  // ---- what the tunnel carries --------------------------------------------
  // "auto" and "ssh" are settled here, once, before anything is started: the
  // answer decides the banner, the idle timeout and what the other side is
  // told, and a wrong answer has to be a sentence now - not a tunnel that
  // comes up and then carries nothing.
  //
  // The desktop role keeps the a2 on its "a2" channel (the picture has a
  // channel of its own), so it does not take part in "auto".
  if (is_desktop && target_is_auto) {
    target_is_auto = false;
    target = a2_target;
  }
  if (target_is_a2) {
    // "--target a2" means the a2 on this machine and nothing else: no ssh,
    // no fallback. The address is the one --a2 names (the MQTT path passes
    // the agent's own listening address, so it is never guessed).
    target_is_auto = false;
    target = a2_target;
  }
  if (is_agent && (target_is_ssh || target_is_auto)) {
    std::string said;
    std::string why;
    const int seen = probe_ssh("127.0.0.1", ssh_port, 1200, &said, &why);
    if (seen == 1) {
      target_is_ssh = true;
      target_is_auto = false;
      target = "127.0.0.1:" + std::to_string(ssh_port);
      log_line("sidecar: an SSH server answered on 127.0.0.1:%u (%s)\n",
               static_cast<unsigned>(ssh_port), said.c_str());
    } else if (target_is_auto) {
      // The default never gives up: a machine without sshd is a normal
      // machine (an embedded box, a Windows station without the optional
      // server), and the a2 on it is still worth reaching.
      target_is_auto = false;
      target = a2_target;
      log_line("sidecar: no SSH server on 127.0.0.1:%u (%s), carrying %s instead\n",
               static_cast<unsigned>(ssh_port), seen < 0 ? why.c_str() : said.c_str(),
               target.c_str());
    } else {
      // "--target ssh" means ssh and nothing else: falling back would be the
      // very surprise this spelling exists to avoid.
      log_line("sidecar: --target ssh: %s\n",
               seen < 0 ? why.c_str()
                        : ("127.0.0.1:" + std::to_string(ssh_port) + " answered with '" +
                           said + "', which is not SSH")
                              .c_str());
      std::fflush(stderr);
      return 1;
    }
  }
  // One machine-readable line, for the a2 that summoned this sidecar: the
  // operator has to be told what the tunnel actually carries (an ssh server,
  // the a2, a shell, ...), and only this side knows.
  if (is_agent) {
    log_line("sidecar: target=%s\n",
             target_is_ssh ? "ssh"
                           : (target_is_terminal ? "terminal"
                                                 : (is_desktop ? "desktop" : target.c_str())));
  }
  // An ssh session can sit idle for hours (a shell left open, a slow scp), and
  // the idle watchdog would cut it. For this target it is off unless the
  // command line asked for something else.
  if (target_is_ssh && !idle_timeout_given) {
    idle_timeout = 0;
    log_line("sidecar: an ssh session may sit idle, so --idle-timeout is 0 here "
             "(say --idle-timeout <seconds> to change it)\n");
  }

  // ---- a terminal instead of an address -----------------------------------
  // "--target terminal" means: this machine hands out a real shell and the
  // tunnel carries it. The service listens on the loopback only - the
  // browser reaches it through the tunnel, like everything else. The wire
  // protocol does not change: the tunnel still forwards plain bytes.
  tea_tunnel::TerminalService terminal;
  if (target_is_terminal) {
    if (!is_agent) {
      log_line("sidecar: --target terminal only works on the agent side (the one next "
               "to the machine you want a shell on)\n");
      return 1;
    }
    std::string term_err;
    if (!terminal.start(&term_err)) {
      log_line("sidecar: cannot start the terminal: %s\n", term_err.c_str());
      return 1;
    }
    target = "127.0.0.1:" + std::to_string(terminal.port());
    log_line("sidecar: the terminal is listening on 127.0.0.1:%u\n", terminal.port());
  }

  // ---- a desktop instead of an address -------------------------------------
  // "--role desktop" means: this machine shows its screen and takes the
  // mouse and the keyboard. The service listens on the loopback only - the
  // tunnel carries it, like everything else.
  tea_tunnel::DesktopService desktop_service;
  tea_tunnel::ControlService control_service;
  if (is_desktop) {
    std::string desktop_err;
    // Nobody is connected yet: do not grab or H.264-encode until the
    // screen channel to the control side opens.
    desktop_service.set_capture_enabled(false);
    if (!desktop_service.start(desktop_max_width, desktop_max_height, desktop_fps,
                               desktop_bitrate, desktop_keyint, &desktop_err)) {
      log_line("sidecar: cannot start the desktop: %s\n", desktop_err.c_str());
      return 1;
    }
    // The picture no longer travels through the tunnel's HTTP: it goes on
    // the screen channel. The HTTP service stays on the loopback (it is
    // handy on the machine itself, and it is what the tunnel's own port
    // answers with), but it is not what the other side reads.
    log_line("sidecar: the desktop is listening on 127.0.0.1:%u\n",
             static_cast<unsigned>(desktop_service.port()));
  }

  rtc::Configuration cfg;
  if (relay_only) {
    // Ask ICE for relay candidates only: the connection then has to go
    // through the broker's TURN server, so the TURN account is really used.
    cfg.iceTransportPolicy = rtc::TransportPolicy::Relay;
  }
  // Only the agent offers. The client answers; if it were allowed to
  // auto-negotiate, receiving the data channel would make it offer too, and
  // the two sides would keep offering at each other forever.
  if (!is_agent) cfg.disableAutoNegotiation = true;
  cfg.iceServers.emplace_back(stun_host, stun_port);
  if (!turn_host.empty() && !turn_pass.empty()) {
    cfg.iceServers.emplace_back(turn_host, turn_port, turn_user, turn_pass,
                                rtc::IceServer::RelayType::TurnUdp);
  }

  // ---- shared state --------------------------------------------------------
  std::mutex mu;
  std::map<unsigned int, int> conns;   // connection id -> socket
  unsigned int next_conn = 1;
  std::atomic<bool> remote_ready{false};
  std::atomic<bool> tunnel_ready{false};   // the data channel is open
  // The desktop side only grabs the screen and runs H.264 while a viewer can
  // receive it. Both channels must be open: "a2" carries the control side's
  // requests and "screen" carries the picture. When either one breaks the
  // capture and encoder stop at once (the callbacks below keep these).
  std::atomic<bool> data_channel_open{false};
  std::atomic<bool> screen_channel_open{false};
  // When the wait for the peer started (steady_clock milliseconds). It is
  // reset every time the tunnel opens or closes, so "five minutes without a
  // peer" means five minutes *right now* - not five minutes since the process
  // was started. Otherwise a tunnel that worked for an hour and then dropped
  // would exit immediately instead of waiting for the peer to come back.
  std::atomic<long long> waiting_since{0};
  std::vector<std::string> pending_candidates;
  std::vector<std::string> local_candidates;
  std::string local_description;
  std::string local_description_type;
  // The two channels. "a2" carries the a2's own bytes (the SSE stream),
  // "screen" carries the picture. The label travels in the DCEP OPEN
  // message, so the receiving side knows which is which.
  std::shared_ptr<rtc::DataChannel> dc;         // the target channel
  std::shared_ptr<rtc::DataChannel> screen_dc;   // the screen channel
  std::shared_ptr<rtc::PeerConnection> pc;
  // One offer per peer arrival: the broker tells us twice (peer_joined and
  // the peer's need-offer), and offering twice leaves the peer answering a
  // description we no longer have.
  int peer_epoch = 0;
  int offered_epoch = -1;
  // Every new peer connection gets a number. The callbacks of an older
  // connection are ignored: without this a replaced peer connection keeps
  // living (the callbacks hold a shared_ptr) and can still send a stale
  // answer into the new negotiation - which is how one side ends up
  // answering a description the other side never asked for.
  int pc_gen = 0;
  // The mouse and the keyboard: the control side sends them and waits
  // for the answer, so the answers are collected here until they are
  // picked up.
  std::mutex input_mu;
  std::condition_variable input_cv;
  std::map<uint64_t, std::string> input_answers;
  uint64_t next_input_id = 1;

  // The sizes of the picture and of the screen: the device side sends
  // them next to the picture.
  std::mutex control_geometry_mu;
  tea_tunnel::ScreenGeometry control_geometry;
  std::function<void()> start_listener;
  // Set once setup_pc() exists: the channel's close handler needs to start
  // a fresh negotiation, and setup_pc() is defined further down.
  std::function<void()> rebuild_tunnel;

  // When the tunnel last carried something. The idle watchdog reads it: a
  // tunnel that carries no data for a long time is a tunnel nobody uses.
  auto now_ms = []() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  };
  auto last_activity = std::make_shared<std::atomic<long long>>(now_ms());
  auto note_activity = [last_activity, now_ms]() { last_activity->store(now_ms()); };

  auto send_frame = [&](unsigned char type, const std::string& payload) {
    if (!dc) return;
    note_activity();
    const std::string bytes = frame(type, payload);
    rtc::binary out;
    out.reserve(bytes.size());
    for (char c : bytes) out.push_back(static_cast<std::byte>(c));
    try {
      dc->send(out);
    } catch (const std::exception& e) {
      log_line("sidecar: send failed: %s\n", e.what());
    }
  };

  // The screen channel: the picture goes one way, the mouse and the
  // keyboard the other.
  auto send_screen_frame = [&](unsigned char type, const std::string& payload) -> bool {
    // Before a peer connects (or after it leaves) the channel exists but is
    // not open. Dropping the picture silently is right: the open/close is
    // already logged once, and retrying every frame would only fill the log
    // with "DataChannel not open".
    if (!screen_dc || !screen_dc->isOpen()) return false;
    note_activity();
    const std::string bytes = frame(type, payload);
    rtc::binary out;
    out.reserve(bytes.size());
    for (char c : bytes) out.push_back(static_cast<std::byte>(c));
    try {
      screen_dc->send(out);
    } catch (const std::exception& e) {
      log_line("sidecar: the screen send failed: %s\n", e.what());
      return false;
    }
    return true;
  };

  // The pump that copies bytes out of a local socket into the tunnel.
  //
  // It stops reading while the channel already holds kMaxTunnelBuffered: the
  // socket's own buffer (and the sender's, on the far side: the browser) is the
  // right place for a slow link's backlog, not this process's heap.
  auto pump = [&](unsigned int id, int fd) {
    char buf[65536];
    while (true) {
      if (dc && dc->isOpen() && dc->bufferedAmount() > kMaxTunnelBuffered) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        continue;
      }
      ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
      if (n < 0) {
        // A signal cut the read short: the stream is fine, the call just
        // stopped half way. Reading again is the whole difference between
        // a file that arrives whole and one that stops in the middle.
        if (tea_net_interrupted(tea_net_errno())) continue;
        break;
      }
      if (n == 0) break;
      std::string payload;
      put_u32(payload, id);
      payload.append(buf, static_cast<size_t>(n));
      send_frame(kData, payload);
    }
    std::string payload;
    put_u32(payload, id);
    send_frame(kClose, payload);
    // The socket is closed here: the other side is done writing, and this
    // thread has just seen it (the read returned nothing).
    tea_net_close(fd);
  };

  Signal signal;

  // Where the client side listens. It is filled in when the listener starts,
  // but it is read earlier (to tell the operator which address to open), so
  // it lives here.
  std::string listen_host;
  uint16_t listen_port = 0;

  // The other end may be a terminal instead of an agent. The agent says so
  // when the tunnel opens (and again when the client asks), and the client
  // tells the operator which address to open.
  std::atomic<bool> peer_is_terminal{false};
  std::atomic<bool> peer_is_desktop{false};
  std::atomic<bool> peer_is_ssh{false};
  std::atomic<bool> terminal_announced{false};
  // The other side is an ssh server: say how to use it, once. The account is
  // that machine's own - the tunnel cannot know it, and it must not guess.
  std::atomic<bool> ssh_announced{false};
  auto announce_ssh = [&]() {
    if (!peer_is_ssh.load()) return;
    if (ssh_announced.exchange(true)) return;
    const std::string host = listen_host.empty() ? "127.0.0.1" : listen_host;
    const unsigned port = listen_port ? static_cast<unsigned>(listen_port) : 9931u;
    std::fprintf(stderr,
                 "  The far end is SSH. On this machine:\n"
                 "      ssh -p %u <account>@%s      (the account is that machine's own)\n"
                 "      scp -P %u <file> <account>@%s:/tmp\n"
                 "      ssh -p %u -L 18383:127.0.0.1:8383 <account>@%s\n"
                 "        (the last one also reaches the a2 there: curl 127.0.0.1:18383/api/health)\n",
                 port, host.c_str(), port, host.c_str(), port, host.c_str());
    std::fflush(stderr);
  };

  auto announce_terminal = [&]() {
    if (!peer_is_terminal.load()) return;
    if (terminal_announced.exchange(true)) return;
    std::fprintf(stderr,
                 "  The far end is a terminal: open http://%s:%u/ in the browser.\n",
                 listen_host.empty() ? "127.0.0.1" : listen_host.c_str(),
                 listen_port ? static_cast<unsigned>(listen_port) : 9931u);
    std::fflush(stderr);
  };

  auto update_desktop_capture = [&]() {
    if (!is_desktop) return;
    desktop_service.set_capture_enabled(data_channel_open.load() &&
                                         screen_channel_open.load());
  };

  // The screen channel: the picture goes one way, the mouse and the
  // keyboard the other. It is a channel of its own, so a slow picture
  // cannot hold up the chat on the other one.
  auto attach_screen_channel = [&](std::shared_ptr<rtc::DataChannel> channel, int gen) {
    if (gen != pc_gen) return;
    screen_dc = channel;
    channel->onOpen([&, gen] {
      if (gen != pc_gen) return;
      // The control side is there: its picture can start flowing once the
      // data channel is open too.
      screen_channel_open.store(true);
      update_desktop_capture();
      log_line("sidecar: the screen channel is open (%s)\n", role.c_str());
    });
    channel->onClosed([&, gen] {
      if (gen != pc_gen) return;
      // Nobody is watching any more: stop grabbing and encoding.
      screen_channel_open.store(false);
      update_desktop_capture();
      log_line("sidecar: the screen channel closed (%s)\n", role.c_str());
    });
    channel->onMessage([&, gen](std::variant<rtc::binary, std::string> msg) {
      if (gen != pc_gen) return;
      if (!std::holds_alternative<rtc::binary>(msg)) return;
      note_activity();
      const rtc::binary& bytes = std::get<rtc::binary>(msg);
      if (bytes.size() < 5) return;
      const char* p = reinterpret_cast<const char*>(bytes.data());
      const unsigned char type = static_cast<unsigned char>(p[0]);
      const unsigned int len = get_u32(p + 1);
      if (len + 5 > bytes.size()) return;
      const char* payload = p + 5;

      // The picture (the device side pushes it).
      if (type == tea_tunnel::kScreenPicture) {
        std::vector<tea_tunnel::ScreenPicture> pictures;
        tea_tunnel::ScreenGeometry geometry;
        if (!tea_tunnel::unpack_screen_frame(std::string(payload, len), &pictures, &geometry)) return;
        if (pictures.empty()) return;
        {
          std::lock_guard<std::mutex> lock(control_geometry_mu);
          control_geometry = geometry;
        }
        control_service.on_pictures(pictures, geometry);
        return;
      }

      // The sizes of the picture and of the screen, and the state of
      // the machine (locked or not).
      if (type == tea_tunnel::kScreenInfo) {
        tea_tunnel::ScreenGeometry geometry;
        if (!tea_tunnel::ScreenGeometry::from_json(std::string(payload, len), &geometry)) return;
        {
          std::lock_guard<std::mutex> lock(control_geometry_mu);
          control_geometry = geometry;
        }
        control_service.on_status(geometry.locked, geometry.note);
        return;
      }

      // The answer to the mouse and the keyboard: the control side is
      // waiting for it.
      if (type == tea_tunnel::kScreenInputResult) {
        const std::string answer(payload, len);
        // The number that went out comes back with the answer.
        uint64_t id = 0;
        try {
          const json parsed = json::parse(answer);
          id = parsed.value("id", static_cast<uint64_t>(0));
        } catch (const std::exception&) {
          return;
        }
        {
          std::lock_guard<std::mutex> lock(input_mu);
          input_answers[id] = answer;
        }
        input_cv.notify_all();
        return;
      }

      // A request for a key frame (the control side sends it): the
      // viewer cannot decode a delta frame (it has no picture to start
      // from), so the next picture the device side makes is a key frame.
      if (type == tea_tunnel::kScreenKeyRequest) {
        if (is_desktop && desktop_service.running()) {
          desktop_service.request_keyframe();
        }
        return;
      }

      // The mouse and the keyboard (the control side sends them).
      if (type == tea_tunnel::kScreenInput) {
        std::string body(payload, len);
        // The number that went out has to come back with the answer: it
        // is how the other side knows which answer is its.
        uint64_t id = 0;
        json parsed = json::object();
        try {
          parsed = json::parse(body);
          if (parsed.is_object()) id = parsed.value("id", static_cast<uint64_t>(0));
        } catch (const std::exception&) {
          parsed = json::object();
        }
        // The device side puts the events into this machine's input and
        // answers; the answer goes back the same way.
        std::string answer;
        if (is_desktop && desktop_service.running()) {
          answer = desktop_service.apply_input(body);
        } else {
          answer = "{\"ok\":false,\"error\":\"this side has no desktop\"}";
        }
        try {
          json out = json::parse(answer);
          if (!out.is_object()) out = json::object();
          out["id"] = id;
          answer = out.dump();
        } catch (const std::exception&) {
          // The answer was not JSON: it goes back as it is.
        }
        send_screen_frame(tea_tunnel::kScreenInputResult, answer);
        return;
      }
    });
  };

  // The device side pushes the picture onto the screen channel. The
  // service does the work (it takes the picture and encodes it); this is
  // only the way out.
  if (is_desktop) {
    desktop_service.set_picture_sink(
        [&](const std::vector<tea_tunnel::ScreenPicture>& pictures,
            const tea_tunnel::ScreenGeometry& geometry) {
          // The sizes travel with the picture: the other side needs them
          // to put the mouse where the browser points, and a separate
          // message could arrive after the picture.
          send_screen_frame(tea_tunnel::kScreenPicture,
                            tea_tunnel::pack_screen_frame(pictures, geometry));
        });
    // The state of the machine: locked (or asleep) means there is no
    // picture to send, so the other side has to be told separately -
    // otherwise the viewer just sees a picture that never changes.
    desktop_service.set_status_sink(
        [&](bool locked, const std::string& note) {
          tea_tunnel::ScreenGeometry geometry;
          geometry.locked = locked;
          geometry.note = note;
          send_screen_frame(tea_tunnel::kScreenInfo, geometry.to_json());
        });
  }

  // The channel that carries the a2's own bytes. It is the one the
  // tunnel has always used: the target is dialled on it and the bytes
  // are copied back and forth.
  auto attach_channel = [&](std::shared_ptr<rtc::DataChannel> channel, int gen) {
    if (gen != pc_gen) return;
    dc = channel;
    channel->onOpen([&, gen] {
      if (gen != pc_gen) return;
      tunnel_ready = true;
      data_channel_open.store(true);
      update_desktop_capture();
      waiting_since = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
      log_line("sidecar: the data channel is open (%s)\n", role.c_str());
      try {
        rtc::Candidate local, remote;
        if (pc && pc->getSelectedCandidatePair(&local, &remote)) {
          const std::string la = local.address().value_or("?");
          const std::string ra = remote.address().value_or("?");
          auto kind = [](rtc::Candidate::Type t) {
            switch (t) {
            case rtc::Candidate::Type::Host: return "host";
            case rtc::Candidate::Type::ServerReflexive: return "srflx";
            case rtc::Candidate::Type::PeerReflexive: return "prflx";
            case rtc::Candidate::Type::Relayed: return "relayed";
            default: return "unknown";
            }
          };
          const bool via_broker =
              local.type() == rtc::Candidate::Type::Relayed ||
              remote.type() == rtc::Candidate::Type::Relayed;
          log_line("sidecar:   path: local %s:%d (%s) <-> remote %s:%d (%s) - %s\n",
                       la.c_str(), local.port(), kind(local.type()), ra.c_str(), remote.port(),
                       kind(remote.type()),
                       via_broker ? "through the broker" : "direct (no relay)");
        }
      } catch (const std::exception& e) {
        log_line("sidecar:   (cannot read the selected pair: %s)\n", e.what());
      }
      if (!is_agent) start_listener();
      // Say what is on the other end: the client side asks (it may have
      // arrived after the agent announced it), the agent side answers.
      if (is_agent) {
        if (target_is_terminal) {
          signal.send_line({{"type", "target"}, {"kind", "terminal"}});
        } else if (is_desktop) {
          signal.send_line({{"type", "target"}, {"kind", "desktop"}});
        } else if (target_is_ssh) {
          signal.send_line({{"type", "target"}, {"kind", "ssh"}});
        }
      } else {
        signal.send_line({{"type", "ask-target"}});
      }
      announce_terminal();
    });
    channel->onClosed([&, gen] {
      if (gen != pc_gen) return;
      tunnel_ready = false;
      data_channel_open.store(false);
      update_desktop_capture();
      // The peer is gone: the countdown for giving up starts now.
      waiting_since = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
      log_line("sidecar: the data channel closed (%s)\n", role.c_str());
      // A closed channel has to be rebuilt, not just reported: the link can
      // die without anybody hanging up (the broker restarted and took the
      // TURN lease with it, the path changed, ...). The agent side offers,
      // the client side asks for an offer - it is the answerer.
      if (is_agent) {
        offered_epoch = peer_epoch;
        if (rebuild_tunnel) rebuild_tunnel();
      } else {
        signal.send_line({{"type", "need-offer"}});
      }
    });
    channel->onMessage([&, gen](std::variant<rtc::binary, std::string> msg) {
      if (gen != pc_gen) return;
      if (!std::holds_alternative<rtc::binary>(msg)) return;
      note_activity();
      const rtc::binary& bytes = std::get<rtc::binary>(msg);
      if (bytes.size() < 5) return;
      const char* p = reinterpret_cast<const char*>(bytes.data());
      const unsigned char type = static_cast<unsigned char>(p[0]);
      const unsigned int len = get_u32(p + 1);
      if (len + 5 > bytes.size()) return;
      const char* payload = p + 5;

      if (type == kOpen) {
        if (len < 4) return;
        const unsigned int id = get_u32(payload);
        std::string thost;
        uint16_t tport = 0;
        split_hostport(target, thost, tport);
        int fd = dial_tcp(thost, tport);
        if (fd < 0) {
          log_line("sidecar: cannot reach the target %s\n", target.c_str());
          // Tell the other side right away: otherwise the caller waits for a
          // timeout on a connection that can never carry anything.
          std::string payload;
          put_u32(payload, id);
          send_frame(kClose, payload);
          return;
        }
        {
          std::lock_guard<std::mutex> lock(mu);
          conns[id] = fd;
        }
        std::thread(pump, id, fd).detach();
        return;
      }

      if (type == kData) {
        if (len < 4) return;
        const unsigned int id = get_u32(payload);
        std::lock_guard<std::mutex> lock(mu);
        auto it = conns.find(id);
        if (it == conns.end()) return;
        // Write every byte: a socket may take only part of what it was
        // given, and the rest has to go too. Dropping it would hand the
        // far end a file that stops in the wrong place - with nothing in
        // the answer to say so.
        if (!tea_net_send_all(it->second, payload + 4, len - 4)) {
          log_line("sidecar: cannot hand the bytes to the far end\n");
        }
        return;
      }

      if (type == kClose) {
        if (len < 4) return;
        const unsigned int id = get_u32(payload);
        std::lock_guard<std::mutex> lock(mu);
        auto it = conns.find(id);
        if (it == conns.end()) return;
        // The far end is done writing. Do NOT close the socket: whatever is
        // still in the buffer belongs to the reader, and closing it would
        // throw the answer away (the reader would see a reset instead of
        // the last bytes). Half-close it: the reader drains the buffer and
        // then sees the end of the stream.
        // The name of the half-close differs (Windows: SD_SEND, POSIX:
        // SHUT_WR), so the call goes through tunnel_net.h.
        tea_net_shutdown_send(it->second);
        conns.erase(it);
      }
    });
  };

  // Build (or rebuild) the peer connection. Rebuilding is what makes a
  // restarted peer survivable: the old ICE credentials are dead, so both sides
  // start a fresh negotiation instead of talking past each other.
  auto setup_pc = [&]() {
    const int gen = ++pc_gen;
    // A fresh negotiation means both old channels are gone until the new
    // pair opens: stop grabbing and encoding now.
    data_channel_open.store(false);
    screen_channel_open.store(false);
    update_desktop_capture();
    remote_ready = false;
    pending_candidates.clear();
    local_candidates.clear();
    local_description.clear();
    pc = std::make_shared<rtc::PeerConnection>(cfg);

    pc->onLocalDescription([&, gen](rtc::Description d) {
      if (gen != pc_gen) return;
      const bool offer = (d.type() == rtc::Description::Type::Offer);
      local_description = std::string(d);
      local_description_type = offer ? "offer" : "answer";
      signal.send_line({{"type", local_description_type}, {"sdp", local_description}});
    });
    pc->onLocalCandidate([&, gen](rtc::Candidate c) {
      if (gen != pc_gen) return;
      local_candidates.push_back(std::string(c));
      signal.send_line({{"type", "candidate"}, {"sdp", std::string(c)}});
    });
    pc->onDataChannel([&, gen](std::shared_ptr<rtc::DataChannel> channel) {
      // The label tells the two apart: it travels in the DCEP OPEN
      // message, so the receiving side knows which channel is which.
      // The label says which channel this is: the a2's own bytes or the
      // picture. It travels in the DCEP OPEN message.
      log_line("sidecar: the data channel \"%s\" arrived\n", channel->label().c_str());
      if (channel->label() == tea_tunnel::kScreenChannelLabel) {
        attach_screen_channel(channel, gen);
        return;
      }
      attach_channel(channel, gen);
    });

    if (is_agent) {
      // The agent creates the channels; creating them makes libdatachannel
      // produce the offer right away.
      attach_channel(pc->createDataChannel(tea_tunnel::kTargetChannelLabel), gen);
      if (is_desktop) {
        // The desktop side has a screen to show: the picture gets a
        // channel of its own, so it cannot hold up the chat.
        attach_screen_channel(pc->createDataChannel(tea_tunnel::kScreenChannelLabel), gen);
      }
    }
  };
  rebuild_tunnel = [&]() { setup_pc(); };

  signal.on_message([&](const json& j) {
    const std::string type = j.value("type", "");
    if (type == "offer" || type == "answer") {
      // One side offers, the other answers. Getting this backwards makes
      // libdatachannel refuse the description ("Incompatible roles"), so the
      // roles are checked here rather than hoped for.
      if (is_agent && type == "offer") {
        log_line("sidecar: the peer offered (we are the offerer), offering again\n");
        setup_pc();
        return;
      }
      if (!is_agent && type == "answer") {
        log_line("sidecar: an answer arrived (we are the answerer), waiting for an offer\n");
        return;
      }
      try {
        if (!pc) setup_pc();
        // A fresh offer from a peer that (re)started: throw the old
        // negotiation away and start over with it.
        if (type == "offer" && remote_ready) {
          log_line("sidecar: the peer offered again, renegotiating\n");
          setup_pc();
        }
        rtc::Description desc(j.value("sdp", ""), type == "offer" ? rtc::Description::Type::Offer
                                                                   : rtc::Description::Type::Answer);
        pc->setRemoteDescription(desc);
        remote_ready = true;
        for (auto& c : pending_candidates) {
          try {
            pc->addRemoteCandidate(rtc::Candidate(c));
          } catch (const std::exception&) {
          }
        }
        pending_candidates.clear();
        if (type == "offer") pc->setLocalDescription();  // -> answer
      } catch (const std::exception& e) {
        // A description we cannot use: the peer is talking about a
        // negotiation we already threw away (it restarted, most likely).
        // Offering again is safe now: the old peer connection is replaced
        // wholesale and its callbacks are ignored, so its late answer
        // cannot start a loop.
        log_line("sidecar: cannot use that %s (%s), offering again\n", type.c_str(), e.what());
        if (is_agent) {
          offered_epoch = peer_epoch;
          setup_pc();
        }
      }
      return;
    }
    if (type == "candidate") {
      const std::string sdp = j.value("sdp", "");
      if (sdp.empty()) return;
      if (!remote_ready) {
        pending_candidates.push_back(sdp);
        return;
      }
      try {
        pc->addRemoteCandidate(rtc::Candidate(sdp));
      } catch (const std::exception&) {
      }
      return;
    }
    if (type == "joined") {
      const bool peer = j.value("peer", false);
      log_line("sidecar: joined room %s (peer present: %s)\n", room.c_str(),
                   peer ? "yes" : "no");
      if (!peer) {
        // The room is empty. The other side may simply not have started
        // yet - but it may also be sitting in another broker's room (the
        // two sides have to name the same broker, or they never meet).
        // Say so: it is the one thing that is worth checking.
        log_line("sidecar:   the peer is not in this room yet. If it never shows up,\n"
                 "sidecar:   check that both sides name the same broker (this one is %s:%u)\n",
                 broker_host.c_str(), broker_port);
      }
      if (peer) {
        peer_epoch++;
        if (is_agent) {
          // We are the offerer and the peer is already here: offer now.
          log_line("sidecar: the peer is here, offering\n");
          offered_epoch = peer_epoch;
          setup_pc();
        } else {
          // We just arrived: the peer's offer was sent before we were in the
          // room, so ask for a fresh one.
          signal.send_line({{"type", "need-offer"}});
        }
      }
      return;
    }
    if (type == "peer_joined") {
      // The other side arrived (or arrived again). Our offer may have been
      // sent into an empty room: offer again.
      peer_epoch++;
      log_line("sidecar: the peer joined, offering again\n");
      if (is_agent) {
        offered_epoch = peer_epoch;
        setup_pc();
      }
      return;
    }
    if (type == "need-offer") {
      // The peer wants a fresh offer. If we already offered for this arrival
      // **and the tunnel is up**, this is the same request arriving twice:
      // ignore it. If the tunnel is down, the peer needs a new one.
      if (is_agent) {
        if (offered_epoch == peer_epoch && tunnel_ready) {
          log_line("sidecar: need-offer, but we already offered\n");
          return;
        }
        log_line("sidecar: offering again\n");
        offered_epoch = peer_epoch;
        setup_pc();
      }
      return;
    }
    if (type == "ask-target") {
      // The client wants to know what is on the other end.
      if (target_is_terminal) {
        signal.send_line({{"type", "target"}, {"kind", "terminal"}});
      } else if (is_desktop) {
        signal.send_line({{"type", "target"}, {"kind", "desktop"}});
      } else if (target_is_ssh) {
        signal.send_line({{"type", "target"}, {"kind", "ssh"}});
      }
      return;
    }
    if (type == "target") {
      const std::string kind = j.value("kind", "");
      if (kind == "terminal") {
        peer_is_terminal.store(true);
        log_line("sidecar: the other end is a terminal\n");
        announce_terminal();
      } else if (kind == "desktop") {
        peer_is_desktop.store(true);
        log_line("sidecar: the other end is a desktop\n");
      } else if (kind == "ssh") {
        peer_is_ssh.store(true);
        log_line("sidecar: the other end is an SSH server\n");
        announce_ssh();
      }
      return;
    }
    if (type == "error") {
      const std::string message = j.value("message", "");
      log_line("sidecar: broker says: %s\n", message.c_str());
      if (message == "bad token") {
        // Retrying cannot help: the token is wrong, or the other side
        // restarted and made a new one. Say so and stop - the operator has
        // to run the command the other side printed.
        log_line("sidecar: the broker rejected the room token. Use the command the "
                 "other side printed (it makes a new token on every start).\n");
        std::fflush(stderr);
        std::_Exit(2);
      }
    }
  });

  // ---- the client side listens locally ------------------------------------
  // A socket handle, not an int: on Windows it is 64 bits wide and
  // INVALID_SOCKET is (SOCKET)~0 - an int would truncate it.
  tea_socket_t lfd = kTeaInvalidSocket;
  start_listener = [&]() {
    if (lfd != kTeaInvalidSocket) return;
    split_hostport(listen_addr, listen_host, listen_port);
    lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (lfd == kTeaInvalidSocket) return;
    int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(listen_port);
    ::inet_pton(AF_INET, listen_host.c_str(), &addr.sin_addr);
    if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(lfd, 16) != 0) {
      log_line("sidecar: cannot listen on %s\n", listen_addr.c_str());
      tea_net_close(lfd);
      lfd = kTeaInvalidSocket;
      return;
    }
    log_line("sidecar: listening on %s\n", listen_addr.c_str());
    std::thread([&]() {
      while (true) {
        tea_socket_t fd = ::accept(lfd, nullptr, nullptr);
        if (fd == kTeaInvalidSocket) continue;
        // Without a tunnel there is nothing to forward to. Refuse the
        // connection instead of accepting it and letting the caller hang
        // until its own timeout expires.
        if (!tunnel_ready) {
          tea_net_close(fd);
          log_line("sidecar: refusing a connection, the tunnel is not up yet\n");
          continue;
        }
        unsigned int id;
        {
          std::lock_guard<std::mutex> lock(mu);
          id = next_conn++;
          conns[id] = fd;
        }
        std::string payload;
        put_u32(payload, id);
        send_frame(kOpen, payload);
        std::thread(pump, id, fd).detach();
      }
    }).detach();
  };

  // ---- keep the signalling alive ------------------------------------------
  // A dropped link (the broker restarted, the network blinked) must not leave
  // the sidecar sitting there with a dead tunnel: reconnect, re-join the room
  // and let the room logic renegotiate.
  //
  // The first connection is made further down, and it takes a moment (the
  // broker may be far away and the handshake with it is not quick). Until
  // that attempt has finished the link is not "down", it is "not up yet" -
  // and reconnecting here would open a *second* connection to the broker
  // while the first one is still on its way.
  std::atomic<bool> first_connect_done{false};
  std::thread([&]() {
    int backoff = 2;
    while (true) {
      std::this_thread::sleep_for(std::chrono::seconds(2));
      if (!first_connect_done.load()) continue;
      if (signal.alive()) {
        backoff = 2;
        continue;
      }
      log_line("sidecar: the signalling link is down, reconnecting...\n");
      if (signal.connect_to(broker_host, broker_port, room, token, role, use_tls,
                            tls_pin, is_agent)) {
        backoff = 2;
        log_line("sidecar: reconnected to the broker\n");
      } else {
        std::this_thread::sleep_for(std::chrono::seconds(backoff));
        backoff = backoff * 2 > 60 ? 60 : backoff * 2;
      }
    }
  }).detach();

  // ---- say something now and then -----------------------------------------
  // The broker drops a sidecar that has been silent for ten minutes: a
  // half-open link (power loss, a dead NAT mapping, a sleeping laptop) would
  // otherwise keep the room occupied for ever, and the next side is told "the
  // peer is here" and waits for an offer that never comes. A quiet sidecar -
  // the agent side waiting for its peer - is exactly such a silence, so it
  // pings. The broker answers "pong"; both count as traffic, and the answer
  // also says that the broker is still there.
  std::thread([&]() {
    while (true) {
      std::this_thread::sleep_for(std::chrono::seconds(30));
      if (signal.alive()) signal.send_line({{"type", "ping"}});
    }
  }).detach();

  // ---- how long do we wait for the peer? ---------------------------------
  // The agent side waits forever by default: the peer may show up at any
  // time, and giving up would leave a device with a dead tunnel and no
  // explanation. --wait-timeout makes it give up after N seconds (0 = never).
  std::thread([&]() {
    // The countdown starts when the sidecar starts, and restarts every time
    // the tunnel opens or closes.
    waiting_since = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    long long last_report = -60;
    while (true) {
      std::this_thread::sleep_for(std::chrono::seconds(5));
      // While the tunnel is up the peer is there: nothing to wait for.
      if (!is_agent || tunnel_ready) continue;
      const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
      const long long waited = (now - waiting_since.load()) / 1000;
      if (waited - last_report >= 60) {
        last_report = waited;
        log_line("sidecar: still waiting for the peer in room \"%s\" (%llds)\n",
                     room.c_str(), waited);
      }
      if (wait_timeout > 0 && waited >= wait_timeout) {
        log_line("sidecar: no peer after %llds, giving up\n",
                     static_cast<long long>(wait_timeout));
        std::fflush(stderr);
        // A clean exit: whoever started it (a systemd unit with
        // Restart=on-failure) should not treat this as a crash.
        std::_Exit(0);
      }
    }
  }).detach();

  // ---- how long may the tunnel stay idle? --------------------------------
  // A tunnel nobody uses still holds a process, a broker room, a TURN
  // allocation and a relay port. After --idle-timeout seconds without a
  // single byte of traffic the sidecar gives it up and says why. The window
  // slides: every byte that goes through the tunnel starts it over.
  {
    const int idle_seconds = idle_timeout > 0 ? idle_timeout : 0;
    auto activity = last_activity;
    std::thread([idle_seconds, activity, now_ms]() {
      // The check runs often enough to be precise about a short timeout and
      // rarely enough not to wake the machine up for nothing.
      const int tick = idle_seconds > 0 ? std::min(15, std::max(1, idle_seconds / 4)) : 15;
      while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(tick));
        if (idle_seconds <= 0) continue;
        const long long idle = (now_ms() - activity->load()) / 1000;
        if (idle < idle_seconds) continue;
        log_line("sidecar: no data for %llds, giving up\n", static_cast<long long>(idle));
        std::fprintf(stderr, "  The tunnel carried no data for %llds; exiting.\n",
                     static_cast<long long>(idle));
        std::fflush(stderr);
        // A clean exit with the code the other end reads as "idle": it tells
        // "the operator walked away" apart from "the sidecar crashed".
        std::_Exit(tea_tunnel::kIdleExitCode);
      }
    }).detach();
  }

  // --host and --port win over the parts of --listen, whatever the order was.
  {
    std::string lhost;
    uint16_t lport = 0;
    split_hostport(listen_addr, lhost, lport);
    if (!listen_host_override.empty()) lhost = listen_host_override;
    if (listen_port_override != 0) lport = listen_port_override;
    listen_addr = lhost + ":" + std::to_string(lport);
  }

  // The peer connection is built **after** the signalling link is up: the
  // offer is produced the moment the channel is created, and an offer
  // produced before the link exists is a message nobody receives.
  // Say which broker this is **before** connecting to it. When the peer
  // does not show up, the first question is always "which broker were we
  // talking to?" - and the answer has to be in the log even when the
  // connection itself never came up.
  log_line("sidecar: %s side, room %s, broker %s:%u\n", role.c_str(), room.c_str(),
               broker_host.c_str(), broker_port);
  const bool linked = signal.connect_to(broker_host, broker_port, room, token, role,
                                        use_tls, tls_pin, is_agent);
  first_connect_done = true;
  if (!linked) return 1;
  setup_pc();

  if (!is_agent) {
    start_listener();  // the local proxy is up even before the tunnel
    if (is_control) {
      // The viewer: the browser talks to it, and it talks to the other side
      // through the local proxy (the same one the browser's own requests
      // would go through).
      std::string control_err;
      if (!control_service.start(viewer_port, &control_err)) {
        log_line("sidecar: cannot start the viewer: %s\n", control_err.c_str());
        return 1;
      }
      // The picture comes in over the screen channel and is kept for the
      // browser; the mouse and the keyboard go back the same way.
      control_service.set_picture_source(
          [&](const std::vector<tea_tunnel::ScreenPicture>& pictures,
              const tea_tunnel::ScreenGeometry& geometry) {
            control_service.on_pictures(pictures, geometry);
          });
      // The request for a key frame goes the same way the mouse and the
      // keyboard go: over the screen channel.
      control_service.set_key_requester([&]() -> bool {
        return send_screen_frame(tea_tunnel::kScreenKeyRequest, "{}");
      });
      control_service.set_input_sender(
          [&](const std::string& body) -> std::string {
            // The answer comes back over the same channel, so the browser
            // gets to know whether its click arrived. It is a request and
            // an answer: the number that goes out comes back with it.
            const uint64_t id = next_input_id++;
            std::string payload = body;
            // The number is put into the body (as "id"), so the device
            // side can put it into the answer.
            {
              json parsed = json::object();
              try {
                parsed = json::parse(payload);
              } catch (const std::exception&) {
                parsed = json::object();
              }
              if (!parsed.is_object()) parsed = json::object();
              parsed["id"] = id;
              payload = parsed.dump();
            }
            send_screen_frame(tea_tunnel::kScreenInput, payload);
            // Wait for the answer.
            std::unique_lock<std::mutex> lock(input_mu);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (true) {
              auto it = input_answers.find(id);
              if (it != input_answers.end()) {
                const std::string answer = it->second;
                input_answers.erase(it);
                return answer;
              }
              if (input_cv.wait_until(lock, deadline) == std::cv_status::timeout) break;
            }
            json out = json::object();
            out["ok"] = false;
            out["error"] = "the other side did not answer";
            return out.dump();
          });
      log_line("sidecar: the viewer is on http://127.0.0.1:%u/\n",
               static_cast<unsigned>(control_service.port()));
    }
  } else if (!listen_host_override.empty()) {
    log_line("sidecar: --host only matters on the client side (the agent side has no "
             "local proxy)\n");
  }

  // 「就绪」要说人话：部署的人要知道**外面怎么连进来**。
  // client 侧打印一段可以直接粘进对方 a2 的 settings.peers 的配置；
  // agent 侧打印房间和令牌（两边必须一致）。
  std::fprintf(stderr, "---------------------------------------------------------------\n");
  if (is_agent) {
    log_line("sidecar: ready. Waiting in room \"%s\" for the other side.\n",
                 room.c_str());
    std::fprintf(stderr, "  broker        : %s:%u\n", broker_host.c_str(), broker_port);
    std::fprintf(stderr, "  room token    : %s\n", token.c_str());
    if (target_is_terminal) {
      std::fprintf(stderr, "  target        : a real shell on this machine\n");
    } else if (target_is_ssh) {
      std::fprintf(stderr, "  target        : ssh, 127.0.0.1:%u\n",
                   static_cast<unsigned>(ssh_port));
    } else {
      std::fprintf(stderr, "  target        : %s\n", target.c_str());
    }
    std::fprintf(stderr, "  give this to whoever connects from the outside:\n");
    // The desktop role needs the control side: the picture is decoded there.
    std::fprintf(stderr, "      tea_a2 tunnel --role %s --session %s",
                 is_desktop ? "control" : "client",
                 session.empty() ? token.c_str() : session.c_str());
    // The fingerprint goes along: it is what lets the other side check that
    // it is talking to the same broker, without a certificate to install.
    if (!tea_tunnel::normalize_fingerprint(tls_pin).empty()) {
      std::fprintf(stderr, " --tls-pin %s", tea_tunnel::normalize_fingerprint(tls_pin).c_str());
    }
    std::fprintf(stderr, "\n");
    std::fprintf(stderr, "  (the broker, TLS and the STUN/TURN servers are the defaults; the\n"
                         "   broker's certificate is self-signed, so its fingerprint has to be\n"
                         "   trusted - put it in <home>/.tea_agent/tunnel/broker.txt as pin=<hex>,\n"
                         "   the broker prints it when it starts)\n");
    if (target_is_terminal) {
      std::fprintf(stderr, "  (it is a terminal: whoever connects from the outside opens\n"
                           "   http://127.0.0.1:<their port>/ in a browser)\n");
    } else if (target_is_ssh) {
      std::fprintf(stderr, "  (it is ssh: whoever connects from the outside runs\n"
                           "       ssh -p <their port> <account on this machine>@127.0.0.1\n"
                           "   and scp -P / rsync -e 'ssh -p <their port>' work the same way)\n");
    } else if (is_desktop) {
      std::fprintf(stderr, "  (it is this machine's screen: the other side opens\n"
                           "   http://127.0.0.1:<their viewer port>/ to watch it)\n");
    } else {
      std::fprintf(stderr, "  (it will listen locally and be reachable through the tunnel)\n");
    }
    if (wait_timeout > 0) {
      std::fprintf(stderr, "  giving up in %d seconds if nobody connects.\n", wait_timeout);
    }
  } else if (is_control) {
    // The control role: the browser watches the picture on the viewer's
    // port. The tunnel's own port is still the proxy towards the other
    // side - opening that one in a browser gets you nothing (the far end
    // has no page).
    log_line("sidecar: ready. The picture is on the viewer's port.\n");
    std::fprintf(stderr, "  open this in a browser:\n");
    std::fprintf(stderr, "      http://%s:%u/\n",
                 listen_host.empty() ? "127.0.0.1" : listen_host.c_str(),
                 control_service.port());
    std::fprintf(stderr, "  (the tunnel's own port %u is the proxy to the other side;\n"
                         "   it is not a web page)\n",
                 listen_port);
  } else {
    log_line("sidecar: ready. The local proxy is up.\n");
    std::fprintf(stderr, "  what the other side serves is reachable here now. When it is an a2\n");
    std::fprintf(stderr, "  (the default when that machine has no sshd), drive it with the\n");
    std::fprintf(stderr, "  ordinary routes (POST /api/chat, ?s=<session_id>):\n");
    // 0.0.0.0 is where we listen, not an address to connect to: whoever
    // connects needs the address of this machine.
    const bool every_interface =
        (listen_host == "0.0.0.0" || listen_host == "::");
    const std::string shown_host = every_interface ? "<这台机器的地址>" : listen_host;
    std::fprintf(stderr, "      url   : http://%s:%u\n", shown_host.c_str(), listen_port);
    std::fprintf(stderr, "      token : %s   (for /api/status and /api/exec)\n", token.c_str());
    std::fprintf(stderr, "      room  : %s, reached through the tunnel\n", room.c_str());
    std::fprintf(stderr, "  (a request that drives another a2 carries X-A2-Chain, see docs/peer.md)\n");
    if (listen_host == "0.0.0.0" || listen_host == "::") {
      std::fprintf(stderr, "  It listens on every interface: any machine that can reach this one\n"
                           "  can open http://<this machine>:%u/ for its web UI.\n",
                   listen_port);
    } else {
      std::fprintf(stderr, "  The browser on this machine can open http://%s:%u/ for its web UI.\n",
                   listen_host.c_str(), listen_port);
    }
    std::fprintf(stderr, "  (If the far end is SSH, the ssh command is printed as soon as the\n"
                         "   other side says what it is - this port carries whatever that machine\n"
                         "   exposes, not only HTTP.)\n");
  }
  std::fprintf(stderr, "  ! the lines above contain the token - do not share this log.\n");
  std::fprintf(stderr, "---------------------------------------------------------------\n");

  while (true) std::this_thread::sleep_for(std::chrono::seconds(3600));
}

}  // namespace tea
