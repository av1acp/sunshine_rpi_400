// Process-wide pool of CMA (contiguous) dma-buf frames shared by the capture side (compositor renders into them)
// and the V4L2 hardware encoder (reads them directly): zero CPU copies of pixel data.
#pragma once

#include "../platform/common.h"

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace v4l2zc {

  /// RAII reference to one pool slot; the slot becomes free again when the last reference is dropped.
  class slot_ref {
  public:
    ~slot_ref();
    slot_ref(const slot_ref &) = delete;
    slot_ref &operator=(const slot_ref &) = delete;

    int index() const {
      return index_;
    }
    int fd() const {
      return fd_;
    }

  private:
    friend class pool;
    slot_ref(int index, int fd):
        index_(index),
        fd_(fd) {
    }
    int index_;
    int fd_;
  };

  class pool {
  public:
    static pool &instance();

    /// Capture side asks for zero-copy (set once when the Wayland capture initialises with encoder = v4l2).
    void request(bool on) {
      requested_ = on;
    }
    bool requested() const {
      return requested_;
    }

    /// (Re)allocate `count` linear buffers of `size` bytes. No-op when already configured identically.
    /// Fails if slots are still in use with different parameters.
    bool configure(int width, int height, uint32_t stride, size_t size, int count, std::string &err);
    bool configured() const;
    int width() const;
    int height() const;
    uint32_t stride() const;
    size_t size() const;

    /// Increments whenever the buffers are reallocated (consumers must drop cached imports of the old fds).
    uint64_t generation() const;

    /// Waits up to timeout_ms for a free slot; nullptr on timeout / unconfigured.
    std::shared_ptr<slot_ref> acquire(int timeout_ms);

    /// Free all buffers (only when nothing is in use). Called on reconfigure.
    void reset();

  private:
    friend class slot_ref;
    void release(int index);
    void reset_locked();

    mutable std::mutex m_;
    std::condition_variable cv_;
    std::vector<int> fds_;
    std::vector<bool> busy_;
    int width_ = 0, height_ = 0;
    uint32_t stride_ = 0;
    size_t size_ = 0;
    bool requested_ = false;
    uint64_t generation_ = 0;
  };

  /// Image delivered by the zero-copy capture path: no CPU pixel data, only a reference to a pool slot.
  struct dmabuf_img_t: platf::img_t {
    std::shared_ptr<slot_ref> ref;
  };

}  // namespace v4l2zc
