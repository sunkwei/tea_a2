// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "tls.h"

#include <cstdio>
#include <cstring>

#include "log.h"
#include "util.h"

#if defined(TEA_HAVE_MBEDTLS)
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/version.h>
#endif

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <errno.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

#include "net_compat.h"

namespace tea {

#if defined(TEA_HAVE_MBEDTLS)

namespace {

#ifdef _WIN32
using tls_socket_t = SOCKET;
int socket_last_error() { return WSAGetLastError(); }
bool socket_would_block(int e) { return e == WSAEWOULDBLOCK; }
bool socket_timed_out(int e) { return e == WSAETIMEDOUT; }
#else
using tls_socket_t = int;
int socket_last_error() { return errno; }
bool socket_would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINTR; }
bool socket_timed_out(int e) { return e == ETIMEDOUT; }
#endif

/// How long one wait inside the TLS layer may take before it looks at the
/// stop flag again. Short enough for the 中断 button, long enough that a
/// silent provider costs nothing.
constexpr int kWaitSliceMs = 200;

/// The handshake gets this long when the caller did not name a timeout.
constexpr int kDefaultHandshakeTimeoutMs = 30000;

std::string mbedtls_error_text(int code) {
  char buffer[256];
  std::memset(buffer, 0, sizeof(buffer));
  mbedtls_strerror(code, buffer, sizeof(buffer) - 1);
  std::string text = trim(buffer);
  if (text.empty()) {
    char hex[32];
    std::snprintf(hex, sizeof(hex), "error -0x%04x", -code);
    text = hex;
  }
  return text;
}

class MbedTlsStream : public TlsStream {
 public:
  explicit MbedTlsStream(tls_socket_t fd) : fd_(fd) {
    mbedtls_ssl_init(&ssl_);
    mbedtls_ssl_config_init(&conf_);
    mbedtls_ctr_drbg_init(&drbg_);
    mbedtls_entropy_init(&entropy_);
  }

  ~MbedTlsStream() {
    if (ready_) mbedtls_ssl_close_notify(&ssl_);
    mbedtls_ssl_free(&ssl_);
    mbedtls_ssl_config_free(&conf_);
    mbedtls_ctr_drbg_free(&drbg_);
    mbedtls_entropy_free(&entropy_);
  }

  void set_wait_policy(const std::atomic<bool>* cancel, int timeout_ms) override {
    cancel_ = cancel;
    timeout_ms_ = timeout_ms;
  }

  bool handshake(const std::string& host, std::string* err) {
    static const char* kPersonalisation = "tea_agent";
    int rc = mbedtls_ctr_drbg_seed(&drbg_, mbedtls_entropy_func, &entropy_,
                                   reinterpret_cast<const unsigned char*>(kPersonalisation),
                                   std::strlen(kPersonalisation));
    if (rc != 0) {
      *err = std::string("cannot seed the RNG: ") + mbedtls_error_text(rc);
      return false;
    }

    rc = mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) {
      *err = std::string("cannot initialise the TLS config: ") + mbedtls_error_text(rc);
      return false;
    }
    mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &drbg_);
    mbedtls_ssl_conf_min_version(&conf_, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
    // The peer's certificate is not checked. The broker's certificate is
    // self-signed and the providers are reached over whatever network the
    // machine sits on, so there is no root store that could say anything
    // useful about the other end. The session is encrypted; the other end is
    // not authenticated. set_hostname() below is still called: it is what
    // sends the SNI, and many servers pick the certificate by it.
    mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_NONE);

    rc = mbedtls_ssl_setup(&ssl_, &conf_);
    if (rc != 0) {
      *err = std::string("cannot set up the TLS context: ") + mbedtls_error_text(rc);
      return false;
    }
    mbedtls_ssl_set_hostname(&ssl_, host.c_str());
    mbedtls_ssl_set_bio(&ssl_, this, &MbedTlsStream::bio_send, &MbedTlsStream::bio_recv, nullptr);

    const int budget = timeout_ms_ > 0 ? timeout_ms_ : kDefaultHandshakeTimeoutMs;
    const int64_t deadline = now_ms() + budget;
    for (;;) {
      rc = mbedtls_ssl_handshake(&ssl_);
      if (rc == 0) break;
      if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
        if (cancelled()) {
          *err = "cancelled by user";
          return false;
        }
        if (now_ms() >= deadline) {
          *err = "TLS handshake timed out";
          return false;
        }
        wait_socket(rc == MBEDTLS_ERR_SSL_WANT_WRITE, slice_left(deadline));
        continue;
      }
      if (rc == MBEDTLS_ERR_SSL_TIMEOUT) {
        *err = "TLS handshake timed out";
        return false;
      }
      *err = std::string("TLS handshake with ") + host + " failed: " + mbedtls_error_text(rc);
      return false;
    }
    ready_ = true;

    return true;
  }

  int read(char* buffer, std::size_t capacity, std::string* err) {
    if (capacity == 0) return 0;
    const int64_t deadline = timeout_ms_ > 0 ? now_ms() + timeout_ms_ : 0;
    for (;;) {
      const int rc = mbedtls_ssl_read(&ssl_, reinterpret_cast<unsigned char*>(buffer), capacity);
      if (rc > 0) return rc;
      if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
      if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
        // mbedTLS asks for more bytes: the record is half here, or the socket
        // timed out on its own. Either way this is *not* a reason to call
        // mbedtls_ssl_read again straight away - doing that spin-waited
        // forever and swallowed both the read timeout and the stop flag.
        if (cancelled()) {
          *err = "cancelled by user";
          return -1;
        }
        if (deadline > 0 && now_ms() >= deadline) {
          *err = "TLS read timed out";
          return -1;
        }
        const int ready = wait_socket(rc == MBEDTLS_ERR_SSL_WANT_WRITE, slice_left(deadline));
        if (ready < 0) {
          *err = std::string("TLS read failed: ") + std::strerror(socket_last_error());
          return -1;
        }
        continue;
      }
      if (rc == MBEDTLS_ERR_SSL_TIMEOUT) {
        *err = "TLS read timed out";
        return -1;
      }
      *err = std::string("TLS read failed: ") + mbedtls_error_text(rc);
      return -1;
    }
  }

  bool write(const char* data, std::size_t length, std::string* err) {
    std::size_t written = 0;
    const int64_t deadline = timeout_ms_ > 0 ? now_ms() + timeout_ms_ : 0;
    while (written < length) {
      const int rc = mbedtls_ssl_write(&ssl_,
                                       reinterpret_cast<const unsigned char*>(data + written),
                                       length - written);
      if (rc > 0) {
        written += static_cast<std::size_t>(rc);
        continue;
      }
      if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
        if (cancelled()) {
          *err = "cancelled by user";
          return false;
        }
        if (deadline > 0 && now_ms() >= deadline) {
          *err = "TLS write timed out";
          return false;
        }
        const int ready = wait_socket(rc == MBEDTLS_ERR_SSL_WANT_WRITE, slice_left(deadline));
        if (ready < 0) {
          *err = std::string("TLS write failed: ") + std::strerror(socket_last_error());
          return false;
        }
        continue;
      }
      *err = std::string("TLS write failed: ") + mbedtls_error_text(rc);
      return false;
    }
    return true;
  }

  int wait_readable(int timeout_ms) {
    if (mbedtls_ssl_get_bytes_avail(&ssl_) > 0) return 1;
    return wait_socket(false, timeout_ms);
  }

  bool has_pending() const { return mbedtls_ssl_get_bytes_avail(&ssl_) > 0; }

  std::string description() const {
    const char* version = mbedtls_ssl_get_version(&ssl_);
    const char* suite = mbedtls_ssl_get_ciphersuite(&ssl_);
    std::string out = version ? version : "TLS";
    if (suite) {
      out += " / ";
      out += suite;
    }
    return out;
  }

 private:
  bool cancelled() const { return cancel_ != nullptr && cancel_->load(); }

  /// How long the next wait may take: the slice, or what is left of the
  /// caller's deadline when that is shorter.
  static int slice_left(int64_t deadline) {
    if (deadline <= 0) return kWaitSliceMs;
    const int64_t left = deadline - now_ms();
    if (left <= 0) return 0;
    return left < kWaitSliceMs ? static_cast<int>(left) : kWaitSliceMs;
  }

  /// Wait for the socket to become readable/writable.
  /// > 0 ready, 0 timed out, -1 error.
  int wait_socket(bool want_write, int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd_, &fds);
    timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
#ifdef _WIN32
    return ::select(0, want_write ? nullptr : &fds, want_write ? &fds : nullptr, nullptr, &tv);
#else
    return ::select(static_cast<int>(fd_) + 1, want_write ? nullptr : &fds,
                    want_write ? &fds : nullptr, nullptr, &tv);
#endif
  }

  static int bio_recv(void* ctx, unsigned char* buffer, std::size_t length) {
    MbedTlsStream* self = static_cast<MbedTlsStream*>(ctx);
    const int want = length > 0x7fffffff ? 0x7fffffff : static_cast<int>(length);
    const int n = ::recv(self->fd_, reinterpret_cast<char*>(buffer), want, 0);
    if (n >= 0) return n;
    const int e = socket_last_error();
    if (socket_would_block(e)) return MBEDTLS_ERR_SSL_WANT_READ;
    // A socket timeout is one expired slice, not the end of the read. The
    // caller sets a short SO_RCVTIMEO so the turn's stop flag is looked at
    // often, and the real deadline lives in set_wait_policy. Reporting TIMEOUT
    // here ended every read whose answer took longer than one slice - a
    // thinking provider then looked like "TLS read timed out" after 200 ms.
    if (socket_timed_out(e)) return MBEDTLS_ERR_SSL_WANT_READ;
    return MBEDTLS_ERR_NET_RECV_FAILED;
  }

  static int bio_send(void* ctx, const unsigned char* buffer, std::size_t length) {
    MbedTlsStream* self = static_cast<MbedTlsStream*>(ctx);
    const int want = length > 0x7fffffff ? 0x7fffffff : static_cast<int>(length);
    const int n = ::send(self->fd_, reinterpret_cast<const char*>(buffer), want,
                         TEA_SEND_FLAGS);
    if (n >= 0) return n;
    const int e = socket_last_error();
    if (socket_would_block(e)) return MBEDTLS_ERR_SSL_WANT_WRITE;
    // Same reasoning as bio_recv: an expired send slice is not a broken pipe.
    if (socket_timed_out(e)) return MBEDTLS_ERR_SSL_WANT_WRITE;
    return MBEDTLS_ERR_NET_SEND_FAILED;
  }

  tls_socket_t fd_;
  bool ready_ = false;
  mbedtls_ssl_context ssl_;
  mbedtls_ssl_config conf_;
  mbedtls_ctr_drbg_context drbg_;
  mbedtls_entropy_context entropy_;
  /// The turn's stop flag and how long one read may take (see
  /// TlsStream::set_wait_policy).
  const std::atomic<bool>* cancel_ = nullptr;
  int timeout_ms_ = 0;
};

}  // namespace

bool tls_available() { return true; }

std::string tls_backend_name() { return std::string("mbedtls-") + MBEDTLS_VERSION_STRING; }

std::unique_ptr<TlsStream> tls_wrap_socket(std::intptr_t socket_handle, std::string* err) {
  (void)err;  // failures are reported by handshake()
  return std::unique_ptr<TlsStream>(new MbedTlsStream(static_cast<tls_socket_t>(socket_handle)));
}

#else  // no TLS backend

bool tls_available() { return false; }
std::string tls_backend_name() { return "none"; }

std::unique_ptr<TlsStream> tls_wrap_socket(std::intptr_t, std::string* err) {
  if (err) {
    *err =
        "this build has no TLS backend; https:// is only available through WinHTTP on Windows or "
        "by rebuilding with 3rd/mbedtls present";
  }
  return std::unique_ptr<TlsStream>();
}

#endif

}  // namespace tea
