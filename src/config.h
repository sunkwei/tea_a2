// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// config.h -- loads the OpenAI-compatible provider configuration from
// $HOME/.tea_agent/provider.yaml (same schema the existing tea_agent uses),
// optionally refined by $HOME/.tea_agent/tea_agent.yaml.
#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace tea {

/// The exec fence of one turn: which commands it may run.
///
/// The file tools are fenced by the workspace; the command tool was not, so a
/// turn that was given a narrow set of directories could still run a command
/// that touched anything. A caller that drives its own policy (the task
/// queue) can now say what may be run:
///
///     "policy": {"exec": {"allow": ["npm *", "git *"], "deny": ["rm -rf *"]}}
///
/// An empty policy keeps the open semantics: nothing is fenced, nothing
/// breaks.
///
/// It lives here (and not in tools.h) because it is a *policy*: the workspace
/// roles carry one too, and a role must not depend on the tools.
struct ExecPolicy {
  /// The commands that may run. Empty => everything that is not denied.
  std::vector<std::string> allow;
  /// The commands that may not run. Checked first: a denied command is
  /// denied even when it is also allowed.
  std::vector<std::string> deny;
  /// Is there a fence at all?
  bool empty() const { return allow.empty() && deny.empty(); }
};

/// Whether assistant `reasoning_content` is echoed back on the follow-up
/// request. Providers disagree, and both behaviours are fatal if guessed wrong:
/// thinking-mode gateways (vLLM/SGLang/GLM/Kimi/opencode) *require* it, while
/// api.deepseek.com answers 400 if it is present.
enum class ReasoningEcho {
  Auto,   // decide from the endpoint, then learn from the provider's reply
  Keep,   // always echo reasoning_content
  Strip   // never echo it
};

/// The reasoning levels the settings page offers. "auto" means "do not send
/// the field at all": the provider then uses its own default, which is the
/// only safe choice for a gateway that does not know `reasoning_effort`
/// (it answers 400).
///
/// The names are the ones OpenAI uses; gateways that spell them differently
/// (xhigh, max) are accepted as well - the value goes on the wire unchanged,
/// so what the provider understands is what it gets.
extern const char* const kReasoningEfforts[];
extern const int kReasoningEffortCount;

struct ModelInfo {
  std::string name;
  int64_t max_context_tokens = 0;
  int64_t max_output_tokens = 0;
  bool supports_vision = false;
  bool supports_reasoning = false;
  bool supports_tools = true;
  /// How hard the model should think: "auto" (say nothing), "off", "minimal",
  /// "low", "medium", "high", "xhigh", "max".
  std::string reasoning_effort = "auto";
  bool has_temperature = false;
  double temperature = 0.7;
  bool has_top_p = false;
  double top_p = 0.9;
  /// top_k: only a few gateways take it (vLLM, Ollama, some Chinese
  /// gateways). It is kept out of the request unless it was set, because a
  /// gateway that does not know the field answers 400.
  bool has_top_k = false;
  int top_k = 0;
  bool has_frequency_penalty = false;
  double frequency_penalty = 0.0;
  bool has_presence_penalty = false;
  double presence_penalty = 0.0;
  bool has_seed = false;
  int64_t seed = 0;
  std::string note;
  /// Request fields this model needs that the OpenAI schema has no place for.
  /// MiniMax has a few (`thinking`, `reasoning_split`, `service_tier`), and
  /// every gateway is free to invent more. They are sent verbatim in the
  /// request body, so a new provider does not need a new release of tea_a2.
  ///
  /// The provider's own `extra_body` applies to all of its models; a model's
  /// own fields win over the provider's, key by key.
  nlohmann::json extra_body = nlohmann::json::object();
};

struct ProviderInfo {
  std::string name;
  std::string api_url;
  std::string api_key;
  std::string default_model;
  std::string description;
  std::vector<std::string> api_keys;
  std::vector<std::string> models;  // ordered model names
  std::map<std::string, ModelInfo> model_map;

  /// The model a fresh conversation starts with: the FIRST entry of `models:`,
  /// i.e. the order in provider.yaml is the switch. `default_model` is only a
  /// fallback for a provider that declares no model list at all - keeping a
  /// separate "default" knob that silently disagreed with the visible order was
  /// more confusing than useful.
  std::string primary_model() const {
    if (!models.empty()) return models.front();
    return default_model;
  }
  /// Extra request headers sent with every completion call. Values may contain
  /// the placeholder ${session_id}, which is replaced per conversation.
  std::vector<std::pair<std::string, std::string> > headers;
  /// How to treat assistant reasoning_content on the wire.
  ReasoningEcho reasoning_echo = ReasoningEcho::Auto;

  /// Whether to ask for token usage in a streaming response
  /// (`stream_options: {include_usage: true}`). -1 = not declared (inherit the
  /// global `settings.stream_include_usage`), 0 = never, 1 = always.
  ///
  /// Why it matters: OpenAI-compatible gateways only report usage - and with it
  /// the prefix-cache hit count - when that flag is set. MiniMax documents it
  /// as "When streaming, set to true to include token usage in the stream"; with
  /// the flag missing it answers with an empty `usage` object, and the metrics
  /// strip then shows local estimates instead of the provider's numbers.
  int stream_include_usage = -1;
  /// Provider-scoped web tools (DeepSeek-style /v1/tools/{search,fetch}).
  /// These endpoints are not OpenAI-standard, so their presence cannot be
  /// probed safely; the config declares them. Account-level, hence not a
  /// per-model flag. Both default to off: every call is billed per request.
  bool supports_search = false;
  bool supports_fetch = false;
  /// Optional endpoint overrides (path relative to api_url, or a full URL).
  /// Empty => "/v1/tools/search" and "/v1/tools/fetch".
  std::string search_path;
  std::string fetch_path;

  /// The provider exposes a *quota* endpoint: "how much of my subscription is
  /// left" (MiniMax M Plan: a 5-hour window and a weekly window).
  ///
  /// NOT the same thing as `stream_include_usage` above, which asks the
  /// provider to include token counts in a chat response. The two are easy to
  /// confuse, so the names are kept apart on purpose: one is about the
  /// *response*, this one is about a *separate account endpoint*.
  ///
  /// The endpoint is not OpenAI-standard, so support is declared, not probed.
  /// Off by default - a wrong flag would send the key to an endpoint that does
  /// not exist.
  bool supports_usage = false;
  /// Which parser understands the response ("minimax_token_plan"). Empty when
  /// `supports_usage` is off.
  std::string usage_type;
  /// Full URL of the usage endpoint. Empty => the default of `usage_type`
  /// (the M Plan endpoint lives on another host than the chat API, so it cannot
  /// be derived from `api_url`).
  std::string usage_url;
  /// How the key is presented to the usage endpoint:
  ///   "bearer"  (default) Authorization: Bearer <key>
  ///   "api-key" api-key: <key>            (MiMo's Token Plan style)
  ///   "none"    no auth header at all      (endpoints behind a session cookie)
  std::string usage_auth = "bearer";
  /// Extra headers for the usage request only (a session cookie, a routing id,
  /// ...). The provider's own `headers:` are for the chat call and are NOT
  /// replayed here - a usage endpoint is a different service.
  std::vector<std::pair<std::string, std::string> > usage_headers;
  /// For `usage_type: json_fields`: dotted paths into the JSON answer
  /// ("data.remainingPercent", "list.0.used", ...). See src/usage.cpp.
  std::map<std::string, std::string> usage_fields;
  /// The page a HUMAN opens to see the quota - the provider's console, which
  /// usually needs a login the API key cannot stand in for (MiMo's Token Plan
  /// is the example: its credits live in the web console only).
  ///
  /// Independent of `supports_usage`: a provider can have this link without an
  /// API at all, and the UI then offers "open the console" instead of a number.
  std::string usage_console_url;

  /// Request fields every call to this provider carries, on top of the
  /// OpenAI ones - MiniMax's `reasoning_split`, `service_tier`, ... A model's
  /// own `extra_body` wins over these, key by key.
  nlohmann::json extra_body = nlohmann::json::object();

  bool has_key() const { return !api_key.empty(); }
  const ModelInfo* find_model(const std::string& name) const;
};


/// The budget of one turn: the ceilings a turn may not cross.
///
/// 0 means "no limit" for that dimension. The machine settings carry the
/// defaults (see Settings); a caller that drives its own policy - the task
/// queue - may **tighten** them for one turn, never loosen them: the machine
/// says what one turn may cost at most, the caller says how much of that this
/// particular turn gets.
struct TurnBudget {
  /// Model iterations (one model call = one iteration).
  int max_iterations = 0;
  /// Wall clock of the whole turn, in ms.
  int max_wall_ms = 0;
  /// Tool calls of the turn.
  int max_tool_calls = 0;
  /// Tokens of the turn (prompt + completion, summed over the iterations).
  long long max_total_tokens = 0;

  bool any() const {
    return max_iterations > 0 || max_wall_ms > 0 || max_tool_calls > 0 ||
           max_total_tokens > 0;
  }
  /// The tighter of the two: a request may lower a ceiling, never raise it.
  /// A 0 in one of them means "this dimension is not limited there", so the
  /// other one wins.
  TurnBudget tightened_by(const TurnBudget& request) const;
};

/// What a turn used of its budget - and which ceiling stopped it.
struct TurnBudgetUse {
  int iterations = 0;
  int tool_calls = 0;
  long long wall_ms = 0;
  long long total_tokens = 0;
  /// Which ceiling was hit: "iterations", "wall_ms", "tool_calls",
  /// "total_tokens" - or "" when nothing was hit.
  std::string limit;
};

/// The ceilings of a turn, as the API reports them.
nlohmann::json turn_budget_json(const TurnBudget& budget);
/// What a turn used of its budget, as the API reports it.
nlohmann::json turn_budget_use_json(const TurnBudgetUse& used);

struct Settings {
  // ---- the budget of one turn -------------------------------------------
  // A turn is a loop: the model asks for a tool, the tool answers, the model
  // looks at the answer and asks for the next one. It ends when the model
  // answers with text - or when it runs out of budget. The ceilings live
  // here, so "this machine does not spend more than X on one turn" is a fact
  // of the machine and not a promise in a prompt.
  //
  // 0 means "no limit" for that dimension. The iteration ceiling is 300 by
  // default: a turn that is still going after 300 model calls is not working,
  // it is going in circles (the repetition guard catches the *same* output;
  // this catches everything else).
  int max_iterations = 300;
  int max_wall_ms = 0;
  int max_tool_calls = 0;
  long long max_total_tokens = 0;
  /// 同一个工具、同样的参数、**连回来的东西也一样**，连着来几次就当成模型在
  /// 原地打转：这一轮停下，对话里留一句说明。0 = 关掉这道闸（预算仍是硬天花板）。
  /// 结果在变的调用（等构建、等服务起来）不算——那是在等，不是在打转。
  int max_identical_outputs = 3;

  // ---- the subagent pool (toolkit_subagent) ------------------------------
  // A turn can hand one task to a pool of subagents that work in parallel
  // (docs/multi_agent.md §12). These are the machine's ceilings for it.
  /// How many subagents may run at the same time. 0 => the tool is not
  /// offered to the model at all.
  int subagent_pool_size = 4;
  /// One delegation may split into at most this many subtasks.
  int subagent_max_tasks = 6;
  /// Model iterations one subtask may spend (0 => the machine's ceiling).
  int subagent_task_max_iterations = 60;
  /// How much of one subtask's answer is handed to the parent model, in
  /// characters (the rest stays in the subtask's own session).
  int subagent_max_result_chars = 8000;
  int64_t max_tool_output = 131072;
  int64_t max_assistant_content = 131072;
  int keep_turns = 10;
  /// How many lines the catalog of the knowledge pages may take in the
  /// prompt (one line per page). 0 => do not inject the catalog at all.
  /// The pages that matter for this conversation come first; when the
  /// budget is too small the rest is left out **and the model is told how
  /// many pages it did not see**.
  int memory_catalog_lines = 40;
  /// Whether the nightly journal round is switched on (docs/memory-design.md
  /// R1). Off by default: the round is a whole model turn for every workspace
  /// that was used that day, and on a fleet of devices that is a lot of tokens
  /// nobody asked for. Turn it on per machine (tea_agent.yaml's `settings:`),
  /// per workspace (settings.yaml), on the web 设置 page, or with
  /// `PUT /api/workspaces/{id}/journal/nightly {"enabled":true}`.
  bool journal_nightly_enabled = false;
  /// The local hour at which the nightly journal round runs when it is enabled
  /// (docs/memory-design.md R1): the agent is asked to write the day down once,
  /// near the end of the evening. -1 => never. The round is a turn like any
  /// other, so it costs a model call - which is why it is a setting and not a
  /// rule.
  int journal_nightly_hour = 23;
  /// The recent block (docs/memory-design.md R2): how many turns of the OTHER
  /// sessions of this workspace are quoted at the head of the tail block, how
  /// many local days back the window reaches, and how many characters the
  /// block may take. 0 turns (or 0 chars) => the block is not injected at
  /// all. The words are quoted as they were said - a summary would lose the
  /// thing being continued.
  int memory_recent_turns = 4;
  int memory_recent_days = 3;
  int memory_recent_chars = 2000;
  std::string reasoning_effort = "auto";
  double temperature = -1.0;  // < 0 => not set
  double top_p = -1.0;        // < 0 => not set
  /// The rest of the sampling knobs. -1 / 0 => not set, so the field stays
  /// out of the request: a gateway that does not know it answers 400.
  double frequency_penalty = -1.0;
  double presence_penalty = -1.0;
  int top_k = 0;
  int64_t seed = 0;           // 0 => not set
  int64_t max_tokens = 0;     // 0 => provider/model default
  int command_timeout_ms = 180000;
  int http_connect_timeout_ms = 30000;
  int http_read_timeout_ms = 600000;
  /// "auto" | "socket" | "winhttp". Same meaning as `--http-engine`, but
  /// persistable: on a machine where WinHTTP cannot connect, setting
  /// `http_engine: socket` in tea_agent.yaml (or a workspace's settings.yaml)
  /// saves a failing probe. The command line flag still wins.
  std::string http_engine = "auto";
  /// Web tools (toolkit_search / toolkit_fetch) get their own budget. The
  /// 600s read timeout above exists for LLM streaming; reusing it meant one
  /// slow search endpoint could stall a turn for ten minutes, and the request
  /// was not cancellable either.
  int web_tool_connect_timeout_ms = 10000;
  int web_tool_timeout_ms = 60000;
  /// Hard cap on billed web-tool calls per user turn. A model that keeps
  /// retrying would otherwise keep the turn going for a long time, which is
  /// both slow and (the provider bills per call) expensive.
  int web_tool_max_calls_per_turn = 10;
  /// Where the fleet manager lives (the server-side service that keeps the
  /// device inventory and runs the batch jobs). Empty => the `toolkit_fleet`
  /// tool is not advertised at all, so a device that is not part of a fleet
  /// never shows the model a tool it cannot use.
  std::string fleet_url;
  /// Bearer token for that service. Kept next to the URL so one place holds
  /// everything the fleet channel needs.
  std::string fleet_token;
  bool allow_outside_workspace = false;
  /// `--allow-outside-workspace` was given on the command line. Not a YAML key:
  /// it is a floor applied *after* every settings file is layered, so a workspace
  /// settings.yaml cannot quietly take the boundary back from an operator who
  /// asked for it to be lifted. The web UI reports it as `fixed_by_cli`.
  bool force_allow_outside_workspace = false;
  bool stream = true;

  // ---- a busy provider ---------------------------------------------------
  /// A provider that answers "I am busy right now" (HTTP 529, MiniMax's
  /// "整点高峰") says it recovers in 1-5 minutes. Retrying such an answer
  /// after a second is pointless - the request has to wait. These waits are
  /// minutes long and have their own budget, separate from the hiccup
  /// retries.
  int overload_retries = 3;
  /// The first wait after a busy answer; every further one doubles it.
  int overload_backoff_ms = 60000;
  /// The cap for a single wait.
  int overload_max_backoff_ms = 300000;
  /// The cap for all the waits of one request together. 0 => no cap.
  long long overload_max_total_ms = 600000;

  /// Ask for token usage in streaming responses. On by default: without it most
  /// OpenAI-compatible gateways return an empty `usage` object, and the UI has
  /// to fall back to local estimates (no cache hit rate, no real token counts).
  /// A provider that rejects the field is detected at runtime and remembered
  /// (see AppConfig::remember_usage_flag_supported).
  bool stream_include_usage = true;
  bool utf8_console = true;
  std::string shell;  // "cmd" | "powershell" | "bash" | "" => auto
  std::string system_prompt;

  /// The stage profile this workspace works in ("" => no role). The pointer
  /// lives in the workspace's settings.yaml and is read at the start of every
  /// turn, so switching it applies to the next turn. The role itself is a file
  /// under <run_dir>/roles/.
  std::string role;

  // ---- tool output ------------------------------------------------------
  /// Hard cap on retained lines per tool result, applied on top of
  /// max_tool_output. Content-aware filtering runs before this.
  int tool_output_max_lines = 400;

  // ---- context management ----------------------------------------------
  /// Summarise the oldest part of the history instead of dropping it silently.
  bool enable_compaction = true;
  /// Compact when the accumulated history reaches this fraction of the model's
  /// **max context window**. Compacting exactly at the hard boundary would
  /// re-trigger on the very next turn, so the trigger sits well below it:
  /// 0.65 leaves a third of the window for the answer and for the blocks that
  /// are not history.
  double compaction_trigger_ratio = 0.65;
  /// What the history must fit into **after** the compaction, as a fraction of
  /// the same window (the summary counts towards it). A compaction that leaves
  /// 90% of the window full would compact again on the very next turn; 0.10
  /// buys a long stretch of turns before the next one.
  double compaction_target_ratio = 0.10;
  /// Extra verbatim messages kept regardless of the token target.
  int compaction_retries = 1;
  /// Token budget for the generated summary. A thinking model spends the
  /// budget on reasoning_content first, so a small budget produces an answer
  /// with an empty content - and the compaction looks like it failed. 4096 is
  /// enough for the thinking plus a summary; when the model still answers with
  /// reasoning only, the request is repeated with four times the room.
  int64_t compaction_summary_max_tokens = 4096;
  /// Keep at least this many recent messages no matter what.
  int compaction_keep_recent = 4;

  // ---- turn trajectories (the per-turn audit trail) ---------------------
  /// Record one structured trajectory per turn in
  /// `<run_dir>/trajectories/<session_id>.jsonl`. Off writes nothing at all.
  bool enable_trajectory = true;
  /// Cap on one tool output body inside a trajectory step, in bytes.
  int64_t trajectory_step_max_bytes = 8192;
  /// Retention: at most this many turns and this many bytes per session file.
  /// The oldest turns are dropped first.
  int trajectory_max_turns = 200;
  int64_t trajectory_max_bytes = 8 * 1024 * 1024;

  // ---- history retention (the whole run_dir, not one file) ---------------
  // The caps above bound a single trajectory file. They say nothing about
  // fifty sessions - and the session transcripts (which are bigger than the
  // trajectories) had no cap at all. These four settings are what the history
  // cleaner works with; see history_gc.h.
  /// Sessions and trajectories older than this are removed. 0 = keep forever.
  int history_max_age_days = 0;
  /// The run_dir may not grow past this many bytes. 0 = no budget.
  int64_t history_max_bytes = 0;
  /// Data untouched for this long is gzipped instead of deleted. 0 = never.
  int history_compress_after_days = 0;
  /// The cleaner never touches the newest N sessions.
  int history_keep_recent = 5;
};

/// Overlay a `settings:` mapping from a YAML file on top of `settings`.
/// Used for the optional `$TEA_AGENT_HOME/tea_agent.yaml` and for the
/// per-workspace `<run_dir>/settings.yaml`. Returns false with `err` set when
/// the file cannot be read or parsed; `settings` is then left untouched.
bool apply_settings_yaml(Settings* settings, const std::string& yaml_path, std::string* err);

/// The independent search provider: the provider that serves the web tools
/// (toolkit_search / toolkit_fetch) no matter which provider the conversation
/// itself runs on.
///
/// It lives in its own `search:` section of provider.yaml, because the two
/// things are paid for separately and are usually not the same account: the
/// chat can run on a cheap local model while the searches are billed to the
/// DeepSeek account. Declaring the capability on the chat provider instead
/// forces the two to be the same provider - which is exactly what one wants
/// to avoid when the chat provider has no web access at all.
struct SearchProviderConfig {
  /// The section is present.
  bool configured = false;
  /// Name of the provider entry (under `providers:`) that serves the tools.
  std::string provider;
  /// Effective capabilities of that provider. Declared in the `search:`
  /// section, or inherited from the provider entry it names.
  bool supports_search = false;
  bool supports_fetch = false;
  /// Send EVERY web call through the search provider, even when the turn's
  /// own provider could serve the tool. Off (the default) => the turn's own
  /// provider wins and the search provider is the fallback.
  bool always = false;
  /// Endpoint overrides for the web tools. Empty => the provider entry's own
  /// path, else the default /v1/tools/{search,fetch} path.
  std::string search_path;
  std::string fetch_path;
  /// Why the section cannot be used (unknown provider, no api_key, ...).
  /// Empty when it is fine.
  std::string error;
};

/// The speech-to-text service: an OpenAI-compatible
/// `POST /v1/audio/transcriptions` endpoint.
///
/// It is a section of its own, like `search:`, because the transcriber is
/// usually a *different* service from the chat provider: SenseVoiceSmall
/// runs locally (sched/asr_server.py) on the device that holds the
/// microphone, while the conversation runs in the cloud. Coupling them would
/// mean the device needs the chat provider's key just to type a sentence.
struct AsrConfig {
  /// The section is present.
  bool configured = false;
  /// The full transcription endpoint (already resolved from the base url).
  std::string url;
  /// Optional FunASR 2pass websocket server (ws:// or wss://host:port). When
  /// it is reachable the UI streams the microphone into it live: partial
  /// captions while speaking and a corrected sentence at the end.
  std::string funasr_ws;
  /// Optional bearer token, for a gateway that wants one.
  std::string api_key;
  /// The model name to ask for. The local sidecar ignores it; a cloud
  /// gateway needs the right one (e.g. "FunAudioLLM/SenseVoiceSmall").
  std::string model;
  /// How long to wait for the service. A local model answers in under a
  /// second; a cold cloud one may need a while.
  int timeout_ms = 30000;
  /// Why the section cannot be used. Empty when it is fine.
  std::string error;

  /// Something in the section can actually transcribe (an OpenAI-compatible
  /// endpoint and/or a FunASR 2pass websocket server).
  bool usable() const { return configured && (!url.empty() || !funasr_ws.empty()); }
};

/// The text-to-speech service: a websocket that turns text into 16 kHz (or
/// whatever the model speaks) PCM - `sched/tts_server.py`, a sherpa-onnx
/// model behind the small protocol in tts.h.
///
/// A section of its own, like `asr:`: the speaker runs on the machine with
/// the voice model (usually the same box as the microphone), not next to the
/// chat provider.
struct TtsConfig {
  /// The section is present.
  bool configured = false;
  /// The websocket URL of the TTS server (ws:// or wss://).
  std::string ws;
  /// Speaking rate multiplier: 1.0 = the voice model's normal pace.
  double speed = 1.0;
  /// Speaker id for multi-speaker voices; negative => the server's default.
  int sid = -1;
  /// How long to wait for one synthesis.
  int timeout_ms = 30000;
  /// Why the section cannot be used. Empty when it is fine.
  std::string error;

  /// The section names a TTS websocket server.
  bool usable() const { return configured && !ws.empty(); }
};

/// One MCP (Model Context Protocol) server the agent can talk to.
///
/// An MCP server is a separate program: the agent starts it, speaks JSON-RPC
/// over its stdio and calls the tools it offers. Those tools then become part
/// of the agent's own tool set, so a model can drive a Windows desktop (or
/// anything else that speaks MCP) with the same tools it uses for files.
///
/// The declaration lives in `mcp.yaml`, the file next to provider.yaml: the
/// MCP servers are programs the agent starts, not providers and not HTTP
/// services, so they get a file of their own.
struct McpServerConfig {
  /// The name the tools are published under: `mcp__<name>__<tool>`.
  std::string name;
  /// The program to run. Resolved through PATH when it has no slash in it.
  std::string command;
  std::vector<std::string> args;
  /// Extra environment variables for the child process.
  std::map<std::string, std::string> env;
  /// Where the child starts. Empty => the agent's own directory.
  std::string cwd;
  /// A disabled server is kept in the file (so it can be switched off without
  /// deleting it) but is never started and contributes no tools.
  bool enabled = true;
  /// How long one tool call may take before it is given up on.
  int timeout_ms = 60000;
  /// How long the start-up handshake (spawn + initialize) may take.
  int startup_timeout_ms = 20000;
  /// The protocol version to ask for. Empty => the default the client prefers.
  std::string protocol_version;
  /// Why this entry cannot be used (empty when it is fine).
  std::string error;
};

/// The MCP configuration. It lives in its own file (`mcp.yaml`, next to
/// provider.yaml), not in provider.yaml: the MCP servers are not model
/// providers and not HTTP services - they are programs the agent starts.
struct McpConfig {
  /// At least one server is declared.
  bool configured = false;
  /// The whole thing is switched off.
  bool enabled = true;
  std::vector<McpServerConfig> servers;
  /// The file it was read from.
  std::string path;
  /// That file exists.
  bool file_exists = false;
  /// Why it cannot be used. Empty when it is fine.
  std::string error;
};

/// The MQTT control channel (`--mqtt HOST:PORT --mqtt_user ... --mqtt_pass ...
/// --mqtt_name ...`). Off unless all of them are given and valid.
struct MqttSettings {
  bool enabled = false;
  std::string host;
  int port = 1883;
  std::string user;
  std::string password;
  std::string name;         // what the operator typed
  std::string ip;           // the interface IPv4 (a label, not an address)
  std::string mac;          // 12 hex digits, the part that is unique
  std::string client_name;  // "<name>@<ipv4>-<mac>", the topic key
  /// The operator account that may command this device. The broker falls back
  /// to "zonekey" when the name is not an operator account in its database.
  std::string oper_name = "zonekey";
  /// A description of this device for people (any text, Chinese included).
  /// It is only shown in the operator's `mqtt_cli list`: nothing is matched
  /// by it, and it never becomes part of a topic or of a client id.
  std::string show_name;
  /// The tunnel broker the sidecar talks to. Empty means "the MQTT endpoint
  /// above": on the default deployment one a2_broker is both. Set it
  /// explicitly when the MQTT broker is somebody else's (e.g. an EMQX).
  std::string tunnel_broker;
  /// How long a woken tunnel may carry no traffic before the sidecar gives
  /// it up (seconds; 0 = never). Handed to the sidecar as --idle-timeout.
  int idle_timeout = 1800;
};

struct AppConfig {  std::string path;      // provider.yaml that was loaded
  std::string extra_path;  // tea_agent.yaml, if present
  std::string tea_home;  // $HOME/.tea_agent
  std::vector<std::string> provider_order;
  std::map<std::string, ProviderInfo> providers;
  Settings settings;
  std::string active_provider;
  std::string active_model;
  /// The provider and model the queued tasks should use
  /// (`task_model: <provider>+<name>` in provider.yaml). Empty when the
  /// operator did not say.
  std::string task_model;
  std::string task_provider;
  std::string task_model_name;
  /// The independent search provider (the `search:` section of provider.yaml).
  SearchProviderConfig search;
  /// The speech-to-text service (the `asr:` section of provider.yaml).
  AsrConfig asr;
  /// The text-to-speech service (the `tts:` section of provider.yaml).
  TtsConfig tts;
  /// The MCP servers (the `mcp.yaml` file next to provider.yaml).
  McpConfig mcp;
  /// Where that file is: the same directory as provider.yaml.
  std::string mcp_path;
  std::vector<std::string> warnings;
  std::string error;
  bool loaded = false;
  /// True when `load()` failed because the file does not exist (as opposed to
  /// being unreadable or malformed). The server uses this to come up in setup
  /// mode and let the UI upload the file instead of refusing to start.
  bool file_missing = false;
  /// `--allow-outside-workspace` was passed on the command line. This is an
  /// operator decision with security weight, so it acts as a floor: the web UI
  /// may switch the restriction *on*, but never off again while the process runs
  /// with the flag.
  bool cli_allow_outside_workspace = false;
  /// The MQTT control channel (opt-in; see --mqtt in the usage text).
  MqttSettings mqtt;

  bool load(const std::string& config_path, const std::string& tea_home);

  /// (Re)read the MCP configuration from `path` (the `mcp.yaml` next to
  /// provider.yaml). A file that does not exist is not an error - it just
  /// means there are no MCP servers. A file that is broken leaves the old
  /// configuration alone and returns false with `err` set.
  bool reload_mcp(const std::string& path, std::string* err);

  const ProviderInfo* provider(const std::string& name) const;
  const ProviderInfo* active_provider_info() const;
  const ModelInfo* active_model_info() const;

  /// The provider entry the `search:` section names (null when the section is
  /// absent, or names a provider that does not exist).
  const ProviderInfo* search_provider_info() const;

  /// Which provider serves a web-tool call for a turn that runs on
  /// `turn_provider`.
  ///
  /// The turn's own provider wins when it can serve the tool - that is the
  /// cheap, local case, and the behaviour everybody had before. Otherwise the
  /// independent search provider takes over: that is the whole point of the
  /// `search:` section, the conversation can run on a provider that has no web
  /// access at all.
  ///
  /// `out` receives a COPY of the chosen provider with the effective endpoint
  /// paths applied, so the caller does not have to know where the call goes.
  /// `via_search_provider` says whether the `search:` section was used.
  /// False with `err` set when nothing can serve the tool.
  bool resolve_web_tool(const ProviderInfo* turn_provider, bool want_search, ProviderInfo* out,
                         bool* via_search_provider, std::string* err) const;

  /// Choose the active provider/model. Empty arguments keep the current value.
  bool set_active(const std::string& provider, const std::string& model, std::string* err);

  std::string default_system_prompt() const;

  // ---- learned runtime behaviour -----------------------------------------
  // A provider's opinion on reasoning_content can only be discovered by asking
  // it, so the first wrong guess is remembered here for the whole process.
  bool lookup_reasoning_echo(const std::string& provider_name, bool* out) const;
  void remember_reasoning_echo(const std::string& provider_name, bool keep);

  // Same idea for `stream_options.include_usage`: a gateway that does not know
  // the field answers 400, and we then stop sending it (for that provider, for
  // the rest of the process) instead of failing every turn.
  bool lookup_usage_flag_supported(const std::string& provider_name, bool* out) const;
  void remember_usage_flag_supported(const std::string& provider_name, bool supported);

 private:
  mutable std::mutex reasoning_mu_;
  std::map<std::string, bool> reasoning_echo_learned_;
  std::map<std::string, bool> usage_flag_learned_;
};

}  // namespace tea
