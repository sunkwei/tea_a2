// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// agent_turn.cpp -- the turn itself. The phases live in agent_turn_run.cpp
// (head/tail) and agent_turn_loop.cpp (the loop); this file is the entry point.
#include "agent_turn_internal.h"

namespace tea {

TurnResult Agent::run_turn(Workspace& workspace, Session* session, const std::string& user_text,
                           const std::vector<ImageAttachment>& images,
                           const TurnOptions& options, const EventEmitter& emit,
                           std::atomic<bool>* cancel) {
  TurnRunner runner(*this, workspace, session, user_text, images, options, emit, cancel);
  return runner.run();
}

}  // namespace tea
