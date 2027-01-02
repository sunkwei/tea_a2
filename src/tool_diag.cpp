// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tool_diag.cpp -- the catalog of the diagnostics a tool call can answer with.
#include "tool_diag.h"

#include "tools.h"
#include "util.h"

#include <algorithm>

namespace tea {

namespace {

/// One catalog entry: the diagnostic plus the fragments of a message that
/// identify it. The fragments are how a free-text error is recognised - the
/// tools write their own sentences, and the catalog says which of them mean
/// the same thing.
struct Entry {
  std::vector<std::string> fragments;
  ToolError error;
};

/// Build one entry. Written as a function rather than as a braced list
/// because a list has to count the members exactly, and a wrong count is a
/// compile error in a file nobody reads twice.
Entry entry(std::vector<std::string> fragments, const char* code, const char* message,
            const char* hint, bool retryable) {
  Entry e;
  e.fragments = std::move(fragments);
  e.error.code = code;
  e.error.message = message;
  e.error.hint = hint;
  e.error.retryable = retryable;
  return e;
}

std::vector<Entry> build_catalog() {
  std::vector<Entry> entries;

  // The argument errors: the model filled the call wrong.
  entries.push_back(entry({"is required", "needs '", "needs an argument"}, "missing_argument",
                          "an argument the tool needs was not given",
                          "send the argument the schema of the tool lists as required", true));
  entries.push_back(entry(
      {"must be a number", "must be a boolean", "must be an integer", "must be a string",
       "must be an array", "must be an object", "must be between", "must be at most",
       "must be an http", "must be an ip", "must be true or false", "must not contain"},
      "bad_type", "an argument has a value the tool cannot use",
      "send the argument in the type and range its schema names", true));
  entries.push_back(entry({"is not one of", "unsupported op", "unknown action", "not a valid",
                           "must be pending", "op must be update"},
                          "bad_enum", "an argument has a value the tool does not accept",
                          "use one of the values the schema lists", true));
  entries.push_back(entry({"looks like", "unknown argument"}, "unknown_argument",
                          "the call carries an argument the tool does not have",
                          "send only the arguments the schema of the tool lists", true));
  // The schema check itself: the message says which argument was wrong, so
  // the catalog adds no hint of its own - but the code is the one a program
  // branches on, and the call is worth retrying.
  entries.push_back(entry({}, "invalid_arguments",
                          "the arguments do not fit the schema of the tool", "", true));

  // The places: the path is not where the tool may write.
  entries.push_back(entry({"escapes the workspace"}, "path_escapes_workspace",
                          "the path is outside the workspace",
                          "use a path inside the workspace root, or ask for the directory to be "
                          "granted",
                          false));
  entries.push_back(entry({"file not found", "path not found", "directory not found",
                           "no picture with that fingerprint", "no such step"},
                          "file_not_found", "the file or the step does not exist",
                          "list the directory (or op=list) to see what is there", false));
  entries.push_back(entry({"not a regular file"}, "not_a_file", "the path is not a regular file",
                          "read the directory listing to see what is there", false));
  entries.push_back(entry({"not a directory"}, "not_a_directory", "the path is not a directory",
                          "list the parent directory to see what is there", false));
  entries.push_back(entry({"is a directory", "target is a directory"}, "is_a_directory",
                          "the path is a directory, not a file",
                          "write to a file inside it, or delete it first", false));
  entries.push_back(entry({"not empty"}, "directory_not_empty", "the directory still has files in it",
                          "delete the files inside it, or pass recursive=true", false));
  entries.push_back(entry({"a file with that name exists"}, "already_exists",
                          "something with that name is already there",
                          "write to another name, or delete the old one first", false));
  entries.push_back(entry({"refusing to delete"}, "protected_path", "this path is not the tool's to delete",
                          "delete something inside the workspace instead", false));
  entries.push_back(entry({"is not an image any more"}, "not_an_image",
                          "the file behind this fingerprint is not a picture",
                          "load the file again to see what it is now", false));

  // The stage: this turn may not do that.
  entries.push_back(entry({"read-only", "does not modify files"}, "read_only_stage",
                          "this stage of the turn may not change anything",
                          "do the change in a stage that may write, or ask for one", false));
  entries.push_back(entry({"may not use the tool"}, "tool_not_allowed",
                          "this turn may not use that tool",
                          "use a tool the caller of the turn allowed", false));
  entries.push_back(entry({"forbids it"}, "exec_fenced", "the policy of the turn forbids this command",
                          "run one of the commands the policy allows", false));
  entries.push_back(entry({"does not allow it"}, "exec_not_allowed",
                          "the policy of the turn allows other commands only",
                          "run one of the commands the policy allows", false));
  entries.push_back(entry({"could not start the command"}, "exec_failed",
                          "the command could not be started at all",
                          "check the command and the shell it asks for", true));

  // The surroundings: nothing is there to work with.
  entries.push_back(entry({"cannot read", "cannot write", "cannot delete", "cannot create directory",
                           "cannot store the image", "cannot be read"},
                          "io_error", "the file system refused the change",
                          "check the path and the permissions, then try again", true));
  entries.push_back(entry({"has no api_key configured", "has no usable api_url", "does not support"},
                          "provider_not_configured", "the provider behind this tool is not set up",
                          "set the api_key and the api_url of the provider, or use another one",
                          false));
  entries.push_back(entry({"no configuration is active", "no fleet service is configured",
                           "no mcp server is configured"},
                          "not_configured", "the service this tool talks to is not configured",
                          "configure it, or use the tool that does not need it", false));
  entries.push_back(entry({"no workspace is active"}, "no_workspace", "no workspace is active",
                          "run the turn in a workspace", false));
  entries.push_back(entry({"no session is active"}, "no_session", "no session is active",
                          "run the turn in a session", false));
  entries.push_back(entry({"at most", "the list already has"}, "limit_exceeded",
                          "there is more of it than the tool takes",
                          "send fewer items at once - the limit is in the message", true));
  entries.push_back(entry({"only one step may be"}, "invalid_state",
                          "the list is in a state this call cannot change",
                          "mark the running step 'done' first, then set the next one 'active'",
                          true));

  // The world outside: the same call may work later.
  entries.push_back(entry({"did not answer", "refused the request", "unexpected response shape"},
                          "upstream_error", "the service the tool talks to did not answer",
                          "try again in a moment", true));
  entries.push_back(entry({"timed out", "timeout"}, "timeout", "the command ran out of time",
                          "raise the timeout, or run a smaller piece of the work", true));
  entries.push_back(entry({"cancelled by user", "was interrupted"}, "cancelled",
                          "the turn was stopped before this finished",
                          "the work may be half done - look at the state before continuing", true));
  entries.push_back(entry({"tool-call budget", "web-tool budget for this turn"}, "budget_exhausted",
                          "the turn has used up its tool-call budget",
                          "answer with what you have; the next turn continues", false));
  entries.push_back(entry({"approval policy denied", "did not run: denied"}, "approval_denied",
                          "a person refused this action", "do something else, or ask again", false));
  entries.push_back(entry({"does not declare vision support"}, "vision_unsupported",
                          "the model in use cannot see images",
                          "describe the picture in words, or switch to a model with vision", false));
  entries.push_back(entry({"arguments are not valid json"}, "invalid_json_arguments",
                          "the arguments of the call are not valid JSON",
                          "send the arguments as one JSON object", true));
  entries.push_back(entry({"unknown tool"}, "unknown_tool", "there is no tool with that name",
                          "use one of the tools of this agent", false));

  return entries;
}

const std::vector<Entry>& entries() {
  static const std::vector<Entry>* table = new std::vector<Entry>(build_catalog());
  return *table;
}

}  // namespace

const std::vector<ToolError>& tool_error_catalog() {
  static const std::vector<ToolError>* catalog = new std::vector<ToolError>([] {
    std::vector<ToolError> out;
    for (const Entry& e : entries()) out.push_back(e.error);
    return out;
  }());
  return *catalog;
}

const ToolError* tool_error_info(const std::string& code) {
  for (const Entry& e : entries()) {
    if (e.error.code == code) return &e.error;
  }
  return nullptr;
}

const ToolError* tool_error_classify(const std::string& message) {
  const std::string lower = to_lower(message);
  for (const Entry& e : entries()) {
    for (const std::string& fragment : e.fragments) {
      // An empty fragment would match every message - the entry that has
      // none is there for its code, not for its text.
      if (fragment.empty()) continue;
      if (lower.find(to_lower(fragment)) != std::string::npos) return &e.error;
    }
  }
  return nullptr;
}

void tool_fail_with(ToolResult* result, const std::string& code, const std::string& message,
                     const std::string& hint) {
  if (!result) return;
  result->ok = false;
  std::string text = message;
  if (text.rfind("error:", 0) != 0) text = "error: " + text;
  const ToolError* info = tool_error_info(code);
  const std::string the_hint = hint.empty() && info ? info->hint : hint;
  if (!the_hint.empty()) text += "\nhint: " + the_hint;
  result->output = text;

  nlohmann::json err = nlohmann::json::object();
  err["code"] = code;
  err["message"] = message.rfind("error:", 0) == 0 ? trim(message.substr(6)) : message;
  err["hint"] = the_hint;
  err["retryable"] = (info ? info->retryable : false);
  result->meta["error"] = err;
}

void tool_fail(ToolResult* result, const std::string& code, const std::string& message) {
  tool_fail_with(result, code, message, std::string());
}

void tool_error_finalize(ToolResult* result) {
  if (!result || result->ok) return;
  // An explicit code is always better than one guessed from the text.
  if (result->meta.is_object() && result->meta.contains("error")) return;
  const std::string text = result->output;
  if (text.rfind("error:", 0) != 0) return;  // not a failure sentence
  const ToolError* info = tool_error_classify(text);
  const std::string code = info ? info->code : "tool_failed";
  const std::string hint = info ? info->hint : std::string();
  std::string body = text;
  if (!hint.empty() && body.find("\nhint: ") == std::string::npos) {
    body += "\nhint: " + hint;
  }
  result->output = body;
  nlohmann::json err = nlohmann::json::object();
  err["code"] = code;
  err["message"] = trim(text.substr(6));
  err["hint"] = hint;
  err["retryable"] = (info ? info->retryable : false);
  result->meta["error"] = err;
}

}  // namespace tea
