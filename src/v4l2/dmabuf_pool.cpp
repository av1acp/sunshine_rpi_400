#include "dmabuf_pool.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace v4l2zc {

  slot_ref::~slot_ref() {
    pool::instance().release(index_);
  }

  pool &pool::instance() {
    static pool p;
    return p;
  }

  void pool::release(int index) {
    {
      std::lock_guard<std::mutex> lk(m_);
      if (index >= 0 && index < static_cast<int>(busy_.size())) {
        busy_[index] = false;
      }
    }
    cv_.notify_all();
  }

  void pool::reset_locked() {
    for (int fd : fds_) {
      if (fd >= 0) {
        ::close(fd);
      }
    }
    fds_.clear();
    busy_.clear();
    width_ = height_ = 0;
    stride_ = 0;
    size_ = 0;
  }

  void pool::reset() {
    std::lock_guard<std::mutex> lk(m_);
    for (bool b : busy_) {
      if (b) {
        return;
      }
    }
    reset_locked();
  }

  bool pool::configure(int width, int height, uint32_t stride, size_t size, int count, std::string &err) {
    std::lock_guard<std::mutex> lk(m_);
    if (!fds_.empty() && width_ == width && height_ == height && stride_ == stride && size_ == size && static_cast<int>(fds_.size()) == count) {
      return true;
    }
    for (bool b : busy_) {
      if (b) {
        err = "dmabuf pool: buffers still in use, cannot reconfigure";
        return false;
      }
    }
    reset_locked();

    const char *heaps[] = {"/dev/dma_heap/linux,cma", "/dev/dma_heap/vidbuf_cached", "/dev/dma_heap/default_cma_region"};
    int heap = -1;
    std::string used;
    for (auto *h : heaps) {
      heap = ::open(h, O_RDWR | O_CLOEXEC);
      if (heap >= 0) {
        used = h;
        break;
      }
    }
    if (heap < 0) {
      err = std::string("dmabuf pool: cannot open a CMA dma-heap: ") + std::strerror(errno);
      return false;
    }
    for (int i = 0; i < count; ++i) {
      dma_heap_allocation_data a {};
      a.len = size;
      a.fd_flags = O_RDWR | O_CLOEXEC;
      if (::ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a) != 0) {
        err = "dmabuf pool: allocating buffer " + std::to_string(i + 1) + "/" + std::to_string(count) + " (" + std::to_string(size) + " bytes) from " + used + " failed: " + std::strerror(errno) + " (CMA exhausted? enlarge it with dtoverlay=vc4-kms-v3d,cma-<MB>)";
        ::close(heap);
        reset_locked();
        return false;
      }
      fds_.push_back(static_cast<int>(a.fd));
    }
    ::close(heap);
    busy_.assign(fds_.size(), false);
    ++generation_;
    width_ = width;
    height_ = height;
    stride_ = stride;
    size_ = size;
    return true;
  }

  uint64_t pool::generation() const {
    std::lock_guard<std::mutex> lk(m_);
    return generation_;
  }

  bool pool::configured() const {
    std::lock_guard<std::mutex> lk(m_);
    return !fds_.empty();
  }
  int pool::width() const {
    std::lock_guard<std::mutex> lk(m_);
    return width_;
  }
  int pool::height() const {
    std::lock_guard<std::mutex> lk(m_);
    return height_;
  }
  uint32_t pool::stride() const {
    std::lock_guard<std::mutex> lk(m_);
    return stride_;
  }
  size_t pool::size() const {
    std::lock_guard<std::mutex> lk(m_);
    return size_;
  }

  std::shared_ptr<slot_ref> pool::acquire(int timeout_ms) {
    std::unique_lock<std::mutex> lk(m_);
    auto find_free = [&]() -> int {
      for (size_t i = 0; i < busy_.size(); ++i) {
        if (!busy_[i]) {
          return static_cast<int>(i);
        }
      }
      return -1;
    };
    int idx = find_free();
    if (idx < 0 && !fds_.empty() && timeout_ms > 0) {
      cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
        return fds_.empty() || (idx = find_free()) >= 0;
      });
    }
    if (idx < 0 || fds_.empty()) {
      return nullptr;
    }
    busy_[idx] = true;
    return std::shared_ptr<slot_ref>(new slot_ref(idx, fds_[idx]));
  }

}  // namespace v4l2zc
