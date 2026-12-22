#include "v4l2_encoder.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace v4l2enc {

  namespace {
    uint32_t fourcc_for(input_format f) {
      switch (f) {
        case input_format::nv12:
          return V4L2_PIX_FMT_NV12;
        case input_format::bgr4:
          return V4L2_PIX_FMT_BGR32;  // driver lists 'BGR4': byte order B,G,R,X (= Sunshine BGRA/BGRX)
        case input_format::bgr3:
          return V4L2_PIX_FMT_BGR24;
        case input_format::rgba32:
          return V4L2_PIX_FMT_RGBA32;
      }
      return V4L2_PIX_FMT_NV12;
    }

    uint32_t fourcc_for_actual(input_format f) {
      return fourcc_for(f);
    }

    /// Smallest H.264 level whose macroblock-rate limit fits the stream (1080p30 -> 4.0, 1080p60 -> 4.2).
    int auto_level(int w, int h, int fps, std::string &name) {
      const long mbs = static_cast<long>((w + 15) / 16) * ((h + 15) / 16) * fps;
      if (mbs <= 108000) {
        name = "3.1";
        return V4L2_MPEG_VIDEO_H264_LEVEL_3_1;
      }
      if (mbs <= 216000) {
        name = "3.2";
        return V4L2_MPEG_VIDEO_H264_LEVEL_3_2;
      }
      if (mbs <= 245760) {
        name = "4.0";
        return V4L2_MPEG_VIDEO_H264_LEVEL_4_0;
      }
      name = "4.2";
      return V4L2_MPEG_VIDEO_H264_LEVEL_4_2;
    }

    std::string errno_str(const char *what) {
      return std::string(what) + ": " + std::strerror(errno);
    }

    std::string fourcc_str(uint32_t f) {
      char s[5] = {char(f & 0xff), char((f >> 8) & 0xff), char((f >> 16) & 0xff), char((f >> 24) & 0xff), 0};
      return s;
    }
  }  // namespace

  encoder::~encoder() {
    close();
  }

  bool encoder::xioctl(unsigned long req, void *arg) {
    int r;
    do {
      r = ::ioctl(fd_, req, arg);
    } while (r == -1 && errno == EINTR);
    return r != -1;
  }

  uint32_t encoder::out_type() const {
    return mplane_ ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE : V4L2_BUF_TYPE_VIDEO_OUTPUT;
  }
  uint32_t encoder::cap_type() const {
    return mplane_ ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;
  }

  bool encoder::probe_device(const std::string &path, input_format fmt, bool &mplane) {
    int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
      return false;
    }
    v4l2_capability cap {};
    bool ok = false;
    if (::ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
      uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
      bool mp = caps & V4L2_CAP_VIDEO_M2M_MPLANE;
      bool sp = caps & V4L2_CAP_VIDEO_M2M;
      if (mp || sp) {
        uint32_t ct = mp ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;
        uint32_t ot = mp ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE : V4L2_BUF_TYPE_VIDEO_OUTPUT;
        bool has_h264 = false, has_in = false;
        for (unsigned i = 0;; ++i) {
          v4l2_fmtdesc d {};
          d.index = i;
          d.type = ct;
          if (::ioctl(fd, VIDIOC_ENUM_FMT, &d) != 0) {
            break;
          }
          if (d.pixelformat == V4L2_PIX_FMT_H264) {
            has_h264 = true;
          }
        }
        for (unsigned i = 0;; ++i) {
          v4l2_fmtdesc d {};
          d.index = i;
          d.type = ot;
          if (::ioctl(fd, VIDIOC_ENUM_FMT, &d) != 0) {
            break;
          }
          if (d.pixelformat == fourcc_for_actual(fmt)) {
            has_in = true;
          }
        }
        ok = has_h264 && has_in;
        mplane = mp;
      }
    }
    ::close(fd);
    return ok;
  }

  bool encoder::set_ctrl(uint32_t id, int32_t value) {
    v4l2_control c {};
    c.id = id;
    c.value = value;
    return xioctl(VIDIOC_S_CTRL, &c);
  }

  bool encoder::try_clamped_ctrl(uint32_t id, int32_t value, const char *name, std::string &err) {
    v4l2_queryctrl q {};
    q.id = id;
    if (xioctl(VIDIOC_QUERYCTRL, &q)) {
      if (q.flags & V4L2_CTRL_FLAG_DISABLED) {
        err += std::string("[warn] control ") + name + " disabled; ";
        return false;
      }
      if (q.type == V4L2_CTRL_TYPE_INTEGER || q.type == V4L2_CTRL_TYPE_INTEGER_MENU || q.type == V4L2_CTRL_TYPE_MENU) {
        value = std::max(q.minimum, std::min(q.maximum, value));
      }
    }
    if (!set_ctrl(id, value)) {
      err += std::string("[warn] set ") + name + "=" + std::to_string(value) + " failed: " + std::strerror(errno) + "; ";
      return false;
    }
    return true;
  }

  namespace {
    // CPU cache maintenance for dma-heap buffers we fill from the CPU (cached CMA heap).
    void cpu_sync(int fd, uint64_t flags) {
      dma_buf_sync s {flags};
      ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
    }
  }  // namespace

  bool encoder::alloc_heap_buffers(int count, std::string &err) {
    // Buffers must be physically contiguous for the VPU: use the CMA heap.
    const char *candidates[] = {"/dev/dma_heap/vidbuf_cached", "/dev/dma_heap/linux,cma", "/dev/dma_heap/default_cma_region"};
    int heap = -1;
    std::string used;
    if (!heap_path_.empty()) {
      heap = ::open(heap_path_.c_str(), O_RDWR | O_CLOEXEC);
      used = heap_path_;
    } else {
      for (auto *c : candidates) {
        heap = ::open(c, O_RDWR | O_CLOEXEC);
        if (heap >= 0) {
          used = c;
          break;
        }
      }
    }
    if (heap < 0) {
      err = "cannot open a CMA dma-heap (/dev/dma_heap/*): " + std::string(std::strerror(errno));
      return false;
    }
    in_bufs_.assign(count, {});
    in_fds_.assign(count, -1);
    for (int i = 0; i < count; ++i) {
      dma_heap_allocation_data a {};
      a.len = layout_.size;
      a.fd_flags = O_RDWR | O_CLOEXEC;
      if (::ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a) != 0) {
        err = "DMA_HEAP_IOCTL_ALLOC(" + std::to_string(layout_.size) + " bytes, buffer " + std::to_string(i) + ") on " + used + ": " + std::strerror(errno);
        ::close(heap);
        return false;
      }
      in_fds_[i] = static_cast<int>(a.fd);
      void *p = ::mmap(nullptr, layout_.size, PROT_READ | PROT_WRITE, MAP_SHARED, in_fds_[i], 0);
      if (p == MAP_FAILED) {
        err = errno_str("mmap(dma-heap buffer)");
        ::close(heap);
        return false;
      }
      in_bufs_[i].ptr = p;
      in_bufs_[i].len = layout_.size;
    }
    ::close(heap);
    describe_ += "input buffers: " + std::to_string(count) + " x " + std::to_string(layout_.size) + " bytes from " + used + " (DMABUF import)\n";
    return true;
  }

  bool encoder::setup_queue(bool output, int count, std::string &err) {
    uint32_t type = output ? out_type() : cap_type();
    if (output && external_) {
      v4l2_requestbuffers rb {};
      rb.count = count;
      rb.type = type;
      rb.memory = V4L2_MEMORY_DMABUF;
      if (!xioctl(VIDIOC_REQBUFS, &rb)) {
        err = errno_str("REQBUFS(OUTPUT, DMABUF external)");
        return false;
      }
      in_bufs_.assign(rb.count, {});
      in_fds_.assign(rb.count, -1);
      done_cbs_.assign(rb.count, nullptr);
      return true;
    }
    if (output && dmabuf_in_) {
      v4l2_requestbuffers rb {};
      rb.count = count;
      rb.type = type;
      rb.memory = V4L2_MEMORY_DMABUF;
      if (!xioctl(VIDIOC_REQBUFS, &rb)) {
        err = errno_str("REQBUFS(OUTPUT, DMABUF)");
        return false;
      }
      return alloc_heap_buffers(static_cast<int>(rb.count), err);
    }
    v4l2_requestbuffers rb {};
    rb.count = count;
    rb.type = type;
    rb.memory = V4L2_MEMORY_MMAP;
    if (!xioctl(VIDIOC_REQBUFS, &rb)) {
      err = errno_str(output ? "REQBUFS(OUTPUT)" : "REQBUFS(CAPTURE)");
      return false;
    }
    auto &vec = output ? in_bufs_ : cap_bufs_;
    vec.assign(rb.count, {});
    for (unsigned i = 0; i < rb.count; ++i) {
      v4l2_buffer b {};
      v4l2_plane planes[VIDEO_MAX_PLANES] {};
      b.type = type;
      b.memory = V4L2_MEMORY_MMAP;
      b.index = i;
      if (mplane_) {
        b.m.planes = planes;
        b.length = VIDEO_MAX_PLANES;
      }
      if (!xioctl(VIDIOC_QUERYBUF, &b)) {
        err = errno_str("QUERYBUF");
        return false;
      }
      size_t len = mplane_ ? planes[0].length : b.length;
      off_t off = mplane_ ? planes[0].m.mem_offset : b.m.offset;
      void *p = ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, off);
      if (p == MAP_FAILED) {
        err = errno_str("mmap");
        return false;
      }
      vec[i].ptr = p;
      vec[i].len = len;
    }
    return true;
  }

  bool encoder::queue_capture(unsigned index, std::string &err) {
    v4l2_buffer b {};
    v4l2_plane planes[VIDEO_MAX_PLANES] {};
    b.type = cap_type();
    b.memory = V4L2_MEMORY_MMAP;
    b.index = index;
    if (mplane_) {
      b.m.planes = planes;
      b.length = 1;
    }
    if (!xioctl(VIDIOC_QBUF, &b)) {
      err = errno_str("QBUF(CAPTURE)");
      return false;
    }
    cap_bufs_[index].queued = true;
    return true;
  }

  bool encoder::open(const config &cfg, std::string &err) {
    close();
    std::ostringstream desc;
    bool mp = true;

    std::string path = cfg.device;
    if (path.empty()) {
      for (int i = 0; i < 64 && path.empty(); ++i) {
        std::string p = "/dev/video" + std::to_string(i);
        if (probe_device(p, cfg.in_fmt, mp)) {
          path = p;
        }
      }
      if (path.empty()) {
        err = "no V4L2 M2M device with H.264 capture and requested input format found";
        return false;
      }
    } else if (!probe_device(path, cfg.in_fmt, mp)) {
      err = path + ": not an M2M node with H.264 output + requested input format";
      return false;
    }

    fd_ = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) {
      err = errno_str(("open " + path).c_str());
      return false;
    }
    dev_path_ = path;
    mplane_ = mp;
    desc << "device " << path << (mplane_ ? " (multiplanar)" : " (single-plane)") << "\n";

    auto skipped = [&](const char *n) {
      return cfg.skip.count(n) > 0;
    };
    auto fail = [&](const std::string &m) {
      err = m;
      std::string d = desc.str();
      close();
      describe_ = d;
      return false;
    };

    // ---- OUTPUT (raw input) format ----
    {
      v4l2_format f {};
      f.type = out_type();
      uint32_t pf = fourcc_for_actual(cfg.in_fmt);
      if (mplane_) {
        auto &p = f.fmt.pix_mp;
        p.width = cfg.width;
        p.height = cfg.height;
        p.pixelformat = pf;
        p.field = V4L2_FIELD_NONE;
        p.num_planes = 1;
        if (!skipped("colorspace")) {
          p.colorspace = V4L2_COLORSPACE_REC709;
          p.ycbcr_enc = V4L2_YCBCR_ENC_709;
          p.quantization = V4L2_QUANTIZATION_LIM_RANGE;
          p.xfer_func = V4L2_XFER_FUNC_709;
        }
      } else {
        auto &p = f.fmt.pix;
        p.width = cfg.width;
        p.height = cfg.height;
        p.pixelformat = pf;
        p.field = V4L2_FIELD_NONE;
        p.colorspace = V4L2_COLORSPACE_REC709;
      }
      if (!xioctl(VIDIOC_S_FMT, &f)) {
        return fail(errno_str("S_FMT(OUTPUT)"));
      }
      uint32_t w, h, pix, stride, size, cs = 0, enc = 0, q = 0;
      if (mplane_) {
        auto &p = f.fmt.pix_mp;
        w = p.width;
        h = p.height;
        pix = p.pixelformat;
        stride = p.plane_fmt[0].bytesperline;
        size = p.plane_fmt[0].sizeimage;
        cs = p.colorspace;
        enc = p.ycbcr_enc;
        q = p.quantization;
      } else {
        auto &p = f.fmt.pix;
        w = p.width;
        h = p.height;
        pix = p.pixelformat;
        stride = p.bytesperline;
        size = p.sizeimage;
        cs = p.colorspace;
      }
      if (static_cast<int>(w) != cfg.width || static_cast<int>(h) != cfg.height || pix != pf) {
        return fail("driver changed input format to " + std::to_string(w) + "x" + std::to_string(h) + " " + fourcc_str(pix));
      }
      layout_.stride = stride;
      layout_.size = size;
      if (cfg.in_fmt == input_format::nv12 && stride) {
        layout_.y_rows = static_cast<uint32_t>((static_cast<uint64_t>(size) * 2) / (3ull * stride));
      } else {
        layout_.y_rows = h;
      }
      desc << "input  " << w << "x" << h << " " << fourcc_str(pix) << " stride=" << stride << " y_rows=" << layout_.y_rows
           << " sizeimage=" << size << " colorspace=" << cs << " ycbcr_enc=" << enc << " quant=" << q << "\n";
    }

    // ---- CAPTURE (H.264) format ----
    {
      v4l2_format f {};
      f.type = cap_type();
      uint32_t want_size = 1u << 20;
      if (mplane_) {
        auto &p = f.fmt.pix_mp;
        p.width = cfg.width;
        p.height = cfg.height;
        p.pixelformat = V4L2_PIX_FMT_H264;
        p.field = V4L2_FIELD_NONE;
        p.num_planes = 1;
        if (!skipped("capsize")) {
          p.plane_fmt[0].sizeimage = want_size;
        }
      } else {
        auto &p = f.fmt.pix;
        p.width = cfg.width;
        p.height = cfg.height;
        p.pixelformat = V4L2_PIX_FMT_H264;
        p.sizeimage = want_size;
      }
      if (!xioctl(VIDIOC_S_FMT, &f)) {
        return fail(errno_str("S_FMT(CAPTURE)"));
      }
      uint32_t sz = mplane_ ? f.fmt.pix_mp.plane_fmt[0].sizeimage : f.fmt.pix.sizeimage;
      desc << "output H264 sizeimage=" << sz << "\n";
    }

    // ---- level must be set BEFORE the frame-rate hint: 1080p60 is rejected at STREAMON under level 4.0 ----
    if (!skipped("level")) {
      std::string lname = "cfg", w;
      int lvl = cfg.h264_level;
      if (lvl < 0) {
        lvl = auto_level(cfg.width, cfg.height, cfg.fps, lname);
      }
      try_clamped_ctrl(V4L2_CID_MPEG_VIDEO_H264_LEVEL, lvl, "h264_level", w);
      desc << "h264 level " << lname << (w.empty() ? "" : " " + w) << "\n";
    }

    // ---- frame rate hint ----
    if (!skipped("fps")) {
      for (int q = 0; q < 2; ++q) {
        if ((q == 0 && cfg.fps_queue == 1) || (q == 1 && cfg.fps_queue == 0)) {
          continue;
        }
        v4l2_streamparm sp {};
        sp.type = q == 0 ? out_type() : cap_type();
        auto &tpf = q == 0 ? sp.parm.output.timeperframe : sp.parm.capture.timeperframe;
        tpf = {1, static_cast<uint32_t>(cfg.fps)};
        const char *qn = q == 0 ? "OUTPUT" : "CAPTURE";
        if (!xioctl(VIDIOC_S_PARM, &sp)) {
          desc << "[warn] S_PARM(" << qn << ") failed: " << std::strerror(errno) << "\n";
        } else {
          desc << "S_PARM(" << qn << ") -> " << tpf.numerator << "/" << tpf.denominator << "\n";
        }
      }
    }

    // ---- controls (Phase 0: VBR works, CBR breaks STREAMON) ----
    {
      std::string w;
if (!skipped("mode")) {
        try_clamped_ctrl(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR, "bitrate_mode", w);
      }if (!skipped("bitrate")) {
        try_clamped_ctrl(V4L2_CID_MPEG_VIDEO_BITRATE, cfg.bitrate_kbps * 1000, "bitrate", w);
      }if (!skipped("gop")) {
        try_clamped_ctrl(V4L2_CID_MPEG_VIDEO_GOP_SIZE, cfg.gop, "gop_size", w);
      }if (!skipped("iperiod")) {
        try_clamped_ctrl(V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, cfg.gop, "h264_i_period", w);
      }
      if (!skipped("repseq")) {
        try_clamped_ctrl(V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 1, "repeat_sequence_header", w);
      }if (!skipped("profile")) {
        try_clamped_ctrl(V4L2_CID_MPEG_VIDEO_H264_PROFILE,
                       cfg.h264_profile >= 0 ? cfg.h264_profile : V4L2_MPEG_VIDEO_H264_PROFILE_HIGH, "h264_profile", w);
      }      if (cfg.qp_min >= 0) {
        try_clamped_ctrl(V4L2_CID_MPEG_VIDEO_H264_MIN_QP, cfg.qp_min, "h264_min_qp", w);
      }
      if (cfg.qp_max >= 0) {
        try_clamped_ctrl(V4L2_CID_MPEG_VIDEO_H264_MAX_QP, cfg.qp_max, "h264_max_qp", w);
      }
      if (!w.empty()) {
        desc << w << "\n";
      }
      auto rb = [&](uint32_t id, const char *n) {
        v4l2_control g {};
        g.id = id;
        if (xioctl(VIDIOC_G_CTRL, &g)) {
          desc << " " << n << "=" << g.value;
        }
      };
      desc << "readback:";
      rb(V4L2_CID_MPEG_VIDEO_GOP_SIZE, "gop");
      rb(V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, "i_period");
      rb(V4L2_CID_MPEG_VIDEO_BITRATE, "bitrate");
      rb(V4L2_CID_MPEG_VIDEO_BITRATE_MODE, "mode");
      rb(V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, "repseq");
      rb(V4L2_CID_MPEG_VIDEO_H264_PROFILE, "profile");
      rb(V4L2_CID_MPEG_VIDEO_H264_LEVEL, "level");
      desc << "\n";
    }

    external_ = cfg.dmabuf_external;
    dmabuf_in_ = cfg.dmabuf_input || cfg.dmabuf_external;
    heap_path_ = cfg.dma_heap;
    // ---- buffers ----
    if (!setup_queue(true, cfg.num_input_buffers, err) || !setup_queue(false, cfg.num_output_buffers, err)) {
      std::string e = err;
      return fail(e);
    }
    for (unsigned i = 0; i < cap_bufs_.size(); ++i) {
      if (!queue_capture(i, err)) {
        std::string e = err;
        return fail(e);
      }
    }
    desc << "buffers input=" << in_bufs_.size() << " capture=" << cap_bufs_.size() << "\n";

    // ---- STREAMON ----
    uint32_t first = cfg.cap_first ? cap_type() : out_type();
    uint32_t second = cfg.cap_first ? out_type() : cap_type();
    if (!xioctl(VIDIOC_STREAMON, &first)) {
      return fail(errno_str(cfg.cap_first ? "STREAMON(CAPTURE)" : "STREAMON(OUTPUT)"));
    }
    if (!xioctl(VIDIOC_STREAMON, &second)) {
      return fail(errno_str(cfg.cap_first ? "STREAMON(OUTPUT)" : "STREAMON(CAPTURE)"));
    }
    describe_ = desc.str();
    return true;
  }

  void encoder::close() {
    if (fd_ >= 0) {
      uint32_t t = out_type();
      ::ioctl(fd_, VIDIOC_STREAMOFF, &t);
      t = cap_type();
      ::ioctl(fd_, VIDIOC_STREAMOFF, &t);
    }
    for (auto *v : {&in_bufs_, &cap_bufs_}) {
      for (auto &b : *v) {
        if (b.ptr) {
          ::munmap(b.ptr, b.len);
        }
      }
      v->clear();
    }
    for (int f : in_fds_) {
      if (f >= 0) {
        ::close(f);
      }
    }
    in_fds_.clear();
    done_cbs_.clear();
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
    ready_.clear();
    cur_input_ = -1;
    idr_pending_ = false;
  }

  bool encoder::pump(int timeout_ms, short events, std::string &err) {
    pollfd pfd {fd_, events, 0};
    int r;
    do {
      r = ::poll(&pfd, 1, timeout_ms);
    } while (r < 0 && errno == EINTR);
    if (r < 0) {
      err = errno_str("poll");
      return false;
    }
    std::vector<std::function<void()>> finished;  // run after the lock is released
    struct runner_t {
      std::vector<std::function<void()>> &f;
      ~runner_t() {
        for (auto &fn : f) {
          if (fn) {
            fn();
          }
        }
      }
    } runner {finished};
    std::lock_guard<std::mutex> lk(mtx_);
    // OUTPUT: reclaim consumed input buffers
    for (;;) {
      v4l2_buffer b {};
      v4l2_plane planes[VIDEO_MAX_PLANES] {};
      b.type = out_type();
      b.memory = dmabuf_in_ ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
      if (mplane_) {
        b.m.planes = planes;
        b.length = VIDEO_MAX_PLANES;
      }
      if (!xioctl(VIDIOC_DQBUF, &b)) {
        if (errno == EAGAIN) {
          break;
        }
        err = errno_str("DQBUF(OUTPUT)");
        return false;
      }
      in_bufs_[b.index].queued = false;
      if (external_ && b.index < done_cbs_.size() && done_cbs_[b.index]) {
        finished.push_back(std::move(done_cbs_[b.index]));
        done_cbs_[b.index] = nullptr;
      }
    }
    // CAPTURE: copy out finished packets and immediately re-queue
    for (;;) {
      v4l2_buffer b {};
      v4l2_plane planes[VIDEO_MAX_PLANES] {};
      b.type = cap_type();
      b.memory = V4L2_MEMORY_MMAP;
      if (mplane_) {
        b.m.planes = planes;
        b.length = VIDEO_MAX_PLANES;
      }
      if (!xioctl(VIDIOC_DQBUF, &b)) {
        if (errno == EAGAIN) {
          break;
        }
        err = errno_str("DQBUF(CAPTURE)");
        return false;
      }
      cap_bufs_[b.index].queued = false;
      uint32_t used = mplane_ ? planes[0].bytesused : b.bytesused;
      uint32_t off = mplane_ ? planes[0].data_offset : 0;
      if (used > off && !(b.flags & V4L2_BUF_FLAG_ERROR)) {
        packet p;
        const uint8_t *src = static_cast<const uint8_t *>(cap_bufs_[b.index].ptr) + off;
        p.data.assign(src, src + (used - off));
        p.keyframe = b.flags & V4L2_BUF_FLAG_KEYFRAME;
        p.pts_us = static_cast<uint64_t>(b.timestamp.tv_sec) * 1000000ull + b.timestamp.tv_usec;
        ready_.push_back(std::move(p));
      }
      if (!queue_capture(b.index, err)) {
        return false;
      }
    }
    return true;
  }

  uint8_t *encoder::acquire_input(int timeout_ms, std::string &err) {
    if (fd_ < 0) {
      err = "encoder not open";
      return nullptr;
    }
    int waited = 0;
    for (;;) {
      {
        std::lock_guard<std::mutex> lk(mtx_);
        if (cur_input_ >= 0) {
          return static_cast<uint8_t *>(in_bufs_[cur_input_].ptr);
        }
        for (size_t i = 0; i < in_bufs_.size(); ++i) {
          if (!in_bufs_[i].queued) {
            cur_input_ = static_cast<int>(i);
            if (dmabuf_in_ && in_bufs_[i].ptr) {
              cpu_sync(in_fds_[i], DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
            }
            return static_cast<uint8_t *>(in_bufs_[i].ptr);
          }
        }
      }
      if (waited >= timeout_ms) {
        err = "timeout waiting for a free input buffer";
        return nullptr;
      }
      int step = std::min(10, timeout_ms - waited);
      // All input buffers are queued here, so POLLOUT only fires when the encoder returns one.
      if (!pump(step, POLLOUT | POLLPRI, err)) {
        return nullptr;
      }
      waited += step;
    }
  }

  bool encoder::submit(size_t bytes_used, uint64_t pts_us, std::string &err) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (cur_input_ < 0) {
      err = "submit() without acquire_input()";
      return false;
    }
    if (idr_pending_) {
      if (!set_ctrl(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1)) {
        err = errno_str("FORCE_KEY_FRAME");
        return false;
      }
      idr_pending_ = false;
    }
    if (dmabuf_in_ && in_bufs_[cur_input_].ptr) {
      cpu_sync(in_fds_[cur_input_], DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);  // flush CPU writes before the VPU reads
    }
    v4l2_buffer b {};
    v4l2_plane planes[VIDEO_MAX_PLANES] {};
    b.type = out_type();
    b.memory = dmabuf_in_ ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
    b.index = cur_input_;
    b.timestamp.tv_sec = pts_us / 1000000ull;
    b.timestamp.tv_usec = pts_us % 1000000ull;
    if (mplane_) {
      planes[0].bytesused = bytes_used;
      if (dmabuf_in_) {
        planes[0].m.fd = in_fds_[cur_input_];
        planes[0].length = in_bufs_[cur_input_].len;
      }
      b.m.planes = planes;
      b.length = 1;
    } else {
      b.bytesused = bytes_used;
      if (dmabuf_in_) {
        b.m.fd = in_fds_[cur_input_];
        b.length = in_bufs_[cur_input_].len;
      }
    }
    if (!xioctl(VIDIOC_QBUF, &b)) {
      err = errno_str("QBUF(OUTPUT)");
      return false;
    }
    in_bufs_[cur_input_].queued = true;
    cur_input_ = -1;
    return true;
  }

  bool encoder::acquire_slot(int timeout_ms, std::string &err) {
    if (fd_ < 0 || !external_) {
      err = "acquire_slot: encoder not open in external dma-buf mode";
      return false;
    }
    int waited = 0;
    for (;;) {
      {
        std::lock_guard<std::mutex> lk(mtx_);
        if (cur_input_ >= 0) {
          return true;
        }
        for (size_t i = 0; i < in_bufs_.size(); ++i) {
          if (!in_bufs_[i].queued) {
            cur_input_ = static_cast<int>(i);
            return true;
          }
        }
      }
      if (waited >= timeout_ms) {
        err = "timeout waiting for a free V4L2 input slot";
        return false;
      }
      int step = std::min(10, timeout_ms - waited);
      if (!pump(step, POLLOUT | POLLPRI, err)) {
        return false;
      }
      waited += step;
    }
  }

  bool encoder::submit_fd(int fd, size_t bytes_used, uint64_t pts_us, std::function<void()> done, std::string &err) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (cur_input_ < 0 || !external_) {
      err = "submit_fd() without acquire_slot()";
      return false;
    }
    if (idr_pending_) {
      if (!set_ctrl(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1)) {
        err = errno_str("FORCE_KEY_FRAME");
        return false;
      }
      idr_pending_ = false;
    }
    v4l2_buffer b {};
    v4l2_plane planes[VIDEO_MAX_PLANES] {};
    b.type = out_type();
    b.memory = V4L2_MEMORY_DMABUF;
    b.index = cur_input_;
    b.timestamp.tv_sec = pts_us / 1000000ull;
    b.timestamp.tv_usec = pts_us % 1000000ull;
    if (mplane_) {
      planes[0].bytesused = bytes_used;
      planes[0].length = bytes_used;
      planes[0].m.fd = fd;
      b.m.planes = planes;
      b.length = 1;
    } else {
      b.bytesused = bytes_used;
      b.length = bytes_used;
      b.m.fd = fd;
    }
    if (!xioctl(VIDIOC_QBUF, &b)) {
      err = errno_str("QBUF(OUTPUT, DMABUF)");
      return false;
    }
    in_bufs_[cur_input_].queued = true;
    done_cbs_[cur_input_] = std::move(done);
    cur_input_ = -1;
    return true;
  }

  encoder::rx encoder::receive(packet &out, int timeout_ms, std::string &err) {
    if (fd_ < 0) {
      err = "encoder not open";
      return rx::error;
    }
    int waited = 0;
    for (;;) {
      {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!ready_.empty()) {
          out = std::move(ready_.front());
          ready_.pop_front();
          return rx::ok;
        }
      }
      if (waited > timeout_ms) {
        return rx::timeout;
      }
      int step = std::min(5, std::max(0, timeout_ms - waited));
      if (!pump(step, POLLIN | POLLPRI, err)) {
        return rx::error;
      }
      waited += std::max(step, 1);
    }
  }

  bool encoder::set_bitrate(int kbps, std::string &err) {
    std::string w;
    bool ok = try_clamped_ctrl(V4L2_CID_MPEG_VIDEO_BITRATE, kbps * 1000, "bitrate", w);
    if (!ok) {
      err = w;
    }
    return ok;
  }

}  // namespace v4l2enc
