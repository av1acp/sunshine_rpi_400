#include "sps_vui.h"

#include <cstddef>

namespace v4l2enc {

  namespace {
    struct bit_reader {
      const std::vector<uint8_t> &d;
      size_t pos = 0;  // in bits
      bool ok = true;
      explicit bit_reader(const std::vector<uint8_t> &v):
          d(v) {
      }
      size_t size_bits() const {
        return d.size() * 8;
      }
      uint32_t u(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
          if (pos >= size_bits()) {
            ok = false;
            return 0;
          }
          v = (v << 1) | ((d[pos >> 3] >> (7 - (pos & 7))) & 1);
          ++pos;
        }
        return v;
      }
      uint32_t ue() {
        int zeros = 0;
        while (ok && u(1) == 0) {
          if (++zeros > 31) {
            ok = false;
            return 0;
          }
        }
        if (!ok) {
          return 0;
        }
        return ((1u << zeros) - 1) + (zeros ? u(zeros) : 0);
      }
      void se() {
        ue();
      }
    };

    struct bit_writer {
      std::vector<uint8_t> out;
      size_t bits = 0;
      void put(uint32_t v, int n) {
        for (int i = n - 1; i >= 0; --i) {
          if ((bits & 7) == 0) {
            out.push_back(0);
          }
          if ((v >> i) & 1) {
            out.back() |= static_cast<uint8_t>(1 << (7 - (bits & 7)));
          }
          ++bits;
        }
      }
    };

    std::vector<uint8_t> unescape(const uint8_t *p, size_t n) {
      std::vector<uint8_t> r;
      r.reserve(n);
      int zeros = 0;
      for (size_t i = 0; i < n; ++i) {
        if (zeros >= 2 && p[i] == 3) {
          zeros = 0;
          continue;
        }
        r.push_back(p[i]);
        zeros = p[i] == 0 ? zeros + 1 : 0;
      }
      return r;
    }

    void escape_into(const std::vector<uint8_t> &rbsp, std::vector<uint8_t> &dst) {
      int zeros = 0;
      for (uint8_t b : rbsp) {
        if (zeros >= 2 && b <= 3) {
          dst.push_back(3);
          zeros = 0;
        }
        dst.push_back(b);
        zeros = b == 0 ? zeros + 1 : 0;
      }
    }

    void skip_scaling_list(bit_reader &r, int size) {
      int last = 8, next = 8;
      for (int j = 0; j < size; ++j) {
        if (next != 0) {
          // se(v)
          uint32_t k = r.ue();
          int delta = (k & 1) ? static_cast<int>((k + 1) / 2) : -static_cast<int>(k / 2);
          next = (last + delta + 256) % 256;
        }
        last = next == 0 ? last : next;
      }
    }

    /// Patch one SPS RBSP (without NAL header). Returns false if it cannot/need not be changed.
    bool patch_rbsp(std::vector<uint8_t> &rbsp, bool full_range, uint8_t pri, uint8_t trc, uint8_t mat) {
      bit_reader r(rbsp);
      unsigned profile = r.u(8);
      r.u(8);
      r.u(8);
      r.ue();  // sps id
      if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 || profile == 135) {
        uint32_t cf = r.ue();
        if (cf == 3) {
          r.u(1);
        }
        r.ue();
        r.ue();
        r.u(1);
        if (r.u(1)) {
          for (uint32_t i = 0; i < (cf != 3 ? 8u : 12u); ++i) {
            if (r.u(1)) {
              skip_scaling_list(r, i < 6 ? 16 : 64);
            }
          }
        }
      }
      r.ue();  // log2_max_frame_num_minus4
      uint32_t poc = r.ue();
      if (poc == 0) {
        r.ue();
      } else if (poc == 1) {
        r.u(1);
        r.se();
        r.se();
        uint32_t n = r.ue();
        for (uint32_t i = 0; i < n && r.ok; ++i) {
          r.se();
        }
      }
      r.ue();  // max_num_ref_frames
      r.u(1);
      r.ue();
      r.ue();
      if (!r.u(1)) {  // frame_mbs_only_flag
        r.u(1);
      }
      r.u(1);  // direct_8x8
      if (r.u(1)) {  // cropping
        r.ue();
        r.ue();
        r.ue();
        r.ue();
      }
      if (!r.ok || !r.u(1)) {  // vui_parameters_present_flag
        return false;
      }
      if (r.u(1)) {  // aspect_ratio_info_present
        if (r.u(8) == 255) {
          r.u(32);
        }
      }
      if (r.u(1)) {  // overscan_info_present
        r.u(1);
      }
      size_t sig_pos = r.pos;
      if (r.u(1)) {  // video_signal_type_present
        r.u(3);
        r.u(1);
        if (r.u(1)) {
          r.u(24);
        }
      }
      size_t sig_end = r.pos;
      if (!r.ok) {
        return false;
      }

      // last set bit = rbsp_stop_one_bit
      size_t stop = rbsp.size() * 8;
      while (stop > 0 && !((rbsp[(stop - 1) >> 3] >> (7 - ((stop - 1) & 7))) & 1)) {
        --stop;
      }
      if (stop == 0 || stop - 1 < sig_end) {
        return false;
      }
      stop -= 1;  // index of the stop bit

      bit_reader src(rbsp);
      bit_writer w;
      auto copy = [&](size_t from, size_t to) {
        src.pos = from;
        for (size_t i = from; i < to; ++i) {
          w.put(src.u(1), 1);
        }
      };
      copy(0, sig_pos);
      w.put(1, 1);  // video_signal_type_present_flag
      w.put(5, 3);  // video_format = unspecified
      w.put(full_range ? 1 : 0, 1);
      w.put(1, 1);  // colour_description_present_flag
      w.put(pri, 8);
      w.put(trc, 8);
      w.put(mat, 8);
      copy(sig_end, stop);
      w.put(1, 1);  // rbsp_stop_one_bit
      while (w.bits & 7) {
        w.put(0, 1);
      }
      rbsp = std::move(w.out);
      return true;
    }
  }  // namespace

  bool set_sps_colour(std::vector<uint8_t> &buf, bool full_range, uint8_t primaries, uint8_t transfer, uint8_t matrix) {
    std::vector<uint8_t> out;
    out.reserve(buf.size() + 16);
    bool changed = false;
    const size_t n = buf.size();
    size_t i = 0;

    auto find_start = [&](size_t from, size_t &sc_len) -> size_t {
      for (size_t k = from; k + 3 <= n; ++k) {
        if (buf[k] == 0 && buf[k + 1] == 0) {
          if (buf[k + 2] == 1) {
            sc_len = 3;
            return k;
          }
          if (k + 4 <= n && buf[k + 2] == 0 && buf[k + 3] == 1) {
            sc_len = 4;
            return k;
          }
        }
      }
      sc_len = 0;
      return n;
    };

    size_t sc_len = 0;
    size_t sc = find_start(0, sc_len);
    if (sc == n) {
      return false;
    }
    out.insert(out.end(), buf.begin(), buf.begin() + sc);  // anything before the first start code
    i = sc;
    while (i < n) {
      size_t cur_len = sc_len;
      size_t nal_begin = i + cur_len;
      size_t next_len = 0;
      size_t next = find_start(nal_begin, next_len);
      out.insert(out.end(), buf.begin() + i, buf.begin() + nal_begin);  // start code
      if (nal_begin < next && (buf[nal_begin] & 0x1f) == 7 && next - nal_begin > 4) {
        std::vector<uint8_t> rbsp = unescape(&buf[nal_begin + 1], next - nal_begin - 1);
        // trailing zero bytes (trailing_zero_8bits) belong to the stream, not the NAL: strip them for patching
        size_t tz = 0;
        while (!rbsp.empty() && rbsp.back() == 0) {
          rbsp.pop_back();
          ++tz;
        }
        if (patch_rbsp(rbsp, full_range, primaries, transfer, matrix)) {
          out.push_back(buf[nal_begin]);
          escape_into(rbsp, out);
          out.insert(out.end(), tz, 0);
          changed = true;
        } else {
          out.insert(out.end(), buf.begin() + nal_begin, buf.begin() + next);
        }
      } else {
        out.insert(out.end(), buf.begin() + nal_begin, buf.begin() + next);
      }
      i = next;
      sc_len = next_len;
    }
    if (changed) {
      buf = std::move(out);
    }
    return changed;
  }

}  // namespace v4l2enc
