// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tools_internal.h -- the seam between the tool registry and the tools
// themselves: the helpers they share, the declarations the registry dispatches
// to, and the catalogue each family contributes.
// Not a public header: it is an internal one.
#pragma once

#include "tools.h"

#include "util.h"

#include <string>
#include <vector>

namespace tea {

// ---------------------------------------------------------------------------
// The shared layer: how a tool reads its arguments
// ---------------------------------------------------------------------------
/// The value of an argument, or null when the model did not send it.
inline const nlohmann::json* arg_value(const nlohmann::json& args, const char* key) {
  if (!args.is_object()) return nullptr;
  auto it = args.find(key);
  if (it == args.end() || it->is_null()) return nullptr;
  return &(*it);
}

inline std::string arg_str(const nlohmann::json& args, const char* key, const std::string& def = "") {
  const nlohmann::json* value = arg_value(args, key);
  if (value == nullptr) return def;
  if (value->is_string()) return value->get<std::string>();
  if (value->is_number() || value->is_boolean()) return value->dump();
  return def;
}

inline long long arg_int(const nlohmann::json& args, const char* key, long long def) {
  const nlohmann::json* value = arg_value(args, key);
  if (value == nullptr) return def;
  if (value->is_number()) return value->get<long long>();
  if (value->is_string()) {
    try {
      return std::stoll(value->get<std::string>());
    } catch (const std::exception&) {
      return def;
    }
  }
  return def;
}

inline double arg_double(const nlohmann::json& args, const char* key, double def) {
  const nlohmann::json* value = arg_value(args, key);
  if (value == nullptr) return def;
  if (value->is_number()) return value->get<double>();
  if (value->is_string()) {
    try {
      return std::stod(value->get<std::string>());
    } catch (const std::exception&) {
      return def;
    }
  }
  return def;
}

inline bool arg_bool(const nlohmann::json& args, const char* key, bool def) {
  const nlohmann::json* value = arg_value(args, key);
  if (value == nullptr) return def;
  if (value->is_boolean()) return value->get<bool>();
  return def;
}

inline std::string limit_output(const std::string& text, std::size_t limit, bool* truncated) {
  if (limit == 0 || text.size() <= limit) {
    if (truncated) *truncated = false;
    return text;
  }
  if (truncated) *truncated = true;
  return truncate_utf8(text, limit) + "\n... [output truncated at " + std::to_string(limit) +
         " bytes]";
}

// ---------------------------------------------------------------------------
// The tools the registry dispatches to
// ---------------------------------------------------------------------------
ToolResult tool_exec(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_file(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_workspace_search(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_history_search(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_memory_find(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_memory_read(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_memory_image(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_knowledge_open(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_memory(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_agent_doc(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_todo(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_task(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_load_image(const nlohmann::json& args, const ToolContext& ctx);
bool web_tool_available(const ProviderInfo* provider, const AppConfig* config, bool want_search);
ToolResult tool_search(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_fetch(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_fleet(const nlohmann::json& args, const ToolContext& ctx);
ToolResult tool_mcp(const std::string& name, const nlohmann::json& args, const ToolContext& ctx);

// ---------------------------------------------------------------------------
// The catalogue of each family
// ---------------------------------------------------------------------------
std::vector<ToolDef> exec_tool_defs();
std::vector<ToolDef> files_tool_defs();
std::vector<ToolDef> search_tool_defs();
std::vector<ToolDef> memory_tool_defs();
std::vector<ToolDef> todo_tool_defs();
std::vector<ToolDef> task_tool_defs();
std::vector<ToolDef> image_tool_defs();
std::vector<ToolDef> agent_doc_tool_defs();
std::vector<ToolDef> web_tool_defs();
std::vector<ToolDef> remote_tool_defs();

/// One tool definition: its name, its description and its parameter schema.
inline ToolDef make_tool_def(const char* name, const std::string& description,
                              const char* schema) {
  ToolDef def;
  def.name = name;
  def.description = description;
  def.parameters = nlohmann::json::parse(schema);
  return def;
}

}  // namespace tea
