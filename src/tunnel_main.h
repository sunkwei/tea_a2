// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_main.h -- the tunnel sidecar (built into tea_a2) as a function.
#pragma once

namespace tea {

/// Run the tunnel sidecar with the tunnel command line:
///
///   tea_a2 tunnel --role agent|client|desktop|control [...]
///
/// The arguments are the tunnel sidecar's options (without the program name).
/// Returns the process exit code.
int tunnel_main(int argc, char** argv);

}  // namespace tea
