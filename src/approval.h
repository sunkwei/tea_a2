// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-only
// approval.h -- the approval gate: what an action may do without a human.
//
// The rules travel with the turn (the caller decides what needs a person),
// and the gate is checked **before** the action runs - never after. A rule
// that says "ask" means: the action waits for a person; it does not run
// first and ask afterwards.
//
// The rule table is a list of rules, each one a matcher plus a decision:
//
//     {"id": "delete", "tools": ["toolkit_file"],
//      "patterns": ["op=delete"], "action": "ask",
//      "reason": "deleting files needs a human", "timeout_ms": 900000}
//
// `tools` are the tools the rule covers (empty covers every tool; a name
// ending in "*" covers its family, e.g. "mcp__*"), `patterns`
// are substrings of the action text (the command of toolkit_exec, "op=..."
// of toolkit_file) - one of them is enough for the rule to match. `action`
// is "allow" / "ask" / "deny". A deny wins over an ask, an ask wins over an
// allow. A rule's `id` is its name: it is what an "always allow" decision
// remembers.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace tea {

/// What the rules say about one action.
enum class ApprovalAction {
  kAllow,  ///< run it, nobody is asked
  kAsk,    ///< a human has to decide first
  kDeny,   ///< it does not run at all
};

/// What a human decided about one action.
enum class ApprovalOutcome {
  kAllowOnce,   ///< do it this time
  kAllowAlways, ///< do it, and never ask again for this rule
  kDeny,        ///< do not do it
  kTimeout,     ///< nobody answered in time - do not do it
  kCancelled,   ///< the turn was stopped while it waited
};

/// The name of an outcome, as it travels over the wire.
const char* approval_outcome_name(ApprovalOutcome outcome);

/// One rule of the approval table.
struct ApprovalRule {
  /// The rule's name. It is what an "always allow" decision remembers.
  std::string id;
  /// The tools this rule covers (empty => every tool).
  std::vector<std::string> tools;
  /// Substrings of the action text that make the rule match (empty => the
  /// rule matches every call of the tool).
  std::vector<std::string> patterns;
  /// What the rule says: "allow" / "ask" / "deny".
  ApprovalAction action = ApprovalAction::kAllow;
  /// What the human is told ("why does this need me?").
  std::string reason;
  /// How long the gate waits for an answer (0 => the table's timeout).
  long long timeout_ms = 0;
};

/// The whole table of one turn.
struct ApprovalPolicy {
  std::vector<ApprovalRule> rules;
  /// What happens to an action no rule covers ("allow" / "ask" / "deny").
  ApprovalAction default_action = ApprovalAction::kAllow;
  /// The gate's own timeout (0 => kDefaultApprovalTimeoutMs).
  long long timeout_ms = 0;

  bool empty() const { return rules.empty(); }

  /// Whether this table decides anything at all: a table with no rules and
  /// an "allow" default gates nothing. A default of ask or deny is a policy
  /// even when no rule is listed.
  bool enforces() const {
    return !rules.empty() || default_action != ApprovalAction::kAllow;
  }
};

/// The verdict of the gate for one action.
struct ApprovalVerdict {
  ApprovalAction action = ApprovalAction::kAllow;
  /// The rule that decided it (empty => the default decided it).
  std::string rule_id;
  /// The rule's reason (or the default's).
  std::string reason;
  /// The timeout the gate should use for this action.
  long long timeout_ms = 0;
};

/// How long the gate waits when nobody said otherwise: 15 minutes. Long
/// enough for a person to notice, short enough that a forgotten approval
/// does not keep a worker thread forever.
constexpr long long kDefaultApprovalTimeoutMs = 15 * 60 * 1000;

/// What the mechanism layer asks the human about.
struct ApprovalRequest {
  /// The id the answer comes back with.
  std::string approval_id;
  /// The tool that wants to run.
  std::string tool;
  /// What it wants to do (the tool's arguments).
  nlohmann::json arguments;
  /// The rule that asked.
  std::string rule_id;
  /// Why the human is asked (the rule's reason).
  std::string reason;
  /// How long the gate waits for an answer.
  long long timeout_ms = 0;
};

/// The gate the mechanism layer waits at: it publishes the request, blocks
/// until a human answers, and returns what they decided. The caller fills
/// in the request; the gate fills in nothing - the id is already there.
using ApprovalGate = std::function<ApprovalOutcome(const ApprovalRequest&)>;

/// Reads the rule table out of a request body (`policy.approvals`).
/// Returns false and fills `error` when the table does not make sense.
bool parse_approval_policy(const nlohmann::json& spec, ApprovalPolicy* out, std::string* error);

/// The text a rule's patterns are matched against: the command of
/// toolkit_exec, "op=... path=..." of toolkit_file, the tool's name and its
/// arguments as JSON otherwise. Comparison is case-insensitive.
std::string approval_action_text(const std::string& tool, const nlohmann::json& arguments);

/// What the table says about this action.
ApprovalVerdict approval_verdict(const ApprovalPolicy& policy, const std::string& tool,
                                  const nlohmann::json& arguments);

/// The rules a person said "always allow" to on this machine (a JSON list of
/// rule ids, kept in a file under ~/.tea_agent). A missing file is an empty
/// list, not an error.
std::vector<std::string> load_always_allowed_rules(const std::string& path);

/// Remembers one rule id as "always allow". The file is written atomically
/// (a temp file renamed over it); returns false when it could not be written.
bool remember_always_allowed_rule(const std::string& path, const std::string& rule_id);

}  // namespace tea
