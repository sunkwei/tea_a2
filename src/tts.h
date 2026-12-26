// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tts.h -- text to speech through a local TTS websocket server.
//
// `sched/tts_server.py` puts a sherpa-onnx voice model behind a small
// websocket protocol (there is no standard one to reuse):
//
//   client -> text frame   {"text": "你好", "speed": 1.0, "sid": 0}
//   server -> text frame   {"type":"audio_start","sample_rate":16000,
//                           "channels":1,"format":"pcm_s16le","samples":N,"id":1}
//   server -> binary frames  raw s16le mono PCM at that sample rate
//   server -> text frame   {"type":"audio_end","id":1,"elapsed_ms":...}
//   on failure             {"type":"error","message":"..."}
//
// This side turns the PCM into a WAV the browser (or curl) can play. The
// browser asks POST /api/tts/synthesize for the assistant's final message; the
// UI only offers that when the server answers (tts_probe through
// /api/providers).
#pragma once

#include <string>

#include "config.h"

namespace tea {

/// One synthesis result: a 16-bit mono RIFF/WAVE file.
struct TtsResult {
  bool ok = false;
  std::string wav;
  int sample_rate = 0;
  long long elapsed_ms = 0;
  /// Why it failed. Empty when `ok`.
  std::string error;
};

/// The request frame the TTS server expects.
std::string tts_request_json(const std::string& text, double speed, int sid);

/// Wrap raw s16le mono PCM in a RIFF/WAVE header.
std::string pcm16_mono_wav(const std::string& pcm, int sample_rate);

/// Can a websocket at `ws_url` be reached and upgraded? (probe before the UI
/// offers the speak toggle). False with `*err` set otherwise.
bool tts_probe(const std::string& ws_url, int timeout_ms, std::string* err);

/// Synthesize `text` via the TTS websocket server; `cfg` must be usable().
/// `timeout_ms` bounds the wait for the answer (default from cfg).
TtsResult tts_synthesize(const TtsConfig& cfg, const std::string& text, int timeout_ms);

}  // namespace tea
