// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_broker.cpp -- the one process in the middle: STUN + signalling + TURN.
//
// It is what both sides talk to:
//
//   * STUN  : libjuice's server mode answers "what do you see me as?" and
//             hands out the srflx candidates ICE needs for hole punching.
//   * TURN  : the same server, with credentials, relays the UDP packets when
//             the hole does not punch (symmetric NAT, UDP blocked...). The
//             relay only ever sees DTLS ciphertext.
//   * signalling: a tiny line protocol (newline-delimited JSON) that carries
//             the SDP and the ICE candidates between the two peers.
//
// Nothing about the session's content passes through here: the data channel
// is end-to-end DTLS.
//
//   a2_broker --stun-port 3478 --signal-port 8382 \
//              --realm a2 --turn-user a2 --turn-pass <secret> --token <secret>
//
// ## One file, no web server in front
//
// The signalling carries the room token, so the public port must be TLS.
// It used to be nginx that terminated the TLS and passed a plain stream to
// this process - that meant two configurations to keep in step (nginx's and
// this one's) and a certificate to install by hand. Now the TLS is **here**:
// the broker makes its own certificate on the first start and keeps it, and
// prints its fingerprint. The client can then pin that fingerprint (see
// tea_a2 tunnel --tls-pin), which does not depend on the address the broker is
// reached at - handy when the address changes.
//
// The signalling protocol (one JSON object per line, both ways):
//
//   -> {"room":"plant-a","token":"...","role":"agent"}
//   <- {"type":"joined","peer":true|false}
//   -> {"type":"offer"|"answer"|"candidate","sdp":"..."}   (relayed to the peer)
//
#include <juice/juice.h>
#include <cstdlib>
#include <ctime>
#include <nlohmann/json.hpp>

#ifndef TEA_TUNNEL_VERSION
#define TEA_TUNNEL_VERSION "unknown"
#endif

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <string>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;

#include "tunnel_net.h"
#include "tunnel_proc_stat.h"
#include "tunnel_paths.h"
#include "mqtt_accounts.h"
#include "mqtt_server.h"
#include "tunnel_conn.h"
#include "tunnel_tls.h"
#include "tunnel_turn_db.h"
#include "tunnel_usage.h"

using tea_tunnel::Connection;
using tea_tunnel::read_token_file;
using tea_tunnel::token_file_path;
using tea_tunnel::TlsMaterial;
using tea_tunnel::TlsServer;

// ---- the built-in TURN credentials -----------------------------------------
// The TURN relay is the broker's bandwidth, not a secret worth hiding: the
// credentials only decide who may push traffic through it. They are built in
// so that no configuration file has to be copied to every machine (the sidecar
// next to the a2, the operator's machine, the broker) - the CLI flags still
// override them.
constexpr const char* kDefaultTurnUser = "1hblsqt.";
constexpr const char* kDefaultTurnPass = "2ghlmcl,";

// ---- the defaults of the broker -------------------------------------------
// The relay pool may only use the ports the system may use for its own
// connections: 49152-65535.
constexpr uint16_t kEphemeralBegin = 49152;
constexpr uint16_t kEphemeralEnd = 65535;

// How much the broker serves when nobody says otherwise: 256 peer pairs
// (512 relay allocations) in a pool of 1016 ports.
constexpr uint16_t kDefaultStunPort = 3478;
constexpr uint16_t kDefaultSignalPort = 8382;
constexpr uint16_t kDefaultRelayBegin = 49160;
constexpr uint16_t kDefaultRelayEnd = 50175;
constexpr int kDefaultMaxPeerPair = 256;

// When the operator sets no limit: an explicit high number. Zero would mean
// "the library's own default (1000)", which is a silent cap.
constexpr int kUnlimitedAllocations = 4096;

namespace {

struct Peer {
  std::shared_ptr<Connection> conn;
  /// Bytes read before the protocol was known (the first-byte probe).
  std::string initial;
  std::string role;
  std::string room;
  std::mutex out;        // serialises writes to the socket
  std::atomic<bool> alive{true};
  /// When a line last arrived (steady clock, ms). A half-open link is otherwise
  /// indistinguishable from a quiet one - see the idle sweep in main().
  std::atomic<long long> last_rx_ms{0};
  /// The client sends `{"type":"ping"}`: this is a sidecar that knows about the
  /// idle sweep. An older one says nothing when it has nothing to say, and
  /// dropping it every ten minutes would renegotiate a tunnel that works.
  std::atomic<bool> speaks_ping{false};
};

long long now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::mutex g_rooms_mu;
std::map<std::string, std::vector<std::shared_ptr<Peer>>> g_rooms;

// The TLS and the MQTT side are needed by every peer thread: the handshake
// and the "which protocol is this?" byte are read there, not in the accept
// loop (a silent peer must not stop the broker from serving anybody else).
std::shared_ptr<TlsServer> g_tls_server;
std::shared_ptr<mqtt::Server> g_mqtt_server;
int g_handshake_timeout_s = 15;

std::string g_token;
// The token of each room. A room learns its token from the side that
// registers it (the agent side generates a fresh one on every start), so
// nothing has to be configured on the machines: the token travels with the
// connection details the agent side prints.
std::map<std::string, std::string> g_room_tokens;

void send_line(const std::shared_ptr<Peer>& p, const json& j) {
  if (!p || !p->alive) return;
  std::string line = j.dump() + "\n";
  std::lock_guard<std::mutex> lock(p->out);
  bool whole = false;
  if (p->conn->tls) {
    const int n = mbedtls_ssl_write(&p->conn->ssl,
                                    reinterpret_cast<const unsigned char*>(line.data()),
                                    line.size());
    whole = n == static_cast<int>(line.size());
  } else {
    // A line that goes out in pieces is a line the peer cannot parse: it
    // would cut the JSON in half and the answer would never come. Write it
    // all, or give the peer up.
    whole = tea_net_send_all(p->conn->fd, line.data(), line.size());
  }
  if (!whole) p->alive = false;
}

std::vector<std::shared_ptr<Peer>> room_peers(const std::string& room) {
  std::lock_guard<std::mutex> lock(g_rooms_mu);
  auto it = g_rooms.find(room);
  if (it == g_rooms.end()) return {};
  return it->second;
}

void drop_peer(const std::shared_ptr<Peer>& p) {
  p->alive = false;
  std::lock_guard<std::mutex> lock(g_rooms_mu);
  auto it = g_rooms.find(p->room);
  if (it == g_rooms.end()) return;
  auto& v = it->second;
  for (size_t i = 0; i < v.size(); ++i) {
    if (v[i] == p) {
      v.erase(v.begin() + static_cast<long>(i));
      break;
    }
  }
  if (v.empty()) g_rooms.erase(it);
}

void handle_line(const std::shared_ptr<Peer>& p, const json& j) {
  p->last_rx_ms.store(now_ms());
  // The sidecar's keepalive. A quiet sidecar (the agent side waiting for its
  // peer) has nothing to say for hours, and a link that died in the meantime
  // looks exactly like that: something has to be said on purpose.
  if (j.value("type", std::string()) == "ping") {
    p->speaks_ping.store(true);
    send_line(p, {{"type", "pong"}});
    return;
  }
  // The first line joins a room; everything after that is relayed.
  if (j.contains("room") && j.contains("token")) {
    const std::string token = j.value("token", "");
    const bool registering = j.value("register", false);
    p->room = j.value("room", "");
    {
      std::lock_guard<std::mutex> lock(g_rooms_mu);
      std::string& current = g_room_tokens[p->room];
      if (current.empty()) {
        // First one in the room decides the token.
        current = token;
      } else if (registering) {
        // The agent side registers on every start: it just generated a new
        // token, so the room's old one is replaced.
        if (current != token) {
          std::fprintf(stderr, "broker: the token of room %s was replaced\n", p->room.c_str());
        }
        current = token;
      }
      if (!g_token.empty() && token != g_token) {
        // A broker-wide token was configured: it wins over the room's own.
        send_line(p, {{"type", "error"}, {"message", "bad token"}});
        p->alive = false;
        return;
      }
      if (token != current) {
        send_line(p, {{"type", "error"}, {"message", "bad token"}});
        p->alive = false;
        return;
      }
    }
    p->role = j.value("role", "");
    bool peer_present = false;
    {
      std::lock_guard<std::mutex> lock(g_rooms_mu);
      auto& v = g_rooms[p->room];
      // One agent + one client per room; a second of the same role replaces
      // the old one (a restarted sidecar).
      for (auto it = v.begin(); it != v.end();) {
        if ((*it)->role == p->role) {
          (*it)->alive = false;
          it = v.erase(it);
        } else {
          ++it;
        }
      }
      v.push_back(p);
      peer_present = v.size() > 1;
    }
    send_line(p, {{"type", "joined"}, {"peer", peer_present}});
    if (peer_present) {
      for (auto& other : room_peers(p->room)) {
        if (other != p) send_line(other, {{"type", "peer_joined"}});
      }
    }
    return;
  }

  // Everything else goes to the other side of the room.
  for (auto& other : room_peers(p->room)) {
    if (other != p && other->alive) send_line(other, j);
  }
}

void peer_loop(std::shared_ptr<Peer> p) {
  // The TLS handshake happens here, not in the accept loop: a peer that
  // connects and says nothing must not stop the broker from serving
  // anybody else. The deadline keeps such a peer from holding this thread
  // for ever.
  if (g_tls_server) {
    std::string err;
    if (!g_tls_server->wrap(p->conn, &err, g_handshake_timeout_s)) {
      std::fprintf(stderr, "broker: %s\n", err.c_str());
      return;
    }
  }
  if (g_mqtt_server) {
    // One port, two protocols. After the handshake both start talking
    // immediately, so the first byte decides: MQTT CONNECT is 0x10, the
    // signalling protocol is newline-delimited JSON ('{').
    tea_net_set_recv_timeout(p->conn->fd, 3000);
    unsigned char first = 0;
    const int n = p->conn->tls
                      ? mbedtls_ssl_read(&p->conn->ssl, &first, 1)
                      : static_cast<int>(tea_net_recv(p->conn->fd, &first, 1));
    if (n == 1 && first == 0x10) {
      g_mqtt_server->serve(p->conn, std::string(1, static_cast<char>(first)));
      return;
    }
    if (n == 1) {
      p->initial.assign(1, static_cast<char>(first));
    }
    // Blocking reads again: an old sidecar may have been slow to speak and
    // must still be served exactly as before.
    tea_net_set_recv_timeout(p->conn->fd, 0);
  }
  std::string buf = p->initial;
  char chunk[4096];
  while (p->alive) {
    // Lines that arrived together with the first byte are handled before the
    // next read: a slow client must not delay its own join message.
    size_t early_pos;
    while ((early_pos = buf.find('\n')) != std::string::npos) {
      std::string line = buf.substr(0, early_pos);
      buf.erase(0, early_pos + 1);
      if (line.empty()) continue;
      try {
        handle_line(p, json::parse(line));
      } catch (const std::exception& e) {
        send_line(p, {{"type", "error"}, {"message", std::string("bad json: ") + e.what()}});
      }
    }
    ssize_t n = 0;
    if (p->conn->tls) {
      n = mbedtls_ssl_read(&p->conn->ssl, reinterpret_cast<unsigned char*>(chunk), sizeof(chunk));
    } else {
      n = tea_net_recv(p->conn->fd, chunk, sizeof(chunk));
    }
    if (n <= 0) break;
    buf.append(chunk, static_cast<size_t>(n));
    size_t pos;
    while ((pos = buf.find('\n')) != std::string::npos) {
      std::string line = buf.substr(0, pos);
      buf.erase(0, pos + 1);
      if (line.empty()) continue;
      try {
        handle_line(p, json::parse(line));
      } catch (const std::exception& e) {
        send_line(p, {{"type", "error"}, {"message", std::string("bad json: ") + e.what()}});
      }
    }
  }
  drop_peer(p);
  p->conn.reset();
}

// ---- the TURN/STUN server (libjuice) ---------------------------------------
//
// The recorder: libjuice tells it when a relay session starts and ends.
tea_tunnel::TurnUsageRecorder g_usage;

void on_turn_usage(const juice_turn_usage_t* usage, void* user_ptr) {
  tea_tunnel::TurnUsageRecorder* recorder =
      static_cast<tea_tunnel::TurnUsageRecorder*>(user_ptr);
  if (!recorder || !usage) return;
  tea_tunnel::UsageEvent event;
  event.released = usage->event == JUICE_TURN_USAGE_RELEASED;
  event.username = usage->username ? usage->username : "";
  event.client = usage->client ? usage->client : "";
  event.relayed = usage->relayed ? usage->relayed : "";
  event.bytes_in = usage->bytes_in;
  event.bytes_out = usage->bytes_out;
  event.packets_in = usage->packets_in;
  event.packets_out = usage->packets_out;
  event.at = static_cast<long long>(std::time(nullptr));
  recorder->on_event(event);
}


// The accounts it accepts come from two places: the built-in pair (so that
// nothing has to be configured anywhere) and the account book (a sqlite file
// a person edits by hand). libjuice takes a list, so both are simply put in
// one list.
//
// The strings have to stay alive as long as the server runs, so they live in
// a vector that outlives it.
// ---- the options of the broker ---------------------------------------------
//
// Everything comes from the command line. The options are parsed into this
// struct, checked (a configuration that cannot work is refused at startup,
// not at the first allocation), and then turned into a Capacity.
struct BrokerOptions {
  uint16_t stun_port = kDefaultStunPort;
  uint16_t signal_port = kDefaultSignalPort;
  // Both families by default: a peer that cannot use the IPv4 path still
  // has IPv6 (see listen_tcp).
  std::string signal_bind = "::";
  uint16_t relay_begin = kDefaultRelayBegin;
  uint16_t relay_end = kDefaultRelayEnd;
  int max_peer_pair = kDefaultMaxPeerPair;
  std::string realm = "a2";
  std::string token;
  std::string turn_user = kDefaultTurnUser;
  std::string turn_pass = kDefaultTurnPass;
  std::string turn_db;
  bool turn_user_given = false;
  bool turn_pass_given = false;
  int usage_days = 15;
  bool usage_only = false;
  bool use_tls = true;
  bool mqtt = false;
  /// The address peers should use to reach this broker: "host:port", where the
  /// host may be a name. Empty means "work it out" (see main()).
  std::string broker_addr;
  bool broker_addr_given = false;
  /// Drop a sidecar that has said nothing for this many seconds (0 = never).
  /// Ten minutes by default: a link that comes back inside that window is still
  /// the same connection, and dropping it only renegotiates a working tunnel.
  int peer_idle_timeout_s = 600;
  /// How long a peer may take to complete the TLS handshake. A peer that
  /// connects and says nothing is dropped after this many seconds.
  int handshake_timeout_s = 15;
  std::vector<std::string> cert_names;
};

/// What the broker can serve. One peer pair is two sidecars, and every
/// sidecar takes one relay allocation and one port of the pool - so the
/// number of pairs is half the number of allocations, and half the number of
/// ports the pool needs.
struct Capacity {
  int peer_pairs = 0;         // 0 = no limit from the options
  int allocations = 0;        // -> the server's max_allocations (all accounts share it)
  int quota_per_account = 0;  // -> the quota of every TURN account
  uint16_t pool_begin = 0;
  uint16_t pool_end = 0;
  int pool_size = 0;
};

/// The number of signalling connections that are open right now.
size_t signalling_connections() {
  std::lock_guard<std::mutex> lock(g_rooms_mu);
  size_t total = 0;
  for (const auto& room : g_rooms) total += room.second.size();
  return total;
}

// ---- what the relay could not give ----------------------------------------
//
// libjuice tells us when a client could not get a relay. The three reasons
// need three different answers from the operator, so each one gets its own
// line. The callback comes from the server's own thread: it only counts and
// prints, and one line per reason every five minutes is enough.
struct RelayErrors {
  std::mutex mu;
  std::map<int, long long> counts;
  std::map<int, long long> last_printed;
  Capacity capacity;
  tea_tunnel::TurnUsageRecorder* recorder = nullptr;
};

RelayErrors g_relay_errors;

void on_turn_error(const juice_turn_error_t* error, void* user_ptr) {
  RelayErrors* errors = static_cast<RelayErrors*>(user_ptr);
  if (!errors || !error) return;
  const int reason = static_cast<int>(error->reason);
  const long long now = static_cast<long long>(std::time(nullptr));
  std::lock_guard<std::mutex> lock(errors->mu);
  const long long count = ++errors->counts[reason];
  const auto last = errors->last_printed.find(reason);
  if (last != errors->last_printed.end() && now - last->second < 300) return;
  errors->last_printed[reason] = now;
  const size_t in_use = errors->recorder ? errors->recorder->open_sessions() : 0;
  switch (error->reason) {
  case JUICE_TURN_ERROR_SERVER_QUOTA:
    std::fprintf(stderr,
                 "broker: the relay is full: %zu allocations are in use (the limit is %d, %lld refused)\n",
                 in_use, errors->capacity.allocations, count);
    break;
  case JUICE_TURN_ERROR_ACCOUNT_QUOTA:
    std::fprintf(stderr,
                 "broker: the relay is full for the account '%s': its quota of %d is used up (%lld refused)\n",
                 error->username ? error->username : "", errors->capacity.quota_per_account, count);
    break;
  case JUICE_TURN_ERROR_RELAY_PORT:
    std::fprintf(stderr,
                 "broker: no free relay port in %u-%u (the pool is exhausted, %lld refused)\n",
                 static_cast<unsigned>(errors->capacity.pool_begin),
                 static_cast<unsigned>(errors->capacity.pool_end), count);
    break;
  }
  std::fflush(stderr);
}

// ---- the capacity snapshot -------------------------------------------------
//
// One line every minute: how many allocations are in use, how many the pool
// can hold, how many signalling connections are open, and what the process
// uses. It is the early warning: the operator sees the pool filling up
// before the sessions start failing.
void print_capacity_snapshot(const Capacity& capacity,
                              tea_tunnel::TurnUsageRecorder* recorder) {
  const size_t in_use = recorder ? recorder->open_sessions() : 0;
  const size_t connections = signalling_connections();
  const int fds = tea_tunnel::process_fd_count();
  const long long rss = tea_tunnel::process_rss_bytes();
  const int percent =
      capacity.allocations > 0 ? static_cast<int>(in_use * 100 / capacity.allocations) : 0;
  std::printf("broker: capacity: allocations %zu/%d (%d%%), relay ports %zu/%d, signalling %zu, "
              "fds %s, rss %s\n",
              in_use, capacity.allocations, percent, in_use, capacity.pool_size, connections,
              fds >= 0 ? std::to_string(fds).c_str() : "n/a",
              rss >= 0 ? tea_tunnel::usage_bytes(static_cast<uint64_t>(rss)).c_str() : "n/a");
  std::fflush(stdout);
}

bool start_stun_turn(uint16_t port, const std::string& realm,
                      const std::vector<tea_tunnel::TurnAccount>& accounts,
                      uint16_t relay_begin, uint16_t relay_end,
                      const Capacity& capacity,
                      tea_tunnel::TurnUsageRecorder* recorder) {
  static std::vector<std::string> usernames;
  static std::vector<std::string> passwords;
  usernames.clear();
  passwords.clear();
  for (const tea_tunnel::TurnAccount& account : accounts) {
    usernames.push_back(account.user);
    passwords.push_back(account.pass);
  }
  std::vector<juice_server_credentials_t> creds;
  for (std::size_t i = 0; i < usernames.size(); ++i) {
    juice_server_credentials_t entry;
    entry.username = usernames[i].c_str();
    entry.password = passwords[i].c_str();
    entry.allocations_quota = capacity.quota_per_account;
    creds.push_back(entry);
  }

  juice_server_config_t config;
  config.credentials = creds.empty() ? nullptr : &creds[0];
  config.credentials_count = static_cast<int>(creds.size());
  config.max_allocations = capacity.allocations;
  config.max_peers = 16;
  config.bind_address = nullptr;
  config.external_address = nullptr;
  config.port = port;
  config.relay_port_range_begin = relay_begin;
  config.relay_port_range_end = relay_end;
  config.realm = realm.c_str();
  // tea_a2: the usage of the relay is written into the account book
  config.cb_turn_usage = on_turn_usage;
  config.turn_usage_user_ptr = recorder;
  // tea_a2: the owner wants to know why a relay was refused
  config.cb_turn_error = on_turn_error;
  config.turn_error_user_ptr = &g_relay_errors;

  juice_server_t* server = juice_server_create(&config);
  if (!server) {
    std::fprintf(stderr, "broker: cannot start the STUN/TURN server on port %u\n", port);
    return false;
  }
  std::printf("broker: STUN+TURN on udp/%u (realm %s, relay %u-%u, %d ports)\n", port,
              realm.c_str(), relay_begin, relay_end, capacity.pool_size);
  std::fflush(stdout);
  return true;
}

// ---- the TLS material ------------------------------------------------------
// The broker makes its own certificate and keeps it, so the fingerprint the
// clients pin survives a restart. It lives next to the room token.

std::string certificate_path() { return tea_tunnel::tunnel_dir() + "/broker.crt"; }
std::string key_path() { return tea_tunnel::tunnel_dir() + "/broker.key"; }

/// Load the certificate from disk, or make a new one and save it.
///
/// The names in the certificate are the ones the operator gave us (--cert-name).
/// They are a convenience: a client that checks a *name* has something to
/// check. A client that pins the fingerprint does not care about them at all,
/// which is the point - the address of the broker may change.
bool load_or_make_certificate(const std::vector<std::string>& names, TlsMaterial* out) {
  out->cert_path = certificate_path();
  std::string cert_pem;
  std::string key_pem;
  if (tea_tunnel::read_whole_file(out->cert_path, &cert_pem) && !cert_pem.empty()) {
    std::string on_disk;
    if (tea_tunnel::read_whole_file(key_path(), &on_disk) && !on_disk.empty()) {
      out->cert_pem = cert_pem;
      out->key_pem = on_disk;
      return true;
    }
  }

  const std::string common_name = names.empty() ? std::string("a2-broker") : names.front();
  std::string err;
  if (!tea_tunnel::make_self_signed(common_name, names, &out->cert_pem, &out->key_pem, &err)) {
    std::fprintf(stderr, "broker: cannot make a certificate: %s\n", err.c_str());
    return false;
  }
  tea_tunnel::ensure_directory(tea_tunnel::tunnel_dir());
  if (!tea_tunnel::write_private_file(out->cert_path, out->cert_pem) ||
      !tea_tunnel::write_private_file(key_path(), out->key_pem)) {
    std::fprintf(stderr, "broker: cannot save the certificate to %s\n", out->cert_path.c_str());
    return false;
  }
  return true;
}

// ---- the signalling server -------------------------------------------------
// The listener takes **both** address families by default. An IPv6 socket
// with IPV6_V6ONLY turned off accepts the IPv4 connections as IPv4-mapped
// addresses, so one port serves both, and a peer whose IPv4 path is broken
// (a lossy one, a NAT that eats the ports) still gets in over IPv6.
//
// A host whose kernel has no IPv6 at all falls back to an IPv4 socket: the
// broker still starts there.
//
// The bind address says what to listen on:
//
//   ""  or  "::"     IPv4 and IPv6 (the default)
//   "0.0.0.0"        IPv4 only
//   an address       that one address, IPv4 or IPv6
//
// A bracketed literal ("[::1]") is accepted too: that is how people write
// an IPv6 address next to a port.
int listen_tcp(uint16_t port, const std::string& bind_addr) {
  tea_net_init();
  std::string host = bind_addr.empty() ? std::string("::") : bind_addr;
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }

  sockaddr_in v4{};
  v4.sin_family = AF_INET;
  v4.sin_port = htons(port);
  sockaddr_in6 v6{};
  v6.sin6_family = AF_INET6;
  v6.sin6_port = htons(port);

  bool ipv6 = false;  // an AF_INET6 socket
  bool dual = false;  // ... that also takes the IPv4 connections
  if (host == "::") {
    ipv6 = true;
    dual = true;
    ::inet_pton(AF_INET6, "::", &v6.sin6_addr);
  } else if (host == "0.0.0.0") {
    v4.sin_addr.s_addr = INADDR_ANY;
  } else if (::inet_pton(AF_INET6, host.c_str(), &v6.sin6_addr) == 1) {
    ipv6 = true;
  } else if (::inet_pton(AF_INET, host.c_str(), &v4.sin_addr) != 1) {
    std::fprintf(stderr, "broker: bad bind address %s\n", bind_addr.c_str());
    return -1;
  }

  tea_socket_t fd = kTeaInvalidSocket;
  if (ipv6) {
    fd = ::socket(AF_INET6, SOCK_STREAM, 0);
    if (fd != kTeaInvalidSocket) {
      int one = 1;
      ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
      // Dual stack means "this IPv6 socket takes the IPv4 connections too".
      // Windows defaults IPV6_V6ONLY to 1 (IPv6 only), so it is always
      // said out loud instead of being left to the platform.
      int v6only = dual ? 0 : 1;
      ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
      if (::bind(fd, reinterpret_cast<sockaddr*>(&v6), sizeof(v6)) != 0) {
        tea_net_close(fd);
        fd = kTeaInvalidSocket;
      }
    }
    if (fd == kTeaInvalidSocket) {
      if (!dual) return -1;  // the operator named an address: no second guess
      ipv6 = false;           // no IPv6 on this host: an IPv4 socket will do
      v4.sin_addr.s_addr = INADDR_ANY;
    }
  }
  if (fd == kTeaInvalidSocket) {
    fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == kTeaInvalidSocket) return -1;
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    if (::bind(fd, reinterpret_cast<sockaddr*>(&v4), sizeof(v4)) != 0) {
      tea_net_close(fd);
      return -1;
    }
  }
  if (::listen(fd, 16) != 0) {
    tea_net_close(fd);
    return -1;
  }
  return fd;
}

/// What the listener ended up being, for the startup banner: the address
/// and the families it takes.
std::string bind_description(const std::string& bind_addr) {
  std::string host = bind_addr.empty() ? std::string("::") : bind_addr;
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }
  std::string families;
  if (host == "::") {
    families = "IPv4+IPv6";
  } else if (host.find(':') != std::string::npos) {
    families = "IPv6";
  } else {
    families = "IPv4";
  }
  return host + " (" + families + ")";
}

}  // namespace

namespace {

// ---- the numbers of the command line ---------------------------------------

/// A number from the command line. No exceptions: a wrong value is an error
/// the operator sees, not a crash of the broker.
bool parse_number(const std::string& text, long* out) {
  if (text.empty()) return false;
  char* end = nullptr;
  errno = 0;
  const long value = std::strtol(text.c_str(), &end, 10);
  if (errno != 0 || end == text.c_str() || *end != '\0') return false;
  *out = value;
  return true;
}

/// This host's address on the default route: a UDP socket "connected" to a
/// public address only asks the kernel which source address it would use -
/// nothing is sent, so this works on a host without a route to the internet as
/// long as it has a default route.
std::string local_primary_ipv4() {
  tea_net_init();
  tea_socket_t fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd == kTeaInvalidSocket) return std::string();
  sockaddr_in probe{};
  probe.sin_family = AF_INET;
  probe.sin_port = htons(53);
  probe.sin_addr.s_addr = htonl(0x08080808u);
  std::string found;
  if (::connect(fd, reinterpret_cast<sockaddr*>(&probe), sizeof(probe)) == 0) {
    sockaddr_in local{};
#ifdef _WIN32
    int length = static_cast<int>(sizeof(local));
#else
    socklen_t length = static_cast<socklen_t>(sizeof(local));
#endif
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length) == 0) {
      char text[INET_ADDRSTRLEN] = {0};
      if (::inet_ntop(AF_INET, &local.sin_addr, text, sizeof(text)) != nullptr) found = text;
    }
  }
  tea_net_close(fd);
  if (found == "0.0.0.0") found.clear();
  return found;
}

/// Split "host:port". The port may be left out (signal_port is used then).
/// The host may be a name: the broker only hands the string out, and the peer
/// resolves it.
///
/// An IPv6 address is written in brackets ("[::1]:8382"): the colons in the
/// address would otherwise be indistinguishable from the port's. A bare IPv6
/// address without a port is taken as the address (the last colon belongs
/// to the address then, not to a port).
bool split_broker_addr(const std::string& text, uint16_t default_port, std::string* host,
                       uint16_t* port, std::string* err) {
  std::string h = text;
  long p = default_port;
  if (!h.empty() && h.front() == '[') {
    const std::string::size_type close = h.find(']');
    if (close == std::string::npos) {
      *err = "--broker_addr wants [address]:port for an IPv6 address, got '" + text + "'";
      return false;
    }
    h = h.substr(1, close - 1);
    const std::string tail = text.substr(close + 1);
    if (!tail.empty()) {
      if (tail.front() != ':') {
        *err = "--broker_addr wants [address]:port, got '" + text + "'";
        return false;
      }
      if (!parse_number(tail.substr(1), &p)) {
        *err = "--broker_addr wants host:port, got '" + text + "'";
        return false;
      }
    }
  } else {
    const std::string::size_type colon = text.rfind(':');
    if (colon != std::string::npos) {
      const std::string head = text.substr(0, colon);
      const std::string tail = text.substr(colon + 1);
      if (head.find(':') == std::string::npos) {
        // host:port
        if (!parse_number(tail, &p)) {
          *err = "--broker_addr wants host:port, got '" + text + "'";
          return false;
        }
        h = head;
      } else {
        // A bare IPv6 address: the last colon belongs to the address.
        h = text;
      }
    }
  }
  if (h.empty()) {
    *err = "--broker_addr: the host is empty";
    return false;
  }
  if (h.find(':') != std::string::npos) {
    in6_addr probe{};
    if (::inet_pton(AF_INET6, h.c_str(), &probe) != 1) {
      *err = "--broker_addr: '" + h + "' is neither an IPv6 address nor a name";
      return false;
    }
  }
  if (p < 1 || p > 65535) {
    *err = "--broker_addr: the port must be between 1 and 65535";
    return false;
  }
  *host = h;
  *port = static_cast<uint16_t>(p);
  return true;
}

/// Would a peer outside the local network fail to reach this address? Only used
/// for a hint at startup: the operator may well mean it.
bool looks_private_ipv4(const std::string& host) {
  unsigned a = 0, b = 0, c = 0, d = 0;
  if (std::sscanf(host.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
  if (a > 255 || b > 255 || c > 255 || d > 255) return false;
  if (a == 10 || a == 127) return true;
  if (a == 192 && b == 168) return true;
  if (a == 172 && b >= 16 && b <= 31) return true;
  if (a == 169 && b == 254) return true;
  return false;
}

/// The help text. It goes to stderr and the broker stops (exit code 2).
[[noreturn]] void print_usage() {
  std::fprintf(stderr,
        "a2_broker [--version] [--stun-port %u] [--signal-port %u]\n"
        "          [--signal-bind ::]\n"
        "          [--realm a2] [--relay-begin %u] [--relay-end %u]\n"
        "          [--max-peer-pair %d]\n"
        "          [--token <secret>] [--turn-user <user>] [--turn-pass <pass>]\n"
        "          [--turn-db <file>] [--usage] [--usage-days <n>]\n"
        "          [--cert-name <name>]... [--no-tls] [--mqtt]\n"
        "          [--broker_addr <host:port>]\n"
        "a2_broker ch_pass <user> [<password>] [--turn-db <file>] [--pass-stdin]\n"
        "a2_broker add_user <user> [<password>] [role] [--turn-db <file>] [--pass-stdin]\n"
        "a2_broker rm_user <user> [--turn-db <file>] [--force]\n"
        "a2_broker list_users [--role device|operator] [--turn-db <file>]\n"
        "\n"
        "  One process, one file: STUN + TURN + the signalling (with TLS).\n"
        "  The signalling port speaks TLS by default; the certificate is made\n"
        "  on the first start and kept in %s.\n"
        "\n"
        "  --signal-bind <addr>  where the signalling listens. The default\n"
        "                   (\"::\") takes both address families on one port:\n"
        "                   an IPv4 peer and an IPv6 peer both get in. Use\n"
        "                   \"0.0.0.0\" for IPv4 only, or name one address\n"
        "                   to listen on that one.\n"
        "\n"
        "  --peer-idle-timeout <s>  drop a sidecar that has said nothing for\n"
        "                   <s> seconds (default 600 = 10 minutes; 0 = never).\n"
        "  --handshake-timeout <s>  drop a peer that does not finish the TLS\n"
        "                   handshake in <s> seconds (default 15; 0 = wait).\n"
        "                   A half-open link keeps its room occupied until it is\n"
        "                   dropped; a link that comes back inside the window is\n"
        "                   still the same connection.\n"
        "  --broker_addr <host:port>  the address peers use to reach this\n"
        "                   broker; it may be a name. Default: this host's\n"
        "                   default-route address with --signal-port. It is\n"
        "                   handed to the sidecars and to the operator's CLI,\n"
        "                   so a broker behind a NAT mapping can declare its\n"
        "                   public address in one place.\n"
        "  --max-peer-pair <n>  how many peer pairs the broker serves at the\n"
        "                   same time (one pair = two sidecars = two relay\n"
        "                   allocations). 0 means no limit from this flag.\n"
        "                   All TURN accounts share this limit.\n"
        "  --relay-begin/--relay-end  the pool of relay ports. It has to hold\n"
        "                   two ports per peer pair.\n"
        "\n"
        "  The TURN accounts: the rows of the account book (a sqlite file,\n"
        "  %s by default; the table is %s with the columns user and pass).\n"
        "  The book is created on the first start, with the default account\n"
        "  in it. --turn-user/--turn-pass replace the book for this run.\n"
        "\n"
        "  (the room token comes from --token or from %s)\n",
        static_cast<unsigned>(kDefaultStunPort), static_cast<unsigned>(kDefaultSignalPort),
        static_cast<unsigned>(kDefaultRelayBegin), static_cast<unsigned>(kDefaultRelayEnd),
        kDefaultMaxPeerPair, certificate_path().c_str(), tea_tunnel::turn_db_path().c_str(),
        tea_tunnel::turn_table_name(), token_file_path().c_str());
  std::exit(2);
}

/// A wrong command line: the reason first, then the help.
[[noreturn]] void fail_usage(const std::string& why) {
  std::fprintf(stderr, "broker: %s\n", why.c_str());
  print_usage();
}

/// Read the command line. Both "--flag value" and "--flag=value" work.
bool parse_options(int argc, char** argv, BrokerOptions* opts) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    std::string name = arg;
    std::string value;
    bool has_value = false;
    const size_t equal = arg.find('=');
    if (equal != std::string::npos) {
      name = arg.substr(0, equal);
      value = arg.substr(equal + 1);
      has_value = true;
    }
    auto take_value = [&]() -> std::string {
      if (has_value) return value;
      if (i + 1 >= argc) fail_usage(name + " needs a value");
      return argv[++i];
    };
    auto take_number = [&](long low, long high) -> long {
      const std::string text = take_value();
      long parsed = 0;
      if (!parse_number(text, &parsed)) {
        fail_usage(name + " needs a number, got '" + text + "'");
      }
      if (parsed < low || parsed > high) {
        fail_usage(name + " must be between " + std::to_string(low) + " and " +
                   std::to_string(high));
      }
      return parsed;
    };
    auto take_flag = [&]() {
      if (has_value) fail_usage(name + " does not take a value");
    };

    if (name == "--stun-port") {
      opts->stun_port = static_cast<uint16_t>(take_number(1, 65535));
    } else if (name == "--signal-port") {
      opts->signal_port = static_cast<uint16_t>(take_number(1, 65535));
    } else if (name == "--signal-bind") {
      opts->signal_bind = take_value();
    } else if (name == "--relay-begin") {
      opts->relay_begin = static_cast<uint16_t>(take_number(0, 65535));
    } else if (name == "--relay-end") {
      opts->relay_end = static_cast<uint16_t>(take_number(0, 65535));
    } else if (name == "--max-peer-pair" || name == "--max_peer_pair") {
      opts->max_peer_pair = static_cast<int>(take_number(0, 1000000));
    } else if (name == "--peer-idle-timeout" || name == "--peer_idle_timeout") {
      opts->peer_idle_timeout_s = static_cast<int>(take_number(0, 86400));
    } else if (name == "--handshake-timeout" || name == "--handshake_timeout") {
      opts->handshake_timeout_s = static_cast<int>(take_number(0, 3600));
    } else if (name == "--realm") {
      opts->realm = take_value();
    } else if (name == "--turn-user") {
      opts->turn_user = take_value();
      opts->turn_user_given = true;
    } else if (name == "--turn-pass") {
      opts->turn_pass = take_value();
      opts->turn_pass_given = true;
    } else if (name == "--turn-db") {
      opts->turn_db = take_value();
    } else if (name == "--usage") {
      take_flag();
      opts->usage_only = true;
    } else if (name == "--usage-days") {
      opts->usage_days = static_cast<int>(take_number(0, 36500));
    } else if (name == "--token") {
      opts->token = take_value();
    } else if (name == "--cert-name") {
      opts->cert_names.push_back(take_value());
    } else if (name == "--mqtt") {
      take_flag();
      opts->mqtt = true;
    } else if (name == "--broker_addr" || name == "--broker-addr") {
      opts->broker_addr = take_value();
      opts->broker_addr_given = true;
    } else if (name == "--no-tls") {
      take_flag();
      opts->use_tls = false;
    } else if (name == "--tls") {
      take_flag();
      opts->use_tls = true;
    } else if (name == "--version") {
      std::printf("a2_broker %s\n", TEA_TUNNEL_VERSION);
      std::fflush(stdout);
      std::exit(0);
    } else if (name == "--help" || name == "-h") {
      print_usage();
    } else {
      fail_usage("unknown option '" + name + "'");
    }
  }
  return true;
}

/// A configuration that cannot work is refused here, not at the first
/// allocation: the operator sees the reason at startup.
bool validate_options(const BrokerOptions& opts, std::string* err) {
  if (opts.relay_begin > opts.relay_end) {
    *err = "the relay port pool is empty: --relay-begin " + std::to_string(opts.relay_begin) +
           " is above --relay-end " + std::to_string(opts.relay_end);
    return false;
  }
  if (opts.relay_begin < kEphemeralBegin || opts.relay_end > kEphemeralEnd) {
    *err = "the relay port pool must be inside " + std::to_string(kEphemeralBegin) + "-" +
           std::to_string(kEphemeralEnd);
    return false;
  }
  if (opts.max_peer_pair < 0) {
    *err = "--max-peer-pair must not be negative";
    return false;
  }
  const long pool_size = static_cast<long>(opts.relay_end) - opts.relay_begin + 1;
  if (opts.max_peer_pair > 0) {
    const long need = 2L * opts.max_peer_pair;
    if (pool_size < need) {
      *err = "the relay port pool is too small: " + std::to_string(pool_size) +
             " ports for " + std::to_string(need) + " allocations (--max-peer-pair " +
             std::to_string(opts.max_peer_pair) + " needs " + std::to_string(need) +
             "); widen --relay-begin/--relay-end";
      return false;
    }
  }
  return true;
}

/// The capacity that goes with the options. Every peer pair takes two
/// allocations, and every allocation takes one port of the pool.
Capacity derive_capacity(const BrokerOptions& opts) {
  Capacity capacity;
  capacity.peer_pairs = opts.max_peer_pair;
  capacity.allocations =
      opts.max_peer_pair > 0 ? 2 * opts.max_peer_pair : kUnlimitedAllocations;
  capacity.quota_per_account = opts.max_peer_pair > 0 ? 2 * opts.max_peer_pair : 0;
  capacity.pool_begin = opts.relay_begin;
  capacity.pool_end = opts.relay_end;
  capacity.pool_size = opts.relay_end - opts.relay_begin + 1;
  return capacity;
}

/// The help of the account commands.
void print_account_usage(const std::string& command) {
  if (command == "ch_pass") {
    std::fprintf(stderr,
        "a2_broker ch_pass <user> [<password>] [--turn-db <file>] [--pass-stdin]\n"
        "\n"
        "  Sets the password of an MQTT account, found by its user name. The\n"
        "  account has to exist already. The password is stored as its md5\n"
        "  and never in the clear. The role of an account cannot be changed\n"
        "  here, or anywhere else: it is fixed when the account is made.\n"
        "  --pass-stdin  read the password from stdin instead of the command\n"
        "               line (there it would show up in the process list)\n");
  } else if (command == "rm_user") {
    std::fprintf(stderr,
        "a2_broker rm_user <user> [--turn-db <file>] [--force]\n"
        "\n"
        "  Removes an MQTT account: it cannot log in any more. The sessions\n"
        "  that are already open stay open until they end. The device\n"
        "  registrations stay in the book, they just cannot be used.\n"
        "  An operator account that is the last one, or that still has\n"
        "  devices in its zone, is only removed with --force.\n"
        "  --force  remove the account even then\n");
  } else if (command == "list_users") {
    std::fprintf(stderr,
        "a2_broker list_users [--role device|operator] [--turn-db <file>]\n"
        "\n"
        "  Lists the MQTT accounts: user, role, state, where the password is\n"
        "  kept (never the password itself) and when the account was made.\n"
        "  --role <role>  only the accounts with this role (default: all)\n");
  } else {
    std::fprintf(stderr,
        "a2_broker add_user <user> [<password>] [role] [--turn-db <file>] [--pass-stdin]\n"
        "\n"
        "  Creates an MQTT account. The role is device or operator (device is\n"
        "  the default). The password is stored as its md5 and never in the\n"
        "  clear. An account that exists already is not touched: its role\n"
        "  cannot be changed this way.\n"
        "  --pass-stdin  read the password from stdin instead of the command\n"
        "               line (there it would show up in the process list)\n");
  }
}

/// Read one line from stdin, without its newline. The password may come
/// this way so that it does not show up in the process list.
bool read_stdin_line(std::string* out) {
  out->clear();
  char buffer[512];
  bool got = false;
  while (std::fgets(buffer, sizeof(buffer), stdin)) {
    got = true;
    out->append(buffer);
    if (!out->empty() && out->back() == '\n') break;
  }
  if (!got) return false;
  while (!out->empty() && (out->back() == '\n' || out->back() == '\r')) out->pop_back();
  return true;
}

/// The account commands: create, remove, change the password of and list
/// the MQTT accounts in the account book.
///
/// They live in the broker rather than in a script: the broker is what
/// has to understand the book - the digest it writes is the digest it
/// checks against, and there is exactly one implementation of it. A
/// script would have to keep the two in step by hand.
///
/// ch_pass and add_user only touch a book this build has prepared. An
/// older broker reads an empty password as "the password is empty", so a
/// book it still serves must not be emptied behind its back - hence the
/// check. Removing an account opens no such door (an account that is not
/// in the book cannot log in at all, whoever serves the file) and listing
/// only reads, so both work on any book - and neither ever makes a book.
int run_account_command(const std::string& command, int argc, char** argv) {
  std::string db_path;
  std::string password;
  std::string role;  // --role: the role of a new account, the filter of the listing
  bool role_given = false;
  bool pass_stdin = false;
  bool force = false;
  std::vector<std::string> positional;
  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--turn-db") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "broker: --turn-db needs a value\n");
        return 2;
      }
      db_path = argv[++i];
    } else if (arg.compare(0, 10, "--turn-db=") == 0) {
      db_path = arg.substr(10);
    } else if (arg == "--pass-stdin") {
      pass_stdin = true;
    } else if (arg == "--force") {
      force = true;
    } else if (arg == "--role" || arg.compare(0, 7, "--role=") == 0) {
      if (arg == "--role") {
        if (i + 1 >= argc) {
          std::fprintf(stderr, "broker: --role needs a value\n");
          return 2;
        }
        role = argv[++i];
      } else {
        role = arg.substr(7);
      }
      role_given = true;
    } else if (arg == "--help" || arg == "-h") {
      print_account_usage(command);
      return 0;
    } else if (arg.size() > 1 && arg[0] == '-') {
      std::fprintf(stderr, "broker: unknown option '%s'\n", arg.c_str());
      print_account_usage(command);
      return 2;
    } else {
      positional.push_back(arg);
    }
  }

  const bool creates = command == "add_user";
  const bool changes = command == "ch_pass";
  const bool removes = command == "rm_user";
  const bool lists = command == "list_users";
  const bool needs_password = creates || changes;

  // --role is the role of a new account and the filter of the listing. It is
  // never a way to give an account that exists another role: the role decides
  // which topics an account may reach, and an account that has to reach other
  // topics is a new account, not an update.
  if (role_given && (changes || removes)) {
    std::fprintf(stderr,
        "broker: the role of an account cannot be changed (it is fixed when the account is\n"
        "        made); remove the account (a2_broker rm_user) and create it again\n");
    return 2;
  }
  if (role_given && role != "device" && role != "operator") {
    std::fprintf(stderr, "broker: the role must be device or operator\n");
    return 2;
  }

  if (lists && !positional.empty()) {
    std::fprintf(stderr, "broker: list_users takes no user\n");
    print_account_usage(command);
    return 2;
  }
  if (!lists && positional.empty()) {
    std::fprintf(stderr, "broker: %s needs a user\n", command.c_str());
    print_account_usage(command);
    return 2;
  }
  const std::string user = positional.empty() ? std::string() : positional[0];
  size_t next = 1;
  if (needs_password) {
    if (pass_stdin) {
      if (!read_stdin_line(&password)) {
        std::fprintf(stderr, "broker: no password on stdin\n");
        return 2;
      }
    } else {
      if (positional.size() < 2) {
        std::fprintf(stderr, "broker: %s needs a password\n", command.c_str());
        print_account_usage(command);
        return 2;
      }
      password = positional[1];
      next = 2;
    }
  }
  if (creates && positional.size() > next) {
    if (role_given) {
      std::fprintf(stderr, "broker: the role is given twice\n");
      return 2;
    }
    role = positional[next];
    next += 1;
    if (role != "device" && role != "operator") {
      std::fprintf(stderr, "broker: the role must be device or operator\n");
      return 2;
    }
  }
  if (positional.size() > next) {
    if (changes) {
      std::fprintf(stderr,
          "broker: ch_pass changes only the password; the role of an account cannot be changed -\n"
          "        remove the account (a2_broker rm_user) and create it again\n");
    } else {
      std::fprintf(stderr, "broker: %s takes no argument after '%s'\n", command.c_str(),
                   positional[next].c_str());
    }
    return 2;
  }
  if (creates && role.empty()) role = "device";
  if (needs_password && password.empty()) {
    std::fprintf(stderr, "broker: the password cannot be empty\n");
    return 2;
  }

  if (db_path.empty()) db_path = tea_tunnel::turn_db_path();
  const bool existed = tea_tunnel::file_exists(db_path);
  // Removing and listing never make a book: a file that is not there means
  // the operator pointed somewhere else, not that there is nothing to do.
  if ((removes || lists) && !existed) {
    std::fprintf(stderr, "broker: there is no account book at '%s'\n", db_path.c_str());
    return 1;
  }
  sqlite3* db = nullptr;
  int flags = lists ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE;
  if (needs_password && !existed) flags |= SQLITE_OPEN_CREATE;
  if (sqlite3_open_v2(db_path.c_str(), &db, flags, nullptr) != SQLITE_OK) {
    std::fprintf(stderr, "broker: cannot open the account book '%s': %s\n", db_path.c_str(),
                 db ? sqlite3_errmsg(db) : "out of memory");
    if (db) sqlite3_close(db);
    return 1;
  }
  sqlite3_busy_timeout(db, 1000);
  std::string problem;
  if (needs_password) {
    if (existed) {
      const int version = tea_tunnel::mqtt_accounts::book_version(db);
      if (version != tea_tunnel::mqtt_accounts::kBookVersion) {
        std::fprintf(stderr,
            "broker: the account book '%s' was not prepared by this build (book version %d);\n"
            "        start the upgraded broker with --mqtt once so it prepares the book, then "
            "run this command again\n",
            db_path.c_str(), version);
        sqlite3_close(db);
        return 1;
      }
    }
    if (!tea_tunnel::mqtt_accounts::ensure_accounts_table(db, &problem) ||
        !tea_tunnel::mqtt_accounts::ensure_hash_column(db, &problem)) {
      std::fprintf(stderr, "broker: cannot prepare the account book '%s': %s\n", db_path.c_str(),
                   problem.c_str());
      sqlite3_close(db);
      return 1;
    }
    if (!existed && !tea_tunnel::mqtt_accounts::ensure_book_version(db, &problem)) {
      std::fprintf(stderr, "broker: cannot record the book version in '%s': %s\n", db_path.c_str(),
                   problem.c_str());
      sqlite3_close(db);
      return 1;
    }
  }

  if (lists) {
    if (!tea_tunnel::mqtt_accounts::table_exists(db, "mqtt_accounts")) {
      std::printf("there are no MQTT accounts in '%s'\n", db_path.c_str());
      sqlite3_close(db);
      return 0;
    }
    std::vector<tea_tunnel::mqtt_accounts::AccountRow> rows;
    if (!tea_tunnel::mqtt_accounts::list_accounts(db, role_given ? role : std::string(), &rows,
                                                   &problem)) {
      std::fprintf(stderr, "broker: cannot read the accounts in '%s': %s\n", db_path.c_str(),
                   problem.c_str());
      sqlite3_close(db);
      return 1;
    }
    std::printf("mqtt accounts in %s (%d)%s%s\n", db_path.c_str(), static_cast<int>(rows.size()),
                role_given ? ", role " : "", role_given ? role.c_str() : "");
    if (!rows.empty()) {
      std::printf("%-24s %-9s %-9s %-9s %s\n", "user", "role", "state", "password", "created");
      for (std::size_t i = 0; i < rows.size(); ++i) {
        const tea_tunnel::mqtt_accounts::AccountRow& row = rows[i];
        std::printf("%-24s %-9s %-9s %-9s %s\n", row.user.c_str(), row.role.c_str(),
                    row.enabled ? "enabled" : "disabled", row.password.c_str(),
                    row.created_at.c_str());
      }
    }
    sqlite3_close(db);
    return 0;
  }

  if (removes) {
    if (!tea_tunnel::mqtt_accounts::table_exists(db, "mqtt_accounts")) {
      std::fprintf(stderr, "broker: the account book '%s' holds no MQTT accounts\n",
                   db_path.c_str());
      sqlite3_close(db);
      return 1;
    }
    std::string role_of;
    bool enabled = false;
    if (!tea_tunnel::mqtt_accounts::account_info(db, user, &role_of, &enabled)) {
      std::fprintf(stderr, "broker: there is no MQTT account '%s'\n", user.c_str());
      sqlite3_close(db);
      return 1;
    }
    const int used = tea_tunnel::mqtt_accounts::count_devices_of_account(db, user);
    const int in_zone = role_of == "operator"
                            ? tea_tunnel::mqtt_accounts::count_devices_in_zone(db, user)
                            : 0;
    const int others = role_of == "operator"
                           ? tea_tunnel::mqtt_accounts::count_other_operators(db, user)
                           : 0;
    const std::string zone = tea_tunnel::mqtt_accounts::kDefaultZone;
    std::vector<std::string> warnings;
    if (role_of == "operator") {
      if (others == 0) {
        warnings.push_back("it is the last operator account: afterwards no operator could "
                           "command a device");
      }
      if (in_zone > 0) {
        if (user == zone) {
          warnings.push_back("it is the default zone \"" + zone + "\" and " +
                             std::to_string(in_zone) +
                             " device(s) are in it: they would have no operator at all");
        } else {
          warnings.push_back(std::to_string(in_zone) +
                             " device(s) are in its zone: they join the default zone \"" + zone +
                             "\" when they register again");
        }
      }
    }
    if (!warnings.empty() && !force) {
      std::fprintf(stderr, "broker: refusing to remove the operator account \"%s\":\n",
                   user.c_str());
      for (std::size_t i = 0; i < warnings.size(); ++i) {
        std::fprintf(stderr, "        - %s\n", warnings[i].c_str());
      }
      std::fprintf(stderr,
                   "        create the replacement operator first (a2_broker add_user), "
                   "or pass --force\n");
      sqlite3_close(db);
      return 1;
    }
    if (!tea_tunnel::mqtt_accounts::remove_account(db, user, &problem)) {
      std::fprintf(stderr, "broker: cannot remove the account '%s': %s\n", user.c_str(),
                   problem.c_str());
      sqlite3_close(db);
      return 1;
    }
    std::printf("mqtt account \"%s\" removed from %s (role %s, %d device registration(s) used it)\n",
                user.c_str(), db_path.c_str(), role_of.c_str(), used);
    for (std::size_t i = 0; i < warnings.size(); ++i) {
      std::fprintf(stderr, "broker: - %s\n", warnings[i].c_str());
    }
    std::fprintf(stderr,
                 "broker: sessions that are already connected stay connected until they end\n");
    sqlite3_close(db);
    return 0;
  }

  if (changes) {
    if (!tea_tunnel::mqtt_accounts::account_exists(db, user)) {
      std::fprintf(stderr, "broker: there is no MQTT account '%s'\n", user.c_str());
      sqlite3_close(db);
      return 1;
    }
    if (!tea_tunnel::mqtt_accounts::set_password(db, user, password, &problem)) {
      std::fprintf(stderr, "broker: cannot set the password of '%s': %s\n", user.c_str(),
                   problem.c_str());
      sqlite3_close(db);
      return 1;
    }
    std::printf("mqtt account \"%s\": password updated (hash %s)\n", user.c_str(),
                tea_tunnel::mqtt_accounts::md5_hex(password).c_str());
  } else {
    if (tea_tunnel::mqtt_accounts::account_exists(db, user)) {
      std::fprintf(stderr,
          "broker: the MQTT account '%s' exists already (its role cannot be changed:\n"
          "        remove it with a2_broker rm_user and create it again)\n",
          user.c_str());
      sqlite3_close(db);
      return 1;
    }
    if (!tea_tunnel::mqtt_accounts::add_account(db, user, password, role, &problem)) {
      std::fprintf(stderr, "broker: cannot create the account '%s': %s\n", user.c_str(),
                   problem.c_str());
      sqlite3_close(db);
      return 1;
    }
    std::printf("mqtt account \"%s\" created (role %s, hash %s)\n", user.c_str(), role.c_str(),
                tea_tunnel::mqtt_accounts::md5_hex(password).c_str());
  }
  sqlite3_close(db);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  // The account commands are not options - the option parser would turn
  // them into "unknown option", so they are caught before it runs.
  if (argc >= 2) {
    const std::string command = argv[1];
    if (command == "ch_pass" || command == "add_user" || command == "rm_user" ||
        command == "list_users") {
      return run_account_command(command, argc, argv);
    }
  }
  BrokerOptions opts;
  parse_options(argc, argv, &opts);

  // The address peers should use to reach this broker. --broker_addr wins (it
  // is the only way to describe a public address behind a NAT mapping);
  // otherwise it is this host's default-route address with the signalling port.
  // Peers get it stamped into the MQTT control path (mqtt_server), so moving a
  // public mapping does not mean touching every device.
  if (opts.broker_addr_given) {
    std::string host;
    std::string addr_error;
    uint16_t port = opts.signal_port;
    if (!split_broker_addr(opts.broker_addr, opts.signal_port, &host, &port, &addr_error)) {
      std::fprintf(stderr, "broker: %s\n", addr_error.c_str());
      return 2;
    }
    // An IPv6 address goes back out in brackets, so the peer can split it
    // from the port again.
    opts.broker_addr = (host.find(':') != std::string::npos ? "[" + host + "]" : host) +
                       ":" + std::to_string(port);
  } else {
    const std::string local = local_primary_ipv4();
    if (!local.empty()) {
      opts.broker_addr = local + ":" + std::to_string(opts.signal_port);
    }
  }
  if (opts.broker_addr.empty()) {
    std::fprintf(stderr,
                 "broker: cannot work out this host's address; pass --broker_addr <host:port> "
                 "so peers know where to reach me\n");
  } else {
    std::printf("broker: peers reach this broker at %s\n", opts.broker_addr.c_str());
    const std::string::size_type colon = opts.broker_addr.rfind(':');
    const std::string host =
        colon == std::string::npos ? opts.broker_addr : opts.broker_addr.substr(0, colon);
    if (looks_private_ipv4(host)) {
      std::printf("broker: that is a private address; behind a NAT mapping pass "
                  "--broker_addr <public host:port>\n");
    }
    std::fflush(stdout);
  }

  std::string validation_error;
  if (!validate_options(opts, &validation_error)) {
    std::fprintf(stderr, "broker: %s\n", validation_error.c_str());
    return 2;
  }
  const Capacity capacity = derive_capacity(opts);
  // A port of the pool that is already taken is not fatal: the pool skips
  // the ports it cannot bind. It is worth a word, though.
  if (opts.stun_port >= opts.relay_begin && opts.stun_port <= opts.relay_end) {
    std::fprintf(stderr,
                 "broker: the STUN port %u is inside the relay port pool %u-%u (that port "
                 "cannot be used for a relay)\n",
                 static_cast<unsigned>(opts.stun_port), static_cast<unsigned>(opts.relay_begin),
                 static_cast<unsigned>(opts.relay_end));
  }
  if (opts.signal_port >= opts.relay_begin && opts.signal_port <= opts.relay_end) {
    std::fprintf(stderr,
                 "broker: the signalling port %u is inside the relay port pool %u-%u (a "
                 "different protocol, but better move it)\n",
                 static_cast<unsigned>(opts.signal_port), static_cast<unsigned>(opts.relay_begin),
                 static_cast<unsigned>(opts.relay_end));
  }
  if (opts.turn_db.empty()) opts.turn_db = tea_tunnel::turn_db_path();

  // ---- the report ---------------------------------------------------------
  // --usage only reads the account book and prints what the relay was used
  // for. It does not start anything.
  if (opts.usage_only) {
    std::vector<tea_tunnel::TurnUsageRecorder::DayTotal> totals;
    long long sessions = 0;
    long long seconds = 0;
    uint64_t bytes_in = 0;
    uint64_t bytes_out = 0;
    size_t open_now = 0;
    std::map<std::string, std::string> meta;
    std::string error;
    if (!tea_tunnel::TurnUsageRecorder::read_report(opts.turn_db, opts.usage_days, &totals,
                                                    &sessions, &seconds, &bytes_in, &bytes_out,
                                                    &open_now, &meta, &error)) {
      std::fprintf(stderr, "broker: %s\n", error.c_str());
      return 2;
    }
    std::printf("TURN usage in %s (the last %d day%s)\n\n", opts.turn_db.c_str(), opts.usage_days,
                opts.usage_days == 1 ? "" : "s");
    if (totals.empty()) {
      std::printf("  nothing yet\n");
    } else {
      std::printf("%-12s %-16s %8s %10s %12s %12s\n", "day", "account", "sessions", "duration",
                  "bytes in", "bytes out");
      for (const tea_tunnel::TurnUsageRecorder::DayTotal& total : totals) {
        std::printf("%-12s %-16s %8lld %10s %12s %12s\n", total.day.c_str(),
                    total.account.c_str(), total.sessions,
                    tea_tunnel::usage_duration(total.seconds).c_str(),
                    tea_tunnel::usage_bytes(total.bytes_in).c_str(),
                    tea_tunnel::usage_bytes(total.bytes_out).c_str());
      }
      std::printf("\n%d day%s in total: %lld session%s, %s, %s in, %s out\n", opts.usage_days,
                  opts.usage_days == 1 ? "" : "s", sessions, sessions == 1 ? "" : "s",
                  tea_tunnel::usage_duration(seconds).c_str(),
                  tea_tunnel::usage_bytes(bytes_in).c_str(),
                  tea_tunnel::usage_bytes(bytes_out).c_str());
    }
    // The capacity the broker was started with. A book from before the
    // broker wrote it simply has no rows: that is not an error.
    const auto meta_value = [&meta](const char* key) -> std::string {
      const auto it = meta.find(key);
      return it == meta.end() ? std::string() : it->second;
    };
    const std::string pairs = meta_value("peer_pairs");
    if (pairs.empty()) {
      std::printf("\ncapacity: unknown (this book was written by an older broker)\n");
    } else {
      const std::string allocations = meta_value("max_allocations");
      const std::string pool_size = meta_value("pool_size");
      const long long limit = std::atoll(allocations.c_str());
      const long long used = static_cast<long long>(open_now);
      const int percent = limit > 0 ? static_cast<int>(used * 100 / limit) : 0;
      std::printf("\ncapacity: %s peer pairs (%s allocations max, shared by all accounts)\n",
                  pairs.c_str(), allocations.c_str());
      std::printf("          relay pool %s-%s (%s ports)\n", meta_value("relay_begin").c_str(),
                  meta_value("relay_end").c_str(), pool_size.c_str());
      std::printf(
          "now:      %lld allocations in use (%d%% of %lld), %lld of %lld relay ports in use\n",
          used, percent, limit, used, std::atoll(pool_size.c_str()));
    }
    if (open_now > 0) {
      std::printf("%zu session%s running right now\n", open_now, open_now == 1 ? "" : "s");
    }
    return 0;
  }

  // ---- the room token ----------------------------------------------------
  // The token is optional on the broker: without one every room learns its
  // token from the side that registers it (the agent side generates a fresh
  // one on every start). With --token the broker pins one token for every
  // room.
  std::string token = opts.token;
  if (token.empty()) {
    std::string from_file;
    if (read_token_file(&from_file)) token = from_file;
  }
  g_token = token;

  // ---- the TURN accounts --------------------------------------------------
  // They live in the account book: a sqlite file (a2_broker.db in the
  // current directory) whose rows are the accounts. On the first start the
  // file is created with the default account in it, so the broker has
  // something to accept right away - and from then on a person can add,
  // change or remove a row and restart.
  //
  // --turn-user/--turn-pass replace the book for this run (they are what a
  // brand new book starts with, and what a book that already exists is
  // ignored for).
  std::vector<tea_tunnel::TurnAccount> accounts;
  if (opts.turn_user_given || opts.turn_pass_given) {
    if (opts.turn_pass.empty()) {
      std::fprintf(stderr, "broker: no TURN password\n");
      return 2;
    }
    tea_tunnel::TurnAccount given;
    given.user = opts.turn_user;
    given.pass = opts.turn_pass;
    accounts.push_back(given);
    std::printf("broker: the TURN accounts come from the command line (%zu)\n", accounts.size());
  } else {
    // What a brand new book starts with.
    std::vector<tea_tunnel::TurnAccount> seed;
    tea_tunnel::TurnAccount builtin;
    builtin.user = opts.turn_user;
    builtin.pass = opts.turn_pass;
    seed.push_back(builtin);

    std::vector<tea_tunnel::TurnAccount> from_db;
    std::string db_error;
    bool created = false;
    if (!tea_tunnel::load_turn_accounts(opts.turn_db, seed, &from_db, &db_error, &created)) {
      std::fprintf(stderr, "broker: %s\n", db_error.c_str());
      std::fprintf(stderr, "broker: the TURN accounts in it are ignored\n");
    } else {
      accounts = from_db;
      std::printf("broker: the TURN account book is %s (%zu account%s%s)\n", opts.turn_db.c_str(),
                  from_db.size(), from_db.size() == 1 ? "" : "s",
                  created ? ", created now" : "");
      if (created) {
        std::printf("broker:   the default account is in it; change it with:\n"
                    "           sqlite3 %s \"UPDATE %s SET user='name', pass='secret';\"\n",
                    opts.turn_db.c_str(), tea_tunnel::turn_table_name());
      } else if (from_db.empty()) {
        std::printf("broker:   add one with: INSERT INTO %s (user, pass) VALUES ('name', 'secret');\n",
                    tea_tunnel::turn_table_name());
      }
    }
  }

  if (accounts.empty()) {
    std::fprintf(stderr, "broker: no TURN account at all - nobody could use the relay\n");
    std::fprintf(stderr, "broker:   add one with: INSERT INTO %s (user, pass) VALUES ('name', 'secret');\n",
                 tea_tunnel::turn_table_name());
    std::fprintf(stderr, "broker:   or give one on the command line: --turn-user <name> --turn-pass <secret>\n");
    return 2;
  }
  std::printf("broker: TURN accounts accepted: %zu\n", accounts.size());
  std::fflush(stdout);

  // ---- the usage recorder -------------------------------------------------
  // It writes into the same file as the accounts: a2_broker.db.
  std::string usage_error;
  if (!g_usage.start(opts.turn_db, opts.usage_days, &usage_error)) {
    std::fprintf(stderr, "broker: %s\n", usage_error.c_str());
    std::fprintf(stderr, "broker: the TURN usage is not recorded\n");
  } else {
    std::printf("broker: the TURN usage goes into %s (the details for %d day%s, "
                "the totals for good)\n",
                opts.turn_db.c_str(), opts.usage_days, opts.usage_days == 1 ? "" : "s");
    std::fflush(stdout);
  }

  // What this run is made of. It is written into the same book, so that
  // "a2_broker --usage" can tell how much the relay can take even when it
  // runs on another machine.
  g_usage.write_meta("peer_pairs", std::to_string(capacity.peer_pairs));
  g_usage.write_meta("max_allocations", std::to_string(capacity.allocations));
  g_usage.write_meta("quota_per_account", std::to_string(capacity.quota_per_account));
  g_usage.write_meta("relay_begin", std::to_string(capacity.pool_begin));
  g_usage.write_meta("relay_end", std::to_string(capacity.pool_end));
  g_usage.write_meta("pool_size", std::to_string(capacity.pool_size));
  g_usage.write_meta("broker_version", std::string("a2_broker ") + TEA_TUNNEL_VERSION);
  g_usage.write_meta("started_at", std::to_string(static_cast<long long>(std::time(nullptr))));

  g_relay_errors.capacity = capacity;
  g_relay_errors.recorder = &g_usage;

  if (!start_stun_turn(opts.stun_port, opts.realm, accounts, capacity.pool_begin,
                       capacity.pool_end, capacity, &g_usage)) {
    return 1;
  }

  TlsMaterial material;
  std::shared_ptr<TlsServer> tls_server;
  if (opts.use_tls) {
    std::string err;
    if (!load_or_make_certificate(opts.cert_names, &material)) return 1;
    if (!tea_tunnel::certificate_fingerprint(material.cert_pem, &material.fingerprint, &err)) {
      std::fprintf(stderr, "broker: %s\n", err.c_str());
      return 1;
    }
    tls_server = std::make_shared<TlsServer>();
    if (!tls_server->start(material, &err)) {
      std::fprintf(stderr, "broker: %s\n", err.c_str());
      return 1;
    }
    g_tls_server = tls_server;
  }

  std::shared_ptr<mqtt::Server> mqtt_server;
  if (opts.mqtt) {
    if (!opts.use_tls) {
      std::fprintf(stderr, "broker: --mqtt needs TLS (MQTT is never offered in the clear)\n");
      return 1;
    }
    mqtt_server = std::make_shared<mqtt::Server>();
    mqtt::Server::Options mqtt_options;
    mqtt_options.db_path = opts.turn_db;
    mqtt_options.broker_addr = opts.broker_addr;
    std::string mqtt_error;
    g_mqtt_server = mqtt_server;
    if (!mqtt_server->start(mqtt_options, &mqtt_error)) {
      std::fprintf(stderr, "broker: %s\n", mqtt_error.c_str());
      return 1;
    }
    std::printf("broker: mqtt on tcp/%u (shared with signalling, accounts in mqtt_accounts)\n",
                opts.signal_port);
    std::fflush(stdout);
  }

  int lfd = listen_tcp(opts.signal_port, opts.signal_bind);
  if (lfd < 0) {
    std::fprintf(stderr, "broker: cannot listen on tcp/%u\n", opts.signal_port);
    return 1;
  }

  // ---- what this broker can do --------------------------------------------
  std::printf("broker: capacity: %d peer pairs (%d allocations max, shared by all TURN accounts)\n",
              capacity.peer_pairs, capacity.allocations);
  if (opts.use_tls) {
    std::printf("broker: signalling on tcp/%u (TLS, bound to %s)\n", opts.signal_port,
                bind_description(opts.signal_bind).c_str());
    std::printf("broker: certificate fingerprint (sha256): %s\n", material.fingerprint.c_str());
    std::printf("broker: the client can pin it with --tls-pin %s\n", material.fingerprint.c_str());
    std::printf("broker: the certificate itself is in %s\n", material.cert_path.c_str());
  } else {
    std::printf("broker: signalling on tcp/%u (plain, bound to %s)\n", opts.signal_port,
                bind_description(opts.signal_bind).c_str());
  }
  std::fflush(stdout);

  // ---- the capacity snapshot ----------------------------------------------
  // One line every minute. It is the early warning: the operator sees the
  // pool filling up before the sessions start failing.
  std::thread([capacity]() {
    while (true) {
      std::this_thread::sleep_for(std::chrono::seconds(60));
      print_capacity_snapshot(capacity, &g_usage);
    }
  }).detach();

  // ---- the idle sweep -----------------------------------------------------
  // A half-open link - the peer lost power, the NAT mapping died, the laptop
  // slept - leaves a room that looks occupied: the next side is told "the peer
  // is here" and waits for an offer that never comes. TCP says nothing about it
  // (there is no data to time out, and nothing here sets SO_KEEPALIVE), so the
  // sidecars ping (see tunnel_sidecar.cpp) and this is the other half: a peer
  // that has said nothing for the timeout is dropped.
  //
  // Ten minutes by default, not one: a link that comes back inside that window
  // is still the same TCP connection, and dropping it means renegotiating the
  // tunnel - worse than waiting. Only peers that ping are swept: an older
  // sidecar has no keepalive to answer with, and it keeps the old behaviour.
  if (opts.peer_idle_timeout_s > 0) {
    const long long limit_ms = static_cast<long long>(opts.peer_idle_timeout_s) * 1000;
    long long tick_ms = limit_ms / 4;
    if (tick_ms < 1000) tick_ms = 1000;
    if (tick_ms > 30000) tick_ms = 30000;
    std::thread([limit_ms, tick_ms]() {
      while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(tick_ms));
        const long long now = now_ms();
        std::vector<std::shared_ptr<Peer> > gone;
        {
          std::lock_guard<std::mutex> lock(g_rooms_mu);
          for (std::map<std::string, std::vector<std::shared_ptr<Peer> > >::const_iterator room =
                   g_rooms.begin();
               room != g_rooms.end(); ++room) {
            for (size_t i = 0; i < room->second.size(); ++i) {
              const std::shared_ptr<Peer>& peer = room->second[i];
              if (!peer->alive || !peer->speaks_ping) continue;
              if (now - peer->last_rx_ms.load() > limit_ms) gone.push_back(peer);
            }
          }
        }
        for (size_t i = 0; i < gone.size(); ++i) {
          std::fprintf(stderr,
                       "broker: a peer in room %s has been silent for %llds - dropping it\n",
                       gone[i]->room.c_str(),
                       static_cast<long long>((now - gone[i]->last_rx_ms.load()) / 1000));
          gone[i]->alive = false;
          // Wakes the reader in peer_loop: it returns 0 and drop_peer() runs
          // there, so the room list is only ever changed by its owner.
          tea_net_shutdown_both(gone[i]->conn->fd);
        }
      }
    }).detach();
  }

  g_handshake_timeout_s = opts.handshake_timeout_s;

  while (true) {
    tea_socket_t fd = ::accept(lfd, nullptr, nullptr);
    if (fd == kTeaInvalidSocket) continue;
    tea_net_set_nodelay(fd);
    auto p = std::make_shared<Peer>();
    p->conn = std::make_shared<Connection>();
    p->conn->fd = fd;
    // The handshake and the first byte are read in the peer thread: the
    // accept loop must never stop accepting (a silent peer would take the
    // whole broker down with it).
    std::thread(peer_loop, p).detach();
  }
}
