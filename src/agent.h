// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// agent.h -- the multi-turn tool-calling loop.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "approval.h"
#include "config.h"
#include "insert_queue.h"
#include "llm.h"
#include "message.h"
#include "tools.h"
#include "workspace.h"

namespace tea {

/// Receives streaming events; must be safe to call from the agent thread.
using EventEmitter = std::function<void(const nlohmann::json&)>;

/// Whether the assistant's reasoning_content is echoed back to the provider on
/// a follow-up request (a tool result goes back, the model answers again).
///
/// DeepSeek's API reference documents reasoning_content only as an *output*
/// field, and rejects it on the way in; thinking-mode gateways (opencode.ai and
/// others) insist on receiving it back. Both behaviours are real, so the
/// decision lives here - and it is shared, because the agent loop and
/// /api/llm/chat both send a follow-up request.
bool resolve_reasoning_echo(const AppConfig& config, const ProviderInfo& provider);

struct TurnOptions {
  std::string provider;  // empty => config default
  std::string model;     // empty => config default
  bool stream = true;
  /// The task this turn works on (empty => an ordinary chat). The agent reports
  /// progress and intermediate state on it through toolkit_task.
  std::string task_id;
  /// One line about that task: the id, the title and the request. It goes into
  /// the system prompt, so the model knows that this turn is work on a queued
  /// task (and that it is expected to report on it) instead of an ordinary
  /// question.
  std::string task_context;
  /// Replaces the persona (the system prompt's first block). The device facts,
  /// the workspace instructions stay: they are what makes the agent
  /// work *here* rather than in a vacuum.
  std::string system_prompt;
  /// Extra directories the file tools may touch in this turn, on top of the
  /// workspace root. A caller that drives its own policy (the task queue) says
  /// per task what it may work in; the grant lasts exactly this turn.
  std::vector<std::string> allow_paths;
  /// The tools this turn may use. Empty => the usual set (whatever the provider
  /// supports). A caller that drives its own policy can hand the agent exactly the
  /// tools it wants - or none at all.
  std::vector<std::string> tools;
  /// The caller named a tool set, even an empty one. Without this flag an
  /// empty `tools` would mean "the usual set", and a caller that asks for no
  /// tools at all would get all of them.
  bool tools_given = false;
  /// The stage profile this turn runs under (see role.h). It is resolved when
  /// the turn starts and frozen for the turn: switching the role applies to the
  /// *next* turn. The role may only tighten what the turn may do.
  std::shared_ptr<const Role> role;
  /// The exec fence of this turn: which commands it may run. Empty => the open
  /// semantics (nothing is fenced). See ExecPolicy.
  ExecPolicy exec_policy;
  /// The budget of this turn. It may only **tighten** the machine's ceilings
  /// (see Settings), never loosen them: the task queue says how much of the
  /// machine's budget this task gets, and the machine keeps the final word.
  TurnBudget budget;
  /// The messages the user typed while this turn was running. The loop adopts
  /// the ones that ask to be inserted **now**, one per iteration, before that
  /// iteration's request is built - so the tool calls the model decides next
  /// already know about them. The others wait for the turn to end and start a
  /// turn of their own; the HTTP layer owns that hand-off. May be null.
  InsertQueue* queue = nullptr;
  /// The id this turn is known by. The HTTP layer hands one out before the
  /// turn starts, so a caller that submitted the turn and walked away can ask
  /// "how did it go?" with the same string the audit trail uses. Empty => the
  /// trajectory recorder makes one.
  std::string turn_id;
  /// The queued message this turn was started for (empty => the user sent it
  /// directly). It goes into the `start` event, so a client knows which of
  /// its queued messages this turn is about.
  std::string queue_id;
  /// The chain of tea_a2 instances this turn belongs to, ending with this one
  /// (`i_ab12cd,i_ef34ab`). A command the turn runs sees it in
  /// `$TEA_A2_CHAIN`; a request that drives another a2 carries it back, and an
  /// instance that finds itself in it refuses the request as a loop. Empty =>
  /// the turn is not part of a cascade (the tools use this instance's id).
  std::string a2_chain;
  /// How deep in a subagent pool this turn runs. 0 = an ordinary turn, 1 = a
  /// subtask of one delegation, 2 = a subtask of a subtask (which the pool
  /// does not allow). A turn at depth > 0 may not start subagents of its own:
  /// a task that multiplies itself into a dozen model calls is not what the
  /// caller asked for.
  int subagent_depth = 0;
  /// Per-turn overrides of the model knobs (`reasoning_effort`, `temperature`,
  /// `top_p`, `top_k`, `frequency_penalty`, `presence_penalty`, `seed`,
  /// `max_tokens`), in the same shape the request body uses. They win over the
  /// machine settings and over the model's own configuration. A null or empty
  /// object means "no overrides".
  nlohmann::json knob_overrides = nlohmann::json::object();
  /// The approval rules of this turn: which actions need a person before they
  /// run. Empty => nothing is gated (the open semantics). The rules travel
  /// with the turn - see approval.h.
  ApprovalPolicy approval_policy;
  /// Where the turn waits for the person's decision. The HTTP layer's gate
  /// publishes the request, blocks until somebody answers (or it times out,
  /// or the turn is stopped) and returns the outcome. Without a gate an
  /// action that needs a person is refused: nobody can be asked.
  ApprovalGate approval_gate;
};

/// How much of the stored history actually made it into the model context.
struct ContextStats {
  std::size_t kept = 0;
  std::size_t total = 0;
  long long budget = 0;
  long long used = 0;
  /// Tokens of the whole unsummarised history.
  long long live_used = 0;
  /// Tokens of the compaction summary: what the older turns cost now. It is
  /// part of the accumulated history, so the pressure counts it.
  long long summary_tokens = 0;
  /// Compact once the accumulated history reaches this many tokens: a
  /// fraction of the model's max context window, not of the message budget.
  long long trigger = 0;
  /// What the history must fit into after the compaction: a fraction of the
  /// model's max context window (summary included).
  long long target = 0;
  bool trimmed = false;
};

struct TurnResult {
  bool ok = false;
  bool cancelled = false;
  /// The model gave the same call with the same result
  /// `max_identical_outputs` times in a row (it is going in circles); the turn
  /// was stopped and the chat says so.
  bool repeated_output = false;
  /// What repeated, in words ("toolkit_exec(ls -la)") - for the notice.
  std::string repeated_detail;
  int iterations = 0;
  std::string content;
  std::string provider;
  std::string model;
  std::string error;
  std::string detail;
  ChatUsage usage;
  long long elapsed_ms = 0;
  /// Numbers the Web UI shows under the composer. Provider-reported usage wins;
  /// when the provider sends no usage at all we fall back to local estimates and
  /// say so with `usage_estimated`, so the UI never presents a guess as a fact.
  long long max_context_tokens = 0;  // 0 => model config has no window
  long long context_tokens = 0;      // prompt tokens of the largest request sent
  long long output_tokens = 0;       // generated tokens across all iterations
  long long ttft_ms = 0;             // time to first streamed token (first iteration)
  long long generation_ms = 0;       // summed streaming window of the turn
  bool usage_estimated = false;
  /// Why the turn ended: "" (the model finished), "budget" (a ceiling was
  /// reached), "cancelled" (the user stopped it), "repeated_output" (the model
  /// went in circles), "error". A turn that ran out of budget is **not** a
  /// failure: the caller has to be able to tell "the work is done" from "we
  /// ran out of room".
  std::string stop_reason;
  /// The ceilings that applied to this turn.
  TurnBudget budget;
  /// What the turn used of them, and which one it hit.
  TurnBudgetUse budget_used;
};

class Agent {
 public:
  Agent(AppConfig* config, ToolRegistry* tools) : config_(config), tools_(tools) {}

  /// `images` are attachments the caller already persisted inside the
  /// workspace; the agent reads and base64-encodes them once per turn. They are
  /// silently dropped when the resolved model does not declare vision support
  /// (callers should reject the request up front instead).
  TurnResult run_turn(Workspace& workspace, Session* session, const std::string& user_text,
                      const std::vector<ImageAttachment>& images, const TurnOptions& options,
                      const EventEmitter& emit, std::atomic<bool>* cancel);

  /// Rough token estimate used for history trimming.
  static long long estimate_tokens(const std::string& text);
  static long long estimate_tokens(const std::vector<Message>& messages);

  /// Fold the oldest part of the history into a rolling summary when the context
  /// is about to overflow. Never deletes messages: only advances
  /// session->summary_upto so they stop being sent.
  /// `force` bypasses the pressure threshold; used to recover from a provider
  /// context-overflow error, mirroring dsh's overflow trigger.
  /// `persona_override` / `task_context` are the ones the turn uses, so the
  /// pressure is measured on the context that is really sent.
  bool maybe_compact(Workspace& workspace, Session* session, const std::string& provider,
                     const std::string& model, const ModelInfo* model_info,
                     std::atomic<bool>* cancel, const EventEmitter& emit, bool force = false,
                     const std::string& persona_override = std::string(),
                     const std::string& task_context = std::string(),
                     const Role* role = nullptr);

  /// Exposed so the HTTP layer can show exactly what the model receives.
  /// `persona_override` replaces the persona block when it is not empty.
  /// `task_context` describes the queued task this turn works on; when it is
  /// empty the turn is an ordinary conversation.
  std::string build_system_prompt(const Workspace& workspace, const Session& session,
                               const std::string& persona_override = std::string(),
                               const std::string& task_context = std::string(),
                               const Role* role = nullptr) const;

  /// The stable region: the memory of the day and the summary of the
  /// compacted history.
  ///
  /// It is a **second system message**, right behind the head - the probe
  /// against the live provider showed that such a message sits inside the
  /// cache prefix (byte-identical -> 99.4% hit, changing only that message ->
  /// 19.6%). So the two blocks that used to sit in the tail (and were
  /// therefore re-read on every single request) are read once a day and once
  /// per compaction instead.
  std::string build_stable_region(const Workspace& workspace,
                                  const Session& session) const;

  /// The blocks that change while the conversation goes on: the catalog of
  /// the knowledge pages, the journal pointer, the turns of the other
  /// sessions and the task list. They are **not** part of the system prompt:
  /// they are sent as one message at the end of the context, so a change to
  /// any of them costs the tail of the prompt cache and not the whole
  /// conversation.
  /// `repeat_notice` is the agent's own nudge to the model: it repeated the
  /// same call with the same result. The harness cannot tell waiting from
  /// going in circles, the model can - so it is told, in the one place it
  /// reads last (the trailing block).
  std::string build_tail_block(const Workspace& workspace, const Session& session,
                              const std::string& task_context = std::string(),
                              const std::string& repeat_notice = std::string()) const;

 private:
  friend struct TurnRunner;

  void build_context(const Workspace& workspace, const Session& session, const ModelInfo* model,
                     std::vector<Message>* out, ContextStats* stats = nullptr,
                     const std::string& persona_override = std::string(),
                     const std::string& task_context = std::string(),
                     const Role* role = nullptr,
                     std::string* tail_out = nullptr,
                     const std::string& repeat_notice = std::string()) const;
  bool compact_history(Workspace& workspace, Session* session, const std::string& provider,
                       const std::string& model, const ModelInfo* model_info,
                       std::atomic<bool>* cancel, long long retain_tokens,
                       long long summary_budget);
  /// The index of the first message that stays verbatim: everything before it
  /// is folded into the summary. The kept window starts at a user message, so
  /// whole turns stay together. 0 => there is nothing to fold.
  std::size_t fold_split(const Workspace& workspace, const Session& session,
                         long long retain_tokens) const;
  /// The fallback when no summary can be produced: drop the oldest turns so
  /// the session keeps working (the model loses that part of the history).
  bool drop_oldest_turns(Workspace& workspace, Session* session, long long retain_tokens);

  AppConfig* config_;
  ToolRegistry* tools_;
};

}  // namespace tea
