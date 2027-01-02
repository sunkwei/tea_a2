// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_video.cpp -- the pictures that travel through the tunnel.
//
// H.264 through **x264** (3rd/x264/), the encoder on every platform, so the
// picture looks the same on Windows and on Linux. Every picture is its own
// key frame: the tunnel carries them one by one.
//
// There is no second codec. A JPEG path and a Media Foundation decoder used to
// live here as a way out for a browser that cannot decode H.264, but nothing
// ever selected them - the control side always says `X-Codec: h264` and the
// viewer only feeds its WebCodecs decoder - so they are gone.
#include "tunnel_video.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdint.h>

#include "x264.h"

namespace tea_tunnel {

namespace {

inline uint8_t clamp_u8(int v) { return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v)); }

}  // namespace

// ---------------------------------------------------------------------------
// The colours
// ---------------------------------------------------------------------------
void bgra_to_yuv(const uint8_t* bgra, int width, int height, int stride, YuvFrame* out) {
  if (bgra == nullptr || width <= 0 || height <= 0) return;
  out->width = width;
  out->height = height;
  const std::size_t y_size = static_cast<std::size_t>(width) * height;
  out->data.assign(y_size + y_size / 2, 0);
  uint8_t* y = out->data.data();
  uint8_t* u = y + y_size;
  uint8_t* v = u + y_size / 4;
  const int cw = (width + 1) / 2;
  for (int j = 0; j < height; j++) {
    const uint8_t* row = bgra + static_cast<std::size_t>(j) * stride;
    for (int i = 0; i < width; i++) {
      const int b = row[i * 4 + 0];
      const int g = row[i * 4 + 1];
      const int r = row[i * 4 + 2];
      // BT.709, the whole range: that is what a screen is, and what the
      // H.264 encoder wants. The U and the V need the +128 (without it
      // the colours come out wrong - a green screen).
      y[static_cast<std::size_t>(j) * width + i] = clamp_u8((54 * r + 183 * g + 19 * b + 128) >> 8);
      if ((j % 2) == 0 && (i % 2) == 0) {
        const std::size_t at = static_cast<std::size_t>(j / 2) * cw + i / 2;
        u[at] = clamp_u8(((-29 * r - 99 * g + 128 * b + 128) >> 8) + 128);
        v[at] = clamp_u8(((128 * r - 116 * g - 12 * b + 128) >> 8) + 128);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// The H.264 path (x264)
// ---------------------------------------------------------------------------
// x264 is GPL-2.0-or-later and the project as a whole is GPL-3.0-or-later
// (see the LICENSE at the root). It is the encoder on every platform, not
// just Windows: one picture of a 2560x1440 screen is about 200 KB as a JPEG
// and about 30 KB as H.264.
//
// Every picture is its own key frame (i_keyint_max = 1): the tunnel carries
// the pictures one by one, and a picture that leans on the one before it
// would arrive without it. The price is a bigger stream than a real video
// would be -- and it is still far smaller than the JPEG.
struct H264Encoder::Impl {
  x264_t* encoder = nullptr;
  int width = 0;
  int height = 0;
  int64_t frames = 0;
};

H264Encoder::H264Encoder() : impl_(new Impl()) {}
H264Encoder::~H264Encoder() { stop(); }

bool H264Encoder::start(int width, int height, double fps, int bitrate, int keyint_seconds,
                         std::string* err) {
  if (impl_->encoder != nullptr) return true;
  if (width <= 0 || height <= 0 || (width % 2) != 0 || (height % 2) != 0) {
    if (err) *err = "the H.264 encoder wants even width and height";
    return false;
  }
  x264_param_t param;
  x264_param_default_preset(&param, "veryfast", nullptr);
  param.i_csp = X264_CSP_I420;
  // BT.709, the whole range: the picture comes from a screen (sRGB), and
  // that is how it is converted. x264 would otherwise guess from the size
  // (and guess wrong for a small window). The VUI tells the decoder how
  // to read the colours - without it the picture comes out too dark.
  param.vui.i_colmatrix = 1;   // BT.709
  param.vui.i_colorprim = 1;   // BT.709
  param.vui.i_transfer = 1;    // BT.709
  param.vui.b_fullrange = 1;   // the whole range, not the narrow one
  param.i_width = width;
  param.i_height = height;
  // The frame rate as a fraction: 2.5 becomes 5/2 ✓.
  int fps_num = static_cast<int>(std::lround((fps > 0.0 ? fps : 2.0) * 1000.0));
  int fps_den = 1000;
  while (fps_num % 2 == 0 && fps_den % 2 == 0) { fps_num /= 2; fps_den /= 2; }
  while (fps_num % 5 == 0 && fps_den % 5 == 0) { fps_num /= 5; fps_den /= 5; }
  param.i_fps_num = fps_num;
  param.i_fps_den = fps_den;
  param.i_timebase_num = 1;
  param.i_timebase_den = 1000;   // the timestamps are milliseconds
  // x264 wants the bitrate in kilobits per second.
  const int kbps = bitrate > 0 ? bitrate / 1000 : 2000;
  // The rate control has to be told to aim for that bitrate. x264's
  // default is CRF (constant quality), where the bitrate is ignored and
  // only the VBV ceiling below has a say - so the stream rides that
  // ceiling instead of the bitrate that was asked for. (x264's own
  // command line switches to ABR together with the bitrate; we set the
  // fields ourselves, so we have to switch too.)
  param.rc.i_rc_method = X264_RC_ABR;
  param.rc.i_bitrate = kbps;
  // The rate control: the average is the bitrate above, but a key frame
  // is allowed to be bigger than one second's worth of it, and the
  // encoder may save up a few seconds of budget to pay for it.
  //
  // With a one-second buffer the key frame was cut to pieces (the
  // encoder had to fit it into the budget of a single second), and the
  // picture right after it was bad as well because the budget was gone.
  // A bigger buffer costs nothing (it is a number in the rate control,
  // not memory) and buys both: the key frame is as good as it should be,
  // and the frames after it are not starved.
  param.rc.i_vbv_max_bitrate = kbps * 3 / 2;
  param.rc.i_vbv_buffer_size = kbps * 5;
  // No looking ahead: the picture has to be out right now, and waiting for
  // the next one would add a frame of delay to the mouse.
  param.rc.i_lookahead = 0;
  param.i_sync_lookahead = 0;
  // Scene cut detection needs a look ahead: it compares the picture with
  // the ones after it to see whether the screen jumped. Without a look
  // ahead there is nothing to compare with, and the test says "yes, it
  // jumped" every single time.
  //
  // That is not a small mistake: every picture became a key frame, so
  // half of the traffic was key frames (a key frame is four times the
  // size of a delta frame) and the key frame interval below was ignored
  // completely. With the detection off, key frames come only where they
  // are asked for: at the start, when the interval is up, and when the
  // viewer asks for one.
  param.i_scenecut_threshold = 0;
  // No B frames: they come out in a different order than they went in
  // (the viewer would get the pictures shuffled) and they hold the
  // pictures back for four frames (the mouse would feel that). Without
  // them the encoder hands the picture back with the next one, which is
  // the one frame of delay that is acceptable here.
  param.i_bframe = 0;
  param.i_bframe_adaptive = X264_B_ADAPT_NONE;
  param.i_bframe_pyramid = X264_B_PYRAMID_NONE;
  // The key frames: one every `keyint_seconds` seconds (0 = every
  // picture is one, which is what the tunnel needs when it cannot keep
  // the order of the pictures).
  //
  // x264 counts this in pictures, and the tunnel only hands it the
  // pictures that changed, so this is a ceiling and not a promise: the
  // caller (the desktop service) also asks for a key frame when too much
  // time has passed, so the interval is really about seconds.
  const int seconds = keyint_seconds > 0 ? keyint_seconds : 1;
  param.i_keyint_max = static_cast<int>(std::lround((fps > 0.0 ? fps : 2.0) * seconds));
  if (param.i_keyint_max < 1) param.i_keyint_max = 1;
  // The smallest distance between two key frames: one picture. With the
  // scene cut detection off this only says "a key frame may follow a
  // key frame right away" (which is what happens when the viewer asks
  // for one).
  param.i_keyint_min = 1;
  param.b_repeat_headers = 1;
  param.b_annexb = 1;            // the NAL units carry their own start codes
  param.i_threads = 1;           // the pictures come one at a time
  x264_t* encoder = x264_encoder_open(&param);
  if (encoder == nullptr) {
    if (err) *err = "x264 would not start";
    return false;
  }
  impl_->encoder = encoder;
  impl_->width = width;
  impl_->height = height;
  impl_->frames = 0;
  running_ = true;
  return true;
}

bool H264Encoder::encode(const YuvFrame& frame, int64_t timestamp_ms, std::string* out,
                          bool* is_key, std::string* err, bool force_key, int64_t* out_pts) {
  if (is_key != nullptr) *is_key = false;
  if (out_pts != nullptr) *out_pts = 0;
  if (impl_->encoder == nullptr) {
    if (err) *err = "the H.264 encoder is not running";
    return false;
  }
  if (frame.width != impl_->width || frame.height != impl_->height) {
    if (err) *err = "the picture is not the size the encoder was started with";
    return false;
  }
  const std::size_t luma = static_cast<std::size_t>(frame.width) * frame.height;
  const std::size_t chroma = luma / 4;
  if (frame.data.size() < luma + chroma * 2) {
    if (err) *err = "the picture is too small";
    return false;
  }
  x264_picture_t in;
  x264_picture_init(&in);
  in.img.i_csp = X264_CSP_I420;
  in.img.i_plane = 3;
  in.img.plane[0] = const_cast<uint8_t*>(frame.data.data());
  in.img.plane[1] = const_cast<uint8_t*>(frame.data.data() + luma);
  in.img.plane[2] = const_cast<uint8_t*>(frame.data.data() + luma + chroma);
  in.img.i_stride[0] = frame.width;
  in.img.i_stride[1] = frame.width / 2;
  in.img.i_stride[2] = frame.width / 2;
  in.i_pts = timestamp_ms;
  // A key frame on demand: the viewer that just joined has no picture to
  // start from, so it asks for one. x264 writes it as an IDR, and the
  // frames after it are deltas of it as usual.
  //
  // Note that x264 hands the picture back one call later (the output of
  // the picture that went in before), so the key frame comes out with the
  // next picture. That is fine: it is one frame later, not one second.
  in.i_type = force_key ? X264_TYPE_IDR : X264_TYPE_AUTO;

  x264_picture_t encoded;
  x264_picture_init(&encoded);
  x264_nal_t* nals = nullptr;
  int count = 0;
  const int size =
      x264_encoder_encode(impl_->encoder, &nals, &count, &in, &encoded);
  if (size < 0) {
    if (err) *err = "x264 refused the picture";
    return false;
  }
  if (size == 0 || nals == nullptr) {
    // Nothing came out yet: the encoder holds the picture back until the
    // rate control has settled (that is the first picture). The next one
    // brings it.
    return true;
  }
  // The bytes are Annex-B: the NAL units carry their own start codes.
  //
  // Every NAL unit is copied with the length it says it has, so the copy
  // cannot run past the end of a unit even when there are several of them
  // (a key frame has the SPS, the PPS and the picture itself).
  for (int i = 0; i < count; i++) {
    if (nals[i].p_payload == nullptr || nals[i].i_payload <= 0) continue;
    out->append(reinterpret_cast<const char*>(nals[i].p_payload),
                static_cast<std::size_t>(nals[i].i_payload));
  }
  if (is_key != nullptr) *is_key = encoded.b_keyframe != 0;
  // The number of the picture that came out. The encoder hands a picture
  // back with the next one, so the caller has to know which picture these
  // bytes are (it is the one it fed one call ago).
  if (out_pts != nullptr) *out_pts = encoded.i_pts;
  impl_->frames++;
  return true;
}

void H264Encoder::stop() {
  if (impl_ && impl_->encoder != nullptr) {
    x264_encoder_close(impl_->encoder);
    impl_->encoder = nullptr;
  }
  running_ = false;
}

}  // namespace tea_tunnel
