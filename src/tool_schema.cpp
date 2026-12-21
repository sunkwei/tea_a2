// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tool_schema.cpp -- the arguments of a tool call, checked against the schema
// the tool declares.
#include "tool_schema.h"

#include "util.h"

#include <algorithm>
#include <cstdlib>

namespace tea {

namespace {

/// The type of a value as the schema names it ("string", "integer", ...).
/// A JSON null is "null" - and a null argument is the same as an absent one
/// for the tools, so it is not a wrong type.
std::string json_type_of(const nlohmann::json& value) {
  if (value.is_null()) return "null";
  if (value.is_boolean()) return "boolean";
  if (value.is_number()) {
    return value.is_number_integer() ? "integer" : "number";
  }
  if (value.is_string()) return "string";
  if (value.is_array()) return "array";
  if (value.is_object()) return "object";
  return "unknown";
}

/// Can the value be read as this type? The tools read their arguments with
/// helpers that are forgiving in some ways (arg_int takes "500" as well as
/// 500, arg_str takes a number as its text), so the check is forgiving in
/// the same ways - and strict where a wrong value would be taken for
/// something else ("recursive": "true" read as false, "timeout_ms": "abc"
/// read as the default).
bool value_fits(const std::string& type, const nlohmann::json& value) {
  const std::string got = json_type_of(value);
  if (got == "null") return true;  // an absent argument is nobody's mistake
  if (type == "string") return got == "string" || got == "integer" || got == "number" ||
                               got == "boolean";
  if (type == "integer") {
    if (got == "integer") return true;
    if (got == "number") return value.get<double>() == static_cast<double>(value.get<long long>());
    // "500" is read as 500 by the tools, so it is not a mistake worth
    // refusing the whole call for.
    if (got == "string") {
      const std::string text = trim(value.get<std::string>());
      if (text.empty()) return false;
      char* end = nullptr;
      const long long parsed = std::strtoll(text.c_str(), &end, 10);
      return end != nullptr && *end == '\0';
    }
    return false;
  }
  if (type == "number") {
    if (got == "integer" || got == "number") return true;
    if (got == "string") {
      const std::string text = trim(value.get<std::string>());
      if (text.empty()) return false;
      char* end = nullptr;
      std::strtod(text.c_str(), &end);
      return end != nullptr && *end == '\0';
    }
    return false;
  }
  if (type == "boolean") return got == "boolean";
  if (type == "array") return got == "array";
  if (type == "object") return got == "object";
  return true;  // a type the checker does not know is not a reason to refuse
}

/// The values an enum allows, as one line.
std::string enum_line(const nlohmann::json& schema) {
  std::string out;
  const nlohmann::json& values = schema["enum"];
  if (!values.is_array()) return out;
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i) out += ", ";
    out += values[i].is_string() ? values[i].get<std::string>() : values[i].dump();
  }
  return out;
}

bool in_enum(const nlohmann::json& schema, const nlohmann::json& value) {
  const nlohmann::json& values = schema["enum"];
  if (!values.is_array()) return true;
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (values[i] == value) return true;
    // A string and its text are the same value for the tools (arg_str reads
    // a number as its text), so "3" is accepted where 3 is listed.
    if (values[i].is_string() && value.is_string()) {
      if (to_lower(values[i].get<std::string>()) == to_lower(value.get<std::string>())) return true;
    }
  }
  return false;
}

/// Check one value against the schema of one argument.
void check_value(const nlohmann::json& schema, const nlohmann::json& value,
                 const std::string& field, std::vector<SchemaIssue>* issues) {
  if (!schema.is_object()) return;
  if (value.is_null()) return;  // an absent argument is nobody's mistake

  if (schema.contains("type")) {
    const nlohmann::json& type = schema["type"];
    std::vector<std::string> types;
    if (type.is_string()) {
      types.push_back(type.get<std::string>());
    } else if (type.is_array()) {
      for (std::size_t i = 0; i < type.size(); ++i) {
        if (type[i].is_string()) types.push_back(type[i].get<std::string>());
      }
    }
    bool fits = false;
    for (std::size_t i = 0; i < types.size(); ++i) {
      if (value_fits(types[i], value)) {
        fits = true;
        break;
      }
    }
    if (!fits && !types.empty()) {
      std::string expected;
      for (std::size_t i = 0; i < types.size(); ++i) {
        if (i) expected += " or ";
        expected += types[i];
      }
      SchemaIssue issue;
      issue.field = field;
      issue.problem = "'" + field + "' must be " + expected + " (got " + json_type_of(value) + ")";
      issues->push_back(issue);
      return;  // one complaint per argument is enough
    }
  }

  if (schema.contains("enum") && !in_enum(schema, value)) {
    SchemaIssue issue;
    issue.field = field;
    issue.problem = "'" + field + "' must be one of: " + enum_line(schema);
    issues->push_back(issue);
    return;
  }

  // An object: its own arguments are checked too.
  if (value.is_object() && schema.contains("properties")) {
    const nlohmann::json& properties = schema["properties"];
    if (schema.contains("required") && schema["required"].is_array()) {
      const nlohmann::json& required = schema["required"];
      for (std::size_t i = 0; i < required.size(); ++i) {
        if (!required[i].is_string()) continue;
        const std::string name = required[i].get<std::string>();
        auto it = value.find(name);
        if (it == value.end() || it->is_null()) {
          SchemaIssue issue;
          issue.field = field.empty() ? name : field + "." + name;
          issue.problem = "'" + issue.field + "' is required";
          issues->push_back(issue);
        }
      }
    }
    for (auto it = value.begin(); it != value.end(); ++it) {
      auto prop = properties.find(it.key());
      if (prop == properties.end()) {
        // additionalProperties=false means the call carries an argument the
        // tool does not have - usually a typo, and always a silent no-op.
        if (schema.contains("additionalProperties") && schema["additionalProperties"] == false &&
          !it.value().is_null()) {
          // The names the tool does take: without them the model has to
          // guess again, and a guess is what put it here.
          std::string names;
          for (auto p = properties.begin(); p != properties.end(); ++p) {
            if (!names.empty()) names += ", ";
            names += p.key();
          }
          SchemaIssue issue;
          issue.field = it.key();
          issue.problem = "'" + it.key() + "' is not an argument of this tool (the arguments are: " +
                          names + ")";
          issues->push_back(issue);
        }
        continue;
      }
      check_value(prop.value(), it.value(), field.empty() ? it.key() : field + "." + it.key(),
                  issues);
    }
  }

  // An array: every element is checked against the item schema.
  if (value.is_array() && schema.contains("items") && schema["items"].is_object()) {
    for (std::size_t i = 0; i < value.size(); ++i) {
      check_value(schema["items"], value[i], field + "[" + std::to_string(i) + "]", issues);
    }
  }
}

}  // namespace

std::vector<SchemaIssue> check_tool_arguments(const nlohmann::json& schema,
                                              const nlohmann::json& arguments) {
  std::vector<SchemaIssue> issues;
  if (!schema.is_object()) return issues;
  if (!arguments.is_object()) {
    SchemaIssue issue;
    issue.field = "";
    issue.problem = "the arguments must be a JSON object";
    issues.push_back(issue);
    return issues;
  }
  check_value(schema, arguments, "", &issues);
  return issues;
}

std::string schema_issue_code(const std::vector<SchemaIssue>& issues) {
  // The first complaint decides the code: the model is told about one thing
  // at a time, and the code names that one thing.
  for (std::size_t i = 0; i < issues.size(); ++i) {
    const std::string& problem = issues[i].problem;
    if (problem.find("is not an argument") != std::string::npos) return "unknown_argument";
    if (problem.find("is required") != std::string::npos) return "missing_argument";
    if (problem.find("must be one of") != std::string::npos) return "bad_enum";
    if (problem.find("must be ") != std::string::npos) return "bad_type";
  }
  return "invalid_arguments";
}

std::string describe_schema_issues(const std::string& tool_name,
                                   const std::vector<SchemaIssue>& issues) {
  std::string out = "the arguments of " + tool_name + " do not fit its schema";
  for (std::size_t i = 0; i < issues.size(); ++i) {
    out += (i == 0 ? ": " : "; ");
    out += issues[i].problem;
  }
  return out;
}

}  // namespace tea
