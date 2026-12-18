// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_term.cpp -- the HTTP terminal that the tunnel can carry.
//
// The sidecar normally forwards bytes between the two ends of a tunnel. This
// file adds a service on the far end: a real shell (a PTY) with a small JSON
// API and a web page that drives it.
//
// The wire protocol does not change. The agent side still dials a TCP address
// when the peer opens a connection; in terminal mode that address is this
// service, so the browser on the operator's machine reaches it through the
// tunnel like any other HTTP service.
//
// The API mirrors the agent's /api/shell endpoints in shape, so the two are
// easy to tell apart in a log but easy to use in the same way.
#include "tunnel_term.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "log.h"
#include "shell.h"
#include "util.h"
#include "web_assets.h"

namespace tea_tunnel {

namespace {

using json = nlohmann::json;

/// The server-wide body limit for the ordinary (buffered) routes: the JSON
/// requests of the terminal API. The upload route has its own, much larger
/// limit and streams its body to disk, so it does not go through this number.
/// See tea::upload_max_bytes().
constexpr std::size_t kJsonPayloadLimit = 8u * 1024u * 1024u;

/// A shell nobody touched for an hour is closed: a forgotten browser tab must
/// not keep a process (and its memory) alive forever.
constexpr int kIdleMillis = 60 * 60 * 1000;

/// The longest a browser may wait for new output. Long enough to keep the
/// traffic quiet, short enough that a dead connection is noticed.
constexpr int kMaxWaitMillis = 30000;

/// The page and its scripts are compiled into the binary (there is no file to
/// read on a device). A build without them still serves the API, so the page
/// says what is missing instead of the tunnel failing to start.
const tea::WebAsset* find_asset(const std::string& name) {
  for (std::size_t i = 0; i < tea::kWebAssetCount; i++) {
    if (name == tea::kWebAssets[i].path) return &tea::kWebAssets[i];
  }
  return nullptr;
}

void send_json(httplib::Response& res, const json& body, int status = 200) {
  res.status = status;
  res.set_header("Access-Control-Allow-Origin", "*");
  res.set_header("Cache-Control", "no-store");
  res.set_content(tea::dump_json(body), "application/json; charset=utf-8");
}

void send_error(httplib::Response& res, int status, const std::string& code,
                const std::string& message) {
  json body = json::object();
  json error = json::object();
  error["code"] = code;
  error["message"] = message;
  body["error"] = error;
  send_json(res, body, status);
}

/// Read a request body as JSON. Returns false and answers 400 when it is not
/// JSON at all.
bool parse_json_body(const httplib::Request& req, json* out, httplib::Response& res) {
  try {
    *out = json::parse(req.body);
  } catch (const std::exception& e) {
    send_error(res, 400, "bad_request", std::string("not JSON: ") + e.what());
    return false;
  }
  return true;
}

std::string json_string(const json& body, const std::string& key) {
  if (!body.contains(key) || !body[key].is_string()) return "";
  return body[key].get<std::string>();
}

int json_int(const json& body, const std::string& key, int fallback) {
  if (!body.contains(key) || !body[key].is_number_integer()) return fallback;
  return body[key].get<int>();
}

/// The content type for a file the browser downloads. A fixed list instead of
/// sniffing: an unknown extension is served as opaque bytes, so a crafted file
/// cannot run script in the browser's origin.
std::string mime_for(const std::string& path) {
  const std::string ext = tea::path_extension(path);
  if (ext == ".png") return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".gif") return "image/gif";
  if (ext == ".webp") return "image/webp";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".pdf") return "application/pdf";
  if (ext == ".txt") return "text/plain; charset=utf-8";
  if (ext == ".md" || ext == ".markdown") return "text/markdown; charset=utf-8";
  return "application/octet-stream";
}

}  // namespace

// ---------------------------------------------------------------------------
// TerminalService
// ---------------------------------------------------------------------------

struct TerminalService::Impl {
  httplib::Server svr;
  tea::ShellRegistry shells;
  std::thread worker;
  std::atomic<bool> running{false};
  /// Where a new session starts. The shell has to live somewhere; the home
  /// directory is the one place that always exists and is writable.
  std::string base_dir;

  void install_routes();
  bool serve_asset(httplib::Response& res, const std::string& name);
};

bool TerminalService::Impl::serve_asset(httplib::Response& res, const std::string& name) {
  const tea::WebAsset* asset = find_asset(name);
  if (asset == nullptr) {
    send_error(res, 404, "not_found", "no such asset: " + name);
    return false;
  }
  res.set_content(std::string(asset->data, asset->size), asset->mime);
  res.set_header("Cache-Control", "no-store");
  return true;
}

void TerminalService::Impl::install_routes() {
  // ---- the page ----------------------------------------------------------
  svr.Get("/", [this](const httplib::Request&, httplib::Response& res) {
    serve_asset(res, "tunnel_terminal.html");
  });
  svr.Get("/term.js", [this](const httplib::Request&, httplib::Response& res) {
    serve_asset(res, "term.js");
  });
  svr.Get("/tunnel_terminal.js", [this](const httplib::Request&, httplib::Response& res) {
    serve_asset(res, "tunnel_terminal.js");
  });

  // ---- what this machine can do ------------------------------------------
  svr.Get("/api/term", [this](const httplib::Request&, httplib::Response& res) {
    const tea::ShellCapability cap = tea::shell_capability();
    json body = json::object();
    body["ok"] = true;
    body["available"] = cap.available;
    body["platform"] = cap.platform;
    body["backend"] = cap.backend;
    body["shell"] = cap.shell;
    body["reason"] = cap.reason;
    body["base_dir"] = base_dir;
    // The page refuses a too-big file before sending it; the number comes from
    // the same place the upload route enforces it (and from the same build).
    body["upload_max_bytes"] = static_cast<long long>(tea::upload_max_bytes());
    body["upload_max_text"] = tea::upload_max_text();
    body["upload_chunk_bytes"] = static_cast<long long>(tea::upload_chunk_bytes());
    send_json(res, body);
  });

  // ---- a new session ------------------------------------------------------
  svr.Post("/api/term/session", [this](const httplib::Request& req, httplib::Response& res) {
    json body;
    if (!parse_json_body(req, &body, res)) return;
    const int cols = json_int(body, "cols", 80);
    const int rows = json_int(body, "rows", 24);
    // A session may ask for a different directory, but only a real one: the
    // shell runs with the sidecar's rights anyway, so this is a convenience,
    // not a privilege.
    std::string cwd = base_dir;
    const std::string want = tea::trim(json_string(body, "cwd"));
    if (!want.empty()) {
      const std::string expanded = tea::expand_user(want);
      if (tea::path_is_dir(expanded)) {
        cwd = tea::path_absolute(expanded);
      } else {
        send_error(res, 400, "bad_request", "no such directory: " + want);
        return;
      }
    }
    std::string id;
    std::string err;
    if (!shells.create("", cwd, cols, rows, &id, &err)) {
      send_error(res, 400, "shell_unavailable", err);
      return;
    }
    std::shared_ptr<tea::ShellSession> session = shells.find(id);
    json out = json::object();
    out["ok"] = true;
    out["id"] = id;
    if (session) out["session"] = session->status_json();
    send_json(res, out);
  });

  svr.Get(R"(/api/term/session/([^/]+))",
           [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<tea::ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such session: " + id);
      return;
    }
    json out = json::object();
    out["ok"] = true;
    out["id"] = id;
    out["session"] = session->status_json();
    send_json(res, out);
  });

  // ---- the output, since a cursor ----------------------------------------
  // A browser asks for "what is new since byte N". When there is nothing new
  // the request waits a little, so an idle terminal costs no traffic at all.
  svr.Get(R"(/api/term/session/([^/]+)/output)",
           [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<tea::ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such session: " + id);
      return;
    }
    shells.reap(kIdleMillis);
    std::size_t cursor = 0;
    if (req.has_param("cursor")) {
      const std::string raw = req.get_param_value("cursor");
      try {
        cursor = static_cast<std::size_t>(std::stoull(raw));
      } catch (...) {
        cursor = 0;
      }
    }
    int wait_ms = 0;
    if (req.has_param("wait")) {
      const std::string raw = req.get_param_value("wait");
      try {
        wait_ms = std::stoi(raw);
      } catch (...) {
        wait_ms = 0;
      }
    }
    if (wait_ms < 0) wait_ms = 0;
    if (wait_ms > kMaxWaitMillis) wait_ms = kMaxWaitMillis;
    if (wait_ms > 0) session->wait_for_output(cursor, wait_ms);

    std::string data;
    std::size_t next = cursor;
    bool resync = false;
    session->read_since(cursor, &data, &next, &resync);
    json out = json::object();
    out["ok"] = true;
    out["id"] = id;
    out["data_b64"] = tea::base64_encode(data);
    out["cursor"] = static_cast<long long>(next);
    out["resync"] = resync;
    out["ended"] = session->ended();
    out["running"] = session->running();
    out["exit_code"] = session->exit_code();
    send_json(res, out);
  });

  // ---- what the user typed ------------------------------------------------
  svr.Post(R"(/api/term/session/([^/]+)/input)",
           [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<tea::ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such session: " + id);
      return;
    }
    json body;
    if (!parse_json_body(req, &body, res)) return;
    std::string data;
    const std::string b64 = json_string(body, "data_b64");
    if (!b64.empty()) {
      if (!tea::base64_decode(b64, &data)) {
        send_error(res, 400, "bad_request", "'data_b64' is not valid base64");
        return;
      }
    } else {
      data = json_string(body, "data");
    }
    std::string err;
    if (!session->write(data, &err)) {
      send_error(res, 409, "write_failed", err);
      return;
    }
    json out = json::object();
    out["ok"] = true;
    send_json(res, out);
  });

  // ---- the window changed size --------------------------------------------
  svr.Post(R"(/api/term/session/([^/]+)/resize)",
           [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<tea::ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such session: " + id);
      return;
    }
    json body;
    if (!parse_json_body(req, &body, res)) return;
    const int cols = json_int(body, "cols", 0);
    const int rows = json_int(body, "rows", 0);
    if (cols <= 0 || rows <= 0) {
      send_error(res, 400, "bad_request", "'cols' and 'rows' are required");
      return;
    }
    std::string err;
    if (!session->resize(cols, rows, &err)) {
      send_error(res, 409, "resize_failed", err);
      return;
    }
    json out = json::object();
    out["ok"] = true;
    send_json(res, out);
  });

  // ---- end the session ------------------------------------------------------
  // One handler for two routes: a browser that goes away can only say so with
  // a beacon (navigator.sendBeacon), and a beacon is always a POST. Without
  // the POST, every reload of the page leaves a shell on the far end behind,
  // and after eight reloads the terminal is out of sessions.
  auto close_session = [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    if (!shells.close(id)) {
      send_error(res, 404, "not_found", "no such session: " + id);
      return;
    }
    json out = json::object();
    out["ok"] = true;
    send_json(res, out);
  };
  svr.Delete(R"(/api/term/session/([^/]+))", close_session);
  svr.Post(R"(/api/term/session/([^/]+)/close)", close_session);

  // ---- files in and out ------------------------------------------------------
  // The upload lands in the session's directory, or in "dir" when the caller
  // names one. The name is reduced to its last component, so "../../etc/passwd"
  // cannot walk out.
  //
  // The body is streamed to disk (httplib's content-reader path), so a 100 MB
  // file crosses the tunnel without ever being held in this process's memory.
  // The route gets its own body limit; every other route keeps kJsonPayloadLimit.
  svr.Post(
      R"(/api/term/session/([^/]+)/upload)",
      [this](const httplib::Request& req, httplib::Response& res,
             const httplib::ContentReader& reader) {
        const std::string id = req.matches[1].str();
        std::shared_ptr<tea::ShellSession> session = shells.find(id);
        if (!session) {
          send_error(res, 404, "not_found", "no such session: " + id);
          return;
        }
        const std::size_t limit = tea::upload_max_bytes();
        // Too big is decided from the declared length, before the body
        // travels: telling the browser now is what makes 413 cheap. The error
        // status also makes httplib close the connection, so the unread body
        // cannot be taken for the next request.
        if (req.get_header_value_u64("Content-Length") > limit) {
          send_error(res, 413, "too_large",
                     "the file is larger than " + tea::upload_max_text() +
                         " (raise TEA_AGENT_UPLOAD_MB to allow more)");
          return;
        }
        std::string name = req.has_param("name") ? req.get_param_value("name") : "";
        name = tea::path_filename(name);
        if (name.empty() || name == "." || name == "..") {
          send_error(res, 400, "bad_request", "'name' is required");
          return;
        }
        std::string dir = session->cwd();
        if (dir.empty()) dir = base_dir;
        const std::string want = req.has_param("dir") ? tea::trim(req.get_param_value("dir")) : "";
        if (!want.empty()) {
          dir = tea::path_is_absolute(want) ? tea::path_absolute(want)
                                            : tea::path_absolute(tea::path_join(dir, want));
        }
        if (!tea::make_dirs(dir)) {
          send_error(res, 500, "io_error", "cannot create " + dir);
          return;
        }
        const std::string target = tea::path_join(dir, name);
        // The file appears under its final name only when the last byte is in:
        // what the terminal sees is always either the old file or a whole one.
        tea::AtomicFileWriter writer(target);
        std::string err;
        if (!writer.open(&err)) {
          send_error(res, 500, "io_error", "cannot write " + target + ": " + err);
          return;
        }
        const bool read_ok = reader([&writer](const char* data, std::size_t len) {
          return writer.write(data, len);
        });
        if (!read_ok) {
          writer.abort();
          // A plain disconnect (the tunnel dropped, the browser closed) still
          // deserves an answer; a limit hit is answered by httplib itself (it
          // clears the response body, so a JSON error here would be lost).
          if (res.status != 413) {
            send_error(res, 500, "io_error",
                       "the upload stopped before the whole file arrived");
          }
          return;
        }
        if (!writer.commit(&err)) {
          send_error(res, 500, "io_error", "cannot finish " + target + ": " + err);
          return;
        }
        const uint64_t bytes = writer.bytes();
        LOG_INFO("term: uploaded ", name, " (", tea::human_size(static_cast<long long>(bytes)),
                 ") to ", target);
        json out = json::object();
        out["ok"] = true;
        out["path"] = target;
        out["name"] = name;
        out["dir"] = dir;
        out["bytes"] = static_cast<long long>(bytes);
        send_json(res, out);
      },
      tea::upload_max_bytes());

  // Upload in pieces: the body is one piece of the file, `offset` says where
  // it starts and `total` is the size of the whole file. The answer carries
  // the number of bytes this machine really stored - the browser draws its
  // progress bar from that, not from what it wrote to its own socket (which
  // through the tunnel says nothing about what arrived here).
  svr.Post(
      R"(/api/term/session/([^/]+)/upload/chunk)",
      [this](const httplib::Request& req, httplib::Response& res,
             const httplib::ContentReader& reader) {
        const std::string id = req.matches[1].str();
        std::shared_ptr<tea::ShellSession> session = shells.find(id);
        if (!session) {
          send_error(res, 404, "not_found", "no such session: " + id);
          return;
        }
        const std::size_t limit = tea::upload_chunk_limit();
        if (req.get_header_value_u64("Content-Length") > limit) {
          send_error(res, 413, "too_large",
                     "one piece is larger than " + tea::human_size(limit));
          return;
        }
        std::string name = req.has_param("name") ? req.get_param_value("name") : "";
        name = tea::path_filename(name);
        if (name.empty() || name == "." || name == "..") {
          send_error(res, 400, "bad_request", "'name' is required");
          return;
        }
        const std::string upload_id =
            req.has_param("upload_id") ? req.get_param_value("upload_id") : "";
        uint64_t offset = 0;
        uint64_t total = 0;
        if (!req.has_param("offset") || !req.has_param("total") ||
            !tea::parse_uint64(req.get_param_value("offset"), &offset) ||
            !tea::parse_uint64(req.get_param_value("total"), &total)) {
          send_error(res, 400, "bad_request", "'offset' and 'total' must be whole numbers");
          return;
        }
        if (total > tea::upload_max_bytes()) {
          send_error(res, 413, "too_large",
                     "the file is larger than " + tea::upload_max_text() +
                         " (raise TEA_AGENT_UPLOAD_MB to allow more)");
          return;
        }
        std::string dir = session->cwd();
        if (dir.empty()) dir = base_dir;
        const std::string want = req.has_param("dir") ? tea::trim(req.get_param_value("dir")) : "";
        if (!want.empty()) {
          dir = tea::path_is_absolute(want) ? tea::path_absolute(want)
                                            : tea::path_absolute(tea::path_join(dir, want));
        }
        if (!tea::make_dirs(dir)) {
          send_error(res, 500, "io_error", "cannot create " + dir);
          return;
        }
        const std::string target = tea::path_join(dir, name);
        std::string piece;
        if (req.has_header("Content-Length")) {
          const uint64_t declared = req.get_header_value_u64("Content-Length");
          if (declared <= limit) piece.reserve(static_cast<std::size_t>(declared));
        }
        const bool read_ok = reader([&piece, limit](const char* data, std::size_t len) {
          if (piece.size() + len > limit) return false;
          piece.append(data, len);
          return true;
        });
        if (!read_ok) {
          if (res.status != 413) {
            send_error(res, 500, "io_error", "the piece stopped before it was whole");
          }
          return;
        }
        if (offset == 0) tea::upload_drop_stale_parts(dir, name, upload_id);
        tea::UploadState state;
        std::string err;
        const tea::UploadPieceStatus st = tea::upload_take_piece(
            target, upload_id, offset, total, piece.data(), piece.size(), &state, &err);
        if (st == tea::UploadPieceStatus::kInvalid) {
          send_error(res, 400, "bad_request", err.empty() ? "bad upload piece" : err);
          return;
        }
        if (st == tea::UploadPieceStatus::kIoError) {
          send_error(res, 500, "io_error", err.empty() ? "cannot write " + target : err);
          return;
        }
        json out = json::object();
        out["bytes"] = static_cast<long long>(state.bytes);
        out["total"] = static_cast<long long>(total);
        out["committed"] = state.committed;
        if (st == tea::UploadPieceStatus::kConflict) {
          json error = json::object();
          error["code"] = "upload_conflict";
          error["message"] = err.empty() ? "the piece does not follow what is stored" : err;
          out["error"] = error;
          send_json(res, out, 409);
          return;
        }
        if (state.committed) {
          tea::upload_drop_stale_parts(dir, name, upload_id);
          LOG_INFO("term: uploaded ", name,
                   " (", tea::human_size(static_cast<long long>(state.bytes)), ") to ", target);
        }
        out["ok"] = true;
        out["path"] = target;
        out["name"] = name;
        out["dir"] = dir;
        send_json(res, out);
      },
      tea::upload_chunk_limit());

  // The client gave up on an upload: throw its staging file away.
  svr.Post(R"(/api/term/session/([^/]+)/upload/cancel)",
           [this](const httplib::Request& req, httplib::Response& res) {
             const std::string id = req.matches[1].str();
             std::shared_ptr<tea::ShellSession> session = shells.find(id);
             if (!session) {
               send_error(res, 404, "not_found", "no such session: " + id);
               return;
             }
             std::string name = req.has_param("name") ? req.get_param_value("name") : "";
             name = tea::path_filename(name);
             if (name.empty() || name == "." || name == "..") {
               send_error(res, 400, "bad_request", "'name' is required");
               return;
             }
             const std::string upload_id =
                 req.has_param("upload_id") ? req.get_param_value("upload_id") : "";
             std::string dir = session->cwd();
             if (dir.empty()) dir = base_dir;
             const std::string want = req.has_param("dir") ? tea::trim(req.get_param_value("dir")) : "";
             if (!want.empty()) {
               dir = tea::path_is_absolute(want) ? tea::path_absolute(want)
                                                 : tea::path_absolute(tea::path_join(dir, want));
             }
             tea::upload_cancel(tea::path_join(dir, name), upload_id);
             json out = json::object();
             out["ok"] = true;
             send_json(res, out);
           });

  // The download: the file the path names, sent as an attachment. A relative
  // path is resolved against the session's directory.
  svr.Get(R"(/api/term/session/([^/]+)/file)",
          [this](const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<tea::ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such session: " + id);
      return;
    }
    const std::string raw = req.has_param("path") ? req.get_param_value("path") : "";
    if (raw.empty()) {
      send_error(res, 400, "bad_request", "'path' is required");
      return;
    }
    std::string base = session->cwd();
    if (base.empty()) base = base_dir;
    const std::string target =
        tea::path_is_absolute(raw) ? tea::path_absolute(raw)
                                    : tea::path_absolute(tea::path_join(base, raw));
    if (!tea::path_is_file(target)) {
      send_error(res, 404, "not_found",
                 tea::path_exists(target) ? "not a regular file" : "file not found: " + target);
      return;
    }
    // The file is streamed, not read into memory: a device may have a big log
    // file, and the tunnel is slow enough without copying it twice.
    auto file = std::make_shared<std::FILE*>(nullptr);
    *file = std::fopen(target.c_str(), "rb");
    if (*file == nullptr) {
      send_error(res, 500, "io_error", "cannot open " + target);
      return;
    }
    const std::string name = tea::path_filename(target);
    res.set_header("Content-Disposition",
                   "attachment; filename=\"" + tea::ascii_download_name(name) +
                       "\"; filename*=UTF-8''" + tea::rfc5987_name(name));
    res.set_header("Cache-Control", "no-store");
    res.set_header("Access-Control-Allow-Origin", "*");
    res.set_header("Access-Control-Expose-Headers", "Content-Disposition, Content-Length");
    res.set_content_provider(
        static_cast<size_t>(tea::file_size(target)), mime_for(target),
        [file](size_t offset, size_t length, httplib::DataSink& sink) {
          if (std::fseek(*file, static_cast<long>(offset), SEEK_SET) != 0) return false;
          const size_t want = length < 65536 ? length : 65536;
          std::vector<char> buf(want);
          const size_t got = std::fread(buf.data(), 1, want, *file);
          if (got == 0) {
            sink.done();               // the file ended earlier than promised
            return true;
          }
          if (!sink.write(buf.data(), got)) return false;
          if (got < want) sink.done();
          return true;
        },
        [file](bool) {
          // The response is done with the file (success or not).
          if (*file) {
            std::fclose(*file);
            *file = nullptr;
          }
        });
  });
}

TerminalService::TerminalService() : impl_(new Impl()) {}

TerminalService::~TerminalService() { stop(); }

bool TerminalService::available() {
  return tea::shell_capability().available;
}

bool TerminalService::start(std::string* err) {
  if (impl_->running.load()) return true;

  const tea::ShellCapability cap = tea::shell_capability();
  if (!cap.available) {
    if (err) {
      *err = cap.reason.empty() ? "this machine cannot run a shell" : cap.reason;
    }
    return false;
  }

  // The shell starts in the home directory: it is the one place that always
  // exists and is writable, on a device as much as on a desktop.
  impl_->base_dir = tea::home_dir();
  if (impl_->base_dir.empty() || !tea::path_is_dir(impl_->base_dir)) {
    impl_->base_dir = tea::path_absolute(".");
  }

  impl_->install_routes();
  impl_->svr.set_payload_max_length(kJsonPayloadLimit);
  // A browser may wait half a minute for new output, so the write timeout
  // has to be longer than that.
  impl_->svr.set_read_timeout(60, 0);
  impl_->svr.set_write_timeout(120, 0);
  impl_->svr.set_keep_alive_max_count(1024);

  // The service is reached through the tunnel, never directly: it listens on
  // the loopback only.
  const int port = impl_->svr.bind_to_any_port("127.0.0.1");
  if (port <= 0) {
    if (err) *err = "cannot listen on 127.0.0.1";
    return false;
  }
  port_ = static_cast<uint16_t>(port);
  impl_->running.store(true);
  impl_->worker = std::thread([this]() {
    impl_->svr.listen_after_bind();
    impl_->running.store(false);
  });
  return true;
}

void TerminalService::stop() {
  if (impl_ && impl_->running.load()) {
    impl_->svr.stop();
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->running.store(false);
  }
  if (impl_) impl_->shells.close_all();
  port_ = 0;
}

}  // namespace tea_tunnel
