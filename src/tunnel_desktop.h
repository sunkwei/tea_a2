// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_desktop.h -- this machine's screen, and the mouse and keyboard on it.
//
// The desktop role of the tunnel hands out two things: pictures of the
// screen (a few a second, compressed) and the ability to move the mouse
// and press the keys.
//
// Two backends do that:
//   * Windows (tunnel_desktop_win.cpp): GDI takes the picture, SendInput
//     moves the pointer.
//   * Linux (tunnel_desktop_linux.cpp): the compositor's own screenshot
//     program takes the picture, a virtual device in the kernel (/dev/uinput)
//     moves the pointer.
//
// The Linux one is the same way the extension layer works on Linux (see
// sched/a2_ext_py/desktop_linux.py): a Wayland desktop only lets the
// compositor take the picture, and the only way to reach a *native*
// Wayland program with the keyboard is a virtual input device - XTest
// stops at the XWayland boundary.
//
// Everywhere else there is no desktop here, and the service says so.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace tea_tunnel {

/// The input method on this machine.
///
/// An input method (fcitx5, fcitx4, ibus) sits between the keyboard and
/// the program that has the focus: while it is **on**, what is typed is
/// translated ("hello" comes out as Chinese, because the pinyin is
/// composed into a word) and the candidate window pops up on the machine
/// - which the operator sees in the picture and picks from with the
/// keyboard.
///
/// The remote support has to know about it: the keys it sends go
/// through the input method of the machine it drives, so the operator
/// has to be told when it is translating (and be able to turn it off).
struct ImeInfo {
  /// "fcitx5", "fcitx4", "ibus" - or empty when there is no input
  /// method on this machine.
  std::string kind;
  /// It is on: it would translate what is typed.
  bool active = false;
  /// It can be switched on and off (some input methods cannot).
  bool supported = false;
};

/// One picture of the screen.
struct ScreenFrame {
  int width = 0;
  int height = 0;
  int64_t captured_at_ms = 0;
  std::vector<uint8_t> bgra;   // width * height * 4, blue first
};

/// The screen of this machine.
class Desktop {
 public:
  Desktop();
  ~Desktop();
  Desktop(const Desktop&) = delete;
  Desktop& operator=(const Desktop&) = delete;

  /// Get ready. `max_width` and `max_height` are the size of the picture
  /// to hand out (with both of them the screen is stretched to exactly
  /// that, with only the width the height follows); 0 means "the screen as
  /// it is".
  bool start(int max_width, int max_height, std::string* err);
  void stop();
  bool running() const { return running_; }

  /// Take one picture.
  bool grab(ScreenFrame* out, std::string* err);

  /// The machine is **not** kept awake: no sleep request, no screen-off
  /// request, no lock prevention.
  ///
  /// Sleep, the screen going off and the lock screen belong to the person
  /// sitting at this machine, not to a program that happens to be looking
  /// at the screen from the other side. A tool that changes them behind
  /// their back is a tool that surprises them - and the request would
  /// outlive the tool anyway (Windows hands the power request to whoever
  /// asks last).
  ///
  /// So the desktop simply stops drawing while the machine sleeps, and
  /// says so: the viewer is told that the screen is locked (see
  /// session_locked()), instead of being shown a frozen picture.

  /// Is the session locked right now? A locked session cannot be
  /// photographed and cannot be driven, so the viewer has to be told
  /// instead of being shown a frozen picture.
  bool session_locked() const;

  /// Why the screen cannot be shown (empty when it can). This is the one
  /// line the operator sees.
  std::string unavailable_reason() const;

  /// Whether this process runs with administrator rights.
  ///
  /// On Windows the input of a process that does not have them is refused
  /// by a window that has them (Task Manager, a program started as
  /// administrator): that is UIPI, and the operator has to be told why
  /// the keyboard does nothing. True everywhere there is no such thing
  /// (Linux).
  bool elevated() const;

  /// The size of the whole (virtual) screen: the coordinates the mouse is
  /// given are on it.
  int screen_width() const { return screen_width_; }
  /// Where the virtual screen starts (a monitor to the left of the first
  /// one makes this negative).
  int screen_x() const { return screen_x_; }
  int screen_y() const { return screen_y_; }
  int screen_height() const { return screen_height_; }

  /// Put the pointer where it is told.
  bool move_mouse(int x, int y, std::string* err);
  /// Press or let go of a button (0 = left, 1 = middle, 2 = right).
  bool mouse_button(int button, bool down, std::string* err);
  /// Turn the wheel (positive = away from the user).
  bool wheel(int delta, std::string* err);
  /// Press or let go of a key. `vk` is the Windows virtual key code; when it
  /// is 0 the text (the character the user typed) is what goes in.
  bool key(int vk, const std::string& text, bool down, std::string* err);

  /// The input method of this machine (what it is, whether it is on).
  ///
  /// The answer is cached for a moment: working it out means running a
  /// program, and this is asked for every key that goes in.
  ImeInfo ime() const;

  /// Switch the input method on or off.
  ///
  /// False when there is none, or when it cannot be switched (`err` says
  /// which).
  bool ime_set(bool active, std::string* err);

  /// Type a whole text: the characters that are on the keyboard go in as
  /// keys, the rest (Chinese, an emoji) through the clipboard and a
  /// paste.
  bool type_text(const std::string& text, std::string* err);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  bool running_ = false;
  int screen_width_ = 0;
  int screen_x_ = 0;
  int screen_y_ = 0;
  int screen_height_ = 0;
};

}  // namespace tea_tunnel
