// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "config.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>

#include "asr.h"
#include "log.h"
#include "usage.h"
#include "util.h"

namespace tea {

/// The reasoning levels tea_a2 offers. "auto" is the first one and means
/// "do not send `reasoning_effort` at all" - the provider then decides, and
/// a gateway that does not know the field never sees it.
///
/// "none" and "off" both mean "do not think", but they are not the same
/// spelling: a gateway picks one. Measured against the gateways we know
/// (2026-12-08): DeepSeek wants "none" and answers 400 to "off"
/// ("unknown variant `off`, expected one of `none`, `minimal`, `low`,
/// `medium`, `high`, `xhigh`, `ultra`, `max`"); Xiaomi's MiMo answers 400 to
/// "off" as well. So "none" is the spelling that works - but some models
/// refuse it too (MiniMax's M3.1/M4 answer 400: "requires adaptive
/// thinking"), and for those no spelling of this field turns thinking off.
/// The value goes on the wire as it is (the caller knows their gateway,
/// tea_a2 does not).
///
/// "ultra" is DeepSeek's own level (above "xhigh"); it is not part of the
/// OpenAI set, so it used to be missing from this list even though the
/// gateway accepted it.
const char* const kReasoningEfforts[] = {
    "auto", "none", "off", "minimal", "low", "medium", "high", "xhigh",
    "ultra", "max"};
const int kReasoningEffortCount =
    static_cast<int>(sizeof(kReasoningEfforts) / sizeof(kReasoningEfforts[0]));

namespace {

std::string ystr(const YAML::Node& node, const std::string& key, const std::string& def = "") {
  if (!node || !node.IsMap()) return def;
  const YAML::Node v = node[key];
  if (!v || !v.IsScalar()) return def;
  try {
    return v.as<std::string>();
  } catch (const std::exception&) {
    return def;
  }
}

bool ybool(const YAML::Node& node, const std::string& key, bool def) {
  if (!node || !node.IsMap()) return def;
  const YAML::Node v = node[key];
  if (!v || !v.IsScalar()) return def;
  try {
    return v.as<bool>();
  } catch (const std::exception&) {
    const std::string s = to_lower(trim(v.as<std::string>()));
    if (s == "true" || s == "yes" || s == "on" || s == "1") return true;
    if (s == "false" || s == "no" || s == "off" || s == "0") return false;
    return def;
  }
}

bool yhas(const YAML::Node& node, const std::string& key) {
  if (!node || !node.IsMap()) return false;
  const YAML::Node v = node[key];
  return static_cast<bool>(v) && v.IsDefined() && !v.IsNull();
}

int64_t yint(const YAML::Node& node, const std::string& key, int64_t def) {
  if (!yhas(node, key)) return def;
  const YAML::Node v = node[key];
  if (!v.IsScalar()) return def;
  try {
    return v.as<int64_t>();
  } catch (const std::exception&) {
    try {
      return static_cast<int64_t>(v.as<double>());
    } catch (const std::exception&) {
      return def;
    }
  }
}

double ydouble(const YAML::Node& node, const std::string& key, double def) {
  if (!yhas(node, key)) return def;
  const YAML::Node v = node[key];
  if (!v.IsScalar()) return def;
  try {
    return v.as<double>();
  } catch (const std::exception&) {
    return def;
  }
}

/// Read one MCP server declaration. Shared by the two shapes of the servers
/// section (a mapping keyed by name and a list of entries).
void parse_mcp_server_spec(const YAML::Node& spec, McpServerConfig* out,
                            std::vector<std::string>* warnings) {
  if (!spec || !spec.IsMap()) {
    out->error = "an MCP server entry is not a mapping";
    if (warnings) warnings->push_back(out->error);
    return;
  }
  out->command = trim(ystr(spec, "command"));
  if (out->command.empty()) out->command = trim(ystr(spec, "cmd"));
  out->cwd = trim(ystr(spec, "cwd"));
  out->enabled = ybool(spec, "enabled", true);
  out->timeout_ms = static_cast<int>(yint(spec, "timeout_ms", out->timeout_ms));
  out->startup_timeout_ms =
      static_cast<int>(yint(spec, "startup_timeout_ms", out->startup_timeout_ms));
  out->protocol_version = trim(ystr(spec, "protocol_version"));
  if (out->timeout_ms < 1000) out->timeout_ms = 1000;
  if (out->timeout_ms > 600000) out->timeout_ms = 600000;
  if (out->startup_timeout_ms < 1000) out->startup_timeout_ms = 1000;
  if (out->startup_timeout_ms > 300000) out->startup_timeout_ms = 300000;

  const YAML::Node args_node = spec["args"];
  if (args_node && args_node.IsSequence()) {
    for (std::size_t i = 0; i < args_node.size(); ++i) {
      const YAML::Node a = args_node[i];
      if (!a.IsScalar()) continue;
      try {
        out->args.push_back(a.as<std::string>());
      } catch (const std::exception&) {
        // A non-scalar argument cannot be passed to a program; skip it.
      }
    }
  } else if (args_node && args_node.IsScalar()) {
    // A single string is split on whitespace, which is what people write
    // when they copy a command line.
    const std::string line = trim(args_node.as<std::string>());
    if (!line.empty()) {
      std::string current;
      for (std::size_t i = 0; i <= line.size(); ++i) {
        const char c = i < line.size() ? line[i] : ' ';
        if (c == ' ' || c == '\t') {
          if (!current.empty()) {
            out->args.push_back(current);
            current.clear();
          }
        } else {
          current.push_back(c);
        }
      }
    }
  }

  const YAML::Node env_node = spec["env"];
  if (env_node && env_node.IsMap()) {
    for (YAML::const_iterator it = env_node.begin(); it != env_node.end(); ++it) {
      const YAML::Node key_node = it->first;
      const YAML::Node v = it->second;
      if (!key_node.IsScalar() || !v.IsScalar()) continue;
      try {
        out->env[key_node.as<std::string>()] = v.as<std::string>();
      } catch (const std::exception&) {
        // A variable we cannot read is simply not passed on.
      }
    }
  }

  if (out->command.empty()) {
    out->error = "the MCP server '" + out->name + "' has no 'command:' to run";
    if (warnings) warnings->push_back(out->error);
  }
}

/// YAML -> JSON, for the fields a provider needs that the OpenAI schema has
/// no place for (`extra_body:`).
///
/// The scalars are resolved by hand: yaml-cpp would read "off" as a boolean
/// (YAML 1.1) and "yes" as one too, which is not what a config author means
/// when they write `service_tier: off`.
nlohmann::json yaml_to_json(const YAML::Node& node) {
  if (!node || node.IsNull()) return nlohmann::json();
  if (node.IsMap()) {
    nlohmann::json out = nlohmann::json::object();
    for (auto it = node.begin(); it != node.end(); ++it) {
      std::string key;
      try {
        key = it->first.as<std::string>();
      } catch (const std::exception&) {
        continue;
      }
      out[key] = yaml_to_json(it->second);
    }
    return out;
  }
  if (node.IsSequence()) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& item : node) out.push_back(yaml_to_json(item));
    return out;
  }
  const std::string text = node.Scalar();
  if (text == "true" || text == "True" || text == "TRUE") return true;
  if (text == "false" || text == "False" || text == "FALSE") return false;
  if (text == "null" || text == "~" || text.empty()) return nlohmann::json();
  try {
    std::size_t pos = 0;
    const long long value = std::stoll(text, &pos);
    if (pos == text.size()) return value;
  } catch (const std::exception&) {
  }
  try {
    std::size_t pos = 0;
    const double value = std::stod(text, &pos);
    if (pos == text.size()) return value;
  } catch (const std::exception&) {
  }
  return text;
}

/// Read the servers out of an MCP document (the mcp.yaml file).
///
/// The document's top level is the configuration itself:
///
///   servers:
///     uiautomation:
///       command: uiautomation-mcp
///
/// A `mcp:` wrapper is accepted as well, so a block copied out of an old
/// provider.yaml still works.
void parse_mcp_document(const YAML::Node& root, McpConfig* out,
                         std::vector<std::string>* warnings) {
  if (!root || !root.IsMap()) {
    out->error = "the MCP configuration is not a YAML mapping";
    if (warnings) warnings->push_back(out->error);
    return;
  }
  const YAML::Node body = (root["mcp"] && root["mcp"].IsMap()) ? root["mcp"] : root;
  out->enabled = ybool(body, "enabled", true);
  const YAML::Node servers_node = body["servers"];
  if (!servers_node || (!servers_node.IsMap() && !servers_node.IsSequence())) {
    if (out->configured) {
      out->error = "the MCP configuration needs a 'servers:' mapping or list";
      if (warnings) warnings->push_back(out->error);
    }
    return;
  }
  out->configured = true;
  if (servers_node.IsMap()) {
    for (YAML::const_iterator it = servers_node.begin(); it != servers_node.end(); ++it) {
      const YAML::Node name_node = it->first;
      const YAML::Node spec = it->second;
      McpServerConfig server;
      if (name_node.IsScalar()) {
        try {
          server.name = name_node.as<std::string>();
        } catch (const std::exception&) {
        }
      }
      parse_mcp_server_spec(spec, &server, warnings);
      if (server.name.empty()) {
        const std::string msg =
            "an entry of the MCP server list has no name; it cannot be addressed";
        server.error = msg;
        if (warnings) warnings->push_back(msg);
      }
      out->servers.push_back(server);
    }
  } else {
    for (std::size_t i = 0; i < servers_node.size(); ++i) {
      const YAML::Node spec = servers_node[i];
      McpServerConfig server;
      server.name = trim(ystr(spec, "name"));
      parse_mcp_server_spec(spec, &server, warnings);
      if (server.name.empty()) {
        const std::string msg =
            "an entry of the MCP server list has no 'name:'; it cannot be addressed";
        server.error = msg;
        if (warnings) warnings->push_back(msg);
      }
      out->servers.push_back(server);
    }
  }
}


/// Read only the budget keys of a `settings:` block. Used for the
/// `settings:` block of provider.yaml, where the rest of the settings are not
/// read any more but the ceiling of a turn still is.
void apply_budget_settings(Settings* s, const YAML::Node& node) {
  if (!s || !node || !node.IsMap()) return;
  if (yhas(node, "max_iterations"))
    s->max_iterations = static_cast<int>(yint(node, "max_iterations", s->max_iterations));
  if (yhas(node, "max_wall_ms"))
    s->max_wall_ms = static_cast<int>(yint(node, "max_wall_ms", s->max_wall_ms));
  if (yhas(node, "max_tool_calls"))
    s->max_tool_calls = static_cast<int>(yint(node, "max_tool_calls", s->max_tool_calls));
  if (yhas(node, "max_total_tokens"))
    s->max_total_tokens = yint(node, "max_total_tokens", s->max_total_tokens);
  if (s->max_iterations < 0) s->max_iterations = 0;
  if (s->max_wall_ms < 0) s->max_wall_ms = 0;
  if (s->max_tool_calls < 0) s->max_tool_calls = 0;
  if (s->max_total_tokens < 0) s->max_total_tokens = 0;
}

void apply_settings(Settings& s, const YAML::Node& node,
                   std::vector<std::string>* warnings) {
  if (!node || !node.IsMap()) return;
  if (yhas(node, "max_iterations"))
    s.max_iterations = static_cast<int>(yint(node, "max_iterations", s.max_iterations));
  if (yhas(node, "max_wall_ms")) s.max_wall_ms = static_cast<int>(yint(node, "max_wall_ms", s.max_wall_ms));
  if (yhas(node, "max_tool_calls"))
    s.max_tool_calls = static_cast<int>(yint(node, "max_tool_calls", s.max_tool_calls));
  if (yhas(node, "max_total_tokens"))
    s.max_total_tokens = yint(node, "max_total_tokens", s.max_total_tokens);
  if (yhas(node, "max_identical_outputs"))
    s.max_identical_outputs =
        static_cast<int>(yint(node, "max_identical_outputs", s.max_identical_outputs));
  if (yhas(node, "subagent_pool_size"))
    s.subagent_pool_size = static_cast<int>(yint(node, "subagent_pool_size", s.subagent_pool_size));
  if (yhas(node, "subagent_max_tasks"))
    s.subagent_max_tasks = static_cast<int>(yint(node, "subagent_max_tasks", s.subagent_max_tasks));
  if (yhas(node, "subagent_task_max_iterations"))
    s.subagent_task_max_iterations = static_cast<int>(
        yint(node, "subagent_task_max_iterations", s.subagent_task_max_iterations));
  if (yhas(node, "subagent_max_result_chars"))
    s.subagent_max_result_chars = static_cast<int>(
        yint(node, "subagent_max_result_chars", s.subagent_max_result_chars));
  if (yhas(node, "max_tool_output")) s.max_tool_output = yint(node, "max_tool_output", s.max_tool_output);
  if (yhas(node, "max_assistant_content"))
    s.max_assistant_content = yint(node, "max_assistant_content", s.max_assistant_content);
  if (yhas(node, "keep_turns")) s.keep_turns = static_cast<int>(yint(node, "keep_turns", s.keep_turns));
  if (yhas(node, "memory_catalog_lines"))
    s.memory_catalog_lines = static_cast<int>(yint(node, "memory_catalog_lines", s.memory_catalog_lines));
  if (yhas(node, "journal_nightly_enabled"))
    s.journal_nightly_enabled = ybool(node, "journal_nightly_enabled", s.journal_nightly_enabled);
  if (yhas(node, "journal_nightly_hour"))
    s.journal_nightly_hour = static_cast<int>(yint(node, "journal_nightly_hour", s.journal_nightly_hour));
  if (yhas(node, "memory_recent_turns"))
    s.memory_recent_turns =
        static_cast<int>(yint(node, "memory_recent_turns", s.memory_recent_turns));
  if (yhas(node, "memory_recent_days"))
    s.memory_recent_days =
        static_cast<int>(yint(node, "memory_recent_days", s.memory_recent_days));
  if (yhas(node, "memory_recent_chars"))
    s.memory_recent_chars =
        static_cast<int>(yint(node, "memory_recent_chars", s.memory_recent_chars));
  if (yhas(node, "reasoning_effort")) s.reasoning_effort = trim(ystr(node, "reasoning_effort", s.reasoning_effort));
  if (yhas(node, "temperature")) s.temperature = ydouble(node, "temperature", s.temperature);
  if (yhas(node, "top_p")) s.top_p = ydouble(node, "top_p", s.top_p);
  if (yhas(node, "frequency_penalty"))
    s.frequency_penalty = ydouble(node, "frequency_penalty", s.frequency_penalty);
  if (yhas(node, "presence_penalty"))
    s.presence_penalty = ydouble(node, "presence_penalty", s.presence_penalty);
  if (yhas(node, "top_k")) s.top_k = static_cast<int>(yint(node, "top_k", s.top_k));
  if (yhas(node, "seed")) s.seed = yint(node, "seed", s.seed);
  if (yhas(node, "max_tokens")) s.max_tokens = yint(node, "max_tokens", s.max_tokens);
  if (yhas(node, "http_engine")) s.http_engine = trim(ystr(node, "http_engine", s.http_engine));
  if (yhas(node, "command_timeout_ms"))
    s.command_timeout_ms = static_cast<int>(yint(node, "command_timeout_ms", s.command_timeout_ms));
  if (yhas(node, "http_connect_timeout_ms"))
    s.http_connect_timeout_ms = static_cast<int>(yint(node, "http_connect_timeout_ms", s.http_connect_timeout_ms));
  if (yhas(node, "http_read_timeout_ms"))
    s.http_read_timeout_ms = static_cast<int>(yint(node, "http_read_timeout_ms", s.http_read_timeout_ms));
  if (yhas(node, "web_tool_connect_timeout_ms"))
    s.web_tool_connect_timeout_ms =
        static_cast<int>(yint(node, "web_tool_connect_timeout_ms", s.web_tool_connect_timeout_ms));
  if (yhas(node, "web_tool_timeout_ms"))
    s.web_tool_timeout_ms =
        static_cast<int>(yint(node, "web_tool_timeout_ms", s.web_tool_timeout_ms));
  if (yhas(node, "web_tool_max_calls_per_turn"))
    s.web_tool_max_calls_per_turn =
        static_cast<int>(yint(node, "web_tool_max_calls_per_turn", s.web_tool_max_calls_per_turn));
  if (yhas(node, "fleet_url")) s.fleet_url = trim(ystr(node, "fleet_url", s.fleet_url));
  if (yhas(node, "fleet_token")) s.fleet_token = trim(ystr(node, "fleet_token", s.fleet_token));
  if (yhas(node, "allow_outside_workspace"))
    s.allow_outside_workspace = ybool(node, "allow_outside_workspace", s.allow_outside_workspace);
  if (yhas(node, "stream")) s.stream = ybool(node, "stream", s.stream);
  if (yhas(node, "overload_retries"))
    s.overload_retries = static_cast<int>(yint(node, "overload_retries", s.overload_retries));
  if (yhas(node, "overload_backoff_ms"))
    s.overload_backoff_ms =
        static_cast<int>(yint(node, "overload_backoff_ms", s.overload_backoff_ms));
  if (yhas(node, "overload_max_backoff_ms"))
    s.overload_max_backoff_ms =
        static_cast<int>(yint(node, "overload_max_backoff_ms", s.overload_max_backoff_ms));
  if (yhas(node, "overload_max_total_ms"))
    s.overload_max_total_ms = yint(node, "overload_max_total_ms", s.overload_max_total_ms);
  if (yhas(node, "stream_include_usage"))
    s.stream_include_usage = ybool(node, "stream_include_usage", s.stream_include_usage);
  if (yhas(node, "utf8_console")) s.utf8_console = ybool(node, "utf8_console", s.utf8_console);
  if (yhas(node, "shell")) s.shell = trim(ystr(node, "shell", s.shell));
  if (yhas(node, "system_prompt")) s.system_prompt = ystr(node, "system_prompt", s.system_prompt);
  if (yhas(node, "role")) s.role = trim(ystr(node, "role", s.role));
  if (yhas(node, "tool_output_max_lines"))
    s.tool_output_max_lines = static_cast<int>(yint(node, "tool_output_max_lines", s.tool_output_max_lines));
  if (yhas(node, "enable_compaction"))
    s.enable_compaction = ybool(node, "enable_compaction", s.enable_compaction);
  if (yhas(node, "compaction_summary_max_tokens"))
    s.compaction_summary_max_tokens =
        yint(node, "compaction_summary_max_tokens", s.compaction_summary_max_tokens);
  if (yhas(node, "compaction_trigger_ratio"))
    s.compaction_trigger_ratio = ydouble(node, "compaction_trigger_ratio", s.compaction_trigger_ratio);
  if (yhas(node, "compaction_target_ratio"))
    s.compaction_target_ratio = ydouble(node, "compaction_target_ratio", s.compaction_target_ratio);
  if (yhas(node, "compaction_retries"))
    s.compaction_retries = static_cast<int>(yint(node, "compaction_retries", s.compaction_retries));
  if (yhas(node, "compaction_keep_recent"))
    s.compaction_keep_recent =
        static_cast<int>(yint(node, "compaction_keep_recent", s.compaction_keep_recent));
  if (yhas(node, "enable_trajectory"))
    s.enable_trajectory = ybool(node, "enable_trajectory", s.enable_trajectory);
  if (yhas(node, "trajectory_step_max_bytes"))
    s.trajectory_step_max_bytes =
        yint(node, "trajectory_step_max_bytes", s.trajectory_step_max_bytes);
  if (yhas(node, "trajectory_max_turns"))
    s.trajectory_max_turns =
        static_cast<int>(yint(node, "trajectory_max_turns", s.trajectory_max_turns));
  if (yhas(node, "trajectory_max_bytes"))
    s.trajectory_max_bytes = yint(node, "trajectory_max_bytes", s.trajectory_max_bytes);
  if (yhas(node, "history_max_age_days"))
    s.history_max_age_days = static_cast<int>(yint(node, "history_max_age_days", s.history_max_age_days));
  if (yhas(node, "history_max_bytes"))
    s.history_max_bytes = yint(node, "history_max_bytes", s.history_max_bytes);
  if (yhas(node, "history_compress_after_days"))
    s.history_compress_after_days =
        static_cast<int>(yint(node, "history_compress_after_days", s.history_compress_after_days));
  if (yhas(node, "history_keep_recent"))
    s.history_keep_recent =
        static_cast<int>(yint(node, "history_keep_recent", s.history_keep_recent));
  if (s.keep_turns < 0) s.keep_turns = 0;
  // A negative budget is nonsense; 0 means "no limit" for that dimension.
  if (s.max_iterations < 0) s.max_iterations = 0;
  if (s.max_wall_ms < 0) s.max_wall_ms = 0;
  if (s.max_tool_calls < 0) s.max_tool_calls = 0;
  if (s.max_total_tokens < 0) s.max_total_tokens = 0;
  // The repetition guard: 0 = off, 1 = the first repeat stops the turn.
  if (s.max_identical_outputs < 0) s.max_identical_outputs = 0;
  if (s.subagent_pool_size < 0) s.subagent_pool_size = 0;
  if (s.subagent_max_tasks < 1) s.subagent_max_tasks = 1;
  if (s.subagent_task_max_iterations < 0) s.subagent_task_max_iterations = 0;
  if (s.subagent_max_result_chars < 200) s.subagent_max_result_chars = 200;
  if (s.trajectory_step_max_bytes < 0) s.trajectory_step_max_bytes = 0;
  if (s.trajectory_step_max_bytes > 1024 * 1024) s.trajectory_step_max_bytes = 1024 * 1024;
  if (s.trajectory_max_turns < 1) s.trajectory_max_turns = 1;
  if (s.trajectory_max_bytes < 1024) s.trajectory_max_bytes = 1024;
  if (s.history_max_age_days < 0) s.history_max_age_days = 0;
  if (s.history_max_bytes < 0) s.history_max_bytes = 0;
  if (s.history_compress_after_days < 0) s.history_compress_after_days = 0;
  if (s.history_keep_recent < 0) s.history_keep_recent = 0;
  if (s.compaction_trigger_ratio < 0.3) s.compaction_trigger_ratio = 0.3;
  if (s.compaction_trigger_ratio > 0.95) s.compaction_trigger_ratio = 0.95;
  if (s.compaction_target_ratio < 0.02) s.compaction_target_ratio = 0.02;
  if (s.compaction_target_ratio >= s.compaction_trigger_ratio)
    s.compaction_target_ratio = s.compaction_trigger_ratio / 2;
  if (s.compaction_retries < 0) s.compaction_retries = 0;
  if (s.command_timeout_ms < 1000) s.command_timeout_ms = 1000;
  if (s.web_tool_connect_timeout_ms < 1000) s.web_tool_connect_timeout_ms = 1000;
  if (s.web_tool_timeout_ms < 1000) s.web_tool_timeout_ms = 1000;
  if (s.web_tool_timeout_ms > 600000) s.web_tool_timeout_ms = 600000;
  if (s.web_tool_max_calls_per_turn < 1) s.web_tool_max_calls_per_turn = 1;
  if (s.overload_retries < 0) s.overload_retries = 0;
  if (s.overload_retries > 20) s.overload_retries = 20;
  if (s.overload_backoff_ms < 0) s.overload_backoff_ms = 0;
  if (s.overload_max_backoff_ms < 0) s.overload_max_backoff_ms = 0;
  if (s.overload_max_total_ms < 0) s.overload_max_total_ms = 0;
}

}  // namespace

nlohmann::json turn_budget_json(const TurnBudget& budget) {
  nlohmann::json j = nlohmann::json::object();
  j["max_iterations"] = budget.max_iterations;
  j["max_wall_ms"] = budget.max_wall_ms;
  j["max_tool_calls"] = budget.max_tool_calls;
  j["max_total_tokens"] = budget.max_total_tokens;
  return j;
}

nlohmann::json turn_budget_use_json(const TurnBudgetUse& used) {
  nlohmann::json j = nlohmann::json::object();
  j["iterations"] = used.iterations;
  j["tool_calls"] = used.tool_calls;
  j["wall_ms"] = used.wall_ms;
  j["total_tokens"] = used.total_tokens;
  j["limit"] = used.limit;
  return j;
}

TurnBudget TurnBudget::tightened_by(const TurnBudget& request) const {
  TurnBudget out;
  // A request may lower a ceiling, never raise it: the machine says what one
  // turn may cost at most, the caller says how much of that this turn gets.
  out.max_iterations = request.max_iterations > 0
                           ? (max_iterations > 0 ? std::min(request.max_iterations, max_iterations)
                                                 : request.max_iterations)
                           : max_iterations;
  out.max_wall_ms = request.max_wall_ms > 0
                        ? (max_wall_ms > 0 ? std::min(request.max_wall_ms, max_wall_ms)
                                            : request.max_wall_ms)
                        : max_wall_ms;
  out.max_tool_calls = request.max_tool_calls > 0
                           ? (max_tool_calls > 0
                                  ? std::min(request.max_tool_calls, max_tool_calls)
                                  : request.max_tool_calls)
                           : max_tool_calls;
  out.max_total_tokens = request.max_total_tokens > 0
                             ? (max_total_tokens > 0
                                    ? std::min(request.max_total_tokens, max_total_tokens)
                                    : request.max_total_tokens)
                             : max_total_tokens;
  return out;
}

bool apply_settings_yaml(Settings* settings, const std::string& yaml_path, std::string* err) {
  if (!settings) return false;
  if (!path_exists(yaml_path)) {
    if (err) *err = "not found: " + yaml_path;
    return false;
  }
  YAML::Node root;
  try {
    root = YAML::LoadFile(yaml_path);
  } catch (const std::exception& e) {
    if (err) *err = std::string("cannot parse ") + yaml_path + ": " + e.what();
    return false;
  }
  if (!root || !root.IsMap()) {
    if (err) *err = "not a YAML mapping: " + yaml_path;
    return false;
  }
  // Accept both a nested `settings:` block (same shape as tea_agent.yaml) and a
  // flat file whose keys are the settings themselves.
  const YAML::Node block = root["settings"] ? root["settings"] : root;
  apply_settings(*settings, block, nullptr);
  return true;
}

const ModelInfo* ProviderInfo::find_model(const std::string& n) const {
  auto it = model_map.find(n);
  return it == model_map.end() ? nullptr : &it->second;
}

bool AppConfig::load(const std::string& config_path, const std::string& tea_home_in) {
  tea_home = tea_home_in.empty() ? tea_home_dir() : tea_home_in;
  path = config_path.empty() ? path_join(tea_home, "provider.yaml") : config_path;
  warnings.clear();
  error.clear();
  providers.clear();
  provider_order.clear();
  search = SearchProviderConfig();
  asr = AsrConfig();
  tts = TtsConfig();
  mcp = McpConfig();
  loaded = false;
  file_missing = false;

  if (!path_exists(path)) {
    error = "provider config not found: " + path;
    file_missing = true;
    return false;
  }

  YAML::Node root;
  try {
    root = YAML::LoadFile(path);
  } catch (const std::exception& e) {
    error = std::string("failed to parse ") + path + ": " + e.what();
    return false;
  }
  if (!root || !root.IsMap()) {
    error = "provider config is not a YAML mapping: " + path;
    return false;
  }

  const YAML::Node providers_node = root["providers"];
  if (providers_node && providers_node.IsMap()) {
    for (auto it = providers_node.begin(); it != providers_node.end(); ++it) {
      std::string name;
      try {
        name = it->first.as<std::string>();
      } catch (const std::exception&) {
        continue;
      }
      const YAML::Node pn = it->second;
      if (!pn || !pn.IsMap()) continue;

      ProviderInfo info;
      info.name = name;
      info.api_url = trim(ystr(pn, "api_url"));
      info.api_key = trim(ystr(pn, "api_key"));
      info.default_model = trim(ystr(pn, "default_model"));
      info.description = trim(ystr(pn, "description"));

      const YAML::Node keys = pn["api_keys"];
      if (keys && keys.IsSequence()) {
        for (const auto& k : keys) {
          if (!k.IsScalar()) continue;
          try {
            const std::string v = trim(k.as<std::string>());
            if (!v.empty()) info.api_keys.push_back(v);
          } catch (const std::exception&) {
          }
        }
      }
      if (info.api_key.empty() && !info.api_keys.empty()) info.api_key = info.api_keys.front();

      const YAML::Node models = pn["models"];
      if (models && models.IsMap()) {
        for (auto mit = models.begin(); mit != models.end(); ++mit) {
          std::string mname;
          try {
            mname = mit->first.as<std::string>();
          } catch (const std::exception&) {
            continue;
          }
          ModelInfo mi;
          mi.name = mname;
          const YAML::Node mn = mit->second;
          if (mn && mn.IsMap()) {
            mi.max_context_tokens = yint(mn, "max_context_tokens", 0);
            mi.max_output_tokens = yint(mn, "max_output_tokens", 0);
            mi.supports_vision = ybool(mn, "supports_vision", false);
            mi.supports_reasoning = ybool(mn, "supports_reasoning", false);
            mi.supports_tools = ybool(mn, "supports_tools", true);
            mi.reasoning_effort = trim(ystr(mn, "reasoning_effort", "auto"));
            mi.note = ystr(mn, "note");
            if (yhas(mn, "extra_body")) {
              const YAML::Node extra = mn["extra_body"];
              if (extra.IsMap()) {
                mi.extra_body = yaml_to_json(extra);
              } else {
                warnings.push_back("provider '" + name + "', model '" + mname +
                                   "': extra_body must be a mapping; ignored");
              }
            }
            if (yhas(mn, "temperature")) {
              mi.has_temperature = true;
              mi.temperature = ydouble(mn, "temperature", 0.7);
            }
            if (yhas(mn, "top_p")) {
              mi.has_top_p = true;
              mi.top_p = ydouble(mn, "top_p", 0.9);
            }
            if (yhas(mn, "top_k")) {
              mi.has_top_k = true;
              mi.top_k = static_cast<int>(yint(mn, "top_k", 0));
            }
            if (yhas(mn, "frequency_penalty")) {
              mi.has_frequency_penalty = true;
              mi.frequency_penalty = ydouble(mn, "frequency_penalty", 0.0);
            }
            if (yhas(mn, "presence_penalty")) {
              mi.has_presence_penalty = true;
              mi.presence_penalty = ydouble(mn, "presence_penalty", 0.0);
            }
            if (yhas(mn, "seed")) {
              mi.has_seed = true;
              mi.seed = yint(mn, "seed", 0);
            }
          }
          info.models.push_back(mname);
          info.model_map[mname] = mi;
        }
      }

      // The provider's own request fields - the ones the OpenAI schema has no
      // place for. MiniMax has a few (`reasoning_split`, `thinking`,
      // `service_tier`), and every gateway is free to invent more, so they are
      // taken from the file verbatim instead of being hardcoded here.
      if (yhas(pn, "extra_body")) {
        const YAML::Node extra = pn["extra_body"];
        if (extra.IsMap()) {
          info.extra_body = yaml_to_json(extra);
        } else {
          warnings.push_back("provider '" + name + "': extra_body must be a mapping; ignored");
        }
      }

      // Optional per-provider request headers (some gateways need routing ids).
      const YAML::Node headers_node = pn["headers"];
      if (headers_node && headers_node.IsMap()) {
        for (auto hit = headers_node.begin(); hit != headers_node.end(); ++hit) {
          std::string header_name;
          try {
            header_name = trim(hit->first.as<std::string>());
          } catch (const std::exception&) {
            continue;
          }
          if (header_name.empty() || !hit->second.IsScalar()) continue;
          std::string header_value;
          try {
            header_value = hit->second.as<std::string>();
          } catch (const std::exception&) {
            continue;
          }
          info.headers.push_back(std::make_pair(header_name, header_value));
        }
      }

      // Whether the assistant's reasoning_content must be echoed back to this
      // endpoint on the follow-up request.
      if (yhas(pn, "reasoning_content")) {
        const std::string echo = to_lower(trim(ystr(pn, "reasoning_content")));
        if (echo == "keep" || echo == "true" || echo == "always") {
          info.reasoning_echo = ReasoningEcho::Keep;
        } else if (echo == "strip" || echo == "false" || echo == "never") {
          info.reasoning_echo = ReasoningEcho::Strip;
        } else if (echo == "auto" || echo.empty()) {
          info.reasoning_echo = ReasoningEcho::Auto;
        } else {
          warnings.push_back("provider '" + name + "': unknown reasoning_content '" + echo +
                             "' (use auto|keep|strip); falling back to auto");
        }
      }

      // Provider-scoped web tools (DeepSeek opens /v1/tools/{search,fetch} to
      // every API user; the protocol is not OpenAI-standard, so support is
      // declared rather than probed). Off by default: every call is billed
      // per request by the provider.
      //
      // The documented place is the provider block. A model block is accepted
      // too, because that is where people put it first (the capability always
      // travels with a specific model in the docs), and silently ignoring it
      // hides the tools with no diagnostic at all - the model simply never gets
      // them. A warning names the canonical spot so the file can be tidied.
      info.supports_search = ybool(pn, "supports_search", false);
      info.supports_fetch = ybool(pn, "supports_fetch", false);
      if (!info.supports_search || !info.supports_fetch) {
        bool model_search = false, model_fetch = false;
        const YAML::Node models_node = pn["models"];
        if (models_node && models_node.IsMap()) {
          for (auto mit = models_node.begin(); mit != models_node.end(); ++mit) {
            const YAML::Node mn = mit->second;
            if (!mn || !mn.IsMap()) continue;
            if (ybool(mn, "supports_search", false)) model_search = true;
            if (ybool(mn, "supports_fetch", false)) model_fetch = true;
          }
        }
        if (model_search) info.supports_search = true;
        if (model_fetch) info.supports_fetch = true;
        if (model_search || model_fetch) {
          warnings.push_back("provider '" + name +
                             "': supports_search/supports_fetch are declared on a model; they "
                             "are provider-scoped, so they were promoted. Move them up to the "
                             "provider block.");
        }
      }
      if (yhas(pn, "supports_featch")) {
        // A typo that looks right and does nothing: say so instead of leaving the
        // operator wondering why toolkit_fetch never shows up.
        warnings.push_back("provider '" + name +
                           "': unknown key 'supports_featch' (did you mean supports_fetch?)");
      }
      info.search_path = trim(ystr(pn, "search_path"));
      info.fetch_path = trim(ystr(pn, "fetch_path"));

      // `stream_include_usage` is provider-scoped: whether a gateway reports
      // token usage (and the prefix-cache hit count) in a streaming response is
      // a property of that gateway, not of the whole installation. Unset means
      // "inherit settings.stream_include_usage".
      if (yhas(pn, "stream_include_usage")) {
        const YAML::Node node = pn["stream_include_usage"];
        if (node.IsNull() || (node.IsScalar() && node.Scalar() == "")) {
          info.stream_include_usage = -1;
        } else {
          info.stream_include_usage = ybool(pn, "stream_include_usage", true) ? 1 : 0;
        }
      }

      // A quota endpoint ("how much of my subscription is left"). Provider
      // scoped and NOT OpenAI-standard, so it is declared, not probed.
      //
      // The flag lives next to `stream_include_usage`, which means something
      // else entirely (asking for token counts *in a chat response*). The
      // difference is spelled out in the README, because mixing the two up
      // would either hide the quota or send a field the gateway rejects.
      info.supports_usage = ybool(pn, "supports_usage", false);
      info.usage_type = trim(ystr(pn, "usage_type"));
      info.usage_url = trim(ystr(pn, "usage_url"));

      // The details imply the flag: writing `usage_type:` alone is the natural
      // thing to do, and silently doing nothing would be a bad afternoon.
      if (!info.supports_usage && (!info.usage_type.empty() || !info.usage_url.empty())) {
        info.supports_usage = true;
        warnings.push_back("provider '" + name +
                           "': usage_type/usage_url were set but supports_usage is missing; "
                           "the quota query was enabled. Add 'supports_usage: true' to make it explicit.");
      }
      // Declared on a model? The quota belongs to the account, not to a model.
      if (!info.supports_usage) {
        const YAML::Node models_node = pn["models"];
        if (models_node && models_node.IsMap()) {
          for (auto mit = models_node.begin(); mit != models_node.end(); ++mit) {
            const YAML::Node mn = mit->second;
            if (!mn || !mn.IsMap()) continue;
            if (ybool(mn, "supports_usage", false) || yhas(mn, "usage_type") || yhas(mn, "usage_url")) {
              info.supports_usage = true;
              if (info.usage_type.empty()) info.usage_type = trim(ystr(mn, "usage_type"));
              if (info.usage_url.empty()) info.usage_url = trim(ystr(mn, "usage_url"));
              warnings.push_back("provider '" + name +
                                 "': supports_usage/usage_type are declared on a model; the quota is "
                                 "account wide, so they were promoted. Move them up to the provider block.");
              break;
            }
          }
        }
      }
      // How the key reaches the usage endpoint, and any extra headers it needs
      // (a session cookie, a custom auth header, ...).
      info.usage_auth = to_lower(trim(ystr(pn, "usage_auth", "bearer")));
      if (info.usage_auth.empty()) info.usage_auth = "bearer";
      if (info.usage_auth != "bearer" && info.usage_auth != "api-key" &&
          info.usage_auth != "none") {
        warnings.push_back("provider '" + name + "': unknown usage_auth '" + info.usage_auth +
                           "' (use bearer|api-key|none); falling back to bearer");
        info.usage_auth = "bearer";
      }
      {
        const YAML::Node uh = pn["usage_headers"];
        if (uh && uh.IsMap()) {
          for (auto hit = uh.begin(); hit != uh.end(); ++hit) {
            std::string name_h, value_h;
            try {
              name_h = trim(hit->first.as<std::string>());
              value_h = hit->second.IsScalar() ? hit->second.as<std::string>() : std::string();
            } catch (const std::exception&) {
              continue;
            }
            if (name_h.empty()) continue;
            info.usage_headers.push_back(std::make_pair(name_h, value_h));
          }
        }
      }
      {
        const YAML::Node uf = pn["usage_fields"];
        if (uf && uf.IsMap()) {
          for (auto hit = uf.begin(); hit != uf.end(); ++hit) {
            std::string k, v;
            try {
              k = trim(hit->first.as<std::string>());
              v = hit->second.IsScalar() ? trim(hit->second.as<std::string>()) : std::string();
            } catch (const std::exception&) {
              continue;
            }
            if (k.empty() || v.empty()) continue;
            info.usage_fields[k] = v;
          }
        }
      }
      // The console page a human opens to see the quota. It stands on its own:
      // a provider with no quota API at all can still point at its dashboard.
      info.usage_console_url = trim(ystr(pn, "usage_console_url"));
      if (!info.usage_console_url.empty()) {
        const std::string u = to_lower(info.usage_console_url);
        if (u.rfind("http://", 0) != 0 && u.rfind("https://", 0) != 0) {
          warnings.push_back("provider '" + name + "': usage_console_url must be an http(s) URL, got '" +
                             info.usage_console_url + "'; the link was dropped");
          info.usage_console_url.clear();
        }
      }
      if (info.supports_usage) {
        if (info.usage_type.empty()) info.usage_type = "minimax_token_plan";
        if (!usage_type_known(info.usage_type)) {
          warnings.push_back("provider '" + name + "': unknown usage_type '" + info.usage_type +
                             "' (known: " + usage_type_list() + "); the quota query stays off");
          info.supports_usage = false;
          info.usage_type.clear();
          info.usage_url.clear();
        }
      }

      if (info.api_url.empty()) {
        warnings.push_back("provider '" + name + "' has no api_url; skipped");
        continue;
      }
      if (info.default_model.empty() && !info.models.empty()) {
        info.default_model = info.models.front();
      }
      provider_order.push_back(name);
      providers[name] = std::move(info);
    }
  }

  // ---- the provider and model for the queued tasks ----------------------
  //
  // `task_model: <provider>+<name>` says which provider and model the task
  // queue should use for the work it does. It sits with the other top-level
  // keys because it is the same kind of decision: this machine, this account.
  // The queue asks the agent what this file says (the agent owns it), so the
  // two never disagree.
  {
    const std::string raw = trim(ystr(root, "task_model"));
    task_model.clear();
    task_provider.clear();
    task_model_name.clear();
    if (!raw.empty()) {
      const size_t plus = raw.find('+');
      if (plus == std::string::npos) {
        warnings.push_back("task_model: '" + raw + "' has no '+': it must be <provider>+<model>");
      } else {
        task_provider = trim(raw.substr(0, plus));
        task_model_name = trim(raw.substr(plus + 1));
        if (task_provider.empty() || task_model_name.empty()) {
          warnings.push_back("task_model: '" + raw + "' does not name both a provider and a model");
          task_provider.clear();
          task_model_name.clear();
        } else {
          task_model = task_provider + "+" + task_model_name;
          if (providers.find(task_provider) == providers.end()) {
            warnings.push_back("task_model: provider '" + task_provider +
                               "' is not in the providers list of this file");
          }
        }
      }
    }
  }

  // ---- the independent search provider ----------------------------------
  // The `search:` section names the provider that serves the web tools
  // (toolkit_search / toolkit_fetch), independently of the provider the
  // conversation runs on. It exists because the two are usually different
  // accounts: the chat may run on a local model with no web access at all,
  // while the searches are billed to the DeepSeek account.
  {
    // `search_provider:` is accepted as a spelling of the same thing; the
    // section is short enough that people reach for either name.
    const YAML::Node search_node = root["search"] ? root["search"] : root["search_provider"];
    if (search_node && search_node.IsMap()) {
      search.configured = true;
      search.provider = trim(ystr(search_node, "provider"));
      if (search.provider.empty()) {
        search.error =
            "the 'search:' section needs a 'provider:' naming an entry of the 'providers:' list";
        warnings.push_back(search.error);
      } else {
        auto it = providers.find(search.provider);
        if (it == providers.end()) {
          search.error = "the 'search:' section names provider '" + search.provider +
                         "', which is not defined in this file";
          warnings.push_back(search.error);
        } else {
          const ProviderInfo& p = it->second;
          // The section may declare the capabilities itself; otherwise they
          // are inherited from the provider entry it names. A section that
          // says nothing and names a provider without the flags is a mistake
          // worth a warning, not a silent "no web tools".
          search.supports_search = yhas(search_node, "supports_search")
                                       ? ybool(search_node, "supports_search", false)
                                       : p.supports_search;
          search.supports_fetch = yhas(search_node, "supports_fetch")
                                      ? ybool(search_node, "supports_fetch", false)
                                      : p.supports_fetch;
          search.always = ybool(search_node, "always", false);
          // Endpoint overrides: the section wins over the provider entry.
          search.search_path = trim(ystr(search_node, "search_path"));
          if (search.search_path.empty()) search.search_path = p.search_path;
          search.fetch_path = trim(ystr(search_node, "fetch_path"));
          if (search.fetch_path.empty()) search.fetch_path = p.fetch_path;
          if (!search.supports_search && !search.supports_fetch) {
            search.error = "the search provider '" + search.provider +
                           "' declares neither supports_search nor supports_fetch";
            warnings.push_back(search.error +
                               " (add 'supports_search: true' to the 'search:' section)");
          } else if (!p.has_key()) {
            search.error = "the search provider '" + search.provider + "' has no api_key";
            warnings.push_back(search.error + "; the web tools cannot be used");
          }
        }
      }
    }
  }

  // ---- the speech-to-text service ----------------------------------------
  // The `asr:` section points at an OpenAI-compatible transcription endpoint
  // (POST /v1/audio/transcriptions). It is a section of its own, like
  // `search:`, because the transcriber is usually a *different* service from
  // the chat provider: SenseVoiceSmall usually runs on the very device that
  // holds the microphone (sched/asr_server.py), while the conversation runs
  // in the cloud. Coupling them would mean the device needs the chat
  // provider's credentials just to type a sentence.
  {
    const YAML::Node asr_node = root["asr"];
    if (asr_node && asr_node.IsMap()) {
      asr.configured = true;
      const std::string base = trim(ystr(asr_node, "url"));
      const std::string funasr_ws = trim(ystr(asr_node, "funasr_ws"));
      asr.api_key = trim(ystr(asr_node, "api_key"));
      asr.model = trim(ystr(asr_node, "model"));
      asr.timeout_ms = static_cast<int>(yint(asr_node, "timeout_ms", asr.timeout_ms));
      if (!base.empty()) {
        if (base.rfind("http://", 0) != 0 && base.rfind("https://", 0) != 0) {
          asr.error = "the 'asr:' url must be an http(s) URL, got '" + base + "'";
          warnings.push_back(asr.error);
        } else {
          asr.url = asr_join_endpoint(base);
          if (asr.timeout_ms < 1000) asr.timeout_ms = 1000;
          if (asr.timeout_ms > 600000) asr.timeout_ms = 600000;
        }
      }
      if (!funasr_ws.empty()) {
        if (funasr_ws.rfind("ws://", 0) != 0 && funasr_ws.rfind("wss://", 0) != 0) {
          const std::string ws_error =
              "the 'asr:' funasr_ws must be a ws(s):// URL, got '" + funasr_ws + "'";
          warnings.push_back(ws_error);
          if (asr.error.empty()) asr.error = ws_error;
        } else {
          asr.funasr_ws = funasr_ws;
        }
      }
      if (!asr.usable() && asr.error.empty()) {
        asr.error =
            "the 'asr:' section needs a 'url:' (the base url of the transcription service) or a "
            "'funasr_ws:' (a FunASR 2pass websocket server)";
        warnings.push_back(asr.error);
      }
    }
  }

  // ---- the text-to-speech service ----------------------------------------
  // The `tts:` section points at a TTS websocket server (ws:// or wss://):
  // sched/tts_server.py serves a sherpa-onnx voice model behind its small
  // protocol (tts.h). Like `asr:`, the speaker usually runs on the machine
  // that has the voice model, not next to the chat provider.
  {
    const YAML::Node tts_node = root["tts"];
    if (tts_node && tts_node.IsMap()) {
      tts.configured = true;
      const std::string ws = trim(ystr(tts_node, "ws"));
      tts.speed = ydouble(tts_node, "speed", tts.speed);
      tts.sid = static_cast<int>(yint(tts_node, "sid", tts.sid));
      tts.timeout_ms = static_cast<int>(yint(tts_node, "timeout_ms", tts.timeout_ms));
      if (tts.speed < 0.25 || tts.speed > 4.0) {
        warnings.push_back("the 'tts:' speed must be within 0.25..4.0; using 1.0");
        tts.speed = 1.0;
      }
      if (tts.timeout_ms < 1000) tts.timeout_ms = 1000;
      if (tts.timeout_ms > 600000) tts.timeout_ms = 600000;
      if (ws.empty()) {
        tts.error = "the 'tts:' section needs a 'ws:' (the websocket url of the TTS server)";
        warnings.push_back(tts.error);
      } else if (ws.rfind("ws://", 0) != 0 && ws.rfind("wss://", 0) != 0) {
        tts.error = "the 'tts:' ws must be a ws(s):// URL, got '" + ws + "'";
        warnings.push_back(tts.error);
      } else {
        tts.ws = ws;
      }
    }
  }

  // ---- the MCP servers ----------------------------------------------------
  // The MCP servers live in their own file: `mcp.yaml`, next to provider.yaml.
  // They are a different kind of thing - not a model provider, not an HTTP
  // service, but programs the agent starts - and they change on their own
  // schedule (a new server, a new version of one), so they do not belong in
  // the file that holds the API keys.
  //
  //   mcp.yaml
  //     servers:
  //       uiautomation:
  //         command: uiautomation-mcp
  //         args: ["--log", "info"]
  //
  // The `servers:` mapping can also be written as a list of entries that
  // carry their own `name:`.
  mcp_path = path_join(path_parent(config_path), "mcp.yaml");
  {
    std::string mcp_error;
    reload_mcp(mcp_path, &mcp_error);
  }
  // The inline section is not read any more, but a file that still has one
  // must not look like it works.
  if (root["mcp"]) {
    warnings.push_back(
        "the 'mcp:' section of provider.yaml is not read any more; move it to " + mcp_path);
  }

  // provider.yaml says **who to talk to**, not how the agent works. Its
  // `settings:` block is not read any more: the settings live in
  // <tea_home>/tea_agent.yaml (machine level) and in a workspace's
  // <run_dir>/settings.yaml (per workspace). A file that still carries one
  // must not look like it works.
  if (root["settings"]) {
    // The budget of one turn is the one exception: the ceiling of a turn is
    // worth having next to the provider that has to pay for it, so these keys
    // are read here as well. Everything else in the block stays ignored - the
    // warning says so.
    apply_budget_settings(&settings, root["settings"]);
    warnings.push_back(
        "the 'settings:' block of provider.yaml is not read any more (only the turn "
        "budget keys are: max_iterations, max_wall_ms, max_tool_calls, "
        "max_total_tokens); put the rest in " +
        path_join(tea_home, "tea_agent.yaml") +
        " (machine level) or in the workspace's .tea_agent_run/settings.yaml (per workspace)");
  }

  // Optional C++-specific overrides that do not belong in provider.yaml.
  extra_path = path_join(tea_home, "tea_agent.yaml");
  if (path_exists(extra_path)) {
    try {
      YAML::Node extra = YAML::LoadFile(extra_path);
      if (extra && extra.IsMap()) {
        apply_settings(settings, extra["settings"], &warnings);
        if (extra["server"] && extra["server"].IsMap()) {
          // Reserved for future use; server flags come from the command line.
        }
      }
    } catch (const std::exception& e) {
      warnings.push_back(std::string("ignoring ") + extra_path + ": " + e.what());
    }
  }

  // Resolve the default provider/model: the FIRST provider in the file and the
  // FIRST model in its `models:` map. Order in the file is the switch - put a
  // provider or a model higher to make it the default, or pass --provider/--model.
  //
  // `default_model:` deliberately does not take part: a knob that quietly
  // disagreed with the visible order (and with what a fresh `provider.yaml`
  // implies) caused more "why is it using that model?" than it solved. It still
  // works as a fallback for a provider that declares no model list.
  //
  // The old `roles:` block is not read at all: it came from the Python
  // implementation, where a "role" meant per-role model routing that this
  // runtime does not have, so a `cheap:`/`interruption:` entry looked meaningful
  // while doing nothing.
  if (!provider_order.empty()) {
    active_provider = provider_order.front();
    const ProviderInfo* first = provider(active_provider);
    active_model = first ? first->primary_model() : std::string();
  }
  if (root["roles"]) {
    warnings.push_back(
        "the 'roles:' block is ignored. The default is the FIRST provider in this file and "
        "the FIRST model in its 'models:' map; move them up, or pass --provider/--model. "
        "Roles came from the Python implementation and never mapped onto anything here.");
  }
  if (!set_active(active_provider, active_model, nullptr)) {
    if (provider_order.empty()) {
      error = "no usable provider found in " + path;
      return false;
    }
    set_active(provider_order.front(), std::string(), nullptr);
  }

  loaded = true;
  LOG_INFO("config: loaded ", providers.size(), " provider(s) from ", path,
           " active=", active_provider, "/", active_model);
  for (const auto& w : warnings) LOG_WARN("config: ", w);
  return true;
}

// The MCP configuration lives in its own file, next to provider.yaml.
//
// A file that is not there is not an error: it just means there are no MCP
// servers. A file that is broken leaves the configuration that is already in
// place alone - a typo in mcp.yaml must not take the running servers down.
bool AppConfig::reload_mcp(const std::string& path, std::string* err) {
  mcp_path = path;
  if (path.empty() || !path_exists(path)) {
    McpConfig empty;
    empty.path = path;
    empty.file_exists = false;
    mcp = empty;
    return true;
  }
  YAML::Node root;
  try {
    root = YAML::LoadFile(path);
  } catch (const std::exception& e) {
    if (err) *err = std::string("cannot parse ") + path + ": " + e.what();
    return false;
  }
  if (!root || !root.IsMap()) {
    if (err) *err = path + " is not a YAML mapping";
    return false;
  }
  McpConfig parsed;
  parsed.path = path;
  parsed.file_exists = true;
  std::vector<std::string> mcp_warnings;
  parse_mcp_document(root, &parsed, &mcp_warnings);
  mcp = parsed;
  for (std::size_t i = 0; i < mcp_warnings.size(); ++i) {
    LOG_WARN("mcp: ", mcp_warnings[i]);
  }
  if (!mcp_warnings.empty()) {
    for (std::size_t i = 0; i < mcp_warnings.size(); ++i) warnings.push_back(mcp_warnings[i]);
  }
  LOG_INFO("mcp: ", mcp.servers.size(), " server(s) from ", path);
  return true;
}

const ProviderInfo* AppConfig::provider(const std::string& name) const {
  auto it = providers.find(name);
  return it == providers.end() ? nullptr : &it->second;
}

const ProviderInfo* AppConfig::active_provider_info() const {
  return provider(active_provider);
}

const ModelInfo* AppConfig::active_model_info() const {
  const ProviderInfo* p = active_provider_info();
  if (!p) return nullptr;
  return p->find_model(active_model);
}

const ProviderInfo* AppConfig::search_provider_info() const {
  if (!search.configured || search.provider.empty()) return nullptr;
  return provider(search.provider);
}

bool AppConfig::resolve_web_tool(const ProviderInfo* turn_provider, bool want_search,
                                 ProviderInfo* out, bool* via_search_provider,
                                 std::string* err) const {
  if (via_search_provider) *via_search_provider = false;
  if (!out) return false;
  const char* what = want_search ? "web search" : "page fetching";
  const char* flag = want_search ? "supports_search" : "supports_fetch";

  const ProviderInfo* sp = search_provider_info();
  const bool sp_capable =
      sp != nullptr && (want_search ? search.supports_search : search.supports_fetch);
  // Can the turn's own provider serve the tool? That is the cheap, local
  // case, and the behaviour everybody had before the search: section existed.
  const bool turn_can =
      turn_provider && (want_search ? turn_provider->supports_search : turn_provider->supports_fetch);

  // The search provider serves the call when it is the only one that can
  // (the conversation runs on a provider without web access - the case the
  // section exists for), or when the operator asked for it explicitly with
  // `always: true` (one account, one bill, one set of credentials).
  if (sp_capable && (search.always || !turn_can)) {
    if (!sp->has_key()) {
      if (err) *err = "the search provider '" + sp->name + "' has no api_key configured";
      return false;
    }
    *out = *sp;
    if (want_search) {
      out->supports_search = true;
      out->search_path = search.search_path;
    } else {
      out->supports_fetch = true;
      out->fetch_path = search.fetch_path;
    }
    if (via_search_provider) *via_search_provider = true;
    return true;
  }

  if (turn_can) {
    *out = *turn_provider;
    return true;
  }

  if (err) {
    if (turn_provider) {
      *err = "provider '" + turn_provider->name + "' does not support " + what + " (set " + flag +
             ": true in provider.yaml, or point the 'search:' section at a provider that does)";
    } else {
      *err = "no provider is active for this turn";
    }
  }
  return false;
}

bool AppConfig::set_active(const std::string& provider_name, const std::string& model_name,
                           std::string* err) {
  if (providers.empty()) {
    if (err) *err = "no providers configured";
    return false;
  }
  std::string pname = provider_name.empty() ? active_provider : provider_name;
  const ProviderInfo* p = nullptr;
  if (!pname.empty()) p = provider(pname);
  if (!p) {
    p = provider(provider_order.front());
    pname = p ? p->name : std::string();
  }
  if (!p) {
    if (err) *err = "provider not found: " + provider_name;
    return false;
  }

  std::string mname = model_name;
  if (mname.empty() && pname == active_provider) mname = active_model;
  // The first model in the list is the default; `default_model:` only matters
  // for a provider that has no list at all.
  if (mname.empty()) mname = p->primary_model();
  if (p->find_model(mname) == nullptr) {
    if (!p->models.empty()) {
      if (err) *err = "model '" + mname + "' not found for provider '" + p->name + "'; using '" +
                      p->models.front() + "'";
      mname = p->models.front();
    } else {
      // Provider without a declared model list: accept whatever was asked for.
      if (mname.empty()) {
        if (err) *err = "provider '" + p->name + "' has no models";
        return false;
      }
    }
  }
  active_provider = pname;
  active_model = mname;
  return true;
}

bool AppConfig::lookup_reasoning_echo(const std::string& provider_name, bool* out) const {
  std::lock_guard<std::mutex> lock(reasoning_mu_);
  std::map<std::string, bool>::const_iterator it = reasoning_echo_learned_.find(provider_name);
  if (it == reasoning_echo_learned_.end()) return false;
  if (out) *out = it->second;
  return true;
}

void AppConfig::remember_reasoning_echo(const std::string& provider_name, bool keep) {
  std::lock_guard<std::mutex> lock(reasoning_mu_);
  reasoning_echo_learned_[provider_name] = keep;
}

bool AppConfig::lookup_usage_flag_supported(const std::string& provider_name, bool* out) const {
  std::lock_guard<std::mutex> lock(reasoning_mu_);
  auto it = usage_flag_learned_.find(provider_name);
  if (it == usage_flag_learned_.end()) return false;
  if (out) *out = it->second;
  return true;
}

void AppConfig::remember_usage_flag_supported(const std::string& provider_name, bool supported) {
  std::lock_guard<std::mutex> lock(reasoning_mu_);
  usage_flag_learned_[provider_name] = supported;
}

std::string AppConfig::default_system_prompt() const {
  if (!settings.system_prompt.empty()) return settings.system_prompt;
  return
      "You are tea_agent, a pragmatic software-engineering agent running locally on the "
      "user's machine.\n"
      "You work inside a single workspace directory and you can act on it through tools.\n\n"
      "Rules:\n"
      "1. Prefer doing over describing: use tools to inspect and change files instead of "
      "guessing.\n"
      "2. Run `toolkit_exec` to inspect the environment (list files, build, run tests).\n"
      "3. Use `toolkit_file` to read and write files. Paths are relative to the workspace "
      "root.\n"
      "4. Chain multiple tool calls when needed; keep going until the task is actually "
      "done.\n"
      "5. When you are finished, reply with a short summary of what you changed and how you "
      "verified it.\n"
      "6. Never invent tool output. If a command fails, read the error and adapt.\n"
      "7. Answer in the same language the user writes in.";
}

}  // namespace tea
