// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// agent_turn_loop.cpp -- one turn's loop: the request, the provider call with
// its 400 handling, the tools, and the repeat gate.

#include "agent_turn_internal.h"

#include <cstdio>
#include <set>
#include <sstream>
#include <string>

#include "command.h"
#include "env.h"
#include "http.h"
#include "log.h"
#include "mem_tune.h"
#include "mcp.h"
#include "tool_diag.h"
#include "tool_schema.h"
#include "trajectory.h"
#include "util.h"
#include "version.h"

namespace tea {

void TurnRunner::loop() {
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
      McpRegistry* registry = agent.tools_->mcp();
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
    iteration_started = now_ms();

    agent.build_context(workspace, *session, model_info, &context, &ctx_stats, options.system_prompt,
                  options.task_context, role, &tail_content, repeat_notice);
    // The notice rides in the trailing block of this very request: from here on
    // the model has been told.
    if (!repeat_notice.empty()) notice_delivered = true;

    // The pressure check has to happen *inside* the turn. A long turn grows
    // the context with every tool result, and a check that only runs before
    // the turn starts is too late: the provider rejects the request and the
    // turn dies with "context window exceeds limit" (verified 2026-10-26: a
    // 23-iteration turn reached 918k of a 1M window and was killed by a 400).
    if (st.enable_compaction && ctx_stats.trigger > 0 &&
        ctx_stats.live_used + ctx_stats.summary_tokens >= ctx_stats.trigger) {
      if (agent.maybe_compact(workspace, session, provider, model, model_info, cancel, emit_all, false,
                        options.system_prompt, options.task_context, role)) {
        // The history was folded: the request has to be built again.
        agent.build_context(workspace, *session, model_info, &context, &ctx_stats, options.system_prompt,
                      options.task_context, role, nullptr, repeat_notice);
      }
    }

    if (!build_request(iteration)) break;
    call_provider(iteration);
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

    run_tools(iteration);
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
    // The iteration's request body, tool outputs and the JSON around them
    // are dead by now: hand the freed heap pages back before the next one.
    memory_release_free();
  }
}

bool TurnRunner::build_request(int iteration) {
  // These are members now, so each iteration starts from a clean request.
  // (`context`/`ctx_stats`/`tail_content` are rebuilt just above, in loop().)
  request = ChatRequest();
  request_stats = RequestStats();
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
    if (agent.config_->lookup_usage_flag_supported(provider, &usage_flag_supported) &&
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
        return false;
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
    request.on_retry = [this](const RetryNotice& notice) {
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

    on_delta = [this](DeltaKind kind, const std::string& text) {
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
  return true;
}

void TurnRunner::call_provider(int iteration) {
  chat = ChatResult();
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
        agent.config_->remember_usage_flag_supported(provider, false);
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
        if (agent.maybe_compact(workspace, session, provider, model, model_info, cancel, emit_all, true,
                          options.system_prompt, options.task_context, role)) {
          agent.build_context(workspace, *session, model_info, &context, &ctx_stats,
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
      agent.config_->remember_reasoning_echo(provider_info->name, echo_reasoning);
      LOG_WARN("llm: provider disagreed about reasoning_content; retrying with echo=",
               echo_reasoning ? "on" : "off");
    }

}

void TurnRunner::run_tools(int iteration) {
  iteration_results.clear();
    // 这一轮工具给出的东西：加入打转判据（见下面「同样的结果」）。声明在这里，
    // 本轮每个工具的结果都落进同一个签名。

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
    run_one_tool(iteration, i);
  }

    // The tool budget ran out: the turn stops here. Every announced call got
    // its answer, so the session stays usable for the next turn.
}

void TurnRunner::run_one_tool(int iteration, std::size_t i) {
  const ToolCall& call = chat.tool_calls[i];

  // The budget of this call, computed before it runs: the UI shows it
  // next to the running tool, so "it has been running for 40 s, and the
  // deadline is 180 s" is answerable while it is still running.
  ToolContext tool_ctx;
  tool_ctx.config = agent.config_;
  tool_ctx.provider = provider_info;
  tool_ctx.model = model_info;
  tool_ctx.workspace = &workspace;
  tool_ctx.session = session;
  tool_ctx.cancel = cancel;
  tool_ctx.web_tool_calls = &web_tool_calls;
  tool_ctx.mcp = agent.tools_->mcp();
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
  tool_ctx.agent = &agent;
  const int timeout_ms = agent.tools_->timeout_ms(call.name, call.arguments, tool_ctx);

  // Re-parse the raw arguments so a malformed payload is reported back to
  // the model instead of silently becoming an empty argument object.
  bool arguments_valid = true;
  nlohmann::json parsed_arguments = call.arguments;
  std::string arguments_error;
  if (!call.raw_arguments.empty()) {
    try {
      parsed_arguments = nlohmann::json::parse(call.raw_arguments);
    } catch (const std::exception& e) {
      arguments_valid = false;
      arguments_error = std::string("error: arguments are not valid JSON (") + e.what() +
                        "). Raw arguments:\n" + truncate_utf8(call.raw_arguments, 2000);
    }
  }

  // The schema of the tool is what the model was shown, so the call is
  // checked against it: a call that does not fit it never runs, and never
  // reaches the approval gate either - there is no point in asking a person
  // to approve a call that cannot work.
  std::vector<SchemaIssue> schema_issues;
  const bool schema_valid =
      arguments_valid && agent.tools_->validate_call(call.name, parsed_arguments, &schema_issues);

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

  // ---- the approval gate: before the action, never after ---------------
  //
  // The rules of this turn are checked here, at the point where the action
  // would actually run. An action that needs a person waits: the request
  // goes out, the turn stays alive, and the tool does not run until the
  // person says yes. A deny, a timeout or a cancelled turn ends the action
  // without running it - the model is told so and the turn goes on.
  bool approval_refused = false;
  bool approval_cancelled = false;
  std::string approval_note;
  if (arguments_valid && schema_valid && !tool_not_allowed && !tool_budget_exhausted &&
      !(cancel && cancel->load()) && options.approval_policy.enforces()) {
    const ApprovalVerdict verdict =
        approval_verdict(options.approval_policy, call.name, parsed_arguments);
    if (verdict.action == ApprovalAction::kDeny) {
      approval_refused = true;
      approval_note = "the action did not run: denied by the approval policy";
      if (!verdict.rule_id.empty()) approval_note += " (rule '" + verdict.rule_id + "')";
      if (!verdict.reason.empty()) approval_note += ": " + verdict.reason;
      LOG_WARN("agent: approval policy denied ", call.name, " (rule ", verdict.rule_id, ")");
    } else if (verdict.action == ApprovalAction::kAsk &&
               (verdict.rule_id.empty() ||
                approval_always_allowed.count(verdict.rule_id) == 0)) {
      ApprovalRequest req;
      req.approval_id = make_id("ap_");
      req.tool = call.name;
      req.arguments = parsed_arguments;
      req.rule_id = verdict.rule_id;
      req.reason = verdict.reason;
      req.timeout_ms = verdict.timeout_ms > 0 ? verdict.timeout_ms : kDefaultApprovalTimeoutMs;

      nlohmann::json ask = nlohmann::json::object();
      ask["type"] = "approval_required";
      ask["id"] = call.id;
      ask["tool_call_id"] = call.id;
      ask["approval_id"] = req.approval_id;
      ask["tool"] = req.tool;
      ask["arguments"] = req.arguments;
      ask["rule_id"] = req.rule_id;
      ask["reason"] = req.reason;
      ask["timeout_ms"] = req.timeout_ms;
      ask["expires_at"] = iso8601_from_unix((now_ms() + req.timeout_ms) / 1000);
      emit(ask);

      ApprovalOutcome outcome = options.approval_gate
          ? options.approval_gate(req)
          : ApprovalOutcome::kDeny;
      if ((outcome == ApprovalOutcome::kAllowOnce || outcome == ApprovalOutcome::kAllowAlways) &&
          cancel && cancel->load()) {
        outcome = ApprovalOutcome::kCancelled;
      }
      if (outcome == ApprovalOutcome::kAllowAlways && !verdict.rule_id.empty()) {
        approval_always_allowed.insert(verdict.rule_id);
      }

      nlohmann::json decided = nlohmann::json::object();
      decided["type"] = "approval_resolved";
      decided["id"] = call.id;
      decided["tool_call_id"] = call.id;
      decided["approval_id"] = req.approval_id;
      decided["tool"] = req.tool;
      decided["rule_id"] = req.rule_id;
      decided["outcome"] = approval_outcome_name(outcome);
      decided["approved"] = outcome == ApprovalOutcome::kAllowOnce ||
                            outcome == ApprovalOutcome::kAllowAlways;
      emit(decided);

      if (outcome == ApprovalOutcome::kCancelled) {
        approval_cancelled = true;
      } else if (outcome != ApprovalOutcome::kAllowOnce &&
                 outcome != ApprovalOutcome::kAllowAlways) {
        approval_refused = true;
        if (outcome == ApprovalOutcome::kTimeout) {
          approval_note = "the action did not run: nobody answered the approval request in time";
        } else {
          approval_note = "the action did not run: denied by the person";
        }
        if (!verdict.rule_id.empty()) approval_note += " (rule '" + verdict.rule_id + "')";
        LOG_WARN("agent: approval for ", call.name, " ended with ",
                 approval_outcome_name(outcome), " - the tool does not run");
      }
    }
  }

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
  if (!arguments_valid) {
    tool_result.ok = false;
    tool_result.output = arguments_error;
  }

  if (tool_budget_exhausted) {
    tool_fail(&tool_result, "budget_exhausted",
              "budget: this turn has used up its tool-call budget (" +
                  std::to_string(budget.max_tool_calls) + " calls); the turn stops here.");
    out.stop_reason = "budget";
    out.budget_used.limit = "tool_calls";
    budget_stopped = true;
    LOG_WARN("agent: the turn reached its tool-call budget (", budget.max_tool_calls,
             ") - the call ", call.name, " does not run");
  } else if (tool_not_allowed) {
    // The caller did not allow this tool. The model is told so (it may
    // pick another one); the tool does not run.
    tool_fail(&tool_result, "tool_not_allowed",
              "this turn may not use the tool '" + call.name +
                  "' (the caller of this turn allowed a different set of tools)");
    LOG_WARN("agent: the turn asked for the tool ", call.name,
             ", which this turn is not allowed to use - it does not run");
  } else if (approval_refused) {
    tool_fail(&tool_result, "approval_denied", approval_note);
  } else if (approval_cancelled) {
    out.cancelled = true;
    tool_result.cancelled = true;
    tool_fail(&tool_result, "cancelled",
              "cancelled by user: the turn was stopped while it waited for approval");
  } else if (arguments_valid && !schema_valid) {
    // The call does not fit the schema of the tool: it does not run, and the
    // model is told exactly which argument was wrong - so its next call is
    // the right one.
    tool_result.ok = false;
    tool_fail(&tool_result, schema_issue_code(schema_issues),
              describe_schema_issues(call.name, schema_issues));
    LOG_WARN("agent: the arguments of ", call.name, " do not fit its schema - the call does not run");
  } else if (arguments_valid && cancel && cancel->load()) {
    // The turn was stopped before this tool ran. The call still needs an
    // answer: a tool call without a result is a request no provider
    // accepts ("invalid params, 400 (2013)" on MiniMax), so an interrupt
    // that skipped the answer would break the session for the next turn.
    out.cancelled = true;
    tool_result.cancelled = true;
    tool_fail(&tool_result, "cancelled",
              "cancelled by user: the turn was interrupted before this tool ran");
  } else if (arguments_valid) {
    tool_result = agent.tools_->execute(call.name, parsed_arguments, tool_ctx);
    ++budget_tool_calls;
  }

  // What the tool spent on model calls of its own (a subagent pool runs
  // turns of its own): it belongs to this turn's budget.
  if (tool_result.meta.is_object() && tool_result.meta.contains("usage") &&
      tool_result.meta["usage"].is_object()) {
    const nlohmann::json& spent = tool_result.meta["usage"];
    subagent_tokens += spent.value("total_tokens", static_cast<long long>(0));
  }

  attach_tool_images(call, &tool_result);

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
  // The diagnosis of a failed call: the code, what happened and what to do
  // about it. A program branches on the code; a reader does not have to
  // parse an English sentence to find out whether trying again makes sense.
  if (tool_result.meta.is_object() && tool_result.meta.contains("error")) {
    result_event["error"] = tool_result.meta["error"];
  }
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

void TurnRunner::attach_tool_images(const ToolCall& call, ToolResult* tool_result) {
  // Images the tool produced: encode once, then hand them to the follow-up
  // user message below. A model without vision keeps the text result but
  // never gets an image it cannot read.
  for (std::size_t k = 0; k < tool_result->images.size(); ++k) {
    const ImageAttachment& att = tool_result->images[k];
    if (tool_images_attached >= kMaxToolImagesPerTurn) {
      tool_result->output +=
          "\n(per-turn image limit reached; this image was not attached. "
          "Look at it in a later turn or downscale/combine the images.)";
      LOG_WARN("agent: per-turn image limit reached (", call.name, ")");
      continue;
    }
    if (!model_info || !model_info->supports_vision) {
      tool_result->output +=
          "\n(the active model does not declare vision support, so the image was not "
          "attached)";
      continue;
    }
    std::string bytes;
    const std::string absolute = workspace.resolve_path(att.path, nullptr);
    if (absolute.empty() || !read_file_binary(absolute, &bytes)) {
      tool_result->output += "\n(cannot read the stored image back; not attached)";
      LOG_WARN("agent: cannot read stored tool image ", att.path);
      continue;
    }
    image_urls[att.path] = "data:" + att.mime + ";base64," + base64_encode(bytes);
    tool_images.push_back(att);
    tool_image_tools.push_back(call.name);
    ++tool_images_attached;
  }
}

}  // namespace tea
