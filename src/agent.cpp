// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "agent.h"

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

/// How much of agent.md goes into the system prompt. The file itself is capped
/// at 32 KB on disk; the prompt only needs the part that changes behaviour, and
/// a smaller cap keeps the per-turn prompt cache stable and cheap.
constexpr std::size_t kAgentDocPromptBytes = 6000;

/// How the budget is split when agent.md is too long for the prompt: the head
/// (the index) and the tail (the newest entries) both survive, the middle is
/// dropped. The head used to take the whole budget, which meant the entries
/// op=append had just added - they land at the end - were the first thing to
/// disappear.
constexpr std::size_t kAgentDocHeadBytes = 4000;
constexpr std::size_t kAgentDocTailBytes = 1600;

/// How many journal days the tail block points at. The days that have a
/// page, newest first - the design says "the last three to seven days"
/// (docs/memory-design.md 2.2). The pointer is one line per day; the page
/// itself is read on demand.
constexpr std::size_t kJournalPointerDays = 7;

/// How many images toolkit_load_image may attach in one turn. Each one costs
/// roughly a thousand tokens on every later request of the turn (and of every
/// turn after it, since they stay in the history), so the cap exists to keep a
/// curious model from filling the window with screenshots.
constexpr std::size_t kMaxToolImagesPerTurn = 6;

/// Base64 payload budget for the images re-sent with one request. A vision
/// conversation accumulates pictures; without a cap a long session would
/// re-upload everything on every iteration until the provider rejects it.
constexpr std::size_t kMaxEncodedImageBytesPerTurn = 24u * 1024u * 1024u;

/// 一次迭代的"输出"签名：模型这一轮要调的工具（名字 + 参数）。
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

/// What the request that failed looked like. A provider that answers 400
/// usually says what it disliked - but not always ("invalid params, 400
/// (2013)" on MiniMax says nothing), and then the size of the request is the
/// only clue left.
struct RequestStats {
  std::size_t messages = 0;
  std::size_t tool_calls = 0;
  std::size_t bytes = 0;
  int repairs = 0;
  std::size_t images_dropped = 0;
};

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


}  // namespace

bool resolve_reasoning_echo(const AppConfig& config, const ProviderInfo& provider) {
  bool learned = false;
  if (config.lookup_reasoning_echo(provider.name, &learned)) return learned;

  if (provider.reasoning_echo == ReasoningEcho::Keep) return true;
  if (provider.reasoning_echo == ReasoningEcho::Strip) return false;

  // Auto: the two behaviours are both real. DeepSeek's API reference documents
  // reasoning_content only as an *output* field of the assistant message, so we
  // do not send it there. opencode.ai and other thinking-mode gateways reject a
  // follow-up request that omits it ("The `reasoning_content` in the thinking
  // mode must be passed back to the API"), so we keep it everywhere else. If a
  // provider still disagrees, run_turn flips this and retries once.
  const ParsedUrl url = parse_url(provider.api_url);
  if (!url.valid) return false;
  const std::string host = to_lower(url.host);
  if (host == "deepseek.com" || ends_with(host, ".deepseek.com")) return false;
  return true;
}

long long Agent::estimate_tokens(const std::string& text) {
  // Per-script heuristic: ASCII runs about 3 characters per token, CJK about one
  // token per character, and other scripts (Cyrillic, Arabic, emoji...) sit in
  // between. Markdown/JSON punctuation is counted with the ASCII run, which makes
  // the estimate slightly conservative - the direction we want.
  //
  // Three characters per token, not four: the estimate has to survive the
  // difference between our tokenizer and the provider's. A request we call
  // "fits" has to fit for real, otherwise the provider answers 400 ("context
  // window exceeds limit") and the turn is lost.
  long long ascii = 0;
  long long cjk = 0;
  long long other = 0;
  for (std::size_t i = 0; i < text.size();) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      if (c != ' ' && c != '\n' && c != '\t' && c != '\r') ++ascii;
      ++i;
      continue;
    }
    unsigned int cp = 0;
    std::size_t len = 1;
    if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1Fu;
      len = 2;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0Fu;
      len = 3;
    } else if ((c & 0xF8) == 0xF0) {
      cp = c & 0x07u;
      len = 4;
    } else {
      ++other;
      ++i;
      continue;
    }
    for (std::size_t k = 1; k < len && i + k < text.size(); ++k) {
      cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3Fu);
    }
    i += len;
    const bool wide =
        (cp >= 0x3040 && cp <= 0x30FF) ||   // kana
        (cp >= 0x3400 && cp <= 0x4DBF) ||   // CJK extension A
        (cp >= 0x4E00 && cp <= 0x9FFF) ||   // CJK unified
        (cp >= 0xAC00 && cp <= 0xD7AF) ||   // hangul
        (cp >= 0xF900 && cp <= 0xFAFF) ||   // CJK compatibility
        (cp >= 0xFF00 && cp <= 0xFF60);     // fullwidth forms
    if (wide) {
      ++cjk;
    } else {
      ++other;
    }
  }
  const long long total = ascii / 3 + cjk + other / 2;
  return total > 0 ? total + 4 : 4;
}
long long Agent::estimate_tokens(const std::vector<Message>& messages) {
  long long total = 0;
  for (std::size_t i = 0; i < messages.size(); ++i) {
    const Message& m = messages[i];
    total += estimate_tokens(m.content);
    total += estimate_tokens(m.reasoning);
    for (std::size_t k = 0; k < m.tool_calls.size(); ++k) {
      total += estimate_tokens(m.tool_calls[k].name);
      total += estimate_tokens(m.tool_calls[k].raw_arguments);
    }
    total += 8;
  }
  return total;
}

/// Does the allowlist name this tool? An entry may end with '*' to name a
/// family: "mcp__*" is every tool of an MCP server.
static bool tool_allowed_by(const std::vector<std::string>& allow, const std::string& name) {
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

/// The extra directories this turn may touch, as the prompt should say it.
static std::string allowed_roots_line(const Workspace& workspace) {
  const std::vector<std::string>& roots = workspace.allowed_roots();
  if (roots.empty()) return std::string();
  std::string out = "- File tools may also access these directories in this turn: ";
  for (std::size_t i = 0; i < roots.size(); ++i) {
    out += (i ? ", " : "");
    out += roots[i];
  }
  out += "\n";
  return out;
}

std::string Agent::build_system_prompt(const Workspace& workspace, const Session& session,
                                           const std::string& persona_override,
                                           const std::string& task_context,
                                           const Role* role) const {
  const EnvironmentInfo& env = machine_environment();
  const Settings& st = workspace.settings();
  std::ostringstream out;
  // Persona precedence, most specific first:
  //   1. the caller's own prompt (a caller that drives its own policy);
  //   2. the role's `system_prompt` (the stage profile of this turn);
  //   3. `<workspace>/.tea_agent_run/system_prompt.md`, read fresh on every call
  //      so an edit in the UI reaches the *next* turn (or the next iteration of
  //      a running one) without a restart;
  //   4. the workspace's `settings.yaml: system_prompt` (loaded when opened);
  //   5. the machine-level default (tea_agent.yaml or the built-in rules).
  // A caller that drives its own policy may hand in the persona it wants;
  // it wins over the workspace file, which in turn wins over the machine default.
  const std::string override_prompt = trim(persona_override);
  const std::string role_prompt = role ? trim(role->system_prompt) : std::string();
  const std::string workspace_prompt = trim(workspace.load_system_prompt());
  if (!override_prompt.empty()) {
    out << override_prompt << "\n\n";
  } else if (!role_prompt.empty()) {
    out << role_prompt << "\n\n";
  } else if (!workspace_prompt.empty()) {
    out << workspace_prompt << "\n\n";
  } else if (!st.system_prompt.empty()) {
    out << st.system_prompt << "\n\n";
  } else {
    out << config_->default_system_prompt() << "\n\n";
  }

  // The stage profile of this turn (see role.h). It is resolved once, when the
  // turn starts, and frozen for the turn - switching the role applies to the
  // next turn, not in the middle of this one. The block says what the stage is
  // and what it may not do, so a refused command reads as a rule of the stage
  // instead of a bug.
  if (role && !role->id.empty()) {
    out << "\nCurrent role: " << role->display_name << " (" << role->id << ")";
    if (!role->description.empty()) out << " - " << role->description;
    out << "\n";
    if (!role->checklist.empty()) {
      out << "Rules of this stage:\n" << role->checklist << "\n";
    }
    if (role->read_only) {
      out << "This stage is read-only: the file tools cannot write, create, move or delete "
             "anything. Deliver your result in the answer.\n";
    }
    if (!role->tools.empty()) {
      out << "Tools available in this stage: ";
      for (std::size_t i = 0; i < role->tools.size(); ++i) {
        if (i) out << ", ";
        out << role->tools[i];
      }
      out << "\n";
    }
    if (!role->reasoning_effort.empty() && role->reasoning_effort != "auto") {
      out << "This stage thinks with reasoning_effort: " << role->reasoning_effort
             << " - answer accordingly (do not plan a long chain of work).\n";
    }
    if (!role->exec.deny.empty()) {
      out << "Commands this stage must not run: ";
      for (std::size_t i = 0; i < role->exec.deny.size(); ++i) {
        if (i) out << ", ";
        out << role->exec.deny[i];
      }
      out << "\n";
    }
    if (!role->exec.allow.empty()) {
      out << "Commands this stage may run: ";
      for (std::size_t i = 0; i < role->exec.allow.size(); ++i) {
        if (i) out << ", ";
        out << role->exec.allow[i];
      }
      out << "\n";
    }
  }

  // Everything below is probed from the real device and kept byte-stable for the
  // process/session lifetime: a varying block at the head of the conversation
  // would invalidate the provider's prompt cache on every single turn.
  out << "Environment (probed from this device at startup)\n";
  out << "- OS: " << env.os_name;
  if (!env.os_version.empty()) out << " " << env.os_version;
  out << " (" << env.arch << ")\n";
  if (!env.hostname.empty()) out << "- Host: " << env.hostname << "\n";
  if (!env.timezone.empty()) out << "- Time zone: " << env.timezone << "\n";
  out << "- CPUs: " << env.cpu_count;
  if (env.memory_total_bytes > 0) out << ", memory: " << binary_size(env.memory_total_bytes);
  out << "\n";
  if (workspace.free_bytes() > 0) {
    out << "- Free space on the workspace volume: " << binary_size(workspace.free_bytes()) << "\n";
  }

  const std::string active_shell = st.shell.empty() ? default_shell() : st.shell;
  out << "- toolkit_exec shell: " << active_shell;
  if (!env.shells.empty()) {
    std::string others;
    for (std::size_t i = 0; i < env.shells.size(); ++i) {
      if (env.shells[i].name == active_shell) continue;
      if (!others.empty()) others += ", ";
      others += env.shells[i].name;
    }
    out << " (also installed: " << (others.empty() ? "none" : others) << ")";
  }
  out << "\n";
  out << "- Workspace root: " << workspace.root() << "\n";
  out << "- Agent run directory: " << workspace.run_dir() << "\n";
  out << "- Default command timeout: " << st.command_timeout_ms << " ms\n";
  if (st.allow_outside_workspace) {
    // Say so explicitly: the boundary being lifted changes what the tools will
    // actually accept, and a model that assumes it is still sandboxed wastes
    // turns on refusals (or, worse, tells the user it cannot do something it can).
    out << "- File tools may access paths OUTSIDE the workspace root: the operator "
           "lifted the workspace boundary for this workspace (allow_outside_workspace). "
           "Prefer staying inside the workspace unless the task really needs another "
           "path, and never modify anything outside it without being asked.\n";
  } else {
    out << "- File tools are restricted to the workspace root";
    const std::string extra = allowed_roots_line(workspace);
    if (!extra.empty()) {
      out << ", plus the directories this turn was given";
      out << extra;
    } else {
      out << ".\n";
    }
  }
  if (!session.info.created_at.empty()) {
    out << "- Session started (UTC): " << session.info.created_at << "\n";
  }
  out << "- The wall clock is intentionally not injected here; run `date` or "
         "`echo %DATE% %TIME%` when the current time matters.\n";
  out << "- This instance is " << tea::a2_instance_id()
      << ". Another tea_a2 on the network is a plain HTTP endpoint (`POST /api/chat`, "
         "`GET /api/chat/turn?s=<session_id>`, `POST /api/chat/stop`): drive it with curl "
         "through toolkit_exec. Add `-H \"X-A2-Chain: $TEA_A2_CHAIN\"` to every such "
         "request - the variable holds the chain of instances already asked, and an instance "
         "that finds itself in it refuses the request (a loop: A drives B drives A). Every "
         "response says its own id in `X-A2-Instance` and the chain so far in `X-A2-Chain`.\n";

  const std::string& instructions = workspace.instructions();
  if (!instructions.empty()) {
    out << "\nWorkspace instructions (from .tea_agent_run/instructions.md)\n";
    out << instructions << "\n";
  }



  // A turn that works on a queued task. The model has to know: without this it
  // treats the work as an ordinary question, never reports progress, and never
  // asks the user when it is stuck - the task record then says "0%" for the
  // whole run and the scheduler has nothing to watch.
  if (!task_context.empty()) {
    out << "\nThis turn works on a QUEUED TASK: " << task_context << "\n";
    out << "The work was put in a queue to be done later; a scheduler started it when the "
           "provider had quota left. Two things follow from that:\n";
    out << "  * Report on the task with toolkit_task (op=update): progress=0-100 and a one-line "
           "note of what you just did. That report is what the task server records and shows - "
           "without it the task looks like nothing happened.\n";
    out << "  * If the work cannot go on without the user, report it with "
           "needs_confirmation=true and your question. The task then waits for an answer instead "
           "of being marked done - say what you need and stop there.\n";
    out << "Do the work as if the user had asked for it right now: the queue says when it "
           "starts, not what it is.\n";
  }
  return out.str();
}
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

std::string Agent::build_tail_block(const Workspace& workspace, const Session& session,
                                     const std::string& task_context,
                                     const std::string& repeat_notice) const {
  std::ostringstream out;

  // The compact history travels with the other blocks that change while the
  // conversation goes on - NOT in the head.  The head has to stay
  // byte-identical, or the provider throws the whole prefix cache away: one
  // changed character in the head system message drops the hit rate from
  // 98.9% to 3.5% (measured against api.minimax.cn, 2026-12-05).  The tail
  // block is the LAST message of the request, so a summary that changes on
  // every compaction costs the tail of the cache and not the conversation.
  if (!session.summary.empty()) {
    out << "\nCompact history (older turns were summarised to save context; treat "
           "these as established facts)\n";
    out << session.summary << "\n";
  }

  // The experience log: unlike instructions.md (the user's rules, cached for
  // the process lifetime) this file is written by the agent, so it is read
  // fresh on every turn. It is injected even when empty, together with the
  // rule for maintaining it - an empty file that nobody is told about never
  // gets used.
  {
    bool doc_truncated = false;
    std::string doc = workspace.load_agent_doc(&doc_truncated);
    doc = trim(doc);
    if (doc.size() > kAgentDocPromptBytes) {
      // The head AND the tail both survive. The head holds the index (what is
      // where); the tail holds the newest entries - and op=append writes to the
      // tail, so a head-only cut hid every entry the model had just added.
      // Only the middle goes: it is the part a reader can look up on demand.
      std::string head = truncate_utf8(doc, kAgentDocHeadBytes, nullptr);
      std::string tail = truncate_utf8_tail(doc, kAgentDocTailBytes);
      doc = head + "\n... [agent.md: 中段省略（超出注入预算）；完整文件用 toolkit_agent_doc 读] ...\n" +
            tail;
      doc_truncated = true;
    }
    out << "Workspace experience (`.tea_agent_run/agent.md`, maintained by you across sessions)\n";
    if (doc.empty()) {
      out << "(empty so far)\n";
    } else {
      out << doc << "\n";
    }
    out << "Keep it an INDEX, not a document: one line per entry - a short description and "
           "**where the detail lives** (a file, a section heading, a script path). The detail "
           "belongs in the place you point at, not in here: this file is injected into every "
           "turn, so a paragraph written here is paid for on every turn. When you learn "
           "something, append one line with toolkit_agent_doc (op=append) naming the detail's "
           "home; put reusable scripts under `.tea_agent_run/scripts/` and point at them here. "
           "Merge or drop stale entries instead of piling up history.";
    if (doc_truncated) out << " (The copy above is truncated.)";
    out << "\n";
  }

  // The focus of this turn: the question that was asked. It decides which
  // notes are relevant and which pages come first in the catalog.
  std::string focus;
  for (std::size_t i = session.messages.size(); i > 0; --i) {
    const Message& m = session.messages[i - 1];
    if (m.role == "user" && !m.content.empty()) {
      focus = m.content;
      break;
    }
  }
  if (!task_context.empty()) {
    if (!focus.empty()) focus += "\n";
    focus += task_context;
  }
  if (focus.size() > 8192) focus = truncate_utf8(focus, 8192);

  // The memory block. What a person wrote down comes first (always in force),
  // then what the agent has reason to trust, then what looks relevant to this
  // conversation, then a deterministic sample of the fading notes. The order is
  // fixed by the workspace (see select_memory_for_prompt) so the block stays
  // cacheable; the tier of a note, not its position in the file, decides where
  // it goes.
  const MemoryPrompt memory = workspace.select_memory_for_prompt(
      focus, workspace.id() + "|" + now_iso8601().substr(0, 10));
  out << memory.text;
  if (memory.truncated_strong > 0) {
    workspace.log("warn", "memory: " + std::to_string(memory.strong_total) +
                              " strong notes, " + std::to_string(memory.strong) +
                              " fit the prompt budget (truncated " +
                              std::to_string(memory.truncated_strong) + ")");
  }

  // The catalog of the knowledge pages: one line per page, the ones that
  // matter for this conversation first. The pages themselves are not in the
  // prompt - they are read on demand.
  const KnowledgeCatalog catalog = workspace.knowledge_catalog(
      focus, static_cast<std::size_t>(workspace.settings().memory_catalog_lines));
  out << catalog.text;

  // The journal: what happened today, in the order it happened. It is the
  // process, not the conclusion - a conclusion that will be needed every time
  // is a note above.
  //
  // The dates come first: the days that have a page, so a session that
  // crosses midnight still knows what yesterday was about (the pages
  // themselves are read on demand). Then the rule for writing today's page -
  // the model needs the date to name the file, and it is the local date, not
  // the UTC one: a day is the day the person lived through.
  const JournalPointers journal = workspace.journal_pointers(kJournalPointerDays);
  out << "\n" << journal.text;
  out << "Journal (`.tea_agent_run/journal/YYYY-MM-DD.md`, one page per day): when "
         "something worth remembering happened today - what was done, what came of "
         "it, what got in the way - write it on today's page ("
      << journal.today
      << ".md). The process, not the "
         "conclusion (a conclusion you will need every time is a note above). Use the "
         "file tools; keep today's page, do not rewrite an earlier one.\n";

  // The recent turns of the OTHER sessions (docs/memory-design.md R2).
  //
  // A person works in more than one conversation, and the next turn often
  // continues what another session was doing. The turns are quoted as they
  // were said: a summary would lose exactly the thing being continued (a
  // command that failed, a decision that was made). This conversation's own
  // words are not repeated - they are already in the context above.
  {
    const Settings& recent_settings = workspace.settings();
    RecentQuery recent_query;
    recent_query.exclude_session_id = session.info.id;
    // A subtask must not see the conversation it was split out of: its prompt
    // is closed, so it does not get the parent's turns quoted back at it.
    if (!session.info.subagent_parent.empty()) {
      recent_query.exclude_session_ids.push_back(session.info.subagent_parent);
    }
    recent_query.max_days = recent_settings.memory_recent_days;
    recent_query.max_turns = recent_settings.memory_recent_turns;
    recent_query.max_chars =
        static_cast<std::size_t>(recent_settings.memory_recent_chars > 0
                                     ? recent_settings.memory_recent_chars
                                     : 0);
    if (recent_query.max_turns > 0 && recent_query.max_chars > 0) {
      const RecentConversation recent = workspace.recent_conversation(recent_query);
      if (!recent.text.empty()) out << "\n" << recent.text;
    }
  }

  // The task list is last on purpose: it is the one block that changes during a
  // turn, and it is the block the model updates while it works.
  if (!session.todos.empty()) {
    int total = 0, done = 0;
    todo_counts(session.todos, &total, &done);
    out << "\nTask list (" << done << "/" << total
        << " done; maintained with toolkit_todo, shown to the user as live progress)";
    if (session.todo_resumed) {
      out << " - these steps were left open when the previous turn ended, so continue"
             " from where it stopped";
    }
    out << "\n";
    for (std::size_t i = 0; i < session.todos.size(); ++i) {
      const TodoItem& t = session.todos[i];
      out << "- [" << (t.status == "done" ? "x" : (t.status == "active" ? "~" : " "))
          << "] " << t.text;
      if (t.status == "active") out << "   <- in progress";
      out << "\n";
    }
    out << "Keep it current: mark a step active before starting it and done as soon as it is "
           "finished (exactly one active at a time). Do not restate the list in your answer - "
           "the user already sees it. A plan belongs to this turn: it is closed when the turn "
           "ends, so you never have to clear it yourself. If the work is not going to continue, "
           "clear the list before you finish the turn - otherwise the steps that are still open "
           "are handed to the next turn as a note, and the user is told they were left.";
  }

  // What the last turn left open, when this turn did not take it over (the
  // plan is only resumed at the start of a turn, so a session that is opened
  // but never continued still shows what was left).
  if (!session.todo_carry.empty()) {
    out << "\nThe previous turn ended before its plan was finished. These steps were left:\n";
    for (std::size_t i = 0; i < session.todo_carry.size(); ++i) {
      out << "- [" << (session.todo_carry[i].status == "active" ? "~" : " ") << "] "
          << session.todo_carry[i].text << "\n";
    }
    out << "If the work is still going, continue from there. If it is not needed any more, say so "
           "and carry on with what the user asked for now.\n";
  }

  // The agent's own nudge about a repetition. It goes last on purpose: it is
  // the freshest thing in the prompt, and the model has to act on it in the
  // next round. It lives here (not in the history) because it is about this
  // turn, not about what was said.
  if (!repeat_notice.empty()) {
    out << "\n" << repeat_notice << "\n";
  }

  return out.str();
}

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

  // The blocks that change while the conversation goes on (the experience
  // log, the memory notes, the catalog of the knowledge pages, the task
  // list) are **not** part of the system prompt. They go to the end of the
  // context as one message: a change to any of them then costs the tail of
  // the prompt cache instead of the whole conversation.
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

  // dsh compacts at a ratio of the window rather than at the hard boundary:
  // threshold 0.65 of the message budget, verbatim tail down to 0.16.
  // Compacting exactly "just enough" would re-trigger on the very next turn.
  // 4 core tool schemas (exec/file/memory/agent_doc); measured from the JSON that
  // /api/tools serves, ~4 bytes per token. Provider-scoped web tools add more,
  // which the callers cover by keeping this reserve on the generous side.
  const long long tool_schema_cost = 960;
  const long long fixed =
      estimate_tokens(system.content) + estimate_tokens(tail_block) + tool_schema_cost + 64;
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
  while (!tail.empty() && tail.front().role != "user") tail.erase(tail.begin());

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
    stats->budget = budget;
    stats->used = used;
    stats->live_used = live_cost;
    stats->trigger = static_cast<long long>(static_cast<double>(budget) * st.compaction_trigger_ratio);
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
    // The tail is the turn that is still running: keep it whole.
    while (keep_from > session.summary_upto && session.messages[keep_from].role != "user") {
      --keep_from;
    }
  }
  if (keep_from <= session.summary_upto) return 0;  // nothing to fold
  return keep_from;
}

bool Agent::compact_history(Workspace& workspace, Session* session, const std::string& provider,
                            const std::string& model, const ModelInfo* model_info,
                            std::atomic<bool>* cancel, long long retain_tokens) {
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
  long long summary_budget =
      st.compaction_summary_max_tokens > 0 ? st.compaction_summary_max_tokens : 4096;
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

  // Trigger on pressure, not on the hard boundary: compacting at 100% of the
  // budget means the next turn is immediately over it again.
  if (!force && stats.live_used < stats.trigger) return false;
  if (stats.trigger <= 0) return false;

  const long long retain =
      static_cast<long long>(static_cast<double>(stats.budget) * st.compaction_retain_ratio);
  // INFO, not DEBUG: "the context reached 87% and nothing was compacted" is
  // exactly the question an operator asks, and the answer is in this line.
  LOG_INFO("compaction: pressure live=", stats.live_used, " trigger=", stats.trigger,
           " budget=", stats.budget, " retain=", retain, " force=", force ? 1 : 0);

  // dsh retries once and reports a real failure if it still does not fit, rather
  // than pretending a partial compaction was enough.
  const int max_attempts = force ? 1 : (st.compaction_retries > 0 ? st.compaction_retries + 1 : 1);
  bool changed = false;
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    if (cancel && cancel->load()) break;
    if (!compact_history(workspace, session, provider, model, model_info, cancel, retain)) break;
    changed = true;
    probe.clear();
    build_context(workspace, *session, model_info, &probe, &stats, persona_override, task_context);
    if (stats.live_used < stats.trigger) break;
    if (attempt + 1 < max_attempts) {
      LOG_INFO("compaction: still above threshold (", stats.live_used, " >= ", stats.trigger,
               "); retrying");
    } else {
      LOG_WARN("compaction: still above threshold after ", attempt + 1,
               " attempt(s) (", stats.live_used, " >= ", stats.trigger,
               "); the retained tail alone may exceed it");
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
    event["trigger_tokens"] = static_cast<long long>(stats.trigger);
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

TurnResult Agent::run_turn(Workspace& workspace, Session* session, const std::string& user_text,
                           const std::vector<ImageAttachment>& images,
                           const TurnOptions& options, const EventEmitter& emit,
                           std::atomic<bool>* cancel) {
  TurnResult out;
  const int64_t started = now_ms();

  // The stage profile of this turn. It was resolved when the turn was
  // submitted and is frozen here: switching the role applies to the next turn,
  // so a turn never changes its own rules halfway through.
  const Role* role = options.role.get();

  // The file tools' boundary: the workspace root, plus whatever this turn was
  // granted. A Workspace is one turn's copy, so the grant does not outlive it.
  workspace.set_allowed_roots(options.allow_paths);

  const std::string provider =
      options.provider.empty() ? config_->active_provider : options.provider;
  std::string model = options.model.empty() ? config_->active_model : options.model;
  out.provider = provider;

  const ProviderInfo* provider_info = config_->provider(provider);
  if (!provider_info) {
    out.error = "provider not found: " + provider;
    return out;
  }
  const ModelInfo* model_info = provider_info->find_model(model);
  if (!model_info && !provider_info->models.empty()) {
    model = provider_info->primary_model();
    model_info = provider_info->find_model(model);
  }
  out.model = model;
  if (model_info && model_info->max_context_tokens > 0) {
    out.max_context_tokens = model_info->max_context_tokens;
  }

  if (!provider_info->has_key()) {
    out.error = "provider '" + provider + "' has no api_key configured";
    return out;
  }

  const Settings& st = workspace.settings();
  // The budget of this turn: the machine's ceilings, tightened by what the
  // caller asked for (the task queue sends its own limits per task). A request
  // may only *lower* a ceiling - the machine keeps the final word.
  TurnBudget machine_budget;
  machine_budget.max_iterations = st.max_iterations;
  machine_budget.max_wall_ms = st.max_wall_ms;
  machine_budget.max_tool_calls = st.max_tool_calls;
  machine_budget.max_total_tokens = st.max_total_tokens;
  const TurnBudget budget = machine_budget.tightened_by(options.budget);
  out.budget = budget;
  // The wall clock of the turn: the tools get the same deadline, so a long
  // command cannot keep a turn alive past the end of its budget.
  const long long budget_deadline_ms =
      budget.max_wall_ms > 0 ? started + budget.max_wall_ms : 0;
  bool echo_reasoning = resolve_reasoning_echo(*config_, *provider_info);
  LOG_DEBUG("agent: turn start provider=", provider, " model=", model,
            " reasoning_echo=", echo_reasoning ? 1 : 0, " history=", session->messages.size());

  // --- persist the user message -------------------------------------------
  Message user_message = Message::make("user", user_text);
  const bool is_vision_model = model_info && model_info->supports_vision;
  if (!images.empty()) {
    if (!is_vision_model) {
      LOG_WARN("agent: ", images.size(), " image(s) dropped: model ", provider, "/", model,
               " does not declare supports_vision");
    } else {
      user_message.images = images;
    }
  }
  session->messages.push_back(user_message);

  // The plan of the last turn was closed when that turn ended. If it had
  // steps that were still open, this turn takes them back as its plan: the
  // work continues where the last one stopped, and the model can keep marking
  // the steps off exactly as before.
  if (session->todos.empty() && !session->todo_carry.empty()) {
    session->todos = session->todo_carry;
    session->todo_carry.clear();
    session->todo_resumed = true;
    nlohmann::json resumed = nlohmann::json::object();
    resumed["type"] = "todo";
    nlohmann::json items = nlohmann::json::array();
    int total = 0, done = 0;
    for (std::size_t i = 0; i < session->todos.size(); ++i) {
      items.push_back(session->todos[i].to_json());
    }
    todo_counts(session->todos, &total, &done);
    resumed["items"] = items;
    resumed["total"] = total;
    resumed["done"] = done;
    resumed["resumed"] = true;
    emit(resumed);
    std::string todo_save_err;
    if (!workspace.save_todos(session->info.id, session->todos, &todo_save_err)) {
      LOG_WARN("todo: cannot take the plan of the last turn over: ", todo_save_err);
    }
    LOG_INFO("todo: the plan of the last turn is resumed with ", total, " step(s)");
  }

  // Which user turn this is (1-based): artifacts carry it, so the UI can show
  // "this turn's output" under the final answer instead of an ever-growing list.
  int turn_number = 0;
  for (std::size_t i = 0; i < session->messages.size(); ++i) {
    if (session->messages[i].role == "user") ++turn_number;
  }

  // Vision input is stored as file references and encoded to data: URLs once
  // per turn (every iteration re-sends the whole context; re-encoding a few
  // megabytes each time would be pure waste).
  //
  // Every image still in the context is encoded, not just this turn's: the
  // session keeps paths, so without this a picture from an earlier turn would
  // silently degrade to a text-only message and a follow-up question about it
  // ("what about the top-left corner?") would be answered blind. Images folded
  // away by compaction are skipped, and the total is capped so one very long
  // vision conversation cannot balloon each request.
  std::map<std::string, std::string> image_urls;
  if (is_vision_model) {
    std::size_t encoded_bytes = 0;
    bool over_budget = false;
    for (std::size_t m = session->summary_upto; m < session->messages.size(); ++m) {
      const std::vector<ImageAttachment>& atts = session->messages[m].images;
      for (std::size_t i = 0; i < atts.size(); ++i) {
        if (image_urls.find(atts[i].path) != image_urls.end()) continue;
        if (encoded_bytes >= kMaxEncodedImageBytesPerTurn) {
          over_budget = true;
          continue;
        }
        std::string bytes;
        const std::string absolute = workspace.resolve_path(atts[i].path, nullptr);
        if (absolute.empty() || !read_file_binary(absolute, &bytes)) {
          LOG_WARN("agent: cannot read image attachment ", atts[i].path, "; skipping");
          continue;
        }
        image_urls[atts[i].path] =
            "data:" + atts[i].mime + ";base64," + base64_encode(bytes);
        encoded_bytes += bytes.size();
      }
    }
    if (over_budget) {
      LOG_WARN("agent: more than ", kMaxEncodedImageBytesPerTurn,
               " bytes of images in this context; the oldest ones are sent as text only");
    }
  }
  if (session->info.id.empty()) session->info.id = make_id("s_");
  if (session->info.title.empty() || session->info.title == "新会话") {
    session->info.title = Workspace::derive_title(user_text);
    // An image-only message would otherwise leave every such session titled
    // "新会话".
    if (session->info.title == "新会话" && !user_message.images.empty()) {
      session->info.title = "图片";
    }
  }
  session->info.updated_at = now_iso8601();
  workspace.save_session(*session, nullptr);

  // --- trajectory ----------------------------------------------------------
  // One machine-readable record per turn, written under
  // <run_dir>/trajectories/<session_id>.jsonl. The header line lands on disk
  // before the first model request and is refreshed after every step, so a
  // killed process still leaves a usable partial trajectory.
  TrajectoryRecorder trajectory;
  trajectory.begin(workspace, session->info.id, workspace.id(), provider, model, options.turn_id);
  // The task this turn works on (the queue's task id) and the budget it ran
  // under: the audit trail says which job this was and what it was allowed to
  // spend.
  trajectory.set_task_id(options.task_id);
  trajectory.set_budget(budget);
  const EventEmitter emit_user = emit;
  // Compaction is the one step that does not pass through this function's own
  // bookkeeping (it runs inside maybe_compact, both before the loop and during
  // overflow recovery), so it is recorded where both paths meet: the event.
  EventEmitter emit_all = [&trajectory, emit_user](const nlohmann::json& event) {
    if (event.is_object() && event.value("type", std::string()) == "compaction") {
      trajectory.record_compaction(event.value("covered_messages", static_cast<long long>(0)),
                                   event.value("summary_bytes", static_cast<long long>(0)));
    }
    emit_user(event);
  };

  // Fold the oldest turns into a summary before the context overflows, so the
  // model keeps the thread of the conversation instead of silently losing it.
  // Runs before the start event so a compaction event lands first in the stream.
  if (st.enable_compaction) {
    maybe_compact(workspace, session, provider, model, model_info, cancel, emit_all, false,
                  options.system_prompt, options.task_context, role);
  }

  // --- announce the turn ---------------------------------------------------
  nlohmann::json start_event = nlohmann::json::object();
  start_event["type"] = "start";
  start_event["session_id"] = session->info.id;
  start_event["workspace_id"] = workspace.id();
  start_event["provider"] = provider;
  start_event["model"] = model;
  // Where the persisted history ends and this turn begins. A client that
  // re-attaches mid-turn has already fetched the messages this turn saved after
  // its earlier iterations; the replay rebuilds them in the live bubble, so it
  // drops everything past this index first instead of showing them twice.
  start_event["messages_before"] = static_cast<long long>(session->messages.size());
  // Which stage the turn runs under: the UI shows it, and the trajectory
  // keeps it, so a week later one can tell what the rules were back then.
  start_event["role"] = role ? role->id : std::string();
  // The queued message this turn was started for (empty => the user sent it
  // directly). The UI takes that message off its queue strip.
  if (!options.queue_id.empty()) start_event["queue_id"] = options.queue_id;
  emit(start_event);

  // --- build the tool schema ----------------------------------------------
  // Billed web-tool calls are counted per turn, not per iteration: a model that
  // keeps retrying a failing search would otherwise keep the turn going.
  int web_tool_calls = 0;
  // toolkit_search/toolkit_fetch only appear when this turn's provider
  // declares them, or when the independent search provider (the `search:`
  // section of provider.yaml) can serve them; the underlying protocol is
  // provider-specific.
  nlohmann::json tools_json;
  nlohmann::json tools_json_no_web;
  // The tool list is built by this lambda, and it is **rebuilt every
  // iteration**: a server that grew a tool while this turn was running (the
  // extension layer does exactly that) must be visible in the next round.
  // The model asked for a tool, the tool is there.
  auto build_tools = [&]() {
  tools_json = tools_->openai_tools(provider_info, &config_->settings, config_);
  // A caller that drives its own policy can hand the agent exactly the tools it
  // wants - or none at all (an empty list turns the turn into a plain
  // conversation with the model).
  if (options.tools_given) {
    nlohmann::json kept = nlohmann::json::array();
    for (std::size_t i = 0; i < tools_json.size(); ++i) {
      const std::string name = tools_json[i]["function"]["name"].get<std::string>();
      if (tool_allowed_by(options.tools, name)) kept.push_back(tools_json[i]);
    }
    tools_json = kept;
  }
  if (model_info && !model_info->supports_tools) tools_json = nlohmann::json::array();
  // The subagent pool is a setting, not a fact: with the pool off the tool is
  // not offered at all. A subtask never sees it either - a task that
  // multiplies itself into a dozen model calls is not what the caller asked
  // for (the tool refuses such a call as well).
  if (st.subagent_pool_size <= 0 || options.subagent_depth > 0) {
    nlohmann::json kept = nlohmann::json::array();
    for (std::size_t i = 0; i < tools_json.size(); ++i) {
      const std::string name = tools_json[i]["function"]["name"].get<std::string>();
      if (name == "toolkit_subagent") continue;
      kept.push_back(tools_json[i]);
    }
    tools_json = kept;
  }
  // The picture tools are only meaningful for a model that can see:
  // advertising them to a text-only model would buy a tool call that can only
  // fail.
  if (model_info && !model_info->supports_vision) {
    nlohmann::json kept = nlohmann::json::array();
    for (std::size_t i = 0; i < tools_json.size(); ++i) {
      const std::string name = tools_json[i]["function"]["name"].get<std::string>();
      if (name == "toolkit_load_image" || name == "toolkit_memory_image") continue;
      kept.push_back(tools_json[i]);
    }
    tools_json = kept;
  }
  // The copy without the web tools belongs to this list: it is built again
  // when the list changes.
  tools_json_no_web = nlohmann::json();
  };
  build_tools();

  // Once the billed web-tool budget for this turn is spent, stop advertising
  // them: an error result alone invites the model to retry, which is slow and
  // (per call billing) expensive.
  auto tools_for_request = [&]() -> const nlohmann::json& {
    const int budget = st.web_tool_max_calls_per_turn;
    if (budget <= 0 || web_tool_calls < budget) return tools_json;
    if (tools_json_no_web.is_null()) {
      tools_json_no_web = nlohmann::json::array();
      for (std::size_t i = 0; i < tools_json.size(); ++i) {
        const nlohmann::json& t = tools_json[i];
        const std::string name = t["function"]["name"].get<std::string>();
        if (name == "toolkit_search" || name == "toolkit_fetch") continue;
        tools_json_no_web.push_back(t);
      }
    }
    return tools_json_no_web;
  };

  // 一轮跑到模型自己收尾为止，或者跑到预算用完为止。预算在下面三处生效：
  // 迭代次数、工具调用次数、墙钟（和 token 上限）。到点是**正常结束**，
  // 不是失败：调用方要能分清「活干完了」和「没地方了」。
  bool finished = false;
  // What the turn used of its budget.
  int budget_tool_calls = 0;
  bool budget_stopped = false;
  // The tokens a subagent pool spent on this turn's behalf. They are this
  // turn's spend: the ceiling has to see them, or a turn could buy itself a
  // hundred model calls through the pool and still look cheap.
  long long subagent_tokens = 0;
  // The tokens this turn spent: the provider's own numbers when it reports
  // them, the local estimate otherwise (the estimate counts the prompt of the
  // largest request plus the generated text).
  auto tokens_used = [&]() -> long long {
    const long long own = out.usage.present ? out.usage.total_tokens
                                             : (out.context_tokens + out.output_tokens);
    return own + subagent_tokens;
  };
  // 同样的结果连着来：模型在原地打转。判据要**调用和结果都一样**才成立——
  // 同一个命令每次都回来新东西（等构建、等服务起来）是在轮询，不是打转。
  // 阈值是设置（settings.max_identical_outputs，默认 3；0 = 关掉这道闸）；
  // 预算是硬天花板，这道闸是提前止损。
  const int max_identical_outputs = st.max_identical_outputs;
  std::string last_signature;
  std::string last_results;
  int identical_run = 0;
  // 打转闸是**两段式**的，但**停在哪一轮不变**：同名同参同结果连着来
  // max_identical_outputs 次，这一轮照旧到此为止。新增的是「停之前先提醒
  // 一轮」——内核分不出「在等一个还没变的东西」和「在原地打转」（在它眼里
  // 两者都是同一个调用、同一个结果），只有模型自己分得出，所以先把这个
  // 事实告诉它，让它有机会改做法：等东西就把等待变成看得见的差异（命令里
  // 带上时间/计数），转圈就换个动作。它若照原样再来一次，才算打转。
  //
  // 提醒的那一轮不白跑：模型改做法 ⇒ 这一轮继续；不改 ⇒ 与从前一样停。
  bool streak_warned = false;   // 这一串重复已经提醒过了
  bool notice_delivered = false;// 提醒真的进了模型的请求（否则别说「提醒过它」）
  std::string repeat_notice;    // 提醒的内容（进尾块，模型下一轮看得见）
  // Per-turn bookkeeping for the tools that hand out pictures
  // (toolkit_load_image, toolkit_memory_image): the collected attachments, the
  // tool each came from, and the budget that keeps one turn from filling the
  // context with pictures.
  std::vector<ImageAttachment> tool_images;
  std::vector<std::string> tool_image_tools;
  std::size_t tool_images_attached = 0;

  // Take the message the user asked to insert **now** and append it as a
  // normal user message. Doing it here (rather than in the HTTP layer) means
  // the adopted message lands in the same context/session/trajectory as
  // everything else, and the model sees it together with all the tool output
  // that happened since the previous round - so the tool calls it decides next
  // already know about it.
  //
  // The messages that wait for this turn to end are NOT taken here: they start
  // a turn of their own once this one is over (the HTTP layer hands them over).
  auto adopt_queued = [&](int iteration) -> bool {
    if (!options.queue) return false;
    for (;;) {
      QueuedPrompt queued;
      if (!options.queue->pop_now(&queued)) return false;
      const std::string text = trim(queued.text);
      if (text.empty()) continue;  // junk cannot happen via the API, but stay safe
      Message message = Message::make("user", text);
      message.created_at = queued.created_at.empty() ? now_iso8601() : queued.created_at;
      session->messages.push_back(message);
      session->info.updated_at = now_iso8601();
      workspace.save_session(*session, nullptr);

      nlohmann::json event = nlohmann::json::object();
      event["type"] = "queue_adopted";
      event["id"] = queued.id;
      event["content"] = text;
      event["iteration"] = iteration;
      event["pending"] = static_cast<int>(options.queue->size());
      event["insert"] = insert_mode_name(queued.mode);
      event["created_at"] = message.created_at;
      emit(event);
      LOG_INFO("queue: adopted prompt ", queued.id, " at iteration ", iteration,
               " (", options.queue->size(), " still queued)");
      workspace.log("info", "queue: adopted a queued prompt at iteration " +
                                std::to_string(iteration));
      return true;
    }
  };

  for (int iteration = 0; ; ++iteration) {
    // The budget of the turn. Running out of room ends the turn **normally**:
    // the caller has to be able to tell "the work is done" from "we have no
    // room left", so this is a stop_reason and not an error.
    if (budget.max_iterations > 0 && iteration >= budget.max_iterations) {
      out.stop_reason = "budget";
      out.budget_used.limit = "iterations";
      LOG_WARN("agent: the turn reached its iteration budget (", budget.max_iterations,
               ") - it stops here");
      break;
    }
    if (budget.max_wall_ms > 0 && (now_ms() - started) > budget.max_wall_ms) {
      out.stop_reason = "budget";
      out.budget_used.limit = "wall_ms";
      LOG_WARN("agent: the turn reached its wall-clock budget (", budget.max_wall_ms,
               " ms) - it stops here");
      break;
    }
    if (budget.max_total_tokens > 0 && tokens_used() > budget.max_total_tokens) {
      out.stop_reason = "budget";
      out.budget_used.limit = "total_tokens";
      LOG_WARN("agent: the turn reached its token budget (", budget.max_total_tokens,
               ") - it stops here");
      break;
    }
    // The tool list is refreshed every iteration: a server that grew a tool
    // while this turn was running (the extension layer) must be visible in
    // the next round. The servers are asked what they can do again - they are
    // not restarted, so a server that keeps state keeps it.
    if (iteration > 0) {
      McpRegistry* registry = tools_->mcp();
      if (registry && registry->server_count() > 0) {
        registry->refresh_tools();
        build_tools();
      }
    }
    if (cancel && cancel->load()) {
      out.cancelled = true;
      break;
    }
    // Iteration 0 is the request the caller just started; a prompt queued in the
    // tiny window before the worker picked it up belongs to the *next* round, so
    // we only adopt from iteration 1 onwards.
    if (iteration > 0) adopt_queued(iteration);
    out.iterations = iteration + 1;
    // Wall-clock start of this iteration; the trajectory reports the whole
    // iteration (including a retry after a provider disagreement) rather than
    // just the last HTTP round trip.
    const int64_t iteration_started = now_ms();

    std::vector<Message> context;
    ContextStats ctx_stats;
    std::string tail_content;
    build_context(workspace, *session, model_info, &context, &ctx_stats, options.system_prompt,
                  options.task_context, role, &tail_content, repeat_notice);
    // The notice rides in the trailing block of this very request: from here on
    // the model has been told.
    if (!repeat_notice.empty()) notice_delivered = true;

    // The pressure check has to happen *inside* the turn. A long turn grows
    // the context with every tool result, and a check that only runs before
    // the turn starts is too late: the provider rejects the request and the
    // turn dies with "context window exceeds limit" (verified 2026-10-26: a
    // 23-iteration turn reached 918k of a 1M window and was killed by a 400).
    if (st.enable_compaction && ctx_stats.trigger > 0 && ctx_stats.live_used >= ctx_stats.trigger) {
      if (maybe_compact(workspace, session, provider, model, model_info, cancel, emit_all, false,
                        options.system_prompt, options.task_context, role)) {
        // The history was folded: the request has to be built again.
        build_context(workspace, *session, model_info, &context, &ctx_stats, options.system_prompt,
                      options.task_context, role, nullptr, repeat_notice);
      }
    }

    ChatRequest request;
    request.provider = provider;
    request.model = model;
    request.api_url = provider_info->api_url;
    request.api_key = provider_info->api_key;
    // The provider's own request fields (MiniMax's `thinking`,
    // `reasoning_split`, ...), merged with the model's.
    request.extra_body = merged_extra_body(*provider_info, model_info);
    request.tools = tools_for_request();
    request.stream = options.stream;
    // What the request looked like, for the log line a failed call leaves
    // behind: a provider that answers 400 usually says what it disliked, but
    // not always - the size of the request then is the only clue.
    RequestStats request_stats;

    // Per-provider headers, with ${session_id} substituted.
    request.headers = provider_info->headers;
    for (std::size_t i = 0; i < request.headers.size(); ++i) {
      request.headers[i].second =
          replace_all(request.headers[i].second, "${session_id}", session->info.id);
    }
    // opencode.ai gateways need a routing session id. Supply one automatically
    // so an unmodified shared provider.yaml works as-is.
    {
      bool has_opencode_session = false;
      for (std::size_t i = 0; i < request.headers.size(); ++i) {
        if (to_lower(request.headers[i].first) == "x-opencode-session") {
          has_opencode_session = true;
        }
      }
      const ParsedUrl parsed = parse_url(provider_info->api_url);
      if (!has_opencode_session && parsed.valid &&
          ends_with(to_lower(parsed.host), "opencode.ai")) {
        request.headers.push_back(
            std::make_pair(std::string("x-opencode-session"), session->info.id));
      }
    }
    // Token usage in a streaming response is opt-in per gateway
    // (`stream_options.include_usage`). The provider block may override the
    // global setting, and a gateway that answered 400 to the field is
    // remembered so we stop sending it.
    request.include_usage = st.stream_include_usage;
    if (provider_info->stream_include_usage >= 0) {
      request.include_usage = provider_info->stream_include_usage != 0;
    }
    bool usage_flag_supported = true;
    if (config_->lookup_usage_flag_supported(provider, &usage_flag_supported) &&
        !usage_flag_supported) {
      request.include_usage = false;
    }
    request.connect_timeout_ms = st.http_connect_timeout_ms;
    request.read_timeout_ms = st.http_read_timeout_ms;

    // A busy provider (HTTP 529) is waited out in minutes, not in
    // milliseconds: it says itself that it recovers in 1-5 minutes, and a
    // request that comes back after 400 ms hits the same wall.
    request.overload_retries = st.overload_retries;
    request.overload_backoff_ms = st.overload_backoff_ms;
    request.overload_max_backoff_ms = st.overload_max_backoff_ms;
    request.overload_max_total_ms = st.overload_max_total_ms;
    // The turn's wall clock is this request's deadline too. The budget is
    // checked between iterations, so without this clamp one slow model call
    // (or the waits for a busy provider) could overshoot the budget by the
    // whole read timeout - ten minutes by default. A turn that is already out
    // of time does not start another request at all.
    if (budget.max_wall_ms > 0) {
      const long long left_ms =
          static_cast<long long>(budget.max_wall_ms) - (now_ms() - started);
      if (left_ms <= 0) {
        out.stop_reason = "budget";
        out.budget_used.limit = "wall_ms";
        LOG_WARN("agent: the turn is out of wall-clock budget before iteration ",
                 iteration + 1, " - it stops here");
        break;
      }
      const int left = left_ms > 2147483647LL ? 2147483647 : static_cast<int>(left_ms);
      if (request.connect_timeout_ms <= 0 || request.connect_timeout_ms > left) {
        request.connect_timeout_ms = left;
      }
      if (request.read_timeout_ms <= 0 || request.read_timeout_ms > left) {
        request.read_timeout_ms = left;
      }
      if (request.overload_max_total_ms <= 0 ||
          request.overload_max_total_ms > static_cast<long long>(left)) {
        request.overload_max_total_ms = left;
      }
    }
    // The user has to see that the turn is waiting, not frozen: the wait is
    // announced before it starts, with the time it will take.
    request.on_retry = [&emit](const RetryNotice& notice) {
      nlohmann::json event = nlohmann::json::object();
      event["type"] = "retry";
      event["kind"] = notice.kind;
      event["http_status"] = notice.http_status;
      event["delay_ms"] = notice.delay_ms;
      event["attempt"] = notice.attempt;
      event["max_attempts"] = notice.max_attempts;
      event["error"] = notice.error;
      emit(event);
    };

    // The knobs of this call: the machine settings, then the model's own
    // configuration, then whatever the caller asked for this turn (which wins).
    // Shared with /api/llm/chat, so both routes make the same decision about
    // what goes on the wire.
    apply_default_knobs(&request, st, model_info);
    // The role's own thinking level. It beats the model and the machine
    // setting (the stage is the more specific choice) but not a knob the
    // caller sent for this turn (applied below). The same gate as the
    // model-level value: a model that does not declare reasoning support is
    // not asked to think - the field would be rejected by the gateway.
    if (role && !role->reasoning_effort.empty() && role->reasoning_effort != "auto") {
      request.reasoning_effort = role->reasoning_effort;
      request.send_reasoning_effort = !model_info || model_info->supports_reasoning;
    }
    if (!options.knob_overrides.is_null()) {
      std::string knob_err;
      if (!apply_knob_overrides(&request, options.knob_overrides, &knob_err)) {
        LOG_WARN("agent: ignoring a malformed knob override (", knob_err, ")");
      }
    }

    DeltaCallback on_delta = [&emit](DeltaKind kind, const std::string& text) {
      nlohmann::json event = nlohmann::json::object();
      event["type"] = (kind == DeltaKind::Reasoning)
                          ? "reasoning_delta"
                          : (kind == DeltaKind::ToolArgs ? "tool_args_delta" : "content_delta");
      event["text"] = text;
      emit(event);
    };

    // Thinking-mode gateways require the previous assistant reasoning_content on
    // the follow-up request; api.deepseek.com rejects it. The provider config
    // sets the initial policy, and if the provider disagrees we flip once,
    // remember the answer for the rest of the process, and retry.
    ChatResult chat;
    bool overflow_recovered = false;
    // Set when a provider refused the trailing context block: from then on
    // the block travels inside the system prompt at the head.
    bool fold_tail = false;
    // A picture the provider refuses would kill every later request on this
    // session (it stays in the history), so the pictures are dropped from the
    // request and the turn goes on without them.
    bool images_dropped = false;
    for (int attempt = 0;; ++attempt) {
      nlohmann::json wire_messages = nlohmann::json::array();
      const bool has_tail = !tail_content.empty() && !context.empty() &&
                            context.back().content == tail_content;
      for (std::size_t i = 0; i < context.size(); ++i) {
        // The folded variant puts the trailing block back into the head.
        if (fold_tail && has_tail && i + 1 == context.size()) break;
        wire_messages.push_back(context[i].to_wire(echo_reasoning, &image_urls));
      }
      if (fold_tail && has_tail && !wire_messages.empty()) {
        nlohmann::json head = wire_messages[0];
        auto content = head.find("content");
        if (content != head.end() && content->is_string()) {
          head["content"] = content->get<std::string>() + "\n\n" + tail_content;
          wire_messages[0] = head;
        }
      }
      if (images_dropped) strip_image_parts(&wire_messages);
      // A provider maps every tool result back to the call it answers, and the
      // mapping has to be one-to-one. MiniMax rejects the whole request when
      // it is not - "invalid params, 400 (2013)", an error that says nothing
      // about the cause (verified 2026-10-23). The repair drops what no
      // provider accepts, so a history that got broken somewhere (an
      // interrupted turn, a provider that reused an id) does not kill the turn.
      const ToolCallRepair repair = repair_tool_calls(&wire_messages);
      if (repair.changed()) {
        LOG_WARN("llm: repaired the tool-call structure of the request (", repair.summary(), ")");
        request_stats.repairs += 1;
      }
      request_stats.messages = wire_messages.size();
      request_stats.tool_calls = 0;
      request_stats.bytes = 0;
      for (std::size_t i = 0; i < wire_messages.size(); ++i) {
        const nlohmann::json& m = wire_messages[i];
        auto calls = m.find("tool_calls");
        if (calls != m.end() && calls->is_array()) {
          request_stats.tool_calls += calls->size();
        }
        auto content = m.find("content");
        if (content != m.end() && content->is_string()) {
          request_stats.bytes += content->get<std::string>().size();
        }
      }
      request.messages = wire_messages;

      chat = llm_chat(request, options.stream ? on_delta : DeltaCallback(), cancel);
      LOG_DEBUG("agent: iteration ", iteration + 1, " chat done ok=", chat.ok ? 1 : 0,
                " status=", chat.http_status);

      const bool produced_output =
          !chat.content.empty() || !chat.reasoning.empty() || !chat.tool_calls.empty();
      if (chat.ok || chat.cancelled) break;

      const std::string failure = to_lower(chat.error + " " + chat.detail);

      // The order of the repairs below is the order of how sure we are about
      // the cause: the ones that name the cause in the gateway's own words
      // come first, and the one that is merely "the provider said 400" comes
      // last. Folding the trailing block is the fallback, not the first guess:
      // a request that carries a picture the provider refuses is rejected
      // with the same bare 400, and folding the block would waste a round
      // trip and lose the cache for a cause it does not fix.

      // A gateway that does not know `stream_options` answers 400 and says so.
      // Drop the field, remember that for this provider, and try again - one
      // wasted round trip beats failing every turn.
      if (chat.http_status == 400 && request.include_usage &&
          rejects_stream_options(chat.error + " " + chat.detail)) {
        request.include_usage = false;
        config_->remember_usage_flag_supported(provider, false);
        LOG_WARN("llm: provider '", provider,
                 "' rejected stream_options.include_usage; not sending it again (no "
                 "provider token usage, the metrics fall back to local estimates)");
        continue;
      }

      // dsh's overflow trigger: when the provider says the request itself is too
      // long, the pressure threshold was wrong (bad estimate, huge tool output or
      // a concurrent growth), so compact below it and retry once.
      if (!overflow_recovered && !produced_output &&
          (chat.http_status == 400 || chat.http_status == 413) &&
          looks_like_context_overflow(failure)) {
        overflow_recovered = true;
        LOG_WARN("llm: provider reported a context overflow; compacting and retrying");
        if (maybe_compact(workspace, session, provider, model, model_info, cancel, emit_all, true,
                          options.system_prompt, options.task_context, role)) {
          build_context(workspace, *session, model_info, &context, &ctx_stats,
                      options.system_prompt, options.task_context, role, nullptr, repeat_notice);
          continue;
        }
        break;
      }

      // A request that carries a picture the provider refuses (a truncated
      // JPEG, a format it does not know) is rejected as a whole - and the
      // picture stays in the session history, so every later request on this
      // session is rejected the same way and the session is locked for good
      // ("invalid params, 400 (2013)", verified 2026-10-30 against
      // api.minimax.cn). Drop the pictures and try again: the turn continues
      // without them instead of dying.
      //
      // This check comes BEFORE the fold of the trailing block: the picture is
      // the thing the provider refused, and folding the block would not fix
      // it - it would only spend another round trip (and the cache) on the way
      // to the same answer.
      if (!images_dropped && !produced_output && chat.http_status == 400 &&
          count_image_parts(wire_messages) > 0) {
        images_dropped = true;
        request_stats.images_dropped += count_image_parts(wire_messages);
        LOG_WARN("llm: the provider refused the request that carried ",
                 request_stats.images_dropped,
                 " image(s); the picture(s) are dropped and the request is retried without "
                 "them - the turn goes on, but the model cannot see them this time");
        continue;
      }

      // A gateway that refuses a system message after the history (some of
      // them want the system message first and only first): fold the trailing
      // block back into the head and try once more. The cache costs the whole
      // conversation then, but the turn survives.
      if (chat.http_status == 400 && !fold_tail && !tail_content.empty()) {
        fold_tail = true;
        LOG_WARN("llm: the provider refused the trailing context block; folding it into "
                 "the system prompt");
        continue;
      }

      if (attempt >= 1 || produced_output) break;
      if (chat.http_status != 400 || !contains(failure, "reasoning_content")) break;

      echo_reasoning = !echo_reasoning;
      config_->remember_reasoning_echo(provider_info->name, echo_reasoning);
      LOG_WARN("llm: provider disagreed about reasoning_content; retrying with echo=",
               echo_reasoning ? "on" : "off");
    }

    if (chat.cancelled) {
      out.cancelled = true;
      break;
    }
    if (!chat.ok) {
      out.error = chat.error.empty() ? "the model request failed" : chat.error;
      out.detail = chat.detail;
      // A bare "HTTP 400: invalid params, 400 (2013)" leaves the operator
      // guessing, so the request that was rejected is described too.
      LOG_WARN("llm: the request was rejected - ", request_stats.messages, " messages, ",
               request_stats.tool_calls, " tool calls, ~", request_stats.bytes, " bytes",
               request_stats.repairs ? " (the tool-call structure was repaired first)" : "",
               request_stats.images_dropped ? " (the images were dropped first)" : "",
               "; the provider said: ", chat.detail.empty() ? chat.error : chat.detail);
      nlohmann::json event = nlohmann::json::object();
      event["type"] = "error";
      event["message"] = out.error;
      if (!out.detail.empty()) event["detail"] = out.detail;
      nlohmann::json stats = nlohmann::json::object();
      stats["messages"] = request_stats.messages;
      stats["tool_calls"] = request_stats.tool_calls;
      stats["bytes"] = request_stats.bytes;
      if (request_stats.repairs) stats["repaired"] = request_stats.repairs;
      if (request_stats.images_dropped) stats["images_dropped"] = request_stats.images_dropped;
      event["request"] = stats;
      emit(event);
      break;
    }

    accumulate_usage(&out.usage, chat.usage);
    if (!chat.content.empty()) out.content = chat.content;

    // --- metrics for the UI --------------------------------------------------
    // Provider-reported usage wins. Most gateways only report usage when
    // stream_options.include_usage is on, so without it we fall back to the local
    // estimator and flag the numbers as estimates rather than showing nothing.
    const bool has_usage = chat.usage.present && chat.usage.prompt_tokens > 0;
    const long long iter_gen_ms = effective_generation_ms(chat);
    const long long iter_output =
        has_usage ? chat.usage.completion_tokens
                  : Agent::estimate_tokens(chat.content) + Agent::estimate_tokens(chat.reasoning) +
                        estimate_tool_call_tokens(chat.tool_calls);
    const long long iter_context = has_usage ? chat.usage.prompt_tokens : ctx_stats.used;
    if (!has_usage) out.usage_estimated = true;
    if (iter_context > out.context_tokens) out.context_tokens = iter_context;
    out.output_tokens += iter_output;
    out.generation_ms += iter_gen_ms;
    if (out.ttft_ms == 0) out.ttft_ms = chat.ttft_ms;

    // The ids go into the session, so they have to be unique in it (see
    // make_tool_call_ids_unique). The tool answers below use the same ids, and
    // the trajectory records them too - so rename first, record after.
    make_tool_call_ids_unique(session, &chat.tool_calls);

    // Trajectory: what this iteration produced and what it cost. `has_usage`
    // decides whether the token counts are provider facts or local estimates.
    trajectory.record_model(iteration_started, chat.reasoning, chat.content, chat.tool_calls,
                            chat.usage, !has_usage, chat.ttft_ms);

    Message assistant;
    assistant.role = "assistant";
    assistant.content = chat.content;
    assistant.reasoning = chat.reasoning;
    assistant.tool_calls = chat.tool_calls;
    assistant.created_at = now_iso8601();
    session->messages.push_back(assistant);
    session->info.updated_at = assistant.created_at;

    nlohmann::json iteration_event = nlohmann::json::object();
    iteration_event["type"] = "iteration_end";
    iteration_event["iteration"] = iteration;
    iteration_event["has_tool_calls"] = !chat.tool_calls.empty();
    iteration_event["usage"] = usage_json(chat.usage);
    iteration_event["metrics"] =
        metrics_json(out.max_context_tokens, iter_context, iter_output, chat.ttft_ms, iter_gen_ms,
                     !has_usage, chat.elapsed_ms);
    emit(iteration_event);

    if (chat.tool_calls.empty()) {
      // The model is done, but a message that asked to be inserted *now* must
      // not wait for a whole new HTTP turn: continue the loop and adopt it at
      // the top of the next iteration. The messages that wait for this turn to
      // end are not adopted here - they start their own turn afterwards.
      if (options.queue && options.queue->has_now()) {
        LOG_DEBUG("queue: model finished but a message wants to be inserted now; continuing");
        continue;
      }
      finished = true;
      break;
    }

    // 这一轮工具给出的东西：加入打转判据（见下面「同样的结果」）。声明在这里，
    // 本轮每个工具的结果都落进同一个签名。
    std::string iteration_results;

    // Announce every tool call before running any of them.
    for (std::size_t i = 0; i < chat.tool_calls.size(); ++i) {
      nlohmann::json event = nlohmann::json::object();
      event["type"] = "tool_call";
      event["id"] = chat.tool_calls[i].id;
      event["name"] = chat.tool_calls[i].name;
      event["arguments"] = chat.tool_calls[i].arguments;
      event["index"] = static_cast<int>(i);
      emit(event);
    }

    for (std::size_t i = 0; i < chat.tool_calls.size(); ++i) {
      const ToolCall& call = chat.tool_calls[i];

      // The budget of this call, computed before it runs: the UI shows it
      // next to the running tool, so "it has been running for 40 s, and the
      // deadline is 180 s" is answerable while it is still running.
      ToolContext tool_ctx;
      tool_ctx.config = config_;
      tool_ctx.provider = provider_info;
      tool_ctx.model = model_info;
      tool_ctx.workspace = &workspace;
      tool_ctx.session = session;
      tool_ctx.cancel = cancel;
      tool_ctx.web_tool_calls = &web_tool_calls;
      tool_ctx.mcp = tools_->mcp();
      if (!options.task_id.empty()) tool_ctx.task_id = &options.task_id;
      // The exec fence of this turn (empty => nothing is fenced).
      if (!options.exec_policy.empty()) tool_ctx.exec_policy = &options.exec_policy;
      // The stage's fence applies on top of the turn's: a command has to pass
      // both. The role may only tighten what the turn may do.
      if (role && !role->exec.empty()) tool_ctx.exec_policy_role = &role->exec;
      // A read-only stage may not modify anything: the file tools refuse to
      // write, delete or move.
      if (role && role->read_only) tool_ctx.read_only = true;
      // The turn's wall clock is the tool's deadline too: a build that runs
      // past the end of the budget must not keep the turn alive.
      tool_ctx.deadline_ms = budget_deadline_ms;
      tool_ctx.a2_chain = options.a2_chain;
      // What a tool needs to start turns of its own: the turn's own options
      // (persona, tool allowlist, grants), where this turn's events go, and
      // the agent that runs the turns (toolkit_subagent).
      tool_ctx.turn_options = &options;
      tool_ctx.emit = &emit_user;
      tool_ctx.agent = this;
      const int timeout_ms = tools_->timeout_ms(call.name, call.arguments, tool_ctx);

      const int64_t tool_started = now_ms();
      const std::string tool_started_at = now_iso8601_ms();

      nlohmann::json start_ev = nlohmann::json::object();
      start_ev["type"] = "tool_start";
      start_ev["id"] = call.id;
      start_ev["name"] = call.name;
      start_ev["arguments"] = call.arguments;
      start_ev["started_at"] = tool_started_at;
      start_ev["timeout_ms"] = timeout_ms;
      emit(start_ev);

      Message tool_message;
      tool_message.role = "tool";
      tool_message.tool_call_id = call.id;
      tool_message.name = call.name;
      tool_message.created_at = now_iso8601();
      tool_message.started_at = tool_started_at;
      tool_message.timeout_ms = timeout_ms;

      ToolResult tool_result;

      // Re-parse the raw arguments so a malformed payload is reported back to
      // the model instead of silently becoming an empty argument object.
      bool arguments_valid = true;
      nlohmann::json parsed_arguments = call.arguments;
      if (!call.raw_arguments.empty()) {
        try {
          parsed_arguments = nlohmann::json::parse(call.raw_arguments);
        } catch (const std::exception& e) {
          arguments_valid = false;
          tool_result.ok = false;
          tool_result.output = std::string("error: arguments are not valid JSON (") + e.what() +
                               "). Raw arguments:\n" + truncate_utf8(call.raw_arguments, 2000);
        }
      }

      // The permissions of this turn: a tool the caller did not allow is
      // refused **even when the model asks for it**. The allowlist is not only
      // about what the model is shown (see the tool schema above) - it is the
      // caller's decision, and the agent enforces it.
      bool tool_allowed = true;
      if (options.tools_given) {
        tool_allowed = tool_allowed_by(options.tools, call.name);
      }
      const bool tool_not_allowed = arguments_valid && !tool_allowed;
      // The budget of the turn: a tool call that would cross the ceiling does
      // not run. The call still gets an answer (a provider rejects a tool call
      // without a result), and the turn ends right after - with the reason
      // why, so the caller knows it was the budget and not a failure.
      const bool tool_budget_exhausted = arguments_valid && budget.max_tool_calls > 0 &&
                                         budget_tool_calls >= budget.max_tool_calls;
      if (tool_budget_exhausted) {
        tool_result.ok = false;
        tool_result.output =
            "budget: this turn has used up its tool-call budget (" +
            std::to_string(budget.max_tool_calls) + " calls); the turn stops here.";
        out.stop_reason = "budget";
        out.budget_used.limit = "tool_calls";
        budget_stopped = true;
        LOG_WARN("agent: the turn reached its tool-call budget (", budget.max_tool_calls,
                 ") - the call ", call.name, " does not run");
      } else if (tool_not_allowed) {
        // The caller did not allow this tool. The model is told so (it may
        // pick another one); the tool does not run.
        tool_result.ok = false;
        tool_result.output = "this turn may not use the tool '" + call.name +
                             "' (the caller of this turn allowed a different set of tools)";
        LOG_WARN("agent: the turn asked for the tool ", call.name,
                 ", which this turn is not allowed to use - it does not run");
      } else if (arguments_valid && cancel && cancel->load()) {
        // The turn was stopped before this tool ran. The call still needs an
        // answer: a tool call without a result is a request no provider
        // accepts ("invalid params, 400 (2013)" on MiniMax), so an interrupt
        // that skipped the answer would break the session for the next turn.
        out.cancelled = true;
        tool_result.ok = false;
        tool_result.cancelled = true;
        tool_result.output =
            "cancelled by user: the turn was interrupted before this tool ran";
      } else if (arguments_valid) {
        tool_result = tools_->execute(call.name, parsed_arguments, tool_ctx);
        ++budget_tool_calls;
      }

      // What the tool spent on model calls of its own (a subagent pool runs
      // turns of its own): it belongs to this turn's budget.
      if (tool_result.meta.is_object() && tool_result.meta.contains("usage") &&
          tool_result.meta["usage"].is_object()) {
        const nlohmann::json& spent = tool_result.meta["usage"];
        subagent_tokens += spent.value("total_tokens", static_cast<long long>(0));
      }

      // Images the tool produced: encode once, then hand them to the follow-up
      // user message below. A model without vision keeps the text result but
      // never gets an image it cannot read.
      for (std::size_t k = 0; k < tool_result.images.size(); ++k) {
        const ImageAttachment& att = tool_result.images[k];
        if (tool_images_attached >= kMaxToolImagesPerTurn) {
          tool_result.output +=
              "\n(per-turn image limit reached; this image was not attached. "
              "Look at it in a later turn or downscale/combine the images.)";
          LOG_WARN("agent: per-turn image limit reached (", call.name, ")");
          continue;
        }
        if (!model_info || !model_info->supports_vision) {
          tool_result.output +=
              "\n(the active model does not declare vision support, so the image was not "
              "attached)";
          continue;
        }
        std::string bytes;
        const std::string absolute = workspace.resolve_path(att.path, nullptr);
        if (absolute.empty() || !read_file_binary(absolute, &bytes)) {
          tool_result.output += "\n(cannot read the stored image back; not attached)";
          LOG_WARN("agent: cannot read stored tool image ", att.path);
          continue;
        }
        image_urls[att.path] = "data:" + att.mime + ";base64," + base64_encode(bytes);
        tool_images.push_back(att);
        tool_image_tools.push_back(call.name);
        ++tool_images_attached;
      }

      // Files this call produced. toolkit_file/toolkit_load_image report the
      // path themselves; a command cannot, so its output window is scanned for
      // files with an interesting extension (bounded, noise dirs skipped).
      {
        bool changed = false;
        bool scan_truncated = false;
        const nlohmann::json& meta = tool_result.meta;
        if (tool_result.ok && meta.is_object()) {
          const std::string file_op =
              meta.contains("file_op") && meta["file_op"].is_string()
                  ? meta["file_op"].get<std::string>()
                  : std::string();
          const std::string reported =
              meta.contains("path") && meta["path"].is_string()
                  ? meta["path"].get<std::string>()
                  : std::string();
          // toolkit_load_image copies into .tea_agent_run/artifacts, which
          // record_artifact filters out on purpose: the user already has the
          // original, and offering an internal copy as "produced" is noise.
          if (!reported.empty() && (file_op == "write" || file_op == "append")) {
            changed |= workspace.record_artifact(session, reported, call.name, turn_number);
          }
          if (file_op == "move" && meta.contains("dest") && meta["dest"].is_string()) {
            changed |= workspace.record_artifact(
                session, meta["dest"].get<std::string>(), call.name, turn_number);
          }
          // The files a subagent pool's children produced. They are listed by
          // the pool (it ran the children, it knows what they wrote), and they
          // belong to THIS turn: the user asked for them here.
          if (meta.contains("artifacts") && meta["artifacts"].is_array()) {
            const nlohmann::json& made = meta["artifacts"];
            for (std::size_t k = 0; k < made.size(); ++k) {
              if (!made[k].is_string()) continue;
              changed |= workspace.record_artifact(session, made[k].get<std::string>(), call.name,
                                                   turn_number);
            }
          }
          const std::string command =
              meta.contains("command") && meta["command"].is_string()
                  ? meta["command"].get<std::string>()
                  : std::string();
          if (!command.empty()) {
            const std::vector<std::string> touched =
                workspace.recent_artifacts(tool_started, &scan_truncated);
            for (std::size_t k = 0; k < touched.size(); ++k) {
              changed |= workspace.record_artifact(session, touched[k], call.name, turn_number);
            }
            if (scan_truncated) {
              // Say so: a silent cap would look like "that was all of them".
              tool_result.output +=
                  "\n(more files were produced than the list can show; the count above is "
                  "capped)";
            }
          }
        }
        if (changed) {
          nlohmann::json arts = nlohmann::json::array();
          for (std::size_t k = 0; k < session->artifacts.size(); ++k) {
            arts.push_back(session->artifacts[k].to_json());
          }
          nlohmann::json art_event = nlohmann::json::object();
          art_event["type"] = "artifacts";
          art_event["iteration"] = iteration;
          art_event["turn"] = turn_number;
          art_event["items"] = arts;
          art_event["truncated"] = scan_truncated;
          emit(art_event);
        }
      }

      // A changed task list is user-visible state, not just tool output: persist
      // it now (a long iteration must not lose it) and push it to every attached
      // client so progress updates while the turn is still running.
      if (tool_result.todos_changed) {
        nlohmann::json todo_event = nlohmann::json::object();
        todo_event["type"] = "todo";
        todo_event["iteration"] = iteration;
        int total = 0, done = 0;
        todo_counts(session->todos, &total, &done);
        todo_event["total"] = total;
        todo_event["done"] = done;
        nlohmann::json items = nlohmann::json::array();
        for (std::size_t k = 0; k < session->todos.size(); ++k) {
          items.push_back(session->todos[k].to_json());
        }
        todo_event["items"] = items;
        emit(todo_event);
        // The list has its own write path: the session save would write this
        // turn's (possibly older) copy of it over the file.
        std::string todo_save_err;
        if (!workspace.save_todos(session->info.id, session->todos, &todo_save_err)) {
          LOG_WARN("todo: cannot persist the task list: ", todo_save_err);
        }
      }

      tool_message.content = tool_result.output;
      tool_message.ok = tool_result.ok;
      tool_message.truncated = tool_result.truncated;
      tool_message.cancelled = tool_result.cancelled;
      tool_message.elapsed_ms = now_ms() - tool_started;
      session->messages.push_back(tool_message);

      // 模型这一轮看得到的回答：打转判据要它（同一个调用、同样的结果才算）。
      iteration_results += call.name;
      iteration_results += '\x1f';
      iteration_results += result_fingerprint(tool_message.content);
      iteration_results += '\x1e';

      nlohmann::json result_event = nlohmann::json::object();
      result_event["type"] = "tool_result";
      result_event["id"] = call.id;
      result_event["name"] = call.name;
      result_event["ok"] = tool_result.ok;
      result_event["cancelled"] = tool_result.cancelled;
      result_event["elapsed_ms"] = tool_message.elapsed_ms;
      result_event["started_at"] = tool_message.started_at;
      result_event["timeout_ms"] = tool_message.timeout_ms;
      result_event["output"] = tool_result.output;
      result_event["truncated"] = tool_result.truncated;
      emit(result_event);

      // Trajectory: the raw arguments the model emitted plus what the tool
      // actually reported (paths, byte counts, exit code, filter decisions).
      trajectory.record_tool(call.name,
                             call.raw_arguments.empty() ? dump_json(call.arguments)
                                                        : call.raw_arguments,
                             tool_result, tool_message.elapsed_ms);

      // An interrupted batch is NOT cut short here: the calls that come after
      // the interrupted one still need their answer, or the next request would
      // carry a tool call nobody replied to. The cancel flag is still set, so
      // the next round of the loop takes the branch above and answers them
      // without running anything.
    }

    // The tool budget ran out: the turn stops here. Every announced call got
    // its answer, so the session stays usable for the next turn.
    if (budget_stopped) break;

    // Images a tool loaded (toolkit_load_image) cannot ride on the tool result:
    // the wire format only carries images on user messages. Attach them as one
    // follow-up user message, after every tool result of this iteration, so the
    // next request sees "here is the picture you asked for" in the only place
    // providers accept it. `image_urls` gets the data: URLs here (and only
    // here) because the map is built from the user turn at the start of the run
    // and each image is encoded exactly once.
    if (!out.cancelled && !tool_images.empty()) {
      std::string text = "Images attached (so you can see them):";
      for (std::size_t i = 0; i < tool_images.size(); ++i) {
        text += "\n- " + tool_images[i].path + " (" + tool_images[i].mime + ")";
        if (i < tool_image_tools.size()) text += " via " + tool_image_tools[i];
      }
      Message attach = Message::make("user", text);
      attach.created_at = now_iso8601();
      attach.images = tool_images;
      session->messages.push_back(attach);

      nlohmann::json event = nlohmann::json::object();
      event["type"] = "tool_images";
      event["iteration"] = iteration;
      event["content"] = attach.content;
      nlohmann::json list = nlohmann::json::array();
      for (std::size_t i = 0; i < tool_images.size(); ++i) {
        list.push_back({{"path", tool_images[i].path}, {"mime", tool_images[i].mime}});
      }
      event["images"] = list;
      emit(event);
      LOG_INFO("agent: attached ", tool_images.size(), " tool image(s) to the conversation");
      workspace.log("info", "attached " + std::to_string(tool_images.size()) + " image(s) from the tools");
      tool_images.clear();
      tool_image_tools.clear();
    }

    session->info.updated_at = now_iso8601();
    workspace.save_session(*session, nullptr);
    workspace.log("info", "iteration " + std::to_string(iteration + 1) + " model=" + model +
                              " tool_calls=" + std::to_string(chat.tool_calls.size()));

    if (out.cancelled) break;

    // 同样的结果连着来了几次。可能是模型在原地打转，也可能是在**等**——等一个
    // 还没变的东西（构建还在跑、日志还没长出来）。内核分不出这两者：同一个调用、
    // 同样的结果，既像空转也像等待。**模型自己分得出**，所以第一次到阈值时只
    // 提醒它一声（把「等」变成看得见的差异），它改了做法这一轮就继续；提醒之后
    // 仍然一模一样地重复，那才是真的打转，这一轮到此为止。
    const std::string signature = iteration_signature(chat);
    if (!signature.empty() && max_identical_outputs > 0) {
      if (signature == last_signature && iteration_results == last_results) {
        ++identical_run;
      } else {
        identical_run = 1;
        last_signature = signature;
        last_results = iteration_results;
        // 换了一件事做：这一串重复过去了，提醒也就不适用了（尾块每轮重建、
        // 不落盘；留着它会让模型以为刚刚还在重复）。
        streak_warned = false;
        repeat_notice.clear();
      }
      // 提醒提前一轮（阈值 >= 3 时）：提醒随**下一次**请求进模型的上下文（尾块
      // 重建，不落盘），模型看得见自己被提醒过，于是还有一轮的机会改做法。
      //
      // 真正停下来的那一轮**与从前一模一样**，这条不变量不能动：闸门与轮次
      // 预算会撞车，多跑一轮会让「在原地打转」被记成「预算用完」——那在任务
      // 队列里就是一次「正常完成」，比停下来更糟。阈值是 2 时没有「前一轮」
      // 可提醒，就在同一轮里既提醒也停。
      // 阈值 <= 2 时没有「让出一轮」的余地：提醒至少要等到**第二次**相同结果
      // 才说得出口，而那一次就是停下来的那一次。于是这道闸与从前一字不差——
      // 到阈值就停，不提醒（发一个模型根本没机会反应的提醒只是噪声）。
      const bool can_warn = max_identical_outputs > 2;
      if (can_warn && !streak_warned && identical_run >= max_identical_outputs - 1) {
        // It may be waiting for something that has not changed yet, and only
        // the model knows. So it is told, and the turn goes on.
        streak_warned = true;
        repeat_notice = build_repeat_notice(identical_run,
                                           max_identical_outputs - identical_run,
                                           describe_iteration(chat));
        LOG_WARN("agent: the model gave the same call and the same result ", identical_run,
                 " times in a row (", describe_iteration(chat),
                 ") - telling it to make the wait visible instead of stopping the turn");
        nlohmann::json event = nlohmann::json::object();
        event["type"] = "repeat_warning";
        event["count"] = identical_run;
        event["detail"] = describe_iteration(chat);
        emit(event);
      }
      if (identical_run >= max_identical_outputs && (streak_warned || !can_warn)) {
        // It was told, and it repeated the very same call with the very same
        // result: that is going in circles. The turn stops here - the same
        // round it always stopped on.
        out.repeated_output = true;
        out.repeated_detail = describe_iteration(chat);
        out.stop_reason = "repeated_output";
        LOG_WARN("agent: the model gave the same call and the same result ", identical_run,
                 " times in a row (", out.repeated_detail,
                 ") after being told to change course - the turn stops here");
        break;
      }
    }
  }

  // What the turn used of its budget - the numbers the caller sees next to
  // the answer.
  out.budget_used.iterations = out.iterations;
  out.budget_used.tool_calls = budget_tool_calls;
  out.budget_used.wall_ms = now_ms() - started;
  out.budget_used.total_tokens = tokens_used();

  // 轨迹记录的是**事实**：这一轮是被上限截断的，还是被重复输出打断的。
  trajectory.set_repeated_output(out.repeated_output);

  // 模型在原地打转：连续几次给出相同的结果。这一轮没有收尾，同样要留下一句
  // 说明（否则用户只看到工具来来回回，不知道发生了什么）。
  if (out.repeated_output && !out.cancelled) {
    Message final_msg;
    final_msg.role = "assistant";
    final_msg.content = "模型连续 " + std::to_string(identical_run) +
                        " 次给出相同的结果（同一个工具、同样的参数，连回来的东西都一样：" +
                        out.repeated_detail + "），" +
                        (notice_delivered ? "提醒过它之后它仍然这样，" : "") +
                        "它停在原地打转了。"
                        "这一轮到此为止：发一条消息说说下一步，我换个做法。";
    final_msg.created_at = now_iso8601();
    session->messages.push_back(final_msg);
    session->info.updated_at = final_msg.created_at;
    out.content = final_msg.content;
    nlohmann::json delta = nlohmann::json::object();
    delta["type"] = "content_delta";
    delta["text"] = final_msg.content;
    emit(delta);
    nlohmann::json event = nlohmann::json::object();
    event["type"] = "repeated_output";
    event["count"] = identical_run;
    event["detail"] = out.repeated_detail;
    emit(event);
  }


  // 预算用完：这一轮到此为止。**不是失败**——做完的部分算数，做完的事写进
  // 对话，下一轮知道它停在哪。这句话也要进回答，调用方才看得到「到点」而不是
  // 一句没有下文的话。
  if (out.stop_reason == "budget" && !out.cancelled) {
    std::string notice;
    if (out.budget_used.limit == "iterations") {
      notice = "这一轮用完了迭代预算（" + std::to_string(out.budget_used.iterations) + "/" +
               std::to_string(budget.max_iterations) + " 轮），工作还没收尾。";
    } else if (out.budget_used.limit == "tool_calls") {
      notice = "这一轮用完了工具调用预算（" + std::to_string(out.budget_used.tool_calls) + "/" +
               std::to_string(budget.max_tool_calls) + " 次），工作还没收尾。";
    } else if (out.budget_used.limit == "wall_ms") {
      notice = "这一轮用完了时间预算（" + std::to_string(out.budget_used.wall_ms) + " 毫秒），工作还没收尾。";
    } else if (out.budget_used.limit == "total_tokens") {
      notice = "这一轮用完了 token 预算（" + std::to_string(out.budget_used.total_tokens) + "/" +
               std::to_string(budget.max_total_tokens) + "），工作还没收尾。";
    }
    if (!notice.empty()) {
      Message final_msg;
      final_msg.role = "assistant";
      final_msg.content = out.content.empty() ? notice : (out.content + "\n\n" + notice);
      final_msg.created_at = now_iso8601();
      session->messages.push_back(final_msg);
      session->info.updated_at = final_msg.created_at;
      out.content = final_msg.content;
      nlohmann::json delta = nlohmann::json::object();
      delta["type"] = "content_delta";
      delta["text"] = notice;
      emit(delta);
      nlohmann::json event = nlohmann::json::object();
      event["type"] = "budget";
      event["limit"] = out.budget_used.limit;
      event["budget"] = turn_budget_json(budget);
      event["budget_used"] = turn_budget_use_json(out.budget_used);
      emit(event);
    }
  }

  // The restore step of an interrupt: every tool call the model made must have
  // an answer, or the next request is one no provider accepts ("invalid params,
  // 400 (2013)" on MiniMax - a call without a result). The loop answers the
  // calls one by one, so a turn that was stopped in between leaves a gap; this
  // fills it and says what happened, so the next turn knows the work was not
  // done instead of guessing.
  if (out.cancelled) {
    // The turn was stopped, not broken: the trajectory says so.
    trajectory.set_cancelled(true);
    std::vector<std::pair<std::string, std::string> > filled_calls;
    const int filled = close_dangling_tool_calls(session, &filled_calls);
    if (filled > 0) {
      LOG_WARN("agent: the interrupt left ", filled, " tool call(s) without an answer; filled "
               "them in so the session stays usable");
      // The UI shows them like any other interrupted tool: they did not run.
      for (std::size_t k = 0; k < filled_calls.size(); ++k) {
        nlohmann::json result_event = nlohmann::json::object();
        result_event["type"] = "tool_result";
        result_event["id"] = filled_calls[k].first;
        result_event["name"] = filled_calls[k].second;
        result_event["ok"] = false;
        result_event["cancelled"] = true;
        result_event["output"] =
            "cancelled by user: the turn was interrupted before this tool ran";
        emit(result_event);
      }
      nlohmann::json event = nlohmann::json::object();
      event["type"] = "interrupted";
      event["filled_tool_calls"] = filled;
      emit(event);
    }
    session->info.updated_at = now_iso8601();
    workspace.save_session(*session, nullptr);
  }

  // The queue is **not** drained here: it belongs to the session, not to this
  // turn. A message that was not adopted is either handed to the next turn (the
  // turn ended by itself) or given back to the caller (the user stopped it) -
  // both are the HTTP layer's business, because only it knows which of the two
  // happened.

  out.ok = out.error.empty() && !out.cancelled;
  out.elapsed_ms = now_ms() - started;

  session->info.updated_at = now_iso8601();

  // A plan belongs to the turn that made it, so it is closed when the turn
  // ends - whether it is finished or not. A finished plan is dead weight (it
  // is injected into every prompt and shown as a panel), and an unfinished
  // one is worse: the conversation is over and the list is still open, which
  // looks like work nobody is doing any more.
  //
  // The steps that were still open are not dropped: they become the carry
  // (session.todo_carry), the next turn gets them in its prompt, and the user
  // is told how many were left. The conversation keeps the record of what was
  // done either way.
  bool plan_closed = false;
  std::vector<TodoItem> carried;
  if (session) {
    // The list as it is on disk is the freshest one: somebody else (the
    // browser ticking an item off, a script writing the list) may have
    // changed it while this turn was running.
    std::vector<TodoItem> fresh;
    std::string fresh_err;
    if (!workspace.load_todos(session->info.id, &fresh, &fresh_err) || fresh.empty()) {
      fresh = session->todos;
    }
    int plan_total = 0, plan_done = 0;
    todo_counts(fresh, &plan_total, &plan_done);
    if (plan_total > 0 && plan_done < plan_total) {
      // The whole plan travels, with its progress: the next turn takes it
      // over as it is, so the user still sees what is done and what is not.
      carried = fresh;
    }
    // The steps that are left are handed to the next turn: it takes them
    // back as its plan and continues where this one stopped.
    session->todo_carry = carried;
    if (!session->todos.empty()) {
      session->todos.clear();
      plan_closed = true;
    }
  }

  workspace.save_session(*session, nullptr);

  // Close the trajectory (stamps finished_at/ok/usage, appends the final line
  // and applies retention) before the done event announces its id.
  trajectory.set_stop_reason(out.stop_reason);
  trajectory.finish(out.ok, out.error, out.detail, out.iterations, out.usage,
                    out.usage_estimated);

  if (plan_closed) {
    nlohmann::json todo_event = nlohmann::json::object();
    todo_event["type"] = "todo";
    todo_event["items"] = nlohmann::json::array();
    todo_event["total"] = 0;
    todo_event["done"] = 0;
    // The steps that were left: the UI says how many, the API clients can
    // read them.
    if (!carried.empty()) {
      nlohmann::json items = nlohmann::json::array();
      for (std::size_t i = 0; i < carried.size(); ++i) {
        items.push_back(carried[i].to_json());
      }
      todo_event["carried"] = items;
    }
    emit(todo_event);
    std::string todo_save_err;
    if (!workspace.save_todos(session->info.id, session->todos, &todo_save_err)) {
      LOG_WARN("todo: cannot close the task list: ", todo_save_err);
    }
    LOG_INFO("todo: the plan is closed with the turn; ",
             carried.empty() ? "every step was done"
                             : (std::to_string(carried.size()) +
                                " step(s) that were left are carried over to the next turn"));
  }

  if (out.cancelled) {
    nlohmann::json event = nlohmann::json::object();
    event["type"] = "stopped";
    emit(event);
  } else if (out.ok) {
    nlohmann::json event = nlohmann::json::object();
    event["type"] = "done";
    event["iterations"] = out.iterations;
    // 这一轮是被迭代上限截断的（没有收尾）：客户端据此说清楚，别让人以为
    // agent 正常答完了。
    // 或者是被「同样的结果连着三次」打断的。
    if (out.repeated_output) {
      event["repeated_output"] = true;
      event["repeated_detail"] = out.repeated_detail;
    }
    event["elapsed_ms"] = out.elapsed_ms;
    event["usage"] = usage_json(out.usage);
    if (subagent_tokens > 0) event["subagent_tokens"] = subagent_tokens;
    // Why the turn ended: "" (the model finished), "budget" (a ceiling was
    // reached), "repeated_output" (the model went in circles). The caller
    // needs this to tell "the work is done" from "we ran out of room".
    if (!out.stop_reason.empty()) event["stop_reason"] = out.stop_reason;
    event["budget"] = turn_budget_json(out.budget);
    event["budget_used"] = turn_budget_use_json(out.budget_used);
    event["metrics"] = metrics_json(out.max_context_tokens, out.context_tokens, out.output_tokens,
                                    out.ttft_ms, out.generation_ms, out.usage_estimated,
                                    out.elapsed_ms);
    event["content"] = out.content;
    // The caller learns the audit-trail id without polling; the full record is
    // at GET /api/turns/<trajectory_id>/trajectory.
    if (trajectory.active()) event["trajectory_id"] = trajectory.turn_id();
    emit(event);
  }
  (void)finished;

  workspace.log(out.ok ? "info" : "warn",
                std::string("turn finished ok=") + (out.ok ? "true" : "false") +
                    " iterations=" + std::to_string(out.iterations) +
                    " elapsed_ms=" + std::to_string(out.elapsed_ms) +
                    " output_tokens=" + std::to_string(out.output_tokens) +
                    " ttft_ms=" + std::to_string(out.ttft_ms) +
                    " gen_ms=" + std::to_string(out.generation_ms) +
                    " context=" + std::to_string(out.context_tokens) + "/" +
                    std::to_string(out.max_context_tokens) +
                    (out.usage_estimated ? " (token counts estimated)" : ""));
  return out;
}

}  // namespace tea
