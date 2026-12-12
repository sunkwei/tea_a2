// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// workspace_search.cpp -- the two searches: the files of the workspace, and the
/// conversations that were had in it.
#include "workspace.h"
#include "workspace_internal.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <regex>
#include <vector>

#include "trajectory.h"
#include "util.h"

namespace tea {
namespace {
/// Directories the search never descends into. They hold thousands of files
/// that nobody is looking for (dependencies, build output, VCS data) and their
/// content is generated rather than written by hand.
bool search_skip_dir(const std::string& name) {
  static const char* const kSkip[] = {
      ".git",       ".hg",      ".svn",         "node_modules", "__pycache__",
      ".venv",      "venv",     ".cache",       ".idea",        ".vscode",
      ".gradle",    ".tox",     ".mypy_cache",  ".pytest_cache", ".tea_agent_run",
  };
  for (std::size_t i = 0; i < sizeof(kSkip) / sizeof(kSkip[0]); ++i) {
    if (name == kSkip[i]) return true;
  }
  return false;
}

/// Extensions whose files are binary by construction. Checking the name first
/// saves reading a 40 MB video into memory just to find a NUL byte in it.
bool search_binary_ext(const std::string& name) {
  static const char* const kBin[] = {
      ".png", ".jpg",  ".jpeg", ".gif",  ".webp", ".bmp",  ".ico",  ".tif",  ".tiff",
      ".pdf", ".zip",  ".gz",   ".bz2",  ".xz",   ".7z",   ".rar",  ".tar",  ".tgz",
      ".exe", ".dll",  ".so",   ".dylib", ".o",   ".obj",  ".a",    ".lib",  ".class",
      ".jar", ".pyc",  ".pyo",  ".wasm", ".mp3",  ".mp4",  ".wav",  ".avi",  ".mkv",
      ".mov", ".woff", ".woff2", ".ttf", ".otf", ".eot",  ".db",   ".sqlite", ".bin",
      ".dat", ".pack", ".idx",  ".iso",  ".dmg",  ".deb",  ".rpm",
  };
  const std::string ext = path_extension(name);
  for (std::size_t i = 0; i < sizeof(kBin) / sizeof(kBin[0]); ++i) {
    if (ext == kBin[i]) return true;
  }
  return false;
}

/// ASCII case folding. The query is compared byte for byte otherwise: folding
/// non-ASCII would need a locale, and a wrong fold is worse than no fold at
/// all (it would report a hit that is not there).
std::string search_fold(const std::string& s) {
  std::string out = s;
  for (std::size_t i = 0; i < out.size(); ++i) {
    const char c = out[i];
    if (c >= 'A' && c <= 'Z') out[i] = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

/// "the query appears in the haystack" - a plain substring test, no regex.
bool search_contains(const std::string& haystack, const std::string& needle,
                     bool case_sensitive) {
  if (needle.empty()) return false;
  if (case_sensitive) return haystack.find(needle) != std::string::npos;
  return search_fold(haystack).find(search_fold(needle)) != std::string::npos;
}

/// "the query is the whole string" - the 完全匹配 mode.
bool search_equals(const std::string& value, const std::string& needle, bool case_sensitive) {
  if (needle.empty()) return false;
  if (case_sensitive) return value == needle;
  return search_fold(value) == search_fold(needle);
}

/// A NUL byte in the first chunk means "this is not text". Anything else is
/// treated as text: a file with a stray control character is still worth
/// searching.
bool search_looks_binary(const std::string& text) {
  const std::size_t limit = std::min<std::size_t>(text.size(), 8192);
  return text.substr(0, limit).find('\0') != std::string::npos;
}

/// Cut a matching line down to something that fits on a screen.
std::string search_preview(const std::string& line) {
  std::string s = trim(line);
  const std::size_t kMax = 200;
  if (s.size() > kMax) {
    s = s.substr(0, kMax);
    s += "…";
  }
  return s;
}

// A regular expression is the one place where the comparison is not
// byte-for-byte, so it is bounded on both ends: the pattern may not be
// longer than this, and a regex search may not look at more than
// kMaxRegexLines lines. std::regex has no timeout - without these caps a
// pathological pattern ("(a+)+b") would hang the agent instead of
// answering.
constexpr std::size_t kMaxRegexPattern = 256;

constexpr std::size_t kMaxRegexLines = 200000;

/// The part of the line that matched, with a little context around it.
/// A pattern match says *where* the hit is; showing the whole line hides it.
std::string search_preview_regex(const std::string& line, const std::smatch& m) {
  const std::size_t kMax = 200;
  const std::size_t kContext = 40;
  std::size_t from = 0;
  std::size_t to = line.size();
  if (m.size() > 0 && m[0].matched) {
    const std::size_t start = static_cast<std::size_t>(m.position(0));
    const std::size_t len = static_cast<std::size_t>(m.length(0));
    from = start > kContext ? start - kContext : 0;
    to = start + len + kContext;
    if (to > line.size()) to = line.size();
  }
  std::string out = trim(line.substr(from, to - from));
  if (from > 0) out = "…" + out;
  if (to < line.size()) out += "…";
  if (out.size() > kMax) {
    out = out.substr(0, kMax);
    out += "…";
  }
  return out;
}

/// Where in the history a hit came from. The UI says it out loud, because
/// "the agent said it" and "a tool printed it" are different things.
const char* const kHitTitle = "title";

const char* const kHitMessage = "message";

const char* const kHitSummary = "summary";

const char* const kHitToolCall = "tool_call";

const char* const kHitTrajectory = "trajectory";

/// The offset of `needle` in `haystack`, or npos.
///
/// Case folding only touches ASCII letters, so the folded string has the same
/// length as the original and the offset is valid for both.
std::size_t search_find(const std::string& haystack, const std::string& needle,
                         bool case_sensitive) {
  if (needle.empty() || haystack.empty()) return std::string::npos;
  if (case_sensitive) {
    const std::size_t at = haystack.find(needle);
    return at;
  }
  const std::string folded = search_fold(haystack);
  return folded.find(search_fold(needle));
}

/// True when `text` contains the query - or, in the whole-string mode, when
/// one of its lines *is* the query.
bool history_matches(const std::string& text, const std::string& needle, bool whole,
                     bool case_sensitive, std::size_t* offset) {
  if (offset) *offset = std::string::npos;
  if (text.empty() || needle.empty()) return false;
  if (!whole) {
    const std::size_t at = search_find(text, needle, case_sensitive);
    if (offset) *offset = at;
    return at != std::string::npos;
  }
  // 完全匹配：整行相等。
  std::size_t pos = 0;
  int line_no = 0;
  while (pos <= text.size()) {
    const std::size_t nl = text.find('\n', pos);
    std::string line = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
    ++line_no;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (search_equals(trim(line), needle, case_sensitive)) {
      if (offset) *offset = pos;
      return true;
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return false;
}

/// A window of `text` around the match, so the reader sees the hit in context.
/// The window is cut on UTF-8 boundaries: a half character in the snippet
/// would be a broken character in the browser.
std::string history_snippet(const std::string& text, std::size_t offset, std::size_t hit_len) {
  const std::size_t kBefore = 40;
  const std::size_t kAfter = 120;
  const std::size_t kMax = 200;
  std::size_t start = offset > kBefore ? offset - kBefore : 0;
  std::size_t end = std::min(text.size(), offset + hit_len + kAfter);
  if (end - start > kMax) end = start + kMax;
  // Move `start` forward to a character boundary (a UTF-8 continuation byte
  // cannot start a character).
  while (start > 0 && start < text.size() &&
         (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) {
    ++start;
  }
  std::string out = text.substr(start, end - start);
  // And `end` back to one.
  while (end > start && end < text.size() &&
         (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
    --end;
    out = text.substr(start, end - start);
  }
  if (start > 0) out = "…" + out;
  if (end < text.size()) out += "…";
  return trim(out);
}
}  // namespace
nlohmann::json SearchHit::to_json() const {
  nlohmann::json j = nlohmann::json::object();
  j["path"] = path;
  j["name"] = name;
  j["type"] = is_dir ? "dir" : "file";
  j["size"] = size;
  j["mtime"] = mtime;
  j["hits"] = hits;
  j["name_hit"] = name_hit;
  if (!lines.empty()) j["lines"] = lines;
  if (!samples.empty()) j["samples"] = samples;
  if (!preview.empty()) j["preview"] = preview;
  return j;
}

SearchResults Workspace::search(const SearchQuery& query) const {
  SearchResults out;
  const std::string needle = trim(query.text);
  if (needle.empty()) return out;
  if (!query.names && !query.content) return out;

  // The pattern is compiled once, here: the walk below compares every line
  // of every file against it.
  std::regex pattern;
  const bool use_regex = query.regex;
  if (use_regex) {
    if (needle.size() > kMaxRegexPattern) {
      out.error = "the regular expression is too long (" +
                  std::to_string(needle.size()) + " > " +
                  std::to_string(kMaxRegexPattern) + " characters)";
      return out;
    }
    std::regex::flag_type flags = std::regex::ECMAScript;
    if (!query.case_sensitive) flags |= std::regex::icase;
    try {
      pattern = std::regex(needle, flags);
    } catch (const std::regex_error& exc) {
      out.error = std::string("invalid regular expression: ") + exc.what();
      return out;
    }
  }
  // How many lines a regex search may still look at (0 = no limit).
  std::size_t regex_lines = 0;

  // Where the walk starts: the workspace root, or a subdirectory of it. A
  // subdirectory that leaves the workspace is refused - the search never
  // reaches outside the root.
  std::string start = root_;
  if (!query.subpath.empty()) {
    std::string err;
    const std::string sub = resolve_path(query.subpath, &err);
    if (sub.empty() || !path_is_dir(sub) || !path_is_within(sub, root_)) return out;
    start = sub;
  }

  constexpr int kMaxDepth = 12;
  constexpr std::size_t kMaxVisited = 10000;
  constexpr std::size_t kMaxHitsPerFile = 20;
  constexpr std::size_t kMaxSamplesPerFile = 5;
  // Total text this one search is allowed to read. Without it a repository
  // full of big files would turn a search into a full disk scan.
  constexpr std::size_t kMaxContentBytes = 32u * 1024u * 1024u;
  std::size_t content_bytes = 0;
  std::size_t visited = 0;

  struct Frame {
    std::string dir;
    int depth;
  };
  std::vector<Frame> stack;
  stack.push_back({start, 0});

  while (!stack.empty() && visited < kMaxVisited && out.hits.size() < query.max_results) {
    const Frame frame = stack.back();
    stack.pop_back();
    std::vector<DirEntryInfo> entries;
    if (!list_directory(frame.dir, &entries, nullptr)) continue;
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (visited >= kMaxVisited || out.hits.size() >= query.max_results) {
        // More may be hiding: the caller must say "and more" rather than
        // presenting a truncated list as the whole truth.
        out.truncated = true;
        break;
      }
      const DirEntryInfo& e = entries[i];
      ++visited;
      if (e.is_dir) {
        if (frame.depth + 1 > kMaxDepth) continue;
        if (search_skip_dir(e.name)) continue;
        stack.push_back({e.path, frame.depth + 1});
        continue;
      }
      ++out.files_scanned;

      const std::string rel = display_path(e.path);
      SearchHit hit;
      hit.path = rel;
      hit.name = e.name;
      hit.size = e.size;
      hit.mtime = e.mtime;

      // A regular expression matches file content only: a path is never
      // matched by a pattern (a path is not a line of text, and pretending
      // otherwise would surprise whoever wrote the pattern).
      if (query.names && !use_regex) {
        // The whole-string mode accepts the file name as well as the whole
        // relative path: "main.cpp" should find "src/main.cpp".
        hit.name_hit = query.whole
                           ? (search_equals(rel, needle, query.case_sensitive) ||
                              search_equals(e.name, needle, query.case_sensitive))
                           : search_contains(rel, needle, query.case_sensitive);
      }

      if (query.content) {
        if (e.size > query.max_file_bytes) {
          out.files_skipped = true;
        } else if (search_binary_ext(e.name)) {
          out.files_skipped = true;
        } else if (content_bytes + e.size > kMaxContentBytes) {
          out.files_skipped = true;
        } else {
          std::string text;
          if (read_file(e.path, &text, query.max_file_bytes, nullptr)) {
            content_bytes += text.size();
            if (search_looks_binary(text)) {
              out.files_skipped = true;
            } else {
              int line_no = 0;
              std::size_t pos = 0;
              while (pos <= text.size()) {
                const std::size_t nl = text.find('\n', pos);
                std::string line =
                    (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
                ++line_no;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                bool matched = false;
                std::string preview;
                if (use_regex) {
                  if (regex_lines >= kMaxRegexLines) {
                    // The cap is reached: the rest of the tree is left alone
                    // and the caller is told the answer is partial.
                    out.truncated = true;
                    break;
                  }
                  ++regex_lines;
                  if (query.whole) {
                    matched = std::regex_match(trim(line), pattern);
                    preview = search_preview(line);
                  } else {
                    std::smatch m;
                    matched = std::regex_search(line, m, pattern);
                    if (matched) preview = search_preview_regex(line, m);
                  }
                } else {
                  matched = query.whole
                                ? search_equals(trim(line), needle, query.case_sensitive)
                                : search_contains(line, needle, query.case_sensitive);
                  preview = search_preview(line);
                }
                if (matched) {
                  if (hit.hits == 0) hit.preview = preview;
                  if (hit.lines.size() < kMaxHitsPerFile) hit.lines.push_back(line_no);
                  if (hit.samples.size() < kMaxSamplesPerFile) {
                    hit.samples.push_back(preview);
                  }
                  ++hit.hits;
                }
                if (nl == std::string::npos) break;
                pos = nl + 1;
              }
            }
          } else {
            out.files_skipped = true;
          }
        }
      }

      if (hit.name_hit || hit.hits > 0) {
        out.hits.push_back(hit);
      }
    }
  }
  if (!stack.empty()) out.truncated = true;

  // Order: the file whose name matches comes first, then a file whose content
  // matches. Inside a group, alphabetical - a stable order the UI and the
  // model can rely on.
  std::stable_sort(out.hits.begin(), out.hits.end(),
                   [](const SearchHit& a, const SearchHit& b) {
                     const int ra = a.name_hit ? 0 : 1;
                     const int rb = b.name_hit ? 0 : 1;
                     if (ra != rb) return ra < rb;
                     return a.path < b.path;
                   });
  return out;
}

nlohmann::json HistorySnippet::to_json() const {
  nlohmann::json j = nlohmann::json::object();
  j["kind"] = kind;
  if (!role.empty()) j["role"] = role;
  if (index >= 0) j["index"] = index;
  if (!tool.empty()) j["tool"] = tool;
  j["text"] = text;
  return j;
}

nlohmann::json HistoryHit::to_json() const {
  nlohmann::json j = nlohmann::json::object();
  j["session_id"] = session_id;
  j["title"] = title;
  j["created_at"] = created_at;
  j["updated_at"] = updated_at;
  j["message_count"] = message_count;
  j["hits"] = hits;
  j["title_hit"] = title_hit;
  nlohmann::json arr = nlohmann::json::array();
  for (std::size_t i = 0; i < snippets.size(); ++i) arr.push_back(snippets[i].to_json());
  j["snippets"] = arr;
  return j;
}

HistoryResults Workspace::search_history(const HistoryQuery& query) const {
  HistoryResults out;
  const std::string needle = trim(query.text);
  if (needle.empty()) return out;
  if (!query.titles && !query.messages && !query.trajectory) return out;

  const std::vector<SessionInfo> sessions = list_sessions();
  for (std::size_t s = 0; s < sessions.size(); ++s) {
    if (out.hits.size() >= query.max_results || out.sessions_scanned >= query.max_sessions) {
      // More may be hiding: say so instead of pretending this is everything.
      out.truncated = true;
      break;
    }
    const SessionInfo& info = sessions[s];
    ++out.sessions_scanned;

    HistoryHit hit;
    hit.session_id = info.id;
    hit.title = info.title;
    hit.created_at = info.created_at;
    hit.updated_at = info.updated_at;
    hit.message_count = info.message_count;

    // ---- the title --------------------------------------------------------
    if (query.titles) {
      std::size_t at = 0;
      if (history_matches(info.title, needle, query.whole, query.case_sensitive, &at)) {
        hit.title_hit = true;
        ++hit.hits;
        HistorySnippet snip;
        snip.kind = kHitTitle;
        snip.text = info.title;
        hit.snippets.push_back(snip);
      }
    }

    // ---- the transcript ---------------------------------------------------
    if (query.messages) {
      const std::string file = session_file_for(sessions_dir(), info.id);
      const uint64_t size = file_size(file);
      if (size > query.max_bytes_per_session) {
        out.sessions_skipped = true;
      } else {
        Session session;
        std::string err;
        if (load_session(info.id, &session, &err)) {
          for (std::size_t m = 0; m < session.messages.size(); ++m) {
            if (hit.snippets.size() >= query.max_snippets) break;
            const Message& msg = session.messages[m];
            // What is worth searching in a message: what was said, what was
            // thought, and what was called.
            struct Part {
              const char* kind;
              const std::string* text;
            };
            const Part parts[] = {
                {kHitMessage, &msg.content},
                {kHitToolCall, &msg.reasoning},
            };
            for (std::size_t p = 0; p < 2; ++p) {
              if (parts[p].text->empty()) continue;
              std::size_t at = 0;
              if (!history_matches(*parts[p].text, needle, query.whole, query.case_sensitive,
                                   &at)) {
                continue;
              }
              HistorySnippet snip;
              snip.kind = parts[p].kind;
              snip.role = msg.role;
              snip.index = static_cast<int>(m);
              snip.text = history_snippet(*parts[p].text, at, needle.size());
              hit.snippets.push_back(snip);
              ++hit.hits;
              if (hit.snippets.size() >= query.max_snippets) break;
            }
            // The tool calls the model made are part of the conversation too.
            for (std::size_t t = 0; t < msg.tool_calls.size(); ++t) {
              if (hit.snippets.size() >= query.max_snippets) break;
              const ToolCall& call = msg.tool_calls[t];
              const std::string args =
                  call.raw_arguments.empty() ? dump_json(call.arguments) : call.raw_arguments;
              std::size_t at = 0;
              if (!history_matches(args, needle, query.whole, query.case_sensitive, &at)) continue;
              HistorySnippet snip;
              snip.kind = kHitToolCall;
              snip.role = msg.role;
              snip.index = static_cast<int>(m);
              snip.tool = call.name;
              snip.text = history_snippet(args, at, needle.size());
              hit.snippets.push_back(snip);
              ++hit.hits;
            }
          }
          // The compacted summary is what the model remembers of the old
          // messages; a hit there is still a hit.
          if (!session.summary.empty() && hit.snippets.size() < query.max_snippets) {
            std::size_t at = 0;
            if (history_matches(session.summary, needle, query.whole, query.case_sensitive, &at)) {
              HistorySnippet snip;
              snip.kind = kHitSummary;
              snip.text = history_snippet(session.summary, at, needle.size());
              hit.snippets.push_back(snip);
              ++hit.hits;
            }
          }
        }
      }
    }

    // ---- the trajectory ---------------------------------------------------
    // The trajectory is the audit trail: which tools ran, with which
    // arguments, and what they printed. A word that only ever appeared in a
    // command's output is worth finding.
    if (query.trajectory) {
      std::vector<nlohmann::json> turns;
      std::string err;
      const std::string tpath = trajectory_file_path(run_dir_, info.id);
      if (load_trajectories(tpath, &turns, &err)) {
        for (std::size_t t = 0; t < turns.size(); ++t) {
          if (hit.snippets.size() >= query.max_snippets) break;
          if (!turns[t].is_object()) continue;
          auto steps = turns[t].find("steps");
          if (steps == turns[t].end() || !steps->is_array()) continue;
          for (std::size_t k = 0; k < steps->size(); ++k) {
            if (hit.snippets.size() >= query.max_snippets) break;
            const nlohmann::json& step = (*steps)[k];
            if (!step.is_object()) continue;
            const std::string kind = step.value("kind", std::string());
            if (kind != "tool") continue;
            const std::string tool = step.value("name", std::string());
            const std::string args = step.value("arguments", std::string());
            const std::string output = step.value("output", std::string());
            struct Field {
              const std::string* text;
            };
            const Field fields[] = {{&args}, {&output}};
            for (std::size_t f = 0; f < 2; ++f) {
              if (fields[f].text->empty()) continue;
              std::size_t at = 0;
              if (!history_matches(*fields[f].text, needle, query.whole, query.case_sensitive,
                                   &at)) {
                continue;
              }
              HistorySnippet snip;
              snip.kind = kHitTrajectory;
              snip.tool = tool;
              snip.text = history_snippet(*fields[f].text, at, needle.size());
              hit.snippets.push_back(snip);
              ++hit.hits;
              if (hit.snippets.size() >= query.max_snippets) break;
            }
          }
        }
      }
    }

    if (hit.hits > 0) out.hits.push_back(hit);
  }

  // Newest first - the same order the session list uses.
  std::stable_sort(out.hits.begin(), out.hits.end(),
                   [](const HistoryHit& a, const HistoryHit& b) {
                     if (a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
                     return a.session_id < b.session_id;
                   });
  return out;
}

}  // namespace tea
