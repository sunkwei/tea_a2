// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_ime_linux.h -- the input method and the clipboard (Linux).
#ifndef TEA_TUNNEL_TUNNEL_IME_LINUX_H
#define TEA_TUNNEL_TUNNEL_IME_LINUX_H

#include <string>

#include "tunnel_desktop.h"

namespace tea_tunnel {

namespace linux_ime {

/// What the input method of this machine is, and whether it is on.
bool probe(ImeInfo* out);

/// Switch the input method on or off.
///
/// False when there is none, or when it cannot be switched (`err` says
/// which).
bool set_active(bool active, std::string* err);

/// Put a text into the clipboard of this machine.
///
/// The KDE Klipper over D-Bus is tried first, then wl-copy, xclip and
/// xsel.  False when none of them worked (`err` says why).
bool write_clipboard(const std::string& text, std::string* err);

/// Take the text out of the clipboard of this machine.
///
/// False when there is no clipboard to read.
bool read_clipboard(std::string* out);

/// Put the text that was in the clipboard back, a little later.
///
/// The paste is read by the program that has the focus, which happens a
/// moment after the keys went in - so the old text goes back after a
/// while, and only when the clipboard still holds our text (the person
/// at the machine may have copied something else in the meantime).
void restore_clipboard_later(const std::string& previous, const std::string& ours);

}  // namespace linux_ime

}  // namespace tea_tunnel

#endif  // TEA_TUNNEL_TUNNEL_IME_LINUX_H
