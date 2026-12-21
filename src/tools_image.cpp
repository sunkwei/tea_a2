// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tools_image.cpp -- the image the model has to see.
#include "tools_internal.h"

#include "command.h"
#include "http.h"
#include "log.h"
#include "util.h"

namespace tea {

// ---------------------------------------------------------------------------
// toolkit_load_image
//
// The only way an image used to enter a conversation was a human pasting one:
// toolkit_file returns bytes as text, which a vision model cannot read. This
// tool takes a path, verifies the file really is an image (by magic bytes, not
// by extension), copies it under .tea_agent_run/artifacts/images/ - so later
// edits or deletions of the source cannot break the stored session, and /raw
// can serve it back to the UI - and hands the attachment to the agent loop,
// which appends it as a follow-up user message. Tool results themselves are
// text-only in the OpenAI wire format, so that follow-up is the only place an
// image can ride on.
// ---------------------------------------------------------------------------

namespace {

constexpr std::size_t kMaxLoadedImageBytes = 8u * 1024u * 1024u;

}  // namespace

ToolResult tool_load_image(const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  if (!ctx.workspace) {
    result.output = "error: no workspace is active";
    return result;
  }
  if (ctx.model && !ctx.model->supports_vision) {
    result.output =
        "error: the active model does not declare vision support (supports_vision: false), so "
        "an attached image would be dropped. Describe what you need in text, or switch to a "
        "vision-capable model first.";
    return result;
  }
  const std::string requested = arg_str(args, "path");
  if (trim(requested).empty()) {
    result.output = "error: 'path' is required";
    return result;
  }
  std::string err;
  const std::string path = ctx.workspace->resolve_path(requested, &err);
  if (path.empty()) {
    result.output = "error: " + err;
    return result;
  }
  if (!path_is_file(path)) {
    result.output = path_exists(path) ? "error: not a regular file: " + requested
                                      : "error: file not found: " + requested;
    return result;
  }
  std::string bytes;
  bool too_big = false;
  // Bytes, not text: read_file() trims a trailing byte that looks like the
  // start of a multi-byte character, and a JPEG ends with FF D9 - the copy
  // would lose its last byte and the provider would reject the picture.
  if (!read_file_binary(path, &bytes, kMaxLoadedImageBytes + 1, &too_big) || too_big ||
      bytes.size() > kMaxLoadedImageBytes) {
    result.output = "error: " + requested + " is larger than " +
                    human_size(kMaxLoadedImageBytes) +
                    ", which is the per-image limit; downscale it first (e.g. with the "
                    "`convert`/`magick` or `sips` command, or ffmpeg) and load that.";
    return result;
  }
  if (bytes.empty()) {
    result.output = "error: " + requested + " is empty";
    return result;
  }
  const char* mime = sniff_image_mime(bytes);
  if (!mime) {
    result.output = "error: " + requested +
                    " is not a PNG, JPEG, GIF or WebP image (checked by content, not by name). "
                    "Use toolkit_file to read text files.";
    return result;
  }

  // Copy, do not reference: the source is the user's file and it may be
  // regenerated, moved or deleted while the session still refers to it. The
  // copy is named after the fingerprint of its bytes, so the same picture is
  // stored once and a fingerprint names the file.
  std::string stored_path;
  std::string stored_sha;
  int stored_width = 0;
  int stored_height = 0;
  std::string store_error;
  if (!ctx.workspace->store_picture("images", bytes, mime, &stored_path, &stored_sha,
                                     &stored_width, &stored_height, &store_error)) {
    result.output = "error: cannot store the image: " + store_error;
    return result;
  }

  ImageAttachment att;
  att.mime = mime;
  // Workspace-relative: the session file stays portable and /raw can serve it.
  att.path = stored_path;
  att.sha256 = stored_sha;
  att.width = stored_width;
  att.height = stored_height;
  att.bytes = static_cast<long long>(bytes.size());

  result.ok = true;
  result.images.push_back(att);
  result.meta = nlohmann::json::object();
  result.meta["path"] = att.path;
  result.meta["source"] = ctx.workspace->display_path(path);
  result.meta["mime"] = att.mime;
  result.meta["bytes"] = static_cast<long long>(bytes.size());
  const std::string note = arg_str(args, "note");
  result.output = "loaded image " + att.path + " (" + mime + ", " + human_size(bytes.size()) +
                  ") from " + ctx.workspace->display_path(path) +
                  "; it is attached to the conversation as an image you can see.";
  if (!trim(note).empty()) result.output += " note: " + trim(note);
  return result;
}

std::vector<ToolDef> image_tool_defs() {
  std::vector<ToolDef> defs;
  auto add = [&defs](const char* name, const std::string& description,
                  const char* schema) {
    defs.push_back(make_tool_def(name, description, schema));
  };
add("toolkit_load_image",
      "Load an image file from disk (PNG, JPEG, GIF or WebP) and attach it to the conversation "
      "so you can actually look at it. Use this whenever the answer depends on seeing a "
      "picture: a screenshot, a UI mock, a chart, a photo, the output of an image-based test. "
      "toolkit_file cannot do this - it returns bytes as text. The file is copied into "
      ".tea_agent_run/artifacts/images/ (so later edits or deletions of the source do not "
      "break the session) and appears in the next request as an image. Requires a model with "
      "vision support. 从磁盘加载图片并附加到对话中，让模型真正“看到”它。",
      R"JSON({
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "path": {
          "type": "string",
          "description": "Image file to load. Relative paths resolve against the workspace root."
        },
        "note": {
          "type": "string",
          "description": "Optional reason to show next to the image, e.g. what to look for."
        }
      },
      "required": ["path"]
    })JSON");
  return defs;
}

}  // namespace tea
