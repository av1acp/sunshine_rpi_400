// Sunshine <-> V4L2 hardware H.264 encoder glue (Raspberry Pi 4/400, bcm2835-codec).
// Compiled as part of Sunshine; the generic V4L2 code lives in v4l2_encoder.* and bgra_to_nv12.*.
#pragma once

#include "../platform/common.h"
#include "../video.h"
#include "../video_colorspace.h"
#include "bgra_to_nv12.h"
#include "sps_vui.h"
#include "v4l2_encoder.h"

#include <chrono>
#include <memory>
#include <vector>

namespace video {

  /**
   * @brief Platform formats for the V4L2 encoder: CPU (system-memory) frames, 8-bit 4:2:0 only.
   */
  struct encoder_platform_formats_v4l2: encoder_platform_formats_t {
    encoder_platform_formats_v4l2() {
      dev_type = platf::mem_type_e::system;
      pix_fmt_8bit = platf::pix_fmt_e::nv12;
      pix_fmt_10bit = platf::pix_fmt_e::p010;
      pix_fmt_yuv444_8bit = platf::pix_fmt_e::ayuv;
      pix_fmt_yuv444_10bit = platf::pix_fmt_e::yuv444p16;
    }
  };

  /**
   * @brief Marker device carrying the negotiated colorspace. Real conversion happens in the session
   *        because it must write straight into the V4L2 input buffer.
   */
  struct v4l2_encode_device_t: platf::encode_device_t {
    int convert(platf::img_t &) override {
      return 0;
    }
  };

  /**
   * @brief Encode session backed by /dev/video11-style V4L2 M2M hardware (H.264 only).
   */
  class v4l2_encode_session_t: public encode_session_t {
  public:
    /**
     * @brief Open and configure the hardware encoder for the stream.
     * @return Session, or nullptr when the stream/hardware combination is unsupported.
     */
    static std::unique_ptr<v4l2_encode_session_t> create(const config_t &config, const sunshine_colorspace_t &colorspace);

    int convert(platf::img_t &img) override;

    void request_idr_frame() override {
      force_idr_ = true;
    }

    void request_normal_frame() override {
      force_idr_ = false;
    }

    // The hardware cannot invalidate reference frames; fall back to a fresh IDR.
    void invalidate_ref_frames(int64_t, int64_t) override {
      force_idr_ = true;
    }

    /**
     * @brief Submit the converted frame and wait for its encoded packet.
     */
    bool encode_frame(int64_t frame_nr, std::vector<uint8_t> &data, bool &idr);

  private:
    v4l2_encode_session_t() = default;

    v4l2enc::encoder enc_;
    v4l2enc::yuv_coeffs coeffs_ {};
    int width_ = 0;
    int height_ = 0;
    bool firmware_csc_ = false;  ///< true: feed RGBA to the firmware (BT.601 limited), false: NEON -> NV12
    bool force_idr_ = false;
    bool size_error_logged_ = false;

    // Colour description written into the SPS VUI (the hardware encoder emits none).
    bool full_range_ = false;
    uint8_t sps_primaries_ = 1, sps_transfer_ = 1, sps_matrix_ = 1;

    // Debug timing statistics (logged every few seconds at debug level).
    struct stat_t {
      uint64_t frames = 0;
      double cap_wait_sum = 0, cap_wait_max = 0;  ///< capture timestamp -> start of convert()
      double conv_sum = 0, conv_max = 0;  ///< convert() duration
      double enc_sum = 0, enc_max = 0;  ///< submit -> packet from hardware
      std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    } stat_;
    void note_stats();
  };

}  // namespace video
