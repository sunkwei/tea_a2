// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "approval.h"

#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>

#include "util.h"

namespace tea {

namespace {

/// Lower-cased, so a rule written in lower case matches a command that
/// shouts. The action text is compared the same way on both sides.
std::string lower(const std::string& text) {
  std::string out = text;
  for (std::size_t i = 0; i < out.size(); ++i) {
    out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
  }
  return out;
}

/// The action of one rule, read out of the request body.
bool parse_action(const std::string& raw, ApprovalAction* out) {
  const std::string text = lower(trim(raw));
  if (text == "allow") {
    *out = ApprovalAction::kAllow;
    return true;
  }
  if (text == "ask") {
    *out = ApprovalAction::kAsk;
    return true;
  }
  if (text == "deny") {
    *out = ApprovalAction::kDeny;
    return true;
  }
  return false;
}

/// The severity of a decision: a deny wins over an ask, an ask wins over an
/// allow. Two rules of the same strength: the first one wins.
int weight(ApprovalAction action) {
  switch (action) {
    case ApprovalAction::kDeny: return 2;
    case ApprovalAction::kAsk: return 1;
    case ApprovalAction::kAllow: return 0;
  }
  return 0;
}

}  // namespace

const char* approval_outcome_name(ApprovalOutcome outcome) {
  switch (outcome) {
    case ApprovalOutcome::kAllowOnce: return "allow_once";
    case ApprovalOutcome::kAllowAlways: return "allow_always";
    case ApprovalOutcome::kDeny: return "deny";
    case ApprovalOutcome::kTimeout: return "timeout";
    case ApprovalOutcome::kCancelled: return "cancelled";
  }
  return "deny";
}

bool parse_approval_policy(const nlohmann::json& spec, ApprovalPolicy* out, std::string* error) {
  if (out == nullptr) return false;
  *out = ApprovalPolicy();
  if (error) error->clear();
  if (spec.is_null()) return true;
  if (!spec.is_object()) {
    if (error) *error = "'policy.approvals' must be an object";
    return false;
  }
  const auto fail = [&](const std::string& message) {
    if (error) *error = message;
    return false;
  };
  for (auto it = spec.begin(); it != spec.end(); ++it) {
    const std::string& key = it.key();
    if (key != "rules" && key != "default_action" && key != "timeout_ms") {
      return fail("unknown approval key '" + key +
                  "' (known: rules, default_action, timeout_ms)");
    }
  }
  if (spec.contains("default_action") && !spec["default_action"].is_null()) {
    if (!spec["default_action"].is_string() ||
        !parse_action(spec["default_action"].get<std::string>(), &out->default_action)) {
      return fail("'policy.approvals.default_action' must be allow, ask or deny");
    }
  }
  if (spec.contains("timeout_ms") && !spec["timeout_ms"].is_null()) {
    if (!spec["timeout_ms"].is_number_integer()) {
      return fail("'policy.approvals.timeout_ms' must be a number of milliseconds");
    }
    out->timeout_ms = spec["timeout_ms"].get<long long>();
    if (out->timeout_ms < 0) return fail("'policy.approvals.timeout_ms' must not be negative");
  }
  if (!spec.contains("rules") || spec["rules"].is_null()) return true;
  if (!spec["rules"].is_array()) {
    return fail("'policy.approvals.rules' must be a list of rules");
  }
  const nlohmann::json& rules = spec["rules"];
  for (std::size_t i = 0; i < rules.size(); ++i) {
    if (!rules[i].is_object()) {
      return fail("'policy.approvals.rules[" + std::to_string(i) + "]' must be an object");
    }
    const nlohmann::json& raw = rules[i];
    for (auto it = raw.begin(); it != raw.end(); ++it) {
      const std::string& key = it.key();
      if (key != "id" && key != "tools" && key != "tool" && key != "patterns" &&
          key != "action" && key != "reason" && key != "timeout_ms") {
        return fail("unknown approval rule key '" + key +
                    "' (known: id, tools, patterns, action, reason, timeout_ms)");
      }
    }
    ApprovalRule rule;
    if (!raw.contains("id") || !raw["id"].is_string() || trim(raw["id"].get<std::string>()).empty()) {
      return fail("'policy.approvals.rules[" + std::to_string(i) + "].id' is required");
    }
    rule.id = trim(raw["id"].get<std::string>());
    // One rule may cover several tools: `tools` is the list, `tool` a
    // single name (kept for a rule written by hand). Empty covers every tool.
    const auto add_tool = [&](const std::string& name) {
      const std::string text = trim(name);
      if (!text.empty() && text != "*") rule.tools.push_back(text);
    };
    if (raw.contains("tools") && !raw["tools"].is_null()) {
      if (!raw["tools"].is_array()) {
        return fail("'policy.approvals.rules[" + std::to_string(i) + "].tools' must be a list");
      }
      for (std::size_t k = 0; k < raw["tools"].size(); ++k) {
        if (!raw["tools"][k].is_string()) {
          return fail("'policy.approvals.rules[" + std::to_string(i) + "].tools' must be strings");
        }
        add_tool(raw["tools"][k].get<std::string>());
      }
    }
    if (raw.contains("tool") && !raw["tool"].is_null()) {
      if (!raw["tool"].is_string()) {
        return fail("'policy.approvals.rules[" + std::to_string(i) + "].tool' must be a string");
      }
      add_tool(raw["tool"].get<std::string>());
    }
    if (raw.contains("patterns") && !raw["patterns"].is_null()) {
      if (!raw["patterns"].is_array()) {
        return fail("'policy.approvals.rules[" + std::to_string(i) + "].patterns' must be a list");
      }
      for (std::size_t k = 0; k < raw["patterns"].size(); ++k) {
        if (!raw["patterns"][k].is_string()) {
          return fail("'policy.approvals.rules[" + std::to_string(i) + "].patterns' must be strings");
        }
        const std::string pattern = trim(raw["patterns"][k].get<std::string>());
        if (!pattern.empty()) rule.patterns.push_back(pattern);
      }
    }
    if (raw.contains("action") && !raw["action"].is_null()) {
      if (!raw["action"].is_string() ||
          !parse_action(raw["action"].get<std::string>(), &rule.action)) {
        return fail("'policy.approvals.rules[" + std::to_string(i) +
                    "].action' must be allow, ask or deny");
      }
    } else {
      // A rule that exists is somebody saying "look at this". Without an
      // explicit action it asks - it does not silently allow.
      rule.action = ApprovalAction::kAsk;
    }
    if (raw.contains("reason") && !raw["reason"].is_null()) {
      if (!raw["reason"].is_string()) {
        return fail("'policy.approvals.rules[" + std::to_string(i) + "].reason' must be a string");
      }
      rule.reason = raw["reason"].get<std::string>();
    }
    if (raw.contains("timeout_ms") && !raw["timeout_ms"].is_null()) {
      if (!raw["timeout_ms"].is_number_integer()) {
        return fail("'policy.approvals.rules[" + std::to_string(i) +
                    "].timeout_ms' must be a number of milliseconds");
      }
      rule.timeout_ms = raw["timeout_ms"].get<long long>();
      if (rule.timeout_ms < 0) {
        return fail("'policy.approvals.rules[" + std::to_string(i) +
                    "].timeout_ms' must not be negative");
      }
    }
    out->rules.push_back(rule);
  }
  return true;
}

std::string approval_action_text(const std::string& tool, const nlohmann::json& arguments) {
  if (tool == "toolkit_exec") {
    if (arguments.is_object() && arguments.contains("command") && arguments["command"].is_string()) {
      return arguments["command"].get<std::string>();
    }
    return "";
  }
  if (tool == "toolkit_file") {
    std::string text;
    if (arguments.is_object()) {
      if (arguments.contains("op") && arguments["op"].is_string()) {
        text = "op=" + arguments["op"].get<std::string>();
      }
      if (arguments.contains("path") && arguments["path"].is_string()) {
        if (!text.empty()) text += " ";
        text += "path=" + arguments["path"].get<std::string>();
      }
    }
    return text;
  }
  // Every other tool: its name and its arguments, so a pattern can speak
  // about what the action would do ("publish", "to": ...), not only about
  // the tool it uses.
  std::string text = tool;
  if (!arguments.is_null() && !arguments.empty()) {
    text += " ";
    text += arguments.dump();
  }
  return text;
}

ApprovalVerdict approval_verdict(const ApprovalPolicy& policy, const std::string& tool,
                                  const nlohmann::json& arguments) {
  ApprovalVerdict verdict;
  verdict.action = policy.default_action;
  verdict.timeout_ms = policy.timeout_ms;
  const std::string text = lower(approval_action_text(tool, arguments));
  const ApprovalRule* best = nullptr;
  for (std::size_t i = 0; i < policy.rules.size(); ++i) {
    const ApprovalRule& rule = policy.rules[i];
    if (!rule.tools.empty()) {
      bool covers = false;
      for (std::size_t k = 0; k < rule.tools.size() && !covers; ++k) {
        const std::string& name = rule.tools[k];
        if (name == tool) {
          covers = true;
        } else if (name.size() > 1 && name[name.size() - 1] == '*' &&
                   tool.compare(0, name.size() - 1, name, 0, name.size() - 1) == 0) {
          // "mcp__*" covers every tool of that family.
          covers = true;
        }
      }
      if (!covers) continue;
    }
    if (!rule.patterns.empty()) {
      bool hit = false;
      for (std::size_t k = 0; k < rule.patterns.size() && !hit; ++k) {
        const std::string pattern = lower(rule.patterns[k]);
        if (!pattern.empty() && text.find(pattern) != std::string::npos) hit = true;
      }
      if (!hit) continue;
    }
    if (best == nullptr || weight(rule.action) > weight(best->action)) best = &rule;
  }
  if (best != nullptr) {
    verdict.action = best->action;
    verdict.rule_id = best->id;
    verdict.reason = best->reason;
    if (best->timeout_ms > 0) verdict.timeout_ms = best->timeout_ms;
  }
  if (verdict.timeout_ms <= 0) verdict.timeout_ms = kDefaultApprovalTimeoutMs;
  return verdict;
}

std::vector<std::string> load_always_allowed_rules(const std::string& path) {
  std::vector<std::string> out;
  if (path.empty()) return out;
  std::ifstream in(path.c_str());
  if (!in) return out;
  std::stringstream buffer;
  buffer << in.rdbuf();
  const nlohmann::json parsed = nlohmann::json::parse(buffer.str(), nullptr, false);
  if (!parsed.is_array()) return out;
  for (std::size_t i = 0; i < parsed.size(); ++i) {
    if (!parsed[i].is_string()) continue;
    const std::string id = trim(parsed[i].get<std::string>());
    if (!id.empty()) out.push_back(id);
  }
  return out;
}

bool remember_always_allowed_rule(const std::string& path, const std::string& rule_id) {
  const std::string id = trim(rule_id);
  if (path.empty() || id.empty()) return false;
  std::vector<std::string> rules = load_always_allowed_rules(path);
  bool found = false;
  for (std::size_t i = 0; i < rules.size(); ++i) {
    if (rules[i] == id) found = true;
  }
  if (found) return true;
  rules.push_back(id);
  nlohmann::json list = nlohmann::json::array();
  for (std::size_t i = 0; i < rules.size(); ++i) list.push_back(rules[i]);
  const std::string temp = path + ".tmp";
  {
    std::ofstream out(temp.c_str(), std::ios::out | std::ios::trunc);
    if (!out) return false;
    out << list.dump(2) << "\n";
    if (!out.good()) return false;
  }
  return std::rename(temp.c_str(), path.c_str()) == 0;
}

}  // namespace tea
