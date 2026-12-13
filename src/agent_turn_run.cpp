// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// agent_turn_run.cpp -- the head and the tail of a turn: resolve, persist the
// user message, start the trajectory, build the tools, close the turn.

#include "agent_turn_internal.h"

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

TurnRunner::TurnRunner(Agent& agent, Workspace& workspace, Session* session,
                       const std::string& user_text, const std::vector<ImageAttachment>& images,
                       const TurnOptions& options, const EventEmitter& emit,
                       std::atomic<bool>* cancel)
    : agent(agent),
      workspace(workspace),
      session(session),
      user_text(user_text),
      images(images),
      options(options),
      emit(emit),
      cancel(cancel),
      st(workspace.settings()),
      started(now_ms()) {}

TurnResult TurnRunner::run() {
  if (!prepare()) return out;
  start();
  prepare_tools();
  loop();
  finalize();
  return out;
}

bool TurnRunner::prepare() {
  role = options.role.get();

  // The stage profile of this turn. It was resolved when the turn was
  // submitted and is frozen here: switching the role applies to the next turn,
  // so a turn never changes its own rules halfway through.

  // The file tools' boundary: the workspace root, plus whatever this turn was
  // granted. A Workspace is one turn's copy, so the grant does not outlive it.
  workspace.set_allowed_roots(options.allow_paths);

  provider = options.provider.empty() ? agent.config_->active_provider : options.provider;
  model = options.model.empty() ? agent.config_->active_model : options.model;
  out.provider = provider;

  provider_info = agent.config_->provider(provider);
  if (!provider_info) {
    out.error = "provider not found: " + provider;
    return false;
  }
  model_info = provider_info->find_model(model);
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
    return false;
  }

  // The budget of this turn: the machine's ceilings, tightened by what the
  // caller asked for (the task queue sends its own limits per task). A request
  // may only *lower* a ceiling - the machine keeps the final word.
  TurnBudget machine_budget;
  machine_budget.max_iterations = st.max_iterations;
  machine_budget.max_wall_ms = st.max_wall_ms;
  machine_budget.max_tool_calls = st.max_tool_calls;
  machine_budget.max_total_tokens = st.max_total_tokens;
  budget = machine_budget.tightened_by(options.budget);
  out.budget = budget;
  // The wall clock of the turn: the tools get the same deadline, so a long
  // command cannot keep a turn alive past the end of its budget.
  budget_deadline_ms =
      budget.max_wall_ms > 0 ? started + budget.max_wall_ms : 0;
  echo_reasoning = resolve_reasoning_echo(*agent.config_, *provider_info);
  LOG_DEBUG("agent: turn start provider=", provider, " model=", model,
            " reasoning_echo=", echo_reasoning ? 1 : 0, " history=", session->messages.size());

  // --- persist the user message -------------------------------------------
  user_message = Message::make("user", user_text);
  is_vision_model = model_info && model_info->supports_vision;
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
  turn_number = 0;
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
  return true;
}

void TurnRunner::start() {
  // --- trajectory ----------------------------------------------------------
  // One machine-readable record per turn, written under
  // <run_dir>/trajectories/<session_id>.jsonl. The header line lands on disk
  // before the first model request and is refreshed after every step, so a
  // killed process still leaves a usable partial trajectory.
  trajectory.begin(workspace, session->info.id, workspace.id(), provider, model, options.turn_id);
  // The task this turn works on (the queue's task id) and the budget it ran
  // under: the audit trail says which job this was and what it was allowed to
  // spend.
  trajectory.set_task_id(options.task_id);
  trajectory.set_budget(budget);
  emit_user = emit;
  // Compaction is the one step that does not pass through this function's own
  // bookkeeping (it runs inside maybe_compact, both before the loop and during
  // overflow recovery), so it is recorded where both paths meet: the event.
  emit_all = [this](const nlohmann::json& event) {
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
    agent.maybe_compact(workspace, session, provider, model, model_info, cancel, emit_all, false,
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

}

void TurnRunner::prepare_tools() {
  // --- build the tool schema ----------------------------------------------
  // Billed web-tool calls are counted per turn, not per iteration: a model that
  // keeps retrying a failing search would otherwise keep the turn going.
  // toolkit_search/toolkit_fetch only appear when this turn's provider
  // declares them, or when the independent search provider (the `search:`
  // section of provider.yaml) can serve them; the underlying protocol is
  // provider-specific.
  // The tool list is built by this lambda, and it is **rebuilt every
  // iteration**: a server that grew a tool while this turn was running (the
  // extension layer does exactly that) must be visible in the next round.
  // The model asked for a tool, the tool is there.
  build_tools = [this]() {
  tools_json = agent.tools_->openai_tools(provider_info, &agent.config_->settings, agent.config_);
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
  tools_for_request = [this]() -> const nlohmann::json& {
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
  // What the turn used of its budget.
  // The tokens a subagent pool spent on this turn's behalf. They are this
  // turn's spend: the ceiling has to see them, or a turn could buy itself a
  // hundred model calls through the pool and still look cheap.
  // The tokens this turn spent: the provider's own numbers when it reports
  // them, the local estimate otherwise (the estimate counts the prompt of the
  // largest request plus the generated text).
  tokens_used = [this]() -> long long {
    const long long own = out.usage.present ? out.usage.total_tokens
                                             : (out.context_tokens + out.output_tokens);
    return own + subagent_tokens;
  };
  // 同样的结果连着来：模型在原地打转。判据要**调用和结果都一样**才成立——
  // 同一个命令每次都回来新东西（等构建、等服务起来）是在轮询，不是打转。
  // 阈值是设置（settings.max_identical_outputs，默认 3；0 = 关掉这道闸）；
  // 预算是硬天花板，这道闸是提前止损。
  max_identical_outputs = st.max_identical_outputs;
  // 打转闸是**两段式**的，但**停在哪一轮不变**：同名同参同结果连着来
  // max_identical_outputs 次，这一轮照旧到此为止。新增的是「停之前先提醒
  // 一轮」——内核分不出「在等一个还没变的东西」和「在原地打转」（在它眼里
  // 两者都是同一个调用、同一个结果），只有模型自己分得出，所以先把这个
  // 事实告诉它，让它有机会改做法：等东西就把等待变成看得见的差异（命令里
  // 带上时间/计数），转圈就换个动作。它若照原样再来一次，才算打转。
  //
  // 提醒的那一轮不白跑：模型改做法 ⇒ 这一轮继续；不改 ⇒ 与从前一样停。
  // Per-turn bookkeeping for the tools that hand out pictures
  // (toolkit_load_image, toolkit_memory_image): the collected attachments, the
  // tool each came from, and the budget that keeps one turn from filling the
  // context with pictures.

  // Take the message the user asked to insert **now** and append it as a
  // normal user message. Doing it here (rather than in the HTTP layer) means
  // the adopted message lands in the same context/session/trajectory as
  // everything else, and the model sees it together with all the tool output
  // that happened since the previous round - so the tool calls it decides next
  // already know about it.
  //
  // The messages that wait for this turn to end are NOT taken here: they start
  // a turn of their own once this one is over (the HTTP layer hands them over).
  adopt_queued = [this](int iteration) -> bool {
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

}

void TurnRunner::finalize() {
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
}

}  // namespace tea
