// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// subagent.cpp -- the kernel's subagent pool.
//
// A turn that is too big for one agent hands it to a pool of subagents: the
// model decides (it has the whole conversation), this file does the rest -
// plan, dispatch, run the children in parallel, collect, merge.
//
// The rules it follows (docs/multi_agent.md §12):
//
//   * a subtask is **closed**: its prompt says what to do, where and what a
//     finished result looks like, so the child does not need this
//     conversation;
//   * "ro" subtasks (read only) run side by side, an "rw" subtask (writes
//     files or runs commands that change something) runs **alone**;
//   * a child inherits the provider and the model of the turn that called it
//     (this version does not mix providers);
//   * a child may not start subagents of its own;
//   * the merge is done by the parent model, which is right there with the
//     whole conversation - this file only collects and orders the results.
#include "subagent.h"

#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

#include "agent.h"
#include "http.h"
#include "llm.h"
#include "log.h"
#include "message.h"
#include "util.h"

namespace tea {

namespace {

/// The tools a read-only subtask may use. No toolkit_exec (a command can
/// write anything), no toolkit_memory and no toolkit_agent_doc (they write
/// state the other subtasks share) - the same idea as the queue's read-only
/// role (sched/planning.py).
const std::vector<std::string>& read_only_tools() {
  static const std::vector<std::string> kTools = {
      "toolkit_file",      "toolkit_workspace_search", "toolkit_history_search",
      "toolkit_search",    "toolkit_fetch",           "toolkit_load_image",
      "toolkit_todo"};
  return kTools;
}

/// Same matching as the agent's own allowlist check (a trailing '*' is a
/// prefix): "toolkit_*" allows every toolkit tool.
bool tool_matches(const std::string& pattern, const std::string& name) {
  if (pattern == name) return true;
  if (!pattern.empty() && pattern[pattern.size() - 1] == '*' && name.size() >= pattern.size() - 1 &&
      name.compare(0, pattern.size() - 1, pattern, 0, pattern.size() - 1) == 0) {
    return true;
  }
  return false;
}

/// The tools a read-only subtask may use, narrowed by what the parent turn
/// was allowed to use (a caller that drives its own policy may hand the agent
/// exactly the tools it wants - a child may not get more than its parent).
std::vector<std::string> read_only_tools_for(const TurnOptions& parent) {
  std::vector<std::string> out;
  const std::vector<std::string>& all = read_only_tools();
  for (std::size_t i = 0; i < all.size(); ++i) {
    if (parent.tools_given) {
      bool allowed = false;
      for (std::size_t k = 0; k < parent.tools.size(); ++k) {
        if (tool_matches(parent.tools[k], all[i])) {
          allowed = true;
          break;
        }
      }
      if (!allowed) continue;
    }
    out.push_back(all[i]);
  }
  return out;
}

/// The role a read-only subtask runs under. It is built in memory: the
/// read-only guarantee is in the tool list and in `read_only` (the file tools
/// refuse to write), not in the prompt. The parent's own stage is the
/// starting point, so its command fence stays in force.
std::shared_ptr<const Role> read_only_role(const TurnOptions& parent) {
  auto role = std::make_shared<Role>();
  if (parent.role) *role = *parent.role;
  role->id = "subagent_readonly";
  role->display_name = "read-only subtask";
  role->description = "Reads and reports. It changes nothing.";
  role->read_only = true;
  role->tools = read_only_tools_for(parent);
  return role;
}

/// The first JSON object in the text. Models wrap their answer in prose or
/// in a markdown fence; the object is what counts.
bool extract_json_object(const std::string& text, nlohmann::json* out) {
  const std::size_t start = text.find('{');
  const std::size_t end = text.rfind('}');
  if (start == std::string::npos || end == std::string::npos || end <= start) return false;
  try {
    *out = nlohmann::json::parse(text.substr(start, end - start + 1));
  } catch (const std::exception&) {
    return false;
  }
  return out->is_object();
}

const char* kPlannerSystem =
    "You split one complex task into subtasks that can be worked on in parallel.\n"
    "Rules:\n"
    "1. Every subtask must be closed: its prompt says what to do, where (paths, commands) and "
    "what a finished result looks like. It must not refer to this conversation.\n"
    "2. Every subtask carries a mode: \"ro\" = it only reads (searches, reads files, reads logs, "
    "reads docs); \"rw\" = it writes files or runs commands that change something. When in doubt "
    "use \"rw\": a read-only job marked \"rw\" only costs a slot, a writing job marked \"ro\" "
    "cannot write.\n"
    "3. \"ro\" subtasks may run side by side; an \"rw\" subtask runs alone, so keep those few.\n"
    "4. At most %d subtasks. Fewer is better.\n"
    "5. If the task is really one job that does not need splitting, answer with an empty step "
    "list.\n"
    "Answer with one JSON object, no prose and no markdown fence:\n"
    "{\"title\": \"...\", \"steps\": [{\"title\": \"...\", \"prompt\": \"...\", \"mode\": \"ro\"}]}";

/// Plan the goal into closed subtasks. One model call, the same provider and
/// model as the turn that asked.
bool plan_tasks(const ToolContext& ctx, const std::string& goal, int max_tasks,
                std::vector<SubagentTask>* out, std::string* err) {
  if (!ctx.provider || !ctx.model) {
    *err = "this turn has no provider or model to plan with";
    return false;
  }
  const Settings& st = ctx.workspace ? ctx.workspace->settings() : Settings();
  ChatRequest request;
  request.provider = ctx.provider->name;
  request.model = ctx.model ? ctx.model->name : ctx.provider->primary_model();
  request.api_url = ctx.provider->api_url;
  request.api_key = ctx.provider->api_key;
  request.stream = false;
  request.headers = ctx.provider->headers;
  // The provider's own request fields (MiniMax's `thinking`,
  // `reasoning_split`, ...), merged with the model's.
  request.extra_body = merged_extra_body(*ctx.provider, ctx.model);
  for (std::size_t i = 0; i < request.headers.size(); ++i) {
    request.headers[i].second =
        replace_all(request.headers[i].second, "${session_id}",
                    ctx.session ? ctx.session->info.id : std::string());
  }
  // opencode.ai gateways need a routing session id; the compaction request
  // supplies one automatically, so the planner does the same.
  {
    bool has_opencode_session = false;
    for (std::size_t i = 0; i < request.headers.size(); ++i) {
      if (to_lower(request.headers[i].first) == "x-opencode-session") has_opencode_session = true;
    }
    const ParsedUrl parsed = parse_url(ctx.provider->api_url);
    if (!has_opencode_session && parsed.valid && ends_with(to_lower(parsed.host), "opencode.ai")) {
      request.headers.push_back(std::make_pair(std::string("x-opencode-session"),
                                               ctx.session ? ctx.session->info.id : std::string()));
    }
  }
  request.connect_timeout_ms = st.http_connect_timeout_ms;
  request.read_timeout_ms = st.http_read_timeout_ms;
  request.overload_retries = st.overload_retries;
  request.overload_backoff_ms = st.overload_backoff_ms;
  request.overload_max_backoff_ms = st.overload_max_backoff_ms;
  request.overload_max_total_ms = st.overload_max_total_ms;
  request.on_retry = [](const RetryNotice& notice) {
    LOG_WARN("subagent: the provider is busy (", notice.http_status, "); waiting ", notice.delay_ms,
             "ms before retry ", notice.attempt, "/", notice.max_attempts);
  };

  char system[2048];
  snprintf(system, sizeof(system), kPlannerSystem, max_tasks);
  Message system_message = Message::make("system", system);
  Message user_message = Message::make("user", "Task:\n" + goal);
  request.messages.push_back(system_message.to_wire(false));
  request.messages.push_back(user_message.to_wire(false));

  std::string answer;
  // A thinking model may spend the whole budget thinking and answer with
  // nothing; ask again with more room before giving up (like the compaction).
  long long budget = 2000;
  for (int attempt = 0; attempt < 2; ++attempt) {
    request.max_tokens = budget;
    request.has_temperature = true;
    request.temperature = 0.2;
    request.send_reasoning_effort = false;
    const ChatResult chat = llm_chat(request, DeltaCallback(), ctx.cancel);
    if (chat.cancelled) {
      *err = "the turn was stopped while the task was being planned";
      return false;
    }
    if (!chat.ok) {
      *err = chat.error.empty() ? "the planning request failed" : chat.error;
      if (!chat.detail.empty()) *err += ": " + chat.detail;
      return false;
    }
    answer = trim(chat.content);
    if (!answer.empty()) break;
    if (attempt == 0) {
      budget *= 4;
      continue;
    }
  }
  if (answer.empty()) {
    *err = "the model did not answer with a plan";
    return false;
  }

  nlohmann::json plan;
  if (!extract_json_object(answer, &plan)) {
    *err = "the model's answer is not a plan (it said): " + truncate_utf8(answer, 600);
    return false;
  }
  if (!plan.contains("steps") || !plan["steps"].is_array()) {
    *err = "the plan has no steps";
    return false;
  }
  const nlohmann::json& steps = plan["steps"];
  for (std::size_t i = 0; i < steps.size(); ++i) {
    if (!steps[i].is_object()) continue;
    const std::string prompt = steps[i].contains("prompt") && steps[i]["prompt"].is_string()
                                   ? trim(steps[i]["prompt"].get<std::string>())
                                   : std::string();
    if (prompt.empty()) continue;
    SubagentTask task;
    task.title = steps[i].contains("title") && steps[i]["title"].is_string()
                     ? trim(steps[i]["title"].get<std::string>())
                     : std::string();
    if (task.title.empty()) task.title = truncate_utf8(prompt, 60);
    task.mode = steps[i].contains("mode") && steps[i]["mode"].is_string()
                    ? trim(steps[i]["mode"].get<std::string>())
                    : std::string("rw");
    if (task.mode != "ro" && task.mode != "rw") task.mode = "rw";
    task.prompt = prompt;
    out->push_back(task);
    if (static_cast<int>(out->size()) >= max_tasks) break;
  }
  return true;
}

/// The pool: at most `pool_size` subtasks at a time.
///
/// The one rule that is not "as many as fit": an "rw" subtask runs **alone**.
/// It waits until nothing else runs, and while it runs nothing else starts -
/// two subtasks writing the same workspace would fight over the files. Two
/// "ro" subtasks may run side by side, and a pending "rw" does not hold back
/// the read-only work that is still waiting (the same rule the queue uses,
/// sched/task_server.py:_blocks).
class Pool {
 public:
  Pool(const std::vector<SubagentTask>& tasks, int pool_size, std::atomic<bool>* cancel)
      : tasks_(tasks), pool_size_(pool_size > 0 ? pool_size : 1), cancel_(cancel) {
    pending_.assign(tasks_.size(), true);
  }

  /// `run(index)` is called once per subtask, on a worker thread.
  void run(const std::function<void(std::size_t)>& run) {
    const std::size_t count = tasks_.size();
    if (count == 0) return;
    std::size_t workers = count;
    if (static_cast<std::size_t>(pool_size_) < workers) workers = static_cast<std::size_t>(pool_size_);
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < workers; ++i) {
      threads.push_back(std::thread([this, &run]() { worker(run); }));
    }
    for (std::size_t i = 0; i < threads.size(); ++i) threads[i].join();
  }

 private:
  void worker(const std::function<void(std::size_t)>& run) {
    for (;;) {
      std::size_t index = 0;
      bool is_rw = false;
      {
        std::unique_lock<std::mutex> lock(mu_);
        for (;;) {
          if (cancelled()) return;
          // The first pending task that may start now. The index order is the
          // submission order, so the results come back in it.
          bool found = false;
          for (std::size_t i = 0; i < tasks_.size(); ++i) {
            if (!pending_[i]) continue;
            const bool rw = tasks_[i].mode != "ro";
            const bool can_start = rw ? (running_ == 0) : (!running_rw_ && running_ < pool_size_);
            if (!can_start) continue;
            pending_[i] = false;
            ++running_;
            if (rw) running_rw_ = true;
            index = i;
            is_rw = rw;
            found = true;
            break;
          }
          if (found) break;
          if (!has_pending()) return;
          cv_.wait(lock);
        }
      }
      run(index);
      {
        std::lock_guard<std::mutex> lock(mu_);
        --running_;
        if (is_rw) running_rw_ = false;
      }
      cv_.notify_all();
    }
  }

  bool has_pending() const {
    for (std::size_t i = 0; i < pending_.size(); ++i) {
      if (pending_[i]) return true;
    }
    return false;
  }

  bool cancelled() const { return cancel_ && cancel_->load(); }

  const std::vector<SubagentTask>& tasks_;
  int pool_size_;
  std::atomic<bool>* cancel_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<bool> pending_;
  int running_ = 0;
  bool running_rw_ = false;
};

}  // namespace

ToolResult tool_subagent(const nlohmann::json& arguments, const ToolContext& ctx) {
  ToolResult result;
  if (!ctx.agent || !ctx.workspace || !ctx.session || !ctx.turn_options) {
    result.ok = false;
    result.output =
        "error: toolkit_subagent runs inside an agent turn; this call has no turn to run the "
        "subtasks in";
    return result;
  }
  if (ctx.turn_options->subagent_depth > 0) {
    // A subagent may not start subagents: that is how a task multiplies
    // itself into a dozen model calls without anyone asking for it.
    result.ok = false;
    result.output = "error: a subagent may not start subagents of its own";
    return result;
  }

  const Settings& st = ctx.workspace->settings();
  const int pool_size = st.subagent_pool_size;
  if (pool_size <= 0) {
    result.ok = false;
    result.output = "error: the subagent pool is off (subagent_pool_size is 0)";
    return result;
  }
  const int max_tasks = st.subagent_max_tasks;

  const std::string goal = arguments.contains("goal") && arguments["goal"].is_string()
                               ? trim(arguments["goal"].get<std::string>())
                               : std::string();
  if (goal.empty()) {
    result.ok = false;
    result.output =
        "error: 'goal' is required - one paragraph saying what the whole task is. The subtasks "
        "themselves are closed, so they do not need this text.";
    return result;
  }

  // The subtasks: either the model already split the task, or the kernel
  // splits it once.
  std::vector<SubagentTask> tasks;
  bool planned_by_kernel = false;
  if (arguments.contains("tasks") && arguments["tasks"].is_array()) {
    const nlohmann::json& given = arguments["tasks"];
    for (std::size_t i = 0; i < given.size(); ++i) {
      if (!given[i].is_object()) continue;
      const std::string prompt = given[i].contains("prompt") && given[i]["prompt"].is_string()
                                     ? trim(given[i]["prompt"].get<std::string>())
                                     : std::string();
      if (prompt.empty()) continue;
      SubagentTask task;
      task.title = given[i].contains("title") && given[i]["title"].is_string()
                       ? trim(given[i]["title"].get<std::string>())
                       : std::string();
      if (task.title.empty()) task.title = truncate_utf8(prompt, 60);
      task.mode = given[i].contains("mode") && given[i]["mode"].is_string()
                      ? trim(given[i]["mode"].get<std::string>())
                      : std::string("rw");
      if (task.mode != "ro" && task.mode != "rw") task.mode = "rw";
      task.prompt = prompt;
      tasks.push_back(task);
      if (static_cast<int>(tasks.size()) >= max_tasks) break;
    }
  }
  if (tasks.empty()) {
    std::string err;
    if (!plan_tasks(ctx, goal, max_tasks, &tasks, &err)) {
      result.ok = false;
      result.output = "error: the task could not be split: " + err;
      return result;
    }
    planned_by_kernel = true;
    if (tasks.empty()) {
      // The planner says this is one job. Saying so is a real answer - the
      // parent model does the work itself instead of paying for a pool.
      result.ok = true;
      result.output =
          "This task does not need splitting - the planner judged it one job. Do it in this turn "
          "yourself.";
      result.meta["subagent_split"] = false;
      return result;
    }
  }

  const int total = static_cast<int>(tasks.size());
  // One id for this pool run: the subtask sessions share it, so the sidebar can
  // group "第 N 次 subagent" and its subtasks (docs/multi_agent.md §12.5).
  const std::string run_id = make_id("sa_");
  LOG_INFO("subagent: ", total, " subtask(s), pool ", pool_size, ", goal: ",
           truncate_utf8(goal, 200));

  // The plan goes into the event stream before anything runs, so the user
  // sees what is being worked on.
  if (ctx.emit) {
    nlohmann::json plan_event = nlohmann::json::object();
    plan_event["type"] = "subagent";
    plan_event["phase"] = "plan";
    plan_event["pool"] = pool_size;
    plan_event["goal"] = goal;
    nlohmann::json list = nlohmann::json::array();
    for (std::size_t i = 0; i < tasks.size(); ++i) {
      nlohmann::json one = nlohmann::json::object();
      one["index"] = static_cast<int>(i);
      one["title"] = tasks[i].title;
      one["mode"] = tasks[i].mode;
      one["prompt"] = tasks[i].prompt;
      list.push_back(one);
    }
    plan_event["tasks"] = list;
    (*ctx.emit)(plan_event);
  }

  std::vector<SubagentOutcome> outcomes(tasks.size());
  const int64_t pool_started = now_ms();

  Pool pool(tasks, pool_size, ctx.cancel);
  pool.run([&](std::size_t index) {
    SubagentOutcome& outcome = outcomes[index];
    outcome.started = true;
    const int64_t started = now_ms();
    const SubagentTask& task = tasks[index];
    const bool read_only = task.mode == "ro";

    // A child of its own: its own session (its transcript and trajectory live
    // there) and its own copy of the workspace, so the extra directories this
    // turn was granted do not leak into another turn's.
    Session child_session;
    std::string err;
    const std::string title = "subagent: " + task.title;
    // The lineage: this session belongs to the turn that delegated it. It
    // keeps the subtask out of the "other conversations" block (a subtask is
    // work, not a conversation - and quoting the parent's turns back into it
    // would break the closed prompt it was given).
    if (!ctx.workspace->create_session(title, &child_session, &err,
                                       ctx.session->info.id, run_id,
                                       static_cast<int>(index) + 1)) {
      outcome.error = "cannot create the subtask's session: " + err;
      return;
    }
    outcome.session_id = child_session.info.id;

    if (ctx.emit) {
      nlohmann::json start_event = nlohmann::json::object();
      start_event["type"] = "subagent";
      start_event["phase"] = "start";
      start_event["index"] = static_cast<int>(index);
      start_event["title"] = task.title;
      start_event["mode"] = task.mode;
      start_event["session_id"] = child_session.info.id;
      (*ctx.emit)(start_event);
    }

    Workspace child_workspace = *ctx.workspace;

    TurnOptions child_options;
    // The provider and the model of the turn that called: a subtask runs on
    // the same account and the same model (this version does not mix them).
    // The model falls back to the provider's first one, which is what the
    // parent turn itself resolved to.
    child_options.provider = ctx.provider ? ctx.provider->name : std::string();
    child_options.model = ctx.model ? ctx.model->name
                                    : (ctx.provider ? ctx.provider->primary_model()
                                                     : std::string());
    child_options.stream = true;
    child_options.system_prompt = ctx.turn_options->system_prompt;
    child_options.allow_paths = ctx.turn_options->allow_paths;
    child_options.exec_policy = ctx.turn_options->exec_policy;
    child_options.a2_chain = ctx.turn_options->a2_chain;
    child_options.knob_overrides = ctx.turn_options->knob_overrides;
    child_options.subagent_depth = ctx.turn_options->subagent_depth + 1;
    if (read_only) {
      child_options.role = read_only_role(*ctx.turn_options);
      child_options.tools = read_only_tools_for(*ctx.turn_options);
      child_options.tools_given = true;
    } else {
      // A writing subtask runs under the same stage as its parent: the stage
      // may only tighten what the turn may do.
      child_options.role = ctx.turn_options->role;
      child_options.tools = ctx.turn_options->tools;
      child_options.tools_given = ctx.turn_options->tools_given;
    }
    // The child's own budget: a turn of its own, so it gets a ceiling of its
    // own and the parent's remaining wall clock.
    child_options.budget.max_iterations =
        st.subagent_task_max_iterations > 0 ? st.subagent_task_max_iterations : 0;
    if (ctx.deadline_ms > 0) {
      const int64_t remaining = ctx.deadline_ms - now_ms();
      child_options.budget.max_wall_ms = remaining > 1000 ? static_cast<int>(remaining) : 1000;
    }

    // The child does not see this conversation - its prompt is closed. It does
    // get to know which part of the bigger task it is.
    std::string user_text;
    user_text += "You are one of ";
    user_text += std::to_string(total);
    user_text +=
        " subagents working on one part of a larger task, in parallel with the others. Do only "
        "your part: do not ask questions, do not wait for the others, and do not touch anything "
        "outside it.\n\n";
    user_text += "The task as a whole: ";
    user_text += goal;
    user_text += "\n\nYour part: ";
    user_text += task.title;
    user_text += "\n\n";
    if (read_only) {
      user_text +=
          "This part is read-only: you may read and search, but you may not write a file and you "
          "may not run a command that changes anything (the file tools refuse writes here).\n\n";
    } else {
      user_text += "This part may write: you may create and change files in the workspace.\n\n";
    }
    user_text += task.prompt;
    user_text +=
        "\n\nAnswer with your result only: no preamble, no summary of what you were asked, and no "
        "questions. If you could not finish, say what is missing.";

    // The child's own id: every event it produces carries it, so the browser
    // can tell which subtask a line belongs to (and can open that subtask's
    // own session afterwards).
    const std::string child_session_id = child_session.info.id;

    // The child's own events must not reach the parent's stream under their
    // own names: "done" would end the parent's turn (the server reads it as
    // the turn's own ending). Everything the child says is forwarded, but
    // **renamed and wrapped**: the parent sees `type=subagent` events that
    // carry the child's index, so its own bubble is never mixed up with the
    // child's words, and a child's "done" never ends the parent's turn.
    EventEmitter child_emit = [ctx, index, child_session_id](const nlohmann::json& event) {
      if (!ctx.emit) return;
      const std::string type = event.value("type", std::string());
      nlohmann::json out = nlohmann::json::object();
      out["type"] = "subagent";
      out["index"] = index;
      out["session_id"] = child_session_id;
      if (type == "content_delta" || type == "reasoning_delta") {
        // The child's own words: the drawer in the Web UI shows them live.
        out["phase"] = "delta";
        out["kind"] = (type == "reasoning_delta") ? "reasoning" : "content";
        out["text"] = event.value("text", std::string());
        (*ctx.emit)(out);
        return;
      }
      if (type == "tool_call" || type == "tool_start" || type == "tool_result") {
        out["phase"] = "tool";
        // Which step of the call this is: the browser draws a line per call
        // and marks it done when the result comes back.
        out["stage"] =
            (type == "tool_call") ? "call" : (type == "tool_start" ? "start" : "result");
        out["name"] = event.value("name", std::string());
        out["id"] = event.value("id", std::string());
        if (type == "tool_call") {
          // The arguments, cut short: the drawer says what the child asked
          // for, not the whole (possibly huge) payload.
          const nlohmann::json args = event.value("arguments", nlohmann::json::object());
          out["args"] = truncate_utf8(args.dump(), 300);
        }
        if (type == "tool_result") {
          out["ok"] = event.value("ok", false);
          out["elapsed_ms"] = event.value("elapsed_ms", static_cast<long long>(0));
        }
        (*ctx.emit)(out);
        return;
      }
      if (type == "done" || type == "stopped") {
        // The child's own ending. Renamed: under its own name it would look
        // like the parent's turn had ended.
        out["phase"] = "final";
        out["cancelled"] = (type == "stopped");
        out["content"] = event.value("content", std::string());
        (*ctx.emit)(out);
        return;
      }
      if (type == "error") {
        out["phase"] = "error";
        out["message"] = event.value("message", std::string());
        (*ctx.emit)(out);
        return;
      }
    };

    TurnResult child_result;
    try {
      child_result = ctx.agent->run_turn(child_workspace, &child_session, user_text,
                                         std::vector<ImageAttachment>(), child_options, child_emit,
                                         ctx.cancel);
    } catch (const std::exception& e) {
      outcome.error = std::string("the subtask crashed: ") + e.what();
      outcome.elapsed_ms = now_ms() - started;
      return;
    }

    outcome.ok = child_result.ok;
    outcome.cancelled = child_result.cancelled;
    outcome.content = child_result.content;
    outcome.error = child_result.error;
    outcome.stop_reason = child_result.stop_reason;
    outcome.iterations = child_result.iterations;
    outcome.elapsed_ms = now_ms() - started;
    if (child_result.usage.present) {
      outcome.prompt_tokens = child_result.usage.prompt_tokens;
      outcome.completion_tokens = child_result.usage.completion_tokens;
      outcome.total_tokens = child_result.usage.total_tokens;
    } else {
      // The provider reported no usage: fall back to the turn's own estimate,
      // so the parent's ceiling still sees roughly what the pool cost.
      outcome.total_tokens = child_result.context_tokens + child_result.output_tokens;
    }
    for (std::size_t k = 0; k < child_session.artifacts.size(); ++k) {
      outcome.artifacts.push_back(child_session.artifacts[k].path);
    }

    if (ctx.emit) {
      nlohmann::json result_event = nlohmann::json::object();
      result_event["type"] = "subagent";
      result_event["phase"] = "result";
      result_event["index"] = static_cast<int>(index);
      result_event["ok"] = outcome.ok;
      result_event["cancelled"] = outcome.cancelled;
      result_event["elapsed_ms"] = outcome.elapsed_ms;
      result_event["chars"] = static_cast<long long>(outcome.content.size());
      result_event["stop_reason"] = outcome.stop_reason;
      nlohmann::json arts = nlohmann::json::array();
      for (std::size_t k = 0; k < outcome.artifacts.size(); ++k) {
        arts.push_back(outcome.artifacts[k]);
      }
      result_event["artifacts"] = arts;
      (*ctx.emit)(result_event);
    }
  });

  const long long pool_elapsed = now_ms() - pool_started;

  // Collect: the results in the order the subtasks were handed in, each one
  // saying whether it worked. The merge itself is the parent model's job -
  // it has the conversation, this text is only the material.
  int ok_count = 0;
  int failed = 0;
  nlohmann::json artifacts = nlohmann::json::array();
  std::vector<std::string> artifact_paths;
  std::string text;
  text += "subagent pool: ";
  text += std::to_string(total);
  text += " task(s), pool ";
  text += std::to_string(pool_size);
  text += ", ";
  text += std::to_string(pool_elapsed);
  text += " ms\n";

  for (std::size_t i = 0; i < outcomes.size(); ++i) {
    const SubagentOutcome& outcome = outcomes[i];
    if (outcome.ok) ++ok_count;
    else ++failed;
    text += "\n## [" + std::to_string(i + 1) + "] " + tasks[i].title + " (" + tasks[i].mode + ")";
    if (!outcome.started) {
      text += " - NOT RUN\n";
      continue;
    }
    if (outcome.cancelled) {
      text += " - CANCELLED";
    } else if (outcome.ok) {
      text += " - ok, " + std::to_string(outcome.elapsed_ms) + " ms";
    } else {
      text += " - FAILED";
      if (!outcome.error.empty()) text += ": " + outcome.error;
      if (!outcome.stop_reason.empty()) text += " (stopped: " + outcome.stop_reason + ")";
    }
    if (!outcome.session_id.empty()) text += "\nsession: " + outcome.session_id;
    if (!outcome.content.empty()) {
      std::string body = outcome.content;
      bool truncated = false;
      if (st.subagent_max_result_chars > 0 &&
          body.size() > static_cast<std::size_t>(st.subagent_max_result_chars)) {
        body = truncate_utf8(body, static_cast<std::size_t>(st.subagent_max_result_chars), &truncated);
        if (truncated) body += "\n... [truncated; the full text is in the subtask's session]";
      }
      text += "\n" + body;
    }
    if (!outcome.artifacts.empty()) {
      text += "\nfiles: ";
      for (std::size_t k = 0; k < outcome.artifacts.size(); ++k) {
        if (k) text += ", ";
        text += outcome.artifacts[k];
        bool seen = false;
        for (std::size_t q = 0; q < artifact_paths.size(); ++q) {
          if (artifact_paths[q] == outcome.artifacts[k]) seen = true;
        }
        if (!seen) {
          artifact_paths.push_back(outcome.artifacts[k]);
          artifacts.push_back(outcome.artifacts[k]);
        }
      }
    }
    text += "\n";
  }
  text +=
      "\nGive the user one answer: the conclusions of these subtasks, each attributed to the "
      "subtask it came from. Say which subtask failed and why if one did.";

  // What the pool spent on model calls: the parent's ceiling has to see it.
  long long pool_prompt_tokens = 0;
  long long pool_completion_tokens = 0;
  long long pool_total_tokens = 0;
  for (std::size_t i = 0; i < outcomes.size(); ++i) {
    pool_prompt_tokens += outcomes[i].prompt_tokens;
    pool_completion_tokens += outcomes[i].completion_tokens;
    pool_total_tokens += outcomes[i].total_tokens;
  }
  nlohmann::json usage = nlohmann::json::object();
  usage["prompt_tokens"] = pool_prompt_tokens;
  usage["completion_tokens"] = pool_completion_tokens;
  usage["total_tokens"] = pool_total_tokens;

  result.ok = ok_count > 0;
  result.output = text;
  result.meta["usage"] = usage;
  result.meta["subagent_pool"] = pool_size;
  result.meta["subagent_planned"] = planned_by_kernel;
  result.meta["subagent_ok"] = ok_count;
  result.meta["subagent_failed"] = failed;
  result.meta["artifacts"] = artifacts;

  if (ctx.emit) {
    nlohmann::json done_event = nlohmann::json::object();
    done_event["type"] = "subagent";
    done_event["phase"] = "done";
    done_event["ok"] = ok_count;
    done_event["total"] = total;
    done_event["ok_count"] = ok_count;
    done_event["failed"] = failed;
    done_event["elapsed_ms"] = pool_elapsed;
    (*ctx.emit)(done_event);
  }
  return result;
}

}  // namespace tea
