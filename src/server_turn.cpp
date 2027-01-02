// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// server_turn.cpp -- the body of a chat turn and of the HTTP plumbing
// around it (ChatTurn, the SSE sink, the idempotency context, the subscriber
// slot, follow_turn).
//
// Moved out of server_internal.h: the header keeps the declarations, so a
// change here no longer recompiles every route translation unit.
#include "server_internal.h"

namespace tea {

GzipSink::GzipSink(httplib::DataSink& out, GzipStreamState& state) : out_(out), state_(state) {
    sink_.write = [this](const char* data, std::size_t len) {
      if (state_.closed) return false;
      std::string packed;
      if (!state_.stream.write(data, len, &packed)) return false;
      if (packed.empty()) return true;
      return out_.write(packed.data(), packed.size());
    };
    sink_.is_writable = [this] { return !state_.closed && out_.is_writable(); };
    // The end of the body is the end of the gzip stream: the trailer has to
    // go out before the body is closed, or the reader gets a broken file.
    sink_.done = [this] {
      if (!state_.closed) {
        state_.closed = true;
        std::string packed;
        if (!state_.stream.finish(&packed) ||
            (packed.size() > 0 && !out_.write(packed.data(), packed.size()))) {
          LOG_WARN("server: the gzip stream did not end cleanly");
        }
      }
      out_.done();
    };
  }

httplib::DataSink& GzipSink::sink() { return sink_; }

IdempotencyContext::IdempotencyContext(IdempotencyStore* store, const std::string& key, const std::string& fingerprint, httplib::Response& res)
      : store_(store), key_(key), fingerprint_(fingerprint), res_(res) {
    if (store_ == nullptr || key_.empty()) {
      store_ = nullptr;
      return;
    }
    // The lock is held until the context is destroyed: the whole "look, do
    // the work, remember" sequence has to be one.
    lock_.reset(new std::lock_guard<std::mutex>(store_->mutex()));
    previous_ = g_idempotency;
    g_idempotency = this;
    IdempotencyRecord remembered;
    if (!store_->load(key_, &remembered)) return;      // nothing known yet
    if (remembered.fingerprint != fingerprint_) {
      // The same key, a different question. That is a mistake, not a retry:
      // answering it would give the caller somebody else's answer.
      send_error(res_, 409, "idempotency_conflict",
                 "this idempotency key was already used for a different request");
      done_ = true;
      return;
    }
    replay_body_ = remembered.body;
    replay_status_ = remembered.status;
    if (!remembered.turn_id.empty()) {
      // The same question, and the answer was a turn: the turn it started is
      // what the caller gets. Whether that turn is still alive is the
      // caller's business (it knows what a turn is) - the route decides:
      // a turn that died with the server has to be done again.
      replay_turn_id_ = remembered.turn_id;
      return;
    }
    if (!remembered.body.empty()) {
      // The same question, and the answer was a plain answer: the same
      // answer, without doing the work again.
      res_.status = remembered.status;
      res_.set_header("Access-Control-Allow-Origin", "*");
      res_.set_header("Cache-Control", "no-store");
      res_.set_content(remembered.body, "application/json; charset=utf-8");
      done_ = true;
      return;
    }
  }

const std::string& IdempotencyContext::replay_body() const { return replay_body_; }

int IdempotencyContext::replay_status() const { return replay_status_; }

IdempotencyContext::~IdempotencyContext() {
    if (g_idempotency == this) g_idempotency = previous_;
  }

bool IdempotencyContext::done() const { return done_; }

const std::string& IdempotencyContext::replay_turn_id() const { return replay_turn_id_; }

void IdempotencyContext::remember_turn(const std::string& turn_id) { turn_id_ = turn_id; }

void IdempotencyContext::save_turn(const std::string& turn_id) {
    if (store_ == nullptr || key_.empty() || saved_) return;
    turn_id_ = turn_id;
    IdempotencyRecord record;
    record.fingerprint = fingerprint_;
    record.turn_id = turn_id;
    record.created_ms = now_ms();
    store_->save(key_, record);
    saved_ = true;
  }

void IdempotencyContext::record(int status, const std::string& body) {
    if (store_ == nullptr || key_.empty() || saved_) return;
    if (status < 200 || status >= 300) return;   // a failed attempt may be retried
    IdempotencyRecord record;
    record.fingerprint = fingerprint_;
    record.status = status;
    record.body = body;
    record.turn_id = turn_id_;
    record.created_ms = now_ms();
    store_->save(key_, record);
    saved_ = true;
  }

bool ChatTurn::add_subscriber(bool replay_only) {
    std::lock_guard<std::mutex> lock(mu);
    if (!replay_only && closed) return false;
    if (subscribers >= max_subscribers_per_turn()) return false;
    ++subscribers;
    return true;
  }

void ChatTurn::remove_subscriber() {
    std::lock_guard<std::mutex> lock(mu);
    if (subscribers > 0) --subscribers;
  }

int ChatTurn::subscriber_count() const {
    std::lock_guard<std::mutex> lock(mu);
    return subscribers;
  }

std::size_t ChatTurn::buffered_bytes() const {
    std::lock_guard<std::mutex> lock(mu);
    return log_bytes;
  }

ChatTurn::~ChatTurn() {
    if (worker.joinable()) worker.join();
  }

void ChatTurn::emit_event(const nlohmann::json& event) {
    nlohmann::json stamped = event;
    std::string frame;
    {
      std::lock_guard<std::mutex> lock(mu);
      // The sequence number is what makes a reconnect lossless: the client tells
      // us the last one it saw and we replay everything after it.
      stamped["seq"] = next_seq++;
      // The id of the request that started the turn: one string ties a frame
      // to the call, to the log and to the audit trail.
      if (!request_id.empty()) stamped["request_id"] = request_id;
      // The turn itself: a client that follows a stream learns which turn it
      // is watching (and can then ask for its status).
      if (!turn_id.empty()) stamped["turn_id"] = turn_id;
      frame = "data: " + dump_json(stamped) + "\n\n";
      log.push_back(frame);
      log_bytes += frame.size();
      // One turn cannot grow without bound: a long agent run streams a lot of
      // text. Drop the oldest frames once the cap is hit; `log_dropped` turns
      // that into an explicit resync for whoever asks for them.
      while (log_bytes > kTurnLogMaxBytes && log.size() > 1) {
        log_bytes -= log.front().size();
        log.pop_front();
        ++log_base;
        ++log_dropped;
      }
    }
    cv.notify_all();
  }

void ChatTurn::close() {
    {
      std::lock_guard<std::mutex> lock(mu);
      closed = true;
      // The worker ended without a frame that says how: the turn was stopped
      // on purpose, or it broke. Say which - "the turn ended" is not an answer.
      if (state == "running") state = cancel.load() ? "stopped" : "failed";
    }
    cv.notify_all();
  }

bool ChatTurn::finished() const {
    std::lock_guard<std::mutex> lock(mu);
    return closed;
  }

nlohmann::json ChatTurn::status_json() const {
    std::lock_guard<std::mutex> lock(mu);
    nlohmann::json j = nlohmann::json::object();
    j["running"] = !closed;
    j["turn_id"] = turn_id;
    j["session_id"] = session_id;
    j["workspace_id"] = workspace_id;
    j["started_at"] = started_at;
    j["last_seq"] = next_seq - 1;
    j["oldest_seq"] = log_base;
    j["buffered"] = static_cast<long long>(log.size());
    j["dropped"] = log_dropped;
    // How many browsers are watching right now. The UI shows it so "someone
    // else is following this turn" is visible instead of guessed.
    j["subscribers"] = subscribers;
    return j;
  }

void ChatTurn::observe_event(const nlohmann::json& event) {
    const std::string type = event.value("type", std::string());
    if (type == "budget") {
      // The budget notice comes before the final frame; the `done` frame that
      // follows carries stop_reason "budget" and decides the state for good.
      std::lock_guard<std::mutex> lock(mu);
      if (state == "running") state = "budget";
      return;
    }
    if (type != "done" && type != "error" && type != "stopped") return;
    std::lock_guard<std::mutex> lock(mu);
    outcome = event;
    if (type == "error") {
      state = "failed";
    } else if (type == "stopped") {
      state = "stopped";
    } else if (event.value("stop_reason", std::string()) == "budget") {
      state = "budget";
    } else if (event.value("repeated_output", false)) {
      // The model went in circles and the guard stopped it: stopped, not done.
      state = "stopped";
    } else {
      state = "done";
    }
  }

nlohmann::json ChatTurn::changed_files() const {
    nlohmann::json out = nlohmann::json::array();
    if (trajectory_path.empty()) return out;
    std::vector<nlohmann::json> records;
    std::string err;
    if (!load_trajectories(trajectory_path, &records, &err)) return out;
    for (std::size_t i = 0; i < records.size(); ++i) {
      if (records[i].value("turn_id", std::string()) != turn_id) continue;
      if (records[i].contains("files_changed") && records[i]["files_changed"].is_array()) {
        out = records[i]["files_changed"];
      }
      break;
    }
    return out;
  }

ApprovalOutcome ChatTurn::await_approval(const ApprovalRequest& request) {
    auto pending = std::make_shared<PendingApproval>();
    pending->approval_id = request.approval_id;
    pending->tool = request.tool;
    pending->rule_id = request.rule_id;
    pending->reason = request.reason;
    pending->arguments = request.arguments;
    pending->timeout_ms = request.timeout_ms;
    pending->expires_at =
        iso8601_from_unix((now_ms() + request.timeout_ms) / 1000);
    {
      std::lock_guard<std::mutex> lock(approval_mu);
      pending_approvals[request.approval_id] = pending;
    }
    const int64_t deadline = now_ms() + request.timeout_ms;
    ApprovalOutcome outcome = ApprovalOutcome::kTimeout;
    {
      std::unique_lock<std::mutex> lock(approval_mu);
      for (;;) {
        if (pending->decided) {
          outcome = pending->outcome;
          break;
        }
        if (cancel.load()) {
          outcome = ApprovalOutcome::kCancelled;
          break;
        }
        const int64_t left = deadline - now_ms();
        if (left <= 0) {
          outcome = ApprovalOutcome::kTimeout;
          break;
        }
        approval_cv.wait_for(lock, std::chrono::milliseconds(left < 100 ? left : 100));
      }
      pending_approvals.erase(request.approval_id);
    }
    return outcome;
  }

int ChatTurn::resolve_approval(const std::string& approval_id, ApprovalOutcome outcome, std::string* rule_id) {
    std::lock_guard<std::mutex> lock(approval_mu);
    auto it = pending_approvals.find(approval_id);
    if (it == pending_approvals.end()) return 404;
    const std::shared_ptr<PendingApproval>& pending = it->second;
    if (pending->decided) return 409;
    pending->decided = true;
    pending->outcome = outcome;
    if (rule_id != nullptr) *rule_id = pending->rule_id;
    approval_cv.notify_all();
    return 200;
  }

nlohmann::json ChatTurn::pending_approvals_json() const {
    nlohmann::json list = nlohmann::json::array();
    std::lock_guard<std::mutex> lock(approval_mu);
    for (auto it = pending_approvals.begin(); it != pending_approvals.end(); ++it) {
      const std::shared_ptr<PendingApproval>& one = it->second;
      if (one->decided) continue;
      nlohmann::json j = nlohmann::json::object();
      j["approval_id"] = one->approval_id;
      j["tool"] = one->tool;
      j["rule_id"] = one->rule_id;
      j["reason"] = one->reason;
      j["arguments"] = one->arguments;
      j["timeout_ms"] = one->timeout_ms;
      j["expires_at"] = one->expires_at;
      list.push_back(j);
    }
    return list;
  }

nlohmann::json ChatTurn::handle_json(bool with_files) const {
    nlohmann::json j = nlohmann::json::object();
    {
      std::lock_guard<std::mutex> lock(mu);
      j["ok"] = true;
      j["turn_id"] = turn_id;
      j["state"] = closed ? state : "running";
      j["running"] = !closed;
      j["session_id"] = session_id;
      j["workspace_id"] = workspace_id;
      j["started_at"] = started_at;
      j["elapsed_ms"] = started_ms > 0 ? (now_ms() - started_ms) : static_cast<long long>(0);
      j["last_seq"] = next_seq - 1;
      j["oldest_seq"] = log_base;
      j["dropped"] = log_dropped;
      j["subscribers"] = subscribers;
      if (outcome.is_object() && !outcome.empty()) {
        if (outcome.contains("content")) j["result"] = outcome["content"];
        if (outcome.contains("iterations")) j["iterations"] = outcome["iterations"];
        if (outcome.contains("usage")) j["usage"] = outcome["usage"];
        if (outcome.contains("metrics")) j["metrics"] = outcome["metrics"];
        if (outcome.contains("stop_reason")) j["stop_reason"] = outcome["stop_reason"];
        if (outcome.contains("budget")) j["budget"] = outcome["budget"];
        if (outcome.contains("budget_used")) j["budget_used"] = outcome["budget_used"];
        if (outcome.contains("trajectory_id")) j["trajectory_id"] = outcome["trajectory_id"];
        if (outcome.value("repeated_output", false)) j["repeated_output"] = true;
        // The error frame carries the message; the done frame does not.
        if (outcome.contains("message")) j["error"] = outcome["message"];
      }
    }
    {
      const nlohmann::json waiting = pending_approvals_json();
      if (!waiting.empty()) j["pending_approvals"] = waiting;
    }
    if (with_files) {
      const nlohmann::json changed = changed_files();
      if (!changed.empty()) j["files_changed"] = changed;
    }
    return j;
  }

bool ChatTurn::pump(httplib::DataSink& sink, const std::shared_ptr<Subscriber>& sub) {
    for (;;) {
      std::string frame;
      std::string resync_frame;
      bool done = false;
      {
        std::unique_lock<std::mutex> lock(mu);
        // Wait for the next frame, but never longer than the heartbeat interval:
        // writing a ping is also how a client that vanished without a FIN is
        // noticed. `closed` ends the wait for good.
        for (;;) {
          const long long end_seq = log_base + static_cast<long long>(log.size());
          if (closed || sub->cursor < end_seq) break;
          if (cv.wait_for(lock, std::chrono::seconds(15)) == std::cv_status::timeout) break;
        }
        if (sub->cursor < log_base) {
          // It missed frames that are already gone. Say so, then continue from
          // the oldest one still held: the client reloads the persisted session
          // and picks the live stream up from here.
          nlohmann::json ev = nlohmann::json::object();
          ev["type"] = "resync";
          ev["reason"] = "event_buffer_overflow";
          ev["dropped"] = log_dropped;
          ev["oldest_seq"] = log_base;
          resync_frame = "data: " + dump_json(ev) + "\n\n";
          sub->cursor = log_base;
        }
        const long long end_seq = log_base + static_cast<long long>(log.size());
        if (sub->cursor >= log_base && sub->cursor < end_seq) {
          frame = log[static_cast<std::size_t>(sub->cursor - log_base)];
          ++sub->cursor;
        }
        done = closed && sub->cursor >= end_seq;
      }
      if (!resync_frame.empty() && !sink.write(resync_frame.data(), resync_frame.size())) {
        return false;
      }
      if (!frame.empty()) {
        if (!sink.write(frame.data(), frame.size())) return false;  // this client is gone
        continue;
      }
      if (done) {
        // A chunked body is only terminated by done(): returning false here is
        // treated as a cancellation and aborts the transfer *without* the
        // terminating "0\r\n\r\n" chunk, which browsers report as "Error in
        // input stream" (curl silently tolerates it).
        sink.done();
        return true;
      }
      if (!sink.is_writable()) return false;
      char heartbeat[80];
      const int n = std::snprintf(heartbeat, sizeof(heartbeat),
                                  "data: {\"type\":\"ping\",\"t\":%lld}\n\n",
                                  static_cast<long long>(now_ms() / 1000));
      if (n <= 0 || !sink.write(heartbeat, static_cast<std::size_t>(n))) return false;
    }
  }

SubscriberSlot::SubscriberSlot(std::shared_ptr<ChatTurn> t, bool sse_slot)
      : turn(std::move(t)), global_slot(sse_slot) {}

SubscriberSlot::~SubscriberSlot() {
    if (turn) turn->remove_subscriber();
    if (global_slot) release_sse_connection();
  }

bool follow_turn(const httplib::Request& req, httplib::Response& res, const std::shared_ptr<ChatTurn>& turn, long long since, bool replay_only) {
  if (!acquire_sse_connection()) {
    res.set_header("Retry-After", "5");
    send_error(res, 503, "too_many_streams",
               "the server is already streaming " + std::to_string(max_sse_connections()) +
                   " turn(s); close a window and retry");
    return false;
  }
  if (!turn->add_subscriber(replay_only)) {
    release_sse_connection();
    send_error(res, 429, "too_many_subscribers",
               "already " + std::to_string(max_subscribers_per_turn()) +
                   " windows are following this turn; close one of them and reload");
    return false;
  }
  auto sub = std::make_shared<ChatTurn::Subscriber>();
  auto slot = std::make_shared<SubscriberSlot>(turn, true);
  if (since > 0) sub->cursor = since + 1;
  res.set_header("Cache-Control", "no-cache");
  res.set_header("X-Accel-Buffering", "no");
  res.set_header("Access-Control-Allow-Origin", "*");
  res.set_chunked_content_provider(
      "text/event-stream; charset=utf-8",
      gzip_stream(req, res, [turn, sub, slot](std::size_t, httplib::DataSink& sink) {
        return turn->pump(sink, sub);
      }));
  return true;
}

}  // namespace tea
