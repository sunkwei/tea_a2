// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tools.cpp -- the registry: the catalogue of the tools in order, and the
// dispatch to them.
#include "tools_internal.h"

#include "subagent.h"
#include "tool_diag.h"
#include "tool_schema.h"
#ifdef TEA_AGENT_ANDROID
#include "phone_tool.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "command.h"
#include "http.h"
#include "log.h"
#include "mcp.h"
#include "util.h"

namespace tea {

nlohmann::json ToolDef::to_openai() const {
  nlohmann::json j = nlohmann::json::object();
  j["type"] = "function";
  nlohmann::json fn = nlohmann::json::object();
  fn["name"] = name;
  fn["description"] = description;
  fn["parameters"] = parameters;
  j["function"] = fn;
  return j;
}

ToolRegistry::ToolRegistry() {
  // The tools come in the order the catalogue has them: the API
  // returns them in that order, and the model reads them in that
  // order too.
  auto add_all = [this](const std::vector<ToolDef>& defs) {
    for (const ToolDef& def : defs) defs_.push_back(def);
  };
  add_all(exec_tool_defs());
  add_all(files_tool_defs());
  add_all(search_tool_defs());
  add_all(memory_tool_defs());
  add_all(todo_tool_defs());
  add_all(task_tool_defs());
  add_all(image_tool_defs());
  add_all(web_tool_defs());
  add_all(remote_tool_defs());
  // The subagent and the phone tool are implemented elsewhere, so
  // their catalogue stays here.
  auto add = [this](const char* name, const std::string& description,
                  const char* schema) {
    defs_.push_back(make_tool_def(name, description, schema));
  };
add("toolkit_subagent",
      "Hand a complex task to a pool of subagents that work on it in parallel, then get their "
      "results back. Use it when the task really splits into independent parts that can be "
      "finished side by side (several files to survey, several questions to answer, several "
      "changes to make in different places) - not for a single step, and not for parts that "
      "depend on each other. Each subtask is closed: its prompt says what to do, where and "
      "what a finished result looks like, because the subagent does not see this conversation. "
      "Mark a subtask \"ro\" when it only reads (it may then run beside the others) and "
      "\"rw\" when it writes files or runs commands that change something (it runs alone). "
      "Give the whole task in 'goal' and, if you already know how to split it, the subtasks in "
      "'tasks'; without 'tasks' the task is split once for you. The results come back "
      "together and you write the answer to the user.",
      R"JSON({
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "goal": {
          "type": "string",
          "description": "The whole task in one or two sentences: what has to be true when it is done. The subtasks themselves are closed, so they do not need this text, but the reader of the final answer does."
        },
        "tasks": {
          "type": "array",
          "description": "The subtasks to run, in the order they should be reported. Omit it to have the task split once for you.",
          "items": {
            "type": "object",
            "properties": {
              "title": {
                "type": "string",
                "description": "A short name for this part, used to attribute the conclusions to it."
              },
              "prompt": {
                "type": "string",
                "description": "The whole instruction for this part: what to do, where (paths, commands) and what a finished result looks like. It must stand on its own - the subagent cannot see this conversation."
              },
              "mode": {
                "type": "string",
                "enum": ["ro", "rw"],
                "description": "\"ro\" = it only reads (it may run beside the other read-only parts); \"rw\" = it writes files or runs commands that change something (it runs alone). Default \"rw\"."
              }
            },
            "required": ["prompt"]
          }
        }
      },
      "required": ["goal"]
    })JSON");
#ifdef TEA_AGENT_ANDROID
add("toolkit_phone",
      "Ask the phone itself what only the phone can do: the notifications that "
      "came in, where it is, what is on the clipboard, a screenshot of the "
      "screen, opening an app or a URL, sending a text message, the installed "
      "apps. The phone app has to be running and the user has to have granted "
      "the matching permission (notification access, location, screen capture). "
      "Use action=device for the battery and the storage. When the user gave "
      "the app Shizuku (the phone's own shell, without root), the screen can "
      "also be driven: action=tap, action=swipe, action=type, action=paste and "
      "action=shell (a command that runs as the shell user). With the "
      "accessibility service turned on, action=screen reads what is on the "
      "screen as text, action=click taps the thing that says a given text, "
      "and action=global does back/home/recents.",
      R"JSON({
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "action": {
          "type": "string",
          "enum": ["device", "notifications", "location", "clipboard_get", "clipboard_set", "open", "screenshot", "sms", "call", "apps", "shell", "tap", "swipe", "type", "paste", "screen", "click", "global"],
          "description": "What to ask the phone for."
        },
        "text": {
          "type": "string",
          "description": "The text for clipboard_set and sms."
        },
        "url": {
          "type": "string",
          "description": "The URL to open (action=open)."
        },
        "package": {
          "type": "string",
          "description": "The app package to open, e.g. com.tencent.mm (action=open)."
        },
        "query": {
          "type": "string",
          "description": "A search term: the phone opens it in a search app (action=open)."
        },
        "to": {
          "type": "string",
          "description": "The phone number for action=sms."
        },
        "number": {
          "type": "string",
          "description": "The phone number for action=call."
        },
        "filter": {
          "type": "string",
          "description": "A substring that filters the app list (action=apps)."
        },
        "command": {
          "type": "string",
          "description": "The command to run as the shell user (action=shell). Needs Shizuku."
        },
        "x": {
          "type": "integer",
          "description": "The x coordinate of the tap (action=tap)."
        },
        "y": {
          "type": "integer",
          "description": "The y coordinate of the tap (action=tap)."
        },
        "x1": {
          "type": "integer",
          "description": "The x the drag starts at (action=swipe)."
        },
        "y1": {
          "type": "integer",
          "description": "The y the drag starts at (action=swipe)."
        },
        "x2": {
          "type": "integer",
          "description": "The x the drag ends at (action=swipe)."
        },
        "y2": {
          "type": "integer",
          "description": "The y the drag ends at (action=swipe)."
        },
        "ms": {
          "type": "integer",
          "description": "How long the drag takes (action=swipe). Default 300."
        },
        "global_action": {
          "type": "string",
          "description": "The global action for action=global: back, home, recents or notifications."
        },
        "limit": {
          "type": "integer",
          "description": "How many notifications to return (action=notifications). Default 20."
        }
      },
      "required": ["action"]
    })JSON");
#endif
}

nlohmann::json ToolRegistry::openai_tools(const ProviderInfo* provider,
                                           const Settings* settings,
                                           const AppConfig* config,
                                           bool include_mcp) const {
  nlohmann::json arr = nlohmann::json::array();
  for (std::size_t i = 0; i < defs_.size(); ++i) {
    const ToolDef& def = defs_[i];
    // Provider-scoped web tools are opt-in: without a provider that can
    // actually serve them they would only produce "unknown tool" round trips.
    // The turn's own provider counts, and so does the independent search
    // provider from the `search:` section - that is how a chat on a provider
    // without web access still gets the web tools.
    if (def.name == "toolkit_search" && !web_tool_available(provider, config, true)) continue;
    if (def.name == "toolkit_fetch" && !web_tool_available(provider, config, false)) continue;
    // The fleet tool needs a fleet service to talk to. Without one the model
    // would only learn about it by calling it and failing.
    if (def.name == "toolkit_fleet" && !(settings && !settings->fleet_url.empty())) continue;
    arr.push_back(def.to_openai());
  }
  // The tools of the MCP servers join the agent's own tool set. A server that
  // is not reachable contributes nothing: a model that is shown a tool that
  // cannot work only wastes a turn on it.
  if (mcp_ && include_mcp) {
    const nlohmann::json mcp_tools = mcp_->openai_tools();
    for (std::size_t i = 0; i < mcp_tools.size(); ++i) arr.push_back(mcp_tools[i]);
  }
  return arr;
}

bool ToolRegistry::is_web_tool(const std::string& name) {
  return name == "toolkit_search" || name == "toolkit_fetch";
}

nlohmann::json ToolRegistry::web_tool_schemas(const ProviderInfo* provider,
                                              const AppConfig* config) const {
  nlohmann::json arr = nlohmann::json::array();
  for (std::size_t i = 0; i < defs_.size(); ++i) {
    const ToolDef& def = defs_[i];
    if (!is_web_tool(def.name)) continue;
    const bool want_search = def.name == "toolkit_search";
    if (!web_tool_available(provider, config, want_search)) continue;
    arr.push_back(def.to_openai());
  }
  return arr;
}

bool ToolRegistry::has(const std::string& name) const {
  for (std::size_t i = 0; i < defs_.size(); ++i) {
    if (defs_[i].name == name) return true;
  }
  return false;
}

const ToolDef* ToolRegistry::def_for(const std::string& name) const {
  for (std::size_t i = 0; i < defs_.size(); ++i) {
    if (defs_[i].name == name) return &defs_[i];
  }
  return nullptr;
}

bool ToolRegistry::validate_call(const std::string& name, const nlohmann::json& arguments,
                                 std::vector<SchemaIssue>* issues) const {
  const ToolDef* def = def_for(name);
  if (def == nullptr) {
    // A tool this agent does not own is an MCP tool: its schema comes from
    // the server that serves it, and the server checks it. The check here
    // is the same one, run before the call - so the model is told what was
    // wrong with the call in the shape it can act on, instead of in
    // whatever words the server happens to use.
    if (mcp_ == nullptr || !starts_with(name, "mcp__")) return true;
    nlohmann::json schema;
    if (!mcp_->schema_for(name, &schema)) return true;  // the server has not said yet
    const std::vector<SchemaIssue> found = check_tool_arguments(schema, arguments);
    if (issues != nullptr) *issues = found;
    return found.empty();
  }
  const std::vector<SchemaIssue> found = check_tool_arguments(def->parameters, arguments);
  if (issues != nullptr) *issues = found;
  return found.empty();
}

int ToolRegistry::timeout_ms(const std::string& name, const nlohmann::json& arguments,
                            const ToolContext& ctx) const {
  // The workspace's settings are the layered ones (machine settings with the
  // workspace's settings.yaml on top), so that is what a tool runs under.
  const Settings fallback;
  const Settings& st = ctx.workspace ? ctx.workspace->settings()
                                     : (ctx.config ? ctx.config->settings : fallback);
  if (name == "toolkit_exec") {
    // The command's own deadline: what the caller asked for, else the
    // configured default, with the same floor the exec tool applies.
    long long ms = arg_int(arguments, "timeout_ms",
                           ctx.workspace ? ctx.workspace->settings().command_timeout_ms
                                          : st.command_timeout_ms);
    if (ms < 1000) ms = 1000;
    return static_cast<int>(ms);
  }
  if (name == "toolkit_search" || name == "toolkit_fetch") {
    return st.web_tool_timeout_ms > 0 ? st.web_tool_timeout_ms : 60000;
  }
  if (name == "toolkit_fleet") {
    return 900000;  // a fleet job on many devices is not a web request
  }
  if (name == "toolkit_subagent") {
    // The pool has no deadline of its own: the parent's wall clock is the
    // ceiling for the whole delegation, and each subtask gets what is left
    // of it. What is shown here is the parent's remaining time, so the UI
    // can say how long this may still run.
    if (ctx.deadline_ms > 0) {
      const long long left = ctx.deadline_ms - now_ms();
      return left > 1000 ? static_cast<int>(left) : 1000;
    }
    return 0;
  }
  if (name == "toolkit_phone") {
    // The GPS fix and the screen capture take their time.
    return 60000;
  }
  if (mcp_ && starts_with(name, "mcp__")) {
    return mcp_->timeout_ms_for(name);
  }
  // The file, memory and todo tools answer in milliseconds: they have no
  // deadline of their own, and pretending otherwise would be a lie.
  return 0;
}

ToolResult ToolRegistry::execute(const std::string& name, const nlohmann::json& arguments,
                                 const ToolContext& ctx) const {
  ToolResult result;
  // The schema of a tool is what the model was shown, so it is also what the
  // call is checked against: a call that does not fit it never runs. The
  // model gets the complaint as the tool's answer, so it can fix the call
  // in the next step instead of waiting for a human to notice.
  {
    std::vector<SchemaIssue> issues;
    if (!validate_call(name, arguments, &issues)) {
      tool_fail(&result, schema_issue_code(issues), describe_schema_issues(name, issues));
      result.meta["schema_issues"] = nlohmann::json::array();
      for (std::size_t i = 0; i < issues.size(); ++i) {
        nlohmann::json one = nlohmann::json::object();
        one["field"] = issues[i].field;
        one["problem"] = issues[i].problem;
        result.meta["schema_issues"].push_back(one);
      }
      return result;
    }
  }
  try {
    if (name == "toolkit_exec") result = tool_exec(arguments, ctx);
    else if (name == "toolkit_file") result = tool_file(arguments, ctx);
    else if (name == "toolkit_workspace_search") result = tool_workspace_search(arguments, ctx);
    else if (name == "toolkit_history_search") result = tool_history_search(arguments, ctx);
    else if (name == "toolkit_memory") result = tool_memory(arguments, ctx);
    else if (name == "toolkit_memory_find") result = tool_memory_find(arguments, ctx);
    else if (name == "toolkit_memory_read") result = tool_memory_read(arguments, ctx);
    else if (name == "toolkit_memory_image") result = tool_memory_image(arguments, ctx);
    else if (name == "toolkit_knowledge_open") result = tool_knowledge_open(arguments, ctx);
    else if (name == "toolkit_todo") result = tool_todo(arguments, ctx);
    else if (name == "toolkit_load_image") result = tool_load_image(arguments, ctx);
    else if (name == "toolkit_task") result = tool_task(arguments, ctx);
    else if (name == "toolkit_search") result = tool_search(arguments, ctx);
    else if (name == "toolkit_fetch") result = tool_fetch(arguments, ctx);
    else if (name == "toolkit_fleet") result = tool_fleet(arguments, ctx);
    else if (name == "toolkit_subagent") result = tool_subagent(arguments, ctx);
#ifdef TEA_AGENT_ANDROID
    else if (name == "toolkit_phone") result = tool_phone(arguments, ctx);
#endif
    else if (mcp_ && starts_with(name, "mcp__")) result = tool_mcp(name, arguments, ctx);
    else {
      result.ok = false;
      result.output = "error: unknown tool '" + name + "'";
    }
  } catch (const std::exception& e) {
    result.ok = false;
    result.output = std::string("error: tool threw an exception: ") + e.what();
  }
  // A failed tool answers in the standard shape: a code, what happened and
  // what to do about it. The tools write their own sentences; this is where
  // the sentence is given a code and a hint, so the model's next step can be
  // a right one.
  if (!result.ok) tool_error_finalize(&result);
  // Everything a tool hands back ends up in a JSON document: the model request,
  // the session file, the event stream. The JSON serialiser refuses bytes that
  // are not valid UTF-8, so a binary file, a command that prints raw bytes or
  // a Latin-1 file name used to kill the whole turn with
  // "invalid UTF-8 byte at index N". Replace what cannot be encoded instead.
  result.output = sanitize_utf8(result.output);
  return result;
}

}  // namespace tea
