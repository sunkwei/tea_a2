// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_entry.cpp -- the a2_tunnel compatibility executable.
//
// The tunnel code now lives in the tea_a2 binary (tea_a2 tunnel ...). This
// small entry point keeps the old `a2_tunnel` command line working for
// scripts and devices that have not moved to the merged binary yet.
#include "tunnel_main.h"

int main(int argc, char** argv) { return tea::tunnel_main(argc, argv); }
