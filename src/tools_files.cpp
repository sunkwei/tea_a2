// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tools_files.cpp -- the files of the workspace: read, write, list, stat, mkdir, delete, move.
#include "tools_internal.h"

#include "command.h"
#include "http.h"
#include "log.h"
#include "util.h"

namespace tea {

// ---------------------------------------------------------------------------
// toolkit_file
// ---------------------------------------------------------------------------

namespace {

std::string rel_or_abs(const Workspace& ws, const std::string& absolute) {
  return ws.display_path(absolute);
}

ToolResult tool_read(const std::string& path, const ToolContext& ctx, const nlohmann::json& args) {
  ToolResult result;
  if (!ctx.workspace || !ctx.config) {
    result.output = "error: no workspace is active";
    return result;
  }
  if (!path_is_file(path)) {
    result.output = path_exists(path) ? "error: not a regular file: " + path
                                      : "error: file not found: " + path;
    return result;
  }
  const long long requested = arg_int(args, "max_bytes", 0);
  std::size_t limit = requested > 0 ? static_cast<std::size_t>(requested)
                                    : static_cast<std::size_t>(ctx.workspace->settings().max_tool_output);
  std::string content;
  bool truncated = false;
  if (!read_file(path, &content, limit, &truncated)) {
    result.output = "error: cannot read " + path;
    return result;
  }
  result.ok = true;
  result.truncated = truncated;
  result.output = content;
  if (truncated) {
    result.output += "\n... [file truncated at " + std::to_string(limit) + " bytes; total " +
                     std::to_string(file_size(path)) + " bytes]";
  }
  result.meta["size"] = file_size(path);
  result.meta["truncated"] = truncated;
  return result;
}

ToolResult tool_write(const std::string& path, const ToolContext& ctx, const nlohmann::json& args,
                      bool append) {
  ToolResult result;
  if (!ctx.workspace) {
    result.output = "error: no workspace is active";
    return result;
  }
  const std::string content = arg_str(args, "content");
  std::string err;
  // The pages of the memory layers have a ceiling: they are read back into
  // the context, so a page that grew without a bound is a page that eats the
  // window. The API holds them to the same ceiling - a limit only the API
  // knows about is a limit the agent walks around.
  if (ctx.workspace) {
    const std::size_t ceiling = ctx.workspace->page_write_ceiling(path);
    if (ceiling > 0) {
      std::size_t total = content.size();
      if (append) total += static_cast<std::size_t>(file_size(path));
      if (total > ceiling) {
        result.output = "error: the page would be " + std::to_string(total) +
                        " bytes; the ceiling is " + std::to_string(ceiling) +
                        " bytes (" + std::to_string(ceiling / 1024) +
                        " KB) - keep what happened and what got in the way, and let the rest go";
        return result;
      }
    }
  }
  const std::string parent = path_parent(path);
  if (!parent.empty() && !make_dirs(parent)) {
    result.output = "error: cannot create directory " + parent;
    return result;
  }
  if (path_exists(path) && path_is_dir(path)) {
    result.output = "error: target is a directory: " + path;
    return result;
  }
  if (!write_file(path, content, append, &err)) {
    result.output = "error: " + err;
    return result;
  }
  result.ok = true;
  const std::string verb = append ? "appended" : "wrote";
  result.output = verb + " " + std::to_string(content.size()) + " bytes to " +
                  rel_or_abs(*ctx.workspace, path) + " (" + std::to_string(file_size(path)) +
                  " bytes total)";
  result.meta["bytes"] = static_cast<long long>(content.size());
  result.meta["size"] = file_size(path);
  // Structured attribution for the turn trajectory: the exact path the tool
  // wrote and the byte count it reported, not something inferred later.
  result.meta["file_op"] = append ? "append" : "write";
  result.meta["path"] = rel_or_abs(*ctx.workspace, path);
  return result;
}

ToolResult tool_list(const std::string& path, const ToolContext& ctx) {
  ToolResult result;
  if (!path_is_dir(path)) {
    result.output = path_exists(path) ? "error: not a directory: " + path
                                      : "error: directory not found: " + path;
    return result;
  }
  std::vector<DirEntryInfo> entries;
  std::string err;
  if (!list_directory(path, &entries, &err)) {
    result.output = "error: " + err;
    return result;
  }
  std::ostringstream out;
  out << entries.size() << " entr" << (entries.size() == 1 ? "y" : "ies") << " in "
      << (ctx.workspace ? rel_or_abs(*ctx.workspace, path) : path) << "\n";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    const DirEntryInfo& e = entries[i];
    char line[512];
    if (e.is_dir) {
      std::snprintf(line, sizeof(line), "[dir ]          %s", e.name.c_str());
    } else {
      std::snprintf(line, sizeof(line), "[file] %9llu  %s", static_cast<unsigned long long>(e.size),
                    e.name.c_str());
    }
    out << line << "\n";
  }
  std::size_t limit =
      ctx.workspace ? static_cast<std::size_t>(ctx.workspace->settings().max_tool_output) : 131072u;
  bool truncated = false;
  result.output = limit_output(out.str(), limit, &truncated);
  result.truncated = truncated;
  result.ok = true;
  result.meta["count"] = static_cast<long long>(entries.size());
  return result;
}

ToolResult tool_stat(const std::string& path) {
  ToolResult result;
  if (!path_exists(path)) {
    result.output = "error: path not found: " + path;
    return result;
  }
  nlohmann::json j = nlohmann::json::object();
  j["path"] = path;
  j["type"] = path_is_dir(path) ? "dir" : "file";
  j["size"] = file_size(path);
  j["mtime"] = file_mtime_iso(path);
  result.output = dump_json(j, 2);
  result.ok = true;
  return result;
}

}  // namespace

ToolResult tool_file(const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  if (!ctx.workspace) {
    result.output = "error: no workspace is active";
    return result;
  }
  const std::string op = to_lower(trim(arg_str(args, "op")));
  const std::string raw_path = arg_str(args, "path");
  if (op.empty()) {
    result.output = "error: 'op' is required (read|write|append|list|mkdir|delete|move|stat)";
    return result;
  }
  if (raw_path.empty()) {
    result.output = "error: 'path' is required";
    return result;
  }
  std::string err;
  const std::string path = ctx.workspace->resolve_path(raw_path, &err);
  if (path.empty()) {
    result.output = "error: " + err;
    return result;
  }

  // A read-only stage (see role.h): the file may be read and listed, but
  // nothing is created, changed or removed. The guarantee is here, not in the
  // prompt.
  if (ctx.read_only) {
    const bool mutating = op == "write" || op == "append" || op == "mkdir" ||
                           op == "delete" || op == "move";
    if (mutating) {
      result.output = "error: this stage is read-only - '" + op +
                      "' is not allowed here (the role of this turn does not modify files)";
      return result;
    }
  }

  if (op == "read") return tool_read(path, ctx, args);
  if (op == "write") return tool_write(path, ctx, args, false);
  if (op == "append") return tool_write(path, ctx, args, true);
  if (op == "list") return tool_list(path, ctx);
  if (op == "stat") return tool_stat(path);

  if (op == "mkdir") {
    if (path_exists(path)) {
      result.ok = path_is_dir(path);
      result.output = result.ok ? "directory already exists: " + rel_or_abs(*ctx.workspace, path)
                                : "error: a file with that name exists: " + path;
      return result;
    }
    if (!make_dirs(path)) {
      result.output = "error: cannot create directory " + path;
      return result;
    }
    result.ok = true;
    result.output = "created directory " + rel_or_abs(*ctx.workspace, path);
    return result;
  }

  if (op == "delete") {
    if (!path_exists(path)) {
      result.output = "error: path not found: " + path;
      return result;
    }
    // The workspace root itself, and every directory above it, stay: a turn
    // that deleted its own workspace would take the session files, the logs
    // and the memory with it.
    if (path == ctx.workspace->root()) {
      result.output = "error: refusing to delete the workspace root itself";
      return result;
    }
    if (path_is_within(ctx.workspace->root(), path)) {
      result.output = "error: refusing to delete a directory that contains the workspace root";
      return result;
    }
    const bool recursive = arg_bool(args, "recursive", false);
    if (path_is_dir(path) && !recursive) {
      std::vector<DirEntryInfo> entries;
      std::string list_err;
      if (list_directory(path, &entries, &list_err) && !entries.empty()) {
        result.output = "error: directory is not empty; pass recursive=true to delete it";
        return result;
      }
    }
    if (!remove_path(path, path_is_dir(path) && recursive, &err)) {
      result.output = "error: cannot delete " + path + ": " + err;
      return result;
    }
    result.ok = true;
    result.output = "deleted " + rel_or_abs(*ctx.workspace, path);
    result.meta["file_op"] = "delete";
    result.meta["path"] = rel_or_abs(*ctx.workspace, path);
    return result;
  }

  if (op == "move") {
    const std::string raw_dest = arg_str(args, "dest");
    if (raw_dest.empty()) {
      result.output = "error: 'dest' is required for op=move";
      return result;
    }
    const std::string dest = ctx.workspace->resolve_path(raw_dest, &err);
    if (dest.empty()) {
      result.output = "error: " + err;
      return result;
    }
    if (!path_exists(path)) {
      result.output = "error: path not found: " + path;
      return result;
    }
    if (!move_path(path, dest, &err)) {
      result.output = "error: " + err;
      return result;
    }
    result.ok = true;
    result.output = "moved " + rel_or_abs(*ctx.workspace, path) + " -> " +
                    rel_or_abs(*ctx.workspace, dest);
    result.meta["file_op"] = "move";
    result.meta["path"] = rel_or_abs(*ctx.workspace, path);
    result.meta["dest"] = rel_or_abs(*ctx.workspace, dest);
    return result;
  }

  result.output = "error: unsupported op '" + op + "'";
  return result;
}

std::vector<ToolDef> files_tool_defs() {
  std::vector<ToolDef> defs;
  auto add = [&defs](const char* name, const std::string& description,
                  const char* schema) {
    defs.push_back(make_tool_def(name, description, schema));
  };
add("toolkit_file",
      "Read, write and manage files inside the workspace. Operations: read (return file "
      "content), write (create/overwrite), append, list (directory listing), mkdir, delete, move, "
      "stat. Relative paths resolve against the workspace root. Binary files (images) come back "
      "as bytes as text - use toolkit_load_image when you need to actually see a picture. "
      "One thing the schema cannot check: writing over a file that is running right now fails "
      "with ETXTBSY - write to a new name and rename it into place instead. "
      "文件读写与目录操作。",
      R"JSON({
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "op": {
          "type": "string",
          "enum": ["read", "write", "append", "list", "mkdir", "delete", "move", "stat"],
          "description": "The operation to perform."
        },
        "path": {
          "type": "string",
          "description": "Target path, relative to the workspace root (or absolute inside it)."
        },
        "content": {
          "type": "string",
          "description": "Content to write. Required for op=write and op=append."
        },
        "dest": {
          "type": "string",
          "description": "Destination path. Required for op=move."
        },
        "recursive": {
          "type": "boolean",
          "description": "For op=delete: allow deleting a non-empty directory."
        },
        "max_bytes": {
          "type": "integer",
          "description": "For op=read: maximum number of bytes to return."
        }
      },
      "required": ["op", "path"]
    })JSON");
  return defs;
}

}  // namespace tea
