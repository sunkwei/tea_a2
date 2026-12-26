// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
#include "asr_funasr.h"

#include <algorithm>
#include <chrono>
#include <thread>

#include "asr.h"
#include "log.h"
#include "util.h"

namespace tea {
namespace {

constexpr int kConnectTimeoutMs = 3000;
constexpr int kReadSliceMs = 20;
constexpr int kFinishTimeoutMs = 15000;
constexpr int kProbeTimeoutMs = 1200;

std::int64_t steady_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

std::string funasr_start_message(const std::string& wav_name, int audio_fs) {
  nlohmann::json j;
  j["mode"] = "2pass";
  j["wav_name"] = wav_name.empty() ? "mic" : wav_name;
  j["is_speaking"] = true;
  j["wav_format"] = "pcm";
  j["chunk_size"] = nlohmann::json::array({5, 10, 5});
  j["audio_fs"] = audio_fs;
  return j.dump();
}

std::string funasr_end_message(const std::string& wav_name) {
  nlohmann::json j;
  j["is_speaking"] = false;
  j["wav_name"] = wav_name.empty() ? "mic" : wav_name;
  return j.dump();
}

bool asr_funasr_probe(const std::string& ws_url, int timeout_ms, std::string* err) {
  if (ws_url.empty()) {
    if (err) *err = "no FunASR websocket server is configured";
    return false;
  }
  WsClient ws;
  const int budget = timeout_ms > 0 ? timeout_ms : kProbeTimeoutMs;
  if (!ws.connect(ws_url, budget, err)) return false;
  return true;
}

FunasrStream::FunasrStream(std::string ws_url, std::string wav_name)
    : ws_url_(std::move(ws_url)), wav_name_(wav_name.empty() ? "mic" : std::move(wav_name)) {}

FunasrStream::~FunasrStream() {
  cancel();
  if (worker_.joinable()) worker_.join();
}

bool FunasrStream::start(std::string* err) {
  if (started_) {
    *err = "the stream was already started";
    return false;
  }
  if (!ws_.connect(ws_url_, kConnectTimeoutMs, err)) return false;
  if (!ws_.send_text(funasr_start_message(wav_name_, 16000), err)) {
    ws_.close();
    return false;
  }
  started_ = true;
  {
    std::lock_guard<std::mutex> lk(mu_);
    last_activity_ms_ = steady_ms();
  }
  worker_ = std::thread([this] { worker(); });
  return true;
}

bool FunasrStream::push_pcm(const std::string& pcm, std::string* err) {
  if (!started_) {
    *err = "the stream was not started";
    return false;
  }
  if (pcm.empty()) return true;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (done_ || stop_) {
      *err = error_.empty() ? "the stream is over" : error_;
      return false;
    }
    if (finish_queued_) {
      *err = "audio arrived after the stream was ended";
      return false;
    }
    out_.push_back(Outgoing{true, pcm});
    last_activity_ms_ = steady_ms();
  }
  cv_.notify_all();
  return true;
}

bool FunasrStream::finish(std::string* err) {
  if (!started_) {
    *err = "the stream was not started";
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (done_ || stop_) return true;
    if (finish_queued_) return true;
    finish_queued_ = true;
    out_.push_back(Outgoing{false, funasr_end_message(wav_name_)});
    last_activity_ms_ = steady_ms();
  }
  cv_.notify_all();
  return true;
}

void FunasrStream::cancel() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (stop_) return;
    stop_ = true;
    if (!done_) error_ = "cancelled";
    done_ = true;
  }
  cv_.notify_all();
  // The worker closes the socket; it never waits more than one read slice.
}

bool FunasrStream::done() const {
  std::lock_guard<std::mutex> lk(mu_);
  return done_;
}

long long FunasrStream::idle_ms() const {
  std::lock_guard<std::mutex> lk(mu_);
  if (last_activity_ms_ == 0) return 0;
  return steady_ms() - last_activity_ms_;
}

nlohmann::json FunasrStream::events_json(int since) const {
  std::lock_guard<std::mutex> lk(mu_);
  nlohmann::json events = nlohmann::json::array();
  for (const Event& e : events_) {
    if (e.seq <= since) continue;
    events.push_back({{"seq", e.seq},
                      {"is_final", e.is_final},
                      {"mode", e.mode},
                      {"text", e.text}});
  }
  nlohmann::json j = nlohmann::json::object();
  j["events"] = events;
  j["partial"] = confirmed_ + online_cur_;
  j["final"] = final_;
  j["done"] = done_;
  j["error"] = error_;
  j["seq"] = seq_;
  return j;
}

void FunasrStream::handle_message(const std::string& payload, bool is_binary) {
  if (is_binary) return;  // the server answers in JSON text frames
  nlohmann::json j = nlohmann::json::parse(payload, nullptr, false);
  if (!j.is_object()) return;
  std::string text = j.value("text", std::string());
  const bool is_final = j.value("is_final", false);
  const std::string mode = j.value("mode", std::string());
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (stop_) return;
    Event e;
    e.seq = ++seq_;
    e.is_final = is_final;
    e.mode = mode;
    e.text = text;
    events_.push_back(e);
    last_activity_ms_ = steady_ms();
    // FunASR's 2pass server says what a text means by `mode`:
    //   2pass-online  (is_final=false): a piece of the sentence being spoken,
    //                 to append (a delta, not the whole sentence);
    //   2pass-offline (is_final=false): the second-pass text of a sentence
    //                 that just ended at a VAD boundary - the WHOLE sentence,
    //                 so it REPLACES that sentence's online pieces instead of
    //                 being appended to them (appending is what made the text
    //                 show up twice: online pieces + corrected sentence);
    //   is_final=true: the end of the stream - `text` is the corrected text of
    //                 the LAST sentence only (often carrying the previous
    //                 sentence's punctuation at its front, and empty when the
    //                 stream ended in silence), so the whole transcript is the
    //                 confirmed sentences plus this tail.
    const bool offline = (mode == "2pass-offline");
    if (is_final) {
      final_ = confirmed_ + (offline ? text : (online_cur_ + text));
      done_ = true;
      error_.clear();
    } else if (offline) {
      if (!text.empty()) {
        confirmed_ += text;
        online_cur_.clear();
      }
    } else if (!text.empty()) {
      online_cur_ += text;
    }
  }
  cv_.notify_all();
}

void FunasrStream::worker() {
  std::string pending_err;
  for (;;) {
    Outgoing out;
    bool has_out = false;
    bool finish_sent_now = false;
    {
      std::unique_lock<std::mutex> lk(mu_);
      cv_.wait_for(lk, std::chrono::milliseconds(kReadSliceMs),
                   [this] { return stop_ || !out_.empty(); });
      if (stop_) break;
      if (!out_.empty()) {
        out = std::move(out_.front());
        out_.pop_front();
        has_out = true;
        if (!out.binary) finish_sent_now = true;
      }
    }
    if (has_out) {
      std::string err;
      const bool ok = out.binary ? ws_.send_binary(out.data, &err) : ws_.send_text(out.data, &err);
      if (!ok) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!done_) {
          done_ = true;
          error_ = "sending to the FunASR server failed: " + err;
        }
        break;
      }
      if (finish_sent_now) {
        std::lock_guard<std::mutex> lk(mu_);
        finish_sent_ = true;
        finish_sent_ms_ = steady_ms();
      }
    }

    std::string payload;
    bool binary = false;
    std::string recv_err;
    const int n = ws_.recv_message(&payload, &binary, kReadSliceMs, &recv_err);
    if (n == 1) {
      handle_message(payload, binary);
    } else if (n < 0) {
      std::lock_guard<std::mutex> lk(mu_);
      if (!done_) {
        done_ = true;
        error_ = recv_err.empty() ? "the FunASR server closed the connection" : recv_err;
      }
      break;
    }

    bool timed_out = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (done_) break;
      if (finish_sent_ && steady_ms() - finish_sent_ms_ > kFinishTimeoutMs) {
        done_ = true;
        error_ = "timed out waiting for the final transcript";
        timed_out = true;
      }
    }
    if (timed_out) break;
  }
  ws_.close();
}

AsrResult asr_transcribe_funasr(const AsrConfig& cfg, const std::string& wav, int timeout_ms) {
  AsrResult result;
  const std::int64_t started = steady_ms();
  if (!cfg.usable() || cfg.funasr_ws.empty()) {
    result.error = cfg.error.empty()
                       ? "no speech-to-text service is configured (add an 'asr:' section to provider.yaml)"
                       : cfg.error;
    return result;
  }
  std::string pcm;
  std::string err;
  if (!wav_pcm16(wav, &pcm, &err)) {
    result.error = err;
    return result;
  }
  if (pcm.empty()) {
    result.error = "the audio clip has no samples";
    return result;
  }
  FunasrStream stream(cfg.funasr_ws, "file");
  if (!stream.start(&err)) {
    result.error = "cannot reach the FunASR server at " + cfg.funasr_ws + ": " + err;
    result.elapsed_ms = steady_ms() - started;
    return result;
  }
  // 100 ms pieces (3200 bytes at 16 kHz mono s16le): a whole clip in one
  // websocket frame is needlessly large for the server's receive path.
  const std::size_t kPiece = 3200;
  for (std::size_t off = 0; off < pcm.size(); off += kPiece) {
    if (!stream.push_pcm(pcm.substr(off, std::min(kPiece, pcm.size() - off)), &err)) {
      result.error = err;
      result.elapsed_ms = steady_ms() - started;
      return result;
    }
  }
  if (!stream.finish(&err)) {
    result.error = err;
    result.elapsed_ms = steady_ms() - started;
    return result;
  }
  const int budget = timeout_ms > 0 ? timeout_ms : 30000;
  const std::int64_t deadline = started + budget;
  while (!stream.done() && steady_ms() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  const nlohmann::json j = stream.events_json(0);
  std::string text = j.value("final", std::string());
  if (text.empty()) text = j.value("partial", std::string());
  result.elapsed_ms = steady_ms() - started;
  if (text.empty()) {
    const std::string why = j.value("error", std::string());
    result.error = why.empty() ? "the FunASR server returned no text" : ("the FunASR server: " + why);
    return result;
  }
  result.text = sanitize_utf8(text);
  result.ok = true;
  LOG_INFO("asr: funasr streamed ", pcm.size(), " PCM bytes in ", result.elapsed_ms, "ms -> \"",
           truncate_utf8(result.text, 120), "\"");
  return result;
}

}  // namespace tea
