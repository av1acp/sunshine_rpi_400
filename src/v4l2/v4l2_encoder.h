// Minimal direct V4L2 M2M H.264 encoder (bcm2835-codec on Raspberry Pi 4/400).
// Standalone: no Sunshine/FFmpeg dependencies, so it can be tested with tools/v4l2enc_test.cpp
// and later dropped into Sunshine unchanged.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace v4l2enc {

  enum class input_format {
    nv12,  ///< Y plane then interleaved UV (firmware path, no colour conversion)
    bgr4,  ///< 32-bit BGRA/BGRX (matches Sunshine img_t, firmware converts)
    bgr3,  ///< 24-bit BGR
    rgba32,  ///< 'AB24' V4L2_PIX_FMT_RGBA32 (testing which byte order the firmware really expects)
  };

  struct config {
    std::string device;  ///< empty = auto-detect an M2M node that can output H.264
    int width = 1280;
    int height = 720;
    int fps = 60;
    int bitrate_kbps = 10000;
    int gop = 60000;  ///< clamped to the driver maximum; IDR is normally requested on demand
    input_format in_fmt = input_format::nv12;
    int num_input_buffers = 4;
    int num_output_buffers = 4;
    int h264_profile = -1;  ///< V4L2_MPEG_VIDEO_H264_PROFILE_*; -1 = High
    int h264_level = -1;  ///< V4L2_MPEG_VIDEO_H264_LEVEL_*; -1 = 4.0
    int qp_min = -1;  ///< -1 = leave driver default
    int qp_max = -1;
    bool dmabuf_external = false;  ///< input buffers are imported per frame (submit_fd); the caller owns the memory
    bool dmabuf_input = false;  ///< allocate input buffers from a CMA dma-heap and queue them as V4L2_MEMORY_DMABUF
    std::string dma_heap;  ///< heap node for dmabuf_input; empty = try vidbuf_cached, then linux,cma
    std::set<std::string> skip;  ///< debugging: fps,colorspace,gop,repseq,profile,level,bitrate,mode,capsize
    int fps_queue = 0;  ///< debugging: S_PARM target 0=OUTPUT 1=CAPTURE 2=both
    bool cap_first = false;  ///< debugging: STREAMON(CAPTURE) before STREAMON(OUTPUT)
  };

  /// Memory layout of one input buffer as accepted by the driver (read after open()).
  struct input_layout {
    uint32_t stride = 0;  ///< bytes per row of the first plane
    uint32_t y_rows = 0;  ///< NV12: rows occupied by Y (UV starts at stride * y_rows); others: image height
    uint32_t size = 0;  ///< driver sizeimage in bytes
  };

  struct packet {
    std::vector<uint8_t> data;
    bool keyframe = false;
    uint64_t pts_us = 0;
  };

  class encoder {
  public:
    encoder() = default;
    ~encoder();
    encoder(const encoder &) = delete;
    encoder &operator=(const encoder &) = delete;

    /// Open + configure + STREAMON. On failure returns false and fills err.
    bool open(const config &cfg, std::string &err);
    void close();
    bool is_open() const {
      return fd_ >= 0;
    }

    /// dmabuf_input mode: fd of input buffer i (for exporting to a producer such as a compositor/GPU).
    int input_fd(size_t i) const {
      return i < in_fds_.size() ? in_fds_[i] : -1;
    }
    size_t input_count() const {
      return in_bufs_.size();
    }
    const std::string &device_path() const {
      return dev_path_;
    }
    const input_layout &layout() const {
      return layout_;
    }
    bool multiplanar() const {
      return mplane_;
    }
    /// Human readable summary of what the driver actually accepted (formats, colourspace, buffers).
    std::string describe() const {
      return describe_;
    }

    /// Thread model: one thread may call acquire_input()/submit()/request_idr(), another may call receive().
    /// Returns a writable mmap'd input buffer (size = layout().size), waiting up to timeout_ms for a free one.
    /// nullptr on timeout/error. Must be followed by submit() before the next acquire().
    uint8_t *acquire_input(int timeout_ms, std::string &err);
    /// External dma-buf mode (config.dmabuf_external): wait for a free V4L2 queue slot.
    bool acquire_slot(int timeout_ms, std::string &err);
    /// Queue a caller-owned dma-buf (e.g. a compositor-rendered CMA frame) in the slot from acquire_slot().
    /// `done` runs once the hardware has finished reading it (from whichever thread dequeues it).
    bool submit_fd(int fd, size_t bytes_used, uint64_t pts_us, std::function<void()> done, std::string &err);

    /// Queue the buffer returned by acquire_input().
    bool submit(size_t bytes_used, uint64_t pts_us, std::string &err);

    enum class rx { ok, timeout, error };
    /// Fetch next encoded packet. timeout_ms = 0 polls once.
    rx receive(packet &out, int timeout_ms, std::string &err);

    /// Next submitted frame will be an IDR (V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME).
    void request_idr() {
      idr_pending_ = true;
    }
    bool set_bitrate(int kbps, std::string &err);

  private:
    struct buf {
      void *ptr = nullptr;
      size_t len = 0;
      bool queued = false;
    };

    bool xioctl(unsigned long req, void *arg);
    uint32_t out_type() const;
    uint32_t cap_type() const;
    bool set_ctrl(uint32_t id, int32_t value);
    bool try_clamped_ctrl(uint32_t id, int32_t value, const char *name, std::string &err);
    bool setup_queue(bool output, int count, std::string &err);
    bool alloc_heap_buffers(int count, std::string &err);
    bool queue_capture(unsigned index, std::string &err);
    /// poll(events) then dequeue whatever is ready on both queues. Thread-safe (poll runs unlocked).
    /// Use POLLIN for "packet ready"; POLLOUT only when waiting for a free input buffer (POLLOUT is
    /// level-triggered while free buffers exist and would spin).
    bool pump(int timeout_ms, short events, std::string &err);
    static bool probe_device(const std::string &path, input_format fmt, bool &mplane);

    int fd_ = -1;
    std::string heap_path_;
    bool mplane_ = true;
    bool idr_pending_ = false;
    int cur_input_ = -1;
    std::string dev_path_;
    std::string describe_;
    input_layout layout_;
    std::vector<buf> in_bufs_;
    std::vector<std::function<void()>> done_cbs_;  ///< per input slot, external dma-buf mode
    bool external_ = false;
    std::vector<int> in_fds_;  ///< dma-heap fds backing in_bufs_ (dmabuf_input mode)
    bool dmabuf_in_ = false;
    std::vector<buf> cap_bufs_;
    std::deque<packet> ready_;
    std::mutex mtx_;  ///< guards buffer bookkeeping + ready_ (producer thread vs packet-receiver thread)
  };

}  // namespace v4l2enc
