// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tools_exec.cpp -- the shell: one command on this machine, and the fence around it.
#include "tools_internal.h"

#include "command.h"
#include "http.h"
#include "tool_diag.h"
#include "log.h"
#include "output_filter.h"
#include "util.h"

namespace tea {

// ---------------------------------------------------------------------------
// toolkit_exec
// ---------------------------------------------------------------------------

namespace {

/// Does the command match the pattern? A pattern is a prefix: "npm *" means
/// "npm" followed by anything, "git status" means exactly that.
bool exec_pattern_matches(const std::string& pattern, const std::string& command) {
  std::string p = trim(pattern);
  if (p.empty()) return false;
  if (p.back() != '*') return command == p;
  p.pop_back();                       // the star
  p = trim(p);
  if (p.empty()) return true;         // "*" matches everything
  if (command == p) return true;
  // "npm *" must not match "npmfoo": the word has to end there.
  if (p.back() == ' ') return command.compare(0, p.size(), p) == 0;
  return command.compare(0, p.size(), p) == 0 && command.size() > p.size() &&
         command[p.size()] == ' ';
}

/// The commands the policy allows, as one line.
std::string allowed_patterns(const std::vector<std::string>& allow) {
  std::string out;
  for (std::size_t i = 0; i < allow.size(); ++i) {
    if (i) out += ", ";
    out += allow[i];
  }
  return out.empty() ? "(none)" : out;
}

}  // namespace

bool exec_command_allowed(const ExecPolicy& policy, const std::string& command,
                          std::string* why, std::string* code) {
  if (why) why->clear();
  if (code) code->clear();
  if (policy.empty()) return true;
  const std::string cmd = trim(command);
  for (std::size_t i = 0; i < policy.deny.size(); ++i) {
    if (exec_pattern_matches(policy.deny[i], cmd)) {
      if (why) {
        *why = "the policy of this turn forbids it (denied: " + policy.deny[i] +
               "). The commands this turn may run are: " + allowed_patterns(policy.allow);
      }
      if (code) *code = "exec_fenced";
      return false;
    }
  }
  if (policy.allow.empty()) return true;
  for (std::size_t i = 0; i < policy.allow.size(); ++i) {
    if (exec_pattern_matches(policy.allow[i], cmd)) return true;
  }
  if (why) {
    *why = "the policy of this turn does not allow it (allowed: " + allowed_patterns(policy.allow) +
           ")";
  }
  if (code) *code = "exec_not_allowed";
  return false;
}

ToolResult tool_exec(const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  const std::string command = arg_str(args, "command");
  if (trim(command).empty()) {
    result.output = "error: 'command' is required";
    return result;
  }
  if (!ctx.workspace || !ctx.config) {
    result.output = "error: no workspace is active";
    return result;
  }
  // The fence: what this turn may run. Without a policy nothing is fenced
  // (the open semantics stay); with one, a command that is not allowed does
  // not run at all.
  if (ctx.exec_policy != nullptr && !ctx.exec_policy->empty()) {
    std::string why;
    std::string code;
    if (!exec_command_allowed(*ctx.exec_policy, command, &why, &code)) {
      tool_fail(&result, code, why);
      result.meta["command"] = command;
      result.meta["fenced"] = true;
      LOG_WARN("toolkit_exec: the policy fenced the command: ", sanitize_for_terminal(command));
      return result;
    }
  }
  // The stage's own fence (the role of this turn): the turn's policy and the
  // role's policy both have to allow the command.
  if (ctx.exec_policy_role != nullptr && !ctx.exec_policy_role->empty()) {
    std::string why;
    std::string code;
    if (!exec_command_allowed(*ctx.exec_policy_role, command, &why, &code)) {
      tool_fail(&result, code, why);
      result.meta["command"] = command;
      result.meta["fenced"] = true;
      LOG_WARN("toolkit_exec: the role fenced the command: ", sanitize_for_terminal(command));
      return result;
    }
  }

  CommandOptions options;
  options.command = command;
  // The trajectory records the command (never a guessed path list) as what this
  // tool touched; `command` is also the only thing an exec result can honestly
  // report.
  result.meta["command"] = command;
  options.tmp_dir = ctx.workspace->tmp_dir();
  options.shell = arg_str(args, "shell", ctx.workspace->settings().shell);
  options.timeout_ms = static_cast<int>(arg_int(args, "timeout_ms", ctx.workspace->settings().command_timeout_ms));
  if (options.timeout_ms < 1000) options.timeout_ms = 1000;
  // The turn's wall clock is a ceiling for the command too: a build that runs
  // past the end of the budget must not keep the turn alive past it.
  if (ctx.deadline_ms > 0) {
    const long long left = ctx.deadline_ms - now_ms();
    if (left < options.timeout_ms) {
      options.timeout_ms = static_cast<int>(left > 1000 ? left : 1000);
      result.meta["budget_deadline"] = true;
    }
  }
  // The same number the UI is told about, so "the command was given 180 s"
  // and "the command had 180 s" are the same sentence.
  result.meta["timeout_ms"] = options.timeout_ms;
  options.max_output_bytes = static_cast<std::size_t>(ctx.workspace->settings().max_tool_output);
  options.utf8_console = ctx.workspace->settings().utf8_console;
  // Who is asking, and who has already been asked: a command that drives
  // another tea_a2 puts this in the X-A2-Chain header, and the instance that
  // receives it refuses a request it has already served (see docs/peer.md).
  options.env.push_back({"TEA_A2_INSTANCE", tea::a2_instance_id()});
  options.env.push_back({"TEA_A2_CHAIN",
                         ctx.a2_chain.empty() ? tea::a2_instance_id() : ctx.a2_chain});
  // The command can be interrupted: the user asking to stop the turn must not
  // have to wait for a long build to finish.
  options.cancel = ctx.cancel;

  const std::string cwd_arg = arg_str(args, "cwd");
  if (!cwd_arg.empty()) {
    std::string err;
    const std::string resolved = ctx.workspace->resolve_path(cwd_arg, &err);
    if (resolved.empty()) {
      result.output = "error: " + err;
      return result;
    }
    options.cwd = resolved;
  } else {
    options.cwd = ctx.workspace->root();
  }

  LOG_INFO("toolkit_exec: ", sanitize_for_terminal(command));
  const CommandResult run = run_command(options);

  std::ostringstream out;
  if (!run.ok) {
    out << "error: could not start the command: " << run.error;
    result.output = out.str();
    return result;
  }
  out << "[shell: " << run.shell_used << "]";
  if (run.cancelled) out << " [interrupted by the user]";
  if (run.timed_out) out << " [timed out after " << options.timeout_ms << "ms]";
  out << " [exit code: " << run.exit_code << "]\n";
  if (run.output.empty()) {
    out << "(no output)";
  } else {
    out << run.output;
  }

  result.ok = (run.exit_code == 0) && !run.timed_out && !run.cancelled;
  result.truncated = run.output_truncated;

  // Reduce the output according to what it is: a build log keeps its diagnostics
  // and loses the progress noise, everything else keeps head and tail.
  const Settings& st = ctx.workspace->settings();
  OutputFilterOptions fopts;
  fopts.max_bytes = static_cast<std::size_t>(st.max_tool_output);
  if (st.tool_output_max_lines > 0) {
    fopts.max_lines = static_cast<std::size_t>(st.tool_output_max_lines);
  }
  const FilteredOutput filtered = filter_tool_output(command, out.str(), fopts);
  result.output = filtered.text;
  result.truncated = result.truncated || filtered.changed;
  if (filtered.changed) {
    result.meta["output_filter"] = filtered.strategy;
    result.meta["dropped_lines"] = static_cast<long long>(filtered.dropped_lines);
    LOG_DEBUG("toolkit_exec: output reduced (", filtered.strategy, "), dropped ",
              filtered.dropped_lines, " lines");
  }
  if (run.cancelled) {
    // An interrupted command is not a failed command: it may have done half of
    // its work. Say so, so the next turn does not assume the work is done -
    // and does not assume it is not done either.
    result.cancelled = true;
    result.output =
        "The command was interrupted by the user after " + std::to_string(run.elapsed_ms) +
        "ms. It may only have run part of the way: whatever it already wrote or changed is "
        "still there, and the rest did not happen.\n" + result.output;
    result.meta["cancelled"] = true;
  }
  result.meta["exit_code"] = run.exit_code;
  result.meta["timed_out"] = run.timed_out;
  result.meta["elapsed_ms"] = run.elapsed_ms;
  return result;
}

std::vector<ToolDef> exec_tool_defs() {
  std::vector<ToolDef> defs;
  auto add = [&defs](const char* name, const std::string& description,
                  const char* schema) {
    defs.push_back(make_tool_def(name, description, schema));
  };
add("toolkit_exec",
      "Run a shell command on the host machine and return its merged stdout/stderr and exit "
      "code. On Windows the command runs through cmd.exe (or PowerShell when shell=\"powershell\"); "
      "on Linux/macOS through sh. Use this for inspecting the environment, building, running tests "
      "and any other system command. One thing the schema cannot check: a command that restarts "
      "the service this session is attached to ends the session with it - start it detached "
      "(setsid/systemd-run) instead. 执行系统命令并返回输出。",
      R"JSON({
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "command": {
          "type": "string",
          "description": "The command line to execute, e.g. \"cmake --build build\" or \"dir /b\"."
        },
        "cwd": {
          "type": "string",
          "description": "Working directory. Relative paths resolve against the workspace root. Defaults to the workspace root."
        },
        "timeout_ms": {
          "type": "integer",
          "description": "Kill the command after this many milliseconds. Default 180000."
        },
        "shell": {
          "type": "string",
          "enum": ["cmd", "powershell", "pwsh", "bash", "sh"],
          "description": "Shell to use. Defaults to the platform default (cmd on Windows, sh elsewhere)."
        }
      },
      "required": ["command"]
    })JSON");
  return defs;
}

}  // namespace tea
