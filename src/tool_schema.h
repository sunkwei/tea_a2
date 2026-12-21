// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tool_schema.h -- the arguments of a tool call, checked against the schema
// the tool declares.
//
// The schema of a tool is what the model was shown, so it is also what the
// call is checked against: a call that does not fit the schema never runs.
// That turns "the tool did something with a half-understood argument" into
// "the tool said what was wrong with the call".
//
// Not a public header: it is an internal one.
#pragma once

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace tea {

/// One thing that is wrong with the arguments of a tool call.
struct SchemaIssue {
  /// The argument at fault ("op", "content", "tasks[0].prompt").
  std::string field;
  /// One line: what is wrong with it.
  std::string problem;
};

/// Check the arguments of a tool call against the schema of the tool.
///
/// The subset of JSON Schema the tools use: type, required, properties,
/// items, enum and additionalProperties=false. The check is deliberately
/// forgiving where the tool's own readers are forgiving (a number where a
/// string is expected, a numeric string where a number is expected) and
/// strict where the reader would silently take the value for something else
/// ("recursive": "true" read as false, "timeout_ms": "abc" read as the
/// default).
std::vector<SchemaIssue> check_tool_arguments(const nlohmann::json& schema,
                                              const nlohmann::json& arguments);

/// The issues as the sentence the model reads: what is wrong, and what to
/// send instead.
std::string describe_schema_issues(const std::string& tool_name,
                                   const std::vector<SchemaIssue>& issues);

/// The diagnostic code that fits the complaints: a missing argument, a value
/// of the wrong type, a value the tool does not accept and an argument the
/// tool does not have are four different things. A program that branches on
/// the code should not have to read the sentence to tell them apart.
std::string schema_issue_code(const std::vector<SchemaIssue>& issues);

}  // namespace tea
