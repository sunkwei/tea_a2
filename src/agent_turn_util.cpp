// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// agent_turn_util.cpp -- the helpers a turn shares (they used to sit in the
// anonymous namespace of agent_turn.cpp; the phases live in two other files now).
#include "agent_turn_internal.h"

#include <cstdio>
#include <set>
#include <sstream>
#include <string>

#include "env.h"
#include "http.h"
#include "log.h"
#include "mcp.h"
#include "util.h"
#include "version.h"

namespace tea {

///
/// 模型在原地打转时，每次的签名都一样：同一个工具、同样的参数，来回三四次。
/// 参数按 JSON 规范化（键序不同的同一份参数算同一个），解析失败时退回模型
/// 发过来的原文。
std::string iteration_signature(const ChatResult& chat) {
  if (chat.tool_calls.empty()) return std::string();
  std::string sig;
  for (std::size_t i = 0; i < chat.tool_calls.size(); ++i) {
    const ToolCall& c = chat.tool_calls[i];
    sig += c.name;
    sig += '\x1f';
    sig += c.arguments.is_object() && !c.arguments.empty() ? c.arguments.dump() : c.raw_arguments;
    sig += '\x1e';
  }
  return sig;
}
/// 人话：这一轮重复的是什么（"toolkit_exec(ls -la)"）。给中断提示用。
std::string describe_iteration(const ChatResult& chat) {
  if (chat.tool_calls.empty()) return "同样的内容";
  std::string out;
  for (std::size_t i = 0; i < chat.tool_calls.size(); ++i) {
    const ToolCall& c = chat.tool_calls[i];
    if (!out.empty()) out += "、";
    out += c.name;
    const std::string args = c.arguments.is_object() && !c.arguments.empty()
                                 ? c.arguments.dump()
                                 : c.raw_arguments;
    if (!args.empty() && args != "{}") {
      out += "(";
      out += args.size() > 80 ? args.substr(0, 80) + "..." : args;
      out += ")";
    }
  }
  return out;
}
/// 提醒模型：它连着几次给出同一个调用、连回来的结果也一样。
///
/// 内核分不出「在等某样东西变」与「在原地打转」——两者在它眼里都是同一个
/// 调用、同一个结果。**模型自己分得出**，所以由它来说明自己在等什么，并且
/// 把等待变成看得见的差异（命令里带上时间/计数），这样下一轮的结果就不一样了。
/// 提醒之后仍然原样重复，那才是真的打转。
std::string build_repeat_notice(int count, int remaining, const std::string& detail) {
  std::ostringstream out;
  out << "[repeat notice] You have called " << detail
      << " with exactly the same arguments and got exactly the same result " << count
      << " times in a row. The harness sees the same call and the same output every round and "
         "cannot tell waiting from going in circles - only you can.\n"
      << "If you are waiting for something to change (a build, a service, a port), keep waiting "
         "but make the wait visible: put the current time or a counter into the command, or watch "
         "a different signal, so the output differs from round to round.\n"
      << "If you are going in circles, stop repeating and do something else now.\n";
  if (remaining > 0) {
    out << "One more call with exactly the same arguments and exactly the same result ends "
           "this turn.";
  } else {
    out << "This turn ends here.";
  }
  return out.str();
}
/// 一次工具结果的指纹：长度 + FNV-1a。打转的判据是「调用和结果都一样」，
/// 结果文本可能很长，签名里只放指纹。
std::string result_fingerprint(const std::string& text) {
  unsigned long long h = 1469598103934665603ull;  // FNV-1a
  for (std::size_t i = 0; i < text.size(); ++i) {
    h ^= static_cast<unsigned char>(text[i]);
    h *= 1099511628211ull;
  }
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%016llx:%llu", h,
                static_cast<unsigned long long>(text.size()));
  return std::string(buf);
}
void accumulate_usage(ChatUsage* total, const ChatUsage& part) {
  if (!part.present) return;
  total->present = true;
  total->prompt_tokens += part.prompt_tokens;
  total->completion_tokens += part.completion_tokens;
  total->total_tokens += part.total_tokens;
  // Cache hits have to be summed as well, otherwise a multi-iteration turn
  // reports a 0% hit rate even when every single request was a prefix hit.
  total->cached_tokens += part.cached_tokens;
  total->raw = part.raw;
}
nlohmann::json usage_json(const ChatUsage& usage) {
  if (!usage.present) {
    nlohmann::json j = nlohmann::json::object();
    j["prompt_tokens"] = 0;
    j["completion_tokens"] = 0;
    j["total_tokens"] = 0;
    j["cached_tokens"] = 0;
    return j;
  }
  return usage.to_json();
}
/// Prompt tokens a tool call adds: its name plus the raw JSON arguments.
long long estimate_tool_call_tokens(const std::vector<ToolCall>& calls) {
  long long total = 0;
  for (std::size_t i = 0; i < calls.size(); ++i) {
    total += Agent::estimate_tokens(calls[i].name) + Agent::estimate_tokens(calls[i].raw_arguments) + 4;
  }
  return total;
}
/// Output speed is measured over the streaming window, not over the whole
/// request: queueing and network latency would otherwise drag the number down.
/// A window shorter than a quarter second is noise (single-chunk replies,
/// non-streaming requests), so those fall back to the total request time.
long long effective_generation_ms(const ChatResult& chat) {
  return chat.generation_ms >= 250 ? chat.generation_ms : chat.elapsed_ms;
}
/// The `metrics` block of `iteration_end` / `done`: exactly what the UI needs to
/// render output speed, cache hit rate and context-window usage.
nlohmann::json metrics_json(long long max_context_tokens, long long context_tokens,
                            long long output_tokens, long long ttft_ms, long long generation_ms,
                            bool estimated, long long elapsed_ms) {
  nlohmann::json j = nlohmann::json::object();
  j["max_context_tokens"] = max_context_tokens;
  j["context_tokens"] = context_tokens;
  j["output_tokens"] = output_tokens;
  j["ttft_ms"] = ttft_ms;
  j["generation_ms"] = generation_ms;
  // true => the provider sent no usage and these are local estimates.
  j["estimated"] = estimated;
  j["elapsed_ms"] = elapsed_ms;
  return j;
}
/// Does this error say "I do not know the field `stream_options`"? Gateways
/// differ in wording, so look for the field name itself, plus the usual
/// "unknown/unrecognized/unexpected field" phrasing.
bool rejects_stream_options(const std::string& message) {
  const std::string lowered = to_lower(message);
  if (lowered.find("stream_options") == std::string::npos &&
      lowered.find("include_usage") == std::string::npos) {
    return false;
  }
  static const char* const kHints[] = {"unknown", "unrecognized", "unrecognised", "unexpected",
                                       "not supported", "unsupported", "invalid", "not allowed",
                                       "extra fields", "not permitted"};
  for (std::size_t i = 0; i < sizeof(kHints) / sizeof(kHints[0]); ++i) {
    if (lowered.find(kHints[i]) != std::string::npos) return true;
  }
  return false;
}
/// Providers word "your request does not fit" differently; recognise the family
/// so one forced compaction can rescue the request (dsh's overflow trigger).
bool looks_like_context_overflow(const std::string& lowered) {
  static const char* const kMarkers[] = {
      "context length",          "context_length_exceeded", "maximum context",
      "context window",          "too many tokens",         "prompt is too long",
      "reduce the length",       "exceeds the model",       "input is too long",
      "上下文长度",              "超出上下文"};
  for (std::size_t i = 0; i < sizeof(kMarkers) / sizeof(kMarkers[0]); ++i) {
    if (lowered.find(kMarkers[i]) != std::string::npos) return true;
  }
  return false;
}
/// Tool-call ids have to be unique inside a session. A provider may reuse an
/// id (or send none at all, and we fall back to "call_1"), and two answers to
/// the same call are a request no provider accepts - MiniMax rejects the whole
/// conversation with "invalid params, 400 (2013)" (verified 2026-10-23).
/// The ids are ours to choose: the provider only has to see the same id on the
/// call and on its answer.
void make_tool_call_ids_unique(const Session* session, std::vector<ToolCall>* calls) {
  std::set<std::string> used;
  if (session) {
    for (std::size_t i = 0; i < session->messages.size(); ++i) {
      const Message& m = session->messages[i];
      for (std::size_t k = 0; k < m.tool_calls.size(); ++k) used.insert(m.tool_calls[k].id);
      if (!m.tool_call_id.empty()) used.insert(m.tool_call_id);
    }
  }
  for (std::size_t i = 0; i < calls->size(); ++i) {
    ToolCall& call = (*calls)[i];
    if (call.id.empty()) call.id = "call_" + std::to_string(i + 1);
    if (used.insert(call.id).second) continue;
    const std::string base = call.id;
    int n = 2;
    std::string candidate = base + "_" + std::to_string(n);
    while (!used.insert(candidate).second) {
      ++n;
      candidate = base + "_" + std::to_string(n);
    }
    call.id = candidate;
    LOG_WARN("llm: the provider reused the tool-call id '", base,
             "'; renamed it to '", candidate, "' so the history keeps one answer per call");
  }
}
/// Answer the tool calls of the last assistant message that nobody replied to.
///
/// The agent answers the calls of an iteration one by one, so a turn that was
/// interrupted (or that failed) in between leaves a call without an answer.
/// Such a request is rejected by the provider ("invalid params, 400 (2013)" on
/// MiniMax), i.e. an interrupt would leave the session unusable. Filling the
/// gap restores it - and the text says the work did not happen, so the next
/// turn does not assume it did.
int close_dangling_tool_calls(Session* session,
                              std::vector<std::pair<std::string, std::string> >* filled_out) {
  if (!session) return 0;

  // The calls that can miss an answer are the ones of the last assistant
  // message: the loop answers them in order, right after it.
  std::size_t assistant_index = session->messages.size();
  for (std::size_t i = session->messages.size(); i-- > 0;) {
    if (session->messages[i].role == "assistant" && !session->messages[i].tool_calls.empty()) {
      assistant_index = i;
      break;
    }
  }
  if (assistant_index == session->messages.size()) return 0;

  std::set<std::string> answered;
  for (std::size_t i = assistant_index + 1; i < session->messages.size(); ++i) {
    const Message& m = session->messages[i];
    if (m.role == "tool" && !m.tool_call_id.empty()) answered.insert(m.tool_call_id);
  }

  int filled = 0;
  const std::vector<ToolCall>& calls = session->messages[assistant_index].tool_calls;
  for (std::size_t k = 0; k < calls.size(); ++k) {
    const ToolCall& call = calls[k];
    if (call.id.empty() || answered.find(call.id) != answered.end()) continue;
    Message tool_message;
    tool_message.role = "tool";
    tool_message.tool_call_id = call.id;
    tool_message.name = call.name;
    tool_message.content =
        "cancelled by user: the turn was interrupted before this tool ran, so it did not happen";
    tool_message.ok = false;
    tool_message.created_at = now_iso8601();
    session->messages.push_back(tool_message);
    if (filled_out) filled_out->push_back(std::make_pair(call.id, call.name));
    ++filled;
  }
  return filled;
}
/// Does the allowlist name this tool? An entry may end with '*' to name a
/// family: "mcp__*" is every tool of an MCP server.
bool tool_allowed_by(const std::vector<std::string>& allow, const std::string& name) {
  for (std::size_t k = 0; k < allow.size(); ++k) {
    const std::string& pattern = allow[k];
    if (pattern == name) return true;
    if (!pattern.empty() && pattern[pattern.size() - 1] == '*' &&
        name.size() >= pattern.size() - 1 &&
        name.compare(0, pattern.size() - 1, pattern, 0, pattern.size() - 1) == 0) {
      return true;
    }
  }
  return false;
}
}  // namespace tea
