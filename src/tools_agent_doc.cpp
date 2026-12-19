// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tools_agent_doc.cpp -- the agent.md: the notes the agent keeps about itself.
#include "tools_internal.h"

#include "command.h"
#include "http.h"
#include "log.h"
#include "util.h"

namespace tea {

// ---------------------------------------------------------------------------
// toolkit_agent_doc
//
// agent.md is the workspace's experience log: what the agent learned about THIS
// project and would want to know next session (pitfalls, non-obvious commands,
// scripts it wrote, conventions). It is NOT injected into the prompt any more
// (2026-12-19 cache decision: the durable memory notes are the only memory that
// rides in the tail block) - the model reads it on demand with op=read. Appends
// are still capped because a runaway log would blow up op=read and any caller
// that does pull it in; op=replace exists so the model can compact the file
// instead of growing it forever.

namespace {

}  // namespace

ToolResult tool_agent_doc(const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  if (!ctx.workspace) {
    result.output = "error: no workspace is active";
    return result;
  }
  const std::string op = to_lower(trim(arg_str(args, "op", "read")));
  std::string err;

  if (op == "read") {
    bool truncated = false;
    const std::string doc = ctx.workspace->load_agent_doc(&truncated);
    result.ok = true;
    result.output = doc.empty() ? std::string("(agent.md is empty)") : doc;
    if (truncated) result.output += "\n... [truncated at the file size limit]";
    result.meta["path"] = ctx.workspace->agent_doc_file();
    result.meta["bytes"] = static_cast<long long>(doc.size());
    return result;
  }
  if (op == "append") {
    const std::string text = arg_str(args, "text");
    if (trim(text).empty()) {
      result.output = "error: 'text' is required for op=append";
      return result;
    }
    if (!ctx.workspace->append_agent_doc(text, &err)) {
      result.output = "error: " + err;
      return result;
    }
    result.ok = true;
    result.meta["path"] = ctx.workspace->agent_doc_file();
    result.meta["bytes"] = static_cast<long long>(file_size(ctx.workspace->agent_doc_file()));
    result.output = "appended to agent.md (" + std::to_string(file_size(ctx.workspace->agent_doc_file())) +
                    " bytes)";
    return result;
  }
  if (op == "replace") {
    const std::string text = arg_str(args, "content");
    if (trim(text).empty()) {
      // Wiping the file is a real operation, but it should be spelled out
      // rather than triggered by a missing/empty argument.
      result.output = "error: 'content' is required for op=replace (use op=read first, then send the "
                      "compacted document)";
      return result;
    }
    if (!ctx.workspace->save_agent_doc(text, &err)) {
      result.output = "error: " + err;
      return result;
    }
    result.ok = true;
    result.meta["path"] = ctx.workspace->agent_doc_file();
    result.meta["bytes"] = static_cast<long long>(file_size(ctx.workspace->agent_doc_file()));
    result.output = "replaced agent.md (" + std::to_string(file_size(ctx.workspace->agent_doc_file())) +
                    " bytes)";
    return result;
  }
  if (op == "scripts") {
    // The reusable half of "reuse what a previous session built": what is in
    // .tea_agent_run/scripts/ right now, newest first.
    const std::string dir = ctx.workspace->scripts_dir();
    std::vector<DirEntryInfo> entries;
    if (!list_directory(dir, &entries, &err)) {
      result.output = "error: cannot list " + dir + ": " + err;
      return result;
    }
    if (entries.empty()) {
      result.ok = true;
      result.output = "(no scripts yet in .tea_agent_run/scripts/)";
      return result;
    }
    std::sort(entries.begin(), entries.end(),
              [](const DirEntryInfo& a, const DirEntryInfo& b) { return a.mtime > b.mtime; });
    std::ostringstream out;
    for (std::size_t i = 0; i < entries.size(); ++i) {
      out << (entries[i].is_dir ? "dir  " : "file ") << entries[i].name << "  ("
          << entries[i].size << " bytes, " << entries[i].mtime << ")\n";
    }
    out << "Run them with toolkit_exec, e.g. `sh .tea_agent_run/scripts/<name>`.";
    result.ok = true;
    result.output = out.str();
    result.meta["dir"] = dir;
    result.meta["count"] = static_cast<long long>(entries.size());
    return result;
  }
  result.output = "error: unsupported op '" + op + "' (use read|append|replace|scripts)";
  return result;
}

std::vector<ToolDef> agent_doc_tool_defs() {
  std::vector<ToolDef> defs;
  auto add = [&defs](const char* name, const std::string& description,
                  const char* schema) {
    defs.push_back(make_tool_def(name, description, schema));
  };
add("toolkit_agent_doc",
      "Read and maintain THIS workspace's experience log at .tea_agent_run/agent.md. It is "
      "NOT injected into the prompt any more (the durable memory notes are): read it with "
      "op=read when you want what earlier sessions learned about this workspace. It survives "
      "across sessions, so it is where durable, project-specific knowledge belongs: pitfalls "
      "you hit, non-obvious build/test commands, scripts you wrote under "
      ".tea_agent_run/scripts/, conventions to follow next time. Not for user preferences or "
      "one-off task state - use toolkit_memory for those (those notes ARE injected). "
      "Keep it an INDEX, not a document: one line per topic - a short description and WHERE THE "
      "DETAIL LIVES (a file, a section heading, a memory note); the detail belongs in the place "
      "you point at. "
      "op=read returns the document; op=append adds one dated entry; op=replace rewrites the "
      "whole document (use it to merge/drop stale entries when appending complains about the "
      "size limit); op=scripts lists reusable scripts. 读取/维护工作区经验文件 agent.md。",
      R"JSON({
      "type": "object",
      "properties": {
        "op": { "type": "string", "enum": ["read", "append", "replace", "scripts"] },
        "text": {
          "type": "string",
          "description": "For op=append: one terse entry (a pitfall, a command, a script path). Multi-line is allowed but keep it short."
        },
        "content": {
          "type": "string",
          "description": "For op=replace: the complete new document, usually the result of compacting what op=read returned."
        }
      },
      "required": ["op"]
    })JSON");
  return defs;
}

}  // namespace tea
