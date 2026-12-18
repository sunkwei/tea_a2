// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "util.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <random>
#include <sstream>

#include "log.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/types.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace tea {
namespace {

std::tm gmtime_safe(std::time_t t) {
  std::tm tmv{};
#ifdef _WIN32
  gmtime_s(&tmv, &t);
#else
  gmtime_r(&t, &tmv);
#endif
  return tmv;
}

/// The same for the machine's own time zone: the journal is filed by the
/// local day, so a page belongs to the day the person lived through.
std::tm localtime_safe(std::time_t t) {
  std::tm tmv{};
#ifdef _WIN32
  localtime_s(&tmv, &t);
#else
  localtime_r(&t, &tmv);
#endif
  return tmv;
}

std::string format_tm(const std::tm& tmv, bool with_ms, int ms) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d", tmv.tm_year + 1900,
                tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
  std::string s(buf);
  if (with_ms) {
    char msbuf[8];
    std::snprintf(msbuf, sizeof(msbuf), ".%03d", ms);
    s += msbuf;
  }
  s += "Z";
  return s;
}

std::mt19937_64& rng() {
  static thread_local std::mt19937_64 engine([] {
    std::random_device rd;
    std::seed_seq seq{rd(), rd(), rd(), rd(),
                      static_cast<unsigned>(
                          std::chrono::steady_clock::now().time_since_epoch().count())};
    return std::mt19937_64(seq);
  }());
  return engine;
}

const char* kHex = "0123456789abcdef";

}  // namespace

// ---------------------------------------------------------------------------
// time
// ---------------------------------------------------------------------------
int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string now_iso8601() {
  const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  return format_tm(gmtime_safe(t), false, 0);
}

std::string now_iso8601_ms() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  const int ms = static_cast<int>(
      std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
  return format_tm(gmtime_safe(t), true, ms);
}

std::string iso8601_from_unix(int64_t unix_seconds) {
  return format_tm(gmtime_safe(static_cast<std::time_t>(unix_seconds)), false, 0);
}
namespace {

/// Days from 1970-01-01 to a civil date (Howard Hinnant's algorithm). There
/// is no timegm() on Windows, and every timestamp in this program is UTC.
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);             // [0, 399]
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;  // [0, 365]
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;           // [0, 146096]
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

/// Read `n` digits at `at` as a number. False when they are not digits.
bool digits_at(const std::string& s, std::size_t at, std::size_t n, int* out) {
  int value = 0;
  for (std::size_t i = 0; i < n; ++i) {
    const char c = s[at + i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
  }
  *out = value;
  return true;
}

}  // namespace

bool iso8601_to_unix_ms(const std::string& s, int64_t* out_ms) {
  // "YYYY-MM-DDTHH:MM:SS" + an optional fraction + "Z"
  if (s.size() < 20) return false;
  if (s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':') {
    return false;
  }
  int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
  if (!digits_at(s, 0, 4, &year) || !digits_at(s, 5, 2, &month) ||
      !digits_at(s, 8, 2, &day) || !digits_at(s, 11, 2, &hour) ||
      !digits_at(s, 14, 2, &minute) || !digits_at(s, 17, 2, &second)) {
    return false;
  }
  if (month < 1 || month > 12 || day < 1 || day > 31) return false;
  if (hour > 23 || minute > 59 || second > 60) return false;
  int millis = 0;
  std::size_t at = 19;
  if (at < s.size() && s[at] == '.') {
    ++at;
    int digits = 0;
    int value = 0;
    while (at < s.size() && s[at] >= '0' && s[at] <= '9') {
      if (digits < 3) value = value * 10 + (s[at] - '0');
      ++digits;
      ++at;
    }
    if (digits == 0) return false;
    // ".5" is 500 ms, ".05" is 50 ms, ".123456" is 123 ms.
    for (int i = digits; i < 3; ++i) value *= 10;
    millis = value;
  }
  if (at >= s.size() || s[at] != 'Z') return false;
  const int64_t days = days_from_civil(year, static_cast<unsigned>(month),
                                       static_cast<unsigned>(day));
  const int64_t secs = days * 86400 + hour * 3600 + minute * 60 + second;
  if (out_ms) *out_ms = secs * 1000 + millis;
  return true;
}

std::string format_duration_ms(int64_t ms) {
  if (ms < 1000) return std::to_string(ms) + "ms";
  if (ms < 60000) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1fs", static_cast<double>(ms) / 1000.0);
    return buf;
  }
  const int64_t total_s = ms / 1000;
  const int64_t m = total_s / 60;
  const int64_t s = total_s % 60;
  char buf[48];
  std::snprintf(buf, sizeof(buf), "%lldm%02llds", static_cast<long long>(m),
                static_cast<long long>(s));
  return buf;
}

// The local date and the local clock of the day. The journal is filed by the
// day the person lived through, and the nightly round fires in their evening
// - both are local facts, not UTC ones.
std::string local_date_string(int64_t unix_ms) {
  const std::time_t t = static_cast<std::time_t>(unix_ms / 1000);
  const std::tm tmv = localtime_safe(t);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1,
                tmv.tm_mday);
  return buf;
}

std::string local_date_offset_days(int64_t base_ms, int days) {
  // Noon on the target day: the middle of the day is the one hour no DST
  // switch can move across a date boundary.
  const std::time_t t = static_cast<std::time_t>(base_ms / 1000);
  std::tm tmv = localtime_safe(t);
  tmv.tm_hour = 12;
  tmv.tm_min = 0;
  tmv.tm_sec = 0;
  tmv.tm_mday += days;
  tmv.tm_isdst = -1;
  const std::time_t shifted = std::mktime(&tmv);
  if (shifted == static_cast<std::time_t>(-1)) return std::string();
  const std::tm out = localtime_safe(shifted);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", out.tm_year + 1900, out.tm_mon + 1,
                out.tm_mday);
  return buf;
}

// The local midnight that starts the day a moment falls in, and the one that
// ends it. A "day" is a local day: the journal is filed by the day the
// person lived through, so the window of "what happened today" has to be a
// local one too.
int64_t local_day_start_ms(int64_t unix_ms, int days) {
  const std::time_t t = static_cast<std::time_t>(unix_ms / 1000);
  std::tm tmv = localtime_safe(t);
  tmv.tm_hour = 0;
  tmv.tm_min = 0;
  tmv.tm_sec = 0;
  tmv.tm_mday += days;
  tmv.tm_isdst = -1;
  const std::time_t start = std::mktime(&tmv);
  if (start == static_cast<std::time_t>(-1)) return 0;
  return static_cast<int64_t>(start) * 1000;
}

int64_t local_day_end_ms(int64_t unix_ms, int days) {
  return local_day_start_ms(unix_ms, days + 1);
}

bool local_day_bounds_ms(const std::string& date, int64_t* start_ms, int64_t* end_ms) {
  // "YYYY-MM-DD" and nothing else: a day is a day.
  if (date.size() != 10 || date[4] != '-' || date[7] != '-') return false;
  for (std::size_t i = 0; i < date.size(); ++i) {
    if (i == 4 || i == 7) continue;
    if (date[i] < '0' || date[i] > '9') return false;
  }
  std::tm tmv{};
  tmv.tm_year = std::atoi(date.substr(0, 4).c_str()) - 1900;
  tmv.tm_mon = std::atoi(date.substr(5, 2).c_str()) - 1;
  tmv.tm_mday = std::atoi(date.substr(8, 2).c_str());
  tmv.tm_hour = 0;
  tmv.tm_min = 0;
  tmv.tm_sec = 0;
  tmv.tm_isdst = -1;
  const std::time_t start = std::mktime(&tmv);
  if (start == static_cast<std::time_t>(-1)) return false;
  std::tm next = tmv;
  next.tm_mday += 1;
  const std::time_t end = std::mktime(&next);
  if (end == static_cast<std::time_t>(-1)) return false;
  if (start_ms) *start_ms = static_cast<int64_t>(start) * 1000;
  if (end_ms) *end_ms = static_cast<int64_t>(end) * 1000;
  return true;
}

int local_hour_of_day(int64_t unix_ms) {
  const std::time_t t = static_cast<std::time_t>(unix_ms / 1000);
  return localtime_safe(t).tm_hour;
}

int local_minutes_of_day(int64_t unix_ms) {
  const std::time_t t = static_cast<std::time_t>(unix_ms / 1000);
  const std::tm tmv = localtime_safe(t);
  return tmv.tm_hour * 60 + tmv.tm_min;
}

// ---------------------------------------------------------------------------
// strings
// ---------------------------------------------------------------------------
std::string to_lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  auto is_ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (b < e && is_ws(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && is_ws(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

bool starts_with(const std::string& s, const std::string& prefix) {
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool ends_with(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool contains(const std::string& s, const std::string& needle) {
  return s.find(needle) != std::string::npos;
}

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
  if (from.empty()) return s;
  size_t pos = 0;
  while ((pos = s.find(from, pos)) != std::string::npos) {
    s.replace(pos, from.size(), to);
    pos += to.size();
  }
  return s;
}

std::vector<std::string> split(const std::string& s, char delim) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == delim) {
      out.push_back(cur);
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  out.push_back(cur);
  return out;
}

std::vector<std::string> split_lines(const std::string& s) {
  std::vector<std::string> out = split(s, '\n');
  // A trailing newline does not start another (empty) line.
  if (!out.empty() && out.back().empty()) out.pop_back();
  for (std::size_t i = 0; i < out.size(); ++i) {
    if (!out[i].empty() && out[i].back() == '\r') out[i].pop_back();
  }
  return out;
}

std::string join(const std::vector<std::string>& parts, const std::string& sep) {
  std::string out;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i) out += sep;
    out += parts[i];
  }
  return out;
}

std::string truncate_utf8(const std::string& s, size_t max_bytes, bool* truncated) {
  if (s.size() <= max_bytes) {
    if (truncated) *truncated = false;
    return s;
  }
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
  if (truncated) *truncated = true;
  return s.substr(0, cut);
}

std::string truncate_utf8_tail(const std::string& s, size_t max_bytes) {
  if (s.size() <= max_bytes) return s;
  size_t cut = s.size() - max_bytes;
  // The first bytes of the tail may be the continuation of a character that
  // started before the cut - move forward to the next lead byte so the tail
  // is whole characters (the continuation bytes are 10xxxxxx).
  while (cut < s.size() && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) ++cut;
  return s.substr(cut);
}

void trim_utf8_edges(std::string* s, bool head) {
  if (!s || s->empty()) return;
  // How many bytes the character at the edge needs.
  auto need_of = [](unsigned char c) -> size_t {
    if ((c & 0x80) == 0x00) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;   // not a lead byte: invalid, leave it alone
  };
  if (!head) {
    // The tail: walk back over the continuation bytes to the lead byte.
    size_t back = 0;
    while (back < 4 && back < s->size()) {
      const unsigned char c = static_cast<unsigned char>((*s)[s->size() - 1 - back]);
      if ((c & 0xC0) != 0x80) {
        if (back + 1 < need_of(c)) s->resize(s->size() - back - 1);
        return;
      }
      ++back;
    }
    return;
  }
  // The head: the first bytes may be the tail of a character that started before
  // the read window.
  size_t skip = 0;
  while (skip < 4 && skip < s->size()) {
    const unsigned char c = static_cast<unsigned char>((*s)[skip]);
    if ((c & 0xC0) != 0x80) break;
    ++skip;
  }
  if (skip > 0) s->erase(0, skip);
}

size_t utf8_length(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80) ++n;
  }
  return n;
}

bool is_valid_utf8(const std::string& s) {
  size_t i = 0;
  const size_t n = s.size();
  while (i < n) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    size_t extra = 0;
    unsigned int cp = 0;
    if (c < 0x80) {
      ++i;
      continue;
    } else if ((c & 0xE0) == 0xC0) {
      extra = 1;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      extra = 2;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      extra = 3;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + extra >= n) return false;
    for (size_t k = 1; k <= extra; ++k) {
      const unsigned char cc = static_cast<unsigned char>(s[i + k]);
      if ((cc & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3F);
    }
    if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
        cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
      return false;
    }
    i += extra + 1;
  }
  return true;
}

std::string sanitize_utf8(const std::string& s) {
  if (s.empty() || is_valid_utf8(s)) return s;
  // U+FFFD, the replacement character: what a reader sees for a byte that
  // cannot be decoded.
  static const char kReplacement[] = "\xEF\xBF\xBD";
  std::string out;
  out.reserve(s.size());
  size_t i = 0;
  const size_t n = s.size();
  while (i < n) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {  // plain ASCII
      out.push_back(static_cast<char>(c));
      ++i;
      continue;
    }
    // How many bytes the character needs, and the range its first continuation
    // byte may take (the ranges that exclude overlong forms and surrogates).
    size_t need = 0;
    unsigned char lo = 0x80;
    unsigned char hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) {
      need = 1;
    } else if (c >= 0xE0 && c <= 0xEF) {
      need = 2;
      if (c == 0xE0) lo = 0xA0;         // no overlong three-byte forms
      if (c == 0xED) hi = 0x9F;         // no surrogates (U+D800..U+DFFF)
    } else if (c >= 0xF0 && c <= 0xF4) {
      need = 3;
      if (c == 0xF0) lo = 0x90;         // no overlong four-byte forms
      if (c == 0xF4) hi = 0x8F;         // nothing above U+10FFFF
    } else {
      // A stray continuation byte, an overlong two-byte lead (0xC0/0xC1) or
      // a byte that never starts a character (0xF5..0xFF).
      out.append(kReplacement, 3);
      ++i;
      continue;
    }
    bool ok = (i + need) < n;
    for (size_t k = 1; ok && k <= need; ++k) {
      const unsigned char cc = static_cast<unsigned char>(s[i + k]);
      const unsigned char clo = (k == 1) ? lo : 0x80;
      const unsigned char chi = (k == 1) ? hi : 0xBF;
      if (cc < clo || cc > chi) ok = false;
    }
    if (!ok) {
      // Not a character after all. Skip this one byte only: the next one may
      // well start a perfectly good character.
      out.append(kReplacement, 3);
      ++i;
      continue;
    }
    out.append(s, i, need + 1);
    i += need + 1;
  }
  return out;
}

std::string dump_json(const nlohmann::json& j, int indent) {
  // error_handler_t::replace: a byte that is not valid UTF-8 becomes U+FFFD
  // instead of throwing. The JSON layer must never be the reason a turn dies.
  return j.dump(indent, ' ', false, nlohmann::json::error_handler_t::replace);
}

const char* sniff_image_mime(const std::string& bytes) {
  const unsigned char* b = reinterpret_cast<const unsigned char*>(bytes.data());
  const std::size_t n = bytes.size();
  if (n >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') return "image/png";
  if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) return "image/jpeg";
  if (n >= 6 && bytes.compare(0, 4, "GIF8") == 0) return "image/gif";
  if (n >= 12 && bytes.compare(0, 4, "RIFF") == 0 && bytes.compare(8, 4, "WEBP") == 0) {
    return "image/webp";
  }
  return nullptr;
}

std::string image_extension_for(const std::string& mime) {
  if (mime == "image/png") return ".png";
  if (mime == "image/jpeg") return ".jpg";
  if (mime == "image/gif") return ".gif";
  if (mime == "image/webp") return ".webp";
  return ".bin";
}

namespace {

/// 16 bits, little endian (GIF, WebP).
unsigned read_le16(const unsigned char* b) {
  return static_cast<unsigned>(b[0]) | (static_cast<unsigned>(b[1]) << 8);
}

/// 24 bits, little endian (WebP's canvas size).
unsigned read_le24(const unsigned char* b) {
  return static_cast<unsigned>(b[0]) | (static_cast<unsigned>(b[1]) << 8) |
         (static_cast<unsigned>(b[2]) << 16);
}

}  // namespace

bool image_dimensions(const std::string& bytes, int* width, int* height) {
  if (width) *width = 0;
  if (height) *height = 0;
  const unsigned char* b = reinterpret_cast<const unsigned char*>(bytes.data());
  const std::size_t n = bytes.size();
  if (n < 10) return false;

  // PNG: the IHDR chunk is the first one; width and height are big endian.
  if (n >= 24 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G' &&
      b[12] == 'I' && b[13] == 'H' && b[14] == 'D' && b[15] == 'R') {
    const unsigned w = (static_cast<unsigned>(b[16]) << 24) |
                       (static_cast<unsigned>(b[17]) << 16) |
                       (static_cast<unsigned>(b[18]) << 8) | b[19];
    const unsigned h = (static_cast<unsigned>(b[20]) << 24) |
                       (static_cast<unsigned>(b[21]) << 16) |
                       (static_cast<unsigned>(b[22]) << 8) | b[23];
    if (width) *width = static_cast<int>(w);
    if (height) *height = static_cast<int>(h);
    return true;
  }

  // GIF: the logical screen descriptor carries the size.
  if (n >= 10 && bytes.compare(0, 4, "GIF8") == 0) {
    if (width) *width = static_cast<int>(read_le16(b + 6));
    if (height) *height = static_cast<int>(read_le16(b + 8));
    return true;
  }

  // JPEG: walk the segments to the frame header (SOF0..SOF15).
  if (n >= 4 && b[0] == 0xFF && b[1] == 0xD8) {
    std::size_t p = 2;
    while (p + 3 < n) {
      if (b[p] != 0xFF) {
        ++p;
        continue;
      }
      const unsigned char marker = b[p + 1];
      if (marker == 0xFF) {
        ++p;
        continue;
      }
      if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
        p += 2;
        continue;
      }
      if (marker == 0xD9 || marker == 0xDA) break;  // end of image, start of scan
      const unsigned len = (static_cast<unsigned>(b[p + 2]) << 8) | b[p + 3];
      const bool frame = (marker >= 0xC0 && marker <= 0xCF) && marker != 0xC4 &&
                         marker != 0xC8 && marker != 0xCC;
      if (frame) {
        if (p + 8 < n) {
          if (height) {
            *height = static_cast<int>((static_cast<unsigned>(b[p + 5]) << 8) | b[p + 6]);
          }
          if (width) {
            *width = static_cast<int>((static_cast<unsigned>(b[p + 7]) << 8) | b[p + 8]);
          }
        }
        return true;
      }
      if (len < 2) break;
      p += 2 + len;
    }
    return false;
  }

  // WebP: the size lives in the first chunk (VP8, VP8L or VP8X).
  if (n >= 30 && bytes.compare(0, 4, "RIFF") == 0 && bytes.compare(8, 4, "WEBP") == 0) {
    const std::string tag = bytes.substr(12, 4);
    if (tag == "VP8X") {
      // The extended format: the canvas size, minus one, as 24 bits each.
      if (width) *width = static_cast<int>(read_le24(b + 24) + 1);
      if (height) *height = static_cast<int>(read_le24(b + 27) + 1);
      return true;
    }
    if (tag == "VP8L") {
      // The lossless format: 14 bits of width and 14 of height, minus one.
      if (n >= 25 && b[20] == 0x2F) {
        const unsigned bits = static_cast<unsigned>(b[21]) |
                              (static_cast<unsigned>(b[22]) << 8) |
                              (static_cast<unsigned>(b[23]) << 16) |
                              (static_cast<unsigned>(b[24]) << 24);
        if (width) *width = static_cast<int>((bits & 0x3FFF) + 1);
        if (height) *height = static_cast<int>(((bits >> 14) & 0x3FFF) + 1);
        return true;
      }
      return false;
    }
    if (tag == "VP8 ") {
      // The lossy format: a frame tag, the sync code, then 14 bits each.
      if (n >= 30 && b[23] == 0x9D && b[24] == 0x01 && b[25] == 0x2A) {
        const unsigned w = read_le16(b + 26);
        const unsigned h = read_le16(b + 28);
        if (width) *width = static_cast<int>(w & 0x3FFF);
        if (height) *height = static_cast<int>(h & 0x3FFF);
        return true;
      }
      return false;
    }
    return false;
  }

  return false;
}

namespace {
/// A size in the given units ("B", "KB", ... or "B", "KiB", ...).
std::string size_text(uint64_t bytes, const char* const* units) {
  double v = static_cast<double>(bytes);
  int u = 0;
  while (v >= 1024.0 && u < 4) {
    v /= 1024.0;
    ++u;
  }
  char buf[48];
  if (u == 0) {
    std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
  } else {
    std::snprintf(buf, sizeof(buf), "%.1f %s", v, units[u]);
  }
  return buf;
}
}  // namespace

std::string human_size(uint64_t bytes) {
  static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
  return size_text(bytes, units);
}

std::string binary_size(uint64_t bytes) {
  static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
  return size_text(bytes, units);
}

std::string json_error_message(const nlohmann::json& j) {
  if (!j.is_object()) return std::string();
  auto err = j.find("error");
  if (err != j.end() && !err->is_null()) {
    if (err->is_string()) return sanitize_utf8(err->get<std::string>());
    if (err->is_object()) {
      auto m = err->find("message");
      if (m != err->end() && m->is_string()) return sanitize_utf8(m->get<std::string>());
      return dump_json(*err);
    }
  }
  const char* keys[] = {"message", "detail", "msg"};
  for (std::size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
    auto it = j.find(keys[i]);
    if (it != j.end() && it->is_string()) return sanitize_utf8(it->get<std::string>());
  }
  return std::string();
}

std::string ascii_download_name(const std::string& name) {
  std::string out;
  for (std::size_t i = 0; i < name.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(name[i]);
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    out += plain ? static_cast<char>(c) : '_';
  }
  if (out.empty() || out == "." || out == "..") out = "download";
  if (out.size() > 96) {
    // Keep the extension: it decides what the receiving OS does with the file.
    const std::string ext = path_extension(out);
    out = out.substr(0, 96 - ext.size()) + ext;
  }
  return out;
}

std::string rfc5987_name(const std::string& name) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  for (std::size_t i = 0; i < name.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(name[i]);
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    if (plain) {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 0x0F];
    }
  }
  return out;
}

std::string normalize_base_url(const std::string& url) {
  std::string base = trim(url);
  while (!base.empty() && base.back() == '/') base.pop_back();
  if (base.rfind("http://", 0) != 0 && base.rfind("https://", 0) != 0) return "";
  return base;
}

std::string mask_secret(const std::string& secret) {
  if (secret.empty()) return "";
  if (secret.size() <= 8) return std::string(secret.size(), '*');
  return secret.substr(0, 4) + "..." + secret.substr(secret.size() - 4);
}

// ---------------------------------------------------------------------------
// base64
// ---------------------------------------------------------------------------
namespace {
const char kB64Chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
int b64_value(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}
}  // namespace

std::string base64_encode(const std::string& bytes) {
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  std::size_t i = 0;
  while (i + 2 < bytes.size()) {
    const unsigned int n = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                           static_cast<unsigned char>(bytes[i + 2]);
    out.push_back(kB64Chars[(n >> 18) & 0x3F]);
    out.push_back(kB64Chars[(n >> 12) & 0x3F]);
    out.push_back(kB64Chars[(n >> 6) & 0x3F]);
    out.push_back(kB64Chars[n & 0x3F]);
    i += 3;
  }
  const std::size_t rest = bytes.size() - i;
  if (rest == 1) {
    const unsigned int n = static_cast<unsigned char>(bytes[i]) << 16;
    out.push_back(kB64Chars[(n >> 18) & 0x3F]);
    out.push_back(kB64Chars[(n >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (rest == 2) {
    const unsigned int n = (static_cast<unsigned char>(bytes[i]) << 16) |
                           (static_cast<unsigned char>(bytes[i + 1]) << 8);
    out.push_back(kB64Chars[(n >> 18) & 0x3F]);
    out.push_back(kB64Chars[(n >> 12) & 0x3F]);
    out.push_back(kB64Chars[(n >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

bool base64_decode(const std::string& text, std::string* out) {
  if (out) out->clear();
  std::string acc;
  acc.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;  // MIME line breaks
    if (c == '=') break;                                            // padding: done
    if (b64_value(c) < 0) return false;
    acc.push_back(static_cast<char>(c));
  }
  if (acc.size() % 4 == 1) return false;  // impossible length
  std::string decoded;
  decoded.reserve(acc.size() / 4 * 3 + 2);
  unsigned int buffer = 0;
  int bits = 0;
  for (std::size_t i = 0; i < acc.size(); ++i) {
    buffer = (buffer << 6) | static_cast<unsigned int>(b64_value(static_cast<unsigned char>(acc[i])));
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      decoded.push_back(static_cast<char>((buffer >> bits) & 0xFF));
    }
  }
  if (out) *out = decoded;
  return true;
}

// ---------------------------------------------------------------------------
// ids
// ---------------------------------------------------------------------------
int random_int(int lo, int hi) {
  if (hi <= lo) return lo;
  std::uniform_int_distribution<int> dist(lo, hi);
  return dist(rng());
}

std::string random_hex(size_t nbytes) {
  std::uniform_int_distribution<int> dist(0, 15);
  std::string out;
  out.reserve(nbytes * 2);
  for (size_t i = 0; i < nbytes * 2; ++i) out.push_back(kHex[dist(rng())]);
  return out;
}

std::string uuid4() {
  std::uniform_int_distribution<int> dist(0, 15);
  std::uniform_int_distribution<int> dist2(8, 11);
  std::string s;
  s.reserve(36);
  for (int i = 0; i < 36; ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      s.push_back('-');
    } else if (i == 14) {
      s.push_back('4');
    } else if (i == 19) {
      s.push_back(kHex[dist2(rng())]);
    } else {
      s.push_back(kHex[dist(rng())]);
    }
  }
  return s;
}

std::string make_id(const std::string& prefix) { return prefix + random_hex(6); }

const std::string& a2_instance_id() {
  // Generated once, on first use, from the (already seeded) random source: two
  // processes on one machine must not share an id, and a restarted process
  // must not keep the old one - a chain that mentions a dead id would refuse a
  // request forever.
  static const std::string id = "i_" + random_hex(6);
  return id;
}

// ---------------------------------------------------------------------------
// home / executable location
// ---------------------------------------------------------------------------
std::string home_dir() {
#ifdef _WIN32
  const char* up = std::getenv("USERPROFILE");
  if (up && *up) return up;
  const char* hd = std::getenv("HOMEDRIVE");
  const char* hp = std::getenv("HOMEPATH");
  if (hd && hp) return std::string(hd) + hp;
#else
  const char* h = std::getenv("HOME");
  if (h && *h) return h;
#endif
  const char* cwd = std::getenv("CD");
  if (cwd && *cwd) return cwd;
  return std::string(".");
}

std::string tea_home_dir() {
  const char* env = std::getenv("TEA_AGENT_HOME");
  if (env && *env) return path_absolute(env);
  return path_join(home_dir(), ".tea_agent");
}

std::string executable_path() {
#ifdef _WIN32
  std::vector<wchar_t> buffer(1024);
  for (;;) {
    const DWORD n = GetModuleFileNameW(nullptr, &buffer[0], static_cast<DWORD>(buffer.size()));
    if (n == 0) return std::string();
    if (n < buffer.size() - 1) return wide_to_utf8(std::wstring(&buffer[0], n));
    buffer.resize(buffer.size() * 2);
    if (buffer.size() > (1u << 20)) return std::string();
  }
#elif defined(__APPLE__)
  // macOS has no /proc; ask dyld instead.
  uint32_t needed = 0;
  _NSGetExecutablePath(nullptr, &needed);
  if (needed == 0) return std::string();
  std::vector<char> buffer(static_cast<size_t>(needed) + 1, '\0');
  uint32_t actual = static_cast<uint32_t>(buffer.size());
  if (_NSGetExecutablePath(&buffer[0], &actual) != 0) return std::string();
  buffer[buffer.size() - 1] = '\0';
  const std::string path(&buffer[0]);
  if (path.empty()) return path;
  // _NSGetExecutablePath may contain ".." or a symlink; normalise it.
  return path_canonical(path);
#else
  // Linux: /proc/self/exe already resolves to the real path.
  std::vector<char> buffer(1024);
  for (;;) {
    const ssize_t n = ::readlink("/proc/self/exe", &buffer[0], buffer.size() - 1);
    if (n <= 0) return std::string();
    if (static_cast<size_t>(n) < buffer.size() - 1) return std::string(&buffer[0], n);
    buffer.resize(buffer.size() * 2);
    if (buffer.size() > (1u << 20)) return std::string();
  }
#endif
}

std::string executable_dir() {
  const std::string path = executable_path();
  if (path.empty()) return std::string();
  return path_parent(path);
}

// ---------------------------------------------------------------------------
// platform / encoding
// ---------------------------------------------------------------------------
#ifdef _WIN32
std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
  return w;
}

std::string wide_to_utf8(const std::wstring& w) {
  if (w.empty()) return std::string();
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                    nullptr, nullptr);
  if (n <= 0) return std::string();
  std::string s(static_cast<size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
  return s;
}

std::string acp_to_utf8(const std::string& s) {
  if (s.empty()) return std::string();
  UINT use = GetOEMCP();
  int n = MultiByteToWideChar(use, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) {
    use = CP_ACP;
    n = MultiByteToWideChar(use, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return s;
  }
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(use, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
  return wide_to_utf8(w);
}
#else
std::wstring utf8_to_wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }
std::string wide_to_utf8(const std::wstring& w) { return std::string(w.begin(), w.end()); }
std::string acp_to_utf8(const std::string& s) { return s; }
#endif

std::string native_to_utf8(const std::string& s) {
  if (s.empty()) return s;
  if (is_valid_utf8(s)) return s;
  return acp_to_utf8(s);
}

std::string json_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 16);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  return out;
}

std::string sanitize_for_terminal(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    if (c == 0x1b) {
      out += "\\e";
    } else if (c < 0x20 && c != '\n' && c != '\t' && c != '\r') {
      out += '?';
    } else {
      out += static_cast<char>(c);
    }
  }
  return out;
}

bool parse_uint64(const std::string& text, uint64_t* out) {
  if (text.empty() || out == nullptr) return false;
  uint64_t value = 0;
  for (char c : text) {
    if (c < '0' || c > '9') return false;
    const uint64_t digit = static_cast<uint64_t>(c - '0');
    // A number that does not fit is a number that is wrong: refuse it
    // instead of wrapping around.
    if (value > (UINT64_MAX - digit) / 10) return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

std::size_t upload_chunk_bytes() {
  // 1 MB a piece: the tunnel's data channel can cut a long transfer, and a
  // piece that is small enough survives that; the browser sends the next
  // piece only after the far end has confirmed this one, so the bar shows
  // bytes that are really on the disk over there.
  static const std::size_t kChunk = 1024u * 1024u;
  return kChunk;
}

std::size_t upload_chunk_limit() {
  // One piece is held in memory while it is written, so the limit is the
  // piece size itself: a client that sends more than one piece per request
  // is refused before the memory is spent.
  return upload_chunk_bytes();
}

std::size_t upload_max_bytes() {
  // 100 MB: a build artifact, a log bundle or a model file fits, and it is
  // still small enough to be a sane thing to send through a relayed tunnel.
  static const std::size_t kDefault = 100u * 1024u * 1024u;
  static const std::size_t kCeiling = 10u * 1024u * 1024u * 1024u;  // 10 GB
  static const std::size_t kFloor = 1024u * 1024u;                  // 1 MB

  static const std::size_t resolved = []() -> std::size_t {
    const char* raw = std::getenv("TEA_AGENT_UPLOAD_MB");
    if (!raw || !*raw) return kDefault;
    char* end = nullptr;
    const long long mb = std::strtoll(raw, &end, 10);
    if (end == raw || *end != '\0' || mb <= 0) {
      LOG_WARN("upload: ignoring TEA_AGENT_UPLOAD_MB=", raw, " (needs a positive integer)");
      return kDefault;
    }
    const std::size_t bytes = static_cast<std::size_t>(mb) * 1024u * 1024u;
    if (bytes < kFloor || bytes > kCeiling) {
      LOG_WARN("upload: ignoring TEA_AGENT_UPLOAD_MB=", raw, " (allowed: 1-10240)");
      return kDefault;
    }
    return bytes;
  }();
  return resolved;
}

std::string upload_max_text() {
  const std::size_t bytes = upload_max_bytes();
  const std::size_t mb = bytes / (1024u * 1024u);
  if (mb * 1024u * 1024u == bytes) return std::to_string(mb) + " MB";
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.1f MB",
                static_cast<double>(bytes) / (1024.0 * 1024.0));
  return buf;
}

}  // namespace tea
