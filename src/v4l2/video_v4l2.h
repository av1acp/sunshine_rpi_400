// Sunshine <-> V4L2 hardware H.264 encoder glue (Raspberry Pi 4/400, bcm2835-codec).
// Compiled as part of Sunshine; the generic V4L2 code lives in v4l2_encoder.* and bgra_to_nv12.*.
#pragma once

#include "../platform/common.h"
#include "../video.h"
#include "../video_colorspace.h"
#include "bgra_to_nv12.h"
#include "dmabuf_pool.h"
#include "sps_vui.h"
#include "v4l2_encoder.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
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
    using time_point_t = std::chrono::steady_clock::time_point;

    /// One finished frame, handed to the sink given to encode_frame().
    struct out_packet {
      std::vector<uint8_t> data;
      int64_t frame_nr = 0;
      bool idr = false;
      std::optional<time_point_t> timestamp;  ///< capture timestamp of this frame
    };
    using sink_t = std::function<void(out_packet &&)>;

    /**
     * @brief Open and configure the hardware encoder for the stream.
     * @return Session, or nullptr when the stream/hardware combination is unsupported.
     */
    static std::unique_ptr<v4l2_encode_session_t> create(const config_t &config, const sunshine_colorspace_t &colorspace);

    ~v4l2_encode_session_t() override;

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
     * @brief Submit the converted frame to the hardware. Returns as soon as the frame is queued; the finished
     *        packet is delivered to `sink` from the receiver thread (the hardware pipelines ~2 frames, so waiting
     *        for each packet would cap throughput at ~45 fps @1080p). Only the very first call waits for the
     *        first packet, because Sunshine's encoder probe expects one right after encode().
     */
    bool encode_frame(int64_t frame_nr, std::optional<time_point_t> frame_timestamp, sink_t sink);

  private:
    v4l2_encode_session_t() = default;
    void rx_loop();
    void note_stats_locked();

    struct inflight_t {
      int64_t frame_nr;
      std::optional<time_point_t> timestamp;
      sink_t sink;
      time_point_t submitted;
    };

    v4l2enc::encoder enc_;
    v4l2enc::yuv_coeffs coeffs_ {};
    int width_ = 0;
    int height_ = 0;
    bool firmware_csc_ = false;  ///< true: feed RGBA to the firmware (BT.601 limited), false: NEON -> NV12
    bool force_idr_ = false;
    bool size_error_logged_ = false;
    bool zero_copy_ = false;  ///< frames arrive as CMA dma-bufs and go to the hardware without CPU copies
    std::shared_ptr<v4l2zc::slot_ref> last_ref_;  ///< most recent captured frame (also reused for repeated frames)

    // Colour description written into the SPS VUI (the hardware encoder emits none).
    bool full_range_ = false;
    uint8_t sps_primaries_ = 1, sps_transfer_ = 1, sps_matrix_ = 1;

    // Receiver thread + in-flight frames.
    std::thread rx_;
    std::atomic<bool> stop_ {false};
    std::atomic<bool> failed_ {false};
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<inflight_t> inflight_;
    bool first_packet_ = false;

    // Debug timing statistics (logged every few seconds at debug level), guarded by stat_m_.
    struct stat_t {
      uint64_t frames = 0;
      double cap_wait_sum = 0, cap_wait_max = 0;  ///< capture timestamp -> start of convert()
      double conv_sum = 0, conv_max = 0;  ///< convert() duration
      double enc_sum = 0, enc_max = 0;  ///< submit -> packet from hardware
      uint64_t fence_waits = 0;  ///< frames whose GPU write was still pending at convert()
      double fence_sum = 0, fence_max = 0;  ///< time spent waiting for those
      time_point_t since = std::chrono::steady_clock::now();
    } stat_;
    std::mutex stat_m_;
  };

}  // namespace video
