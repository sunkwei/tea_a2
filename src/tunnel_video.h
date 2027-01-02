// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// tunnel_video.h -- the pictures that travel through the tunnel.
//
// One codec: H.264 through x264 (see tunnel_video.cpp). The browser decodes it
// by itself (WebCodecs).
//
// Everything is pixels in BGRA on the outside (that is what GDI hands out)
// and I420 in the middle (that is what the H.264 encoder takes).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace tea_tunnel {

/// One picture in I420 (the Y plane, then U, then V).
struct YuvFrame {
  int width = 0;
  int height = 0;
  std::vector<uint8_t> data;   // width * height * 3 / 2
};

/// BGRA -> I420 (what the H.264 encoder takes).
void bgra_to_yuv(const uint8_t* bgra, int width, int height, int stride, YuvFrame* out);

/// The H.264 encoder (x264). The bitstream is Annex-B: the NAL units carry
/// their own start codes.
class H264Encoder {
 public:
  H264Encoder();
  ~H264Encoder();
  H264Encoder(const H264Encoder&) = delete;
  H264Encoder& operator=(const H264Encoder&) = delete;

  /// Get ready to encode pictures of this size. `bitrate` is in bits per
  /// second, `fps` the number of pictures a second (2.5 is fine),
  /// `keyint_seconds` how often a key frame comes (0 = every picture is
  /// one).
  bool start(int width, int height, double fps, int bitrate, int keyint_seconds,
             std::string* err);

  /// Encode one picture. The Annex-B bytes are appended to `out`. `is_key`
  /// says whether this picture is a key frame (a decoder that missed one
  /// has to wait for the next one).
  ///
  /// `force_key` asks for a key frame even when the encoder would not
  /// make one: the viewer that just joined cannot decode a delta frame,
  /// so it asks for one and gets it on the next picture.
  ///
  /// `out_pts` is the number of the picture that came out (the encoder
  /// hands a picture back with the next one, so the caller needs to know
  /// which one it was: 0 means nothing came out yet).
  bool encode(const YuvFrame& frame, int64_t timestamp_ms, std::string* out, bool* is_key,
              std::string* err, bool force_key = false, int64_t* out_pts = nullptr);

  void stop();
  bool running() const { return running_; }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  bool running_ = false;
};

}  // namespace tea_tunnel
