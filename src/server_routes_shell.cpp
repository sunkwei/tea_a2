// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_routes_shell.cpp -- the terminal: a real shell on this machine.
#include "server_internal.h"

namespace tea {
void ApiServer::Impl::install_shell_routes(httplib::Server& svr) {
  // ---- shell (a real terminal on this machine) ---------------------------
  //
  // No model and no agent are involved: the browser drives a shell (bash on
  // Linux, PowerShell on Windows) that runs on this device. The output is
  // read with a cursor, so a browser that reloads - or opens the page on
  // another machine - picks up where it left off.
  svr.Get("/api/shell", [this](const httplib::Request& req , httplib::Response& res) {
    handle_shell_shell(req, res);
  });

  svr.Get("/api/shell/sessions", [this](const httplib::Request& req , httplib::Response& res) {
    handle_shell_sessions(req, res);
  });

  svr.Post("/api/shell/session", [this](const httplib::Request& req, httplib::Response& res) {
            handle_shell_session(req, res);
  });

  svr.Get(R"(/api/shell/session/([^/]+))",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_shell_root(req, res);
  });

  // What the user typed. `data` is plain text (the browser sends the keys it
  // got, control characters included); `data_b64` is the same thing for a
  // client that has raw bytes.
  svr.Post(R"(/api/shell/session/([^/]+)/input)",
           [this](const httplib::Request& req, httplib::Response& res) {
            handle_shell_root_2(req, res);
  });

  // The output, as bytes since `cursor`. `wait` makes the request block until
  // there is something to read (or the timeout expires), so an idle terminal
  // costs no traffic at all.
  svr.Get(R"(/api/shell/session/([^/]+)/output)",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_shell_root_3(req, res);
  });

  svr.Post(R"(/api/shell/session/([^/]+)/resize)",
           [this](const httplib::Request& req, httplib::Response& res) {
            handle_shell_root_4(req, res);
  });

  svr.Delete(R"(/api/shell/session/([^/]+))",
             [this](const httplib::Request& req, httplib::Response& res) {
            handle_shell_root_5(req, res);
  });

  // The same thing, but as a POST: a browser that goes away can only say so
  // with a beacon (navigator.sendBeacon), and a beacon is always a POST.
  // Without this, every reload of the page leaves a shell behind, and after
  // eight reloads the terminal says "too many shell sessions are open".
  svr.Post(R"(/api/shell/session/([^/]+)/close)",
           [this](const httplib::Request& req, httplib::Response& res) {
            handle_shell_root_6(req, res);
  });

  // ---- files to and from the terminal -----------------------------------
  //
  // Upload: the body is the file, the name is in the query. It lands in the
  // session's directory (the one the shell started in), or in `dir` when the
  // caller names one (absolute, or relative to that directory). The name is
  // reduced to its last component, so "../../etc/passwd" cannot walk out.
  //
  // It goes through httplib's content-reader path on purpose: the body is
  // streamed to disk chunk by chunk, so a 100 MB file costs a 16 KB buffer and
  // not 100 MB of RAM. The `Post(pattern, handler, limit)` overload gives this
  // one route its own body limit; every other route keeps the server-wide
  // in-memory cap.
  svr.Post(
      R"(/api/shell/session/([^/]+)/upload)",
      [this](const httplib::Request& req, httplib::Response& res,
             const httplib::ContentReader& reader) {
        const std::string id = req.matches[1].str();
        std::shared_ptr<ShellSession> session = shells.find(id);
        if (!session) {
          send_error(res, 404, "not_found", "no such shell session: " + id);
          return;
        }
        const std::size_t limit = upload_max_bytes();
        // Refuse a too-big file before its body is sent: the browser knows the
        // size, so telling it now saves a transfer that can only end in 413.
        // A 4xx answer closes the connection (httplib does that for every
        // error status), so the unread body cannot be mistaken for the next
        // request on a kept-alive socket.
        if (req.get_header_value_u64("Content-Length") > limit) {
          send_error(res, 413, "too_large",
                     "the file is larger than " + upload_max_text() +
                         " (raise TEA_AGENT_UPLOAD_MB to allow more)");
          return;
        }
        std::string name = req.has_param("name") ? req.get_param_value("name") : "";
        name = path_filename(name);
        if (name.empty() || name == "." || name == "..") {
          send_error(res, 400, "bad_request", "'name' is required");
          return;
        }
        std::string dir = session->cwd();
        if (dir.empty()) dir = path_absolute(".");
        const std::string want = req.has_param("dir") ? trim(req.get_param_value("dir")) : "";
        if (!want.empty()) {
          dir =
              path_is_absolute(want) ? path_absolute(want) : path_absolute(path_join(dir, want));
        }
        if (!make_dirs(dir)) {
          send_error(res, 500, "io_error", "cannot create " + dir);
          return;
        }
        const std::string target = path_join(dir, name);
        // The file appears under its final name only when the last byte is in:
        // a reader (another turn, the shell, a human) never sees a half file.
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
          // The body stopped early: either the client went away, the disk gave
          // up, or the route limit was hit (httplib answers 413 itself then and
          // clears whatever we put in the response, so setting one here would
          // be pointless - but a JSON error for a plain disconnect still is).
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
        LOG_INFO("shell: uploaded ", name, " (", human_size(static_cast<long long>(bytes)),
                 ") to ", target);
        nlohmann::json j = nlohmann::json::object();
        j["ok"] = true;
        j["path"] = target;
        j["name"] = name;
        j["dir"] = dir;
        j["bytes"] = static_cast<long long>(bytes);
        send_json(res, j);
      },
      upload_max_bytes());

  // Download: the file the path names, sent as an attachment. A relative path
  // is resolved against the session's directory. The shell sees the whole
  // machine, so the download does too - it is the same privilege the session
  // already has.
  svr.Get(R"(/api/shell/session/([^/]+)/file)",
          [this](const httplib::Request& req, httplib::Response& res) {
            handle_shell_root_7(req, res);
  });

}

void ApiServer::Impl::handle_shell_session(const httplib::Request& req, httplib::Response& res) {
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    const std::string shell = json_string(body, "shell");
    int cols = 80;
    int rows = 24;
    if (body.contains("cols") && body["cols"].is_number_integer()) {
      cols = body["cols"].get<int>();
    }
    if (body.contains("rows") && body["rows"].is_number_integer()) {
      rows = body["rows"].get<int>();
    }
    // The shell starts in the workspace the browser is looking at, so "ls"
    // means the project and not the server's own directory.
    std::string cwd;
    const std::string workspace_id = json_string(body, "workspace_id");
    if (!workspace_id.empty()) {
      WorkspaceEntry copy;
      bool found = false;
      {
        std::lock_guard<std::mutex> lock(mu);
        const WorkspaceEntry* entry = registry->find(workspace_id);
        if (entry) {
copy = *entry;
found = true;
        }
      }
      if (found && !copy.path.empty() && path_is_dir(copy.path)) cwd = copy.path;
    }
    std::string id;
    std::string err;
    if (!shells.create(shell, cwd, cols, rows, &id, &err)) {
      send_error(res, 400, "shell_unavailable", err);
      return;
    }
    std::shared_ptr<ShellSession> session = shells.find(id);
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["id"] = id;
    if (session) j["session"] = session->status_json();
    send_json(res, j);
}

void ApiServer::Impl::handle_shell_root(const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["id"] = id;
    j["session"] = session->status_json();
    send_json(res, j);
}

void ApiServer::Impl::handle_shell_root_2(const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    std::string data;
    const std::string b64 = json_string(body, "data_b64");
    if (!b64.empty()) {
      if (!base64_decode(b64, &data)) {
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
    send_ok(res);
}

void ApiServer::Impl::handle_shell_root_3(const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    // A shell nobody touched for an hour is closed: a forgotten tab must not
    // keep a process (and its memory) alive forever.
    shells.reap(60 * 60 * 1000);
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
    if (wait_ms > 30000) wait_ms = 30000;
    if (wait_ms > 0) session->wait_for_output(cursor, wait_ms);

    std::string data;
    std::size_t next = cursor;
    bool resync = false;
    session->read_since(cursor, &data, &next, &resync);
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = true;
    j["id"] = id;
    j["data_b64"] = base64_encode(data);
    j["cursor"] = static_cast<long long>(next);
    j["resync"] = resync;
    j["ended"] = session->ended();
    j["running"] = session->running();
    j["exit_code"] = session->exit_code();
    send_json(res, j);
}

void ApiServer::Impl::handle_shell_root_4(const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    nlohmann::json body;
    if (!parse_json_body(req, &body, res)) return;
    int cols = 0;
    int rows = 0;
    if (body.contains("cols") && body["cols"].is_number_integer()) {
      cols = body["cols"].get<int>();
    }
    if (body.contains("rows") && body["rows"].is_number_integer()) {
      rows = body["rows"].get<int>();
    }
    if (cols <= 0 || rows <= 0) {
      send_error(res, 400, "bad_request", "'cols' and 'rows' are required");
      return;
    }
    std::string err;
    if (!session->resize(cols, rows, &err)) {
      send_error(res, 409, "resize_failed", err);
      return;
    }
    send_ok(res);
}

void ApiServer::Impl::handle_shell_root_5(const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    if (!shells.close(id)) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    send_ok(res);
}

void ApiServer::Impl::handle_shell_root_6(const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    if (!shells.close(id)) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    send_ok(res);
}

void ApiServer::Impl::handle_shell_root_7(const httplib::Request& req, httplib::Response& res) {
    const std::string id = req.matches[1].str();
    std::shared_ptr<ShellSession> session = shells.find(id);
    if (!session) {
      send_error(res, 404, "not_found", "no such shell session: " + id);
      return;
    }
    const std::string raw = req.has_param("path") ? req.get_param_value("path") : "";
    if (raw.empty()) {
      send_error(res, 400, "bad_request", "'path' is required");
      return;
    }
    std::string base = session->cwd();
    if (base.empty()) base = path_absolute(".");
    const std::string target = path_is_absolute(raw) ? path_absolute(raw)
                                           : path_absolute(path_join(base, raw));
    if (!path_is_file(target)) {
      send_error(res, 404, "not_found",
       path_exists(target) ? "not a regular file" : "file not found: " + target);
      return;
    }
    LOG_INFO("shell: downloading ", target, " (", human_size(file_size(target)), ")");
    if (!stream_file_attachment(res, target, false)) {
      send_error(res, 500, "io_error", "cannot open " + target);
      return;
    }
}


void ApiServer::Impl::handle_shell_shell(const httplib::Request& req, httplib::Response& res) {
  const ShellCapability cap = shell_capability();
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["available"] = cap.available;
  j["platform"] = cap.platform;
  j["backend"] = cap.backend;
  j["shell"] = cap.shell;
  j["reason"] = cap.reason;
  // The UI refuses a too-big file before sending it, and says why. The same
  // number the upload route enforces, from the one place that defines it.
  j["upload_max_bytes"] = static_cast<long long>(upload_max_bytes());
  j["upload_max_text"] = upload_max_text();
  send_json(res, j);
}

void ApiServer::Impl::handle_shell_sessions(const httplib::Request& req, httplib::Response& res) {
  nlohmann::json j = nlohmann::json::object();
  j["ok"] = true;
  j["sessions"] = shells.list_json();
  send_json(res, j);
}

}  // namespace tea
