// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// workspace_internal.h -- the few file-local helpers of the workspace that
// more than one module needs. Not a public header: it is the seam between the
// workspace modules (core / sessions / search / memory).
#pragma once

#include <string>

#include <nlohmann/json.hpp>

#include "gzip.h"
#include "util.h"

namespace tea {

inline nlohmann::json read_json_file(const std::string& path, bool* ok) {
  *ok = false;
  std::string text;
  if (!path_exists(path)) return nlohmann::json();
  if (!read_file(path, &text)) return nlohmann::json();
  try {
    nlohmann::json j = nlohmann::json::parse(text);
    *ok = true;
    return j;
  } catch (const std::exception&) {
    return nlohmann::json();
  }
}

/// Read a JSON file that may have been gzipped by the history cleaner. The
/// compressed copy is the same JSON - the cleaner only changes how the bytes
/// are stored, never what they mean.
inline nlohmann::json read_json_file_maybe_gzip(const std::string& path, bool* ok) {
  *ok = false;
  std::string text;
  std::string err;
  // read_file_maybe_gzip() finds the compressed twin when the plain file is
  // gone, so the existence check is its job, not ours.
  if (!read_file_maybe_gzip(path, &text, &err)) return nlohmann::json();
  try {
    nlohmann::json j = nlohmann::json::parse(text);
    *ok = true;
    return j;
  } catch (const std::exception&) {
    return nlohmann::json();
  }
}

inline std::string session_file_for(const std::string& dir, const std::string& id) {
  return path_join(dir, id + ".json");
}

/// The compressed twin of a session file: what the history cleaner leaves
/// behind for a session nobody has touched for a while.
inline std::string session_gzip_file_for(const std::string& dir, const std::string& id) {
  return session_file_for(dir, id) + ".gz";
}

/// Does the session exist at all - plain or compressed?
inline bool session_file_exists(const std::string& dir, const std::string& id) {
  return path_exists(session_file_for(dir, id)) || path_exists(session_gzip_file_for(dir, id));
}
}  // namespace tea
