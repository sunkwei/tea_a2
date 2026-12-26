// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// ws_client.h -- a minimal RFC 6455 client (text/binary frames over ws:// and wss://).
//
// Just enough for the FunASR 2pass websocket server: no extensions, no
// subprotocols, no compression. Client frames are masked (the RFC requires it),
// server frames are accepted masked or not, ping is answered with pong, close
// ends the read loop.
//
// wss:// goes through the same TlsStream as https:// (the peer's certificate
// is not verified - the FunASR server's certificate is self-signed and lives
// on the same machine).
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "tls.h"

namespace tea {

/// One websocket connection. Not thread-safe: one thread drives it.
class WsClient {
 public:
  WsClient();
  ~WsClient();
  WsClient(const WsClient&) = delete;
  WsClient& operator=(const WsClient&) = delete;

  /// TCP connect (and TLS handshake for wss://) and the HTTP upgrade.
  /// `timeout_ms` bounds each step. Returns false with `*err` set.
  bool connect(const std::string& url, int timeout_ms, std::string* err);

  bool send_text(const std::string& text, std::string* err);
  bool send_binary(const std::string& data, std::string* err);

  /// Wait up to `timeout_ms` for one complete data message.
  ///   1  a message arrived (`*payload` filled, `*binary` says which opcode)
  ///   0  timed out (nothing arrived)
  ///  -1  closed by the peer or failed (`*err` says which; empty = orderly close)
  int recv_message(std::string* payload, bool* binary, int timeout_ms, std::string* err);

  void close();
  bool is_open() const { return fd_ >= 0 || tls_ != nullptr; }

 private:
  bool send_frame(std::uint8_t opcode, const char* data, std::size_t len, std::string* err);
  /// Read whatever is available into rx_, waiting at most `timeout_ms`.
  /// 1 = bytes arrived, 0 = timed out, -1 = eof/error (err set unless orderly eof).
  int fill(int timeout_ms, std::string* err);
  bool write_all(const char* data, std::size_t len, int timeout_ms, std::string* err);

  std::intptr_t fd_ = -1;
  std::unique_ptr<TlsStream> tls_;
  std::string rx_;  // bytes received but not yet consumed
};

}  // namespace tea
