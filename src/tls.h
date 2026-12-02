// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tls.h -- minimal client-side TLS stream.
//
// A backend is compiled in only when a TLS library is available (currently
// mbedTLS, vendored under 3rd/mbedtls). On Windows the WinHTTP backend is an
// alternative that goes through the OS TLS stack.
//
// The peer's certificate is **not** verified: the stream is encrypted, but
// the other end is not authenticated. The broker's certificate is self-signed
// and the providers are reached over whatever network the machine happens to
// be on, so there is no root store to check the peer against.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace tea {

class TlsStream {
 public:
  virtual ~TlsStream() {}
  virtual bool handshake(const std::string& host, std::string* err) = 0;
  /// > 0 bytes read, 0 = clean end of stream, -1 = error (err is set).
  virtual int read(char* buffer, std::size_t capacity, std::string* err) = 0;
  virtual bool write(const char* data, std::size_t length, std::string* err) = 0;
  /// Wait until the stream has something to read, or the timeout passes.
  ///
  /// > 0 readable, 0 timed out, -1 not supported by this backend. read() on a
  /// blocking stream never returns on a keepalive tick, so a caller that has
  /// to do work on a timer (MQTT ping, heartbeat) uses this first.
  virtual int wait_readable(int timeout_ms) {
    (void)timeout_ms;
    return -1;
  }
  /// Bytes already buffered inside the TLS layer (read() would return without
  /// touching the socket). A caller that polls with wait_readable() has to ask
  /// this first, or it can sleep while a whole record is sitting in memory.
  virtual bool has_pending() const { return false; }

  /// How the stream waits for the peer while it reads.
  ///
  /// `cancel` is the turn's stop flag (null when nothing can stop this
  /// transfer) and `timeout_ms` bounds one read or handshake (0 = no bound).
  ///
  /// This has to live in the TLS layer, not only in its caller: when the peer
  /// has sent half a record, the bytes already read are inside mbedTLS, and
  /// the rest is fetched by a `recv` this layer makes itself. Without a bound
  /// and a flag to look at, that loop never came back - `read()` spin-waited
  /// on `MBEDTLS_ERR_SSL_WANT_READ` forever, so the stop button did nothing
  /// and the read timeout was never reached.
  virtual void set_wait_policy(const std::atomic<bool>* cancel, int timeout_ms) {
    (void)cancel;
    (void)timeout_ms;
  }

  virtual std::string description() const = 0;
};

/// True when this binary was built with a TLS backend.
bool tls_available();
std::string tls_backend_name();

/// Wrap an already-connected TCP socket. `socket_handle` is passed as an
/// integer so this header stays free of platform socket types.
std::unique_ptr<TlsStream> tls_wrap_socket(std::intptr_t socket_handle, std::string* err);

}  // namespace tea
