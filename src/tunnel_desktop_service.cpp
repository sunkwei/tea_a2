// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_desktop_service.cpp -- the device side of the desktop tunnel.
//
// A thread takes pictures of the screen a few times a second and hands the
// newest one to whoever asks. The mouse and the keyboard go the other way:
// the events that arrive are put into this machine's input.
//
// The service listens on the loopback only. The tunnel is what carries it.
#include "tunnel_desktop_service.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "tunnel_desktop.h"
#include "tunnel_video.h"

namespace tea_tunnel {

namespace {

using json = nlohmann::json;

int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void send_json(httplib::Response& res, const json& body, int status = 200) {
  res.status = status;
  res.set_header("Access-Control-Allow-Origin", "*");
  res.set_header("Cache-Control", "no-store");
  res.set_content(body.dump(), "application/json; charset=utf-8");
}

// The picture is cut into blocks of this many pixels, and every block is
// hashed. The hashes say two things at once: which blocks changed (that
// is the part the viewer has to repaint) and, more important, whether
// anything changed at all. A screen that stands still does not have to
// be encoded and does not have to travel over the tunnel twice.
constexpr int kBlockSize = 32;

/// The hashes of the blocks of one picture.
struct PictureGrid {
  int cols = 0;
  int rows = 0;
  std::vector<uint64_t> hash;

  bool empty() const { return hash.empty(); }
  bool same(const PictureGrid& other) const {
    return cols == other.cols && rows == other.rows && hash == other.hash;
  }
};

/// The hash of one block of the picture (the pixels, blue first).
uint64_t hash_block(const uint8_t* data, int width, int height, int bx, int by) {
  uint64_t hash = 1469598103934665603ULL;
  const int x0 = bx * kBlockSize;
  const int y0 = by * kBlockSize;
  const int x1 = std::min(width, x0 + kBlockSize);
  const int y1 = std::min(height, y0 + kBlockSize);
  for (int y = y0; y < y1; ++y) {
    const uint8_t* row = data + static_cast<size_t>(y) * static_cast<size_t>(width) * 4;
    for (int x = x0; x < x1; ++x) {
      uint32_t pixel = 0;
      std::memcpy(&pixel, row + static_cast<size_t>(x) * 4, 4);
      hash ^= pixel;
      hash *= 1099511628211ULL;
    }
  }
  return hash;
}

/// The hashes of the blocks of the picture.
PictureGrid make_grid(const ScreenFrame& frame) {
  PictureGrid grid;
  grid.cols = (frame.width + kBlockSize - 1) / kBlockSize;
  grid.rows = (frame.height + kBlockSize - 1) / kBlockSize;
  grid.hash.resize(static_cast<size_t>(grid.cols) * static_cast<size_t>(grid.rows));
  for (int by = 0; by < grid.rows; ++by) {
    for (int bx = 0; bx < grid.cols; ++bx) {
      grid.hash[static_cast<size_t>(by) * grid.cols + bx] =
          hash_block(frame.bgra.data(), frame.width, frame.height, bx, by);
    }
  }
  return grid;
}

/// A picture that is inside the encoder, waiting for its bytes.
///
/// The encoder hands a picture back with the *next* picture, so the
/// picture that is on its way to the other side waits here for a
/// moment. The number it was given is how the bytes that come out are
/// matched to the picture they belong to.
struct PendingFrame {
  int64_t pts = 0;           // the number the picture was given
  PictureGrid grid;           // the hashes of its blocks
  bool forced_key = false;    // the picture was asked to be a key frame
};

/// The part of the picture that changed between two pictures.
///
/// A width of 0 and a height of 0 mean "nothing changed": the viewer
/// keeps what it has. A rectangle that covers the whole picture means
/// "everything changed" (or that there was nothing to compare with).
ScreenRect changed_rect(const PictureGrid& now, const PictureGrid& before, int width,
                        int height) {
  ScreenRect rect;
  if (before.empty() || now.cols != before.cols || now.rows != before.rows) {
    rect.x = 0;
    rect.y = 0;
    rect.w = width;
    rect.h = height;
    return rect;
  }
  int min_x = now.cols;
  int min_y = now.rows;
  int max_x = -1;
  int max_y = -1;
  for (int by = 0; by < now.rows; ++by) {
    for (int bx = 0; bx < now.cols; ++bx) {
      if (now.hash[static_cast<size_t>(by) * now.cols + bx] ==
          before.hash[static_cast<size_t>(by) * before.cols + bx]) {
        continue;
      }
      if (bx < min_x) min_x = bx;
      if (bx > max_x) max_x = bx;
      if (by < min_y) min_y = by;
      if (by > max_y) max_y = by;
    }
  }
  if (max_x < 0) return rect;   // nothing changed
  rect.x = min_x * kBlockSize;
  rect.y = min_y * kBlockSize;
  rect.w = std::min(width, (max_x + 1) * kBlockSize) - rect.x;
  rect.h = std::min(height, (max_y + 1) * kBlockSize) - rect.y;
  return rect;
}

}  // namespace

struct DesktopService::Impl {
  Desktop desktop;
  httplib::Server server;
  std::thread server_thread;

  std::mutex mu;
  std::string picture;          // the newest picture (as it is encoded)
  std::deque<ScreenPicture> stream;   // the last pictures, in order
  uint32_t next_seq = 1;               // the number the next picture gets
  bool last_key = false;               // whether the last picture was a key frame
  int frame_width = 0;
  int frame_height = 0;
  int64_t frame_at_ms = 0;
  int64_t frames = 0;
  // The state of the machine: locked, and why.
  bool locked = false;
  std::string note;

  double fps = 2.0;
  int bitrate = 2000000;        // bits per second
  int keyint_seconds = 30;      // a key frame every this many seconds
  H264Encoder encoder;          // the H.264 encoder (x264)
  int encoder_width = 0;
  int encoder_height = 0;
  // The picture that went into the encoder last, and the picture the
  // other side has, each one as the hashes of its blocks. The two are
  // compared to see what changed (the part the viewer has to repaint)
  // and, more important, whether anything changed at all: a screen that
  // stands still is neither encoded nor sent.
  PictureGrid sent_grid;        // the last picture the other side got
  bool sent_any = false;        // the other side got something
  // The pictures that went into the encoder and whose bytes have not
  // come out yet. x264 hands a picture back with the next picture, so
  // this is where the picture that is on its way to the other side
  // waits.
  std::deque<PendingFrame> pending;
  // A key frame was asked for (a viewer that just joined cannot decode
  // a delta frame).
  std::atomic<bool> want_key{false};   // a key frame was asked for
  int64_t last_pts = 0;         // the last number that went in
  int64_t last_key_ms = 0;      // when the last key frame went out
  // What changed in each picture that was sent: the viewer repaints
  // that part only.
  std::map<uint32_t, ScreenRect> rects;
  int64_t last_picture_log_ms = 0;   // when the frame line was printed last
  std::atomic<bool> stopping{false};
  // Nobody is watching until the screen channel opens.
  std::atomic<bool> capture_enabled{true};

  /// Where the new pictures go (the tunnel's screen channel).
  PictureSink sink;
  /// The state of the machine (locked or not) goes here.
  StatusSink status_sink;
  /// The input events from the tunnel.
  InputHandler input_handler;

  /// Take one picture of the screen and send it on, if there is anything
  /// new to send.
  ///
  /// False means "nothing came out": the screen did not change, so
  /// nothing was encoded and nothing went over the tunnel. When it is
  /// true, `picture` is the picture that came out (with its number and
  /// whether it is a key frame) and `geometry` says what changed.
  bool capture(const ScreenFrame& frame, ScreenPicture* picture, ScreenGeometry* geometry,
               std::string* err);

  /// Start the encoder for a picture of this size.
  bool start_encoder(int width, int height, std::string* err);

  /// Tell the tunnel that the machine is locked (or that it is not any
  /// more). The sink is called outside the lock.
  void report_status();
};


bool DesktopService::Impl::start_encoder(int width, int height, std::string* err) {
  double fps = 2.0;
  int bitrate = 2000000;
  int keyint = 30;
  {
    std::lock_guard<std::mutex> lock(mu);
    fps = this->fps;
    bitrate = this->bitrate;
    keyint = this->keyint_seconds;
  }
  encoder.stop();
  if (!encoder.start(width, height, fps, bitrate, keyint, err)) return false;
  encoder_width = width;
  encoder_height = height;
  // The encoder is empty now: nothing of the old stream is left. The
  // first picture that goes in is a key frame (x264 always starts with
  // one), so the other side can start over with it.
  sent_any = false;
  pending.clear();
  last_key_ms = 0;
  return true;
}

bool DesktopService::Impl::capture(const ScreenFrame& frame, ScreenPicture* picture,
                                    ScreenGeometry* geometry, std::string* err) {
  // The hashes of the blocks of the picture: they say what changed and,
  // more important, whether anything changed at all.
  const PictureGrid grid = make_grid(frame);

  // The encoder has to run at the size of the picture.
  if (!encoder.running() || frame.width != encoder_width || frame.height != encoder_height) {
    if (!start_encoder(frame.width, frame.height, err)) return false;
  }

  const int64_t stamp = now_ms();

  // What is inside the encoder: the picture whose bytes come out with
  // the next picture that goes in. x264 hands a picture back one call
  // later, so there is always one picture in there.
  const bool have_inside = !pending.empty();
  const PictureGrid inside_grid = have_inside ? pending.back().grid : PictureGrid();
  // The picture changed: there is something new to encode.
  const bool changed = !have_inside || !grid.same(inside_grid);
  // The other side still needs a picture that is inside the encoder: its
  // bytes have to come out, and they only come out with the next picture
  // that goes in. (This is what gets the last change of a screen that
  // stands still to the viewer.)
  bool owed = false;
  for (const PendingFrame& p : pending) {
    if (!sent_any || !p.grid.same(sent_grid)) {
      owed = true;
      break;
    }
  }
  // A key frame went in and has not come out yet: one more picture has
  // to go in for it to come out.
  const bool key_inside = have_inside && pending.back().forced_key;
  // A key frame was asked for (the viewer that just joined cannot decode
  // a delta frame). It is given with the next picture that goes in.
  const bool key_asked = want_key.exchange(false);

  if (!changed && !owed && !key_asked && !key_inside) {
    // The screen stands still, the viewer has everything, and nobody is
    // waiting for a key frame: nothing is encoded and nothing is sent.
    // This is the whole point of the hashes: a screen that stands still
    // costs nothing at all.
    return false;
  }

  // The key frame interval is about seconds, not about pictures: the
  // pictures that go in are only the ones that changed, so x264's own
  // counter (which counts pictures) says nothing about the time. So the
  // time is watched here.
  //
  // A key frame is asked for when the picture goes in anyway (a screen
  // that stands still is not disturbed: nothing goes in, so nothing comes
  // out, and the viewer that wants a key frame asks for one).
  bool force_key = key_asked;
  if (!force_key && changed && keyint_seconds > 0 && last_key_ms > 0 &&
      stamp - last_key_ms >= keyint_seconds * 1000) {
    force_key = true;
  }
  if (force_key) {
    // Remember that the key frame starts **now**, not when it comes out.
    //
    // x264 hands a picture back one call later, so the bytes of the key
    // frame only show up with the next picture. Until then `last_key_ms`
    // still points at the key frame before it, and the interval test
    // above would say "30 seconds have passed" all over again - so the
    // encoder was told to make a second key frame right after the first
    // one. Two key frames in a row: the second one buys nothing (the
    // first already reset the chain) and costs a picture's worth of
    // bandwidth.
    last_key_ms = stamp;
  }

  YuvFrame yuv;
  bgra_to_yuv(frame.bgra.data(), frame.width, frame.height, frame.width * 4, &yuv);
  std::string bytes;
  bool is_key = false;
  int64_t out_pts = 0;
  // The number the picture is given has to grow: it is how the bytes
  // that come out are matched to the picture they belong to.
  int64_t pts = stamp;
  if (pts <= last_pts) pts = last_pts + 1;
  last_pts = pts;
  if (!encoder.encode(yuv, pts, &bytes, &is_key, err, force_key, &out_pts)) return false;

  // The picture that went in is the one inside the encoder now.
  PendingFrame inside;
  inside.pts = pts;
  inside.grid = grid;
  inside.forced_key = force_key;
  pending.push_back(inside);

  if (bytes.empty()) {
    // The first picture of a fresh encoder stays inside until the next
    // one goes in. Nothing to send yet.
    return false;
  }

  // The bytes that came out belong to the picture that was inside: the
  // encoder hands a picture back with the next one. The number it was
  // given says which one it was.
  PendingFrame emitted;
  bool have_emitted = false;
  for (auto it = pending.begin(); it != pending.end(); ++it) {
    if (it->pts == out_pts) {
      emitted = *it;
      pending.erase(it);
      have_emitted = true;
      break;
    }
  }
  if (!have_emitted) {
    // Should not happen (the encoder gives back the number it was
    // given), but the bytes still have to go to the other side: a gap in
    // the stream is a picture the decoder cannot make sense of.
    emitted.pts = out_pts;
    emitted.grid = have_inside ? inside_grid : grid;
    emitted.forced_key = false;
    if (!pending.empty()) pending.pop_front();
  }

  // What changed: the part between the picture that comes out and the
  // one the other side got last.
  ScreenRect rect;
  if (!sent_any || is_key) {
    // A key frame stands on its own (the viewer starts over with it),
    // and the first picture is new as well: the whole picture.
    rect.x = 0;
    rect.y = 0;
    rect.w = frame.width;
    rect.h = frame.height;
  } else {
    rect = changed_rect(emitted.grid, sent_grid, frame.width, frame.height);
  }

  {
    std::lock_guard<std::mutex> lock(mu);
    picture->seq = next_seq++;
    picture->key = is_key;
    picture->bytes = bytes;
    this->picture = bytes;
    last_key = is_key;
    stream.push_back(*picture);
    // Keep the last ones only: the other side may be away for a while.
    while (stream.size() > 32) {
      rects.erase(stream.front().seq);
      stream.pop_front();
    }
    rects[picture->seq] = rect;
    frame_width = frame.width;
    frame_height = frame.height;
    frame_at_ms = stamp;
    frames++;
  }
  sent_grid = emitted.grid;
  sent_any = true;
  if (is_key) last_key_ms = stamp;

  geometry->dirty_x = rect.x;
  geometry->dirty_y = rect.y;
  geometry->dirty_w = rect.w;
  geometry->dirty_h = rect.h;
  geometry->dirty_seq = picture->seq;

  // How big the picture is and how fast it goes: that is worth knowing
  // while setting the picture up, and it is **noise** the rest of the time
  // (a line per frame, forever, over the top of everything else). So it
  // only shows up when A2_DESKTOP_DEBUG is set, and then at most once
  // every five seconds.
  if (std::getenv("A2_DESKTOP_DEBUG") != nullptr) {
    const int64_t log_stamp = now_ms();
    if (log_stamp - last_picture_log_ms > 5000) {
      last_picture_log_ms = log_stamp;
      std::fprintf(stderr, "desktop: the picture is %zu bytes (%.2f MB/s at %.1f a second)\n",
                   bytes.size(), bytes.size() * static_cast<double>(fps) / 1048576.0, fps);
      std::fflush(stderr);
    }
  }
  return true;
}

DesktopService::DesktopService() : impl_(new Impl()) {}

DesktopService::~DesktopService() { stop(); }

bool DesktopService::start(int max_width, int max_height, double fps, int bitrate,
                            int keyint_seconds, std::string* err) {
  if (running_) return true;
  (void)max_height;
  impl_->fps = fps > 0.0 ? fps : 2.0;
  impl_->bitrate = bitrate > 0 ? bitrate : 2000000;
  impl_->keyint_seconds = keyint_seconds > 0 ? keyint_seconds : 30;
  if (!impl_->desktop.start(max_width, max_height, err)) return false;

  // The pictures: take one right now so the first request does not wait.
  // Nobody is connected yet in the tunnel, so when the capture is gated off
  // do not grab or encode anything.
  if (impl_->capture_enabled.load()) {
    ScreenFrame frame;
    std::string why;
    if (!impl_->desktop.grab(&frame, &why)) {
      if (err) *err = why;
      impl_->desktop.stop();
      return false;
    }
    ScreenPicture picture;
    ScreenGeometry geometry;
    geometry.frame_width = frame.width;
    geometry.frame_height = frame.height;
    // Nothing may come out of this one (the encoder keeps the first
    // picture until the next one goes in). That is not an error: the
    // capture loop takes the next picture right away, and the viewer
    // gets that one.
    impl_->capture(frame, &picture, &geometry, &why);
  }

  httplib::Server& server = impl_->server;
  // One request per connection: a keep-alive connection holds a worker
  // thread for seconds, and the other side opens a new connection for
  // every picture. The pool would be full of idle connections.
  server.set_keep_alive_max_count(1);

  // Somebody opened this service in a browser (it is the tunnel's own
  // address, so that is easy to do). Say what this is instead of a 404.
  server.Get("/", [this](const httplib::Request&, httplib::Response& res) {
    res.status = 200;
    res.set_header("Cache-Control", "no-store");
    res.set_content(
        "This is the desktop side of the tunnel: this machine's screen.\n"
        "\n"
        "The picture is decoded and shown on the control side - open the\n"
        "viewer's address (the control side prints it when it starts).\n",
        "text/plain; charset=utf-8");
  });

  server.Get(DesktopService::frame_path(), [this](const httplib::Request&, httplib::Response& res) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->picture.empty()) {
      res.status = 204;
      return;
    }
    res.status = 200;
    res.set_header("Cache-Control", "no-store");
    res.set_header("Access-Control-Allow-Origin", "*");
    // The sizes travel with the picture: the other side does not have to
    // ask for them in a second request (that one kept failing).
    res.set_header("X-Screen-Width", std::to_string(impl_->desktop.screen_width()));
    res.set_header("X-Screen-Height", std::to_string(impl_->desktop.screen_height()));
    res.set_header("X-Frame-Width", std::to_string(impl_->frame_width));
    res.set_header("X-Frame-Height", std::to_string(impl_->frame_height));
    // Which codec the bytes are in: the other side has to know.
    res.set_header("X-Codec", "h264");
    res.set_content(impl_->picture, "video/h264");
  });

  // The pictures of the stream: everything after the number the other
  // side already has. They have to arrive in order and without gaps (a
  // missing picture means the decoder has to wait for the next key frame).
  server.Get(DesktopService::frames_path(), [this](const httplib::Request& req,
                                                   httplib::Response& res) {
    uint32_t since = 0;
    if (req.has_param("since")) {
      since = static_cast<uint32_t>(
          std::strtoul(req.get_param_value("since").c_str(), nullptr, 10));
    }
    std::vector<ScreenPicture> wanted;
    std::map<uint32_t, ScreenRect> wanted_rects;
    int frame_width = 0;
    int frame_height = 0;
    {
      std::lock_guard<std::mutex> lock(impl_->mu);
      frame_width = impl_->frame_width;
      frame_height = impl_->frame_height;
      for (const ScreenPicture& picture : impl_->stream) {
        if (picture.seq > since) wanted.push_back(picture);
      }
      // The part that changed, for the pictures that are going out (and
      // only those: the reader looks them up by the number of the
      // picture).
      for (const ScreenPicture& picture : wanted) {
        auto it = impl_->rects.find(picture.seq);
        if (it != impl_->rects.end()) wanted_rects[picture.seq] = it->second;
      }
    }
    if (wanted.empty()) {
      res.status = 204;
      return;
    }
    res.status = 200;
    res.set_header("Cache-Control", "no-store");
    res.set_header("Access-Control-Allow-Origin", "*");
    res.set_header("X-Codec", "h264");
    // The sizes travel with the pictures: the other side does not have to
    // ask for them in a second request.
    res.set_header("X-Screen-Width", std::to_string(impl_->desktop.screen_width()));
    res.set_header("X-Screen-Height", std::to_string(impl_->desktop.screen_height()));
    res.set_header("X-Screen-X", std::to_string(impl_->desktop.screen_x()));
    res.set_header("X-Screen-Y", std::to_string(impl_->desktop.screen_y()));
    res.set_header("X-Frame-Width", std::to_string(frame_width));
    res.set_header("X-Frame-Height", std::to_string(frame_height));
    // The pictures, then the part of each one that changed (the reader
    // looks them up by the number of the picture).
    res.set_content(pack_screen_pictures_rects(wanted, wanted_rects),
                    "application/octet-stream");
  });

  server.Get(DesktopService::info_path(), [this](const httplib::Request&, httplib::Response& res) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    json body = json::object();
    body["ok"] = true;
    body["screen_width"] = impl_->desktop.screen_width();
    body["screen_height"] = impl_->desktop.screen_height();
    body["screen_x"] = impl_->desktop.screen_x();
    body["screen_y"] = impl_->desktop.screen_y();
    body["frame_width"] = impl_->frame_width;
    body["frame_height"] = impl_->frame_height;
    body["fps"] = impl_->fps;
    body["codec"] = "h264";
    body["bitrate"] = impl_->bitrate;
    body["keyint"] = impl_->keyint_seconds;
    body["frames"] = impl_->frames;
    body["frame_at_ms"] = impl_->frame_at_ms;
    body["locked"] = impl_->locked;
    // Whether this side runs with the rights an elevated window requires
    // (Windows: an administrator token). The viewer reads it to say so when
    // the mouse and keyboard stop reaching a program that runs as
    // administrator (Task Manager, ...).
    body["elevated"] = impl_->desktop.elevated();
    if (!impl_->note.empty()) body["note"] = impl_->note;
    // The input method of this machine: the operator has to know that it
    // is on, because it would translate what they type.
    const ImeInfo ime = impl_->desktop.ime();
    json ime_body = json::object();
    ime_body["kind"] = ime.kind;
    ime_body["active"] = ime.active;
    ime_body["supported"] = ime.supported;
    body["ime"] = ime_body;
    send_json(res, body);
  });

  server.Post(DesktopService::input_path(), [this](const httplib::Request& req,
                                                   httplib::Response& res) {
    // The same work the tunnel's screen channel does: the events are put
    // into this machine's input either way.
    const std::string answer = apply_input(req.body);
    json out;
    try {
      out = json::parse(answer);
    } catch (const std::exception&) {
      json error = json::object();
      error["code"] = "bad_request";
      error["message"] = "the events are not JSON";
      out = json::object();
      out["error"] = error;
      send_json(res, out, 400);
      return;
    }
    send_json(res, out, out.value("failed", 0) > 0 ? 409 : 200);
  });

  // The port: the loopback, a free one.
  const int port = server.bind_to_any_port("127.0.0.1");
  if (port <= 0) {
    if (err) *err = "cannot listen on the loopback";
    impl_->desktop.stop();
    return false;
  }
  port_ = port;
  impl_->server_thread = std::thread([this]() { impl_->server.listen_after_bind(); });
  running_ = true;
  capture_thread_ = std::thread([this]() { capture_loop(); });
  return true;
}

/// Put the events of a body into this machine's input and say what
/// happened. The body is the JSON the other side sends
/// ({"events": [...]}), the answer is the same JSON the HTTP interface
/// returns.
std::string DesktopService::apply_input(const std::string& body) {
  json parsed;
  try {
    parsed = json::parse(body);
  } catch (const std::exception& e) {
    json error = json::object();
    error["code"] = "bad_request";
    error["message"] = std::string("not JSON: ") + e.what();
    json out = json::object();
    out["error"] = error;
    return out.dump();
  }
  int applied = 0;
  int failed = 0;
  int last_x = 0;
  int last_y = 0;
  bool moved = false;
  std::string why;
  if (parsed.contains("events") && parsed["events"].is_array()) {
    for (const json& ev : parsed["events"]) {
      if (!ev.is_object()) continue;
      const std::string type = ev.value("t", std::string());
      bool ok = true;
      if (type == "move") {
        last_x = ev.value("x", 0);
        last_y = ev.value("y", 0);
        moved = true;
        ok = impl_->desktop.move_mouse(last_x, last_y, &why);
      } else if (type == "down" || type == "up") {
        const int button = ev.value("b", 0);
        ok = impl_->desktop.mouse_button(button, type == "down", &why);
        if (ok && ev.contains("x") && ev.contains("y")) {
          ok = impl_->desktop.move_mouse(ev.value("x", 0), ev.value("y", 0), &why);
        }
      } else if (type == "wheel") {
        ok = impl_->desktop.wheel(ev.value("d", 0), &why);
      } else if (type == "key") {
        const bool down = ev.value("down", true);
        const int vk = ev.value("vk", 0);
        const std::string text = ev.value("text", std::string());
        ok = impl_->desktop.key(vk, text, down, &why);
      } else if (type == "text") {
        // A whole text at once: what the operator typed in their own
        // input method (Chinese) goes in as a text, not as keys.
        const std::string text = ev.value("text", std::string());
        ok = impl_->desktop.type_text(text, &why);
      } else if (type == "ime") {
        // Switch the input method of this machine on or off.
        const bool active = ev.value("active", true);
        ok = impl_->desktop.ime_set(active, &why);
      } else {
        continue;
      }
      if (ok) {
        applied++;
      } else {
        failed++;
      }
    }
  }
  json out = json::object();
  out["ok"] = failed == 0;
  out["applied"] = applied;
  out["failed"] = failed;
  if (moved) {
    // Where the mouse ended up (the screen's own coordinates ✓).
    out["x"] = last_x;
    out["y"] = last_y;
  }
  if (failed > 0) out["error"] = why;
  return out.dump();
}

void DesktopService::Impl::report_status() {
  StatusSink sink;
  bool locked = false;
  std::string note;
  {
    std::lock_guard<std::mutex> lock(mu);
    sink = status_sink;
    locked = this->locked;
    note = this->note;
  }
  if (sink) sink(locked, note);
}

void DesktopService::set_picture_sink(PictureSink sink) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->sink = std::move(sink);
}

void DesktopService::request_keyframe() {
  // The next picture that goes into the encoder is a key frame, whatever
  // the key frame interval says. The capture loop picks it up (it may be
  // asleep at the moment: the flag waits for it).
  impl_->want_key.store(true);
}

void DesktopService::set_capture_enabled(bool enabled) {
  impl_->capture_enabled.store(enabled);
}

void DesktopService::set_status_sink(StatusSink sink) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->status_sink = std::move(sink);
}

void DesktopService::set_input_handler(InputHandler handler) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->input_handler = std::move(handler);
}

void DesktopService::capture_loop() {
  int interval = static_cast<int>(1000.0 / (impl_->fps > 0.0 ? impl_->fps : 2.0));
  if (interval < 1) interval = 1;
  while (!impl_->stopping.load()) {
    // With no control side connected there is nobody to show the picture
    // to: do not grab the screen and, above all, do not run H.264 on it.
    if (!impl_->capture_enabled.load()) {
      if (impl_->encoder.running()) impl_->encoder.stop();
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    const int64_t started = now_ms();
    ScreenFrame frame;
    std::string why;
    if (impl_->desktop.grab(&frame, &why)) {
      // The screen is there: the machine is awake and not locked.
      bool was_locked = false;
      {
        // The state is also read by the HTTP interface, so it is written
        // under the lock (a std::string that is being replaced while
        // somebody reads it is a crash waiting to happen).
        std::lock_guard<std::mutex> lock(impl_->mu);
        was_locked = impl_->locked;
        impl_->locked = false;
        impl_->note.clear();
      }
      // The other side is told only when the state changes.
      if (was_locked) impl_->report_status();
      // The picture that was just made is handed to the tunnel (the
      // screen channel). The sink is called outside the lock: it writes
      // to the channel, and that must not hold up the next picture.
      //
      // Nothing comes out of the encoder when the screen stands still:
      // then nothing is encoded and nothing is sent.
      ScreenPicture picture;
      ScreenGeometry geometry;
      geometry.frame_width = frame.width;
      geometry.frame_height = frame.height;
      geometry.screen_width = impl_->desktop.screen_width();
      geometry.screen_height = impl_->desktop.screen_height();
      geometry.screen_x = impl_->desktop.screen_x();
      geometry.screen_y = impl_->desktop.screen_y();
      // The input method of this machine: the viewer has to tell the
      // operator that it is on, because it would translate what they
      // type (and they may want to switch it off from there).
      {
        const ImeInfo ime = impl_->desktop.ime();
        geometry.ime_kind = ime.kind;
        geometry.ime_active = ime.active;
      }
      if (impl_->capture(frame, &picture, &geometry, &why)) {
        PictureSink sink;
        {
          std::lock_guard<std::mutex> lock(impl_->mu);
          sink = impl_->sink;
        }
        if (sink) {
          std::vector<ScreenPicture> pictures;
          pictures.push_back(picture);
          sink(pictures, geometry);
        }
      }
    } else {
      // No picture. The usual reason is that the session is locked: the
      // viewer has to be told, otherwise it just sees a picture that
      // never changes and no explanation.
      const bool locked = impl_->desktop.session_locked();
      // The backend says why (it knows what it saw); when it has nothing
      // to say, the reason of the failed grab is used, and if even that is
      // empty, a plain sentence.
      std::string note = locked ? impl_->desktop.unavailable_reason() : why;
      if (note.empty() && locked) {
        note = "this machine's screen is not available (locked)";
      }
      if (note.empty()) note = "cannot take a picture of the screen";
      bool changed = false;
      {
        std::lock_guard<std::mutex> lock(impl_->mu);
        changed = (locked != impl_->locked || note != impl_->note);
        impl_->locked = locked;
        impl_->note = note;
      }
      if (changed) impl_->report_status();
    }
    // Sleep the rest of the interval (a picture that takes long does not
    // make the next one come sooner).
    const int64_t spent = now_ms() - started;
    if (spent < interval) std::this_thread::sleep_for(std::chrono::milliseconds(interval - spent));
  }
}

void DesktopService::stop() {
  if (!running_ && !capture_thread_.joinable()) return;
  impl_->stopping.store(true);
  if (capture_thread_.joinable()) capture_thread_.join();
  impl_->server.stop();
  if (impl_->server_thread.joinable()) impl_->server_thread.join();
  // The machine may sleep again now that nobody is watching.
  impl_->desktop.stop();
  running_ = false;
}

}  // namespace tea_tunnel
