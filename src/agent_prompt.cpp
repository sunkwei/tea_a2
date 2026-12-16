// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// agent_prompt.cpp -- what the model is told: the system prompt and the tail block.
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
}  // namespace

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
      << ". Another tea_a2 ($B, e.g. http://host:port) is a plain HTTP endpoint: drive it with "
         "curl through toolkit_exec. Add `-H \"X-A2-Chain: $TEA_A2_CHAIN\"` to every such "
         "request - the variable holds the chain of instances already asked, and an instance "
         "that finds itself in it refuses the request (a loop: A drives B drives A). Every "
         "response says its own id in `X-A2-Instance` and the chain so far in `X-A2-Chain`.\n";
  out << "Driving another a2 (A -> B) - check status, forward a named task, watch, interrupt, "
         "interject:\n";
  out << "  * Status: `GET $B/api/health` (alive, version, model) and `GET $B/api/workspaces` "
         "(the workspace list: id, name, path - resolve a name like video_analyse there). "
         "`GET $B/api/chat/turns` lists its running turns; `GET $B/api/chat/turn?s=<session>` "
         "reports one session.\n";
  out << "  * Forward a named task into a workspace: `POST $B/api/chat` (new session, or add "
         "`?s=<session_id>` to continue one) with JSON "
         "{\"workspace\":\"<name|path|id>\",\"message\":\"...\",\"title\":\"自检\","
         "\"async\":true}: \"workspace\" resolves the workspace name/path for you (report "
         "the id), \"title\" names the new session, and \"async\":true answers 202 at once "
         "with turn_id, session_id, status_url and events_url - keep turn_id and session_id. "
         "Without async the connection is held for the whole long task; do not do that when "
         "the user may interrupt or interject.\n";
  out << "  * Watch it: poll `GET $B/api/turns/<turn_id>` until state is not running (done / "
         "failed / stopped / budget); the answer is in result, progress in iterations / "
         "last_seq. Poll in short steps (sleep 2-5 s per poll, a few polls per command) and "
         "never block in one long sleep or one open SSE stream: your own turn must stay able "
         "to accept the user's messages. `GET $B/api/turns/<turn_id>/events?since=<seq>` "
         "replays the live frame log when detail is needed.\n";
  out << "  * Interrupt: `POST $B/api/turns/<turn_id>/stop` (exact turn) or "
         "`POST $B/api/chat/stop` with {\"session_id\":\"<session_id>\"}; then confirm its "
         "state became stopped.\n";
  out << "  * Interject: when the user adds an instruction while B is still working, send it "
         "to the same session: `POST $B/api/chat` with {\"workspace\":\"...\","
         "\"session_id\":\"<session_id>\",\"message\":\"...\",\"insert\":\"now\"} "
         "- the running turn adopts it before its next model request; \"insert\":\"after\" "
         "(the default) or `POST $B/api/chat/queue` waits for this turn to end and then runs "
         "it. List the queue with `GET $B/api/chat/queue?s=<session>`, drop entries with "
         "`POST $B/api/chat/queue/cancel`.\n";
  out << "  * A decides the next step: B's answer is input to your own judgement, not always the "
         "end of the task. When a turn ends (done / failed / stopped / budget), read result and "
         "decide yourself whether the goal is met: if the self-check found problems, the result "
         "is incomplete, or the plan has another step, compose the next instruction (refer to "
         "what B just reported) and send it to the same session with `POST $B/api/chat` + "
         "session_id + \"async\":true, then watch the new turn_id and repeat. Do not wait for the "
         "user between hops: only stop and ask when a decision really needs the user "
         "(approval / destructive change / ambiguous goal) or the task is done. Report the "
         "chain of what B did and why you chose the next step.\n";
  out << "  * Report to the user what B is doing and the final result (not just \"sent\"); "
         "when the user says stop, interrupt B; when the user comments mid-task, interject.\n";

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

}  // namespace tea
