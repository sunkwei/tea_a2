// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// asr_funasr.h -- live speech input through a FunASR 2pass websocket server.
//
// The browser streams microphone PCM (16 kHz, mono, s16le) to this server; the
// server holds one websocket to `funasr-wss-server-2pass` per recording and
// forwards every chunk as a binary frame. The FunASR server answers mid-sentence
// guesses (`{"is_final":false,"mode":"2pass-online","text":"欢迎大"}`: pieces to
// append) and one corrected sentence (`{"is_final":true,"mode":"2pass-offline",
// "text":"欢迎..."}`).
//
// The transcript is a draft: the UI puts it in the input box and the user
// sends it (or queues it) - nothing here submits a turn.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "asr.h"
#include "ws_client.h"

namespace tea {

/// The protocol the 2pass server speaks when the audio starts and ends.
/// (runtime/websocket/bin/funasr-wss-server-2pass.cpp)
std::string funasr_start_message(const std::string& wav_name, int audio_fs);
std::string funasr_end_message(const std::string& wav_name);

/// Can the server at `ws_url` be reached and upgraded to a websocket?
/// `timeout_ms` bounds the connect + handshake. Returns false with `*err` set.
bool asr_funasr_probe(const std::string& ws_url, int timeout_ms, std::string* err);

/// Transcribe one finished 16-bit PCM WAV clip through the websocket server:
/// stream its samples, end the audio and wait for the corrected sentence.
/// `cfg` must have `funasr_ws` set. `timeout_ms` bounds the wait for the final
/// answer after the audio was sent.
AsrResult asr_transcribe_funasr(const AsrConfig& cfg, const std::string& wav, int timeout_ms);

/// One recording against one FunASR 2pass websocket server.
class FunasrStream {
 public:
  FunasrStream(std::string ws_url, std::string wav_name);
  ~FunasrStream();
  FunasrStream(const FunasrStream&) = delete;
  FunasrStream& operator=(const FunasrStream&) = delete;

  /// Connect, upgrade, send the opening message and start the reader thread.
  bool start(std::string* err);
  /// Queue one PCM chunk (16 kHz mono s16le) for the server.
  bool push_pcm(const std::string& pcm, std::string* err);
  /// Tell the server the audio ended; the final answer arrives afterwards.
  bool finish(std::string* err);
  /// Stop now and close the connection.
  void cancel();

  /// The JSON the event poll hands back: events with seq > since, plus
  /// `partial` (the confirmed sentences so far + the online pieces of the
  /// sentence being spoken) and `final` (the whole corrected transcript once
  /// is_final=true arrived).
  nlohmann::json events_json(int since) const;
  bool done() const;
  /// Milliseconds since the last successful start/chunk/answer.
  long long idle_ms() const;

 private:
  struct Event {
    int seq = 0;
    bool is_final = false;
    std::string mode;
    std::string text;
  };
  struct Outgoing {
    bool binary = false;
    std::string data;
  };

  void worker();
  void handle_message(const std::string& payload, bool is_binary);

  std::string ws_url_;
  std::string wav_name_;
  WsClient ws_;
  std::thread worker_;
  bool started_ = false;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Outgoing> out_;
  std::vector<Event> events_;
  std::string confirmed_;     // corrected sentences that ended mid-stream
  std::string online_cur_;    // online pieces of the sentence being spoken
  std::string final_;         // the whole transcript once is_final=true arrived
  std::string error_;
  int seq_ = 0;
  bool finish_queued_ = false;
  bool finish_sent_ = false;
  bool done_ = false;
  bool stop_ = false;
  std::int64_t last_activity_ms_ = 0;
  std::int64_t finish_sent_ms_ = 0;
};

}  // namespace tea
