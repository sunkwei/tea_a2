// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "asr.h"

#include <chrono>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "http.h"
#include "log.h"
#include "util.h"

namespace tea {
namespace {

/// The boundary of the multipart body. A fixed string is fine here: the
/// boundary only has to be unique *within* one request, and the audio bytes
/// are WAV data (no text that could contain this marker).
const char* kBoundary = "----teaaudio7f3c1d";

const char* kTranscriptionPath = "/audio/transcriptions";

std::string strip_trailing_slashes(std::string s) {
  while (!s.empty() && s.back() == '/') s.pop_back();
  return s;
}

bool url_has_path(const std::string& url) {
  const std::size_t scheme_end = url.find("://");
  if (scheme_end == std::string::npos) return false;
  return url.find('/', scheme_end + 3) != std::string::npos;
}

/// Build the multipart/form-data body the OpenAI transcription API expects:
/// one part holding the audio, one holding the model name.
std::string build_multipart(const std::string& wav, const std::string& model) {
  std::string body;
  body.reserve(wav.size() + 512);
  body += "--";
  body += kBoundary;
  body += "\r\n";
  body += "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n";
  body += "Content-Type: audio/wav\r\n\r\n";
  body += wav;
  body += "\r\n";
  if (!model.empty()) {
    body += "--";
    body += kBoundary;
    body += "\r\n";
    body += "Content-Disposition: form-data; name=\"model\"\r\n\r\n";
    body += model;
    body += "\r\n";
  }
  body += "--";
  body += kBoundary;
  body += "--\r\n";
  return body;
}

}  // namespace

std::string asr_join_endpoint(const std::string& base_url) {
  std::string base = strip_trailing_slashes(trim(base_url));
  if (base.empty()) return base;
  // An explicit endpoint is used as it is: somebody who wrote the full path
  // means it.
  if (ends_with(base, kTranscriptionPath)) return base;
  if (ends_with(base, "/v1")) return base + kTranscriptionPath;
  if (!url_has_path(base)) return base + "/v1" + kTranscriptionPath;
  return base + kTranscriptionPath;
}

std::string asr_endpoint_url(const AsrConfig& cfg) { return cfg.url; }

namespace {

std::uint16_t wav_u16(const std::string& s, std::size_t at) {
  return static_cast<std::uint16_t>(static_cast<unsigned char>(s[at]) |
                                    (static_cast<unsigned char>(s[at + 1]) << 8));
}

std::uint32_t wav_u32(const std::string& s, std::size_t at) {
  return static_cast<std::uint32_t>(static_cast<unsigned char>(s[at])) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[at + 1])) << 8) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[at + 2])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[at + 3])) << 24);
}

}  // namespace

bool is_wav_file(const std::string& bytes) {
  return bytes.size() >= 12 && bytes.compare(0, 4, "RIFF") == 0 && bytes.compare(8, 4, "WAVE") == 0;
}

bool wav_pcm16(const std::string& wav, std::string* pcm, std::string* err) {
  pcm->clear();
  if (!is_wav_file(wav)) {
    *err = "the audio is not a WAV file";
    return false;
  }
  bool have_fmt = false;
  int format = 0;
  int channels = 0;
  int bits = 0;
  std::size_t pos = 12;
  while (pos + 8 <= wav.size()) {
    const std::string id = wav.substr(pos, 4);
    const std::uint32_t size = wav_u32(wav, pos + 4);
    pos += 8;
    if (id == "fmt ") {
      if (size < 16 || pos + 16 > wav.size()) {
        *err = "the WAV fmt chunk is truncated";
        return false;
      }
      format = wav_u16(wav, pos);
      channels = wav_u16(wav, pos + 2);
      bits = wav_u16(wav, pos + 14);
      have_fmt = true;
    } else if (id == "data") {
      if (!have_fmt) {
        *err = "the WAV data chunk comes before its fmt chunk";
        return false;
      }
      if (format != 1 || bits != 16) {
        *err = "the WAV audio is not 16-bit PCM";
        return false;
      }
      if (channels < 1) {
        *err = "the WAV has no channels";
        return false;
      }
      const std::size_t avail = wav.size() - pos;
      const std::size_t n = size <= avail ? static_cast<std::size_t>(size) : avail;
      if (channels == 1) {
        pcm->assign(wav, pos, n);
        return true;
      }
      // Downmix to mono: the 2pass server wants one channel.
      pcm->reserve((n / (static_cast<std::size_t>(channels) * 2)) * 2);
      for (std::size_t i = 0; i + static_cast<std::size_t>(channels) * 2 <= n;
           i += static_cast<std::size_t>(channels) * 2) {
        int sum = 0;
        for (int c = 0; c < channels; ++c) {
          sum += static_cast<std::int16_t>(wav_u16(wav, pos + i + static_cast<std::size_t>(c) * 2));
        }
        const std::int16_t avg = static_cast<std::int16_t>(sum / channels);
        pcm->push_back(static_cast<char>(avg & 0xff));
        pcm->push_back(static_cast<char>((static_cast<std::uint16_t>(avg) >> 8) & 0xff));
      }
      return true;
    }
    pos += size + (size & 1u);
  }
  *err = "the WAV has no data chunk";
  return false;
}

AsrResult asr_transcribe(const AsrConfig& cfg, const std::string& wav) {
  AsrResult result;
  if (!cfg.configured || cfg.url.empty()) {
    result.error = cfg.error.empty()
                        ? "no speech-to-text service is configured (add an 'asr:' section to provider.yaml)"
                        : cfg.error;
    return result;
  }
  if (wav.empty()) {
    result.error = "the audio clip is empty";
    return result;
  }
  if (!is_wav_file(wav)) {
    result.error = "the audio is not a WAV file";
    return result;
  }

  HttpRequest http;
  http.method = "POST";
  http.url = cfg.url;
  http.body = build_multipart(wav, cfg.model);
  http.content_type = std::string("multipart/form-data; boundary=") + kBoundary;
  http.connect_timeout_ms = 10000;
  http.read_timeout_ms = cfg.timeout_ms > 0 ? cfg.timeout_ms : 30000;
  if (!cfg.api_key.empty()) {
    http.headers.push_back(HttpHeader{"Authorization", "Bearer " + cfg.api_key});
  }

  const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
  const HttpResponse res = http_perform(http);
  result.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - started)
                          .count();
  result.http_status = res.status;

  if (!res.ok) {
    result.error = res.error.empty()
                       ? ("the transcription service did not answer (HTTP " +
                          std::to_string(res.status) + ")")
                       : res.error;
    return result;
  }
  if (res.status < 200 || res.status >= 300) {
    // The service answered, but with a refusal. Its own message is the useful
    // part ("unknown model", "audio too short"), so pass it through.
    std::string message;
    try {
      nlohmann::json j = nlohmann::json::parse(res.body);
      message = json_error_message(j);
    } catch (const std::exception&) {
    }
    if (message.empty()) message = trim(res.body);
    if (message.size() > 400) message = truncate_utf8(message, 400) + "...";
    result.error = "the transcription service answered HTTP " + std::to_string(res.status) +
                   (message.empty() ? "" : (": " + message));
    return result;
  }

  nlohmann::json j = nlohmann::json::parse(res.body, nullptr, false);
  if (!j.is_object()) {
    result.error = "the transcription service did not answer with JSON";
    return result;
  }
  auto text = j.find("text");
  if (text == j.end() || !text->is_string()) {
    // Some servers answer {"text": ["..."]}; accept that too.
    result.error = "the transcription service's answer has no 'text' field";
    return result;
  }
  result.text = sanitize_utf8(text->get<std::string>());
  result.ok = true;
  LOG_INFO("asr: transcribed ", wav.size(), " bytes in ", result.elapsed_ms, "ms -> \"",
           truncate_utf8(result.text, 120), "\"");
  return result;
}

}  // namespace tea
