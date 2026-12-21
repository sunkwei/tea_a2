// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "log.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>

#include "log_event.h"
#include "util.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace tea {
namespace {

const uint64_t kRotateBytes = 8ull * 1024 * 1024;

/// The size at which a log file is rotated.
///
/// `TEA_LOG_ROTATE_BYTES` overrides it (minimum 1 KB). It exists for two
/// reasons: a device with a small disk wants a smaller log, and the test
/// needs a threshold it can actually reach.
uint64_t rotate_bytes() {
  static const uint64_t value = [] {
    const char* raw = std::getenv("TEA_LOG_ROTATE_BYTES");
    if (raw == nullptr || *raw == '\0') return kRotateBytes;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(raw, &end, 10);
    if (end == raw || parsed < 1024ull) return kRotateBytes;
    return static_cast<uint64_t>(parsed);
  }();
  return value;
}

/// Copy the content of `from` into `to`, replacing what was there.
///
/// The copy goes through in chunks: a log that grew far past the threshold
/// must not have to fit in memory.
///
/// The destination keeps **its own inode** (we write into it, we do not
/// replace it) and the source is emptied in place afterwards. That matters
/// on Windows, where a file another process holds open can be neither
/// removed nor renamed - but it can usually still be written into.
bool copy_file_chunked(const std::string& from, const std::string& to) {
  std::FILE* in = std::fopen(from.c_str(), "rb");
  if (in == nullptr) return false;
  std::string chunk;
  chunk.resize(1u << 20);
  uint64_t offset = 0;
  bool ok = true;
  while (ok) {
    const size_t got = std::fread(&chunk[0], 1, chunk.size(), in);
    if (got == 0) break;
    if (!write_file_at(to, offset, chunk.substr(0, got))) {
      ok = false;
      break;
    }
    offset += got;
  }
  std::fclose(in);
  if (!ok) return false;
  if (offset == 0) return write_file_at(to, 0, "");  // an empty source empties the target too
  return true;
}

std::string timestamp_for_log() {
  const std::time_t t = std::time(nullptr);
  std::tm tmv{};
#ifdef _WIN32
  localtime_s(&tmv, &t);
#else
  localtime_r(&t, &tmv);
#endif
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", tmv.tm_year + 1900,
                tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
  return buf;
}

}  // namespace

const char* log_level_name(LogLevel level) {
  switch (level) {
    case LogLevel::Trace: return "TRACE";
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info:  return "INFO";
    case LogLevel::Warn:  return "WARN";
    case LogLevel::Error: return "ERROR";
    case LogLevel::Off:   return "OFF";
  }
  return "?";
}

LogLevel log_level_from_string(const std::string& s) {
  const std::string v = to_lower(trim(s));
  if (v == "trace") return LogLevel::Trace;
  if (v == "debug") return LogLevel::Debug;
  if (v == "info") return LogLevel::Info;
  if (v == "warn" || v == "warning") return LogLevel::Warn;
  if (v == "error") return LogLevel::Error;
  if (v == "off" || v == "none") return LogLevel::Off;
  return LogLevel::Info;
}

// ---------------------------------------------------------------------------
// console output
// ---------------------------------------------------------------------------
void console_write(const std::string& utf8_text) {
#ifdef _WIN32
  const HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD mode = 0;
  if (h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode)) {
    const std::wstring w = utf8_to_wide(utf8_text);
    size_t offset = 0;
    while (offset < w.size()) {
      DWORD written = 0;
      const DWORD chunk =
          static_cast<DWORD>((w.size() - offset) > 8192 ? 8192 : (w.size() - offset));
      if (!WriteConsoleW(h, w.data() + offset, chunk, &written, nullptr)) break;
      if (written == 0) break;
      offset += written;
    }
    return;
  }
#endif
  std::fwrite(utf8_text.data(), 1, utf8_text.size(), stdout);
  std::fflush(stdout);
}

void console_write_line(const std::string& utf8_text) { console_write(utf8_text + "\n"); }

// ---------------------------------------------------------------------------
// Logger
// ---------------------------------------------------------------------------
Logger& Logger::instance() {
  static Logger logger;
  return logger;
}

void Logger::rotate_if_needed(AppendFile& file) {
  if (!file.is_open()) return;
  const uint64_t threshold = rotate_bytes();

  // The cheap trigger: what this handle has written. It is checked first so
  // that the common case costs no system call at all.
  if (file.size() < threshold) return;

  const std::string path = file.path();

  // The size that decides is the one on the disk: the file may have been
  // truncated or replaced behind our back (a logrotate on the host, an
  // operator's `>`), and the handle would not know - it only knows what it
  // wrote itself.
  const uint64_t size = file_size(path);
  if (size < threshold) {
    // Somebody shrank the file. Start the accounting over, otherwise the
    // handle would keep believing it is over the threshold and would look
    // at the disk on every single line.
    file.open(path, false);
    return;
  }

  // A rotation that failed is not retried on every single line: the file
  // has to grow by another threshold first.
  auto wait = rotate_retry_after_.find(path);
  if (wait != rotate_retry_after_.end() && size < wait->second) return;

  const std::string newest = path + ".1";
  const std::string older = path + ".2";

  file.close();

  // Step the generations down: the backup of last becomes the older one.
  // `move_path` replaces the target on Windows (MoveFileEx with
  // REPLACE_EXISTING) and renames over it on POSIX, so the step-down works
  // even when the target is already there.
  std::string step_err;
  remove_path(older, false, nullptr);
  move_path(newest, older, &step_err);

  // The normal way: the log becomes the backup and a fresh one takes its
  // place.
  //
  // On Windows this used to be `remove(.1)` followed by `rename(.1)`, and
  // that is exactly where it broke: `remove` fails when somebody else
  // holds the backup open, and `rename` cannot overwrite an existing target
  // - so the rotation failed silently and the log grew without bound.
  // MoveFileEx with REPLACE_EXISTING replaces the backup directly and does
  // not need it to be removable first.
  std::string err;
  bool rotated = move_path(path, newest, &err);
  if (!rotated) {
    // Even that can fail: a file another process holds open without
    // FILE_SHARE_DELETE cannot be replaced either. So the content is copied
    // into the backup and the log is emptied **in place** - its inode
    // stays, so whoever follows it keeps following it and whoever writes it
    // keeps writing to the same file.
    if (copy_file_chunked(path, newest) && write_file_at(path, 0, "")) {
      rotated = true;
    }
  }

  file.open(path, false);
  if (rotated) {
    rotate_retry_after_.erase(path);
  } else {
    // Say so in the log itself: a log that keeps growing because its
    // rotation fails is a problem nobody should have to guess at.
    rotate_retry_after_[path] = size + threshold;
    std::string note = timestamp_for_log();
    note += " [WARN] log: the rotation of ";
    note += path;
    note += " failed (";
    note += err;
    note += "); the file keeps growing until it can be rotated\n";
    file.write(note);
  }
}

void Logger::configure(const std::string& file_path, LogLevel level, bool console) {
  std::lock_guard<std::mutex> lock(mu_);
  level_ = level;
  console_ = console;
  if (!file_path.empty() && file_path != global_path_) {
    global_path_ = file_path;
    global_file_.open(file_path, false);
  }
}

void Logger::set_level(LogLevel level) {
  std::lock_guard<std::mutex> lock(mu_);
  level_ = level;
}

LogLevel Logger::level() const {
  std::lock_guard<std::mutex> lock(mu_);
  return level_;
}

void Logger::set_console_level(LogLevel level) {
  std::lock_guard<std::mutex> lock(mu_);
  console_level_ = level;
}

LogLevel Logger::console_level() const {
  std::lock_guard<std::mutex> lock(mu_);
  return console_level_;
}

std::string Logger::log_file() const {
  std::lock_guard<std::mutex> lock(mu_);
  return global_path_;
}

void Logger::add_sink(const std::string& tag, const std::string& file_path) {
  if (file_path.empty()) return;
  std::lock_guard<std::mutex> lock(mu_);
  for (size_t i = 0; i < sinks_.size(); ++i) {
    if (sinks_[i].tag != tag) continue;
    if (sinks_[i].file.is_open() && sinks_[i].file.path() == file_path) return;
    sinks_.erase(sinks_.begin() + static_cast<std::ptrdiff_t>(i));
    break;
  }
  Sink sink;
  sink.tag = tag;
  sink.file.open(file_path, false);
  sinks_.push_back(std::move(sink));
}

void Logger::close_files() {
  std::lock_guard<std::mutex> lock(mu_);
  global_file_.close();
  global_path_.clear();
  sinks_.clear();
}

void Logger::remove_sink(const std::string& tag) {
  std::lock_guard<std::mutex> lock(mu_);
  for (size_t i = 0; i < sinks_.size(); ++i) {
    if (sinks_[i].tag == tag) {
      sinks_.erase(sinks_.begin() + static_cast<std::ptrdiff_t>(i));
      return;
    }
  }
}

void Logger::write(LogLevel level, const std::string& tag, const std::string& message) {
  // The file threshold and the console threshold are independent: --console-level
  // is documented as what the terminal shows, so a console level *below* the
  // file level must still print (an operator who wants a quiet log file and a
  // chatty terminal is not asking for silence).
  const bool console =
      console_ && static_cast<int>(level) >= static_cast<int>(console_level_);
  const bool file = static_cast<int>(level) >= static_cast<int>(level_);
  // The event log has a threshold of its own: the mirror is a copy for the
  // operator, not the place where the lines are kept.
  const bool event = event_log_wants(level);
  if (!file && !console && !event) return;

  std::string line = timestamp_for_log();
  line += " [";
  line += log_level_name(level);
  line += "] ";
  if (!tag.empty()) {
    line += "[";
    line += tag;
    line += "] ";
  }
  line += message;
  if (line.empty() || line.back() != '\n') line += '\n';

  {
    std::lock_guard<std::mutex> lock(mu_);
    if (file) {
      if (global_file_.is_open()) {
        rotate_if_needed(global_file_);
        global_file_.write(line);
      }
      for (size_t i = 0; i < sinks_.size(); ++i) {
        if (!sinks_[i].file.is_open()) continue;
        rotate_if_needed(sinks_[i].file);
        sinks_[i].file.write(line);
      }
    }
    if (console) {
      console_write(sanitize_for_terminal(line));
    }
  }
  // Outside the lock: writing to the event log is a system call, and holding
  // the logger's lock across it would hold up every other thread that logs
  // something in the meantime.
  if (event) event_log_write(level, line);
}

}  // namespace tea
