// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tool_diag.h -- the diagnostics a tool call can answer with.
//
// A tool that fails tells the model two things: what happened (the message)
// and what the caller can do about it (the hint). The second one is what
// makes the *next* call right instead of the same wrong one again - so it
// belongs in the answer, not only in the source.
//
// The shape is the one the HTTP API already uses for its error catalog
// (src/errors.h): a code, a meaning, a hint and whether trying again makes
// sense. A program reads the code; a model reads the hint.
//
// Not a public header: it is an internal one.
#pragma once

#include <string>
#include <vector>

namespace tea {

struct ToolResult;

/// One diagnostic about a tool call.
struct ToolError {
  /// The code the caller sees (`error.code`): stable, so a program can
  /// branch on it without reading English.
  std::string code;
  /// One line: what happened.
  std::string message;
  /// One line: what the caller can do about it.
  std::string hint;
  /// May the caller try the same thing again right away?
  bool retryable = false;
};

/// Every diagnostic the tools can answer with.
const std::vector<ToolError>& tool_error_catalog();

/// The diagnostic of one code, or null when the code is not in the catalog.
const ToolError* tool_error_info(const std::string& code);

/// The diagnostic that fits a free-text message, or null when none does.
/// The first catalog entry whose fragments appear in the message wins.
const ToolError* tool_error_classify(const std::string& message);

/// Record a failure in the standard shape: the text the model reads, and the
/// same facts in `meta["error"]` for whatever reads the result as data.
///
/// The text becomes
///
///     error: <message>
///     hint: <hint>
///
/// The hint is only added when the diagnostic has one. A message that
/// already starts with "error: " is not prefixed twice.
void tool_fail(ToolResult* result, const std::string& code, const std::string& message);

/// The same, with a hint of its own (the code is still the catalog's).
void tool_fail_with(ToolResult* result, const std::string& code, const std::string& message,
                     const std::string& hint);

/// Bring a failed result into the standard shape when it is not there yet:
/// the code is looked up from the message, the hint is appended to the text
/// and `meta["error"]` is filled.
///
/// A result that already carries a diagnostic is left alone - an explicit
/// code is always better than a guessed one.
void tool_error_finalize(ToolResult* result);

}  // namespace tea
