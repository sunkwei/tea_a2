// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_desktop_linux.cpp -- this machine's screen (Linux).
//
// The picture: the compositor's own screenshot program. On Wayland only
// the compositor knows what is on the screen - a rootless XWayland server
// sees the X11 programs and nothing else - so the picture has to come
// from there. Which program that is depends on the compositor:
//
//   spectacle       KDE (Plasma)
//   grim            wlroots (Sway, Hyprland, ...)
//   gnome-screenshot  GNOME
//   maim            the ones that have it
//
// All of them write a PNG, which tunnel_png.cpp reads.
//
// The mouse and the keyboard: a virtual device in the kernel
// (/dev/uinput). Its events are *real* input events, so every program
// sees them: the compositor hands them to the client that has the focus,
// Wayland programs included. XTest would stop at the XWayland boundary
// and reach nothing but the X11 programs.
//
// The keyboard uses the kernel's key codes, not the Windows virtual key
// codes the browser sends: the letters come out as the text (the layout
// of this machine is read from the X server, which gets it from the
// compositor), and the named keys are translated one by one.
#include "tunnel_desktop.h"

#include <nlohmann/json.hpp>

#ifndef _WIN32

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "tunnel_ime_linux.h"
#include "tunnel_png.h"

namespace tea_tunnel {

namespace linux_backend {

using json = nlohmann::json;

// --- the screenshot programs ----------------------------------------------

/// How long a screenshot program may take. Longer than that and it is
/// killed: a program that waits for something must not hold the tunnel
/// up.
constexpr int64_t kScreenshotTimeoutMs = 15000;

int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct ScreenshotTool {
  const char* program;
  const char* arguments;   // the file name is added at the end
};

// The first one that is installed wins. Every program writes the file
// where it is told to, so the name goes at the end of the arguments.
//
// The order matters a little: the ones that work on both X11 and Wayland
// come first, then the Wayland-only ones, then the X11-only ones. A
// program that is not installed is simply skipped.
const ScreenshotTool kTools[] = {
    {"spectacle", "-b -n -f -p -o"},            // KDE: X11 and Wayland
    {"gnome-screenshot", "-f -o"},               // GNOME: X11 and Wayland
    {"grim", "-"},                               // wlroots: Wayland only
    {"maim", "-"},                               // X11
    {"scrot", "-o"},                             // X11
};

/// How long the picture file may take to become a whole PNG.
///
/// The program that was started is often gone before the picture is
/// there: when the program is already running, the new one only hands
/// the request over and exits (KDE's Spectacle does that over D-Bus),
/// and the running one writes the file a moment later. So the file is
/// watched for a while instead of being read right away.
constexpr int64_t kPictureWaitMs = 4000;

/// How long a program that failed gets: it is not going to produce
/// anything, so there is no point in waiting long.
constexpr int64_t kFailedPictureWaitMs = 1500;

bool program_exists(const char* program) {
  const char* path = std::getenv("PATH");
  if (path == nullptr) return false;
  const std::string paths(path);
  std::size_t at = 0;
  while (at <= paths.size()) {
    const std::size_t end = paths.find(':', at);
    const std::string folder = paths.substr(at, end == std::string::npos ? std::string::npos : end - at);
    if (!folder.empty()) {
      const std::string full = folder + "/" + program;
      if (::access(full.c_str(), X_OK) == 0) return true;
    }
    if (end == std::string::npos) break;
    at = end + 1;
  }
  return false;
}

/// The compositor's screenshot program needs to know which Wayland display
/// to talk to. When the sidecar is started from a service (systemd, cron)
/// that variable is often not set, and the program then aborts instead of
/// taking the picture - so it is looked up here: the socket in the
/// runtime directory is the display.
void ensure_wayland_display() {
  if (std::getenv("WAYLAND_DISPLAY") != nullptr) return;
  const char* runtime = std::getenv("XDG_RUNTIME_DIR");
  if (runtime == nullptr || *runtime == '\0') return;
  const std::string folder(runtime);
  // wayland-0, wayland-1, ... : the first one that is there wins.
  for (int index = 0; index < 16; index++) {
    const std::string name = folder + "/wayland-" + std::to_string(index);
    if (::access(name.c_str(), F_OK) != 0) continue;
    ::setenv("WAYLAND_DISPLAY", ("wayland-" + std::to_string(index)).c_str(), 1);
    return;
  }
}

/// Wait until the file the screenshot program wrote is a whole PNG.
///
/// False when it does not become one in time (or when it is there but
/// is not a PNG at all - that will not change into one).
bool wait_for_picture(const std::string& path, int64_t timeout_ms) {
  const int64_t deadline = now_ms() + timeout_ms;
  while (true) {
    const PngFileState state = png_file_state(path);
    if (state == PngFileState::kComplete) return true;
    // A file that is there but does not begin with a PNG will not become
    // one: waiting for it would only waste the time.
    if (state == PngFileState::kGarbage) return false;
    if (now_ms() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

/// Take a picture with the compositor's program. The picture lands in
/// `path` as a PNG.
///
/// The program is not always the one that writes the file: when it is
/// already running, the one that is started here only hands the request
/// over and goes away, and the file is written a moment later by the
/// other one. So the file is waited for - and it has to be a **whole**
/// PNG, not a picture that is still being written.
bool take_picture(const ScreenshotTool& tool, const std::string& path, std::string* err) {
  ensure_wayland_display();
  // The file of the last picture is removed first: a program that fails
  // leaves the old one behind, and that would look like a picture.
  ::unlink(path.c_str());
  // The program is run without a shell, so the file name needs no quoting.
  std::vector<std::string> parts;
  const std::string args(tool.arguments);
  std::size_t at = 0;
  while (at < args.size()) {
    const std::size_t end = args.find(' ', at);
    parts.push_back(args.substr(at, end == std::string::npos ? std::string::npos : end - at));
    if (end == std::string::npos) break;
    at = end + 1;
  }

  pid_t child = ::fork();
  if (child < 0) {
    if (err) *err = "cannot start the screenshot program";
    return false;
  }
  if (child == 0) {
    // The child: run the program with the file name at the end.
    std::vector<std::string> words;
    words.emplace_back(tool.program);
    for (std::string& part : parts) words.push_back(part);
    words.push_back(path);
    std::vector<char*> argv;
    for (std::string& word : words) argv.push_back(&word[0]);
    argv.push_back(nullptr);
    // A program that writes to the terminal would mess the output up.
    ::freopen("/dev/null", "w", stderr);
    ::execvp(tool.program, argv.data());
    ::_exit(127);
  }

  // The program is given a **deadline**: one that waits for something
  // (a picture of a window that is not there, a tool that asks a
  // question) must not hold the whole tunnel up.
  const int64_t deadline = now_ms() + kScreenshotTimeoutMs;
  int status = 0;
  bool finished = false;
  while (true) {
    const pid_t done = ::waitpid(child, &status, WNOHANG);
    if (done == child) {
      finished = true;
      break;
    }
    if (done < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (now_ms() > deadline) {
      ::kill(child, SIGKILL);
      ::waitpid(child, &status, 0);
      if (err) {
        *err = std::string("the screenshot program (") + tool.program + ") did not finish in time";
      }
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  if (!finished) {
    if (err) *err = "the screenshot program did not finish";
    return false;
  }
  // Some of these programs abort (a core dump) when they cannot talk to
  // the compositor, so the exit code alone does not tell whether there is
  // a picture: the file is what counts.
  //
  // And the file can still be on its way (see above), so it is waited
  // for. A program that failed is given less time: it is not going to
  // produce anything.
  const bool failed = !WIFEXITED(status) || WEXITSTATUS(status) != 0;
  const int64_t wait_ms = failed ? kFailedPictureWaitMs : kPictureWaitMs;
  if (!wait_for_picture(path, wait_ms)) {
    if (err) {
      *err = std::string("the screenshot program (") + tool.program + ") did not work";
    }
    return false;
  }
  return true;
}

// --- the primary screen ----------------------------------------------------

/// A rectangle on the screen, in the **physical** pixels of the picture
/// (the pixels the screenshot program writes).
struct ScreenRect {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
};

/// Run a program and take what it writes to stdout. False when the
/// program could not be run or did not finish well.
bool run_capture(std::vector<std::string> words, std::string* out) {
  out->clear();
  int pipe_fds[2];
  if (::pipe(pipe_fds) != 0) return false;
  pid_t child = ::fork();
  if (child < 0) {
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
    return false;
  }
  if (child == 0) {
    ::close(pipe_fds[0]);
    ::dup2(pipe_fds[1], STDOUT_FILENO);
    ::close(pipe_fds[1]);
    ::freopen("/dev/null", "w", stderr);
    std::vector<char*> argv;
    for (std::string& word : words) argv.push_back(&word[0]);
    argv.push_back(nullptr);
    ::execvp(argv[0], argv.data());
    ::_exit(127);
  }
  ::close(pipe_fds[1]);
  char buffer[4096];
  ssize_t n = 0;
  while ((n = ::read(pipe_fds[0], buffer, sizeof(buffer))) > 0) {
    out->append(buffer, static_cast<std::size_t>(n));
    if (out->size() > 256 * 1024) break;   // more than we need
  }
  ::close(pipe_fds[0]);
  // The same deadline as for the screenshot programs: a tool that hangs
  // (it waits for a window that never comes) must not hold the tunnel up.
  const int64_t deadline = now_ms() + kScreenshotTimeoutMs;
  int status = 0;
  while (true) {
    const pid_t done = ::waitpid(child, &status, WNOHANG);
    if (done == child) break;
    if (done < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (now_ms() > deadline) {
      ::kill(child, SIGKILL);
      ::waitpid(child, &status, 0);
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/// The colour codes are in the way when the output is parsed.
std::string strip_ansi(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); i++) {
    if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '[') {
      i += 2;
      while (i < text.size() && text[i] != 'm') i++;
      continue;
    }
    out.push_back(text[i]);
  }
  return out;
}

/// The primary screen on a Plasma (Wayland or X11) desktop.
///
/// `kscreen-doctor -o --json` says, per output, where it sits, how big
/// it is and how much it is scaled. The **size** in it is already the
/// physical size (it comes from the mode), and the **position** is
/// logical, so it is multiplied by the scale to get the offset in the
/// picture's pixels.
///
/// The primary output is the one with the lowest priority (that is how
/// Plasma picks it), and the one that is enabled and connected.
bool detect_kde_primary(ScreenRect* out) {
  if (!program_exists("kscreen-doctor")) return false;
  std::string text;
  if (!run_capture({"kscreen-doctor", "-o", "--json"}, &text)) return false;
  // The JSON is followed by the same information in colours; only the
  // JSON part is taken (the braces are counted).
  const std::size_t start = text.find('{');
  if (start == std::string::npos) return false;
  int depth = 0;
  bool in_string = false;
  std::size_t end = std::string::npos;
  for (std::size_t i = start; i < text.size(); i++) {
    const char c = text[i];
    if (in_string) {
      if (c == '\\') {
        i++;
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }
    if (c == '"') {
      in_string = true;
    } else if (c == '{') {
      depth++;
    } else if (c == '}') {
      depth--;
      if (depth == 0) {
        end = i + 1;
        break;
      }
    }
  }
  if (end == std::string::npos) return false;

  json parsed;
  try {
    parsed = json::parse(text.substr(start, end - start));
  } catch (const std::exception&) {
    return false;
  }
  if (!parsed.is_object() || !parsed.contains("outputs") || !parsed["outputs"].is_array()) {
    return false;
  }
  const json& outputs = parsed["outputs"];
  bool have = false;
  int best_priority = 0;
  for (const json& output : outputs) {
    if (!output.is_object()) continue;
    if (!output.value("enabled", false)) continue;
    if (!output.value("connected", false)) continue;
    if (!output.contains("size") || !output["size"].is_object()) continue;
    const int width = output["size"].value("width", 0);
    const int height = output["size"].value("height", 0);
    if (width <= 0 || height <= 0) continue;
    const int priority = output.value("priority", 1000);
    if (have && priority >= best_priority) continue;
    const double scale = output.value("scale", 1.0);
    const double factor = scale > 0.0 ? scale : 1.0;
    int x = 0;
    int y = 0;
    if (output.contains("pos") && output["pos"].is_object()) {
      // **Down**, not to the nearest: the logical position multiplied by
      // the scale can be a bit over the real one (1746 * 1.1 = 1920.6),
      // and rounding up would put the screen one pixel past the edge of
      // the picture - the picture would then not fit and the whole
      // virtual desktop would be shown instead of the one screen.
      x = static_cast<int>(std::floor(output["pos"].value("x", 0.0) * factor));
      y = static_cast<int>(std::floor(output["pos"].value("y", 0.0) * factor));
    }
    out->x = x;
    out->y = y;
    out->width = width;
    out->height = height;
    best_priority = priority;
    have = true;
  }
  return have;
}

/// The primary screen on a Plasma desktop, read from the text output.
/// Used when the JSON is not there.
bool detect_kde_primary_text(ScreenRect* out) {
  std::string text;
  if (!run_capture({"kscreen-doctor", "-o"}, &text)) return false;
  text = strip_ansi(text);

  // The output is in blocks: "Output: <id> <name> <uuid>" starts one.
  struct Block {
    int priority = 1000;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    double scale = 1.0;
    bool enabled = false;
    bool connected = false;
  };
  std::vector<Block> blocks;
  bool in_block = false;
  std::size_t at = 0;
  while (at <= text.size()) {
    const std::size_t end = text.find('\n', at);
    const std::string line =
        text.substr(at, end == std::string::npos ? std::string::npos : end - at);
    if (line.rfind("Output:", 0) == 0) {
      blocks.push_back(Block());
      in_block = true;
    } else if (in_block && !blocks.empty()) {
      Block& block = blocks.back();
      const std::string trimmed = [&]() {
        std::size_t start = line.find_first_not_of(" \t\r");
        if (start == std::string::npos) return std::string();
        std::size_t stop = line.find_last_not_of(" \t\r");
        return line.substr(start, stop - start + 1);
      }();
      if (trimmed == "enabled") {
        block.enabled = true;
      } else if (trimmed == "connected") {
        block.connected = true;
      } else if (trimmed.rfind("priority ", 0) == 0) {
        block.priority = std::atoi(trimmed.c_str() + 9);
      } else if (trimmed.rfind("Scale:", 0) == 0) {
        block.scale = std::atof(trimmed.c_str() + 6);
      } else if (trimmed.rfind("Geometry:", 0) == 0) {
        // "Geometry: 0,0 1746x982"
        int gx = 0, gy = 0, gw = 0, gh = 0;
        if (std::sscanf(trimmed.c_str() + 9, "%d,%d %dx%d", &gx, &gy, &gw, &gh) == 4) {
          block.x = gx;
          block.y = gy;
          block.width = gw;
          block.height = gh;
        }
      }
    }
    if (end == std::string::npos) break;
    at = end + 1;
  }

  const Block* best = nullptr;
  for (const Block& block : blocks) {
    if (!block.enabled || !block.connected) continue;
    if (block.width <= 0 || block.height <= 0) continue;
    if (best == nullptr || block.priority < best->priority) best = &block;
  }
  if (best == nullptr) return false;
  const double scale = best->scale > 0.0 ? best->scale : 1.0;
  out->x = static_cast<int>(std::floor(best->x * scale));
  out->y = static_cast<int>(std::floor(best->y * scale));
  out->width = static_cast<int>(std::lround(best->width * scale));
  out->height = static_cast<int>(std::lround(best->height * scale));
  return out->width > 0 && out->height > 0;
}


/// The primary screen on an X11 desktop.
///
/// `xrandr --current` says, per output, where it sits. There is no
/// scaling in X11 (the applications do that themselves), so the numbers
/// are already the pixels of the picture.
bool detect_x11_primary(ScreenRect* out) {
  if (!program_exists("xrandr")) return false;
  if (std::getenv("DISPLAY") == nullptr) return false;
  std::string text;
  if (!run_capture({"xrandr", "--current"}, &text)) return false;

  bool have_primary = false;
  bool have_any = false;
  ScreenRect primary{};
  ScreenRect any{};
  std::size_t at = 0;
  while (at <= text.size()) {
    const std::size_t end = text.find('\n', at);
    const std::string line =
        text.substr(at, end == std::string::npos ? std::string::npos : end - at);
    // "eDP-1 connected primary 1920x1080+0+0 (normal left ...)"
    std::size_t pos = line.find(" connected ");
    if (pos != std::string::npos) {
      const bool is_primary = line.find(" primary ") != std::string::npos;
      int width = 0, height = 0, x = 0, y = 0;
      // The geometry is the first "WxH+X+Y" after the name.
      std::size_t geom = line.find_first_of("0123456789", pos);
      if (geom != std::string::npos) {
        if (std::sscanf(line.c_str() + geom, "%dx%d+%d+%d", &width, &height, &x, &y) == 4 &&
            width > 0 && height > 0) {
          ScreenRect rect{x, y, width, height};
          if (is_primary && !have_primary) {
            primary = rect;
            have_primary = true;
          }
          if (!have_any) {
            any = rect;
            have_any = true;
          }
        }
      }
    }
    if (end == std::string::npos) break;
    at = end + 1;
  }
  if (have_primary) {
    *out = primary;
    return true;
  }
  if (have_any) {
    *out = any;
    return true;
  }
  return false;
}

/// The primary screen, in the pixels of the picture.
///
/// When nothing can be said (a compositor we do not know, a nested
/// session), the whole picture is the screen: that is what a single
/// screen is anyway.
ScreenRect primary_screen() {
  ScreenRect rect;
  if (std::getenv("A2_DESKTOP_DEBUG") != nullptr) {
    ScreenRect kde;
    ScreenRect x11;
    const bool have_kde = detect_kde_primary(&kde);
    const bool have_x11 = detect_x11_primary(&x11);
    std::fprintf(stderr, "desktop: the primary screen: kde=%d", have_kde ? 1 : 0);
    if (have_kde) {
      std::fprintf(stderr, " (%d,%d %dx%d)", kde.x, kde.y, kde.width, kde.height);
    }
    std::fprintf(stderr, ", x11=%d", have_x11 ? 1 : 0);
    if (have_x11) {
      std::fprintf(stderr, " (%d,%d %dx%d)", x11.x, x11.y, x11.width, x11.height);
    }
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
  }
  // The JSON of kscreen-doctor first (the sizes in it are exact), then
  // its text, then X11.
  if (detect_kde_primary(&rect)) return rect;
  if (detect_kde_primary_text(&rect)) return rect;
  if (detect_x11_primary(&rect)) return rect;
  // Nothing could be said: the whole picture is the screen (that is
  // what a single screen is anyway).
  return ScreenRect{};
}

/// Cut a part out of a picture. The rectangle is in the picture's own
/// pixels.
/// Cut a part out of a picture. The rectangle is in the picture's own
/// pixels.
///
/// When the rectangle does not fit, the two do not speak the same
/// pixels: the picture is one screen only (the tool took that one), or
/// the picture is in logical pixels while the rectangle is in physical
/// ones (or the other way round). In that case the rectangle is scaled
/// onto the picture by the ratio of the sizes - that is what the two
/// mean when the picture is one screen.
bool crop_image(const PngImage& image, ScreenRect rect, PngImage* out) {
  if (rect.width <= 0 || rect.height <= 0) return false;
  // A pixel over the edge is not a reason to give up: the rectangle is
  // pulled back into the picture (a pixel of rounding must not cost the
  // whole screen).
  if (rect.width <= image.width && rect.height <= image.height) {
    if (rect.x < 0) rect.x = 0;
    if (rect.y < 0) rect.y = 0;
    if (rect.x + rect.width > image.width) rect.x = image.width - rect.width;
    if (rect.y + rect.height > image.height) rect.y = image.height - rect.height;
  }
  if (rect.x < 0 || rect.y < 0 || rect.x + rect.width > image.width ||
      rect.y + rect.height > image.height) {
    // The picture is not the whole virtual desktop, or the two are in
    // different pixels. Try the ratio: the picture is the primary
    // screen, just counted in other pixels.
    const double factor_x = static_cast<double>(image.width) / rect.width;
    const double factor_y = static_cast<double>(image.height) / rect.height;
    if (factor_x > 0.05 && factor_x < 20.0 && factor_y > 0.05 && factor_y < 20.0) {
      ScreenRect scaled;
      scaled.x = static_cast<int>(std::lround(rect.x * factor_x));
      scaled.y = static_cast<int>(std::lround(rect.y * factor_y));
      scaled.width = static_cast<int>(std::lround(rect.width * factor_x));
      scaled.height = static_cast<int>(std::lround(rect.height * factor_y));
      if (scaled.x >= 0 && scaled.y >= 0 && scaled.x + scaled.width <= image.width &&
          scaled.y + scaled.height <= image.height && scaled.width > 0 && scaled.height > 0) {
        std::fprintf(stderr,
                     "desktop: the primary screen (%d,%d %dx%d) does not fit the picture "
                     "(%dx%d): it is scaled onto it (%.2f)\n",
                     rect.x, rect.y, rect.width, rect.height, image.width, image.height,
                     factor_x);
        std::fflush(stderr);
        rect = scaled;
      } else {
        std::fprintf(stderr,
                     "desktop: the primary screen (%d,%d %dx%d) does not fit the picture "
                     "(%dx%d): the whole picture is used\n",
                     rect.x, rect.y, rect.width, rect.height, image.width, image.height);
        std::fflush(stderr);
        return false;
      }
    } else {
      std::fprintf(stderr,
                   "desktop: the primary screen (%d,%d %dx%d) does not fit the picture "
                   "(%dx%d): the whole picture is used\n",
                   rect.x, rect.y, rect.width, rect.height, image.width, image.height);
      std::fflush(stderr);
      return false;
    }
  }
  out->width = rect.width;
  out->height = rect.height;
  out->bgra.resize(static_cast<std::size_t>(rect.width) * static_cast<std::size_t>(rect.height) * 4);
  for (int y = 0; y < rect.height; y++) {
    const std::size_t from = (static_cast<std::size_t>(rect.y + y) * image.width + rect.x) * 4;
    const std::size_t to = static_cast<std::size_t>(y) * rect.width * 4;
    std::memcpy(&out->bgra[to], &image.bgra[from],
                static_cast<std::size_t>(rect.width) * 4);
  }
  return true;
}

// --- the keyboard ---------------------------------------------------------

/// The kernel's key codes for the keys the browser names. The browser
/// sends the Windows virtual key code (13 = Enter, 9 = Tab, ...), which
/// is what the numbers here are.
struct NamedKey {
  int vk;          // the Windows virtual key code
  int code;        // the kernel's code
};

const NamedKey kNamedKeys[] = {
    {13, KEY_ENTER},    {9, KEY_TAB},        {27, KEY_ESC},
    {8, KEY_BACKSPACE}, {46, KEY_DELETE},   {36, KEY_HOME},
    {35, KEY_END},      {33, KEY_PAGEUP},   {34, KEY_PAGEDOWN},
    {38, KEY_UP},       {40, KEY_DOWN},     {37, KEY_LEFT},
    {39, KEY_RIGHT},    {16, KEY_LEFTSHIFT},{17, KEY_LEFTCTRL},
    {18, KEY_LEFTALT},
};

/// The US layout: what every key produces without and with shift.
///
/// The kernel numbers the keys by the place they have on the board and
/// not by the alphabet - 'a' is 30, 'b' is 48 and 'z' is 44 - so every
/// letter has to be named one by one.  Counting from KEY_A would give
/// the wrong key for 25 of the 26 letters.
struct UsKey {
  char plain;      // what the key types
  char shifted;    // and what it types with shift
  int code;        // the kernel's code for the key
};

const UsKey kUsKeys[] = {
    {'a', 'A', KEY_A}, {'b', 'B', KEY_B}, {'c', 'C', KEY_C}, {'d', 'D', KEY_D},
    {'e', 'E', KEY_E}, {'f', 'F', KEY_F}, {'g', 'G', KEY_G}, {'h', 'H', KEY_H},
    {'i', 'I', KEY_I}, {'j', 'J', KEY_J}, {'k', 'K', KEY_K}, {'l', 'L', KEY_L},
    {'m', 'M', KEY_M}, {'n', 'N', KEY_N}, {'o', 'O', KEY_O}, {'p', 'P', KEY_P},
    {'q', 'Q', KEY_Q}, {'r', 'R', KEY_R}, {'s', 'S', KEY_S}, {'t', 'T', KEY_T},
    {'u', 'U', KEY_U}, {'v', 'V', KEY_V}, {'w', 'W', KEY_W}, {'x', 'X', KEY_X},
    {'y', 'Y', KEY_Y}, {'z', 'Z', KEY_Z},
    {'1', '!', KEY_1}, {'2', '@', KEY_2}, {'3', '#', KEY_3}, {'4', '$', KEY_4},
    {'5', '%', KEY_5}, {'6', '^', KEY_6}, {'7', '&', KEY_7}, {'8', '*', KEY_8},
    {'9', '(', KEY_9}, {'0', ')', KEY_0},
    {'-', '_', KEY_MINUS}, {'=', '+', KEY_EQUAL}, {'[', '{', KEY_LEFTBRACE},
    {']', '}', KEY_RIGHTBRACE}, {'\\', '|', KEY_BACKSLASH}, {';', ':', KEY_SEMICOLON},
    {'\'', '"', KEY_APOSTROPHE}, {'`', '~', KEY_GRAVE}, {',', '<', KEY_COMMA},
    {'.', '>', KEY_DOT}, {'/', '?', KEY_SLASH}, {' ', ' ', KEY_SPACE},
};

/// The key code of a character, and whether shift has to be held down.
bool key_for_char(char c, int* code, bool* shift) {
  for (const auto& key : kUsKeys) {
    if (c == key.plain) {
      *code = key.code;
      *shift = false;
      return true;
    }
    if (c == key.shifted) {
      *code = key.code;
      *shift = true;
      return true;
    }
  }
  return false;
}

// --- the virtual device ----------------------------------------------------

/// A virtual input device in the kernel (/dev/uinput).
///
/// It is created when it is needed and destroyed again right after: the
/// kernel forgets it, the compositor notices the new device and takes it
/// into account. The pointer is an **absolute** device (the axes are the
/// pixels of the screen), so a click on a pixel of the picture lands on
/// that pixel.
class VirtualDevice {
 public:
  ~VirtualDevice() { close(); }

  /// A device with absolute axes (the pointer) and buttons.
  bool create_pointer(int width, int height, std::string* err) {
    name_ = "a2-virtual-mouse";
    // The axes are the pixels of the screen.
    abs_max_[ABS_X] = width > 0 ? width - 1 : 0;
    abs_max_[ABS_Y] = height > 0 ? height - 1 : 0;
    has_abs_ = true;
    rels_ = {REL_WHEEL};
    buttons_ = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};
    return create(err);
  }

  /// A device with the keys.
  bool create_keyboard(std::string* err) {
    name_ = "a2-virtual-keyboard";
    // Every key the layout can produce, so that any of them works.
    for (int code = KEY_ESC; code <= KEY_MAX; code++) {
      if (code == KEY_LEFTALT || code == KEY_LEFTCTRL || code == KEY_LEFTSHIFT ||
          code == KEY_CAPSLOCK || code == KEY_NUMLOCK || code == KEY_SCROLLLOCK ||
          code == KEY_RIGHTALT || code == KEY_RIGHTCTRL || code == KEY_RIGHTSHIFT ||
          code == KEY_MENU || code == KEY_COMPOSE || code == KEY_PAUSE ||
          code == KEY_SYSRQ || code == KEY_HOME || code == KEY_UP || code == KEY_PAGEUP ||
          code == KEY_LEFT || code == KEY_RIGHT || code == KEY_END || code == KEY_DOWN ||
          code == KEY_PAGEDOWN || code == KEY_INSERT || code == KEY_DELETE ||
          code == KEY_RIGHTBRACE || code == KEY_LEFTBRACE || code == KEY_DOWN ||
          code == KEY_F1 || code == KEY_F12) {
        continue;
      }
      keys_.push_back(code);
    }
    for (const NamedKey& named : kNamedKeys) keys_.push_back(named.code);
    for (int code = KEY_A; code <= KEY_Z; code++) keys_.push_back(code);
    for (int code = KEY_1; code <= KEY_0; code++) keys_.push_back(code);
    for (int code = KEY_F1; code <= KEY_F10; code++) keys_.push_back(code);
    for (int code = KEY_NUMLOCK; code <= KEY_KPDOT; code++) keys_.push_back(code);
    keys_.push_back(KEY_MINUS);
    keys_.push_back(KEY_EQUAL);
    keys_.push_back(KEY_LEFTBRACE);
    keys_.push_back(KEY_RIGHTBRACE);
    keys_.push_back(KEY_BACKSLASH);
    keys_.push_back(KEY_SEMICOLON);
    keys_.push_back(KEY_APOSTROPHE);
    keys_.push_back(KEY_GRAVE);
    keys_.push_back(KEY_COMMA);
    keys_.push_back(KEY_DOT);
    keys_.push_back(KEY_SLASH);
    keys_.push_back(KEY_SPACE);
    return create(err);
  }

  bool valid() const { return fd_ >= 0; }

  /// One input event (the kernel's struct input_event).
  void emit(int type, int code, int value) {
    if (fd_ < 0) return;
    input_event event{};
    event.type = static_cast<__u16>(type);
    event.code = static_cast<__u16>(code);
    event.value = static_cast<__s32>(value);
    const ssize_t written = ::write(fd_, &event, sizeof(event));
    (void)written;
  }

  /// End the frame: the kernel sends the events to the clients then.
  void sync() { emit(EV_SYN, SYN_REPORT, 0); }

 private:
  bool create(std::string* err) {
    fd_ = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) {
      if (err) {
        *err = "cannot open /dev/uinput (the virtual device needs write permission on it)";
      }
      return false;
    }
    // struct uinput_user_dev: the name, the ids, and the four arrays of
    // the axes.
    uinput_user_dev dev{};
    std::memset(&dev, 0, sizeof(dev));
    std::snprintf(dev.name, sizeof(dev.name), "%s", name_.c_str());
    dev.id.bustype = BUS_USB;
    dev.id.vendor = 0x1234;
    dev.id.product = 0x5678;
    dev.id.version = 1;
    for (int code = 0; code < ABS_CNT; code++) {
      dev.absmax[code] = abs_max_[code];
    }
    if (::write(fd_, &dev, sizeof(dev)) != static_cast<ssize_t>(sizeof(dev))) {
      if (err) *err = "cannot write the virtual device";
      close();
      return false;
    }
    if (has_abs_) {
      ::ioctl(fd_, UI_SET_EVBIT, EV_ABS);
      ::ioctl(fd_, UI_SET_ABSBIT, ABS_X);
      ::ioctl(fd_, UI_SET_ABSBIT, ABS_Y);
    }
    if (!rels_.empty()) {
      ::ioctl(fd_, UI_SET_EVBIT, EV_REL);
      for (int rel : rels_) ::ioctl(fd_, UI_SET_RELBIT, rel);
    }
    if (!buttons_.empty() || !keys_.empty()) {
      ::ioctl(fd_, UI_SET_EVBIT, EV_KEY);
      for (int button : buttons_) ::ioctl(fd_, UI_SET_KEYBIT, button);
      for (int key : keys_) ::ioctl(fd_, UI_SET_KEYBIT, key);
    }
    if (::ioctl(fd_, UI_DEV_CREATE) < 0) {
      if (err) *err = "cannot create the virtual device";
      close();
      return false;
    }
    // The compositor needs a moment to notice the new device - otherwise
    // the first events land nowhere.
    ::usleep(200000);
    return true;
  }

  void close() {
    if (fd_ < 0) return;
    ::ioctl(fd_, UI_DEV_DESTROY);
    ::close(fd_);
    fd_ = -1;
  }

  int fd_ = -1;
  std::string name_;
  bool has_abs_ = false;
  int abs_max_[ABS_CNT] = {0};
  std::vector<int> keys_;
  std::vector<int> rels_;
  std::vector<int> buttons_;
};

/// Is the session locked?
///
/// On Linux there is no single answer: the compositor draws its own lock
/// screen and the screenshot program keeps working (the picture is the
/// lock screen, not the desktop). So the only honest answer is "the
/// screen saver is running": the usual programs are looked for in the
/// process list.
bool screen_saver_running() {
  static const char* kLockers[] = {"xscreensaver", "gnome-screensaver", "swaylock",
                                   "i3lock", "xsecurelock",  "light-locker",
                                   "kscreenlocker", "swayidle", "xdg-screensaver", nullptr};
  DIR* dir = ::opendir("/proc");
  if (dir == nullptr) return false;
  bool found = false;
  while (struct dirent* entry = ::readdir(dir)) {
    if (entry->d_name[0] == '.') continue;
    for (int i = 0; kLockers[i] != nullptr && !found; ++i) {
      const std::string name = std::string("/proc/") + entry->d_name + "/comm";
      std::FILE* handle = std::fopen(name.c_str(), "rb");
      if (handle == nullptr) continue;
      char buffer[64] = {0};
      if (std::fgets(buffer, sizeof(buffer), handle) != nullptr) {
        std::string comm(buffer);
        while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) comm.pop_back();
        if (comm == kLockers[i]) found = true;
      }
      std::fclose(handle);
    }
    if (found) break;
  }
  ::closedir(dir);
  return found;
}

}  // namespace linux_backend

using linux_backend::VirtualDevice;

struct Desktop::Impl {
  int max_width = 0;
  int max_height = 0;
  // The primary screen inside the picture (the picture is the whole
  // virtual desktop when there is more than one screen).
  linux_backend::ScreenRect primary;
  int screen_width = 0;
  int screen_height = 0;
  // The screenshot programs that are installed on this machine. The
  // first one that works is the one that is used; when one stops
  // working (the compositor changed, the program was removed), the
  // next one is tried instead of the whole desktop giving up.
  std::vector<linux_backend::ScreenshotTool> tools;
  size_t tool_index = 0;
  std::string picture_path;
  linux_backend::VirtualDevice pointer;
  linux_backend::VirtualDevice keyboard;
  // Why the screen cannot be shown, in words for the operator.
  std::string unavailable;
  // The input method of this machine.  Working it out means running a
  // program, so the answer is kept for a moment (it is asked for with
  // every key that goes in).
  mutable std::mutex ime_mu;
  mutable ImeInfo ime_cache;
  mutable int64_t ime_at = 0;
};

Desktop::Desktop() : impl_(new Impl()) {}
Desktop::~Desktop() { stop(); }

bool Desktop::start(int max_width, int max_height, std::string* err) {
  // The picture comes from the compositor's program.
  for (const linux_backend::ScreenshotTool& candidate : linux_backend::kTools) {
    if (!linux_backend::program_exists(candidate.program)) continue;
    impl_->tools.push_back(candidate);
  }
  if (impl_->tools.empty()) {
    if (err) {
      *err = "there is no desktop on this platform (no screenshot program found: "
             "spectacle, gnome-screenshot, grim, maim or scrot - on X11 install "
             "scrot or maim)";
    }
    return false;
  }

  // The size of the screen: the picture itself says how big it is.
  // The file the compositor writes into. The name has the process id in
  // it: two tunnels on one machine (or one that is restarted while the
  // old one is still going) must not fight over the same file.
  impl_->picture_path = "/tmp/a2-tunnel-screen-" + std::to_string(::getpid()) + ".png";
  PngImage probe;
  std::string why;
  // Every installed program is tried: one that is there is not always
  // one that works (it can be there and still not be able to talk to
  // the compositor), and the next one may well manage.
  bool got_picture = false;
  for (size_t index = 0; index < impl_->tools.size(); ++index) {
    if (!linux_backend::take_picture(impl_->tools[index], impl_->picture_path, &why)) continue;
    if (!png_read_file(impl_->picture_path, &probe, &why)) continue;
    impl_->tool_index = index;
    got_picture = true;
    break;
  }
  if (!got_picture) {
    if (err) *err = why.empty() ? "cannot take a picture of the screen" : why;
    return false;
  }
  // Only the **primary** screen is shown, even when there are more. The
  // screenshot program takes the whole virtual desktop, so the part that
  // belongs to the primary screen is cut out of it.
  impl_->primary = linux_backend::primary_screen();
  if (impl_->primary.width > 0 && impl_->primary.height > 0) {
    PngImage cut;
    if (linux_backend::crop_image(probe, impl_->primary, &cut)) {
      probe = std::move(cut);
    } else {
      // The rectangle does not fit the picture (the tool took something
      // else than the whole desktop): the whole picture is used.
      impl_->primary = linux_backend::ScreenRect{};
    }
  }
  impl_->screen_width = probe.width;
  impl_->screen_height = probe.height;
  if (impl_->screen_width <= 0 || impl_->screen_height <= 0) {
    if (err) *err = "the screenshot came back empty";
    return false;
  }

  screen_width_ = impl_->screen_width;
  screen_height_ = impl_->screen_height;
  screen_x_ = 0;
  screen_y_ = 0;
  impl_->max_width = max_width > 0 ? max_width : impl_->screen_width;
  impl_->max_height = max_height > 0 ? max_height : 0;

  // The pointer: absolute, so a click on a pixel lands on that pixel.
  if (!impl_->pointer.create_pointer(impl_->screen_width, impl_->screen_height, err)) {
    return false;
  }
  if (!impl_->keyboard.create_keyboard(err)) {
    return false;
  }
  running_ = true;
  return true;
}

void Desktop::stop() {
  running_ = false;
  impl_->pointer = VirtualDevice();
  impl_->keyboard = VirtualDevice();
  if (!impl_->picture_path.empty()) {
    ::unlink(impl_->picture_path.c_str());
  }
}

bool Desktop::session_locked() const {
  return linux_backend::screen_saver_running();
}

std::string Desktop::unavailable_reason() const {
  return impl_->unavailable;
}

bool Desktop::elevated() const {
  // There is no such thing on Linux: the input goes into the session of
  // the user, and there is no administrator window it is refused by.
  return true;
}

bool Desktop::grab(ScreenFrame* out, std::string* err) {
  if (!running_) {
    if (err) *err = "the screen is not open";
    return false;
  }
  // A locked session shows the compositor's own lock screen, not the
  // desktop. Say so instead of handing out a picture of the lock screen.
  impl_->unavailable.clear();
  if (linux_backend::screen_saver_running()) {
    impl_->unavailable = "this machine is locked (the screen saver is up)";
    if (err) *err = impl_->unavailable;
    return false;
  }
  std::string why;
  // The program that worked last is tried first. When it stops working
  // (the compositor is busy, the program was removed), the next one is
  // tried: a remote desktop that shows nothing because one program
  // misbehaves is worse than one that takes its picture another way.
  PngImage image;
  bool got_picture = false;
  for (size_t step = 0; step < impl_->tools.size(); ++step) {
    const size_t index = (impl_->tool_index + step) % impl_->tools.size();
    if (!linux_backend::take_picture(impl_->tools[index], impl_->picture_path, &why)) continue;
    if (!png_read_file(impl_->picture_path, &image, &why)) continue;
    impl_->tool_index = index;   // the one that worked is the one to try next time
    got_picture = true;
    break;
  }
  if (!got_picture) {
    if (err) *err = why.empty() ? "cannot take a picture of the screen" : why;
    return false;
  }
  // Only the primary screen (the picture is the whole virtual desktop).
  if (impl_->primary.width > 0 && impl_->primary.height > 0) {
    PngImage cut;
    if (linux_backend::crop_image(image, impl_->primary, &cut)) image = std::move(cut);
  }

  // The picture we hand out: the screen, scaled to the size that was
  // asked for (--resize WxH stretches it, --width only limits the width).
  // The sides are even (the H.264 encoder wants that).
  int width = image.width;
  int height = image.height;
  if (impl_->max_width > 0 && impl_->max_height > 0) {
    width = impl_->max_width;
    height = impl_->max_height;
  } else if (impl_->max_width > 0 && image.width > impl_->max_width) {
    width = impl_->max_width;
    height = static_cast<int>(static_cast<long long>(image.height) * impl_->max_width / image.width);
  }
  width = std::max(2, (width / 2) * 2);
  height = std::max(2, (height / 2) * 2);

  out->width = width;
  out->height = height;
  out->captured_at_ms = 0;
  if (width == image.width && height == image.height) {
    out->bgra = std::move(image.bgra);
    return true;
  }

  // Scale it down. The picture is a simple box filter: every pixel of the
  // small picture is the average of the ones it stands for.
  out->bgra.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4, 0);
  for (int y = 0; y < height; y++) {
    const int y0 = static_cast<int>(static_cast<long long>(y) * image.height / height);
    int y1 = static_cast<int>(static_cast<long long>(y + 1) * image.height / height);
    if (y1 <= y0) y1 = y0 + 1;
    if (y1 > image.height) y1 = image.height;
    for (int x = 0; x < width; x++) {
      const int x0 = static_cast<int>(static_cast<long long>(x) * image.width / width);
      int x1 = static_cast<int>(static_cast<long long>(x + 1) * image.width / width);
      if (x1 <= x0) x1 = x0 + 1;
      if (x1 > image.width) x1 = image.width;
      int sums[4] = {0, 0, 0, 0};
      int count = 0;
      for (int sy = y0; sy < y1; sy++) {
        for (int sx = x0; sx < x1; sx++) {
          const uint8_t* pixel = image.bgra.data() +
                                (static_cast<std::size_t>(sy) * image.width + sx) * 4;
          sums[0] += pixel[0];
          sums[1] += pixel[1];
          sums[2] += pixel[2];
          sums[3] += pixel[3];
          count++;
        }
      }
      if (count == 0) count = 1;
      uint8_t* target = out->bgra.data() +
                        (static_cast<std::size_t>(y) * width + x) * 4;
      for (int channel = 0; channel < 4; channel++) {
        target[channel] = static_cast<uint8_t>(sums[channel] / count);
      }
    }
  }
  return true;
}

bool Desktop::move_mouse(int x, int y, std::string* err) {
  if (!running_) {
    if (err) *err = "the screen is not open";
    return false;
  }
  if (!impl_->pointer.valid()) {
    if (err) *err = "the virtual mouse is gone";
    return false;
  }
  // The pointer is absolute: the axes are the pixels of the screen.
  const int px = std::max(0, std::min(x, impl_->screen_width - 1));
  const int py = std::max(0, std::min(y, impl_->screen_height - 1));
  impl_->pointer.emit(EV_ABS, ABS_X, px);
  impl_->pointer.emit(EV_ABS, ABS_Y, py);
  impl_->pointer.sync();
  return true;
}

bool Desktop::mouse_button(int button, bool down, std::string* err) {
  if (!running_) {
    if (err) *err = "the screen is not open";
    return false;
  }
  if (!impl_->pointer.valid()) {
    if (err) *err = "the virtual mouse is gone";
    return false;
  }
  int code = 0;
  switch (button) {
    case 0: code = BTN_LEFT; break;
    case 1: code = BTN_MIDDLE; break;
    case 2: code = BTN_RIGHT; break;
    default:
      if (err) *err = "there is no such mouse button";
      return false;
  }
  impl_->pointer.emit(EV_KEY, code, down ? 1 : 0);
  impl_->pointer.sync();
  return true;
}

bool Desktop::wheel(int delta, std::string* err) {
  if (!running_) {
    if (err) *err = "the screen is not open";
    return false;
  }
  if (!impl_->pointer.valid()) {
    if (err) *err = "the virtual mouse is gone";
    return false;
  }
  if (delta == 0) return true;
  impl_->pointer.emit(EV_REL, REL_WHEEL, delta);
  impl_->pointer.sync();
  return true;
}

bool Desktop::key(int vk, const std::string& text, bool down, std::string* err) {
  if (!running_) {
    if (err) *err = "the screen is not open";
    return false;
  }
  if (!impl_->keyboard.valid()) {
    if (err) *err = "the virtual keyboard is gone";
    return false;
  }

  // A named key (Enter, Tab, an arrow...): the browser sends the Windows
  // virtual key code, which is translated to the kernel's code.
  if (vk > 0) {
    int code = 0;
    for (const linux_backend::NamedKey& named : linux_backend::kNamedKeys) {
      if (named.vk == vk) {
        code = named.code;
        break;
      }
    }
    if (code == 0) {
      // A key the browser names that is not in the table: it is not typed.
      if (err) *err = "there is no such key";
      return false;
    }
    impl_->keyboard.emit(EV_KEY, code, down ? 1 : 0);
    impl_->keyboard.sync();
    return true;
  }

  // A character: the text itself is what goes in.
  if (text.empty()) return true;
  const char c = text[0];
  int code = 0;
  bool shift = false;
  if (!linux_backend::key_for_char(c, &code, &shift)) {
    if (err) *err = "there is no key for that character";
    return false;
  }
  if (shift) {
    impl_->keyboard.emit(EV_KEY, KEY_LEFTSHIFT, 1);
    impl_->keyboard.sync();
  }
  impl_->keyboard.emit(EV_KEY, code, down ? 1 : 0);
  impl_->keyboard.sync();
  if (!down && shift) {
    impl_->keyboard.emit(EV_KEY, KEY_LEFTSHIFT, 0);
    impl_->keyboard.sync();
  }
  return true;
}

ImeInfo Desktop::ime() const {
  std::lock_guard<std::mutex> lock(impl_->ime_mu);
  const int64_t now = linux_backend::now_ms();
  if (impl_->ime_at == 0 || now - impl_->ime_at > 2000) {
    impl_->ime_cache = ImeInfo{};
    linux_ime::probe(&impl_->ime_cache);
    impl_->ime_at = now;
  }
  return impl_->ime_cache;
}

bool Desktop::ime_set(bool active, std::string* err) {
  if (!linux_ime::set_active(active, err)) return false;
  // The answer of the machine has changed: the next reader must not be
  // given the old one.
  std::lock_guard<std::mutex> lock(impl_->ime_mu);
  impl_->ime_at = 0;
  return true;
}

bool Desktop::type_text(const std::string& text, std::string* err) {
  if (!running_) {
    if (err) *err = "the screen is not open";
    return false;
  }
  if (!impl_->keyboard.valid()) {
    if (err) *err = "the virtual keyboard is gone";
    return false;
  }
  if (text.empty()) return true;

  // Can the whole text be typed with keys?  The characters that are on
  // the keyboard can; the others (Chinese, an emoji) cannot be typed at
  // all - they come through the clipboard.
  bool typeable = true;
  for (const char raw : text) {
    int code = 0;
    bool shift = false;
    if (!linux_backend::key_for_char(raw, &code, &shift)) {
      typeable = false;
      break;
    }
  }

  if (typeable) {
    for (const char raw : text) {
      int code = 0;
      bool shift = false;
      linux_backend::key_for_char(raw, &code, &shift);
      if (shift) {
        impl_->keyboard.emit(EV_KEY, KEY_LEFTSHIFT, 1);
        impl_->keyboard.sync();
      }
      impl_->keyboard.emit(EV_KEY, code, 1);
      impl_->keyboard.sync();
      impl_->keyboard.emit(EV_KEY, code, 0);
      impl_->keyboard.sync();
      if (shift) {
        impl_->keyboard.emit(EV_KEY, KEY_LEFTSHIFT, 0);
        impl_->keyboard.sync();
      }
    }
    return true;
  }

  // The clipboard carries what the keyboard cannot.  What was in there
  // before is put back afterwards, so the machine is left as it was.
  std::string previous;
  const bool had_previous = linux_ime::read_clipboard(&previous);
  if (!linux_ime::write_clipboard(text, err)) return false;

  // The paste: Ctrl+Shift+V is what the terminals and the text fields
  // of the desktops take (Ctrl+V alone is "the next character" in a
  // shell).
  impl_->keyboard.emit(EV_KEY, KEY_LEFTCTRL, 1);
  impl_->keyboard.emit(EV_KEY, KEY_LEFTSHIFT, 1);
  impl_->keyboard.sync();
  impl_->keyboard.emit(EV_KEY, KEY_V, 1);
  impl_->keyboard.sync();
  impl_->keyboard.emit(EV_KEY, KEY_V, 0);
  impl_->keyboard.emit(EV_KEY, KEY_LEFTSHIFT, 0);
  impl_->keyboard.emit(EV_KEY, KEY_LEFTCTRL, 0);
  impl_->keyboard.sync();

  if (had_previous) {
    // The paste is read by the program that has the focus, which
    // happens a moment after the keys went in - so the old text is put
    // back a little later, and only when it is still our text (the
    // person may have copied something else in the meantime).
    linux_ime::restore_clipboard_later(previous, text);
  }
  return true;
}

}  // namespace tea_tunnel

#endif  // !_WIN32
