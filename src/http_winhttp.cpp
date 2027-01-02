// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// http_winhttp.cpp -- Windows backend built on WinHTTP (schannel).
//
// Used for every https:// request and, when forced with --http-engine winhttp,
// for plain http:// as well. Because the same code path serves both schemes,
// the TLS path can be exercised end to end against a local http:// server.
#include "http.h"

#ifdef _WIN32

#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "log.h"
#include "util.h"
#include "version.h"

namespace tea {
namespace {

struct HandleCloser {
  void operator()(HINTERNET h) const {
    if (h) WinHttpCloseHandle(h);
  }
};
using WinHttpHandle = std::unique_ptr<void, HandleCloser>;

std::string last_error_text(const char* what) {
  const DWORD code = GetLastError();
  char buffer[512];
  std::snprintf(buffer, sizeof(buffer), "%s failed (WinHTTP error %lu)", what,
                static_cast<unsigned long>(code));
  return buffer;
}

}  // namespace

namespace {

/// True when the turn was stopped (see HttpRequest::cancel).
bool winhttp_cancelled(const HttpRequest& req) {
  return req.cancel != nullptr && req.cancel->load();
}

/// True when the wait ended because the receive timeout really expired.
bool winhttp_read_timed_out(DWORD code) { return code == ERROR_WINHTTP_TIMEOUT; }

}  // namespace

namespace {

/// One request, without following redirects. With `may_redirect` set, an
/// answer that is a redirect to be followed puts the next URL into
/// `next_url`, and its body is drained instead of being streamed to
/// `on_chunk` (the caller's stream belongs to the final answer).
HttpResponse perform_once(const HttpRequest& req, const HttpChunkCallback& on_chunk,
                          bool may_redirect, std::string* next_url) {
  HttpResponse res;
  res.effective_url = req.url;
  const int64_t started = now_ms();
  // The receive timeout is the caller's read timeout - one real wait, not a
  // slice. The stop flag is honoured by the watcher installed below: opening
  // the handle from a second thread is the only supported interruption.
  const int receive_timeout = req.read_timeout_ms > 0 ? req.read_timeout_ms : 600000;

  const ParsedUrl url = parse_url(req.url);
  if (!url.valid) {
    res.error = url.error;
    return res;
  }

  std::string proxy;
  {
    const char* env = std::getenv(url.is_https() ? "HTTPS_PROXY" : "HTTP_PROXY");
    if (!env || !*env) env = std::getenv(url.is_https() ? "https_proxy" : "http_proxy");
    if (env && *env) proxy = env;
  }

  // A proxy value that still contains the scheme has to be split by hand. The
  // proxy port is not passed to WinHttpConnect: with a named proxy, WinHTTP
  // connects to the target host through the proxy itself.
  std::wstring proxy_host;
  if (!proxy.empty()) {
    std::string p = proxy;
    const std::size_t scheme = p.find("://");
    if (scheme != std::string::npos) p = p.substr(scheme + 3);
    const std::size_t at = p.find('@');
    if (at != std::string::npos) p = p.substr(at + 1);
    const std::size_t colon = p.rfind(':');
    proxy_host = utf8_to_wide(colon == std::string::npos ? p : p.substr(0, colon));
  }

  const std::wstring host = utf8_to_wide(url.host);
  const std::wstring path = utf8_to_wide(url.request_target());
  const std::wstring method = utf8_to_wide(req.method);

  const DWORD access_type =
      proxy_host.empty() ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_NAMED_PROXY;
  LPCWSTR proxy_name = proxy_host.empty() ? nullptr : proxy_host.c_str();
  LPCWSTR proxy_bypass = nullptr;

  // The User-Agent carries the version; WinHttpOpen wants a LPCWSTR, so keep the
  // wide string alive in a named variable (a temporary std::wstring does not
  // convert to a pointer).
  const std::wstring agent_name = L"tea_agent/" + utf8_to_wide(std::string(tea::version_string()));
  WinHttpHandle session(WinHttpOpen(agent_name.c_str(), access_type, proxy_name, proxy_bypass, 0));
  if (!session) {
    res.error = last_error_text("WinHttpOpen");
    return res;
  }
  {
    const int connect_timeout = req.connect_timeout_ms > 0 ? req.connect_timeout_ms : 30000;
    WinHttpSetTimeouts(session.get(), connect_timeout, connect_timeout, connect_timeout,
                       receive_timeout);
  }

  WinHttpHandle connect(WinHttpConnect(session.get(), host.c_str(),
                                       static_cast<INTERNET_PORT>(url.port), 0));
  if (!connect) {
    res.error = last_error_text("WinHttpConnect");
    return res;
  }

  DWORD flags = url.is_https() ? WINHTTP_FLAG_SECURE : 0;
  WinHttpHandle request(WinHttpOpenRequest(connect.get(), method.c_str(), path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           flags));
  if (!request) {
    res.error = last_error_text("WinHttpOpenRequest");
    return res;
  }

  // The handle is owned by hand from here on: the watcher below may have to
  // close it while a call is pending.
  HINTERNET const handle = request.release();
  std::mutex handle_mu;
  bool handle_open = true;
  std::function<void()> close_handle = [&handle_mu, &handle_open, handle]() {
    std::lock_guard<std::mutex> lock(handle_mu);
    if (handle_open) {
      handle_open = false;
      WinHttpCloseHandle(handle);
    }
  };
  struct HandleGuard {
    std::function<void()>& close;
    ~HandleGuard() { close(); }
  } handle_guard{close_handle};

  // WinHTTP waits *inside* the API, so the stop flag cannot be read here. The
  // documented interruption is closing the request handle from another thread:
  // the pending call then returns ERROR_WINHTTP_OPERATION_CANCELLED and nothing
  // else is disturbed.
  //
  // (1.10.4 tried a 1 second receive timeout for the same effect. That is not a
  // slice: an expired receive timeout resets the connection, so the call said
  // 12017 and the next one 12019 - the request was dead. Every provider that
  // took more than a second to answer failed that way, with no status line,
  // which the UI showed as "request failed (HTTP 0)".)
  std::atomic<bool> watcher_run{true};
  std::thread watcher;
  if (req.cancel != nullptr) {
    const std::atomic<bool>* cancel = req.cancel;
    watcher = std::thread([cancel, &watcher_run, &close_handle]() {
      while (watcher_run.load()) {
        if (cancel->load()) {
          close_handle();
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    });
  }
  // Declared after handle_guard, so it joins (and stops touching the handle)
  // before the handle is closed.
  struct WatcherGuard {
    std::atomic<bool>& run;
    std::thread& thread;
    ~WatcherGuard() {
      run.store(false);
      if (thread.joinable()) thread.join();
    }
  } watcher_guard{watcher_run, watcher};

  // The peer's certificate is not checked: the connection is encrypted, but
  // the other end is not authenticated. WinHTTP checks the certificate against
  // the Windows certificate store by default, so the checks have to be turned
  // off explicitly - otherwise this path would still verify while the bundled
  // TLS backend does not.
  {
    DWORD security_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                           SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                           SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                           SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
    WinHttpSetOption(handle, WINHTTP_OPTION_SECURITY_FLAGS, &security_flags,
                     sizeof(security_flags));
  }

  // WinHTTP follows redirects by itself (its default policy) and would hand the
  // final answer back under the original URL. This backend follows them itself,
  // in http_perform_winhttp() below and like the socket backend does, so that
  // `effective_url` names the URL that really answered and the hop limit is
  // ours.
#ifndef WINHTTP_OPTION_REDIRECT_POLICY
#define WINHTTP_OPTION_REDIRECT_POLICY 88
#endif
#ifndef WINHTTP_REDIRECT_POLICY_NEVER
#define WINHTTP_REDIRECT_POLICY_NEVER 0
#endif
  {
    DWORD policy = WINHTTP_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(handle, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
  }

  // Do not let WinHTTP negotiate gzip/deflate: we do not decompress. WinHTTP
  // leaves compression off by default, so this is a belt-and-braces extra that
  // is only available with the newer SDK headers.
#ifdef WINHTTP_DECOMPRESSION_FLAG_NONE
  {
    DWORD decompression = WINHTTP_DECOMPRESSION_FLAG_NONE;
    WinHttpSetOption(handle, WINHTTP_OPTION_DECOMPRESSION, &decompression,
                     sizeof(decompression));
  }
#endif

  std::wstring headers;
  bool has_content_type = false;
  bool has_user_agent = false;
  for (std::size_t i = 0; i < req.headers.size(); ++i) {
    const std::string lname = to_lower(req.headers[i].name);
    if (lname == "content-length" || lname == "host" || lname == "connection") continue;
    if (lname == "content-type") has_content_type = true;
    if (lname == "user-agent") has_user_agent = true;
    headers += utf8_to_wide(req.headers[i].name + ": " + req.headers[i].value + "\r\n");
  }
  if (!has_user_agent) {
    // Gateways such as opencode.ai ask clients to identify themselves rather
    // than look like a generic HTTP library, so never fall back to the WinHTTP
    // default.
    headers = utf8_to_wide(std::string("User-Agent: tea_agent/") + std::string(tea::version_string()) +
                           "\r\n") +
              headers;
  }
  if (!req.body.empty() && !has_content_type) {
    headers += utf8_to_wide("Content-Type: " + req.content_type + "\r\n");
  }

  const DWORD body_length = static_cast<DWORD>(req.body.size());
  LPVOID body_ptr = req.body.empty() ? WINHTTP_NO_REQUEST_DATA
                                     : const_cast<char*>(req.body.data());

  if (!WinHttpSendRequest(handle,
                          headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                          headers.empty() ? 0 : static_cast<DWORD>(headers.size()), body_ptr,
                          body_length, body_length, 0)) {
    res.error = last_error_text("WinHttpSendRequest");
    return res;
  }
  if (!WinHttpReceiveResponse(handle, nullptr)) {
    const DWORD code = GetLastError();
    if (winhttp_cancelled(req) || code == ERROR_WINHTTP_OPERATION_CANCELLED) {
      res.aborted = true;
      res.error = "cancelled by user";
      return res;
    }
    if (winhttp_read_timed_out(code)) {
      res.error = "read timed out after " + std::to_string(req.read_timeout_ms) + "ms";
      return res;
    }
    res.error = last_error_text("WinHttpReceiveResponse");
    return res;
  }

  {
    DWORD status = 0;
    DWORD size = sizeof(status);
    if (WinHttpQueryHeaders(handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) {
      res.status = static_cast<int>(status);
      res.ok = true;
    }
  }
  {
    DWORD size = 0;
    WinHttpQueryHeaders(handle, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                        WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size, WINHTTP_NO_HEADER_INDEX);
    if (size > 0) {
      std::wstring raw(size / sizeof(wchar_t), L'\0');
      if (WinHttpQueryHeaders(handle, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                              WINHTTP_HEADER_NAME_BY_INDEX, &raw[0], &size,
                              WINHTTP_NO_HEADER_INDEX)) {
        while (!raw.empty() && raw.back() == L'\0') raw.pop_back();
        const std::vector<std::string> lines = split_lines(wide_to_utf8(raw));
        for (std::size_t i = 1; i < lines.size(); ++i) {
          const std::size_t colon = lines[i].find(':');
          if (colon == std::string::npos) continue;
          HttpHeader h;
          h.name = trim(lines[i].substr(0, colon));
          h.value = trim(lines[i].substr(colon + 1));
          if (!h.name.empty()) res.headers.push_back(h);
        }
      }
    }
  }

  // A redirect that is to be followed (see http_perform_winhttp below).
  bool redirect = false;
  if (may_redirect && req.follow_redirects && res.ok &&
      (res.status == 301 || res.status == 302 || res.status == 303 || res.status == 307 ||
       res.status == 308)) {
    const std::string location = res.header("location");
    if (!location.empty()) {
      *next_url = resolve_redirect_url(url, location);
      redirect = !next_url->empty();
    }
  }

  bool aborted = false;
  for (;;) {
    if (winhttp_cancelled(req)) {
      aborted = true;
      res.aborted = true;
      res.error = "cancelled by user";
      break;
    }
    DWORD available = 0;
    if (!WinHttpQueryDataAvailable(handle, &available)) {
      const DWORD code = GetLastError();
      if (winhttp_cancelled(req) || code == ERROR_WINHTTP_OPERATION_CANCELLED) {
        aborted = true;
        res.aborted = true;
        res.error = "cancelled by user";
        break;
      }
      if (winhttp_read_timed_out(code)) {
        res.error = "read timed out after " + std::to_string(req.read_timeout_ms) + "ms";
        break;
      }
      res.error = last_error_text("WinHttpQueryDataAvailable");
      break;
    }
    if (available == 0) break;

    std::string buffer;
    buffer.resize(available);
    DWORD read = 0;
    if (!WinHttpReadData(handle, &buffer[0], available, &read)) {
      res.error = last_error_text("WinHttpReadData");
      break;
    }
    if (read == 0) break;
    buffer.resize(read);

    if (req.body_limit == 0 || res.body.size() < req.body_limit) {
      const std::size_t room =
          req.body_limit == 0 ? read : (req.body_limit - res.body.size());
      res.body.append(buffer.data(), read < room ? read : room);
    }
    if (on_chunk && !redirect && !on_chunk(buffer.data(), buffer.size())) {
      aborted = true;
      res.aborted = true;
      break;
    }
  }

  res.aborted = res.aborted || aborted;
  res.elapsed_ms = now_ms() - started;
  LOG_DEBUG("winhttp: ", req.method, " ", req.url, " -> ", res.status, " in ", res.elapsed_ms,
            "ms bytes=", res.body.size());
  return res;
}

}  // namespace

HttpResponse http_perform_winhttp(const HttpRequest& req, const HttpChunkCallback& on_chunk) {
  // The same rules as the socket backend (http_perform_socket): at most five
  // hops, and a 303 - or a 301/302 on a POST - becomes a GET without a body.
  HttpRequest current = req;
  const int64_t start = now_ms();
  HttpResponse res;
  for (int hop = 0; hop <= 5; ++hop) {
    std::string next;
    res = perform_once(current, on_chunk, hop < 5, &next);
    if (next.empty()) break;
    LOG_DEBUG("winhttp: redirect ", res.status, " -> ", next);
    current.url = next;
    if (res.status == 303 ||
        ((res.status == 301 || res.status == 302) && current.method == "POST")) {
      current.method = "GET";
      current.body.clear();
    }
  }
  res.elapsed_ms = now_ms() - start;
  return res;
}

}  // namespace tea

#endif  // _WIN32
