// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tools_search.cpp -- the search: the workspace index and the conversation history.
#include "tools_internal.h"

#include "command.h"
#include "http.h"
#include "log.h"
#include "util.h"

namespace tea {

// ---------------------------------------------------------------------------
// toolkit_workspace_search
//
// A literal-string search over the workspace: file names and file content.
// The query is compared byte for byte - no regular expression, no glob, no
// fuzzy matching. `exact` switches to whole-string equality (完全匹配).
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// toolkit_history_search
//
// Search what happened in this workspace before: the session titles, what was
// said, what was thought, what was called - and the trajectory, where a
// command's output lives. The query is compared byte for byte (no regular
// expression, no glob); `exact` asks for a whole-string match (完全匹配).

namespace {

/// The query of a search tool call, checked once for both search tools: the
/// workspace has to be active and the query has to say something.
bool search_query_or_error(const nlohmann::json& args, const ToolContext& ctx,
                           std::string* query_text, ToolResult* result) {
  if (!ctx.workspace) {
    result->output = "error: no workspace is active";
    return false;
  }
  *query_text = trim(arg_str(args, "query"));
  if (query_text->empty()) {
    result->output = "error: 'query' is required";
    return false;
  }
  return true;
}

/// Mark a search result ok, record the hit count and cut the text to the
/// workspace's tool-output budget.
void finish_search_result(ToolResult* result, const ToolContext& ctx, std::size_t matches,
                          bool found_truncated, const std::string& text) {
  result->ok = true;
  result->meta["matches"] = static_cast<long long>(matches);
  result->meta["truncated"] = found_truncated;
  std::size_t limit =
      ctx.workspace ? static_cast<std::size_t>(ctx.workspace->settings().max_tool_output) : 131072u;
  bool truncated = false;
  result->output = limit_output(text, limit, &truncated);
  result->truncated = truncated;
}

}  // namespace

ToolResult tool_workspace_search(const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  std::string query_text;
  if (!search_query_or_error(args, ctx, &query_text, &result)) return result;

  SearchQuery query;
  query.text = query_text;
  query.subpath = trim(arg_str(args, "path"));
  const std::string scope = to_lower(trim(arg_str(args, "scope", "both")));
  if (scope == "name" || scope == "names" || scope == "path") {
    query.names = true;
    query.content = false;
  } else if (scope == "content" || scope == "text" || scope == "body") {
    query.names = false;
    query.content = true;
  } else if (scope == "both" || scope.empty()) {
    query.names = true;
    query.content = true;
  } else {
    // An unknown scope is a mistake, not something to guess: say so instead of
    // quietly searching something else than what was asked for.
    result.output = "error: scope must be one of: name, content, both (got '" + scope + "')";
    return result;
  }
  query.whole = arg_bool(args, "exact", false);
  query.case_sensitive = arg_bool(args, "case_sensitive", false);
  // regex=true: the query is a pattern, and a pattern matches file content
  // only. The scope asked for is ignored on purpose - asking for a pattern
  // and getting file names back would be a quiet lie.
  query.regex = arg_bool(args, "regex", false);
  if (query.regex) {
    query.names = false;
    query.content = true;
  }
  const long long wanted = arg_int(args, "max_results", 50);
  if (wanted > 0) {
    query.max_results = static_cast<std::size_t>(wanted > 200 ? 200 : wanted);
  }

  const SearchResults found = ctx.workspace->search(query);
  if (!found.error.empty()) {
    result.ok = false;
    result.output = "error: " + found.error;
    return result;
  }
  std::ostringstream out;
  out << found.hits.size() << (found.hits.size() == 1 ? " match" : " matches") << " for \""
      << query_text << "\" in " << ctx.workspace->root() << " (scope="
      << (query.regex ? "content (regex)" : (query.names && query.content ? "both" : (query.names ? "name" : "content")))
      << ", " << (query.whole ? "exact" : "substring") << ", "
      << (query.case_sensitive ? "case-sensitive" : "case-insensitive") << "; scanned "
      << found.files_scanned << " files)";
  if (found.truncated) out << "\n[more results exist: the search hit its limit]";
  if (found.files_skipped) out << "\n[some files were skipped: too big or binary]";
  for (std::size_t i = 0; i < found.hits.size(); ++i) {
    const SearchHit& hit = found.hits[i];
    out << "\n\n" << hit.path;
    if (hit.hits > 0) out << "  (" << hit.hits << (hit.hits == 1 ? " line)" : " lines)");
    for (std::size_t k = 0; k < hit.samples.size(); ++k) {
      const int line_no = (k < hit.lines.size()) ? hit.lines[k] : 0;
      out << "\n  " << line_no << ": " << hit.samples[k];
    }
  }
  finish_search_result(&result, ctx, found.hits.size(), found.truncated, out.str());
  return result;
}

ToolResult tool_history_search(const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  std::string query_text;
  if (!search_query_or_error(args, ctx, &query_text, &result)) return result;

  HistoryQuery query;
  query.text = query_text;
  const std::string scope = to_lower(trim(arg_str(args, "scope", "all")));
  if (scope == "title" || scope == "titles") {
    query.titles = true;
    query.messages = false;
    query.trajectory = false;
  } else if (scope == "messages" || scope == "message" || scope == "transcript") {
    query.titles = false;
    query.messages = true;
    query.trajectory = false;
  } else if (scope == "trajectory" || scope == "trace") {
    query.titles = false;
    query.messages = false;
    query.trajectory = true;
  } else if (scope == "all" || scope.empty()) {
    query.titles = true;
    query.messages = true;
    query.trajectory = true;
  } else {
    result.output =
        "error: scope must be one of: all, title, messages, trajectory (got '" + scope + "')";
    return result;
  }
  query.whole = arg_bool(args, "exact", false);
  query.case_sensitive = arg_bool(args, "case_sensitive", false);
  const long long wanted = arg_int(args, "max_results", 20);
  if (wanted > 0) {
    query.max_results = static_cast<std::size_t>(wanted > 100 ? 100 : wanted);
  }

  const HistoryResults found = ctx.workspace->search_history(query);
  std::ostringstream out;
  out << found.hits.size() << (found.hits.size() == 1 ? " session" : " sessions")
      << " matched \"" << query_text << "\" in " << ctx.workspace->root() << " (scope=" << scope
      << ", " << (query.whole ? "exact" : "substring") << ", "
      << (query.case_sensitive ? "case-sensitive" : "case-insensitive") << "; scanned "
      << found.sessions_scanned << " sessions)";
  if (found.truncated) out << "\n[more sessions exist: the search hit its limit]";
  if (found.sessions_skipped) out << "\n[some sessions were too big to read]";
  for (std::size_t i = 0; i < found.hits.size(); ++i) {
    const HistoryHit& hit = found.hits[i];
    out << "\n\n" << hit.session_id << "  " << (hit.title.empty() ? "(no title)" : hit.title)
        << "  (" << hit.hits << (hit.hits == 1 ? " hit)" : " hits)");
    if (!hit.updated_at.empty()) out << "  " << hit.updated_at;
    for (std::size_t s = 0; s < hit.snippets.size(); ++s) {
      const HistorySnippet& snip = hit.snippets[s];
      out << "\n  [" << snip.kind;
      if (!snip.role.empty()) out << "/" << snip.role;
      if (!snip.tool.empty()) out << "/" << snip.tool;
      out << "] " << snip.text;
    }
  }
  finish_search_result(&result, ctx, found.hits.size(), found.truncated, out.str());
  return result;
}

std::vector<ToolDef> search_tool_defs() {
  std::vector<ToolDef> defs;
  auto add = [&defs](const char* name, const std::string& description,
                  const char* schema) {
    defs.push_back(make_tool_def(name, description, schema));
  };
add("toolkit_workspace_search",
      "Search the workspace for a literal string: file names and file content. The query is "
      "compared byte for byte - no glob, no fuzzy matching. scope=name "
      "matches the path, scope=content matches the text inside the files, scope=both (default) "
      "does both. exact=true asks for a whole-string match (完全匹配): the path (or file name) "
      "has to equal the query, or the whole line has to equal it. Use it when you know the "
      "exact name you are looking for; leave it off for a normal search. "
      "regex=true treats the query as a regular expression (ECMAScript syntax) and matches it "
      "against file CONTENT only (file names are not matched by a pattern); the pattern may "
      "be at most 256 characters and a complex one can be slow - narrow it with path. "
      "在工作区里搜文件与内容（完全字符串匹配）；regex=true 时按正则匹配文件内容。",
      R"JSON({
      "type": "object",
      "properties": {
        "query": {
          "type": "string",
          "description": "The literal string to look for (compared byte for byte)."
        },
        "scope": {
          "type": "string",
          "enum": ["both", "name", "content"],
          "description": "What to match: file names, file content, or both (default both)."
        },
        "exact": {
          "type": "boolean",
          "description": "true => whole-string match (完全匹配) instead of 'contains'."
        },
        "case_sensitive": {
          "type": "boolean",
          "description": "true => case matters (default: it does not)."
        },
        "path": {
          "type": "string",
          "description": "Search only this subdirectory of the workspace (relative path)."
        },
        "regex": {
          "type": "boolean",
          "description": "true => the query is a regular expression (ECMAScript syntax), matched against file content only. At most 256 characters."
        },
        "max_results": {
          "type": "integer",
          "description": "Maximum number of hits to return (default 50)."
        }
      },
      "required": ["query"]
    })JSON");
add("toolkit_history_search",
      "Search what happened in this workspace before: the session titles, what was said, what "
      "was thought, what was called - and the trajectory, where a command's output lives. The "
      "query is a literal string compared byte for byte (no regular expression, no glob). "
      "scope=all (default) | title | messages | trajectory. exact=true asks for a whole-string "
      "match (完全匹配). Use it when the user asks \"did we talk about X\" or \"where did I see "
      "that error\". "
      "在历史对话与轨迹里搜索（完全字符串匹配）。",
      R"JSON({
      "type": "object",
      "properties": {
        "query": {
          "type": "string",
          "description": "The literal string to look for (compared byte for byte)."
        },
        "scope": {
          "type": "string",
          "enum": ["all", "title", "messages", "trajectory"],
          "description": "Where to look: the session titles, the transcript, the trajectory, or all."
        },
        "exact": {
          "type": "boolean",
          "description": "true => whole-string match (完全匹配) instead of 'contains'."
        },
        "case_sensitive": {
          "type": "boolean",
          "description": "true => case matters (default: it does not)."
        },
        "max_results": {
          "type": "integer",
          "description": "Maximum number of sessions to return (default 20)."
        }
      },
      "required": ["query"]
    })JSON");
  return defs;
}

}  // namespace tea
