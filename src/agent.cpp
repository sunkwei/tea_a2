// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// agent.cpp -- the shared core: resolve_reasoning_echo and the token estimate.
#include "agent.h"

#include <cstdio>
#include <set>
#include <sstream>
#include <string>

#include "command.h"
#include "env.h"
#include "http.h"
#include "log.h"
#include "mcp.h"
#include "trajectory.h"
#include "util.h"
#include "version.h"

namespace tea {
bool resolve_reasoning_echo(const AppConfig& config, const ProviderInfo& provider) {
  bool learned = false;
  if (config.lookup_reasoning_echo(provider.name, &learned)) return learned;

  if (provider.reasoning_echo == ReasoningEcho::Keep) return true;
  if (provider.reasoning_echo == ReasoningEcho::Strip) return false;

  // Auto: the two behaviours are both real. DeepSeek's API reference documents
  // reasoning_content only as an *output* field of the assistant message, so we
  // do not send it there. opencode.ai and other thinking-mode gateways reject a
  // follow-up request that omits it ("The `reasoning_content` in the thinking
  // mode must be passed back to the API"), so we keep it everywhere else. If a
  // provider still disagrees, run_turn flips this and retries once.
  const ParsedUrl url = parse_url(provider.api_url);
  if (!url.valid) return false;
  const std::string host = to_lower(url.host);
  if (host == "deepseek.com" || ends_with(host, ".deepseek.com")) return false;
  return true;
}

long long Agent::estimate_tokens(const std::string& text) {
  // Per-script heuristic: ASCII runs about 3 characters per token, CJK about one
  // token per character, and other scripts (Cyrillic, Arabic, emoji...) sit in
  // between. Markdown/JSON punctuation is counted with the ASCII run, which makes
  // the estimate slightly conservative - the direction we want.
  //
  // Three characters per token, not four: the estimate has to survive the
  // difference between our tokenizer and the provider's. A request we call
  // "fits" has to fit for real, otherwise the provider answers 400 ("context
  // window exceeds limit") and the turn is lost.
  long long ascii = 0;
  long long cjk = 0;
  long long other = 0;
  for (std::size_t i = 0; i < text.size();) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (c < 0x80) {
      if (c != ' ' && c != '\n' && c != '\t' && c != '\r') ++ascii;
      ++i;
      continue;
    }
    unsigned int cp = 0;
    std::size_t len = 1;
    if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1Fu;
      len = 2;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0Fu;
      len = 3;
    } else if ((c & 0xF8) == 0xF0) {
      cp = c & 0x07u;
      len = 4;
    } else {
      ++other;
      ++i;
      continue;
    }
    for (std::size_t k = 1; k < len && i + k < text.size(); ++k) {
      cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3Fu);
    }
    i += len;
    const bool wide =
        (cp >= 0x3040 && cp <= 0x30FF) ||   // kana
        (cp >= 0x3400 && cp <= 0x4DBF) ||   // CJK extension A
        (cp >= 0x4E00 && cp <= 0x9FFF) ||   // CJK unified
        (cp >= 0xAC00 && cp <= 0xD7AF) ||   // hangul
        (cp >= 0xF900 && cp <= 0xFAFF) ||   // CJK compatibility
        (cp >= 0xFF00 && cp <= 0xFF60);     // fullwidth forms
    if (wide) {
      ++cjk;
    } else {
      ++other;
    }
  }
  const long long total = ascii / 3 + cjk + other / 2;
  return total > 0 ? total + 4 : 4;
}

long long Agent::estimate_tokens(const std::vector<Message>& messages) {
  long long total = 0;
  for (std::size_t i = 0; i < messages.size(); ++i) {
    const Message& m = messages[i];
    total += estimate_tokens(m.content);
    total += estimate_tokens(m.reasoning);
    for (std::size_t k = 0; k < m.tool_calls.size(); ++k) {
      total += estimate_tokens(m.tool_calls[k].name);
      total += estimate_tokens(m.tool_calls[k].raw_arguments);
    }
    total += 8;
  }
  return total;
}

}  // namespace tea
