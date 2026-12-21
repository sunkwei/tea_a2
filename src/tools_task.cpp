// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tools_task.cpp -- the task this turn belongs to: the progress, and the question the user
/// has to answer.
#include "tools_internal.h"

#include "command.h"
#include "http.h"
#include "log.h"
#include "util.h"

namespace tea {

namespace {

}  // namespace

ToolResult tool_task(const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  const std::string op = to_lower(trim(arg_str(args, "op", "update")));

  if (op == "list" || op == "get") {
    // The queue lives in the task server (sched/task_server.py); this process
    // does not keep task records - it only says what it is doing.
    result.output =
        "this agent does not keep the task queue: it only reports on the task it is working on. "
        "The queue (enqueue, status, results) is served by the task server.";
    return result;
  }
  if (op != "update") {
    result.output = "error: op must be update";
    return result;
  }

  const bool has_progress = args.contains("progress");
  int progress = 0;
  if (has_progress) {
    if (!args["progress"].is_number()) {
      result.output = "error: 'progress' must be a number (0-100)";
      return result;
    }
    progress = args["progress"].get<int>();
    if (progress < 0 || progress > 100) {
      result.output = "error: 'progress' must be between 0 and 100";
      return result;
    }
  }
  const std::string note = trim(arg_str(args, "note"));
  const std::string question = trim(arg_str(args, "question"));
  bool needs_confirmation = false;
  if (args.contains("needs_confirmation")) {
    if (!args["needs_confirmation"].is_boolean()) {
      result.output = "error: 'needs_confirmation' must be true or false";
      return result;
    }
    needs_confirmation = args["needs_confirmation"].get<bool>();
  }

  // The report is the arguments of this very call: the task server reads them
  // from the turn's event stream and puts them in the task record. This side
  // only says it out loud, so the transcript shows what was reported.
  std::string label;
  if (ctx.task_id && !ctx.task_id->empty()) label = *ctx.task_id + ": ";
  if (has_progress) label += "progress " + std::to_string(progress) + "%";
  if (!note.empty()) label += (label.empty() ? "" : " - ") + note;
  if (needs_confirmation) {
    label += (label.empty() ? "" : " - ");
    label += question.empty() ? "waiting for the user" : ("waiting for the user: " + question);
  }
  result.ok = true;
  result.output = label.empty() ? "reported (nothing new)" : label;
  return result;
}

std::vector<ToolDef> task_tool_defs() {
  std::vector<ToolDef> defs;
  auto add = [&defs](const char* name, const std::string& description,
                  const char* schema) {
    defs.push_back(make_tool_def(name, description, schema));
  };
add("toolkit_task",
      "Report on the task this turn belongs to. A task is work that was queued to be done "
      "later; the task server started it and watches it, and the report is what it sees. "
      "Use op=update to report the progress (0-100) and what you just did (note); use "
      "op=update with needs_confirmation=true and a question when the work cannot go on "
      "without the user - the task then waits for an answer instead of being marked done. "
      "汇报任务进度、中间状态，或请求用户确认。",
      R"JSON({
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "op": {
          "type": "string",
          "enum": ["update"],
          "description": "update: report the progress and the intermediate state."
        },
        "progress": {
          "type": "integer",
          "description": "How far the task is, 0-100."
        },
        "note": {
          "type": "string",
          "description": "What you just did - the intermediate state, one line."
        },
        "needs_confirmation": {
          "type": "boolean",
          "description": "true when the work cannot go on without the user. The task then waits for an answer."
        },
        "question": {
          "type": "string",
          "description": "What the user has to answer, when needs_confirmation is true."
        }
      },
      "required": ["op"]
    })JSON");
  return defs;
}

}  // namespace tea
