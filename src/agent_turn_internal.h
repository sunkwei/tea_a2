// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// agent_turn_internal.h -- what the phases of one turn share.
//
// run_turn used to be one 1470-line function. Its phases now live in TurnRunner
// (a friend of Agent), and this header is what they share: the constants, the
// file-local helpers (moved to agent_turn_util.cpp so both phase files can use
// them) and the state of one turn.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent.h"
#include "config.h"
#include "llm.h"
#include "message.h"
#include "trajectory.h"
#include "workspace.h"

namespace tea {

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

std::string iteration_signature(const ChatResult& chat);
std::string describe_iteration(const ChatResult& chat);
std::string build_repeat_notice(int count, int remaining, const std::string& detail);
std::string result_fingerprint(const std::string& text);
void accumulate_usage(ChatUsage* total, const ChatUsage& part);
nlohmann::json usage_json(const ChatUsage& usage);
long long estimate_tool_call_tokens(const std::vector<ToolCall>& calls);
long long effective_generation_ms(const ChatResult& chat);
nlohmann::json metrics_json(long long max_context_tokens, long long context_tokens, long long output_tokens, long long ttft_ms, long long generation_ms, bool estimated, long long elapsed_ms);
bool rejects_stream_options(const std::string& message);
bool looks_like_context_overflow(const std::string& lowered);
void make_tool_call_ids_unique(const Session* session, std::vector<ToolCall>* calls);
int close_dangling_tool_calls(Session* session, std::vector<std::pair<std::string, std::string> >* filled_out);
bool tool_allowed_by(const std::vector<std::string>& allow, const std::string& name);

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

/// One turn, from the first request to the done event. The fields are the
/// locals run_turn used to keep: the phases below read and write them instead
/// of passing twenty arguments around.
struct TurnRunner {
  TurnRunner(Agent& agent, Workspace& workspace, Session* session, const std::string& user_text,
             const std::vector<ImageAttachment>& images, const TurnOptions& options,
             const EventEmitter& emit, std::atomic<bool>* cancel);

  TurnResult run();

 private:
  bool prepare();
  void start();
  void prepare_tools();
  void loop();
  bool build_request(int iteration);
  void call_provider(int iteration);
  void run_tools(int iteration);
  void run_one_tool(int iteration, std::size_t i);
  void attach_tool_images(const ToolCall& call, ToolResult* tool_result);
  void finalize();

  Agent& agent;
  Workspace& workspace;
  Session* session;
  const std::string& user_text;
  const std::vector<ImageAttachment>& images;
  const TurnOptions& options;
  const EventEmitter& emit;
  std::atomic<bool>* cancel;
  const Settings& st;

  TurnResult out;
  int64_t started = 0;
  const Role* role = nullptr;
  std::string provider;
  std::string model;
  const ProviderInfo* provider_info = nullptr;
  const ModelInfo* model_info = nullptr;
  TurnBudget budget;
  long long budget_deadline_ms = 0;
  bool echo_reasoning = false;
  Message user_message;
  bool is_vision_model = false;
  int turn_number = 0;
  std::map<std::string, std::string> image_urls;
  TrajectoryRecorder trajectory;
  EventEmitter emit_user;
  std::function<void(const nlohmann::json&)> emit_all;
  int web_tool_calls = 0;
  nlohmann::json tools_json;
  std::function<void()> build_tools;
  std::function<const nlohmann::json&()> tools_for_request;
  std::function<long long()> tokens_used;
  std::function<bool(int)> adopt_queued;
  bool finished = false;
  int budget_tool_calls = 0;
  bool budget_stopped = false;
  /// The approval rules a person allowed for the rest of this turn ("always
  /// allow"): the next call the rule covers does not ask again.
  std::set<std::string> approval_always_allowed;
  long long subagent_tokens = 0;
  int max_identical_outputs = 0;
  std::string last_signature;
  std::string last_results;
  int identical_run = 0;
  bool streak_warned = false;
  bool notice_delivered = false;
  std::string repeat_notice;
  std::vector<ImageAttachment> tool_images;
  std::vector<std::string> tool_image_tools;
  std::size_t tool_images_attached = 0;
  std::vector<Message> context;
  ContextStats ctx_stats;
  std::string tail_content;
  std::string iteration_results;
  DeltaCallback on_delta;
  ChatRequest request;
  RequestStats request_stats;
  ChatResult chat;
  int64_t iteration_started = 0;
};

}  // namespace tea
