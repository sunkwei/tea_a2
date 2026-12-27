// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_ime_linux.cpp -- the input method and the clipboard (Linux).
//
// The remote support types into the other machine with a **virtual
// keyboard** (uinput).  Two things on that machine get in the way:
//
//   * an **input method** (fcitx5 on KDE, ibus on GNOME) that is on
//     translates what is typed: "hello" comes out as Chinese, because the
//     pinyin is composed into a word - and the candidate window pops up
//     on the machine, which the operator can see in the picture and pick
//     from with the keyboard;
//   * the characters that are not on the keyboard at all (Chinese, an
//     emoji) cannot be typed with keys - they have to come through the
//     clipboard.
//
// Both are handled here, with the ordinary programs of the desktop:
// fcitx5-remote / fcitx-remote / ibus for the input method, and the KDE
// Klipper over D-Bus (or wl-copy / xclip / xsel) for the clipboard.
//
// One thing to be careful about: **gdbus parses its arguments as
// GVariant**, so a text that is handed over raw loses its backslashes
// ("C:\temp" arrives as "C:temp").  The text is therefore quoted as a
// GVariant string before it is handed over.
#include "tunnel_ime_linux.h"

#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace tea_tunnel {

namespace linux_ime {

namespace {

/// How long a program of the desktop may take. They answer at once; a
/// longer time means something is wrong and the program is killed.
constexpr int64_t kProgramTimeoutMs = 5000;

int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

/// Is the program there? (the PATH of the desktop, not of a shell)
bool program_exists(const char* program) {
  const char* path = std::getenv("PATH");
  if (path == nullptr) return false;
  const std::string paths(path);
  std::size_t at = 0;
  while (at <= paths.size()) {
    const std::size_t end = paths.find(':', at);
    const std::string folder =
        paths.substr(at, end == std::string::npos ? std::string::npos : end - at);
    if (!folder.empty()) {
      const std::string full = folder + "/" + program;
      if (::access(full.c_str(), X_OK) == 0) return true;
    }
    if (end == std::string::npos) break;
    at = end + 1;
  }
  return false;
}

/// Run a program and take what it writes to its standard output.
///
/// `input` goes to its standard input (the clipboard programs read their
/// text that way).  The exit code lands in `status` (-1 when the program
/// could not be run at all).
bool run_program(const std::vector<std::string>& words, const std::string& input,
                 std::string* out, int* status) {
  if (out != nullptr) out->clear();
  if (status != nullptr) *status = -1;
  if (words.empty()) return false;

  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  if (::pipe(in_pipe) != 0) return false;
  if (::pipe(out_pipe) != 0) {
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    return false;
  }

  const pid_t child = ::fork();
  if (child < 0) {
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    return false;
  }
  if (child == 0) {
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::dup2(in_pipe[0], STDIN_FILENO);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::freopen("/dev/null", "w", stderr);
    std::vector<char*> argv;
    argv.reserve(words.size() + 1);
    for (const std::string& word : words) argv.push_back(const_cast<char*>(word.c_str()));
    argv.push_back(nullptr);
    ::execvp(argv[0], argv.data());
    ::_exit(127);
  }

  ::close(in_pipe[0]);
  ::close(out_pipe[1]);

  // The text goes in while the program answers: a program that writes a
  // lot while it waits for its input would otherwise fill the pipe and
  // wait for us.
  if (!input.empty()) {
    std::size_t written = 0;
    while (written < input.size()) {
      const ssize_t n = ::write(in_pipe[1], input.data() + written, input.size() - written);
      if (n > 0) {
        written += static_cast<std::size_t>(n);
      } else if (n < 0 && errno != EINTR) {
        break;
      }
    }
  }
  ::close(in_pipe[1]);

  char buffer[4096];
  ssize_t n = 0;
  while ((n = ::read(out_pipe[0], buffer, sizeof(buffer))) > 0) {
    if (out != nullptr) out->append(buffer, static_cast<std::size_t>(n));
  }
  ::close(out_pipe[0]);

  int wait_status = 0;
  const int64_t deadline = now_ms() + kProgramTimeoutMs;
  while (true) {
    const pid_t done = ::waitpid(child, &wait_status, WNOHANG);
    if (done == child) break;
    if (done < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (now_ms() > deadline) {
      // The program hangs: kill it rather than hold the tunnel up.
      ::kill(child, SIGKILL);
      ::waitpid(child, &wait_status, 0);
      return false;
    }
    // Nothing to do but wait; the program answers at once.
    ::usleep(2000);
  }
  if (status != nullptr) {
    *status = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : -1;
  }
  return true;
}

/// The text without the spaces around it.
std::string trimmed(const std::string& text) {
  std::size_t at = 0;
  while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) at++;
  std::size_t end = text.size();
  while (end > at && std::isspace(static_cast<unsigned char>(text[end - 1]))) end--;
  return text.substr(at, end - at);
}

/// The text as a GVariant string literal.
///
/// gdbus reads its arguments as GVariant, so a text with a backslash in
/// it has to be written as one ("C:\\temp"), or the backslash is read as
/// the start of an escape and disappears.
std::string gvariant_quote(const std::string& text) {
  std::string out = "\"";
  for (const char raw : text) {
    const unsigned char ch = static_cast<unsigned char>(raw);
    switch (raw) {
      case '\\': out += "\\\\"; break;
      case '"': out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\t': out += "\\t"; break;
      case '\r': out += "\\r"; break;
      default:
        if (ch < 0x20) {
          char buffer[8];
          std::snprintf(buffer, sizeof(buffer), "\\u%04x", ch);
          out += buffer;
        } else {
          out += raw;
        }
    }
  }
  out += "\"";
  return out;
}

/// The text of a GVariant string literal, with the escapes undone.
std::string gvariant_unquote(const std::string& literal) {
  std::string out;
  std::size_t at = 0;
  while (at < literal.size()) {
    const char raw = literal[at];
    if (raw != '\\' || at + 1 >= literal.size()) {
      out += raw;
      at++;
      continue;
    }
    const char next = literal[at + 1];
    at += 2;
    switch (next) {
      case 'n': out += '\n'; break;
      case 't': out += '\t'; break;
      case 'r': out += '\r'; break;
      case 'b': out += '\b'; break;
      case 'f': out += '\f'; break;
      case '0': out += '\0'; break;
      case 'u': {
        // \uXXXX: four digits of the code point.
        if (at + 4 <= literal.size()) {
          const std::string digits = literal.substr(at, 4);
          const unsigned long code = std::strtoul(digits.c_str(), nullptr, 16);
          at += 4;
          if (code >= 0x10000 && code <= 0x10FFFF) {
            // A code point outside the basic plane takes two UTF-16 units.
            const unsigned long first = 0xD800 + ((code - 0x10000) >> 10);
            const unsigned long second = 0xDC00 + ((code - 0x10000) & 0x3FF);
            out += static_cast<char>(first & 0xFF);
            out += static_cast<char>((first >> 8) & 0xFF);
            out += static_cast<char>(second & 0xFF);
            out += static_cast<char>((second >> 8) & 0xFF);
          } else if (code < 0x10000) {
            out += static_cast<char>(code & 0xFF);
            out += static_cast<char>((code >> 8) & 0xFF);
          }
        }
        break;
      }
      default:
        // \\, \' and the like: the character itself.
        out += next;
    }
  }
  return out;
}

/// The text of a GVariant string inside gdbus' answer.
///
/// gdbus answers with the value it read: ('hello',) - the quotes are
/// GVariant's own.
std::string gvariant_value(const std::string& answer) {
  const std::size_t first = answer.find('\'');
  if (first == std::string::npos) return "";
  const std::size_t last = answer.rfind('\'');
  if (last <= first) return "";
  return gvariant_unquote(answer.substr(first + 1, last - first - 1));
}

/// The engine ibus was in, so that it can be put back.
std::string& ibus_engine() {
  static std::string engine;
  return engine;
}

}  // namespace

bool probe(ImeInfo* out) {
  if (out == nullptr) return false;
  *out = ImeInfo{};

  // fcitx5 and fcitx4 answer the same way: a number (0 = not running,
  // 1 = inactive, 2 = on) and they are switched with -c and -o.
  struct Fcitx {
    const char* program;
    const char* kind;
  };
  const Fcitx kFcitx[] = {
      {"fcitx5-remote", "fcitx5"},
      {"fcitx-remote", "fcitx4"},
  };
  for (const Fcitx& fcitx : kFcitx) {
    if (!program_exists(fcitx.program)) continue;
    std::string answer;
    int status = -1;
    if (!run_program({fcitx.program}, "", &answer, &status) || status != 0) continue;
    const std::string text = trimmed(answer);
    if (text.empty() || !std::isdigit(static_cast<unsigned char>(text[0]))) continue;
    out->kind = fcitx.kind;
    out->supported = true;
    // 2 is the only state that translates what is typed.
    out->active = text[0] == '2';
    return true;
  }

  // ibus has no on/off: its input methods are engines, and the plain
  // keyboard ("xkb:us::eng") is the one that does not translate.
  if (program_exists("ibus")) {
    std::string answer;
    int status = -1;
    if (run_program({"ibus", "engine"}, "", &answer, &status) && status == 0) {
      const std::string engine = trimmed(answer);
      if (!engine.empty()) {
        out->kind = "ibus";
        out->supported = true;
        out->active = engine.rfind("xkb:", 0) != 0;
        if (out->active) ibus_engine() = engine;
        return true;
      }
    }
  }
  return true;
}

bool set_active(bool active, std::string* err) {
  ImeInfo info;
  probe(&info);
  if (info.kind.empty()) {
    if (err) *err = "there is no input method on this machine";
    return false;
  }

  if (info.kind == "fcitx5" || info.kind == "fcitx4") {
    const std::string program =
        info.kind == "fcitx5" ? "fcitx5-remote" : "fcitx-remote";
    int status = -1;
    if (!run_program({program, active ? "-o" : "-c"}, "", nullptr, &status) || status != 0) {
      if (err) *err = "the input method did not take the command";
      return false;
    }
    return true;
  }

  if (info.kind == "ibus") {
    // The plain keyboard is the engine that does not translate; the
    // engine that was in use is the one to go back to.
    const std::string engine = active ? ibus_engine() : std::string("xkb:us::eng");
    if (engine.empty()) {
      if (err) *err = "ibus: there is no engine to go back to";
      return false;
    }
    int status = -1;
    if (!run_program({"ibus", "engine", engine}, "", nullptr, &status) || status != 0) {
      if (err) *err = "ibus did not take the engine";
      return false;
    }
    return true;
  }

  if (err) *err = "this input method cannot be switched";
  return false;
}

bool write_clipboard(const std::string& text, std::string* err) {
  // The KDE Klipper: it is there on every KDE desktop, and it needs no
  // program to be installed.
  if (program_exists("gdbus")) {
    int status = -1;
    const std::vector<std::string> words = {
        "gdbus", "call", "--session", "--dest", "org.kde.klipper",
        "--object-path", "/klipper", "--method",
        "org.kde.klipper.klipper.setClipboardContents", gvariant_quote(text)};
    if (run_program(words, "", nullptr, &status) && status == 0) return true;
  }

  // The plain Wayland and X11 programs.
  struct Program {
    const char* program;
    std::vector<std::string> words;
  };
  const std::vector<Program> kPrograms = {
      {"wl-copy", {"wl-copy"}},
      {"xclip", {"xclip", "-selection", "clipboard"}},
      {"xsel", {"xsel", "--clipboard", "--input"}},
  };
  for (const Program& program : kPrograms) {
    if (!program_exists(program.program)) continue;
    int status = -1;
    if (run_program(program.words, text, nullptr, &status) && status == 0) return true;
  }

  if (err) {
    *err = "no clipboard program could be used (klipper, wl-copy, xclip or xsel)";
  }
  return false;
}

void restore_clipboard_later(const std::string& previous, const std::string& ours) {
  // The paste is read a moment after the keys went in, so the old text
  // goes back a little later - and only when the clipboard still holds
  // our text.
  std::thread([previous, ours]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    std::string current;
    if (!read_clipboard(&current)) return;
    if (current != ours) return;  // the person copied something else
    std::string err;
    write_clipboard(previous, &err);
  }).detach();
}

bool read_clipboard(std::string* out) {
  if (out == nullptr) return false;
  out->clear();
  if (program_exists("gdbus")) {
    std::string answer;
    int status = -1;
    const std::vector<std::string> words = {
        "gdbus", "call", "--session", "--dest", "org.kde.klipper",
        "--object-path", "/klipper", "--method",
        "org.kde.klipper.klipper.getClipboardContents"};
    if (run_program(words, "", &answer, &status) && status == 0) {
      *out = gvariant_value(answer);
      return true;
    }
  }
  struct Program {
    const char* program;
    std::vector<std::string> words;
  };
  const std::vector<Program> kPrograms = {
      {"wl-paste", {"wl-paste", "--no-newline"}},
      {"xclip", {"xclip", "-selection", "clipboard", "-o"}},
  };
  for (const Program& program : kPrograms) {
    if (!program_exists(program.program)) continue;
    int status = -1;
    if (run_program(program.words, "", out, &status) && status == 0) return true;
  }
  return false;
}

}  // namespace linux_ime

}  // namespace tea_tunnel
