// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// platform_fs.cpp -- path handling and file I/O built directly on the platform
// APIs. Every std::string here is UTF-8, including paths.
//
// Why not std::filesystem:
//   * its narrow<->wide conversions on Windows use the ANSI code page, so
//     non-ASCII paths break (MinGW throws "Illegal byte sequence");
//   * GCC 6.5 only has std::experimental::filesystem, and linking it needs
//     extra work on every platform.
// The surface area we actually need is small enough to own.

#include "util.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace tea {
namespace {

#ifdef _WIN32
const char kSep = '\\';
#else
const char kSep = '/';
#endif

bool is_sep(char c) { return c == '/' || c == '\\'; }

bool char_equal(char a, char b) {
#ifdef _WIN32
  return to_lower(std::string(1, a)) == to_lower(std::string(1, b));
#else
  return a == b;
#endif
}

/// Collapse "." and ".." segments without touching the filesystem.
std::string lexical_normal(const std::string& in) {
  if (in.empty()) return in;
  std::string root;
  size_t i = 0;

#ifdef _WIN32
  const bool unc = in.size() >= 2 && is_sep(in[0]) && is_sep(in[1]);
  if (unc) {
    root = "\\\\";
    i = 2;
  } else if (in.size() >= 2 && in[1] == ':') {
    root = in.substr(0, 2);
    i = 2;
  }
  if (unc) {
    // keep the server and share as opaque segments; the loop below handles them
  }
#endif

  bool absolute = false;
  if (i < in.size() && is_sep(in[i])) {
    absolute = true;
    ++i;
  }

  std::vector<std::string> parts;
  std::string cur;
  for (; i <= in.size(); ++i) {
    if (i == in.size() || is_sep(in[i])) {
      if (cur.empty() || cur == ".") {
        cur.clear();
        continue;
      }
      if (cur == "..") {
        if (!parts.empty() && parts.back() != "..") {
          parts.pop_back();
        } else if (!absolute) {
          parts.push_back("..");
        }
      } else {
        parts.push_back(cur);
      }
      cur.clear();
    } else {
      cur.push_back(in[i]);
    }
  }

  std::string out = root;
  if (absolute) out.push_back(kSep);
  for (size_t k = 0; k < parts.size(); ++k) {
    if (k) out.push_back(kSep);
    out += parts[k];
  }
  if (out.empty()) out = ".";
  return out;
}

#ifndef _WIN32
std::string current_dir() {
  char buffer[PATH_MAX];
  if (::getcwd(buffer, sizeof(buffer))) return std::string(buffer);
  return std::string(".");
}
#endif

#ifdef _WIN32
/// UTF-8 -> UTF-16 for API calls, adding the long-path prefix when needed.
std::wstring win_path(const std::string& utf8) {
  std::wstring w = utf8_to_wide(utf8);
  if (w.size() < 248) return w;
  if (w.size() >= 2 && w[1] == L':') return L"\\\\?\\" + w;
  if (w.size() >= 2 && w[0] == L'\\' && w[1] == L'\\') return L"\\\\?\\UNC\\" + w.substr(2);
  return w;
}

std::string win_error_text(DWORD code) {
  // FormatMessageW, not the A variant: the A one hands back bytes in the
  // system ANSI code page (GBK on a Chinese Windows), and the whole program
  // speaks UTF-8 - the reason would arrive as "??????" instead of text.
  wchar_t message[256];
  message[0] = L'\0';
  const DWORD n = FormatMessageW(
      FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
      MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), message, 255, nullptr);
  std::string detail;
  if (n > 0) {
    detail = trim(wide_to_utf8(std::wstring(message, n)));
  }
  char buffer[512];
  if (detail.empty()) {
    std::snprintf(buffer, sizeof(buffer), "Windows error %lu", static_cast<unsigned long>(code));
  } else {
    std::snprintf(buffer, sizeof(buffer), "Windows error %lu: %s",
                  static_cast<unsigned long>(code), detail.c_str());
  }
  return buffer;
}

std::string filetime_to_iso(const FILETIME& ft) {
  ULARGE_INTEGER li;
  li.LowPart = ft.dwLowDateTime;
  li.HighPart = ft.dwHighDateTime;
  const uint64_t kUnixEpochInFiletime = 116444736000000000ull;
  if (li.QuadPart < kUnixEpochInFiletime) return std::string();
  const uint64_t unix_100ns = li.QuadPart - kUnixEpochInFiletime;
  return iso8601_from_unix(static_cast<int64_t>(unix_100ns / 10000000ull));
}

bool win_read_into(HANDLE h, char* dest, size_t want, size_t* got) {
  *got = 0;
  while (*got < want) {
    DWORD chunk = 0;
    const DWORD request = static_cast<DWORD>(std::min<size_t>(want - *got, 1u << 20));
    if (!ReadFile(h, dest + *got, request, &chunk, nullptr)) return false;
    if (chunk == 0) break;
    *got += chunk;
  }
  return true;
}
#endif

}  // namespace

// ---------------------------------------------------------------------------
// diagnostics
// ---------------------------------------------------------------------------
std::string last_os_error() {
#ifdef _WIN32
  return win_error_text(GetLastError());
#else
  return std::string(std::strerror(errno));
#endif
}

// ---------------------------------------------------------------------------
// path manipulation
// ---------------------------------------------------------------------------
/// Replace the home directory variables in a path. See expand_user().
std::string expand_home_vars(const std::string& p) {
  if (p.empty()) return p;
  const std::string home = home_dir();
  if (home.empty()) return p;
  std::string out;
  out.reserve(p.size());
  for (std::size_t i = 0; i < p.size();) {
    // ${HOME} - the braced form, unambiguous.
    if (p.compare(i, 7, "${HOME}") == 0) {
      out += home;
      i += 7;
      continue;
    }
    // $HOME - but only when the name ends here: $HOMEDIR is another variable,
    // not the home directory with a suffix stuck on.
    if (p.compare(i, 5, "$HOME") == 0) {
      const std::size_t next = i + 5;
      const bool name_ends =
          next >= p.size() ||
          !(std::isalnum(static_cast<unsigned char>(p[next])) || p[next] == '_');
      if (name_ends) {
        out += home;
        i = next;
        continue;
      }
    }
#ifdef _WIN32
    // The Windows spelling of the same idea.
    if (p.compare(i, 12, "%USERPROFILE%") == 0) {
      out += home;
      i += 12;
      continue;
    }
    if (p.compare(i, 6, "%HOME%") == 0) {
      out += home;
      i += 6;
      continue;
    }
#endif
    out += p[i];
    ++i;
  }
  return out;
}

/// Expand the home directory in a path.
///
/// Three spellings, and people type all of them:
///   * `~` and `~/x`     - the classic one;
///   * `$HOME`/`${HOME}` - what a shell expands; a path copied out of a
///                         `.bashrc`, a README or a ticket arrives like this;
///   * `%USERPROFILE%`   - the Windows spelling of the same thing.
///
/// The value is always `home_dir()`: on POSIX that *is* `$HOME`, and on
/// Windows it is `USERPROFILE` - a path the agent can really open (a Git-Bash
/// `HOME=/c/Users/me` is not one).
std::string expand_user(const std::string& p) {
  if (p == "~") return home_dir();
  if (starts_with(p, "~/") || starts_with(p, "~\\")) return path_join(home_dir(), p.substr(2));
  return expand_home_vars(p);
}

std::string path_join(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  std::string out = a;
  while (out.size() > 1 && is_sep(out.back())) out.pop_back();
  size_t start = 0;
  while (start < b.size() && is_sep(b[start])) ++start;
  if (out.empty()) return b.substr(start);
  if (start >= b.size()) return out;
  // "C:" + "x" must become "C:\x"
  if (out.size() == 2 && out[1] == ':') out.push_back(kSep);
  else out.push_back(kSep);
  out += b.substr(start);
  return out;
}

std::string path_filename(const std::string& p) {
  if (p.empty()) return p;
  size_t end = p.size();
  while (end > 1 && is_sep(p[end - 1])) --end;
  const size_t pos = p.find_last_of("/\\");
  if (pos == std::string::npos || pos >= end) return p.substr(0, end);
  return p.substr(pos + 1, end - pos - 1);
}

std::string path_parent(const std::string& p) {
  if (p.empty()) return p;
  size_t end = p.size();
  while (end > 1 && is_sep(p[end - 1])) --end;
  const size_t pos = p.find_last_of("/\\", end - 1);
  if (pos == std::string::npos) return std::string();
#ifdef _WIN32
  if (pos == 2 && p.size() >= 3 && p[1] == ':') return p.substr(0, 3);
#endif
  if (pos == 0) return p.substr(0, 1);
  return p.substr(0, pos);
}

std::string path_extension(const std::string& p) {
  const std::string name = path_filename(p);
  const size_t dot = name.find_last_of('.');
  if (dot == std::string::npos || dot == 0) return std::string();
  return to_lower(name.substr(dot));
}

std::string path_stem(const std::string& p) {
  const std::string name = path_filename(p);
  const size_t dot = name.find_last_of('.');
  if (dot == std::string::npos || dot == 0) return name;
  return name.substr(0, dot);
}

bool path_is_absolute(const std::string& p) {
  if (p.empty()) return false;
#ifdef _WIN32
  if (is_sep(p[0])) return true;
  return p.size() >= 3 && p[1] == ':' && is_sep(p[2]);
#else
  return p[0] == '/';
#endif
}

std::string path_absolute(const std::string& p) {
  if (p.empty()) return p;
#ifdef _WIN32
  const std::wstring w = utf8_to_wide(p);
  DWORD need = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
  if (need == 0) return lexical_normal(p);
  std::wstring buffer(need, L'\0');
  const DWORD got = GetFullPathNameW(w.c_str(), need, &buffer[0], nullptr);
  if (got == 0 || got >= need) return lexical_normal(p);
  buffer.resize(got);
  return wide_to_utf8(buffer);
#else
  if (p[0] == '/') return lexical_normal(p);
  return lexical_normal(path_join(current_dir(), p));
#endif
}

std::string path_canonical(const std::string& p) {
  const std::string abs = path_absolute(p);
#ifdef _WIN32
  HANDLE h = CreateFileW(utf8_to_wide(abs).c_str(), 0,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) return abs;
  std::vector<wchar_t> buffer(1024);
  DWORD n = 0;
  for (;;) {
    n = GetFinalPathNameByHandleW(h, &buffer[0], static_cast<DWORD>(buffer.size()),
                                  FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0) break;
    if (n < buffer.size()) break;
    buffer.resize(buffer.size() * 2);
    if (buffer.size() > (1u << 20)) {
      n = 0;
      break;
    }
  }
  CloseHandle(h);
  if (n == 0) return abs;
  std::string out = wide_to_utf8(std::wstring(&buffer[0], n));
  if (starts_with(out, "\\\\?\\UNC\\")) {
    out = "\\\\" + out.substr(8);
  } else if (starts_with(out, "\\\\?\\")) {
    out = out.substr(4);
  }
  return out.empty() ? abs : out;
#else
  char resolved[PATH_MAX];
  if (::realpath(abs.c_str(), resolved)) return lexical_normal(std::string(resolved));
  return abs;
#endif
}

std::string path_generic(const std::string& p) {
  std::string out = p;
  for (size_t i = 0; i < out.size(); ++i) {
    if (out[i] == '\\') out[i] = '/';
  }
  return out;
}

// ---------------------------------------------------------------------------
// queries
// ---------------------------------------------------------------------------
bool path_exists(const std::string& p) {
  if (p.empty()) return false;
#ifdef _WIN32
  return GetFileAttributesW(win_path(p).c_str()) != INVALID_FILE_ATTRIBUTES;
#else
  struct stat st;
  return ::stat(p.c_str(), &st) == 0;
#endif
}

bool path_is_dir(const std::string& p) {
  if (p.empty()) return false;
#ifdef _WIN32
  const DWORD attr = GetFileAttributesW(win_path(p).c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
  struct stat st;
  return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

bool path_is_file(const std::string& p) {
  if (p.empty()) return false;
#ifdef _WIN32
  const DWORD attr = GetFileAttributesW(win_path(p).c_str());
  if (attr == INVALID_FILE_ATTRIBUTES) return false;
  if (attr & FILE_ATTRIBUTE_DIRECTORY) return false;
  return true;
#else
  struct stat st;
  return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

bool make_dirs(const std::string& p) { return make_dirs(p, nullptr); }

bool make_dirs(const std::string& p, std::string* err) {
  if (p.empty()) {
    if (err) *err = "the path is empty";
    return false;
  }
  if (path_is_dir(p)) return true;
#ifdef _WIN32
  if (CreateDirectoryW(win_path(p).c_str(), nullptr)) return true;
  DWORD code = GetLastError();
  if (code == ERROR_ALREADY_EXISTS) return true;
  const std::string parent = path_parent(p);
  if (parent.empty() || parent == p) {
    if (err) *err = win_error_text(code);
    return false;
  }
  if (!path_is_dir(parent) && !make_dirs(parent, err)) return false;
  if (CreateDirectoryW(win_path(p).c_str(), nullptr)) return true;
  code = GetLastError();
  if (code == ERROR_ALREADY_EXISTS) return true;
  // The reason is the useful half of the message: "Access is denied" (a
  // sandbox, a read-only mount, a deny ACE) is a different problem from a
  // path that does not exist.
  if (err) *err = win_error_text(code);
  return false;
#else
  if (::mkdir(p.c_str(), 0777) == 0) return true;
  if (errno == EEXIST) return path_is_dir(p);
  const int code = errno;
  const std::string parent = path_parent(p);
  if (parent.empty() || parent == p) {
    if (err) *err = std::strerror(code);
    return false;
  }
  if (!path_is_dir(parent) && !make_dirs(parent, err)) return false;
  if (::mkdir(p.c_str(), 0777) == 0) return true;
  if (err) *err = std::strerror(errno);
  return false;
#endif
}

bool probe_dir_writable(const std::string& dir, std::string* err) {
  if (dir.empty()) {
    if (err) *err = "the path is empty";
    return false;
  }
  std::string reason;
  if (!make_dirs(dir, &reason)) {
    if (err) *err = "cannot create " + dir + (reason.empty() ? "" : ": " + reason);
    return false;
  }
  // A real write, and then take the file away again. The name carries the
  // time so two probes in the same second do not fight over one file.
  std::string stamp = now_iso8601();
  for (std::size_t i = 0; i < stamp.size(); ++i) {
    if (stamp[i] == ':') stamp[i] = '-';
  }
  const std::string probe = path_join(dir, ".tea_agent_write_probe-" + stamp);
  std::string write_err;
  if (!write_file(probe, "probe\n", false, &write_err)) {
    if (err) *err = write_err.empty() ? ("cannot write into " + dir) : write_err;
    return false;
  }
  remove_path(probe, false, nullptr);
  return true;
}

bool path_is_within(const std::string& child, const std::string& parent) {
  std::string c = path_canonical(child);
  std::string p = path_canonical(parent);
  if (c.empty() || p.empty()) return false;
#ifdef _WIN32
  c = to_lower(c);
  p = to_lower(p);
#endif
  if (c == p) return true;
  if (!p.empty() && !is_sep(p.back())) p.push_back(kSep);
  if (c.size() < p.size()) return false;
  for (size_t i = 0; i < p.size(); ++i) {
    if (!char_equal(c[i], p[i])) return false;
  }
  return true;
}

uint64_t file_size(const std::string& p) {
#ifdef _WIN32
  WIN32_FILE_ATTRIBUTE_DATA data;
  if (!GetFileAttributesExW(win_path(p).c_str(), GetFileExInfoStandard, &data)) return 0;
  return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
#else
  struct stat st;
  if (::stat(p.c_str(), &st) != 0) return 0;
  return static_cast<uint64_t>(st.st_size);
#endif
}

std::string file_mtime_iso(const std::string& p) {
#ifdef _WIN32
  WIN32_FILE_ATTRIBUTE_DATA data;
  if (!GetFileAttributesExW(win_path(p).c_str(), GetFileExInfoStandard, &data)) return std::string();
  return filetime_to_iso(data.ftLastWriteTime);
#else
  struct stat st;
  if (::stat(p.c_str(), &st) != 0) return std::string();
  return iso8601_from_unix(static_cast<int64_t>(st.st_mtime));
#endif
}

bool list_directory(const std::string& dir, std::vector<DirEntryInfo>* out, std::string* err) {
  out->clear();
  if (dir.empty()) {
    if (err) *err = "directory path is empty";
    return false;
  }
#ifdef _WIN32
  std::wstring pattern = win_path(dir);
  if (!pattern.empty() && !is_sep(static_cast<char>(pattern.back() & 0x7f))) {
    pattern.push_back(L'\\');
  }
  pattern.push_back(L'*');

  WIN32_FIND_DATAW data;
  HANDLE h = FindFirstFileW(pattern.c_str(), &data);
  if (h == INVALID_HANDLE_VALUE) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND) return true;  // empty directory
    if (err) *err = "cannot list '" + dir + "': " + win_error_text(code);
    return false;
  }
  do {
    const std::wstring name(data.cFileName);
    if (name == L"." || name == L"..") continue;
    DirEntryInfo info;
    info.name = wide_to_utf8(name);
    info.path = path_join(dir, info.name);
    info.is_dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!info.is_dir) {
      info.size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    }
    info.mtime = filetime_to_iso(data.ftLastWriteTime);
    out->push_back(info);
  } while (FindNextFileW(h, &data));
  FindClose(h);
#else
  DIR* d = ::opendir(dir.c_str());
  if (!d) {
    if (err) *err = "cannot list '" + dir + "': " + std::strerror(errno);
    return false;
  }
  struct dirent* entry = nullptr;
  while ((entry = ::readdir(d)) != nullptr) {
    const std::string name = entry->d_name;
    if (name == "." || name == "..") continue;
    DirEntryInfo info;
    info.name = name;
    info.path = path_join(dir, name);
    struct stat st;
    if (::stat(info.path.c_str(), &st) == 0) {
      info.is_dir = S_ISDIR(st.st_mode);
      if (!info.is_dir) info.size = static_cast<uint64_t>(st.st_size);
      info.mtime = iso8601_from_unix(static_cast<int64_t>(st.st_mtime));
    }
    out->push_back(info);
  }
  ::closedir(d);
#endif

  std::sort(out->begin(), out->end(), [](const DirEntryInfo& a, const DirEntryInfo& b) {
    if (a.is_dir != b.is_dir) return a.is_dir;
    const std::string la = to_lower(a.name);
    const std::string lb = to_lower(b.name);
    if (la != lb) return la < lb;
    return a.name < b.name;
  });
  return true;
}

// ---------------------------------------------------------------------------
// file I/O
// ---------------------------------------------------------------------------
namespace {
constexpr size_t kUnboundedReadCap = 256u * 1024u * 1024u;

#ifdef _WIN32
/// Write all of `data` to `h`, returning the number of bytes written.
size_t write_all_handle(HANDLE h, const std::string& data) {
  size_t written = 0;
  while (written < data.size()) {
    DWORD chunk = 0;
    const DWORD request = static_cast<DWORD>(std::min<size_t>(data.size() - written, 1u << 20));
    if (!WriteFile(h, data.data() + written, request, &chunk, nullptr) || chunk == 0) break;
    written += chunk;
  }
  return written;
}
#else
/// Write all of `data` to `fd`, returning the number of bytes written.
size_t write_all_fd(int fd, const std::string& data) {
  size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n > 0) {
      written += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  return written;
}

/// Read up to `want` bytes of `fd` into `out`, returning how many arrived.
size_t read_all_fd(int fd, size_t want, std::string* out) {
  out->resize(want);
  size_t got = 0;
  while (got < want) {
    const ssize_t n = ::read(fd, &(*out)[0] + got, want - got);
    if (n > 0) {
      got += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  return got;
}
#endif

/// The shared body of read_file() and read_file_binary(): read at most
/// `max_bytes` of the file. `trim_utf8` says what happens to a trailing byte
/// that looks like the start of a multi-byte character - dropped for text
/// (the JSON layer refuses invalid UTF-8), kept for bytes (an image must
/// reach the provider exactly as it is on disk).
bool read_file_impl(const std::string& path, std::string* out, size_t max_bytes, bool* truncated,
                    bool trim_utf8) {
  if (truncated) *truncated = false;
  out->clear();
  if (path.empty() || !path_is_file(path)) return false;
  const size_t limit = (max_bytes == 0) ? kUnboundedReadCap : max_bytes;

#ifdef _WIN32
  HANDLE h = CreateFileW(win_path(path).c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size;
  size.QuadPart = 0;
  if (!GetFileSizeEx(h, &size)) {
    CloseHandle(h);
    return false;
  }
  const uint64_t total = static_cast<uint64_t>(size.QuadPart);
  const size_t want = static_cast<size_t>(total < limit ? total : limit);
  out->resize(want);
  size_t got = 0;
  const bool read_ok = want == 0 ? true : win_read_into(h, &(*out)[0], want, &got);
  if (want == 0) {
    char probe = 0;
    DWORD probe_got = 0;
    if (ReadFile(h, &probe, 1, &probe_got, nullptr) && probe_got > 0 && truncated) *truncated = true;
  } else if (total > want && truncated) {
    *truncated = true;
  }
  CloseHandle(h);
  if (!read_ok) return false;
  out->resize(got);
  if (trim_utf8) trim_utf8_edges(out);
  return true;
#else
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) return false;
  struct stat st;
  if (::fstat(fd, &st) != 0) {
    ::close(fd);
    return false;
  }
  const uint64_t total = static_cast<uint64_t>(st.st_size);
  const size_t want = static_cast<size_t>(total < limit ? total : limit);
  const size_t got = read_all_fd(fd, want, out);
  ::close(fd);
  if (total > want && truncated) *truncated = true;
  out->resize(got);
  // A cut in the middle of a multi-byte character would make the tool result
  // invalid UTF-8, and the JSON layer refuses to serialise that - the agent
  // would crash on a file whose size happens to land mid-character.
  if (trim_utf8) trim_utf8_edges(out);
  return true;
#endif
}
}  // namespace

bool read_file(const std::string& path, std::string* out, size_t max_bytes, bool* truncated) {
  return read_file_impl(path, out, max_bytes, truncated, true);
}

bool read_file_binary(const std::string& path, std::string* out, size_t max_bytes, bool* truncated) {
  return read_file_impl(path, out, max_bytes, truncated, false);
}

bool read_file_tail(const std::string& path, size_t max_bytes, std::string* out) {
  out->clear();
  if (path.empty() || !path_is_file(path)) return false;
  const uint64_t total = file_size(path);
  const uint64_t skip = total > max_bytes ? total - max_bytes : 0;

#ifdef _WIN32
  HANDLE h = CreateFileW(win_path(path).c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER pos;
  pos.QuadPart = static_cast<LONGLONG>(skip);
  if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
    CloseHandle(h);
    return false;
  }
  const size_t want = static_cast<size_t>(total - skip);
  out->resize(want);
  size_t got = 0;
  const bool read_ok = want == 0 ? true : win_read_into(h, &(*out)[0], want, &got);
  CloseHandle(h);
  if (!read_ok) return false;
  out->resize(got);
  trim_utf8_edges(out, true);   // the window may start mid-character
  return true;
#else
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) return false;
  if (::lseek(fd, static_cast<off_t>(skip), SEEK_SET) < 0) {
    ::close(fd);
    return false;
  }
  const size_t want = static_cast<size_t>(total - skip);
  const size_t got = read_all_fd(fd, want, out);
  ::close(fd);
  out->resize(got);
  trim_utf8_edges(out, true);   // the window may start mid-character
  return true;
#endif
}

// Publisher id used to make temporary file names unique per process: two
// instances sharing one tea home must not pick the same `<file>.tmp-...`.
unsigned long atomic_write_pid() {
#ifdef _WIN32
  return static_cast<unsigned long>(GetCurrentProcessId());
#else
  return static_cast<unsigned long>(::getpid());
#endif
}

namespace {

// One counter for every temporary name in the process: two instances sharing
// one tea home must not pick the same `<file>.tmp-...`. write_file_atomic and
// AtomicFileWriter share it, so writing the same target from two places can
// never pick the same temporary name.
std::string atomic_temp_path(const std::string& path) {
  static std::atomic<unsigned> counter{0};
  const unsigned long pid = atomic_write_pid();
  return path + ".tmp-" + std::to_string(pid) + "-" +
         std::to_string(counter.fetch_add(1));
}

}  // namespace

bool write_file_atomic(const std::string& path, const std::string& data, std::string* err) {
  if (path.empty()) {
    if (err) *err = "empty path";
    return false;
  }
  const std::string tmp = atomic_temp_path(path);

  // The temporary file lives next to the target on purpose: rename is only
  // atomic within one filesystem, and %TEMP% frequently is a different one.
  // The reason the write failed is the useful half of the message: "Access is
  // denied" says the process may not write there (a sandbox, a read-only
  // mount, a deny ACE), which a bare "cannot write <path>" hides.
  std::string write_err;
  if (!write_file(tmp, data, false, &write_err)) {
    if (err) *err = write_err.empty() ? ("cannot write " + tmp) : write_err;
    return false;
  }
  // Replace-on-rename: a reader sees either the previous complete file or the new
  // complete one, never a truncated half. That is what makes a concurrent reader
  // (another turn, the HTTP layer, a human with an editor) safe without a lock.
  if (!move_path(tmp, path, err)) {
    remove_path(tmp, false, nullptr);
    return false;
  }
  return true;
}

bool write_file(const std::string& path, const std::string& data, bool append, std::string* err) {
  if (path.empty()) {
    if (err) *err = "empty path";
    return false;
  }
  const std::string parent = path_parent(path);
  std::string dir_err;
  if (!parent.empty() && !make_dirs(parent, &dir_err)) {
    if (err) {
      *err = "cannot create directory: " + parent +
             (dir_err.empty() ? "" : " (" + dir_err + ")");
    }
    return false;
  }

#ifdef _WIN32
  HANDLE h = CreateFileW(win_path(path).c_str(),
                         append ? FILE_APPEND_DATA : GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    if (err) *err = "cannot open for writing: " + path + " (" + last_os_error() + ")";
    return false;
  }
  size_t written = write_all_handle(h, data);
  bool ok = written == data.size();
  CloseHandle(h);
  if (!ok && err) *err = "write failed: " + path;
  return ok;
#else
  int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
  const int fd = ::open(path.c_str(), flags, 0666);
  if (fd < 0) {
    if (err) *err = "cannot open for writing: " + path;
    return false;
  }
  size_t written = write_all_fd(fd, data);
  bool ok = written == data.size();
  ::close(fd);
  if (!ok && err) *err = "write failed: " + path;
  return ok;
#endif
}

bool write_file_at(const std::string& path, uint64_t offset, const std::string& data) {
  if (path.empty()) return false;
  const std::string parent = path_parent(path);
  if (!parent.empty() && !make_dirs(parent)) return false;

#ifdef _WIN32
  HANDLE h = CreateFileW(win_path(path).c_str(), GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER pos;
  pos.QuadPart = static_cast<LONGLONG>(offset);
  if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
    CloseHandle(h);
    return false;
  }
  size_t written = write_all_handle(h, data);
  bool ok = written == data.size();
  if (ok) {
    LARGE_INTEGER end;
    end.QuadPart = static_cast<LONGLONG>(offset + written);
    if (!SetFilePointerEx(h, end, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) ok = false;
  } else {
    // The piece stopped half way: cut the file back to where the piece
    // starts, so the piece that comes again starts from a clean place.
    LARGE_INTEGER back;
    back.QuadPart = static_cast<LONGLONG>(offset);
    SetFilePointerEx(h, back, nullptr, FILE_BEGIN);
    SetEndOfFile(h);
  }
  CloseHandle(h);
  return ok;
#else
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT, 0666);
  if (fd < 0) return false;
  if (::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0) {
    ::close(fd);
    return false;
  }
  size_t written = write_all_fd(fd, data);
  bool ok = written == data.size();
  if (ok) {
    if (::ftruncate(fd, static_cast<off_t>(offset + written)) != 0) ok = false;
  } else {
    // The piece stopped half way: cut the file back to where the piece
    // starts, so the piece that comes again starts from a clean place.
    ::ftruncate(fd, static_cast<off_t>(offset));
  }
  ::close(fd);
  return ok;
#endif
}

bool remove_path(const std::string& path, bool recursive, std::string* err) {
  if (!path_exists(path)) {
    if (err) *err = "path does not exist: " + path;
    return false;
  }
  if (path_is_dir(path)) {
    if (recursive) {
      std::vector<DirEntryInfo> entries;
      std::string list_err;
      if (list_directory(path, &entries, &list_err)) {
        for (size_t i = 0; i < entries.size(); ++i) {
          if (!remove_path(entries[i].path, true, err)) return false;
        }
      }
    }
#ifdef _WIN32
    if (!RemoveDirectoryW(win_path(path).c_str())) {
      if (err) *err = "cannot remove directory '" + path + "': " + win_error_text(GetLastError());
      return false;
    }
    return true;
#else
    if (::rmdir(path.c_str()) != 0) {
      if (err) *err = "cannot remove directory '" + path + "': " + std::strerror(errno);
      return false;
    }
    return true;
#endif
  }

#ifdef _WIN32
  const std::wstring w = win_path(path);
  if (!DeleteFileW(w.c_str())) {
    const DWORD code = GetLastError();
    if (code == ERROR_ACCESS_DENIED) {
      SetFileAttributesW(w.c_str(), FILE_ATTRIBUTE_NORMAL);
      if (DeleteFileW(w.c_str())) return true;
    }
    if (err) *err = "cannot delete '" + path + "': " + win_error_text(GetLastError());
    return false;
  }
  return true;
#else
  if (::unlink(path.c_str()) != 0) {
    if (err) *err = "cannot delete '" + path + "': " + std::strerror(errno);
    return false;
  }
  return true;
#endif
}

bool move_path(const std::string& from, const std::string& to, std::string* err) {
  const std::string parent = path_parent(to);
  std::string dir_err;
  if (!parent.empty() && !make_dirs(parent, &dir_err)) {
    if (err) {
      *err = "cannot create directory: " + parent +
             (dir_err.empty() ? "" : " (" + dir_err + ")");
    }
    return false;
  }
#ifdef _WIN32
  if (MoveFileExW(win_path(from).c_str(), win_path(to).c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
    return true;
  }
  if (err) *err = "cannot move '" + from + "' to '" + to + "': " + win_error_text(GetLastError());
  return false;
#else
  if (::rename(from.c_str(), to.c_str()) == 0) return true;
  if (err) *err = "cannot move '" + from + "' to '" + to + "': " + std::strerror(errno);
  return false;
#endif
}

// ---------------------------------------------------------------------------
// AppendFile
// ---------------------------------------------------------------------------
AppendFile::~AppendFile() { close(); }

AppendFile::AppendFile(AppendFile&& other) noexcept
    : handle_(other.handle_),
      open_(other.open_),
      path_(std::move(other.path_)),
      base_size_(other.base_size_),
      written_(other.written_) {
  other.handle_ = -1;
  other.open_ = false;
  other.path_.clear();
  other.base_size_ = 0;
  other.written_ = 0;
}

AppendFile& AppendFile::operator=(AppendFile&& other) noexcept {
  if (this == &other) return *this;
  close();
  handle_ = other.handle_;
  open_ = other.open_;
  path_ = std::move(other.path_);
  base_size_ = other.base_size_;
  written_ = other.written_;
  other.handle_ = -1;
  other.open_ = false;
  other.path_.clear();
  other.base_size_ = 0;
  other.written_ = 0;
  return *this;
}

bool AppendFile::open(const std::string& path, bool truncate) {
  close();
  if (path.empty()) return false;
  const std::string parent = path_parent(path);
  if (!parent.empty()) make_dirs(parent);
  path_ = path;

#ifdef _WIN32
  HANDLE h = CreateFileW(win_path(path).c_str(), FILE_APPEND_DATA,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         truncate ? CREATE_ALWAYS : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  handle_ = reinterpret_cast<std::intptr_t>(h);
#else
  const int flags = O_WRONLY | O_CREAT | (truncate ? O_TRUNC : O_APPEND);
  const int fd = ::open(path.c_str(), flags, 0666);
  if (fd < 0) return false;
  handle_ = static_cast<std::intptr_t>(fd);
#endif
  open_ = true;
  base_size_ = truncate ? 0 : file_size(path);
  written_ = 0;
  return true;
}

bool AppendFile::write(const std::string& data) {
  return write(data.data(), data.size());
}

// The bytes go out as they are: the upload path hands us the socket's own
// buffer, and copying every chunk would double what a 300 MB upload needs.
bool AppendFile::write(const char* data, size_t len) {
  if (!open_) return false;
  if (len == 0) return true;
#ifdef _WIN32
  HANDLE h = reinterpret_cast<HANDLE>(handle_);
  size_t written = 0;
  while (written < len) {
    DWORD chunk = 0;
    const DWORD request = static_cast<DWORD>(std::min<size_t>(len - written, 1u << 20));
    if (!WriteFile(h, data + written, request, &chunk, nullptr) || chunk == 0) return false;
    written += chunk;
  }
  written_ += written;
  return true;
#else
  const int fd = static_cast<int>(handle_);
  size_t written = 0;
  while (written < len) {
    const ssize_t n = ::write(fd, data + written, len - written);
    if (n > 0) {
      written += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    return false;
  }
  written_ += written;
  return true;
#endif
}

void AppendFile::close() {
  if (!open_) return;
#ifdef _WIN32
  CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
  ::close(static_cast<int>(handle_));
#endif
  handle_ = -1;
  open_ = false;
}

uint64_t AppendFile::size() const { return base_size_ + written_; }

// ---------------------------------------------------------------------------
// uploads that arrive in pieces
// ---------------------------------------------------------------------------
//
// The browser sends a file in pieces and the server answers every piece with
// the number of bytes it really stored: that is what a progress bar must be
// drawn from. (The browser's own upload event counts what it handed to its
// local socket, which through a tunnel is nothing like what arrived.)
//
// The pieces wait in a staging file next to the target
// (`.<name>.<upload_id>.part`), so the last step is a rename inside one
// directory: the file appears under its final name only when it is
// complete, and a reader never sees half a file.
//
// The staging file is the whole state of an upload: its size is how many
// bytes the far end really has, and it survives a restart of the server. A
// piece that arrives again (its answer got lost on the way) is written over
// itself, so it lands in the same place.

namespace {

/// An upload that is already complete. The piece that finished it may come
/// again - the answer to it got lost on the way - and it must not start the
/// file over.
struct CommittedUpload {
  std::string path;
  uint64_t bytes = 0;
  int64_t touched_ms = 0;
};

std::mutex& upload_lock() {
  static std::mutex mu;
  return mu;
}

std::map<std::string, CommittedUpload>& committed_uploads() {
  static std::map<std::string, CommittedUpload> uploads;
  return uploads;
}

/// The upload id goes into a file name: it must not be able to walk out of
/// the directory, and two uploads of one file name must not mix.
bool upload_id_ok(const std::string& id) {
  if (id.empty() || id.size() > 32) return false;
  for (char c : id) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_';
    if (!ok) return false;
  }
  return true;
}

/// An upload is remembered for an hour: after that nobody is still asking
/// about it.
constexpr int64_t kUploadForgetMs = 60LL * 60LL * 1000LL;

/// Where the pieces of an upload wait: next to the target, hidden by a dot
/// so an upload in progress does not show up in the directory listing.
std::string upload_part_path(const std::string& target, const std::string& upload_id) {
  return path_join(path_parent(target), "." + path_filename(target) + "." + upload_id + ".part");
}

/// Write `data` at `offset` of `path`.
///
/// The file is cut back to `offset` first: a piece that stopped half way
/// must leave nothing behind, and a piece that comes again must land in the
/// same place. A write that fails half way is cut back to `offset` too, so
/// the far end still holds exactly the bytes it had.
bool upload_write_at(const std::string& path, uint64_t offset,
                     const char* data, size_t len, std::string* err) {
#ifdef _WIN32
  HANDLE h = CreateFileW(win_path(path).c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    if (err) *err = "cannot write " + path;
    return false;
  }
  LARGE_INTEGER pos;
  pos.QuadPart = static_cast<LONGLONG>(offset);
  if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) {
    CloseHandle(h);
    if (err) *err = "cannot write " + path;
    return false;
  }
  size_t written = 0;
  bool ok = true;
  while (written < len) {
    DWORD chunk = 0;
    const DWORD request = static_cast<DWORD>(std::min<size_t>(len - written, 1u << 20));
    if (!WriteFile(h, data + written, request, &chunk, nullptr) || chunk == 0) {
      ok = false;
      break;
    }
    written += chunk;
  }
  if (ok) {
    LARGE_INTEGER end;
    end.QuadPart = static_cast<LONGLONG>(offset + written);
    if (!SetFilePointerEx(h, end, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) ok = false;
  } else {
    // The piece stopped half way: cut the file back to where the piece
    // starts, so the piece that comes again starts from a clean place.
    LARGE_INTEGER back;
    back.QuadPart = static_cast<LONGLONG>(offset);
    SetFilePointerEx(h, back, nullptr, FILE_BEGIN);
    SetEndOfFile(h);
  }
  CloseHandle(h);
  if (!ok && err) *err = "cannot write " + path;
  return ok;
#else
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0666);
  if (fd < 0) {
    if (err) *err = "cannot write " + path;
    return false;
  }
  if (::ftruncate(fd, static_cast<off_t>(offset)) != 0 ||
      ::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0) {
    ::close(fd);
    if (err) *err = "cannot write " + path;
    return false;
  }
  size_t written = 0;
  bool ok = true;
  while (written < len) {
    const ssize_t n = ::write(fd, data + written, len - written);
    if (n > 0) {
      written += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    ok = false;
    break;
  }
  if (ok) {
    if (::ftruncate(fd, static_cast<off_t>(offset + written)) != 0) ok = false;
  } else {
    // The piece stopped half way: cut the file back to where the piece
    // starts, so the piece that comes again starts from a clean place.
    ::ftruncate(fd, static_cast<off_t>(offset));
  }
  ::close(fd);
  if (!ok && err) *err = "cannot write " + path;
  return ok;
#endif
}

}  // namespace

UploadPieceStatus upload_take_piece(const std::string& target,
                                    const std::string& upload_id,
                                    uint64_t offset, uint64_t total,
                                    const char* data, size_t len,
                                    UploadState* out, std::string* err) {
  if (out) *out = UploadState();
  if (target.empty()) {
    if (err) *err = "no target file";
    return UploadPieceStatus::kInvalid;
  }
  if (!upload_id_ok(upload_id)) {
    if (err) *err = "bad upload id";
    return UploadPieceStatus::kInvalid;
  }
  if (total > 0 && offset > total) {
    if (err) *err = "the piece starts past the end of the file";
    return UploadPieceStatus::kInvalid;
  }
  if (total > 0 && offset + len > total) {
    if (err) *err = "the piece reaches past the end of the file";
    return UploadPieceStatus::kInvalid;
  }

  std::lock_guard<std::mutex> lock(upload_lock());
  const int64_t now = now_ms();

  // Already complete? The last answer got lost on the way and the piece
  // came again: say the file is there instead of writing it a second time.
  const std::string key = target + "|" + upload_id;
  auto done = committed_uploads().find(key);
  if (done != committed_uploads().end()) {
    if (out) {
      out->bytes = done->second.bytes;
      out->total = done->second.bytes;
      out->committed = true;
      out->path = done->second.path;
    }
    return UploadPieceStatus::kOk;
  }
  for (auto it = committed_uploads().begin(); it != committed_uploads().end();) {
    if (now - it->second.touched_ms > kUploadForgetMs) {
      committed_uploads().erase(it++);
    } else {
      ++it;
    }
  }

  const std::string part = upload_part_path(target, upload_id);
  const std::string parent = path_parent(part);
  if (!parent.empty() && !make_dirs(parent)) {
    if (err) *err = "cannot create " + parent;
    return UploadPieceStatus::kIoError;
  }

  const uint64_t have = file_size(part);
  if (offset > have) {
    // A hole would be left in the file: the client has to send what is
    // missing first.
    if (out) {
      out->bytes = have;
      out->total = total;
      out->path = part;
    }
    if (err) {
      *err = "the piece starts at " + std::to_string(offset) + " but only " +
             std::to_string(have) + " bytes are stored";
    }
    return UploadPieceStatus::kConflict;
  }

  uint64_t bytes = have;
  if (offset + len > have) {
    // The piece is not all there yet: write it. A piece that comes again
    // lands in the same place.
    if (len > 0) {
      if (!upload_write_at(part, offset, data, len, err)) {
        return UploadPieceStatus::kIoError;
      }
      bytes = offset + len;
    } else if (!path_exists(part)) {
      // An empty file: the staging file still has to exist to be renamed.
      if (!write_file(part, "", false, err)) {
        return UploadPieceStatus::kIoError;
      }
      bytes = offset;
    }
  }
  // else: these bytes are already there (the answer to them got lost).

  const bool whole = (total > 0) ? (bytes >= total) : (len == 0 && offset == 0);
  if (whole) {
    // The whole file is here: it gets its final name now, and only now.
    std::string move_err;
    if (!move_path(part, target, &move_err)) {
      if (err) *err = move_err;
      return UploadPieceStatus::kIoError;
    }
    CommittedUpload entry;
    entry.path = target;
    entry.bytes = bytes;
    entry.touched_ms = now;
    committed_uploads()[key] = entry;
    if (out) {
      out->bytes = bytes;
      out->total = total;
      out->committed = true;
      out->path = target;
    }
    return UploadPieceStatus::kOk;
  }
  if (out) {
    out->bytes = bytes;
    out->total = total;
    out->path = part;
  }
  return UploadPieceStatus::kOk;
}

void upload_cancel(const std::string& target, const std::string& upload_id) {
  if (target.empty() || !upload_id_ok(upload_id)) return;
  std::lock_guard<std::mutex> lock(upload_lock());
  committed_uploads().erase(target + "|" + upload_id);
  remove_path(upload_part_path(target, upload_id), false, nullptr);
}

void upload_drop_stale_parts(const std::string& dir, const std::string& name,
                              const std::string& keep_id) {
  // A browser that goes away half way leaves its pieces behind. They are
  // named after the file they belong to, so the next upload of that name can
  // take the directory back.
  //
  // Only the pieces nobody touched for an hour are thrown away: another
  // upload of the same name may well be running right now.
  std::vector<DirEntryInfo> entries;
  std::string err;
  if (!list_directory(dir, &entries, &err)) return;
  const int64_t cutoff_ms = now_ms() - kUploadForgetMs;
  const std::string prefix = "." + name + ".";
  for (const DirEntryInfo& entry : entries) {
    if (entry.name.size() <= prefix.size() + 5) continue;
    if (entry.name.compare(0, prefix.size(), prefix) != 0) continue;
    if (entry.name.compare(entry.name.size() - 5, 5, ".part") != 0) continue;
    const std::string id =
        entry.name.substr(prefix.size(), entry.name.size() - prefix.size() - 5);
    if (id == keep_id) continue;
    if (!upload_id_ok(id)) continue;   // not one of ours
    int64_t mtime_ms = 0;
    if (!iso8601_to_unix_ms(entry.mtime, &mtime_ms)) continue;
    if (mtime_ms > cutoff_ms) continue;   // somebody is still writing it
    remove_path(entry.path, false, nullptr);
  }
}

// ---------------------------------------------------------------------------
// AtomicFileWriter
// ---------------------------------------------------------------------------
AtomicFileWriter::AtomicFileWriter(const std::string& path) : target_(path) {}

AtomicFileWriter::~AtomicFileWriter() {
  // Not committed: the file is half-written, so it goes away with the writer.
  // A reader must never see it.
  if (!committed_) abort();
}

bool AtomicFileWriter::open(std::string* err) {
  // The temporary file lives next to the target on purpose: rename is only
  // atomic within one filesystem, and %TEMP% frequently is a different one.
  temp_ = atomic_temp_path(target_);
  if (!file_.open(temp_, /*truncate=*/true)) {
    if (err) *err = "cannot create " + temp_;
    temp_.clear();
    return false;
  }
  written_ = 0;
  return true;
}

bool AtomicFileWriter::write(const char* data, size_t len) {
  if (!file_.is_open()) return false;
  if (!file_.write(data, len)) return false;
  written_ += len;
  return true;
}

bool AtomicFileWriter::commit(std::string* err) {
  if (!file_.is_open()) {
    if (err) *err = "the file was never opened";
    return false;
  }
  file_.close();
  // Replace-on-rename: a reader sees either the previous complete file or the
  // new complete one, never a truncated half.
  if (!move_path(temp_, target_, err)) {
    remove_path(temp_, false, nullptr);
    return false;
  }
  committed_ = true;
  temp_.clear();
  return true;
}

void AtomicFileWriter::abort() {
  file_.close();
  if (!committed_ && !temp_.empty()) {
    remove_path(temp_, false, nullptr);
    temp_.clear();
  }
}

}  // namespace tea
