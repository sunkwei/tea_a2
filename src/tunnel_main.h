// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_main.h -- the tunnel sidecar (the former a2_tunnel program) as a
// function the tea_a2 binary can call.
#pragma once

namespace tea {

/// Run the tunnel sidecar with a2_tunnel's own command line:
///
///   tea_a2 tunnel --role agent|client|desktop|control [...]
///
/// The arguments are the same as a2_tunnel's (without the program name).
/// Returns the process exit code.
int tunnel_main(int argc, char** argv);

}  // namespace tea
