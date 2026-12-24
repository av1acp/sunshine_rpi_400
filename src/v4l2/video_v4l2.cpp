#include "video_v4l2.h"

#include "../logging.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <string>

using namespace std::literals;

namespace video {

  std::unique_ptr<v4l2_encode_session_t> v4l2_encode_session_t::create(const config_t &config, const sunshine_colorspace_t &colorspace) {
    if (config.videoFormat != 0) {
      BOOST_LOG(error) << "v4l2: only H.264 is supported"sv;
      return nullptr;
    }
    if (config.dynamicRange != 0 || colorspace.bit_depth != 8) {
      BOOST_LOG(error) << "v4l2: 10-bit/HDR is not supported"sv;
      return nullptr;
    }
    if (config.chromaSamplingType != 0) {
      BOOST_LOG(error) << "v4l2: YUV 4:4:4 is not supported"sv;
      return nullptr;
    }
    if (colorspace.colorspace != colorspace_e::rec601 && colorspace.colorspace != colorspace_e::rec709) {
      BOOST_LOG(error) << "v4l2: only Rec. 601 / Rec. 709 SDR are supported"sv;
      return nullptr;
    }
    if (config.width < 32 || config.height < 32 || config.width > 1920 || config.height > 1920 || (config.width & 1) || (config.height & 1)) {
      BOOST_LOG(error) << "v4l2: unsupported resolution "sv << config.width << 'x' << config.height << " (hardware: even sizes, 32..1920)"sv;
      return nullptr;
    }

    std::unique_ptr<v4l2_encode_session_t> s {new v4l2_encode_session_t()};
    s->width_ = config.width;
    s->height_ = config.height;

    // The VideoCore firmware converts RGB->YUV with BT.601 limited range only (measured), so use it
    // (zero CPU colour work) when that is what the client negotiated, otherwise convert with NEON.
    s->firmware_csc_ = colorspace.colorspace == colorspace_e::rec601 && !colorspace.full_range && !std::getenv("SUNSHINE_V4L2_FORCE_NV12");

    // Zero-copy: the Wayland capture renders into CMA dma-bufs which the hardware encoder reads directly.
    // The firmware converts RGB->YUV itself (BT.601 limited), so the stream is declared as such below.
    s->zero_copy_ = v4l2zc::pool::instance().requested();
    if (s->zero_copy_) {
      s->firmware_csc_ = true;
    }

    v4l2enc::config cfg;
    if (const char *dev = std::getenv("SUNSHINE_V4L2_DEVICE")) {
      cfg.device = dev;
    }
    cfg.width = config.width;
    cfg.height = config.height;
    cfg.fps = config.framerate > 0 ? config.framerate : 60;
    cfg.bitrate_kbps = config.bitrate > 0 ? config.bitrate : 10000;

    // Hardware limits (bcm2835-codec, H.264 level 4.2): 522240 macroblocks/s (1080p -> 64 fps) and 25 Mbps.
    // Asking for more makes STREAMON fail, so clamp (frames above this rate are simply not encoded faster).
    {
      const long mbs_per_frame = static_cast<long>((cfg.width + 15) / 16) * ((cfg.height + 15) / 16);
      const int max_fps = static_cast<int>(522240 / mbs_per_frame);
      if (cfg.fps > max_fps) {
        BOOST_LOG(warning) << "v4l2: client asked for "sv << cfg.fps << " fps at "sv << cfg.width << 'x' << cfg.height
                           << "; the hardware encoder supports at most "sv << max_fps << " fps - use a lower frame rate in the client"sv;
        cfg.fps = max_fps;
      }
      if (cfg.bitrate_kbps > 25000) {
        BOOST_LOG(warning) << "v4l2: client asked for "sv << cfg.bitrate_kbps << " kbps; the hardware encoder supports at most 25000 kbps"sv;
        cfg.bitrate_kbps = 25000;
      }
    }
    cfg.gop = 100000;  // effectively infinite; IDR frames are requested on demand
    cfg.in_fmt = s->firmware_csc_ ? v4l2enc::input_format::rgba32 : v4l2enc::input_format::nv12;
    cfg.dmabuf_external = s->zero_copy_;

    std::string err;
    if (!s->enc_.open(cfg, err)) {
      BOOST_LOG(error) << "v4l2: cannot open hardware encoder: "sv << err;
      return nullptr;
    }

    s->full_range_ = colorspace.full_range;
    if (s->zero_copy_) {
      s->full_range_ = false;
      s->sps_primaries_ = s->sps_transfer_ = s->sps_matrix_ = 6;  // what the firmware really produced: BT.601 limited
    } else if (colorspace.colorspace == colorspace_e::rec601) {
      s->sps_primaries_ = s->sps_transfer_ = s->sps_matrix_ = 6;  // SMPTE 170M
    } else {
      s->sps_primaries_ = s->sps_transfer_ = s->sps_matrix_ = 1;  // BT.709
    }

    s->coeffs_ = v4l2enc::coeffs_for(
      colorspace.colorspace == colorspace_e::rec601 ? v4l2enc::yuv_matrix::bt601 : v4l2enc::yuv_matrix::bt709,
      colorspace.full_range ? v4l2enc::yuv_range::full : v4l2enc::yuv_range::limited
    );

    if (s->zero_copy_) {
      const auto &layout = s->enc_.layout();
      std::string perr;
      if (!v4l2zc::pool::instance().configure(config.width, config.height, layout.stride, layout.size, 8, perr)) {
        BOOST_LOG(error) << "v4l2: zero-copy buffer pool: "sv << perr;
        return nullptr;
      }
    }

    s->rx_ = std::thread([raw = s.get()] {
      raw->rx_loop();
    });

    BOOST_LOG(info) << "v4l2: using "sv << s->enc_.device_path() << ", "sv << (s->zero_copy_ ? "ZERO-COPY dma-buf, firmware RGB->YUV (BT.601)"sv : (s->firmware_csc_ ? "firmware RGB->YUV (BT.601)"sv : "NEON RGB->NV12"sv))
                    << ", "sv << cfg.width << 'x' << cfg.height << '@' << cfg.fps << ", "sv << cfg.bitrate_kbps << " kbps"sv;
    return s;
  }

  namespace {
    using clk = std::chrono::steady_clock;
    inline double ms_between(clk::time_point a, clk::time_point b) {
      return std::chrono::duration<double, std::milli>(b - a).count();
    }
    inline double round1(double v) {
      return static_cast<int>(v * 10 + 0.5) / 10.0;
    }
  }  // namespace

  v4l2_encode_session_t::~v4l2_encode_session_t() {
    stop_ = true;
    cv_.notify_all();
    if (rx_.joinable()) {
      rx_.join();
    }
    enc_.close();
  }

  void v4l2_encode_session_t::note_stats_locked() {
    auto now = clk::now();
    double secs = std::chrono::duration<double>(now - stat_.since).count();
    if (secs < 5.0 || stat_.frames == 0) {
      return;
    }
    const double n = static_cast<double>(stat_.frames);
    BOOST_LOG(debug) << "v4l2 stats: "sv << stat_.frames << " frames, "sv << static_cast<int>(n / secs + 0.5) << " fps | capture->convert wait avg/max "sv
                     << round1(stat_.cap_wait_sum / n) << '/' << round1(stat_.cap_wait_max) << " ms | convert "sv
                     << round1(stat_.conv_sum / n) << '/' << round1(stat_.conv_max) << " ms | encode (submit->packet) "sv
                     << round1(stat_.enc_sum / n) << '/' << round1(stat_.enc_max) << " ms | GPU fence pending "sv << stat_.fence_waits << " frames, wait avg/max "sv
                     << round1(stat_.fence_waits ? stat_.fence_sum / stat_.fence_waits : 0.0) << '/' << round1(stat_.fence_max) << " ms"sv;
    stat_ = stat_t {};
  }

  int v4l2_encode_session_t::convert(platf::img_t &img) {
    const auto t_start = clk::now();
    if (failed_) {
      return -1;
    }

    if (zero_copy_) {
      auto *z = dynamic_cast<v4l2zc::dmabuf_img_t *>(&img);
      if (!z) {
        if (!size_error_logged_) {
          size_error_logged_ = true;
          BOOST_LOG(error) << "v4l2: zero-copy session received a CPU image (capture is not in zero-copy mode)"sv;
        }
        return -1;
      }
      if (z->ref) {
        last_ref_ = std::move(z->ref);  // new frame; the image goes back to the pool without pinning the slot

        // The compositor reports "ready" once the GPU copy is submitted, not necessarily finished, and the
        // V4L2 firmware ignores implicit fences. POLLIN on a dma-buf waits for its pending GPU writes;
        // without this the encoder can read a half-written frame (tearing).
        pollfd pfd {last_ref_->fd(), POLLIN, 0};
        if (::poll(&pfd, 1, 0) == 0) {
          const auto w0 = clk::now();
          if (::poll(&pfd, 1, 100) <= 0) {
            BOOST_LOG(warning) << "v4l2: zero-copy: GPU fence wait timed out"sv;
          }
          const double fw = ms_between(w0, clk::now());
          std::lock_guard<std::mutex> flk(stat_m_);
          ++stat_.fence_waits;
          stat_.fence_sum += fw;
          stat_.fence_max = std::max(stat_.fence_max, fw);
        }
      } else if (!last_ref_) {
        last_ref_ = v4l2zc::pool::instance().acquire(1000);  // encoder probe: no real frame yet, content is irrelevant
      }
      if (!last_ref_) {
        BOOST_LOG(error) << "v4l2: no zero-copy frame buffer available"sv;
        return -1;
      }
      std::string zerr;
      if (!enc_.acquire_slot(1000, zerr)) {
        BOOST_LOG(error) << "v4l2: no free input slot: "sv << zerr;
        return -1;
      }
      std::lock_guard<std::mutex> lk(stat_m_);
      if (img.frame_timestamp) {
        double w = ms_between(*img.frame_timestamp, t_start);
        stat_.cap_wait_sum += w;
        stat_.cap_wait_max = std::max(stat_.cap_wait_max, w);
      }
      return 0;
    }

    if (img.width != width_ || img.height != height_ || img.pixel_pitch != 4 || !img.data) {
      if (!size_error_logged_) {
        size_error_logged_ = true;
        BOOST_LOG(error) << "v4l2: captured frame is "sv << img.width << 'x' << img.height << " (pitch "sv << img.pixel_pitch
                         << ") but the stream is "sv << width_ << 'x' << height_
                         << "; scaling is not implemented yet - use the display's native resolution in the client"sv;
      }
      return -1;
    }

    std::string err;
    uint8_t *dst = enc_.acquire_input(1000, err);
    if (!dst) {
      BOOST_LOG(error) << "v4l2: no free input buffer: "sv << err;
      return -1;
    }

    const auto &layout = enc_.layout();
    if (firmware_csc_) {
      const size_t row_bytes = static_cast<size_t>(width_) * 4;
      for (int y = 0; y < height_; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * layout.stride, img.data + static_cast<size_t>(y) * img.row_pitch, row_bytes);
      }
    } else {
      v4l2enc::bgra_to_nv12(img.data, static_cast<size_t>(img.row_pitch), dst, layout.stride, static_cast<int>(layout.y_rows), width_, height_, coeffs_);
    }

    double conv = ms_between(t_start, clk::now());
    std::lock_guard<std::mutex> lk(stat_m_);
    if (img.frame_timestamp) {
      double w = ms_between(*img.frame_timestamp, t_start);
      stat_.cap_wait_sum += w;
      stat_.cap_wait_max = std::max(stat_.cap_wait_max, w);
    }
    stat_.conv_sum += conv;
    stat_.conv_max = std::max(stat_.conv_max, conv);
    return 0;
  }

  bool v4l2_encode_session_t::encode_frame(int64_t frame_nr, std::optional<time_point_t> frame_timestamp, sink_t sink) {
    if (failed_) {
      return false;
    }
    std::string err;
    if (zero_copy_) {
      if (!last_ref_ || !enc_.acquire_slot(1000, err)) {
        BOOST_LOG(error) << "v4l2: zero-copy: nothing to encode / no input slot: "sv << err;
        return false;
      }
    } else if (!enc_.acquire_input(1000, err)) {
      // Returns the buffer filled by convert(), or a fresh one if convert() was not called since the last submit.
      BOOST_LOG(error) << "v4l2: acquire input failed: "sv << err;
      return false;
    }
    if (force_idr_) {
      enc_.request_idr();
      force_idr_ = false;
    }
    {
      // Register before submitting so the receiver thread can always find the frame.
      std::lock_guard<std::mutex> lk(m_);
      inflight_.push_back({frame_nr, frame_timestamp, std::move(sink), clk::now()});
    }
    bool submitted = zero_copy_ ?
                       enc_.submit_fd(last_ref_->fd(), enc_.layout().size, static_cast<uint64_t>(frame_nr), [ref = last_ref_] {}, err) :
                       enc_.submit(enc_.layout().size, static_cast<uint64_t>(frame_nr), err);
    if (!submitted) {
      BOOST_LOG(error) << "v4l2: submit failed: "sv << err;
      std::lock_guard<std::mutex> lk(m_);
      inflight_.pop_back();
      return false;
    }

    // Startup: Sunshine's probe needs the first packet to exist when encode() returns.
    std::unique_lock<std::mutex> lk(m_);
    if (!first_packet_) {
      if (!cv_.wait_for(lk, std::chrono::milliseconds(1500), [&] {
            return first_packet_ || failed_ || stop_;
          })) {
        BOOST_LOG(error) << "v4l2: no packet from hardware encoder within 1.5 s"sv;
        return false;
      }
    }
    return !failed_;
  }

  void v4l2_encode_session_t::rx_loop() {
    while (!stop_) {
      v4l2enc::packet pkt;
      std::string err;
      auto r = enc_.receive(pkt, 20, err);
      if (r == v4l2enc::encoder::rx::timeout) {
        continue;
      }
      if (r == v4l2enc::encoder::rx::error) {
        if (!stop_) {
          BOOST_LOG(error) << "v4l2: receive failed: "sv << err;
        }
        failed_ = true;
        cv_.notify_all();
        return;
      }

      const auto now = clk::now();
      std::optional<inflight_t> f;
      {
        std::lock_guard<std::mutex> lk(m_);
        for (auto it = inflight_.begin(); it != inflight_.end(); ++it) {
          if (static_cast<uint64_t>(it->frame_nr) == pkt.pts_us) {
            f = std::move(*it);
            inflight_.erase(it);
            break;
          }
        }
      }
      if (!f) {
        continue;  // packet for a frame we no longer track (e.g. after a failed submit)
      }

      out_packet out;
      out.data = std::move(pkt.data);
      out.frame_nr = f->frame_nr;
      out.idr = pkt.keyframe;
      out.timestamp = f->timestamp;
      if (out.idr) {
        // Add the colour description clients need (the firmware writes none) to every SPS we send.
        v4l2enc::set_sps_colour(out.data, full_range_, sps_primaries_, sps_transfer_, sps_matrix_);
      }
      {
        double e = ms_between(f->submitted, now);
        std::lock_guard<std::mutex> lk(stat_m_);
        stat_.enc_sum += e;
        stat_.enc_max = std::max(stat_.enc_max, e);
        ++stat_.frames;
        note_stats_locked();
      }
      if (f->sink) {
        f->sink(std::move(out));
      }
      {
        std::lock_guard<std::mutex> lk(m_);
        first_packet_ = true;
      }
      cv_.notify_all();
    }
  }

}  // namespace video
