// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tools_remote.cpp -- the other machines: the fleet of agents and the MCP servers.
#include "tools_internal.h"

#include "command.h"
#include "http.h"
#include "log.h"
#include "mcp.h"
#include "util.h"

namespace tea {

// ---------------------------------------------------------------------------
// toolkit_fleet -- the school server's hands on its 40 devices
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// the MCP tools
//
// The tools of an MCP server are published as `mcp__<server>__<tool>`, so the
// model sees them as one more tool of the agent. The result is the text the
// server returned; an image block becomes an attachment of the conversation,
// exactly like the one toolkit_load_image produces.

namespace {

}  // namespace

/// One JSON request to the fleet service. The fleet service holds the device
/// inventory, the daily collection and the batch jobs; this tool only asks.
ToolResult tool_fleet(const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  if (!ctx.config) {
    result.output = "error: no configuration is active";
    return result;
  }
  const Settings& st = ctx.config->settings;
  if (st.fleet_url.empty()) {
    result.output =
        "error: no fleet service is configured (set fleet_url in the settings, or "
        "TEA_AGENT_FLEET_URL)";
    return result;
  }

  std::string base = st.fleet_url;
  while (!base.empty() && base.back() == '/') base.pop_back();

  const std::string action = arg_str(args, "action", "status");
  nlohmann::json payload = nlohmann::json::object();
  std::string path = "/api/fleet/status";
  std::string method = "GET";

  if (action == "status") {
    path = "/api/fleet/status";
  } else if (action == "devices") {
    path = "/api/fleet/devices";
  } else if (action == "report") {
    path = "/api/fleet/report";
  } else if (action == "collect") {
    // Collect now. It is a fleet-wide sweep, so it takes a while - the
    // fleet service answers when the devices have all answered.
    path = "/api/fleet/collect";
    method = "POST";
    payload = nlohmann::json::object();
  } else if (action == "exec" || action == "upgrade") {
    path = action == "exec" ? "/api/fleet/exec" : "/api/fleet/upgrade";
    method = "POST";
    payload = nlohmann::json::object();
    const std::string package = arg_str(args, "package");
    const std::string command = arg_str(args, "command");
    if (action == "upgrade") {
      if (package.empty()) {
        result.output = "error: 'package' is required for an upgrade";
        return result;
      }
      payload["package"] = package;
    } else {
      if (command.empty()) {
        result.output = "error: 'command' is required";
        return result;
      }
      payload["command"] = command;
    }
    // The selectors: which devices the job touches.
    if (args.contains("groups") && args["groups"].is_array()) {
      payload["groups"] = args["groups"];
    }
    if (args.contains("devices") && args["devices"].is_array()) {
      payload["devices"] = args["devices"];
    }
    if (args.contains("labels") && args["labels"].is_object()) {
      payload["labels"] = args["labels"];
    }
    // The rollout policy. The defaults are the careful ones: one canary
    // device, small batches, and a pause between them.
    payload["canary"] = arg_int(args, "canary", action == "upgrade" ? 1 : 0);
    payload["batch_size"] = arg_int(args, "batch_size", action == "upgrade" ? 5 : 0);
    payload["pause_s"] = arg_int(args, "pause_s", action == "upgrade" ? 30 : 0);
    payload["max_failure_rate"] = arg_double(args, "max_failure_rate", 0.0);
    payload["timeout_s"] = arg_int(args, "timeout_s", action == "upgrade" ? 600 : 120);
    const std::string verify = arg_str(args, "verify");
    if (!verify.empty()) payload["verify"] = verify;
    const std::string rollback = arg_str(args, "rollback");
    if (!rollback.empty()) payload["rollback"] = rollback;
    if (arg_bool(args, "dry_run", false)) payload["dry_run"] = true;
  } else if (action == "ask") {
    // The multi-level path: the DEVICE's own agent answers, with the
    // device's own provider and its own context.
    const std::string prompt = arg_str(args, "prompt");
    if (prompt.empty()) {
      result.output = "error: 'prompt' is required";
      return result;
    }
    path = "/api/fleet/ask";
    method = "POST";
    payload = nlohmann::json::object();
    payload["prompt"] = prompt;
    if (args.contains("groups") && args["groups"].is_array()) payload["groups"] = args["groups"];
    if (args.contains("devices") && args["devices"].is_array()) payload["devices"] = args["devices"];
    payload["timeout_s"] = arg_int(args, "timeout_s", 300);
  } else {
    result.output = "error: unknown action '" + action +
                    "' (status, devices, report, collect, exec, upgrade, ask)";
    return result;
  }

  HttpRequest req;
  req.method = method;
  req.url = base + path;
  if (method == "POST") {
    req.body = dump_json(payload);
    req.content_type = "application/json";
  }
  if (!st.fleet_token.empty()) {
    req.headers.push_back(HttpHeader{"Authorization", "Bearer " + st.fleet_token});
  }
  // A fleet job on 40 devices is not a web request: it needs minutes, not
  // the seconds an LLM call gets.
  req.connect_timeout_ms = 10000;
  req.read_timeout_ms = 900000;
  // A fleet job can run for minutes; the turn's stop flag has to reach the
  // wait, or 中断 would leave the turn hanging on the fleet service.
  req.cancel = ctx.cancel;
  result.meta["timeout_ms"] = req.read_timeout_ms;

  LOG_INFO("toolkit_fleet: ", method, " ", path);
  const HttpResponse resp = http_perform(req);
  if (resp.aborted || (req.cancel != nullptr && req.cancel->load())) {
    result.cancelled = true;
    result.meta["cancelled"] = true;
    result.output =
        "cancelled by user: the turn was interrupted while the fleet request was in flight";
    return result;
  }
  result.meta["url"] = req.url;
  result.meta["status"] = resp.status;
  result.meta["elapsed_ms"] = resp.elapsed_ms;
  if (!resp.ok) {
    result.output = "error: the fleet service did not answer: " +
                    (resp.error.empty() ? ("HTTP " + std::to_string(resp.status)) : resp.error);
    return result;
  }
  if (resp.status != 200) {
    // The service answers errors in the envelope shape; show the message.
    std::string message = resp.body;
    try {
      nlohmann::json parsed = nlohmann::json::parse(resp.body);
      if (parsed.contains("message") && parsed["message"].is_string()) {
        message = parsed["message"].get<std::string>();
      }
    } catch (const std::exception&) {
      // not JSON: the raw body is the message
    }
    result.output = "error: the fleet service refused the request (HTTP " +
                    std::to_string(resp.status) + "): " + truncate_utf8(message, 2000);
    return result;
  }
  // The envelope's data is what the model wants; the wrapper is noise.
  std::string body = resp.body;
  try {
    nlohmann::json parsed = nlohmann::json::parse(resp.body);
    if (parsed.contains("data")) {
      body = dump_json(parsed["data"]);
    }
  } catch (const std::exception&) {
    // not JSON: pass it through as it is
  }
  bool truncated = false;
  result.output = limit_output(body, static_cast<std::size_t>(st.max_tool_output), &truncated);
  result.truncated = truncated;
  result.ok = true;
  return result;
}

ToolResult tool_mcp(const std::string& name, const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  if (!ctx.mcp) {
    result.ok = false;
    result.output = "error: no MCP server is configured";
    return result;
  }
  McpCallResult call;
  std::string err;
  if (!ctx.mcp->call(name, args, &call, &err, ctx.cancel)) {
    result.ok = false;
    // A cancelled MCP call is not a broken tool: say the same thing the
    // built-in tools say, so the model (and the transcript) reads it the
    // same way.
    if (err == "cancelled by user") {
      result.cancelled = true;
      result.meta["cancelled"] = true;
      result.output =
          "cancelled by user: the turn was interrupted while this MCP tool was running";
      return result;
    }
    result.output = "error: " + err;
    return result;
  }
  result.ok = !call.is_error;
  result.output = call.text;
  if (ctx.mcp) result.meta["timeout_ms"] = ctx.mcp->timeout_ms_for(name);
  if (call.is_error) {
    result.output = "the MCP tool reported an error: " + result.output;
  }
  result.meta = nlohmann::json::object();
  result.meta["mcp_tool"] = name;

  // Images the server sent along: they are stored in the workspace and
  // attached to the conversation, so a model that can see them gets them.
  for (std::size_t i = 0; i < call.images.size(); ++i) {
    std::string bytes;
    if (!base64_decode(call.images[i].first, &bytes) || bytes.empty()) {
      result.output += "\n(the MCP server sent an image that could not be decoded)";
      continue;
    }
    const char* sniffed = sniff_image_mime(bytes);
    if (!sniffed) {
      result.output += "\n(the MCP server sent an image in a format this agent cannot show)";
      continue;
    }
    if (!ctx.workspace) {
      result.output +=
          "\n(the MCP server sent an image, but this turn has no workspace to store it in)";
      continue;
    }
    std::string stored_path;
    std::string stored_sha;
    int stored_width = 0;
    int stored_height = 0;
    std::string store_error;
    if (!ctx.workspace->store_picture("images", bytes, sniffed, &stored_path, &stored_sha,
                                       &stored_width, &stored_height, &store_error)) {
      result.output += "\n(cannot store the image the MCP server sent: " + store_error + ")";
      continue;
    }
    ImageAttachment att;
    att.mime = sniffed;
    att.path = stored_path;
    att.sha256 = stored_sha;
    att.width = stored_width;
    att.height = stored_height;
    att.bytes = static_cast<long long>(bytes.size());
    result.images.push_back(att);
    result.meta["path"] = att.path;
    result.output += "\n(the MCP server also sent an image: " + att.path + ")";
  }
  return result;
}

std::vector<ToolDef> remote_tool_defs() {
  std::vector<ToolDef> defs;
  auto add = [&defs](const char* name, const std::string& description,
                  const char* schema) {
    defs.push_back(make_tool_def(name, description, schema));
  };
add("toolkit_fleet",
      "Manage the group of devices this server looks after (the school fleet). Actions: "
      "status (how every device is), devices (the inventory), report (today's report), "
      "collect (ask every device how it is, now), exec (run a command on the selected "
      "devices), upgrade (upgrade a package on them), ask (let each device's OWN agent "
      "answer a prompt - they think with their own context). The exec and upgrade actions "
      "take a rollout policy: canary (try this many devices first and stop if they fail), "
      "batch_size (devices per batch), pause_s (seconds between batches), max_failure_rate "
      "(stop the run when the failure rate is over this), verify (a command that must "
      "succeed afterwards) and rollback (a command that undoes the change). "
      "运维机群：查看设备状态、下发批量命令、滚动升级。",
      R"JSON({
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "action": {
          "type": "string",
          "enum": ["status", "devices", "report", "collect", "exec", "upgrade", "ask"],
          "description": "What to do."
        },
        "command": {
          "type": "string",
          "description": "The command to run on the devices (action=exec)."
        },
        "package": {
          "type": "string",
          "description": "The package to upgrade (action=upgrade). The package manager is detected on the device."
        },
        "prompt": {
          "type": "string",
          "description": "The question to ask the devices' own agents (action=ask)."
        },
        "groups": {
          "type": "array",
          "items": {"type": "string"},
          "description": "Only the devices in these groups. Empty = every device."
        },
        "devices": {
          "type": "array",
          "items": {"type": "string"},
          "description": "Only these devices, by name."
        },
        "labels": {
          "type": "object",
          "description": "Only the devices with these labels, e.g. room=A."
        },
        "canary": {
          "type": "integer",
          "description": "Try this many devices first; if they fail, leave the rest alone. Default 1 for an upgrade, 0 otherwise."
        },
        "batch_size": {
          "type": "integer",
          "description": "How many devices per batch. Default 5 for an upgrade, 0 (all at once) otherwise."
        },
        "pause_s": {
          "type": "integer",
          "description": "Seconds to wait between batches. Default 30 for an upgrade."
        },
        "max_failure_rate": {
          "type": "number",
          "description": "Stop the run when the failure rate is over this (0 = never stop)."
        },
        "timeout_s": {
          "type": "integer",
          "description": "How long one command may take on one device. Default 600 for an upgrade, 120 otherwise."
        },
        "verify": {
          "type": "string",
          "description": "A command that must succeed after the change; a device that fails it counts as failed."
        },
        "rollback": {
          "type": "string",
          "description": "A command that undoes the change, run on the devices that failed."
        },
        "dry_run": {
          "type": "boolean",
          "description": "Show what would happen without touching a device."
        }
      },
      "required": ["action"]
    })JSON");
  return defs;
}

}  // namespace tea
