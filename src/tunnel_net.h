// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_net.h -- the few socket calls the tunnel needs, on both platforms.
//
// The tunnel binaries are built for Windows as well as for POSIX, so the
// socket code cannot just include <sys/socket.h>. This is the same idea as
// src/net_compat.h in the agent: one small header instead of #ifdefs all over
// the sources.
#pragma once

#ifdef _WIN32

#include <winsock2.h>
#include <ws2tcpip.h>
#include <ws2tcpip.h>

#include <cstring>

using tea_socket_t = SOCKET;
constexpr tea_socket_t kTeaInvalidSocket = INVALID_SOCKET;
// Windows has no MSG_NOSIGNAL (it has no SIGPIPE to block).
constexpr int kTeaNoSignal = 0;
// Half-close: Windows calls it SD_SEND, POSIX calls it SHUT_WR (the values
// are the same, but the names are not).
constexpr int kTeaShutdownSend = SD_SEND;
// Both directions. This is how another thread wakes a reader that is blocked in
// recv(): close() does not do it on POSIX, and on Windows closesocket() from a
// second thread is a race against the descriptor.
constexpr int kTeaShutdownBoth = SD_BOTH;

/// Bring up Winsock. Must be called once before any socket call.
inline int tea_net_init() {
  WSADATA data;
  return WSAStartup(MAKEWORD(2, 2), &data) == 0 ? 0 : -1;
}

inline void tea_net_close(tea_socket_t s) { ::closesocket(s); }

inline int tea_net_errno() { return WSAGetLastError(); }

inline int tea_net_set_nodelay(tea_socket_t s) {
  int one = 1;
  return ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one),
                       sizeof(one));
}

/// Would this error mean "try again later"?
inline bool tea_net_would_block(int err) {
  return err == WSAEWOULDBLOCK;
}

/// Would this error mean "a signal cut the call short"?
///
/// A read or write that a signal interrupted has to be tried again: the
/// data is not lost, the call just stopped half way. Windows reports it as
/// WSAEINTR, POSIX as EINTR.
inline bool tea_net_interrupted(int err) {
  return err == WSAEINTR;
}

/// Send bytes. Returns the number sent or -1.
inline int tea_net_send(tea_socket_t s, const void* data, std::size_t len) {
  return ::send(s, static_cast<const char*>(data), static_cast<int>(len), 0);
}

/// Receive bytes. Returns the number read, 0 at end of stream, or -1.
inline int tea_net_recv(tea_socket_t s, void* data, std::size_t len) {
  return ::recv(s, static_cast<char*>(data), static_cast<int>(len), 0);
}

#else

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

using tea_socket_t = int;
constexpr tea_socket_t kTeaInvalidSocket = -1;
constexpr int kTeaNoSignal = MSG_NOSIGNAL;
// Half-close: POSIX calls SD_SEND SHUT_WR.
constexpr int kTeaShutdownSend = SHUT_WR;
// Both directions: wakes a reader blocked in recv() in another thread.
constexpr int kTeaShutdownBoth = SHUT_RDWR;

inline int tea_net_init() { return 0; }

inline void tea_net_close(tea_socket_t s) { ::close(s); }

inline int tea_net_errno() { return errno; }

inline int tea_net_set_nodelay(tea_socket_t s) {
  int one = 1;
  return ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

/// Would this error mean "try again later"?
inline bool tea_net_would_block(int err) {
  return err == EAGAIN || err == EWOULDBLOCK || err == EINTR;
}

/// Would this error mean "a signal cut the call short"?
///
/// A read or write that a signal interrupted has to be tried again: the
/// data is not lost, the call just stopped half way.
inline bool tea_net_interrupted(int err) {
  return err == EINTR;
}

/// Send bytes. Returns the number sent or -1.
inline int tea_net_send(tea_socket_t s, const void* data, std::size_t len) {
  return static_cast<int>(::send(s, data, len, kTeaNoSignal));
}

/// Receive bytes. Returns the number read, 0 at end of stream, or -1.
inline int tea_net_recv(tea_socket_t s, void* data, std::size_t len) {
  return static_cast<int>(::recv(s, data, len, 0));
}


#endif

/// Write every byte, even if the socket takes them in pieces.
///
/// A socket may accept less than it was given: the buffer was full, or a
/// signal cut the call short after it had already moved some bytes. The
/// rest has to go too - a stream that silently drops bytes in the middle
/// hands the far end a file that stops in the wrong place, and nothing
/// says so. Returns false when the socket gave up for good.
inline bool tea_net_send_all(tea_socket_t s, const void* data, std::size_t len) {
  const char* p = static_cast<const char*>(data);
  std::size_t left = len;
  while (left > 0) {
    const int n = tea_net_send(s, p, left);
    if (n > 0) {
      p += n;
      left -= static_cast<std::size_t>(n);
      continue;
    }
    // A signal cut the call short: the bytes are not lost, the call just
    // stopped half way. Try again.
    if (n < 0 && tea_net_interrupted(tea_net_errno())) continue;
    return false;
  }
  return true;
}

/// Shut down the writing side only: the reader drains what is still in the
/// buffer and then sees the end of the stream.
inline int tea_net_shutdown_send(tea_socket_t s) {
  return ::shutdown(s, kTeaShutdownSend);
}

/// Shut both directions down: a reader that is blocked in recv() in another
/// thread returns right away. Closing the descriptor alone does not wake it on
/// POSIX, and on Windows it races against that reader.
inline int tea_net_shutdown_both(tea_socket_t s) {
  return ::shutdown(s, kTeaShutdownBoth);
}

/// The last socket error, as a message.
inline std::string tea_net_error_text() {
  return std::to_string(tea_net_errno());
}

/// 0 clears the timeout (a blocking read again).
inline void tea_net_set_recv_timeout(tea_socket_t s, int ms) {
#ifdef _WIN32
  DWORD tv = static_cast<DWORD>(ms);
  ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
  timeval tv;
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}
