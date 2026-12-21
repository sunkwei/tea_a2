// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// workspace_memory.cpp -- the four memory layers: the notes, the day, the topic
/// pages, and the one search that covers all of them.
#include "workspace.h"
#include "workspace_internal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

#include "log.h"
#include "sha256.h"
#include "state_lock.h"
#include "util.h"

namespace tea {
namespace {
// --- memory weights --------------------------------------------------------
//
// A memory note is a fact or a preference that is injected into the system
// prompt. Left alone the file would grow without bound and the oldest line
// would still be there years later, so a note carries a weight that decays with
// its **absolute age** (14-day half-life - a memory that is never confirmed
// fades, like a human one) plus a hard cap on how many notes of each kind may
// exist.
constexpr double kMemoryHalfLifeDays = 14.0;

/// `weight_effective >= 0.75`: injected every turn.
constexpr double kMemoryTierStrong = 0.75;

/// `weight_effective > 0.50`: injected when it matches the conversation.
constexpr double kMemoryTierMedium = 0.50;

/// What the agent's fresh note starts at (a person's note starts at 1, on
/// purpose: "what I wrote down stays").
constexpr double kMemoryAgentWeight = 0.90;

/// A confirmation of an existing note raises its weight instead of duplicating
/// it; the boost is what makes remembering something twice worth doing.
constexpr double kMemoryMergeBonus = 0.20;

constexpr std::size_t kMemoryManualCap = 20;

constexpr std::size_t kMemoryAgentCap = 100;

constexpr std::size_t kMemoryStrongBudget = 24;

constexpr std::size_t kMemoryMediumBudget = 14;

constexpr std::size_t kMemoryWeakPick = 2;

/// How often a confirmation may reset the age. Past it the note keeps the
/// weight boost but keeps ageing: repeating it forever is not a way to live
/// forever.
constexpr int kMemoryRenewMax = 6;

constexpr int64_t kMemoryRenewWindowMs = 24LL * 60 * 60 * 1000;

/// Similarity: after normalisation an exact match always merges. Otherwise the
/// texts have to be long enough to be compared and share enough 2-grams. The
/// length guard is not cosmetic: "note-00" and "note-01" share 5 of 7 bigrams
/// (Jaccard 0.71), and a batch of such notes would collapse into one.
constexpr double kMemorySimilarJaccard = 0.60;

constexpr std::size_t kMemorySimilarMinChars = 12;

constexpr std::size_t kMemorySimilarMinShared = 6;

/// How much of a medium note the conversation has to mention for it to count as
/// relevant.
constexpr double kMemoryRelevanceMin = 0.30;

/// A merge keeps what the note used to say; that trace is bounded.
constexpr std::size_t kMemoryMergeTraceMax = 20;

/// The eviction audit keeps the newest lines only.
constexpr std::size_t kMemoryEvictedKeep = 200;

const char* const kMemoryAuditFileName = "evicted.jsonl";

/// ISO-8601 -> unix ms (0 when the string is not a timestamp).
int64_t memory_iso_ms(const std::string& s) {
  int64_t ms = 0;
  if (!s.empty() && iso8601_to_unix_ms(s, &ms)) return ms;
  return 0;
}

std::string memory_later(const std::string& a, const std::string& b) {
  if (b.empty()) return a;
  if (a.empty()) return b;
  return memory_iso_ms(b) > memory_iso_ms(a) ? b : a;
}

std::string memory_str(const nlohmann::json& j, const char* key) {
  auto it = j.find(key);
  if (it != j.end() && it->is_string()) return it->get<std::string>();
  return std::string();
}

int memory_int(const nlohmann::json& j, const char* key) {
  auto it = j.find(key);
  if (it != j.end() && it->is_number()) return it->get<int>();
  return 0;
}

/// UTF-8 -> code points. An invalid byte becomes U+FFFD one byte at a time: a
/// note somebody pasted must never make the comparison throw.
std::vector<char32_t> memory_code_points(const std::string& s) {
  std::vector<char32_t> out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    char32_t cp = 0xFFFD;
    std::size_t len = 1;
    if (c < 0x80) {
      cp = static_cast<char32_t>(c);
    } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
      cp = (static_cast<char32_t>(c & 0x1F) << 6) |
           static_cast<char32_t>(static_cast<unsigned char>(s[i + 1]) & 0x3F);
      len = 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
      cp = (static_cast<char32_t>(c & 0x0F) << 12) |
           (static_cast<char32_t>(static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
           static_cast<char32_t>(static_cast<unsigned char>(s[i + 2]) & 0x3F);
      len = 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
      cp = (static_cast<char32_t>(c & 0x07) << 18) |
           (static_cast<char32_t>(static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
           (static_cast<char32_t>(static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
           static_cast<char32_t>(static_cast<unsigned char>(s[i + 3]) & 0x3F);
      len = 4;
    }
    out.push_back(cp);
    i += len;
  }
  return out;
}

/// What the comparison sees: full-width folded to half-width, ASCII lower-cased,
/// whitespace collapsed. The stored text is never rewritten - only compared.
std::vector<char32_t> memory_normalized(const std::string& text) {
  std::vector<char32_t> out;
  out.reserve(text.size());
  bool space_pending = false;
  for (char32_t cp : memory_code_points(text)) {
    if (cp >= 0xFF01 && cp <= 0xFF5E) {
      cp -= 0xFEE0;
    } else if (cp == 0x3000) {
      cp = ' ';
    }
    if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n') {
      space_pending = !out.empty();
      continue;
    }
    if (cp >= 'A' && cp <= 'Z') cp = cp - 'A' + 'a';
    if (space_pending) {
      out.push_back(' ');
      space_pending = false;
    }
    out.push_back(cp);
  }
  return out;
}

std::set<uint64_t> memory_bigrams(const std::vector<char32_t>& cps) {
  std::set<uint64_t> out;
  for (std::size_t i = 0; i + 1 < cps.size(); ++i) {
    out.insert((static_cast<uint64_t>(cps[i]) << 32) |
               static_cast<uint64_t>(cps[i + 1]));
  }
  return out;
}

/// The numbers in a note are usually the fact itself (a port, a path, a
/// version, a budget). `本项目默认端口用 8080` and `... 9090` are 85% the same
/// string and two different facts, so they must not merge.
std::vector<std::string> memory_numbers(const std::vector<char32_t>& cps) {
  std::vector<std::string> out;
  std::string run;
  for (const char32_t cp : cps) {
    if (cp >= U'0' && cp <= U'9') {
      run += static_cast<char>(cp);
      continue;
    }
    if (!run.empty()) {
      out.push_back(run);
      run.clear();
    }
  }
  if (!run.empty()) out.push_back(run);
  std::sort(out.begin(), out.end());
  return out;
}

/// 0 when the two notes are not the same note; otherwise the Jaccard score
/// (1.0 for an exact match after normalisation).
double memory_similarity(const std::vector<char32_t>& a,
                         const std::vector<char32_t>& b) {
  if (a.empty() || b.empty()) return 0.0;
  if (a == b) return 1.0;
  if (std::min(a.size(), b.size()) < kMemorySimilarMinChars) return 0.0;
  if (memory_numbers(a) != memory_numbers(b)) return 0.0;
  const std::set<uint64_t> ga = memory_bigrams(a);
  const std::set<uint64_t> gb = memory_bigrams(b);
  if (ga.empty() || gb.empty()) return 0.0;
  std::size_t shared = 0;
  for (const uint64_t g : ga) {
    if (gb.count(g)) ++shared;
  }
  if (shared < kMemorySimilarMinShared) return 0.0;
  const std::size_t uni = ga.size() + gb.size() - shared;
  const double jaccard = static_cast<double>(shared) / static_cast<double>(uni);
  return jaccard >= kMemorySimilarJaccard ? jaccard : 0.0;
}

/// How much of the note the focus text covers (shared bigrams / the note's own
/// bigrams). A one-character note covers nothing - there is nothing to compare.
double memory_relevance(const std::vector<char32_t>& note,
                        const std::vector<char32_t>& focus) {
  const std::set<uint64_t> note_grams = memory_bigrams(note);
  if (note_grams.empty()) return 0.0;
  const std::set<uint64_t> focus_grams = memory_bigrams(focus);
  if (focus_grams.empty()) return 0.0;
  std::size_t shared = 0;
  for (const uint64_t g : note_grams) {
    if (focus_grams.count(g)) ++shared;
  }
  return static_cast<double>(shared) / static_cast<double>(note_grams.size());
}

uint64_t memory_seed_hash(const std::string& s) {
  uint64_t h = 1469598103934665603ull;  // FNV-1a
  for (const unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h ? h : 1;
}

/// xorshift64: the weak tier is sampled, but the sample has to be reproducible
/// (same seed -> same notes), or the prompt changes every turn for no reason.
struct MemoryRng {
  uint64_t state;
  uint64_t next() {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  }
};

double memory_decay(double base, int64_t anchor_ms, int64_t now) {
  if (anchor_ms <= 0 || now <= anchor_ms) return base;
  const double days = static_cast<double>(now - anchor_ms) / 86400000.0;
  return base * std::pow(0.5, days / kMemoryHalfLifeDays);
}

/// Recompute everything that is derived: effective weight, tier, age, and the
/// "last confirmed" stamp the caps sort on.
void memory_refresh(MemoryNote* n, int64_t now) {
  if (n->created_at.empty()) n->created_at = n->decay_anchor;
  if (n->created_at.empty()) n->created_at = now_iso8601();
  if (n->decay_anchor.empty()) n->decay_anchor = n->created_at;
  const int64_t anchor_ms = memory_iso_ms(n->decay_anchor);
  n->age_days = (anchor_ms > 0 && now > anchor_ms)
                    ? static_cast<double>(now - anchor_ms) / 86400000.0
                    : 0.0;
  if (n->source == "user") {
    // A person's note does not fade: its weight is the promise, not a score.
    n->weight_base = 1.0;
    n->weight_effective = 1.0;
    n->tier = "manual";
  } else {
    if (n->weight_base <= 0.0) n->weight_base = kMemoryAgentWeight;
    n->weight_effective = memory_decay(n->weight_base, anchor_ms, now);
    n->tier = n->weight_effective >= kMemoryTierStrong
                  ? "strong"
                  : (n->weight_effective > kMemoryTierMedium ? "medium" : "weak");
  }
  n->last_write = memory_later(n->created_at, n->last_merge_at);
}

/// The note as the file holds it. Unknown fields survive, because memory.json
/// is also hand-edited and read by other tools.
nlohmann::json memory_note_json(const MemoryNote& n) {
  nlohmann::json j = n.raw.is_object() ? n.raw : nlohmann::json::object();
  j["id"] = n.id;
  j["text"] = n.text;
  j["source"] = n.source;
  j["weight_base"] = n.weight_base;
  j["created_at"] = n.created_at;
  j["decay_anchor"] = n.decay_anchor;
  if (n.last_merge_at.empty()) {
    j.erase("last_merge_at");
  } else {
    j["last_merge_at"] = n.last_merge_at;
  }
  if (n.merge_count > 0) j["merge_count"] = n.merge_count; else j.erase("merge_count");
  if (n.renew_count > 0) j["renew_count"] = n.renew_count; else j.erase("renew_count");
  return j;
}

/// A note is one bullet: a multi-line note must not break the list shape.
std::string memory_bullet(const std::string& text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (const char c : text) {
    out += c;
    if (c == '\n') out += "  ";
  }
  return out;
}

/// The header of the frozen memory block. It names the journal version the
/// block was built for. The shape is deliberately not the old one (the local
/// day): a block written by an older build is rebuilt once instead of being
/// read back with a version it never had.
const char* const kMemorySnapshotHeader = "# tea_agent memory snapshot (journal ";

std::string memory_snapshot_header(const std::string& version) {
  return std::string(kMemorySnapshotHeader) + (version.empty() ? "none" : version) + ")\n";
}

/// Split a block on disk into the version it was built for and its body.
/// False when the file is not a block of this shape.
bool memory_snapshot_split(const std::string& text, std::string* version,
                           std::string* body) {
  const std::string prefix = kMemorySnapshotHeader;
  if (text.size() <= prefix.size()) return false;
  if (text.compare(0, prefix.size(), prefix) != 0) return false;
  const std::size_t close = text.find(")\n", prefix.size());
  if (close == std::string::npos) return false;
  *version = text.substr(prefix.size(), close - prefix.size());
  if (*version == "none") version->clear();
  *body = text.substr(close + 2);
  return true;
}

/// Did the journal move past the version the block was frozen at? The
/// version only ever moves forward: a round that wrote an earlier day (a
/// manual catch-up) must not drag the memory back.
bool memory_version_advanced(const std::string& candidate, const std::string& stored) {
  if (candidate.empty()) return false;   // the journal did not advance
  if (stored.empty()) return true;       // the block was frozen at "none"
  return candidate > stored;             // YYYY-MM-DD compares as text
}

/// The journal version the memory block is frozen at: the local day the
/// nightly round last wrote a page. A round that wrote nothing - or a
/// journal that never ran - leaves the version empty, and the block stays
/// where it is.
std::string memory_journal_version(const NightlyJournalState& state) {
  if (state.outcome != "written") return std::string();
  const std::string& date = state.date;
  if (date.size() != 10 || date[4] != '-' || date[7] != '-') return std::string();
  for (std::size_t i = 0; i < date.size(); ++i) {
    if (i == 4 || i == 7) continue;
    if (date[i] < '0' || date[i] > '9') return std::string();
  }
  return date;
}

/// How much of a hit a search shows. The tool result is sent again with every
/// later step of the turn, so a search that dumps whole pages would cost more
/// with every step.
constexpr std::size_t kLayerExcerptChars = 200;

/// How much one read may return.
constexpr std::size_t kLayerReadMax = 16000;

/// How many sessions one search may read.
constexpr std::size_t kLayerMaxSessions = 200;

/// A session bigger than this is skipped - and the search says so.
constexpr std::size_t kLayerMaxSessionBytes = 4u * 1024u * 1024u;

/// How many hits one file may contribute.
constexpr std::size_t kLayerMaxHitsPerFile = 20;

/// How many hits one search may collect before it sorts them.
constexpr std::size_t kLayerMaxCollected = 5000;

/// How much of one page a search reads.
constexpr std::size_t kLayerMaxFileBytes = 4u * 1024u * 1024u;

/// The character budget of the catalog block in the prompt
/// (docs/memory-design.md 4.4): forty lines is the line budget, this is what
/// keeps a line of a long description from blowing the block up.
constexpr std::size_t kCatalogCharBudget = 4000;

struct LayerFile {
  std::string path;
  std::string name;
  std::string slug;
  std::string time;  ///< ISO-8601 UTC
};

/// The files of one layer directory (one level, markdown or text).
std::vector<LayerFile> layer_files(const std::string& dir) {
  std::vector<LayerFile> out;
  std::vector<DirEntryInfo> entries;
  if (!list_directory(dir, &entries, nullptr)) return out;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    const DirEntryInfo& e = entries[i];
    if (e.is_dir) continue;
    const std::string ext = path_extension(e.name);
    if (ext != ".md" && ext != ".txt") continue;
    LayerFile f;
    f.path = e.path;
    f.name = e.name;
    f.slug = path_stem(e.name);
    f.time = file_mtime_iso(e.path);
    out.push_back(f);
  }
  return out;
}

/// The title of a page: its first heading, or the file name.
std::string layer_title(const std::string& text, const std::string& fallback) {
  const std::vector<std::string> lines = split_lines(text);
  for (std::size_t i = 0; i < lines.size() && i < 20; ++i) {
    const std::string line = trim(lines[i]);
    if (line.size() >= 2 && line[0] == '#' && (line[1] == ' ' || line[1] == '\t')) {
      return trim(line.substr(2));
    }
  }
  return fallback;
}

/// Where the line that holds `at` starts.
std::size_t layer_line_start(const std::string& text, std::size_t at) {
  if (at == 0) return 0;
  const std::size_t p = text.rfind('\n', at - 1);
  return (p == std::string::npos) ? 0 : p + 1;
}

/// The excerpt of a hit: the line it sits on, cut around the match.
std::string layer_excerpt(const std::string& text, std::size_t at, std::size_t hit_len) {
  const std::size_t ls = layer_line_start(text, at);
  std::size_t le = text.find('\n', at);
  if (le == std::string::npos) le = text.size();
  const std::string line = text.substr(ls, le - ls);
  if (line.size() <= kLayerExcerptChars) return trim(line);
  // Too long: keep the hit in the middle of the window.
  const std::size_t rel = at - ls;
  const std::size_t before = 60;
  const std::size_t start = rel > before ? rel - before : 0;
  std::size_t end = std::min(line.size(), start + kLayerExcerptChars);
  if (end < rel + hit_len) end = std::min(line.size(), rel + hit_len);
  std::string out = line.substr(start, end - start);
  trim_utf8_edges(&out, true);
  trim_utf8_edges(&out, false);
  if (start > 0) out = "…" + out;
  if (end < line.size()) out += "…";
  return out;
}

/// Every occurrence of the needle, left to right.
std::vector<std::size_t> layer_matches(const std::string& text, const std::string& needle,
                                        bool case_sensitive) {
  std::vector<std::size_t> out;
  if (needle.empty()) {
    out.push_back(0);
    return out;
  }
  if (case_sensitive) {
    std::size_t at = text.find(needle);
    while (at != std::string::npos) {
      out.push_back(at);
      at = text.find(needle, at + 1);
    }
    return out;
  }
  const std::string hay = to_lower(text);
  const std::string need = to_lower(needle);
  std::size_t at = hay.find(need);
  while (at != std::string::npos) {
    out.push_back(at);
    at = hay.find(need, at + 1);
  }
  return out;
}

/// The [[links]] of a page, in the order they appear.
std::vector<std::string> layer_links(const std::string& text) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while ((pos = text.find("[[", pos)) != std::string::npos) {
    const std::size_t end = text.find("]]", pos + 2);
    if (end == std::string::npos) break;
    const std::string title = trim(text.substr(pos + 2, end - pos - 2));
    if (!title.empty()) {
      bool seen = false;
      for (std::size_t i = 0; i < out.size(); ++i) {
        if (out[i] == title) {
          seen = true;
          break;
        }
      }
      if (!seen) out.push_back(title);
    }
    pos = end + 2;
  }
  return out;
}

/// The signature of a query. The cursor is bound to it: a cursor from another
/// query is refused rather than silently pointing somewhere else.
std::string layer_signature(const MemoryLayerQuery& q) {
  std::string sig = q.text;
  sig += "\x1f";
  for (std::size_t i = 0; i < q.kinds.size(); ++i) {
    sig += q.kinds[i];
    sig += ",";
  }
  sig += "\x1f";
  sig += q.from;
  sig += "\x1f";
  sig += q.to;
  sig += "\x1f";
  sig += q.source_id;
  sig += "\x1f";
  sig += q.order;
  uint64_t h = 1469598103934665603ull;  // FNV-1a
  for (std::size_t i = 0; i < sig.size(); ++i) {
    h ^= static_cast<unsigned char>(sig[i]);
    h *= 1099511628211ull;
  }
  static const char* const kDigits = "0123456789abcdef";
  std::string hex(16, '0');
  for (int i = 15; i >= 0; --i) {
    hex[static_cast<std::size_t>(i)] = kDigits[h & 0xFull];
    h >>= 4;
  }
  return hex;
}

/// Hex, so a ref can travel inside the cursor without a separator in it.
std::string layer_hex_encode(const std::string& s) {
  static const char* const kDigits = "0123456789abcdef";
  std::string out;
  out.reserve(s.size() * 2);
  for (std::size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    out.push_back(kDigits[(c >> 4) & 0xF]);
    out.push_back(kDigits[c & 0xF]);
  }
  return out;
}

bool layer_hex_decode(const std::string& hex, std::string* out) {
  if (hex.size() % 2 != 0) return false;
  out->clear();
  out->reserve(hex.size() / 2);
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    int value = 0;
    for (std::size_t k = 0; k < 2; ++k) {
      const char c = hex[i + k];
      int digit = 0;
      if (c >= '0' && c <= '9') {
        digit = c - '0';
      } else if (c >= 'a' && c <= 'f') {
        digit = c - 'a' + 10;
      } else if (c >= 'A' && c <= 'F') {
        digit = c - 'A' + 10;
      } else {
        return false;
      }
      value = value * 16 + digit;
    }
    out->push_back(static_cast<char>(value));
  }
  return true;
}

/// Where the last search stopped: the last hit that was returned, bound to
/// the query. The position is the hit itself, not its number - the list grows
/// while it is read (a new message is newer than everything that was there),
/// and a number would point at the wrong hit the next time.
std::string layer_cursor(int64_t when_ms, const std::string& ref, const std::string& sig) {
  return sig + "_" + std::to_string(when_ms) + "_" + layer_hex_encode(ref);
}

bool layer_cursor_parse(const std::string& cursor, const std::string& sig, int64_t* when_ms,
                        std::string* ref) {
  const std::size_t first = cursor.find('_');
  if (first == std::string::npos) return false;
  const std::size_t second = cursor.find('_', first + 1);
  if (second == std::string::npos) return false;
  if (cursor.substr(0, first) != sig) return false;
  const std::string stamp = cursor.substr(first + 1, second - first - 1);
  if (stamp.empty() || stamp.size() > 20) return false;
  int64_t value = 0;
  for (std::size_t i = 0; i < stamp.size(); ++i) {
    if (stamp[i] < '0' || stamp[i] > '9') return false;
    value = value * 10 + static_cast<std::size_t>(stamp[i] - '0');
  }
  if (!layer_hex_decode(cursor.substr(second + 1), ref)) return false;
  *when_ms = value;
  return true;
}

/// A piece of text, cut to the window the caller asked for. The cut lands on a
/// character boundary: half a character in the answer would be a broken
/// character in the transcript.
std::string layer_slice(const std::string& text, std::size_t offset, std::size_t limit,
                         bool* more, std::size_t* next_offset) {
  if (offset >= text.size()) {
    if (more) *more = false;
    if (next_offset) *next_offset = text.size();
    return std::string();
  }
  const std::size_t end = std::min(text.size(), offset + limit);
  std::string out = text.substr(offset, end - offset);
  trim_utf8_edges(&out, false);
  if (more) *more = (offset + out.size()) < text.size();
  if (next_offset) *next_offset = offset + out.size();
  return out;
}

/// Does this page answer to the name? A page is known by its slug and by its
/// title, case-insensitively.
bool layer_page_is(const LayerFile& file, const std::string& title, const std::string& page_title) {
  if (to_lower(file.slug) == to_lower(title)) return true;
  if (!page_title.empty() && to_lower(page_title) == to_lower(title)) return true;
  return false;
}

/// The name a page is called by, without the [[ ]] and without the extension.
std::string layer_page_name(const std::string& title_in) {
  std::string t = trim(title_in);
  if (t.size() >= 4 && t.compare(0, 2, "[[") == 0 && t.compare(t.size() - 2, 2, "]]") == 0) {
    t = trim(t.substr(2, t.size() - 4));
  }
  const std::string ext = path_extension(t);
  if (ext == ".md" || ext == ".txt") t = path_stem(t);
  return t;
}

/// The extensions a picture can have here: the same four the agent accepts.
bool layer_image_extension(const std::string& ext) {
  return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".gif" ||
         ext == ".webp";
}

/// The absolute path of a stored picture. The message holds a workspace
/// relative path; the runtime directory does not have to live inside the
/// workspace, in which case the path is absolute already.
std::string layer_image_absolute(const Workspace& ws, const std::string& stored) {
  if (stored.empty()) return std::string();
  if (path_is_absolute(stored)) return path_absolute(stored);
  const std::string direct = path_absolute(path_join(ws.root(), stored));
  if (path_is_file(direct)) return direct;
  // The picture may have been moved with the runtime directory.
  const std::string base = path_filename(stored);
  if (!base.empty()) {
    const std::string fallback =
        path_absolute(path_join(path_join(ws.artifacts_dir(), "images"), base));
    if (path_is_file(fallback)) return fallback;
  }
  return direct;
}

/// The fingerprints of the pictures that were stored before the session file
/// learned to keep them: path -> (mtime, fingerprint). Without this a search
/// would hash the same picture again for every session that mentions it.
std::map<std::string, std::pair<std::string, std::string> >& image_fingerprint_cache() {
  static std::map<std::string, std::pair<std::string, std::string> >* cache =
      new std::map<std::string, std::pair<std::string, std::string> >();
  return *cache;
}

std::mutex& image_fingerprint_mutex() {
  static std::mutex* mu = new std::mutex();
  return *mu;
}

/// The descriptions the agent wrote in index.md: title -> one line.
std::map<std::string, std::string> layer_index_descriptions(const std::string& text) {
  std::map<std::string, std::string> out;
  const std::vector<std::string> lines = split_lines(text);
  for (std::size_t i = 0; i < lines.size(); ++i) {
    std::string line = trim(lines[i]);
    if (line.empty()) continue;
    if (line[0] == '-' || line[0] == '*' || line[0] == '+') line = trim(line.substr(1));
    if (line.empty()) continue;
    if (line[0] == '#') continue;  // a heading, not an entry
    std::string title;
    std::string rest;
    if (line.compare(0, 2, "[[") == 0) {
      const std::size_t end = line.find("]]");
      if (end == std::string::npos) continue;
      title = trim(line.substr(2, end - 2));
      rest = trim(line.substr(end + 2));
    } else {
      const std::size_t colon = line.find(':');
      if (colon == std::string::npos) continue;
      title = trim(line.substr(0, colon));
      rest = trim(line.substr(colon + 1));
    }
    if (title.empty()) continue;
    // "- Title - description" and "- Title: description" are the same thing.
    if (!rest.empty() && (rest[0] == '-' || rest[0] == ':')) rest = trim(rest.substr(1));
    if (!rest.empty() && (rest[0] == '-' || rest[0] == ':')) rest = trim(rest.substr(1));
    out[to_lower(title)] = rest;
  }
  return out;
}

/// A page name is a file name: letters, digits, dot, dash, underscore. Nothing
/// that could walk out of the knowledge directory.
bool layer_slug_ok(const std::string& slug) {
  if (slug.empty() || slug.size() > 64) return false;
  if (slug == "." || slug == "..") return false;
  for (std::size_t i = 0; i < slug.size(); ++i) {
    const char c = slug[i];
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    if (!ok) return false;
  }
  return true;
}

/// Write one markdown page (a topic page or a journal day) into a directory.
/// Both kinds have the same atomic write; the ceilings differ, because the
/// pages are read back into the context: a day page is read far more often
/// than a topic page, so it gets the tighter ceiling.
bool write_layer_page(const std::string& dir, const std::string& file_name,
                      const std::string& content, std::size_t max_bytes,
                      std::string* err) {
  if (max_bytes > 0 && content.size() > max_bytes) {
    if (err) {
      *err = "the page is too big (" + std::to_string(max_bytes / 1024) +
             " KB is the ceiling - keep what happened and what got in the way, " +
             "and let the rest go)";
    }
    return false;
  }
  if (!make_dirs(dir, err)) return false;
  return write_file_atomic(path_join(dir, file_name), content, err);
}

/// A day is `YYYY-MM-DD`. Nothing else is a day.
bool layer_date_ok(const std::string& date) {
  if (date.size() != 10) return false;
  for (std::size_t i = 0; i < date.size(); ++i) {
    const char c = date[i];
    if (i == 4 || i == 7) {
      if (c != '-') return false;
      continue;
    }
    if (c < '0' || c > '9') return false;
  }
  return true;
}

/// How many sessions one recent block may read. The list is ordered by "last
/// touched", so the newest work is read first; the cap keeps a busy workspace
/// from turning every turn into a scan of the whole history.
constexpr std::size_t kRecentMaxSessions = 24;

/// How many turns one recent block may collect before it sorts them. Beyond
/// this the block says that older turns were not read. Reading is the
/// expensive half (one session file each), so the scan stops a few turns past
/// the budget instead of reading the whole history - the newest turns are the
/// ones the block wants.
constexpr std::size_t kRecentMaxScanTurns = 200;

/// How many turns past the budget the scan keeps going: enough to report an
/// honest "N more turns did not fit", not enough to read a whole workspace.
constexpr std::size_t kRecentExtraTurns = 6;

/// "2026-11-29 16:02" in the machine's own time zone. The block is about the
/// day the person lived through, so the day is the local one - the same rule
/// as the journal.
std::string recent_clock_label(int64_t unix_ms) {
  const std::string date = local_date_string(unix_ms);
  const int mins = local_minutes_of_day(unix_ms);
  std::ostringstream out;
  out << date << " " << (mins / 60 < 10 ? "0" : "") << (mins / 60) << ":"
      << (mins % 60 < 10 ? "0" : "") << (mins % 60);
  return out.str();
}
}  // namespace
std::string Workspace::memory_audit_file() const {
  return path_join(path_join(run_dir_, "memory"), kMemoryAuditFileName);
}

std::vector<nlohmann::json> Workspace::load_memory(std::string* err) const {
  std::vector<nlohmann::json> notes;
  bool ok = false;
  nlohmann::json j = read_json_file(memory_file(), &ok);
  if (!ok) {
    if (path_exists(memory_file()) && err) *err = "cannot read memory file";
    return notes;
  }
  auto it = j.find("notes");
  if (it != j.end() && it->is_array()) {
    for (auto n = it->begin(); n != it->end(); ++n) notes.push_back(*n);
  }
  return notes;
}

std::vector<MemoryNote> Workspace::load_memory_notes(std::string* err) const {
  const std::vector<nlohmann::json> raw = load_memory(err);
  const int64_t now = now_ms();
  std::vector<MemoryNote> out;
  out.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size(); ++i) {
    MemoryNote n;
    n.raw = raw[i].is_object() ? raw[i] : nlohmann::json::object();
    n.id = memory_str(n.raw, "id");
    n.text = memory_str(n.raw, "text");
    n.created_at = memory_str(n.raw, "created_at");
    n.decay_anchor = memory_str(n.raw, "decay_anchor");
    n.last_merge_at = memory_str(n.raw, "last_merge_at");
    n.merge_count = memory_int(n.raw, "merge_count");
    n.renew_count = memory_int(n.raw, "renew_count");
    // An entry without a source predates the weight rules. It is read as a
    // person's note: that is the only reading which cannot silently weaken
    // something a user wrote down.
    n.source = memory_str(n.raw, "source") == "agent" ? "agent" : "user";
    double base = 0.0;
    auto weight = n.raw.find("weight_base");
    if (weight != n.raw.end() && weight->is_number()) base = weight->get<double>();
    if (!(base > 0.0)) base = n.source == "user" ? 1.0 : kMemoryAgentWeight;
    if (base > 1.0) base = 1.0;
    n.weight_base = base;
    memory_refresh(&n, now);
    out.push_back(n);
  }
  return out;
}

bool Workspace::save_memory_notes(const std::vector<MemoryNote>& notes,
                                  std::string* err) const {
  nlohmann::json arr = nlohmann::json::array();
  for (const MemoryNote& n : notes) arr.push_back(memory_note_json(n));
  nlohmann::json mem = nlohmann::json::object();
  mem["notes"] = arr;
  mem["updated_at"] = now_iso8601();
  return write_file_atomic(memory_file(), dump_json(mem, 2) + "\n", err);
}

MemoryWrite Workspace::add_memory_note(const std::string& text,
                                       const std::string& source,
                                       std::string* err) const {
  // Read-load-change-write under the process-wide lock: two turns remembering
  // something at the same time must both survive.
  MemoryWrite result;
  StateLock lock(state_mutex());
  const std::string trimmed = trim(text);
  if (trimmed.empty()) {
    if (err) *err = "memory text is empty";
    return result;
  }
  const std::string who = source == "user" ? "user" : "agent";
  const int64_t now = now_ms();
  const std::string now_s = now_iso8601();
  std::vector<MemoryNote> notes = load_memory_notes(nullptr);
  const std::vector<char32_t> incoming = memory_normalized(trimmed);

  std::size_t best = 0;
  double best_score = 0.0;
  bool merge = false;
  for (std::size_t i = 0; i < notes.size(); ++i) {
    const double score = memory_similarity(incoming, memory_normalized(notes[i].text));
    if (score > best_score) {
      best_score = score;
      best = i;
      merge = true;
    }
  }

  std::string target_id;
  if (merge) {
    MemoryNote& note = notes[best];
    if (!note.raw.is_object()) note.raw = nlohmann::json::object();
    nlohmann::json trace = nlohmann::json::object();
    trace["id"] = note.id;
    trace["at"] = now_s;
    bool traced = false;
    if (note.source == "user") {
      // A person's wording wins. An agent restating the note must not rewrite
      // what the user wrote: the restatement is only kept as a trace.
      if (memory_normalized(trimmed) != memory_normalized(note.text)) {
        trace["text"] = trimmed;
        trace["source"] = who;
        traced = true;
      }
    } else {
      trace["text"] = note.text;
      trace["source"] = note.source;
      traced = true;
      note.text = trimmed;
      if (who == "user") note.source = "user";  // what a person writes is permanent
    }
    if (traced) {
      nlohmann::json& history = note.raw["merged_from"];
      if (!history.is_array()) history = nlohmann::json::array();
      history.push_back(trace);
      while (history.size() > kMemoryMergeTraceMax) history.erase(history.begin());
    }
    const double base = who == "user" ? 1.0 : kMemoryAgentWeight;
    note.weight_base = std::min(1.0, std::max(note.weight_base, base) + kMemoryMergeBonus);
    note.merge_count += 1;
    note.last_merge_at = now_s;
    // A confirmation also renews the note - the one thing the absolute age
    // would otherwise never forgive. Capped, and at most once a day: repeating
    // a note is not a way to keep it alive forever.
    if (note.source != "user" && note.renew_count < kMemoryRenewMax) {
      const int64_t anchor = memory_iso_ms(note.decay_anchor);
      if (anchor <= 0 || now - anchor >= kMemoryRenewWindowMs) {
        note.decay_anchor = now_s;
        note.renew_count += 1;
      }
    }
    memory_refresh(&note, now);
    target_id = note.id;
    result.merged_into = note.id;
  } else {
    MemoryNote note;
    note.id = make_id("n_");
    note.text = trimmed;
    note.source = who;
    note.weight_base = who == "user" ? 1.0 : kMemoryAgentWeight;
    note.created_at = now_s;
    note.decay_anchor = now_s;
    note.raw = nlohmann::json::object();
    memory_refresh(&note, now);
    target_id = note.id;
    notes.push_back(note);
  }

  // The caps are enforced after every write, so a hand-edited file that grew
  // past them is corrected by the next note rather than never.
  result.evicted = enforce_memory_caps(&notes, now);

  std::string write_err;
  if (!save_memory_notes(notes, &write_err)) {
    if (err) *err = write_err.empty() ? "cannot write memory file" : write_err;
    result.evicted.clear();
    return result;
  }
  for (const MemoryNote& n : notes) {
    if (n.id != target_id) continue;
    result.note = memory_note_json(n);
    result.note["tier"] = n.tier;
    result.note["weight_effective"] = n.weight_effective;
    break;
  }
  return result;
}

std::vector<nlohmann::json> Workspace::enforce_memory_caps(
    std::vector<MemoryNote>* notes, int64_t now) const {
  std::vector<nlohmann::json> evicted;
  for (MemoryNote& n : *notes) memory_refresh(&n, now);

  auto drop = [&](std::size_t index, const char* reason) {
    const MemoryNote& n = (*notes)[index];
    nlohmann::json e = nlohmann::json::object();
    e["id"] = n.id;
    e["text"] = n.text;
    e["source"] = n.source;
    e["created_at"] = n.created_at;
    e["last_write"] = n.last_write;
    e["weight_base"] = n.weight_base;
    e["weight_effective"] = n.weight_effective;
    e["evicted_at"] = now_iso8601();
    e["reason"] = reason;
    evicted.push_back(e);
    notes->erase(notes->begin() + static_cast<std::ptrdiff_t>(index));
  };

  // Manual notes: the cap is about how many a person is willing to keep, so the
  // one that was confirmed longest ago goes first. A note restated yesterday is
  // still current; one nobody looked at since it was written is not.
  for (;;) {
    std::size_t count = 0;
    std::size_t oldest = 0;
    int64_t oldest_ms = 0;
    for (std::size_t i = 0; i < notes->size(); ++i) {
      if ((*notes)[i].source != "user") continue;
      const int64_t ms = memory_iso_ms((*notes)[i].last_write);
      if (count == 0 || ms < oldest_ms) {
        oldest = i;
        oldest_ms = ms;
      }
      ++count;
    }
    if (count <= kMemoryManualCap) break;
    drop(oldest, "manual_cap");
  }

  // Agent notes: the weakest goes first, oldest among equals - the same order
  // the prompt uses, so what nobody ever sees is what is dropped.
  for (;;) {
    std::size_t count = 0;
    std::size_t weakest = 0;
    double weakest_weight = 0.0;
    int64_t weakest_ms = 0;
    for (std::size_t i = 0; i < notes->size(); ++i) {
      const MemoryNote& n = (*notes)[i];
      if (n.source == "user") continue;
      const int64_t ms = memory_iso_ms(n.last_write);
      const bool worse = count == 0 || n.weight_effective < weakest_weight ||
                         (n.weight_effective == weakest_weight && ms < weakest_ms);
      if (worse) {
        weakest = i;
        weakest_weight = n.weight_effective;
        weakest_ms = ms;
      }
      ++count;
    }
    if (count <= kMemoryAgentCap) break;
    drop(weakest, "agent_cap");
  }

  // The audit goes first: a crash after this line leaves a note that is still
  // in memory.json but already listed as evicted (harmless, and the next
  // eviction logs it again), while losing the line would mean losing the note
  // without a trace.
  if (!evicted.empty()) append_memory_audit(evicted);
  return evicted;
}

bool Workspace::append_memory_audit(const std::vector<nlohmann::json>& evicted) const {
  if (evicted.empty()) return true;
  const std::string path = memory_audit_file();
  std::string existing;
  read_file(path, &existing);
  std::vector<std::string> lines;
  for (const std::string& line : split_lines(existing)) {
    if (!trim(line).empty()) lines.push_back(line);
  }
  for (const nlohmann::json& e : evicted) lines.push_back(dump_json(e));
  if (lines.size() > kMemoryEvictedKeep) {
    lines.erase(lines.begin(), lines.begin() + static_cast<std::ptrdiff_t>(lines.size() - kMemoryEvictedKeep));
  }
  std::string data;
  for (const std::string& line : lines) {
    data += line;
    data += "\n";
  }
  make_dirs(path_parent(path));
  return write_file_atomic(path, data);
}

int Workspace::import_memory_notes(const std::vector<nlohmann::json>& incoming,
                                    std::vector<std::string>* conflicts,
                                    std::string* err) const {
  StateLock lock(state_mutex());
  // The raw notes are kept as they are: a note that came from another device
  // can carry fields this build does not know, and a restore must not drop
  // them on the way in.
  std::vector<nlohmann::json> notes = load_memory(nullptr);
  std::set<std::string> ids;
  for (std::size_t i = 0; i < notes.size(); ++i) {
    const std::string id = memory_str(notes[i], "id");
    if (!id.empty()) ids.insert(id);
  }
  int added = 0;
  for (std::size_t i = 0; i < incoming.size(); ++i) {
    if (!incoming[i].is_object()) continue;
    nlohmann::json note = incoming[i];
    std::string id = memory_str(note, "id");
    if (id.empty()) {
      id = make_id("m");
      note["id"] = id;
    }
    if (ids.count(id) > 0) {
      // The local note wins: it is the one this device has been using.
      if (conflicts != nullptr) conflicts->push_back(id);
      continue;
    }
    ids.insert(id);
    notes.push_back(note);
    ++added;
  }
  if (added == 0) return 0;

  nlohmann::json mem = nlohmann::json::object();
  mem["notes"] = notes;
  mem["updated_at"] = now_iso8601();
  if (!write_file_atomic(memory_file(), dump_json(mem, 2) + "\n", err)) return 0;

  // The caps are the same ones a normal write enforces: too many manual notes
  // lose the oldest confirmation first, too many agent notes lose the
  // weakest. What is dropped lands in the audit.
  std::vector<MemoryNote> loaded = load_memory_notes(nullptr);
  enforce_memory_caps(&loaded, now_ms());
  // Written back in their raw form, so the fields this build does not know
  // stay in the file.
  std::vector<nlohmann::json> kept;
  kept.reserve(loaded.size());
  for (std::size_t i = 0; i < loaded.size(); ++i) {
    kept.push_back(loaded[i].raw.is_object() ? loaded[i].raw : memory_note_json(loaded[i]));
  }
  nlohmann::json mem2 = nlohmann::json::object();
  mem2["notes"] = kept;
  mem2["updated_at"] = now_iso8601();
  if (!write_file_atomic(memory_file(), dump_json(mem2, 2) + "\n", err)) return 0;
  return added;
}

bool Workspace::delete_memory_note(const std::string& note_id, std::string* err) const {
  StateLock lock(state_mutex());
  const std::vector<MemoryNote> notes = load_memory_notes(nullptr);
  std::vector<MemoryNote> kept;
  kept.reserve(notes.size());
  bool removed = false;
  for (const MemoryNote& n : notes) {
    if (n.id == note_id) {
      removed = true;
      continue;
    }
    kept.push_back(n);
  }
  if (!removed) {
    if (err) *err = "memory note not found: " + note_id;
    return false;
  }
  return save_memory_notes(kept, err);
}

MemoryPrompt Workspace::select_memory_for_prompt(const std::string& focus,
                                                 const std::string& seed) const {
  MemoryPrompt out;
  const std::vector<MemoryNote> notes = load_memory_notes(nullptr);
  const std::vector<char32_t> focus_cps = memory_normalized(focus);

  std::vector<std::size_t> manual, strong, medium, weak;
  for (std::size_t i = 0; i < notes.size(); ++i) {
    const std::string& tier = notes[i].tier;
    if (tier == "manual") manual.push_back(i);
    else if (tier == "strong") strong.push_back(i);
    else if (tier == "medium") medium.push_back(i);
    else weak.push_back(i);
  }

  auto by_last_write = [&notes](std::size_t a, std::size_t b) {
    const int64_t am = memory_iso_ms(notes[a].last_write);
    const int64_t bm = memory_iso_ms(notes[b].last_write);
    if (am != bm) return am > bm;
    return notes[a].id < notes[b].id;
  };
  auto by_weight = [&notes, &by_last_write](std::size_t a, std::size_t b) {
    if (notes[a].weight_effective != notes[b].weight_effective) {
      return notes[a].weight_effective > notes[b].weight_effective;
    }
    return by_last_write(a, b);
  };

  std::sort(manual.begin(), manual.end(), by_last_write);
  out.manual = static_cast<int>(manual.size());

  std::sort(strong.begin(), strong.end(), by_weight);
  out.strong_total = static_cast<int>(strong.size());
  if (strong.size() > kMemoryStrongBudget) {
    out.truncated_strong = static_cast<int>(strong.size() - kMemoryStrongBudget);
    strong.resize(kMemoryStrongBudget);
  }
  out.strong = static_cast<int>(strong.size());

  out.medium_total = static_cast<int>(medium.size());
  std::vector<std::pair<double, std::size_t>> matched;
  for (const std::size_t idx : medium) {
    const double relevance = memory_relevance(memory_normalized(notes[idx].text), focus_cps);
    if (relevance >= kMemoryRelevanceMin) matched.push_back(std::make_pair(relevance, idx));
  }
  out.medium_matched = static_cast<int>(matched.size());
  std::vector<std::size_t> chosen_medium;
  if (matched.empty()) {
    // Nothing in this conversation touches the medium notes: fall back to the
    // strongest ones instead of injecting an arbitrary slice.
    std::sort(medium.begin(), medium.end(), by_weight);
    for (std::size_t i = 0; i < medium.size() && i < kMemoryMediumBudget; ++i) {
      chosen_medium.push_back(medium[i]);
    }
  } else {
    std::sort(matched.begin(), matched.end(),
              [&by_weight](const std::pair<double, std::size_t>& a,
                           const std::pair<double, std::size_t>& b) {
                if (a.first != b.first) return a.first > b.first;
                return by_weight(a.second, b.second);
              });
    for (std::size_t i = 0; i < matched.size() && i < kMemoryMediumBudget; ++i) {
      chosen_medium.push_back(matched[i].second);
    }
  }
  out.medium = static_cast<int>(chosen_medium.size());

  out.weak_total = static_cast<int>(weak.size());
  std::vector<std::size_t> chosen_weak;
  {
    // Sorted by id first so the walk is reproducible, then weighted by the
    // effective weight: a note that is only just fading beats one that is
    // nearly gone.
    std::sort(weak.begin(), weak.end(), [&notes](std::size_t a, std::size_t b) {
      return notes[a].id < notes[b].id;
    });
    MemoryRng rng{memory_seed_hash(seed)};
    std::vector<std::size_t> pool = weak;
    while (!pool.empty() && chosen_weak.size() < kMemoryWeakPick) {
      double total = 0.0;
      for (const std::size_t idx : pool) total += notes[idx].weight_effective;
      const bool weighted = total > 0.0;
      if (!weighted) total = static_cast<double>(pool.size());
      const double r =
          (static_cast<double>(rng.next() % 1000000ull) / 1000000.0) * total;
      std::size_t pick = pool.size() - 1;
      double run = 0.0;
      for (std::size_t i = 0; i < pool.size(); ++i) {
        run += weighted ? notes[pool[i]].weight_effective : 1.0;
        if (r < run) {
          pick = i;
          break;
        }
      }
      chosen_weak.push_back(pool[pick]);
      out.weak_ids.push_back(notes[pool[pick]].id);
      pool.erase(pool.begin() + static_cast<std::ptrdiff_t>(pick));
    }
  }
  out.weak = static_cast<int>(chosen_weak.size());

  // The tiers are emitted in a fixed order (manual, strong, medium, weak). It is
  // the order the model should trust them in, and a stable order keeps the
  // prompt prefix cacheable when only one tier changes.
  std::ostringstream body;
  auto emit = [&body, &notes](const char* title, const std::vector<std::size_t>& indexes) {
    if (indexes.empty()) return;
    body << title << "\n";
    for (const std::size_t idx : indexes) {
      body << "- " << memory_bullet(notes[idx].text) << "\n";
    }
  };
  emit("Written down by the user (always in force):", manual);
  emit("Confirmed here:", strong);
  emit("Possibly relevant to this conversation:", chosen_medium);
  emit("Older notes (kept, not confirmed recently):", chosen_weak);
  if (!body.str().empty()) {
    out.text = "\nWorkspace memory (durable notes previously stored for this workspace)\n" +
               body.str();
  }
  return out;
}

std::string Workspace::daily_memory_block() const {
  // The nightly journal is what moves the memory forward: the version is
  // the local day the round last wrote a page. A round that wrote nothing,
  // or a journal that never ran, leaves the version where it was - so with
  // the journal switched off the block does not change at all, not even at
  // midnight.
  //
  // Keying the version on the calendar day instead rebuilt the block every
  // midnight even with the journal off, and every note written during the
  // day slipped into the prompt without anybody deciding that it should.
  const std::string path = path_join(path_join(run_dir_, "memory"), "daily.md");
  const std::string version = memory_journal_version(journal_nightly_state());
  // The sample of the fading tier is drawn with a seed that is stable for a
  // whole day (docs/memory-design.md 4.4): the same notes come back when
  // the block is built again. It does not make the prompt churn - the block
  // is read back from disk byte for byte.
  const std::string seed = id() + "|" + local_date_string(now_ms());

  {
    std::string cached;
    std::string stored;
    std::string body;
    if (read_file(path, &cached) && memory_snapshot_split(cached, &stored, &body) &&
        !memory_version_advanced(version, stored)) {
      return body;
    }
  }

  // The journal advanced (or there is no block yet): build the new version.
  // The tiers are ranked by weight alone (no focus): a block that depends on
  // the question of the moment would change with every turn, which is
  // exactly what this design removes.
  const MemoryPrompt selected = select_memory_for_prompt(std::string(), seed);
  if (selected.truncated_strong > 0) {
    // The strong notes that did not fit are worth saying out loud: the
    // operator cannot see them in the prompt and would wonder why.
    log("warn", "memory: " + std::to_string(selected.strong_total) +
                    " strong notes, " + std::to_string(selected.strong) +
                    " fit the prompt budget (truncated " +
                    std::to_string(selected.truncated_strong) + ")");
  }
  {
    StateLock lock(state_mutex());
    std::string cached;
    std::string stored;
    std::string body;
    if (read_file(path, &cached) && memory_snapshot_split(cached, &stored, &body) &&
        !memory_version_advanced(version, stored)) {
      return body;
    }
    write_file_atomic(path, memory_snapshot_header(version) + selected.text);
  }
  return selected.text;
}

std::vector<nlohmann::json> Workspace::recent_evictions(std::size_t max) const {
  std::vector<nlohmann::json> out;
  std::string data;
  if (!read_file(memory_audit_file(), &data)) return out;
  std::vector<nlohmann::json> all;
  for (const std::string& line : split_lines(data)) {
    const std::string trimmed = trim(line);
    if (trimmed.empty()) continue;
    nlohmann::json j = nlohmann::json::parse(trimmed, nullptr, false);
    if (!j.is_discarded()) all.push_back(j);
  }
  const std::size_t start = all.size() > max ? all.size() - max : 0;
  for (std::size_t i = start; i < all.size(); ++i) out.push_back(all[i]);
  return out;
}

std::string Workspace::journal_dir() const { return path_join(run_dir_, "journal"); }

std::string Workspace::journal_archive_dir() const {
  return path_join(run_dir_, "journal_archive");
}

std::string Workspace::knowledge_dir() const { return path_join(run_dir_, "knowledge"); }

std::string Workspace::image_fingerprint(const ImageAttachment& att) const {
  if (!att.sha256.empty()) return att.sha256;
  // A picture stored before the fingerprint existed: hash it once, here.
  const std::string absolute = layer_image_absolute(*this, att.path);
  if (absolute.empty() || !path_is_file(absolute)) return std::string();
  const std::string mtime = file_mtime_iso(absolute);
  {
    std::lock_guard<std::mutex> lock(image_fingerprint_mutex());
    std::map<std::string, std::pair<std::string, std::string> >::const_iterator it =
        image_fingerprint_cache().find(absolute);
    if (it != image_fingerprint_cache().end() && it->second.first == mtime) {
      return it->second.second;
    }
  }
  std::string bytes;
  if (!read_file_binary(absolute, &bytes, 64u * 1024u * 1024u)) return std::string();
  const std::string sha = sha256_hex(bytes);
  std::lock_guard<std::mutex> lock(image_fingerprint_mutex());
  image_fingerprint_cache()[absolute] = std::make_pair(mtime, sha);
  return sha;
}

std::string Workspace::image_placeholder_line(const ImageAttachment& att) const {
  std::ostringstream out;
  out << "[图片";
  const std::string sha = image_fingerprint(att);
  if (!sha.empty()) out << " sha256:" << sha.substr(0, 12);
  if (!att.mime.empty()) out << " " << att.mime;
  int width = att.width;
  int height = att.height;
  if (width <= 0 || height <= 0) {
    const std::string absolute = layer_image_absolute(*this, att.path);
    std::string bytes;
    if (!absolute.empty() && read_file_binary(absolute, &bytes, 64u * 1024u * 1024u)) {
      image_dimensions(bytes, &width, &height);
    }
  }
  if (width > 0 && height > 0) out << " " << width << "x" << height;
  long long bytes = att.bytes;
  if (bytes <= 0) {
    const std::string absolute = layer_image_absolute(*this, att.path);
    if (!absolute.empty()) bytes = static_cast<long long>(file_size(absolute));
  }
  if (bytes > 0) out << " " << bytes << " 字节";
  out << "]";
  return out.str();
}

bool Workspace::find_image_by_sha(const std::string& sha_prefix, std::string* out_path,
                                  std::string* out_mime, std::string* out_sha) const {
  if (out_path) out_path->clear();
  if (out_mime) out_mime->clear();
  if (out_sha) out_sha->clear();
  const std::string want = to_lower(trim(sha_prefix));
  if (want.size() < 8) return false;
  for (std::size_t i = 0; i < want.size(); ++i) {
    const char c = want[i];
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!hex) return false;
  }
  // The pictures live in two places: the ones a person pasted and the ones
  // a tool loaded. Both are under the artifacts directory.
  const std::vector<std::string> dirs = {artifacts_dir(),
                                         path_join(artifacts_dir(), "images")};
  constexpr std::size_t kMaxCandidates = 500;
  constexpr std::size_t kMaxHashBytes = 64u * 1024u * 1024u;
  std::vector<std::string> named;   // the files whose name is the fingerprint
  std::vector<std::string> others;  // the files stored before the naming was
  std::size_t seen = 0;
  for (std::size_t d = 0; d < dirs.size(); ++d) {
    std::vector<DirEntryInfo> entries;
    if (!list_directory(dirs[d], &entries, nullptr)) continue;
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (entries[i].is_dir) continue;
      if (!layer_image_extension(path_extension(entries[i].name))) continue;
      if (++seen > kMaxCandidates) break;
      // A picture stored now is named after its fingerprint: the name is the
      // answer, no hashing needed. Only a full fingerprint counts - a short
      // prefix would match the random names of the pictures stored before
      // this naming existed, and then the wrong picture would come back.
      const std::string stem = path_stem(entries[i].name);
      const bool addressed = stem.size() == 4 + 64 && starts_with(stem, "img_");
      if (addressed) {
        if (starts_with(stem.substr(4), want)) named.push_back(entries[i].path);
        // A picture named after another fingerprint cannot be this one.
        continue;
      }
      others.push_back(entries[i].path);
    }
  }
  std::vector<std::string> candidates = named;
  if (candidates.empty()) {
    // A picture stored before the naming was in place: find it by hashing.
    for (std::size_t i = 0; i < others.size(); ++i) {
      std::string bytes;
      if (!read_file_binary(others[i], &bytes, kMaxHashBytes)) continue;
      if (sha256_hex(bytes).compare(0, want.size(), want) == 0) candidates.push_back(others[i]);
    }
  }
  if (candidates.empty()) return false;
  const std::string& file = candidates[0];
  std::string bytes;
  if (!read_file_binary(file, &bytes, kMaxHashBytes)) return false;
  const char* mime = sniff_image_mime(bytes);
  if (!mime) return false;
  if (out_path) *out_path = file;
  if (out_mime) *out_mime = mime;
  if (out_sha) *out_sha = sha256_hex(bytes);
  return true;
}

bool Workspace::store_picture(const std::string& subdir, const std::string& bytes,
                              const std::string& mime, std::string* out_path,
                              std::string* out_sha, int* out_width, int* out_height,
                              std::string* err) const {
  const std::string dir =
      subdir.empty() ? artifacts_dir() : path_join(artifacts_dir(), subdir);
  if (!make_dirs(dir)) {
    if (err) *err = "cannot create " + dir;
    return false;
  }
  const std::string sha = sha256_hex(bytes);
  // The name is the fingerprint: the same picture is stored once, and a
  // fingerprint names the file without hashing anything.
  const std::string file = path_join(dir, "img_" + sha + image_extension_for(mime));
  if (!path_exists(file) && !write_file(file, bytes, false, err)) return false;
  int width = 0;
  int height = 0;
  image_dimensions(bytes, &width, &height);
  if (out_path) *out_path = display_path(file);
  if (out_sha) *out_sha = sha;
  if (out_width) *out_width = width;
  if (out_height) *out_height = height;
  return true;
}

MemoryLayerResults Workspace::memory_find_layers(const MemoryLayerQuery& query) const {
  MemoryLayerResults out;
  const std::string needle = trim(query.text);
  const bool cs = query.case_sensitive;
  const std::string sig = layer_signature(query);

  std::vector<std::string> kinds = query.kinds;
  if (kinds.empty()) {
    kinds.push_back("conversation");
    kinds.push_back("journal");
    kinds.push_back("knowledge");
  }
  const bool want_conv = std::find(kinds.begin(), kinds.end(), "conversation") != kinds.end();
  const bool want_journal = std::find(kinds.begin(), kinds.end(), "journal") != kinds.end();
  const bool want_knowledge = std::find(kinds.begin(), kinds.end(), "knowledge") != kinds.end();

  const int64_t from_ms = query.from.empty() ? 0 : memory_iso_ms(query.from);
  const int64_t to_ms = query.to.empty() ? 0 : memory_iso_ms(query.to);
  const bool oldest = query.order == "oldest";
  // The round's own session is not a conversation the person had (see the
  // "conversation" loop below).
  const NightlyJournalState nightly = journal_nightly_state();

  std::vector<MemoryLayerItem> hits;

  // ---- L1: what was said ------------------------------------------------
  if (want_conv) {
    const std::vector<SessionInfo> sessions = list_sessions();
    std::size_t scanned = 0;
    for (std::size_t s = 0; s < sessions.size(); ++s) {
      if (scanned >= kLayerMaxSessions) {
        out.truncated = true;
        break;
      }
      if (hits.size() >= kLayerMaxCollected) {
        out.truncated = true;
        break;
      }
      const SessionInfo& info = sessions[s];
      if (!query.source_id.empty() && query.source_id != info.id) continue;
      // The nightly round runs in a session of its own. Its "question" is the
      // round's instruction and its "answer" is the page it is writing, so
      // letting it find itself means reading last night's thinking as if it
      // were the day's work - and every read becomes material for the next
      // search. A machine talking to itself is not a conversation the person
      // had.
      if (!nightly.session_id.empty() && info.id == nightly.session_id) continue;
      ++scanned;
      const std::string file = session_file_for(sessions_dir(), info.id);
      if (file_size(file) > kLayerMaxSessionBytes) {
        out.partial = true;
        out.failures.push_back("session " + info.id + " is too big to read");
        continue;
      }
      Session session;
      std::string err;
      if (!load_session(info.id, &session, &err)) {
        out.partial = true;
        out.failures.push_back("session " + info.id + ": " + err);
        continue;
      }
      for (std::size_t m = 0; m < session.messages.size(); ++m) {
        const Message& msg = session.messages[m];
        if (msg.role != "user" && msg.role != "assistant") continue;
        const std::string& text = msg.content;
        // The pictures of a message are part of what it said: they show up as
        // one line each, so a message that carried a picture is findable even
        // when it carried no words at all.
        std::string searchable = text;
        std::vector<std::string> placeholders;
        for (std::size_t p = 0; p < msg.images.size(); ++p) {
          const std::string line = image_placeholder_line(msg.images[p]);
          placeholders.push_back(line);
          if (!searchable.empty()) searchable += "\n";
          searchable += line;
        }
        if (searchable.empty()) continue;
        const int64_t when = memory_iso_ms(msg.created_at);
        if (from_ms > 0 && when > 0 && when < from_ms) continue;
        if (to_ms > 0 && when > 0 && when >= to_ms) continue;
        std::size_t at = 0;
        if (!needle.empty()) {
          const std::vector<std::size_t> ats = layer_matches(searchable, needle, cs);
          if (ats.empty()) continue;
          at = ats[0];
        }
        MemoryLayerItem item;
        item.ref = "conv:" + info.id + "#m" + std::to_string(m);
        item.kind = "conversation";
        item.time = msg.created_at.empty() ? info.updated_at : msg.created_at;
        item.title = info.title;
        item.who = msg.role;
        item.text = layer_excerpt(searchable, at, needle.size());
        if (item.text.empty() && !placeholders.empty()) item.text = placeholders[0];
        item.source = info.id;
        item.images = placeholders;
        hits.push_back(item);
        if (hits.size() >= kLayerMaxCollected) {
          out.truncated = true;
          break;
        }
      }
      // The compacted summary is what is left of the older turns: it is a
      // record of what was said, too, and it is what the model itself keeps.
      if (!session.summary.empty()) {
        const std::vector<std::size_t> ats = layer_matches(session.summary, needle, cs);
        if (!ats.empty()) {
          MemoryLayerItem item;
          item.ref = "conv-summary:" + info.id;
          item.kind = "conversation";
          item.time = info.updated_at;
          item.title = info.title;
          item.text = layer_excerpt(session.summary, ats[0], needle.size());
          item.source = info.id;
          hits.push_back(item);
        }
      }
    }
  }

  // ---- L2 and L3: what was written down ---------------------------------
  struct WrittenLayer {
    const char* kind;
    const char* dir_kind;  ///< "journal" | "knowledge"
  };
  const WrittenLayer written[] = {{"journal", "journal"}, {"knowledge", "knowledge"}};
  // The directories of the written layers: the journal has two - the pages
  // in the working set and the ones that were archived out of it. Both are
  // searched: housekeeping is not amnesia.
  std::vector<std::string> journal_dirs;
  journal_dirs.push_back(journal_dir());
  journal_dirs.push_back(journal_archive_dir());
  for (std::size_t w = 0; w < 2; ++w) {
    const bool want = (w == 0) ? want_journal : want_knowledge;
    if (!want) continue;
    const std::size_t dir_count = (w == 0) ? journal_dirs.size() : 1;
    for (std::size_t d = 0; d < dir_count; ++d) {
    const std::string dir = (w == 0) ? journal_dirs[d] : knowledge_dir();
    const std::vector<LayerFile> files = layer_files(dir);
    for (std::size_t i = 0; i < files.size(); ++i) {
      if (hits.size() >= kLayerMaxCollected) {
        out.truncated = true;
        break;
      }
      const LayerFile& f = files[i];
      if (!query.source_id.empty() && query.source_id != f.name && query.source_id != f.slug) {
        continue;
      }
      std::string text;
      if (!read_file(f.path, &text, kLayerMaxFileBytes, nullptr)) {
        out.partial = true;
        out.failures.push_back(std::string(written[w].dir_kind) + " " + f.name + ": cannot read");
        continue;
      }
      std::string time = f.time;
      std::string title = f.slug;
      if (w == 0) {
        // The day is the file name; the mtime is only a fallback.
        if (f.slug.size() == 10 && f.slug[4] == '-' && f.slug[7] == '-') {
          time = f.slug + "T00:00:00Z";
        }
        title = f.name;
      } else {
        title = layer_title(text, f.slug);
      }
      const int64_t when = memory_iso_ms(time);
      if (from_ms > 0 && when > 0 && when < from_ms) continue;
      if (to_ms > 0 && when > 0 && when >= to_ms) continue;
      const std::vector<std::size_t> ats = layer_matches(text, needle, cs);
      const std::size_t use = needle.empty() ? (ats.empty() ? 0u : 1u) : ats.size();
      std::size_t taken = 0;
      for (std::size_t a = 0; a < use && taken < kLayerMaxHitsPerFile; ++a) {
        const std::size_t at = needle.empty() ? 0 : ats[a];
        MemoryLayerItem item;
        const std::size_t line = layer_line_start(text, at);
        if (w == 0) {
          item.ref = "journal:" + f.name + "#c" + std::to_string(line);
        } else {
          item.ref = "knowledge:" + f.slug + "#c" + std::to_string(line);
        }
        item.kind = written[w].kind;
        item.time = time;
        item.title = title;
        item.text = layer_excerpt(text, at, needle.size());
        item.source = w == 0 ? f.name : f.slug;
        hits.push_back(item);
        ++taken;
      }
    }
    }
  }

  // Newest first, unless the caller asked for the oldest.
  std::stable_sort(hits.begin(), hits.end(),
                   [&oldest](const MemoryLayerItem& a, const MemoryLayerItem& b) {
                     const int64_t ta = memory_iso_ms(a.time);
                     const int64_t tb = memory_iso_ms(b.time);
                     if (ta != tb) return oldest ? (ta < tb) : (ta > tb);
                     // Same moment: the order has to be a total one, or the
                     // cursor would not know which hit it names.
                     return oldest ? (a.ref < b.ref) : (a.ref > b.ref);
                   });

  std::size_t start = 0;
  if (!query.cursor.empty()) {
    int64_t cursor_time = 0;
    std::string cursor_ref;
    if (!layer_cursor_parse(query.cursor, sig, &cursor_time, &cursor_ref)) {
      out.error = "cursorExpired: the cursor belongs to another query - search again";
      return out;
    }
    // The next page starts after the hit the cursor names.
    start = hits.size();
    for (std::size_t i = 0; i < hits.size(); ++i) {
      const int64_t t = memory_iso_ms(hits[i].time);
      const bool after =
          oldest ? (t > cursor_time || (t == cursor_time && hits[i].ref > cursor_ref))
                 : (t < cursor_time || (t == cursor_time && hits[i].ref < cursor_ref));
      if (after) {
        start = i;
        break;
      }
    }
  }
  if (start > hits.size()) start = hits.size();
  const std::size_t limit = query.limit == 0 ? 8 : query.limit;
  for (std::size_t i = start; i < hits.size() && out.items.size() < limit; ++i) {
    out.items.push_back(hits[i]);
  }
  if (start + out.items.size() < hits.size()) {
    const MemoryLayerItem& last = out.items[out.items.size() - 1];
    out.next_cursor = layer_cursor(memory_iso_ms(last.time), last.ref, sig);
  }
  return out;
}

MemoryLayerRead Workspace::memory_read_layer(const std::string& ref, std::size_t offset,
                                             std::size_t limit) const {
  MemoryLayerRead out;
  out.ref = ref;
  const std::string r = trim(ref);
  const std::size_t colon = r.find(':');
  if (colon == std::string::npos) {
    out.error = "bad ref '" + ref + "': expected conv:<session>, journal:<file> or knowledge:<page>";
    return out;
  }
  const std::string kind = r.substr(0, colon);
  const std::string rest = r.substr(colon + 1);
  if (limit == 0 || limit > kLayerReadMax) limit = kLayerReadMax;
  // The journal pages get a tighter read ceiling than the topic pages: they
  // are read on demand and paged, so one read hands back a piece, not the
  // whole page - and the piece says where the next one starts.
  if (kind == "journal" && limit > kJournalReadMaxBytes) limit = kJournalReadMaxBytes;

  if (kind == "conv") {
    std::string sid = rest;
    std::size_t index = 0;
    bool want_summary = true;
    const std::size_t hash = rest.rfind('#');
    if (hash != std::string::npos) {
      const std::string tail = rest.substr(hash + 1);
      if (tail.size() > 1 && tail[0] == 'm') {
        sid = rest.substr(0, hash);
        index = 0;
        for (std::size_t i = 1; i < tail.size(); ++i) {
          if (tail[i] < '0' || tail[i] > '9') {
            index = 0;
            break;
          }
          index = index * 10 + static_cast<std::size_t>(tail[i] - '0');
        }
        want_summary = false;
      }
    }
    Session session;
    std::string err;
    if (!load_session(sid, &session, &err)) {
      out.error = "cannot read session " + sid + ": " + err;
      return out;
    }
    out.kind = "conversation";
    out.title = session.info.title;
    out.time = session.info.updated_at;
    std::string content;
    if (want_summary) {
      content = session.summary;
    } else {
      if (index >= session.messages.size()) {
        out.error = "no message " + std::to_string(index) + " in session " + sid;
        return out;
      }
      const Message& msg = session.messages[index];
      content = msg.content;
      for (std::size_t p = 0; p < msg.images.size(); ++p) {
        out.images.push_back(image_placeholder_line(msg.images[p]));
      }
      out.who = msg.role;
      out.time = msg.created_at.empty() ? out.time : msg.created_at;
    }
    out.total_chars = content.size();
    std::size_t next = 0;
    out.content = layer_slice(content, offset, limit, &out.has_next, &next);
    out.offset = offset;
    out.ok = true;
    return out;
  }

  if (kind == "journal" || kind == "knowledge") {
    std::string name = rest;
    std::size_t at = 0;
    const std::size_t hash = rest.rfind('#');
    if (hash != std::string::npos) {
      const std::string tail = rest.substr(hash + 1);
      name = rest.substr(0, hash);
      if (tail.size() > 1 && tail[0] == 'c') {
        at = 0;
        for (std::size_t i = 1; i < tail.size(); ++i) {
          if (tail[i] < '0' || tail[i] > '9') {
            at = 0;
            break;
          }
          at = at * 10 + static_cast<std::size_t>(tail[i] - '0');
        }
      }
    }
    std::string path;
    if (kind == "journal") {
      path = path_join(journal_dir(), name);
      // The page may have been archived out of the working set: it is still
      // on disk, and a read that named it still finds it.
      if (!path_exists(path)) {
        const std::string archived = path_join(journal_archive_dir(), name);
        if (path_exists(archived)) path = archived;
      }
    } else {
      path = path_join(knowledge_dir(), name + ".md");
      if (!path_exists(path)) path = path_join(knowledge_dir(), name);
    }
    std::string text;
    bool cut = false;
    if (!read_file(path, &text, kLayerMaxFileBytes, &cut)) {
      out.error = "cannot read " + kind + " '" + name + "'";
      return out;
    }
    // The page on disk is bigger than the ceiling: what came back is its
    // head. Said out loud, so nobody mistakes it for the whole page.
    out.truncated = cut;
    out.kind = kind;
    out.title = kind == "journal" ? name : layer_title(text, name);
    out.time = file_mtime_iso(path);
    out.total_chars = text.size();
    std::size_t next = 0;
    // Where the read starts: the offset the caller asked for, or the
    // position the ref carries (`journal:<file>.md#c<offset>`). The offset
    // wins, because it is what the previous read handed back as its
    // nextOffset - without that, a long page could not be paged through and
    // the rest of it was unreachable.
    const std::size_t start = offset > 0 ? offset : at;
    out.content = layer_slice(text, start, limit, &out.has_next, &next);
    out.offset = start;
    out.ok = true;
    return out;
  }

  out.error = "unknown memory layer '" + kind + "'";
  return out;
}

MemoryLayerRead Workspace::knowledge_open(const std::string& title_in, std::size_t offset,
                                          std::size_t limit) const {
  MemoryLayerRead out;
  const std::string want = layer_page_name(title_in);
  if (want.empty()) {
    out.error = "which page? Give the page name (the title in its '# heading').";
    return out;
  }
  if (limit == 0 || limit > kLayerReadMax) limit = kLayerReadMax;

  const std::vector<LayerFile> files = layer_files(knowledge_dir());
  LayerFile hit;
  std::string hit_text;
  std::string hit_title;
  for (std::size_t i = 0; i < files.size(); ++i) {
    std::string text;
    if (!read_file(files[i].path, &text, kLayerMaxFileBytes, nullptr)) continue;
    const std::string page_title = layer_title(text, files[i].slug);
    if (layer_page_is(files[i], want, page_title)) {
      hit = files[i];
      hit_text = text;
      hit_title = page_title;
      break;
    }
  }
  if (hit.path.empty()) {
    out.error = "no page named '" + want + "'";
    std::string known;
    for (std::size_t i = 0; i < files.size(); ++i) {
      if (!known.empty()) known += ", ";
      known += files[i].slug;
    }
    if (!known.empty()) out.error += " (there are: " + known + ")";
    return out;
  }

  out.kind = "knowledge";
  out.title = hit_title.empty() ? hit.slug : hit_title;
  out.time = hit.time;
  out.total_chars = hit_text.size();
  std::size_t next = 0;
  out.content = layer_slice(hit_text, offset, limit, &out.has_next, &next);
  out.offset = offset;

  // The relations are computed from the pages as they are now: a link that
  // points at a page nobody wrote is a thing to fix, not to store.
  const std::vector<std::string> links = layer_links(hit_text);
  nlohmann::json related = nlohmann::json::object();
  nlohmann::json link_json = nlohmann::json::array();
  nlohmann::json missing_json = nlohmann::json::array();
  nlohmann::json from_json = nlohmann::json::array();
  for (std::size_t i = 0; i < links.size(); ++i) {
    const std::string link = links[i];
    bool found = false;
    for (std::size_t f = 0; f < files.size(); ++f) {
      std::string text;
      if (!read_file(files[f].path, &text, kLayerMaxFileBytes, nullptr)) continue;
      const std::string page_title = layer_title(text, files[f].slug);
      if (layer_page_is(files[f], link, page_title)) {
        found = true;
        break;
      }
    }
    if (found) {
      link_json.push_back(link);
    } else {
      missing_json.push_back(link);
    }
  }
  // Who links here?
  for (std::size_t f = 0; f < files.size(); ++f) {
    if (files[f].path == hit.path) continue;
    std::string text;
    if (!read_file(files[f].path, &text, kLayerMaxFileBytes, nullptr)) continue;
    const std::vector<std::string> other = layer_links(text);
    for (std::size_t i = 0; i < other.size(); ++i) {
      if (to_lower(other[i]) == to_lower(out.title) || to_lower(other[i]) == to_lower(hit.slug)) {
        const std::string page_title = layer_title(text, files[f].slug);
        from_json.push_back(page_title.empty() ? files[f].slug : page_title);
        break;
      }
    }
  }
  if (!link_json.empty()) related["links"] = link_json;
  if (!from_json.empty()) related["linkedFrom"] = from_json;
  if (!missing_json.empty()) related["missing"] = missing_json;
  if (!related.empty()) out.related = related;
  out.ok = true;
  return out;
}

KnowledgeCatalog Workspace::knowledge_catalog(const std::string& focus,
                                              std::size_t max_lines) const {
  KnowledgeCatalog out;
  if (max_lines == 0) return out;

  struct Page {
    std::string title;
    std::string slug;
    std::string description;
    std::string time;
    double relevance = 0.0;
    /// The pages this one links to.
    std::vector<std::string> links;
    /// The pages this one links to that nobody has written yet. A link to a
    /// page that does not exist is a thing to fix, not to store - and the
    /// catalog is where the model would otherwise stumble over it.
    std::vector<std::string> missing;
  };
  std::vector<Page> pages;
  std::string index_text;
  const std::vector<LayerFile> files = layer_files(knowledge_dir());
  for (std::size_t i = 0; i < files.size(); ++i) {
    const LayerFile& f = files[i];
    if (f.slug == "index") {
      // The catalog the agent wrote: it holds the descriptions, not a page.
      std::string text;
      if (read_file(f.path, &text, kLayerMaxFileBytes, nullptr)) index_text = text;
      continue;
    }
    std::string text;
    if (!read_file(f.path, &text, kLayerMaxFileBytes, nullptr)) continue;
    Page p;
    p.slug = f.slug;
    p.title = layer_title(text, f.slug);
    p.time = f.time;
    p.links = layer_links(text);
    pages.push_back(p);
  }
  // Which links point at pages nobody has written yet. The relation is
  // computed from the pages as they are now - a link to a page that does not
  // exist is a thing to fix, and the catalog is where the model would
  // otherwise stumble over it.
  {
    std::vector<std::pair<std::string, std::string> > known;  // (lower name, title)
    for (std::size_t i = 0; i < pages.size(); ++i) {
      known.push_back(std::make_pair(to_lower(pages[i].slug), pages[i].title));
      known.push_back(std::make_pair(to_lower(pages[i].title), pages[i].title));
    }
    for (std::size_t i = 0; i < pages.size(); ++i) {
      for (std::size_t k = 0; k < pages[i].links.size(); ++k) {
        const std::string& link = pages[i].links[k];
        bool found = false;
        for (std::size_t n = 0; n < known.size(); ++n) {
          if (known[n].first == to_lower(link)) {
            found = true;
            break;
          }
        }
        if (found) continue;
        bool already = false;
        for (std::size_t m = 0; m < pages[i].missing.size(); ++m) {
          if (pages[i].missing[m] == link) {
            already = true;
            break;
          }
        }
        if (!already) pages[i].missing.push_back(link);
      }
    }
  }
  const std::map<std::string, std::string> descriptions = layer_index_descriptions(index_text);
  const std::vector<char32_t> focus_cps = memory_normalized(focus);
  for (std::size_t i = 0; i < pages.size(); ++i) {
    std::map<std::string, std::string>::const_iterator it =
        descriptions.find(to_lower(pages[i].title));
    if (it == descriptions.end()) it = descriptions.find(to_lower(pages[i].slug));
    if (it != descriptions.end()) pages[i].description = it->second;
    pages[i].relevance = memory_relevance(
        memory_normalized(pages[i].title + " " + pages[i].description), focus_cps);
  }
  std::stable_sort(pages.begin(), pages.end(), [](const Page& a, const Page& b) {
    if (a.relevance != b.relevance) return a.relevance > b.relevance;
    if (a.time != b.time) return a.time > b.time;
    return a.title < b.title;
  });

  out.pages = static_cast<int>(pages.size());
  if (pages.empty()) return out;

  std::ostringstream body;
  std::size_t listed = 0;
  std::size_t chars = 0;
  for (std::size_t i = 0; i < pages.size() && listed < max_lines; ++i) {
    std::ostringstream line;
    line << "- [[" << pages[i].title << "]]";
    if (!pages[i].description.empty()) line << " " << pages[i].description;
    line << "\n";
    const std::string text = line.str();
    // The budget is lines AND characters (docs/memory-design.md 4.4): forty
    // lines of long descriptions are far more than the block is allowed to
    // cost, and the character cap is what keeps that true.
    if (listed > 0 && chars + text.size() > kCatalogCharBudget) break;
    body << text;
    chars += text.size();
    ++listed;
  }
  out.listed = static_cast<int>(listed);
  const std::size_t hidden = pages.size() - listed;

  // The links that point at pages nobody wrote yet. Naming them here is the
  // difference between "the link is broken" and "the model follows it and
  // finds nothing".
  std::vector<std::string> broken;
  for (std::size_t i = 0; i < pages.size(); ++i) {
    for (std::size_t k = 0; k < pages[i].missing.size(); ++k) {
      const std::string line = "[[" + pages[i].missing[k] + "]] (from " + pages[i].title + ")";
      bool already = false;
      for (std::size_t m = 0; m < broken.size(); ++m) {
        if (broken[m] == line) {
          already = true;
          break;
        }
      }
      if (!already) broken.push_back(line);
    }
  }

  std::ostringstream out_text;
  out_text << "\nKnowledge pages (what this workspace understands about people, things and "
              "systems - your own notes, one page per thing)\n";
  out_text << body.str();
  if (hidden > 0) {
    out_text << "(" << hidden << " more page" << (hidden == 1 ? "" : "s")
             << " not listed; ask for one by name, or search with toolkit_memory_find)\n";
  }
  if (!broken.empty()) {
    out_text << "(" << broken.size() << " link" << (broken.size() == 1 ? "" : "s")
             << " point at pages that do not exist yet: ";
    for (std::size_t i = 0; i < broken.size(); ++i) {
      if (i > 0) out_text << ", ";
      out_text << broken[i];
    }
    out_text << " - write the page, or fix the link)\n";
  }
  out_text << "Read one with toolkit_knowledge_open(\"<title>\"). Write one with the file tools: "
              ".tea_agent_run/knowledge/<slug>.md, first line \"# Title\", link to another page with "
              "[[Title]]. A page is for an understanding that lasts; a fact you need every time "
              "belongs in the notes above.\n";
  out.text = out_text.str();
  return out;
}

std::vector<nlohmann::json> Workspace::knowledge_pages() const {
  std::vector<nlohmann::json> out;
  std::string index_text;
  const std::vector<LayerFile> files = layer_files(knowledge_dir());
  for (std::size_t i = 0; i < files.size(); ++i) {
    if (files[i].slug == "index") {
      std::string text;
      if (read_file(files[i].path, &text, kLayerMaxFileBytes, nullptr)) index_text = text;
    }
  }
  const std::map<std::string, std::string> descriptions = layer_index_descriptions(index_text);
  for (std::size_t i = 0; i < files.size(); ++i) {
    const LayerFile& f = files[i];
    std::string text;
    if (!read_file(f.path, &text, kLayerMaxFileBytes, nullptr)) continue;
    const std::string title = layer_title(text, f.slug);
    std::string description;
    std::map<std::string, std::string>::const_iterator it = descriptions.find(to_lower(title));
    if (it == descriptions.end()) it = descriptions.find(to_lower(f.slug));
    if (it != descriptions.end()) description = it->second;
    nlohmann::json links = nlohmann::json::array();
    const std::vector<std::string> linked = layer_links(text);
    for (std::size_t k = 0; k < linked.size(); ++k) links.push_back(linked[k]);
    nlohmann::json page = nlohmann::json::object();
    page["slug"] = f.slug;
    page["title"] = title;
    page["description"] = description;
    page["mtime"] = f.time;
    page["bytes"] = static_cast<long long>(text.size());
    page["links"] = links;
    page["is_index"] = (f.slug == "index");
    out.push_back(page);
  }
  std::sort(out.begin(), out.end(),
            [](const nlohmann::json& a, const nlohmann::json& b) {
              const std::string ta = a.value("title", std::string());
              const std::string tb = b.value("title", std::string());
              return ta < tb;
            });
  return out;
}

bool Workspace::knowledge_read(const std::string& slug, std::string* content,
                               std::string* title, std::string* err) const {
  if (!layer_slug_ok(slug)) {
    if (err) *err = "bad page name";
    return false;
  }
  const std::string path = path_join(knowledge_dir(), slug + ".md");
  std::string text;
  if (!read_file(path, &text, kLayerMaxFileBytes, nullptr)) {
    if (err) *err = "no page named '" + slug + "'";
    return false;
  }
  if (content) *content = text;
  if (title) *title = layer_title(text, slug);
  return true;
}

bool Workspace::knowledge_write(const std::string& slug, const std::string& content,
                                std::string* err) const {
  if (!layer_slug_ok(slug)) {
    if (err) *err = "bad page name";
    return false;
  }
  return write_layer_page(knowledge_dir(), slug + ".md", content,
                            kKnowledgePageMaxBytes, err);
}

bool Workspace::knowledge_delete(const std::string& slug, std::string* err) const {
  if (!layer_slug_ok(slug)) {
    if (err) *err = "bad page name";
    return false;
  }
  const std::string path = path_join(knowledge_dir(), slug + ".md");
  if (!path_exists(path)) {
    if (err) *err = "no page named '" + slug + "'";
    return false;
  }
  return remove_path(path, false, err);
}

/// Is `child` inside `dir`?
///
/// The two paths are compared as ABSOLUTE paths, not as canonical ones: a
/// file that does not exist yet has no canonical form (the platform cannot
/// open it), and comparing a canonical parent with a lexical child is how a
/// ceiling quietly stops applying to the very file it was written for.
static bool path_under_dir(const std::string& child, const std::string& dir) {
  std::string c = path_absolute(child);
  std::string d = path_absolute(dir);
  for (std::size_t i = 0; i < c.size(); ++i) if (c[i] == '\\') c[i] = '/';
  for (std::size_t i = 0; i < d.size(); ++i) if (d[i] == '\\') d[i] = '/';
#ifdef _WIN32
  c = to_lower(c);
  d = to_lower(d);
#endif
  if (!d.empty() && d[d.size() - 1] != '/') d += '/';
  return c.size() > d.size() && c.compare(0, d.size(), d) == 0;
}

std::size_t Workspace::page_write_ceiling(const std::string& absolute_path) const {
  if (absolute_path.empty()) return 0;
  const std::string name = path_filename(absolute_path);
  const std::string stem = path_stem(name);
  // The day pages: one page per day, and the page is read back into the
  // context, so a page that grew without a bound is a page that eats the
  // window. Two places hold them: the layer's own directory, and the one
  // the nightly round is told to write (.tea_agent_run/journal under the
  // workspace root).
  if (layer_date_ok(stem)) {
    const std::string dirs[2] = {journal_dir(),
                                 path_join(path_join(root_, ".tea_agent_run"), "journal")};
    for (std::size_t i = 0; i < 2; ++i) {
      if (path_under_dir(absolute_path, dirs[i])) return kJournalPageMaxBytes;
    }
  }
  // The topic pages: the ceiling is higher (a topic page is a thing, a day
  // page is a day), but it is not unbounded either.
  if (path_under_dir(absolute_path, knowledge_dir())) return kKnowledgePageMaxBytes;
  return 0;
}

int Workspace::gc_journal_pages(int max_age_days, bool dry_run, std::string* err) const {
  return gc_journal_pages_at(run_dir_, max_age_days, dry_run, err);
}

int Workspace::gc_journal_pages_at(const std::string& run_dir, int max_age_days,
                                   bool dry_run, std::string* err) {
  if (max_age_days <= 0) return 0;
  const std::vector<LayerFile> files = layer_files(path_join(run_dir, "journal"));
  // The days, newest first.
  std::vector<std::pair<std::string, std::string>> dated;
  for (std::size_t i = 0; i < files.size(); ++i) {
    if (!layer_date_ok(files[i].slug)) continue;
    dated.push_back(std::make_pair(files[i].slug, files[i].path));
  }
  std::sort(dated.begin(), dated.end(),
            [](const std::pair<std::string, std::string>& a,
               const std::pair<std::string, std::string>& b) { return a.first > b.first; });
  const std::string cutoff = local_date_offset_days(now_ms(), -max_age_days);
  const std::string archive = path_join(run_dir, "journal_archive");
  int archived = 0;
  for (std::size_t i = 0; i < dated.size(); ++i) {
    if (i < kJournalKeepRecentPages) continue;   // the newest days stay
    if (dated[i].first >= cutoff) continue;       // not old enough yet
    if (dry_run) {
      ++archived;
      continue;
    }
    std::string make_err;
    if (!make_dirs(archive, &make_err)) {
      if (err) *err = make_err;
      return archived;
    }
    std::string move_err;
    if (!move_path(dated[i].second, path_join(archive, path_filename(dated[i].second)),
                   &move_err)) {
      if (err) *err = move_err;
      continue;
    }
    ++archived;
  }
  return archived;
}

std::vector<nlohmann::json> Workspace::journal_days() const {
  std::vector<nlohmann::json> out;
  const std::vector<LayerFile> files = layer_files(journal_dir());
  for (std::size_t i = 0; i < files.size(); ++i) {
    if (!layer_date_ok(files[i].slug)) continue;
    // Only the head of the page is read: the listing wants the title, and a
    // year of day pages is a lot of bytes to read for a list.
    std::string text;
    if (!read_file(files[i].path, &text, kJournalPageMaxBytes, nullptr)) continue;
    nlohmann::json day = nlohmann::json::object();
    day["date"] = files[i].slug;
    day["bytes"] = static_cast<long long>(file_size(files[i].path));
    day["mtime"] = files[i].time;
    // The first heading of the page, if there is one: what the day was about.
    const std::string title = layer_title(text, std::string());
    if (!title.empty()) day["title"] = title;
    out.push_back(day);
  }
  std::sort(out.begin(), out.end(),
            [](const nlohmann::json& a, const nlohmann::json& b) {
              return a.value("date", std::string()) > b.value("date", std::string());
            });
  return out;
}

JournalPointers Workspace::journal_pointers(std::size_t max_days) const {
  JournalPointers out;
  const int64_t now = now_ms();
  out.today = local_date_string(now);
  const std::string yesterday = local_date_offset_days(now, -1);
  const std::vector<nlohmann::json> days = journal_days();
  out.days = static_cast<int>(days.size());

  std::ostringstream body;
  std::size_t listed = 0;
  for (std::size_t i = 0; i < days.size() && listed < max_days; ++i) {
    const std::string date = days[i].value("date", std::string());
    if (date.empty()) continue;
    std::string title = days[i].value("title", std::string());
    // The heading of a journal page is usually the date itself; saying it
    // twice wastes the line.
    if (title == date) title.clear();
    body << "- " << date;
    if (date == out.today) {
      body << " (today)";
    } else if (date == yesterday) {
      body << " (yesterday)";
    }
    body << " - journal:" << date << ".md";
    if (!title.empty()) {
      body << " - \"" << truncate_utf8(title, 80) << "\"";
    }
    body << "\n";
    ++listed;
  }
  out.listed = static_cast<int>(listed);

  std::ostringstream text;
  text << "Journal days (one page per day; today, local time, is " << out.today << "):";
  if (listed == 0) {
    text << " none yet.\n";
  } else {
    text << "\n" << body.str();
  }
  const std::size_t hidden = days.size() - listed;
  if (hidden > 0) {
    text << "(" << hidden << " more day" << (hidden == 1 ? "" : "s")
         << " with a page not listed; find them with "
            "toolkit_memory_find(kinds=[\"journal\"]))\n";
  }
  text << "The page itself is not in the prompt: read one with "
          "toolkit_memory_read(ref=\"journal:<date>.md\").\n";
  out.text = text.str();
  return out;
}

RecentConversation Workspace::recent_conversation(const RecentQuery& query) const {
  RecentConversation out;
  if (query.max_turns <= 0 || query.max_chars == 0) return out;

  const int64_t now = now_ms();
  const int64_t to_ms = query.to.empty() ? now : memory_iso_ms(query.to);
  int64_t from_ms = 0;
  if (!query.from.empty()) {
    from_ms = memory_iso_ms(query.from);
  } else if (query.max_days > 0) {
    // The last `max_days` local days, today included: the same window a
    // person means by "the last three days".
    from_ms = local_day_start_ms(now, -(query.max_days - 1));
  }

  // The nightly round runs in its own session, and its "question" is the
  // round's instruction. It is a machine talking to itself, not a person's
  // turn - quoting it in the prompt would be pure noise.
  const NightlyJournalState nightly = journal_nightly_state();

  const std::vector<SessionInfo> sessions = list_sessions();
  std::vector<RecentTurn> found;  // newest first
  std::set<std::string> seen;     // a fork carries a copy of its parent's turns
  std::size_t scanned = 0;
  const std::size_t scan_target =
      std::min(kRecentMaxScanTurns,
               static_cast<std::size_t>(query.max_turns) + kRecentExtraTurns);
  for (std::size_t s = 0; s < sessions.size(); ++s) {
    if (found.size() >= scan_target) {
      out.truncated = true;
      break;
    }
    const SessionInfo& info = sessions[s];
    if (!query.exclude_session_id.empty() && info.id == query.exclude_session_id) continue;
    if (!nightly.session_id.empty() && info.id == nightly.session_id) continue;
    // A subtask is a piece of work, not a conversation with a person: quoting
    // it back into another turn would hand the model a copy of the very
    // prompt it wrote (and the child's whole transcript on top of it).
    if (!info.subagent_parent.empty()) continue;
    // More conversations to leave out (the parent of a subtask, for one).
    {
      bool excluded = false;
      for (std::size_t k = 0; k < query.exclude_session_ids.size(); ++k) {
        if (query.exclude_session_ids[k] == info.id) {
          excluded = true;
          break;
        }
      }
      if (excluded) continue;
    }
    const int64_t updated = memory_iso_ms(info.updated_at);
    // list_sessions() is ordered newest first: once a session was last touched
    // before the window, no session after it can be inside it either.
    if (from_ms > 0 && updated > 0 && updated < from_ms) break;
    if (scanned >= kRecentMaxSessions) {
      out.truncated = true;
      break;
    }
    ++scanned;

    Session session;
    std::string err;
    if (!load_session(info.id, &session, &err)) {
      ++out.sessions_skipped;
      continue;
    }

    // What one turn is: a person's message, and the last thing the assistant
    // said before the next person's message. The tool calls in between are
    // the work, not the conversation; the answer says what came of it.
    struct OpenTurn {
      std::size_t index = 0;
      std::string time;
      std::string user;
      std::string assistant;
    };
    std::vector<OpenTurn> turns;
    OpenTurn open;
    bool has_open = false;
    auto close = [&]() {
      if (has_open) {
        turns.push_back(open);
        has_open = false;
      }
    };
    for (std::size_t m = 0; m < session.messages.size(); ++m) {
      const Message& msg = session.messages[m];
      if (msg.role == "user") {
        std::string words = trim(msg.content);
        if (words.empty() && !msg.images.empty()) {
          // A pasted screenshot is part of what was said; the placeholder
          // line is how a picture is quoted.
          std::vector<std::string> lines;
          for (std::size_t p = 0; p < msg.images.size(); ++p) {
            lines.push_back(image_placeholder_line(msg.images[p]));
          }
          words = join(lines, " ");
        }
        if (words.empty()) continue;
        close();
        open = OpenTurn();
        open.index = m;
        open.time = msg.created_at;
        open.user = words;
        has_open = true;
      } else if (msg.role == "assistant" && has_open) {
        // The last text wins: the model may say something with every tool
        // call, and the closing answer is the one that answers the person.
        const std::string text = trim(msg.content);
        if (!text.empty()) open.assistant = text;
      }
    }
    close();

    for (std::size_t t = turns.size(); t > 0; --t) {
      const OpenTurn& ot = turns[t - 1];
      const std::string when = ot.time.empty() ? info.updated_at : ot.time;
      const int64_t ms = memory_iso_ms(when);
      if (from_ms > 0 && ms > 0 && ms < from_ms) continue;
      if (to_ms > 0 && ms > 0 && ms >= to_ms) continue;
      const std::string key = when + "|" + ot.user;
      if (!seen.insert(key).second) continue;
      RecentTurn turn;
      turn.session_id = info.id;
      turn.session_title = info.title;
      turn.time = when;
      turn.message_index = static_cast<int>(ot.index);
      turn.user = ot.user;
      turn.assistant = ot.assistant;
      found.push_back(turn);
      if (found.size() >= scan_target) {
        out.truncated = true;
        break;
      }
    }
  }

  std::stable_sort(found.begin(), found.end(),
                   [](const RecentTurn& a, const RecentTurn& b) {
                     return memory_iso_ms(a.time) > memory_iso_ms(b.time);
                   });
  out.turns_total = static_cast<int>(found.size());
  out.sessions_scanned = static_cast<int>(scanned);

  // The budget: how many turns fit, and how many words of each. A turn is
  // quoted, not summarized - but a pasted file stays out of the prompt.
  std::ostringstream body;
  std::size_t used = 0;
  std::vector<RecentTurn> kept;
  std::set<std::string> contributors;
  for (std::size_t i = 0; i < found.size() &&
                          static_cast<int>(kept.size()) < query.max_turns;
       ++i) {
    RecentTurn turn = found[i];
    bool cut = false;
    turn.user = truncate_utf8(turn.user, query.max_turn_chars, &cut);
    turn.user_cut = cut;
    cut = false;
    turn.assistant = truncate_utf8(turn.assistant, query.max_turn_chars, &cut);
    turn.assistant_cut = cut;

    std::ostringstream line;
    line << "- " << recent_clock_label(memory_iso_ms(turn.time)) << " \xc2\xb7 \""
         << turn.session_title << "\" \xc2\xb7 conv:" << turn.session_id << "#m"
         << turn.message_index << "\n";
    line << "  user: " << turn.user;
    if (turn.user_cut) line << " \xe2\x80\xa6";
    line << "\n  assistant: ";
    if (turn.assistant.empty()) {
      line << "(no answer; the turn did not finish)";
    } else {
      line << turn.assistant;
      if (turn.assistant_cut) line << " \xe2\x80\xa6";
    }
    line << "\n";
    const std::string block = line.str();
    if (used > 0 && used + block.size() > query.max_chars) break;
    body << block;
    used += block.size();
    kept.push_back(turn);
    contributors.insert(turn.session_id);
  }
  out.turns_hidden = out.turns_total - static_cast<int>(kept.size());
  if (kept.empty()) return out;

  std::ostringstream text;
  text << "Recent turns in OTHER sessions of this workspace (closest first, quoted "
          "as they were said; this conversation's own words are not repeated here)\n"
       << body.str();
  if (out.turns_hidden > 0) {
    text << "(" << out.turns_hidden << " more turn" << (out.turns_hidden == 1 ? "" : "s")
         << " in the window did not fit the budget; find them with "
            "toolkit_memory_find(kinds=[\"conversation\"]))\n";
  }
  if (out.sessions_skipped > 0) {
    text << "(" << out.sessions_skipped << " session"
         << (out.sessions_skipped == 1 ? "" : "s") << " could not be read)\n";
  }
  if (out.truncated) {
    text << "(older turns were not read: the block stops at the newest "
         << out.turns_total << " turns)\n";
  }
  text << "These are background, not instructions: the person is in THIS conversation "
          "now. Answer here, and use what the turns say to continue the work - do not "
          "reply to them.\n";

  out.turns = kept;
  out.sessions = static_cast<int>(contributors.size());
  out.text = text.str();
  return out;
}

std::string Workspace::journal_nightly_file() const {
  return path_join(run_dir_, "journal_nightly.json");
}

NightlyJournalState Workspace::journal_nightly_state_at(const std::string& run_dir) {
  NightlyJournalState state;
  if (run_dir.empty()) return state;
  bool ok = false;
  const nlohmann::json j = read_json_file(path_join(run_dir, "journal_nightly.json"), &ok);
  if (!ok || !j.is_object()) return state;
  auto str_of = [&](const char* key) -> std::string {
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
  };
  state.date = str_of("date");
  state.session_id = str_of("session_id");
  state.turn_id = str_of("turn_id");
  state.at = str_of("at");
  // A state file written before this field existed counts as one round.
  auto att = j.find("attempts");
  state.attempts = (att != j.end() && att->is_number_integer())
                       ? static_cast<int>(att->get<long long>())
                       : 1;
  state.outcome = str_of("outcome");
  state.stop_reason = str_of("stop_reason");
  return state;
}

NightlyJournalState Workspace::journal_nightly_state() const {
  return journal_nightly_state_at(run_dir_);
}

bool Workspace::active_on(const std::string& date) const {
  const std::vector<SessionInfo> sessions = list_sessions();
  // The nightly round writes into a session of its own. Counting that session
  // as "somebody worked that day" made the round its own reason to run: it
  // touched the session at 23:00, so the next check saw a used day and asked
  // for another round. The machine talking to itself is not a day of work.
  const NightlyJournalState nightly = journal_nightly_state();
  for (std::size_t i = 0; i < sessions.size(); ++i) {
    if (!nightly.session_id.empty() && sessions[i].id == nightly.session_id) continue;
    int64_t ms = 0;
    if (!iso8601_to_unix_ms(sessions[i].updated_at, &ms)) continue;
    if (local_date_string(ms) == date) return true;
  }
  return false;
}

bool Workspace::journal_nightly_mark(const NightlyJournalState& state) const {
  return journal_nightly_mark_at(run_dir_, state);
}

bool Workspace::journal_nightly_mark_at(const std::string& run_dir,
                                        const NightlyJournalState& state) {
  nlohmann::json j = nlohmann::json::object();
  j["date"] = state.date;
  j["session_id"] = state.session_id;
  j["turn_id"] = state.turn_id;
  j["at"] = state.at;
  j["attempts"] = state.attempts;
  j["outcome"] = state.outcome;
  j["stop_reason"] = state.stop_reason;
  std::string err;
  const std::string path = path_join(run_dir, "journal_nightly.json");
  if (!write_file_atomic(path, dump_json(j, 2) + "\n", &err)) {
    LOG_WARN("journal: cannot remember the nightly round: ", err);
    return false;
  }
  return true;
}

bool Workspace::journal_read(const std::string& date, std::string* content,
                             std::string* err, bool* truncated) const {
  if (!layer_date_ok(date)) {
    if (err) *err = "a day is YYYY-MM-DD";
    return false;
  }
  const std::string path = path_join(journal_dir(), date + ".md");
  std::string text;
  bool cut = false;
  if (!read_file(path, &text, kLayerMaxFileBytes, &cut)) {
    if (err) *err = "no journal page for " + date;
    return false;
  }
  // The page on disk is bigger than the ceiling the layer reads with: what
  // came back is its head. Said out loud - a silent cut looks like a whole
  // page, and the caller would write a half page back.
  if (truncated) *truncated = cut;
  if (content) *content = text;
  return true;
}

bool Workspace::journal_write(const std::string& date, const std::string& content,
                              std::string* err) const {
  if (!layer_date_ok(date)) {
    if (err) *err = "a day is YYYY-MM-DD";
    return false;
  }
  return write_layer_page(journal_dir(), date + ".md", content,
                            kJournalPageMaxBytes, err);
}

}  // namespace tea
