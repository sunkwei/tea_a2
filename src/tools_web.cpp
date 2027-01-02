// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tools_web.cpp -- the web tools of the provider: search and fetch.
#include "tools_internal.h"

#include "command.h"
#include "http.h"
#include "log.h"
#include "util.h"

namespace tea {

// ---------------------------------------------------------------------------
// toolkit_search / toolkit_fetch
//
// Provider-scoped web tools. The protocol (DeepSeek's /v1/tools/{search,
// fetch}) is not OpenAI-standard, so support is declared per provider in
// provider.yaml rather than probed at runtime, and both tools only appear in
// the advertised tool list when the turn's provider opts in. The provider
// bills every call per request, which is why the config default is off.
// ---------------------------------------------------------------------------

namespace {

/// Join a provider base URL with a web-tool endpoint. `override_path` may be
/// empty (=> `default_path`), a path relative to api_url, or a full URL.
std::string tool_endpoint_url(const ProviderInfo& provider, const std::string& override_path,
                              const char* default_path) {
  std::string path = trim(override_path);
  if (path.empty()) path = default_path;
  if (path.empty()) return std::string();
  if (starts_with(path, "http://") || starts_with(path, "https://")) return path;
  if (path[0] != '/') path = "/" + path;
  std::string base = strip_trailing_slashes(trim(provider.api_url));
  if (base.empty()) return std::string();
  if (ends_with(base, path)) return base;
  return base + path;
}

/// Count Unicode code points (roughly: bytes that are not UTF-8 continuation).
std::size_t utf8_char_count(const std::string& s) {
  std::size_t n = 0;
  for (std::size_t i = 0; i < s.size(); ++i) {
    if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) ++n;
  }
  return n;
}

/// `localization` is geolocation, not language: the provider rejects anything
/// that is not an IP literal ("'localization' must be a valid IP address"). Models
/// reach for a language tag here constantly, so the value is checked before a
/// billed call is sent and the error explains where language filtering lives.
bool looks_like_ip_literal(const std::string& value) {
  if (value.empty() || value.size() > 45) return false;
  bool has_colon = false, has_dot = false;
  for (std::size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (c == ':') {
      has_colon = true;
      continue;
    }
    if (c == '.') {
      has_dot = true;
      continue;
    }
    const bool hexish = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!hexish) return false;  // a letter past 'f', a '-', a space, a slash...
  }
  if (has_colon) return true;              // IPv6 (possibly with an embedded IPv4)
  if (!has_dot) return false;              // "en", "203", "1.2" ...
  int parts = 1;
  for (std::size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '.') ++parts;
  }
  if (parts != 4) return false;
  // Dotted quad: every octet must parse to 0..255.
  std::size_t i = 0;
  while (i <= value.size()) {
    const std::size_t dot = value.find('.', i);
    const std::string octet = value.substr(i, dot == std::string::npos ? std::string::npos
                                                                     : dot - i);
    if (octet.empty() || octet.size() > 3) return false;
    int n = 0;
    for (std::size_t k = 0; k < octet.size(); ++k) {
      if (octet[k] < '0' || octet[k] > '9') return false;
      n = n * 10 + (octet[k] - '0');
    }
    if (n > 255) return false;
    if (dot == std::string::npos) break;
    i = dot + 1;
  }
  return true;
}

/// Null-safe field accessors: web-tool responses mark missing values as JSON
/// null, which nlohmann's value() would reject with a type error.
std::string json_field_str(const nlohmann::json& j, const char* key,
                           const std::string& def = "") {
  if (!j.is_object()) return def;
  nlohmann::json::const_iterator it = j.find(key);
  if (it == j.end() || !it->is_string()) return def;
  return it->get<std::string>();
}

double json_field_num(const nlohmann::json& j, const char* key, double def) {
  if (!j.is_object()) return def;
  nlohmann::json::const_iterator it = j.find(key);
  if (it == j.end() || !it->is_number()) return def;
  return it->get<double>();
}

std::string web_tool_status_hint(int status) {
  switch (status) {
    case 401:
      return "API key missing or invalid; check provider.api_key";
    case 402:
      return "insufficient balance; top up the account, then retry";
    case 403:
      return "blocked by the provider's security policy";
    case 404:
      return "no usable page content (URL unreachable, blocked by the site, unsupported "
             "content type, or no extractable text)";
    case 429:
      return "rate limit exceeded (account QPS, or for fetch the target domain's QPS); "
             "wait before retrying";
    case 408:
    case 500:
    case 502:
    case 503:
    case 504:
      return "transient failure; safe to retry";
    default:
      return std::string();
  }
}

std::string web_tool_error_message(const nlohmann::json& body) {
  if (!body.is_object()) return std::string();
  nlohmann::json::const_iterator err = body.find("error");
  if (err == body.end() || err->is_null()) return std::string();
  if (err->is_string()) return err->get<std::string>();
  if (err->is_object()) {
    const std::string msg = json_field_str(*err, "message");
    return msg.empty() ? err->dump() : msg;
  }
  return err->dump();
}

struct WebToolResponse {
  bool ok = false;
  int status = 0;
  long long elapsed_ms = 0;
  /// The read timeout the request ran under - the deadline the UI shows.
  int timeout_ms = 0;
  nlohmann::json body;
  std::string error;
};

/// POST a JSON payload to a web-tool endpoint with the provider's Bearer auth.
WebToolResponse web_tool_post(const std::string& url, const std::string& api_key,
                              const nlohmann::json& payload, const Settings& st,
                              std::atomic<bool>* cancel) {
  WebToolResponse out;
  if (cancel && cancel->load()) {
    out.error = "cancelled by user";
    return out;
  }
  HttpRequest req;
  req.method = "POST";
  req.url = url;
  HttpHeader auth;
  auth.name = "Authorization";
  auth.value = "Bearer " + api_key;
  req.headers.push_back(auth);
  req.body = dump_json(payload);
  req.content_type = "application/json";
  // Dedicated budget: the LLM read timeout is minutes long on purpose, and
  // inheriting it made one slow endpoint stall the whole turn.
  req.connect_timeout_ms =
      st.web_tool_connect_timeout_ms > 0 ? st.web_tool_connect_timeout_ms : 10000;
  req.read_timeout_ms = st.web_tool_timeout_ms > 0 ? st.web_tool_timeout_ms : 60000;
  out.timeout_ms = req.read_timeout_ms;
  // The stop flag also has to reach the wait itself: a web endpoint that never
  // answers must not keep the turn alive until web_tool_timeout_ms.
  req.cancel = cancel;

  // Abort mid-transfer when the user stops the turn. Returning false makes the
  // HTTP layer close the connection instead of draining the body.
  const std::atomic<bool>* cancel_flag = cancel;
  HttpChunkCallback stop_on_cancel = [cancel_flag](const char*, std::size_t) {
    return !(cancel_flag && cancel_flag->load());
  };
  const HttpResponse resp = http_perform(req, stop_on_cancel);
  out.status = resp.status;
  out.elapsed_ms = resp.elapsed_ms;
  if (resp.aborted) {
    out.error = "cancelled by user";
    return out;
  }
  if (!resp.ok) {
    out.error = resp.error.empty() ? ("no HTTP response from " + url) : resp.error;
    const std::string lower = to_lower(out.error);
    if (lower.find("timed out") != std::string::npos ||
        lower.find("timeout") != std::string::npos) {
      // The HTTP layer already names the budget; just make it actionable.
      out.error += "; the endpoint may be slow - retry once, or continue without it";
    }
    return out;
  }
  if (!resp.body.empty()) {
    try {
      out.body = nlohmann::json::parse(resp.body);
    } catch (const std::exception& e) {
      out.error = std::string("response is not valid JSON (") + e.what() +
                  "); body starts with: " + truncate_utf8(resp.body, 300);
      return out;
    }
  }
  if (resp.status != 200) {
    out.error = "HTTP " + std::to_string(resp.status);
    const std::string msg = web_tool_error_message(out.body);
    if (!msg.empty()) out.error += ": " + msg;
    const std::string hint = web_tool_status_hint(resp.status);
    if (!hint.empty()) out.error += " [" + hint + "]";
    return out;
  }
  out.ok = true;
  return out;
}

/// The fetch endpoint returns Markdown with every punctuation character
/// backslash-escaped ("\/", "\,", "\#", "\.", ...). That is roughly 8% of the
/// body and pure noise for the model, so undo the escapes a Markdown
/// serialiser produces. Fenced code blocks are left alone: a regex like
/// `\.` or `\d` inside a sample must keep its backslash.
std::string unescape_markdown(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  bool in_fence = false;
  std::size_t i = 0;
  while (i < in.size()) {
    if (i == 0 || in[i - 1] == '\n') {
      std::size_t j = i;
      while (j < in.size() && in[j] == ' ') ++j;
      if (in.compare(j, 3, "```") == 0) in_fence = !in_fence;
    }
    const char c = in[i];
    if (c == '\\' && !in_fence && i + 1 < in.size()) {
      const char next = in[i + 1];
      if (next == '\\') {
        out.push_back('\\');
        i += 2;
        continue;
      }
      if (std::strchr("`*_{}[]()#+-.!|>~/,:;=?", next) != nullptr) {
        out.push_back(next);
        i += 2;
        continue;
      }
    }
    out.push_back(c);
    ++i;
  }
  return out;
}

/// Charge one call against the per-turn budget. Returns an error message when
/// the budget is exhausted, empty string when the call may proceed.
std::string web_tool_charge(const ToolContext& ctx) {
  if (!ctx.web_tool_calls) return std::string();
  const int limit = ctx.config ? ctx.config->settings.web_tool_max_calls_per_turn : 10;
  if (*ctx.web_tool_calls >= limit) {
    return "error: the web-tool budget for this turn is exhausted (" + std::to_string(limit) +
           " calls). Each call is billed per request, so answer with what you already have "
           "or tell the user what is still missing.";
  }
  ++*ctx.web_tool_calls;
  return std::string();
}

int64_t web_tool_output_limit(const ToolContext& ctx) {
  if (ctx.workspace) return ctx.workspace->settings().max_tool_output;
  if (ctx.config) return ctx.config->settings.max_tool_output;
  return 131072;
}

/// Which provider serves one web-tool call.
///
/// The turn's own provider when it can serve the tool, otherwise the
/// independent search provider from the `search:` section of provider.yaml -
/// that is the whole point of the section: the conversation can run on a
/// provider without web access and still search the web.
///
/// `out` receives a copy of that provider (with the effective endpoint paths
/// applied), so the caller never has to know where the call ends up.
bool resolve_web_provider(const ToolContext& ctx, bool want_search, ProviderInfo* out,
                          bool* via_search_provider, std::string* err) {
  if (ctx.config) {
    return ctx.config->resolve_web_tool(ctx.provider, want_search, out, via_search_provider, err);
  }
  // No configuration loaded: the turn's provider is all there is.
  if (!ctx.provider) {
    if (err) *err = "no provider is active for this turn";
    return false;
  }
  const bool capable =
      want_search ? ctx.provider->supports_search : ctx.provider->supports_fetch;
  if (!capable) {
    if (err) {
      *err = "provider '" + ctx.provider->name + "' does not support " +
             (want_search ? "web search" : "page fetching") + " (set " +
             (want_search ? "supports_search" : "supports_fetch") + ": true in provider.yaml)";
    }
    return false;
  }
  *out = *ctx.provider;
  return true;
}

/// The provider that serves a web tool call (the turn's own, or the search
/// provider), with a key configured - or an error in `result`. The budget is
/// charged by the caller, once the arguments are known to be good.
bool web_tool_ready(const ToolContext& ctx, bool want_search, ProviderInfo* wp,
                    bool* via_search, ToolResult* result) {
  std::string err;
  if (!resolve_web_provider(ctx, want_search, wp, via_search, &err)) {
    result->output = "error: " + err;
    return false;
  }
  if (!wp->has_key()) {
    result->output = "error: provider '" + wp->name + "' has no api_key configured";
    return false;
  }
  return true;
}

/// Record what the web provider answered; when the call failed, say why in
/// `result` and return false.
bool web_tool_response(const WebToolResponse& resp, const ProviderInfo& wp,
                       const std::string& url, ToolResult* result) {
  result->meta["timeout_ms"] = resp.timeout_ms;
  result->meta["provider"] = wp.name;
  result->meta["url"] = url;
  result->meta["status"] = resp.status;
  result->meta["elapsed_ms"] = resp.elapsed_ms;
  if (resp.ok) return true;
  if (resp.error == "cancelled by user") {
    // The turn was stopped while the request was in flight. That is an
    // interrupt, not a failure: say so, so the row is not painted red and
    // the next turn knows the search never happened.
    result->cancelled = true;
    result->output =
        "cancelled by user: the turn was interrupted while the request was in flight";
    return false;
  }
  result->output = "error: " + resp.error;
  return false;
}

}  // namespace

/// Can a web tool be offered to the model at all? The turn's own provider can
/// serve it, or the independent search provider (the `search:` section of
/// provider.yaml) can.
bool web_tool_available(const ProviderInfo* provider, const AppConfig* config, bool want_search) {
  if (provider && (want_search ? provider->supports_search : provider->supports_fetch)) return true;
  if (!config) return false;
  const ProviderInfo* sp = config->search_provider_info();
  if (!sp) return false;
  if (!(want_search ? config->search.supports_search : config->search.supports_fetch)) return false;
  // Without a key every call would fail with a 401, so the tool stays out of
  // the schema (the load-time warning says why).
  return sp->has_key();
}

ToolResult tool_search(const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  // The turn's own provider, or - when it cannot search - the independent
  // search provider from the `search:` section of provider.yaml.
  ProviderInfo wp;
  bool via_search = false;
  if (!web_tool_ready(ctx, true, &wp, &via_search, &result)) return result;
  const std::string query = trim(arg_str(args, "query"));
  if (query.empty()) {
    result.output = "error: 'query' is required (1-128 characters, not all whitespace)";
    return result;
  }
  if (utf8_char_count(query) > 128) {
    result.output = "error: 'query' must be at most 128 characters";
    return result;
  }
  const long long count = arg_int(args, "count", 10);
  if (count < 1 || count > 50) {
    result.output = "error: 'count' must be between 1 and 50";
    return result;
  }
  const std::string ori_question = trim(arg_str(args, "ori_question"));
  if (!ori_question.empty() && utf8_char_count(ori_question) > 128) {
    result.output = "error: 'ori_question' must be at most 128 characters";
    return result;
  }
  const std::string localization = trim(arg_str(args, "localization"));
  if (!localization.empty() && !looks_like_ip_literal(localization)) {
    result.output = "error: 'localization' must be an IP address (an IPv4/IPv6 literal such as "
                    "203.0.113.5) used to prioritise geographically close results; '" +
                    localization +
                    "' is not one. To filter by language put lang:zh (or lang:en, ...) inside "
                    "'query' instead. No request was sent.";
    return result;
  }
  const bool need_content = arg_bool(args, "need_content", false);

  nlohmann::json payload = nlohmann::json::object();
  payload["query"] = query;
  payload["count"] = count;
  if (!ori_question.empty()) payload["ori_question"] = ori_question;
  if (!localization.empty()) payload["localization"] = localization;
  if (need_content) payload["need_content"] = true;

  const std::string url = tool_endpoint_url(wp, wp.search_path, "/v1/tools/search");
  if (url.empty()) {
    result.output = "error: provider '" + wp.name + "' has no usable api_url";
    return result;
  }
  // Charged only now: every check above said "no request was sent", and a
  // call refused for a bad argument must not cost a web-tool call.
  const std::string budget_error = web_tool_charge(ctx);
  if (!budget_error.empty()) {
    result.output = budget_error;
    return result;
  }
  LOG_INFO("toolkit_search: ", sanitize_for_terminal(query), " (count=", count, ")",
           via_search ? (" via " + wp.name) : "");
  // The workspace's settings first: `web_tool_timeout_ms` is documented as a
  // per-workspace budget (settings.yaml), and reading only the machine's copy
  // silently ignored it - the tool then ran on the ten-minute LLM timeout.
  const Settings st = ctx.workspace ? ctx.workspace->settings()
                                    : (ctx.config ? ctx.config->settings : Settings());
  const WebToolResponse resp = web_tool_post(url, wp.api_key, payload, st, ctx.cancel);
  // Which provider actually served the call: the turn's own one, or the
  // independent search provider from the `search:` section.
  if (!web_tool_response(resp, wp, url, &result)) return result;
  nlohmann::json::const_iterator results_it = resp.body.find("results");
  if (results_it == resp.body.end() || !results_it->is_array()) {
    result.output = "error: unexpected response shape (missing 'results' array): " +
                    truncate_utf8(dump_json(resp.body), 2000);
    return result;
  }
  const nlohmann::json& results = *results_it;
  result.meta["results"] = static_cast<long long>(results.size());
  // The provider bills a search only when it produced at least one result.
  result.meta["billable"] = !results.empty();
  if (results.empty()) {
    result.ok = true;
    result.output = "no results for: " + query;
    return result;
  }

  std::ostringstream out;
  out << results.size() << " result(s) for: " << query << "\n";
  for (std::size_t i = 0; i < results.size(); ++i) {
    const nlohmann::json& r = results[i];
    out << "\n[" << (i + 1) << "] " << json_field_str(r, "title") << "\n";
    out << "    url: " << json_field_str(r, "url") << "\n";
    const std::string date = json_field_str(r, "date");
    if (!date.empty()) out << "    date: " << date << "\n";
    const double score = json_field_num(r, "rerank_score", -1.0);
    const double authority = json_field_num(r, "authority", -1.0);
    if (score >= 0.0) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), "%.2f", score);
      out << "    score: " << buf << "\n";
    }
    if (authority >= 0.0) out << "    authority: " << static_cast<int>(authority) << "\n";
    // summary is written for model consumption; snippet is the short fallback.
    const std::string summary = json_field_str(r, "summary", json_field_str(r, "snippet"));
    if (!summary.empty()) out << "    summary: " << summary << "\n";
    if (need_content) {
      const std::string content = unescape_markdown(json_field_str(r, "content"));
      if (!content.empty()) out << "    content:\n" << content << "\n";
    }
  }

  bool truncated = false;
  result.output =
      limit_output(out.str(), static_cast<std::size_t>(web_tool_output_limit(ctx)), &truncated);
  result.truncated = truncated;
  result.ok = true;
  return result;
}

ToolResult tool_fetch(const nlohmann::json& args, const ToolContext& ctx) {
  ToolResult result;
  // The turn's own provider, or - when it cannot fetch - the independent
  // search provider from the `search:` section of provider.yaml.
  ProviderInfo wp;
  bool via_search = false;
  if (!web_tool_ready(ctx, false, &wp, &via_search, &result)) return result;
  const std::string url = trim(arg_str(args, "url"));
  if (url.empty()) {
    result.output = "error: 'url' is required";
    return result;
  }
  if (url.size() > 8192) {
    result.output = "error: 'url' must be at most 8192 bytes";
    return result;
  }
  if (!starts_with(url, "http://") && !starts_with(url, "https://")) {
    result.output = "error: 'url' must be an http:// or https:// URL";
    return result;
  }
  // Reject embedded credentials (user:pass@host), like the API does.
  const std::size_t scheme_end = url.find("://");
  const std::size_t authority_end = url.find_first_of("/?#", scheme_end + 3);
  const std::string authority =
      url.substr(scheme_end + 3, authority_end == std::string::npos
                                     ? std::string::npos
                                     : authority_end - scheme_end - 3);
  if (authority.find('@') != std::string::npos) {
    result.output = "error: 'url' must not contain a username or password";
    return result;
  }

  nlohmann::json payload = nlohmann::json::object();
  payload["url"] = url;
  const std::string endpoint = tool_endpoint_url(wp, wp.fetch_path, "/v1/tools/fetch");
  if (endpoint.empty()) {
    result.output = "error: provider '" + wp.name + "' has no usable api_url";
    return result;
  }
  // Charged only now: every check above said "no request was sent", and a
  // call refused for a bad argument must not cost a web-tool call.
  const std::string budget_error = web_tool_charge(ctx);
  if (!budget_error.empty()) {
    result.output = budget_error;
    return result;
  }
  LOG_INFO("toolkit_fetch: ", sanitize_for_terminal(url),
           via_search ? (" via " + wp.name) : "");
  const Settings st = ctx.workspace ? ctx.workspace->settings()
                                    : (ctx.config ? ctx.config->settings : Settings());
  const WebToolResponse resp = web_tool_post(endpoint, wp.api_key, payload, st, ctx.cancel);
  result.meta["endpoint"] = endpoint;
  if (!web_tool_response(resp, wp, url, &result)) return result;
  const std::string raw_content = json_field_str(resp.body, "content");
  // The provider bills a fetch only when it returned page content.
  result.meta["billable"] = !raw_content.empty();
  result.meta["bytes"] = static_cast<long long>(raw_content.size());
  const std::string title = unescape_markdown(json_field_str(resp.body, "title"));
  const std::string content = unescape_markdown(raw_content);
  if (content.empty()) {
    result.ok = true;
    result.output = "the provider returned no extractable content for this URL (the page may "
                    "require JavaScript or a login, or be blocked by site policy)" +
                    (title.empty() ? std::string() : "; title: " + title);
    return result;
  }
  std::ostringstream out;
  if (!title.empty()) out << title << "\n\n";
  out << content;
  bool truncated = false;
  result.output =
      limit_output(out.str(), static_cast<std::size_t>(web_tool_output_limit(ctx)), &truncated);
  result.truncated = truncated;
  result.ok = true;
  return result;
}

std::vector<ToolDef> web_tool_defs() {
  std::vector<ToolDef> defs;
  auto add = [&defs](const char* name, const std::string& description,
                  const char* schema) {
    defs.push_back(make_tool_def(name, description, schema));
  };
add("toolkit_search",
      "Search the web through the provider's own search endpoint and get structured results "
      "(title, url, date, summary). Prefer this over scraping search engines with curl. Query "
      "syntax: site:example.com and -site:example.com to restrict/exclude sites, \"exact "
      "phrase\" for phrase matching, -word or -\"phrase\" to exclude, lang:zh,en for "
      "language filters, after:2025-01-01 / before:2026-06-01 for date filters; operators "
      "combine. The provider bills every call, so keep count small. Only available when the "
      "current provider declares supports_search, or when a search provider is configured for "
      "this installation. 按查询词搜索网页并返回结构化结果。",
      R"JSON({
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "query": {
          "type": "string",
          "description": "Search query, 1-128 characters. Supports site:, -site:, \"phrase\", -word, lang:xx and after:/before: date operators."
        },
        "count": {
          "type": "integer",
          "description": "Results to return, 1-50, default 10. Price per call does not depend on count."
        },
        "ori_question": {
          "type": "string",
          "description": "Optional: the user's original question behind this search (1-128 chars); helps intent understanding."
        },
        "localization": {
          "type": "string",
          "description": "Optional geolocation hint: an IPv4/IPv6 literal (e.g. \"203.0.113.5\") used to prioritise nearby results. NOT a language code - for language use the lang:zh / lang:en operator inside query."
        },
        "need_content": {
          "type": "boolean",
          "description": "Optional: also return raw page text per result. Default false."
        }
      },
      "required": ["query"]
    })JSON");
add("toolkit_fetch",
      "Fetch one web page and return its title and Markdown body. Use after toolkit_search "
      "picked a URL, or when a specific page must be read in full. The provider bills every "
      "call. Only available when the current provider declares supports_fetch, or when a search "
      "provider is configured for this installation. 抓取单个网页,返回 Markdown 正文。",
      R"JSON({
      "type": "object",
      "additionalProperties": false,
      "properties": {
        "url": {
          "type": "string",
          "description": "The page to fetch: an http(s) URL without credentials, at most 8192 characters."
        }
      },
      "required": ["url"]
    })JSON");
  return defs;
}

}  // namespace tea
