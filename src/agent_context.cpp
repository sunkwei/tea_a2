// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// agent_context.cpp -- what the model is given: the context, and the compaction of a long
/// history.
#include "agent.h"

#include <cstddef>
#include <cstdio>
#include <set>
#include <sstream>
#include <string>

#include "command.h"
#include "env.h"
#include "http.h"
#include "log.h"
#include "mcp.h"
#include "trajectory.h"
#include "util.h"
#include "version.h"

namespace tea {
namespace {
/// Context cost of one image, in tokens. Vision tokenisation depends on the
/// provider and the resolution, so this is a deliberately conservative flat
/// estimate (~1024x1024 on a tiled encoder). It only feeds history trimming and
/// the UI's context gauge; the provider's reported usage overrides it.
constexpr long long kImageTokenCost = 1024;
/// Bytes and tokens for one message, including its tool-call payload.
long long message_cost(const Message& m) {
  // The reasoning counts at full price: it is sent back with the next request
  // (a thinking-mode gateway rejects a follow-up without it), so it sits in
  // the context just like the answer does.
  long long cost = Agent::estimate_tokens(m.content) + Agent::estimate_tokens(m.reasoning) + 8;
  cost += static_cast<long long>(m.images.size()) * kImageTokenCost;
  for (std::size_t k = 0; k < m.tool_calls.size(); ++k) {
    cost += Agent::estimate_tokens(m.tool_calls[k].name);
    cost += Agent::estimate_tokens(m.tool_calls[k].raw_arguments);
  }
  return cost;
}
/// Keep the head and the tail of an over-long single message. Used only when one
/// message alone would not fit, which happens with a huge pasted file.
std::string truncate_middle(const std::string& text, std::size_t keep_bytes) {
  if (text.size() <= keep_bytes || keep_bytes < 64) return text;
  const std::size_t head = keep_bytes * 2 / 3;
  const std::size_t tail = keep_bytes - head;
  // Both ends have to land on a character boundary. A cut in the middle of a
  // multi-byte character leaves the message invalid UTF-8, and the JSON layer
  // refuses to serialise that - which used to kill the turn with "invalid
  // UTF-8 byte at index N" right after a big tool result was trimmed.
  const std::string head_text = truncate_utf8(text, head);
  std::string tail_text = text.substr(text.size() - tail);
  std::size_t skip = 0;
  while (skip < 4 && skip < tail_text.size() &&
         (static_cast<unsigned char>(tail_text[skip]) & 0xC0) == 0x80) {
    ++skip;
  }
  if (skip > 0) tail_text.erase(0, skip);
  std::ostringstream out;
  out << head_text << "\n... [tea_agent truncated " << (text.size() - head - tail)
      << " bytes of a single oversized message] ...\n"
      << tail_text;
  return out.str();
}
}  // namespace

void Agent::build_context(const Workspace& workspace, const Session& session,
                          const ModelInfo* model, std::vector<Message>* out,
                          ContextStats* stats, const std::string& persona_override,
                          const std::string& task_context, const Role* role,
                          std::string* tail_out, const std::string& repeat_notice) const {
  const Settings& st = workspace.settings();
  out->clear();
  Message system;
  system.role = "system";
  system.content = build_system_prompt(workspace, session, persona_override, task_context, role);
  system.created_at = now_iso8601();
  out->push_back(system);

  // The stable region: the memory of the day and the compaction summary.
  // It is the second system message, right behind the head, so the provider
  // keeps it in the cache prefix (byte-identical -> 99.4% hit, measured
  // against the live provider on 2026-12-19). It used to be part of the tail,
  // where it was re-read on every single request.
  const std::string stable_region = build_stable_region(workspace, session);
  if (!stable_region.empty()) {
    Message stable;
    stable.role = "system";
    stable.content = stable_region;
    stable.created_at = now_iso8601();
    out->push_back(stable);
  }

  // The blocks that change while the conversation goes on (the catalog of the
  // knowledge pages, the journal pointer, the turns of the other sessions,
  // the task list) are **not** part of the system prompt. They go to the end
  // of the context as one message: a change to any of them then costs the
  // tail of the prompt cache instead of the whole conversation.
  const std::string tail_block = build_tail_block(workspace, session, task_context, repeat_notice);
  if (tail_out) *tail_out = tail_block;

  const long long max_context =
      (model && model->max_context_tokens > 0) ? model->max_context_tokens : 128000;

  // Budget = context window - what the completion may consume - the parts of the
  // prompt that are not history (system block, tool schemas, framing). The old
  // code just took 55% of the window, which both under-used big windows and could
  // overflow when max_tokens was configured large.
  long long max_output = st.max_tokens > 0 ? st.max_tokens
                                           : (model && model->max_output_tokens > 0
                                                  ? model->max_output_tokens
                                                  : 8192);
  const long long output_cap = max_context / 3;
  if (max_output > output_cap) max_output = output_cap;

  // Compacting exactly "just enough" would re-trigger on the very next turn:
  // the trigger is 65% of the model's window, the target is 10% of it.
  // 4 core tool schemas (exec/file/memory/todo); measured from the JSON that
  // /api/tools serves, ~4 bytes per token. Provider-scoped web tools add more,
  // which the callers cover by keeping this reserve on the generous side.
  const long long tool_schema_cost = 960;
  const long long fixed = estimate_tokens(system.content) +
                           estimate_tokens(stable_region) + estimate_tokens(tail_block) +
                           tool_schema_cost + 64;
  long long budget = max_context - max_output - fixed;
  const long long floor_budget = max_context / 5;
  if (budget < floor_budget) budget = floor_budget;

  // Walk backwards until the budget is exhausted. `keep_turns` is a floor, not a
  // suggestion: we keep pulling whole turns while fewer than that many user
  // messages are in the window, as long as we stay under the hard ceiling.
  std::vector<Message> tail;
  long long used = fixed;
  int user_turns = 0;
  // The hard ceiling keeps 10% of the window free. Our token estimate is never
  // exact and the provider counts things we cannot see (role markers, the tool
  // schemas of every provider, image tokens), so a request that our estimate
  // calls "full" can still be too big for the provider. The margin is what
  // keeps that from ending the turn with a 400.
  const long long ceiling = max_context - max_context / 10 - max_output;
  const std::size_t first =
      session.summary_upto <= session.messages.size() ? session.summary_upto : session.messages.size();
  for (std::size_t i = session.messages.size(); i-- > first;) {
    const Message& m = session.messages[i];
    const long long cost = message_cost(m);
    const bool below_keep_turns = user_turns < st.keep_turns;
    if (!tail.empty() && used + cost > budget && !below_keep_turns) break;
    if (!tail.empty() && used + cost > ceiling) break;
    tail.push_back(m);
    used += cost;
    if (m.role == "user") ++user_turns;
  }
  std::reverse(tail.begin(), tail.end());
  // The window should begin with a user message: whole turns stay together
  // and no tool result is left without the call it answers. A single long
  // turn has none in reach once the ceiling cuts the window; erasing to a
  // user message there empties the whole window and leaves the model with
  // the opening question alone (2026-12-20: a 679k-token window fell to 13k
  // and the model repeated the same git status for 260 rounds). When no
  // user message is in reach, only the leading tool results whose call was
  // cut off go - a provider rejects a tool result whose call is missing.
  std::size_t first_user = tail.size();
  for (std::size_t i = 0; i < tail.size(); ++i) {
    if (tail[i].role == "user") {
      first_user = i;
      break;
    }
  }
  if (first_user < tail.size()) {
    tail.erase(tail.begin(), tail.begin() + static_cast<std::ptrdiff_t>(first_user));
  } else {
    while (!tail.empty() && tail.front().role == "tool") tail.erase(tail.begin());
  }

  if (tail.empty() && !session.messages.empty()) {
    // One message alone exceeds the budget; keep it but trim it to fit.
    //
    // The message kept is the last QUESTION the person asked, not the last
    // message of any kind: after a compaction the tail can be a tool result
    // or an empty answer, and a request that carries only those is refused
    // by some gateways ("invalid params, chat content is empty", verified
    // against api.minimax.cn on 2026-12-05) - which killed a whole turn.
    Message m = session.messages.back();
    for (std::size_t i = session.messages.size(); i-- > session.summary_upto;) {
      if (session.messages[i].role == "user" && !session.messages[i].content.empty()) {
        m = session.messages[i];
        break;
      }
    }
    if (m.role != "user" && m.role != "assistant") {
      // Not a turn at all: the repair would drop it as an orphan tool result
      // and the request would carry nothing but the system prompt.
      m = Message::make("user", "(the earlier turns of this conversation were compacted - "
                                "continue from there)");
    }
    if (message_cost(m) > budget) {
      const std::size_t keep_bytes = static_cast<std::size_t>(budget > 4096 ? budget * 4 : 16384);
      m.content = truncate_middle(m.content, keep_bytes);
      if (!m.reasoning.empty()) m.reasoning = truncate_middle(m.reasoning, keep_bytes / 4);
    }
    tail.push_back(m);
  }

  // Cap absurdly long assistant replies in the wire copy only: the transcript on
  // disk keeps them in full, the model does not need a pasted file replayed in
  // every subsequent turn.
  if (st.max_assistant_content > 0) {
    const std::size_t cap = static_cast<std::size_t>(st.max_assistant_content);
    for (std::size_t i = 0; i < tail.size(); ++i) {
      if (tail[i].role != "assistant") continue;
      if (tail[i].content.size() <= cap) continue;
      tail[i].content = truncate_middle(tail[i].content, cap);
    }
  }

  LOG_DEBUG("context: max=", max_context, " reserve_output=", max_output, " fixed=", fixed,
            " budget=", budget, " kept=", tail.size(), "/", session.messages.size(),
            " used=", used, " keep_turns=", st.keep_turns,
            session.summary_upto ? " summarised=" : "", session.summary_upto);
  if (stats) {
    long long live_cost = 0;
    for (std::size_t i = first; i < session.messages.size(); ++i) {
      live_cost += message_cost(session.messages[i]);
    }
    stats->kept = tail.size();
    stats->total = session.messages.size();
    stats->summary_tokens = estimate_tokens(session.summary);
    stats->budget = budget;
    stats->used = used;
    stats->live_used = live_cost;
    // The pressure is measured against the **model's window**, not against the
    // message budget: the contract is "the accumulated history reaches 65% of
    // the max context -> summarise -> the history fits into 10% of it".
    stats->trigger = static_cast<long long>(static_cast<double>(max_context) *
                                            st.compaction_trigger_ratio);
    stats->target = static_cast<long long>(static_cast<double>(max_context) *
                                            st.compaction_target_ratio);
    stats->trimmed = tail.size() < (session.messages.size() - first);
  }
  for (std::size_t i = 0; i < tail.size(); ++i) out->push_back(tail[i]);
  // A request whose messages are ALL system messages is refused by some
  // gateways ("invalid params, chat content is empty", verified against
  // api.minimax.cn on 2026-12-05): it happens when a compaction folded the
  // whole history into the summary and the turn that was running left nothing
  // but a tool result whose call went into the summary - the repair drops that
  // result as an orphan and the request degenerates to the system prompt
  // alone, which kills the turn.  One short question keeps the request legal,
  // and it lands in the tail - the head stays byte-identical.
  {
    bool has_turn = false;
    for (std::size_t i = 0; i < out->size(); ++i) {
      const std::string& role = (*out)[i].role;
      if (role == "user" || role == "assistant") {
        has_turn = true;
        break;
      }
    }
    if (!has_turn) {
      out->push_back(Message::make(
          "user",
          "(the earlier turns of this conversation were compacted into a summary - "
          "continue from there)"));
    }
  }
  if (!tail_block.empty()) {
    Message trailing;
    trailing.role = "system";
    trailing.content = tail_block;
    trailing.created_at = now_iso8601();
    out->push_back(trailing);
    used += estimate_tokens(tail_block);
  }
}

/// Where the history is folded: the index of the first message that stays
/// verbatim. Everything before it goes into the summary.
///
/// The kept window must start at a user message - that keeps whole turns
/// together and guarantees that no assistant tool-call is separated from its
/// result (a provider rejects a request whose tool result has no call).
std::size_t Agent::fold_split(const Workspace& workspace, const Session& session,
                              long long retain_tokens) const {
  const Settings& st = workspace.settings();
  const std::size_t total = session.messages.size();
  const std::size_t min_keep =
      st.compaction_keep_recent > 0 ? static_cast<std::size_t>(st.compaction_keep_recent) : 4;

  // Keep a verbatim tail worth `retain_tokens` (dsh: 16% of the budget) instead of
  // "the last N messages": compacting just enough makes the next turn compact
  // again, so we aim well below the trigger.
  long long accumulated = 0;
  std::size_t keep_from = total;
  for (std::size_t i = total; i-- > session.summary_upto;) {
    accumulated += message_cost(session.messages[i]);
    keep_from = i;
    if (accumulated >= retain_tokens && (total - keep_from) >= min_keep) break;
  }
  // The kept window has to start at a user message: whole turns stay together
  // and no tool result is left without the call it answers (a provider
  // rejects a request whose tool result has no call).
  //
  // (Looking at keep_from - 1 instead would fold *the* user message and keep
  // the answer without its question - the model then sees a turn it never
  // asked for.)
  std::size_t start = total;
  for (std::size_t i = keep_from; i < total; ++i) {
    if (session.messages[i].role == "user") {
      start = i;
      break;
    }
  }
  if (start < total) {
    // The tail begins in the middle of a turn: fold that turn as well and
    // start the window at the next user message.
    keep_from = start;
  } else {
    // The tail is the turn that is still running: keep it whole from its
    // user message when that one is inside the live range. When the live
    // range begins at the question itself (one long turn; summary_upto sits
    // on its user message) there is no user boundary to walk back to: the
    // token boundary stands - walked off any leading tool results whose
    // call would be folded away (a provider rejects a tool result with no
    // call). Before 2026-12-20 this returned 0 here, so a long single turn
    // could never compact: pressure was logged every round and the context
    // grew to 1.3M tokens until it was cut down to the question alone.
    std::size_t back = keep_from;
    while (back > session.summary_upto && session.messages[back].role != "user") {
      --back;
    }
    if (back > session.summary_upto) {
      keep_from = back;
    } else {
      while (keep_from < total && session.messages[keep_from].role == "tool") {
        ++keep_from;
      }
      if (keep_from >= total) return 0;
    }
  }
  if (keep_from <= session.summary_upto) return 0;  // nothing to fold
  return keep_from;
}

bool Agent::compact_history(Workspace& workspace, Session* session, const std::string& provider,
                            const std::string& model, const ModelInfo* model_info,
                            std::atomic<bool>* cancel, long long retain_tokens,
                            long long summary_budget_in) {
  if (!session) return false;
  const Settings& st = workspace.settings();
  const std::size_t total = session->messages.size();
  const std::size_t split = fold_split(workspace, *session, retain_tokens);
  if (split == 0) return false;

  // Bound the request: the segment can itself be large the first time compaction
  // runs on a long session. Keep the newest part and say so in the transcript.
  const std::size_t kTranscriptLimit = 60000;
  std::ostringstream transcript;
  // What the folded part was about: the conversation between the two of them.
  // The output of a tool is **not** part of it - it is noise in the summary
  // request (every tool result is thousands of characters) and it is not what
  // the model needs to remember. The tools that ran are listed under the
  // summary instead, one line: what was done, not how it looked. What they
  // changed is in the files they wrote, and the model reopens those files when
  // it needs them.
  std::vector<std::string> tools_used;
  for (std::size_t i = session->summary_upto; i < split; ++i) {
    const Message& m = session->messages[i];
    if (m.role == "tool") continue;  // the tool output is not conversation
    for (std::size_t t = 0; t < m.tool_calls.size(); ++t) {
      const std::string& name = m.tool_calls[t].name;
      bool seen = false;
      for (std::size_t k = 0; k < tools_used.size(); ++k) {
        if (tools_used[k] == name) {
          seen = true;
          break;
        }
      }
      if (!seen) tools_used.push_back(name);
    }
    std::string content = m.content;
    // The cut has to land on a character boundary: the transcript goes into the
    // prompt, and a half character there is invalid UTF-8 in the request.
    if (content.size() > 4000) content = truncate_utf8(content, 4000) + " ... [truncated]";
    // A message that is nothing but a tool call says nothing about the
    // conversation; the tool list below carries it.
    if (content.empty() && !m.tool_calls.empty()) continue;
    transcript << "[" << m.role;
    if (!m.name.empty()) transcript << " " << m.name;
    transcript << "] " << content << "\n";
  }
  std::string segment = transcript.str();
  if (segment.size() > kTranscriptLimit) {
    // The window can start in the middle of a multi-byte character; drop the
    // leading fragment instead of sending a broken one.
    std::string tail = segment.substr(segment.size() - kTranscriptLimit);
    trim_utf8_edges(&tail, true);
    segment = std::string(
                  "Note: the oldest part of this segment was dropped before summarisation.\n") +
              tail;
  }

  const ProviderInfo* provider_info = config_->provider(provider);
  if (!provider_info) return false;

  ChatRequest request;
  request.provider = provider;
  request.model = model;
  request.api_url = provider_info->api_url;
  request.api_key = provider_info->api_key;
  request.stream = false;
  request.headers = provider_info->headers;
  // The provider's own request fields (MiniMax's `thinking`,
  // `reasoning_split`, ...), merged with the model's.
  request.extra_body = merged_extra_body(*provider_info, model_info);
  for (std::size_t i = 0; i < request.headers.size(); ++i) {
    request.headers[i].second =
        replace_all(request.headers[i].second, "${session_id}", session->info.id);
  }
  {
    bool has_session_header = false;
    for (std::size_t i = 0; i < request.headers.size(); ++i) {
      if (to_lower(request.headers[i].first) == "x-opencode-session") has_session_header = true;
    }
    const ParsedUrl parsed = parse_url(provider_info->api_url);
    if (!has_session_header && parsed.valid && ends_with(to_lower(parsed.host), "opencode.ai")) {
      request.headers.push_back(
          std::make_pair(std::string("x-opencode-session"), session->info.id));
    }
  }
  request.connect_timeout_ms = st.http_connect_timeout_ms;
  request.read_timeout_ms = st.http_read_timeout_ms;
  // The same busy-provider policy as the turn itself: a 529 must not throw
  // away the history just because the summary request was unlucky.
  request.overload_retries = st.overload_retries;
  request.overload_backoff_ms = st.overload_backoff_ms;
  request.overload_max_backoff_ms = st.overload_max_backoff_ms;
  request.overload_max_total_ms = st.overload_max_total_ms;
  request.on_retry = [](const RetryNotice& notice) {
    LOG_WARN("compaction: the provider is busy (", notice.http_status, "); waiting ",
             notice.delay_ms, "ms before retry ", notice.attempt, "/", notice.max_attempts);
  };
  // The summary budget. A thinking model (MiniMax-M3, DeepSeek's reasoner, ...)
  // spends the completion budget on reasoning_content first: with a small
  // budget it answers with 4 KB of thoughts and an *empty* content, and the
  // compaction looks like it failed. So the budget is big enough for the
  // thinking, and an empty answer is asked again with more room.
  //
  // It is also a share of the target: the summary is part of the compressed
  // context, so it has to fit into the target together with the verbatim
  // tail. The floor (1536) is what a thinking model needs to say anything at
  // all; above that the ceiling is the configured cap.
  long long summary_budget = summary_budget_in;
  if (summary_budget <= 0) {
    summary_budget = st.compaction_summary_max_tokens > 0 ? st.compaction_summary_max_tokens : 4096;
  }
  request.max_tokens = summary_budget;
  request.has_temperature = true;
  request.temperature = 0.0;
  request.send_reasoning_effort = false;

  Message system = Message::make("system",
                                 "You compress conversation history for a software-engineering "
                                 "agent. Reply with the updated summary only: terse, factual, "
                                 "bullet points, no preamble. Answer directly - do not spend "
                                 "the budget on reasoning about the task.");
  Message user = Message::make(
      "user",
      std::string("PRIOR checkpoint (may be empty):\n") +
          (session->summary.empty() ? "(none)" : session->summary) +
          "\n\nConversation segment to fold in:\n" + segment +
          "\n\nWrite the consolidated summary that replaces both.\n"
          "- If the PRIOR checkpoint exists, do not copy it forward verbatim: keep facts that are "
          "still true, drop stale ones, merge what is new.\n"
          "- Preserve exact file paths, commands, error strings, identifiers and numbers.\n"
          "- Summarise the conversation only. The tool calls are listed separately below; do not "
          "describe what a tool printed - the files it wrote are still there and will be reopened.\n"
          "- Do not mention this summarisation request or that the context was compacted.");
  request.messages.push_back(system.to_wire(false));
  request.messages.push_back(user.to_wire(false));

  // The largest budget the retry may ask for: the model's own output cap.
  long long budget_cap =
      (model_info && model_info->max_output_tokens > 0) ? model_info->max_output_tokens : 32768;

  std::string summary;
  for (int attempt = 0; attempt < 2; ++attempt) {
    request.max_tokens = summary_budget;
    const ChatResult chat = llm_chat(request, DeltaCallback(), cancel);
    if (chat.cancelled) return false;
    if (chat.ok) {
      summary = trim(chat.content);
      if (!summary.empty()) break;
      // Reasoning only: the model used the whole budget thinking and never
      // wrote the summary. Ask again, with four times the room.
      if (attempt == 0 && (!chat.reasoning.empty() || chat.finish_reason == "length")) {
        long long bigger = summary_budget * 4;
        // The model's documented output cap limits the growth - but only when
        // it is above the budget we already use: a config whose cap is
        // smaller than the summary budget must not stop the retry, or the
        // compaction would stay broken exactly where it is broken.
        if (budget_cap > summary_budget && bigger > budget_cap) bigger = budget_cap;
        if (bigger > summary_budget) {
          LOG_WARN("compaction: the model answered with reasoning only (",
                   chat.reasoning.size(), " bytes of reasoning, no summary); asking again with ",
                   bigger, " tokens");
          summary_budget = bigger;
          continue;
        }
      }
    }
    LOG_WARN("compaction: summarisation failed (", chat.http_status, "): ",
             chat.error.empty() ? chat.detail : chat.error,
             chat.reasoning.empty() ? "" : " (the model only sent reasoning)");
    return false;
  }
  if (summary.empty()) return false;

  // The tools that ran in the folded part, in one line: what was done, not
  // how every call looked.
  if (!tools_used.empty()) {
    std::string line = "\n[tools used before the compaction] ";
    for (std::size_t i = 0; i < tools_used.size(); ++i) {
      if (i) line += ", ";
      line += tools_used[i];
    }
    summary += line;
  }
  session->summary = summary;
  session->summary_upto = split;
  session->info.updated_at = now_iso8601();
  LOG_INFO("compaction: summary now covers ", split, "/", total, " messages (", session->summary.size(),
           " bytes), folded ", segment.size(), " bytes of transcript");
  workspace.log("INFO", "compaction: summary now covers " + std::to_string(split) + " messages");
  return true;
}

bool Agent::maybe_compact(Workspace& workspace, Session* session, const std::string& provider,
                          const std::string& model, const ModelInfo* model_info,
                          std::atomic<bool>* cancel, const EventEmitter& emit, bool force,
                          const std::string& persona_override,
                          const std::string& task_context, const Role* role) {
  if (!session) return false;
  const Settings& st = workspace.settings();
  if (!st.enable_compaction) return false;
  if (cancel && cancel->load()) return false;

  std::vector<Message> probe;
  ContextStats stats;
  build_context(workspace, *session, model_info, &probe, &stats, persona_override, task_context,
                role);

  // The accumulated history: the summary (what the older turns cost now)
  // plus the unsummarised tail. The trigger is 65% of the model's window -
  // compacting at the hard boundary means the next turn is over it again.
  const long long pressure = stats.live_used + stats.summary_tokens;
  if (!force && pressure < stats.trigger) return false;
  if (stats.trigger <= 0) return false;

  // What the history may occupy after the compaction: the target (a fraction
  // of the model's window) minus the room the summary itself needs - the
  // summary is part of the compressed context, so it counts towards the
  // target just like the verbatim tail does.
  //
  // The summary budget is half the target, with a floor of 1536 tokens (what a
  // thinking model needs before it answers with thoughts only) and the
  // configured cap as the ceiling.
  const long long configured_cap =
      st.compaction_summary_max_tokens > 0 ? st.compaction_summary_max_tokens : 4096;
  long long summary_room = stats.target / 2;
  if (summary_room < 1536) summary_room = 1536;
  if (summary_room > configured_cap) summary_room = configured_cap;
  long long retain = stats.target > summary_room ? stats.target - summary_room : stats.target / 2;
  if (retain < 1024) retain = 1024;
  // INFO, not DEBUG: "the context reached 87% and nothing was compacted" is
  // exactly the question an operator asks, and the answer is in this line.
  LOG_INFO("compaction: pressure live=", stats.live_used, " summary=", stats.summary_tokens,
           " trigger=", stats.trigger, " target=", stats.target, " budget=", stats.budget,
           " retain=", retain, " force=", force ? 1 : 0);

  // The compaction is retried: the summary that comes back may be bigger (or
  // smaller) than the room it was given, and the target has to be met either
  // way. A real failure is reported instead of pretending a partial
  // compaction was enough.
  const int max_attempts = force ? 1 : (st.compaction_retries > 0 ? st.compaction_retries + 1 : 1);
  bool changed = false;
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    if (cancel && cancel->load()) break;
    if (!compact_history(workspace, session, provider, model, model_info, cancel, retain,
                         summary_room)) {
      break;
    }
    changed = true;
    probe.clear();
    build_context(workspace, *session, model_info, &probe, &stats, persona_override, task_context);
    // What the target is about: the compressed context - the summary and the
    // verbatim tail together. The summary is what the older turns cost now.
    const long long total = stats.live_used + stats.summary_tokens;
    if (total <= stats.target) break;
    // Still too big: fold more of it away. The summary grows a little with
    // every round, so the verbatim tail has to give up the difference.
    const long long over = total - stats.target;
    retain = retain > over ? retain - over : 1024;
    if (attempt + 1 < max_attempts) {
      LOG_INFO("compaction: still above the target (", total, " > ", stats.target,
               "); folding further, retain=", retain);
    } else {
      LOG_WARN("compaction: still above the target after ", attempt + 1,
               " attempt(s) (", total, " > ", stats.target,
               "); the last turn alone may exceed it");
    }
  }

  // The summary could not be produced (a network error, a model that only
  // thinks, a provider that refuses the request). The session must not die
  // because of that: drop the oldest turns instead. The model loses that part
  // of the history, but the turn continues - and the next compaction has a
  // summary to work with again.
  bool dropped = false;
  if (!changed) {
    dropped = drop_oldest_turns(workspace, session, retain);
    if (dropped) {
      changed = true;
      probe.clear();
      build_context(workspace, *session, model_info, &probe, &stats, persona_override, task_context);
    }
  }
  if (!changed) return false;
  std::string save_err;
  if (!workspace.save_session(*session, &save_err)) {
    LOG_WARN("compaction: cannot persist the session: ", save_err);
  }
  if (emit) {
    nlohmann::json event = nlohmann::json::object();
    event["type"] = "compaction";
    event["covered_messages"] = session->summary_upto;
    event["total_messages"] = session->messages.size();
    event["summary_bytes"] = session->summary.size();
    event["live_tokens"] = static_cast<long long>(stats.live_used);
    event["summary_tokens"] = static_cast<long long>(stats.summary_tokens);
    event["context_tokens"] = static_cast<long long>(stats.live_used + stats.summary_tokens);
    event["trigger_tokens"] = static_cast<long long>(stats.trigger);
    event["target_tokens"] = static_cast<long long>(stats.target);
    // true => the summary failed and the oldest turns were dropped instead.
    event["dropped"] = dropped;
    emit(event);
  }
  return true;
}

/// The last resort of the compaction: the summary could not be made, so the
/// oldest turns are dropped instead. The history keeps its shape (the dropped
/// part is a whole number of turns), the session stays usable, and the next
/// compaction starts from a clean base.
bool Agent::drop_oldest_turns(Workspace& workspace, Session* session, long long retain_tokens) {
  if (!session) return false;
  const std::size_t before = session->summary_upto;
  const std::size_t total = session->messages.size();
  std::size_t split = fold_split(workspace, *session, retain_tokens);
  if (split == 0) {
    // The unsummarised part is smaller than the tail we wanted to keep: drop
    // its oldest turn anyway. A session that cannot shrink is a session that
    // dies with "context window exceeds limit".
    for (std::size_t i = session->summary_upto + 1; i < total; ++i) {
      if (session->messages[i].role == "user") {
        split = i;
        break;
      }
    }
  }
  if (split <= before) return false;
  session->summary_upto = split;
  session->info.updated_at = now_iso8601();
  LOG_WARN("compaction: no summary could be produced; dropped the oldest ", split - before,
           " messages instead (the model will not see them any more)");
  workspace.log("WARN", "compaction: dropped " + std::to_string(split - before) +
                           " old messages (no summary available)");
  return true;
}

}  // namespace tea
