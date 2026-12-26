// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "tts.h"

#include <chrono>
#include <cstdint>

#include <nlohmann/json.hpp>

#include "log.h"
#include "util.h"
#include "ws_client.h"

namespace tea {
namespace {

constexpr int kConnectTimeoutMs = 3000;

std::int64_t steady_ms_tts() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

std::string tts_request_json(const std::string& text, double speed, int sid) {
  nlohmann::json j;
  j["text"] = text;
  j["speed"] = speed > 0 ? speed : 1.0;
  if (sid >= 0) j["sid"] = sid;
  return j.dump();
}

std::string pcm16_mono_wav(const std::string& pcm, int sample_rate) {
  const int rate = sample_rate > 0 ? sample_rate : 16000;
  const std::uint32_t data_size = static_cast<std::uint32_t>(pcm.size());
  std::string wav;
  wav.reserve(44 + pcm.size());
  auto u16 = [&wav](std::uint16_t v) {
    wav.push_back(static_cast<char>(v & 0xff));
    wav.push_back(static_cast<char>((v >> 8) & 0xff));
  };
  auto u32 = [&wav](std::uint32_t v) {
    wav.push_back(static_cast<char>(v & 0xff));
    wav.push_back(static_cast<char>((v >> 8) & 0xff));
    wav.push_back(static_cast<char>((v >> 16) & 0xff));
    wav.push_back(static_cast<char>((v >> 24) & 0xff));
  };
  wav.append("RIFF", 4);
  u32(36u + data_size);
  wav.append("WAVE", 4);
  wav.append("fmt ", 4);
  u32(16);
  u16(1);                                     // PCM
  u16(1);                                     // mono
  u32(static_cast<std::uint32_t>(rate));
  u32(static_cast<std::uint32_t>(rate) * 2u); // byte rate
  u16(2);                                     // block align
  u16(16);                                    // bits per sample
  wav.append("data", 4);
  u32(data_size);
  wav.append(pcm);
  return wav;
}

bool tts_probe(const std::string& ws_url, int timeout_ms, std::string* err) {
  if (ws_url.empty()) {
    if (err) *err = "no TTS websocket server is configured";
    return false;
  }
  WsClient ws;
  if (!ws.connect(ws_url, timeout_ms > 0 ? timeout_ms : 800, err)) return false;
  return true;
}

TtsResult tts_synthesize(const TtsConfig& cfg, const std::string& text, int timeout_ms) {
  TtsResult result;
  const std::int64_t started = steady_ms_tts();
  if (!cfg.usable()) {
    result.error = cfg.error.empty()
                       ? "no text-to-speech service is configured (add a 'tts:' section to provider.yaml)"
                       : cfg.error;
    return result;
  }
  if (text.empty()) {
    result.error = "there is no text to speak";
    return result;
  }
  WsClient ws;
  std::string err;
  if (!ws.connect(cfg.ws, kConnectTimeoutMs, &err)) {
    result.error = "cannot reach the TTS server at " + cfg.ws + ": " + err;
    result.elapsed_ms = steady_ms_tts() - started;
    return result;
  }
  if (!ws.send_text(tts_request_json(text, cfg.speed, cfg.sid), &err)) {
    result.error = "sending to the TTS server failed: " + err;
    result.elapsed_ms = steady_ms_tts() - started;
    return result;
  }

  const int budget = timeout_ms > 0 ? timeout_ms : (cfg.timeout_ms > 0 ? cfg.timeout_ms : 30000);
  const std::int64_t deadline = started + budget;
  std::string pcm;
  int sample_rate = 0;
  bool started_audio = false;
  bool ended = false;
  for (;;) {
    const std::int64_t left = deadline - steady_ms_tts();
    if (left <= 0) {
      result.error = "the TTS server did not finish within " + std::to_string(budget) + " ms";
      break;
    }
    std::string payload;
    bool binary = false;
    std::string recv_err;
    const int n = ws.recv_message(&payload, &binary, static_cast<int>(left < 200 ? left : 200),
                                  &recv_err);
    if (n == 0) continue;
    if (n < 0) {
      result.error = recv_err.empty() ? "the TTS server closed the connection"
                                      : ("the TTS server: " + recv_err);
      break;
    }
    if (binary) {
      if (started_audio) pcm += payload;
      continue;
    }
    const nlohmann::json j = nlohmann::json::parse(payload, nullptr, false);
    if (!j.is_object()) continue;
    const std::string type = j.value("type", std::string());
    if (type == "audio_start") {
      started_audio = true;
      sample_rate = j.value("sample_rate", 0);
      const int channels = j.value("channels", 1);
      if (channels != 1) {
        result.error = "the TTS server answered with " + std::to_string(channels) +
                       " channels; only mono is supported";
        break;
      }
      const std::string format = j.value("format", std::string());
      if (!format.empty() && format != "pcm_s16le") {
        result.error = "the TTS server answered in unsupported format '" + format + "'";
        break;
      }
    } else if (type == "audio_end") {
      ended = true;
      break;
    } else if (type == "error") {
      result.error = "the TTS server: " + j.value("message", std::string("unknown error"));
      break;
    }
  }
  ws.close();
  result.elapsed_ms = steady_ms_tts() - started;
  if (!result.error.empty()) return result;
  if (!ended || !started_audio) {
    result.error = "the TTS server returned no audio";
    return result;
  }
  if (pcm.empty()) {
    result.error = "the TTS server returned empty audio";
    return result;
  }
  if (sample_rate <= 0) sample_rate = 16000;
  result.sample_rate = sample_rate;
  result.wav = pcm16_mono_wav(pcm, sample_rate);
  result.ok = true;
  LOG_INFO("tts: spoke ", static_cast<int>(text.size()), " chars -> ", pcm.size(),
           " PCM bytes at ", sample_rate, " Hz in ", result.elapsed_ms, " ms");
  return result;
}

}  // namespace tea
