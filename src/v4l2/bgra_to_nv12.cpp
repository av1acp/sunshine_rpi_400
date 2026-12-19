#include "bgra_to_nv12.h"

#if defined(__aarch64__)
  #include <arm_neon.h>
#endif

namespace v4l2enc {

  yuv_coeffs coeffs_for(yuv_matrix m, yuv_range r) {
    // Q8 coefficients, chroma rows sum to exactly 0 so greys stay neutral.
    if (m == yuv_matrix::bt709) {
      if (r == yuv_range::limited) {
        return {47, 157, 16, -26, -86, 112, 112, -102, -10, 16};
      }
      return {54, 183, 19, -29, -99, 128, 128, -116, -12, 0};
    }
    if (r == yuv_range::limited) {
      return {66, 129, 25, -38, -74, 112, 112, -94, -18, 16};
    }
    return {77, 150, 29, -43, -85, 128, 128, -107, -21, 0};
  }

  bool have_neon() {
#if defined(__aarch64__)
    return true;
#else
    return false;
#endif
  }

  namespace {
    inline uint8_t clamp8(int v) {
      return v < 0 ? 0 : (v > 255 ? 255 : static_cast<uint8_t>(v));
    }

    // Convert columns [x0, x1) (x0 even, x1 even) of the row pair starting at y.
    inline void scalar_cols(const uint8_t *s0, const uint8_t *s1, uint8_t *y0, uint8_t *y1, uint8_t *uv, int x0, int x1, const yuv_coeffs &c) {
      for (int x = x0; x < x1; x += 2) {
        int sr = 0, sg = 0, sb = 0;
        for (int dy = 0; dy < 2; ++dy) {
          const uint8_t *row = dy ? s1 : s0;
          uint8_t *yrow = dy ? y1 : y0;
          for (int dx = 0; dx < 2; ++dx) {
            const uint8_t *p = row + (x + dx) * 4;
            int b = p[0], g = p[1], r = p[2];
            yrow[x + dx] = clamp8(c.y_off + ((c.yr * r + c.yg * g + c.yb * b + 128) >> 8));
            sr += r;
            sg += g;
            sb += b;
          }
        }
        int r = (sr + 2) >> 2, g = (sg + 2) >> 2, b = (sb + 2) >> 2;
        uv[x] = clamp8(128 + ((c.ur * r + c.ug * g + c.ub * b + 128) >> 8));
        uv[x + 1] = clamp8(128 + ((c.vr * r + c.vg * g + c.vb * b + 128) >> 8));
      }
    }
  }  // namespace

  void bgra_to_nv12_scalar(const uint8_t *src, size_t ss, uint8_t *dst, size_t ds, int y_rows, int w, int h, const yuv_coeffs &c) {
    for (int y = 0; y < h; y += 2) {
      const uint8_t *s0 = src + y * ss;
      scalar_cols(s0, s0 + ss, dst + y * ds, dst + (y + 1) * ds, dst + ds * y_rows + (y / 2) * ds, 0, w, c);
    }
  }

  void bgra_to_nv12_rows(const uint8_t *src, size_t ss, uint8_t *dst, size_t ds, int y_rows, int w, int rb, int re, const yuv_coeffs &c) {
#if defined(__aarch64__)
    const int wv = w & ~15;
    const uint8x8_t cyr = vdup_n_u8(static_cast<uint8_t>(c.yr));
    const uint8x8_t cyg = vdup_n_u8(static_cast<uint8_t>(c.yg));
    const uint8x8_t cyb = vdup_n_u8(static_cast<uint8_t>(c.yb));
    const uint16x8_t rnd16 = vdupq_n_u16(128);
    const uint8x16_t yoff = vdupq_n_u8(c.y_off);
    const uint16x8_t two = vdupq_n_u16(2);
    const int32x4_t rnd32 = vdupq_n_s32(128);
    const int16x8_t c128 = vdupq_n_s16(128);

    auto yplane = [&](const uint8x16x4_t &p, uint8_t *out) {
      uint16x8_t lo = vmull_u8(vget_low_u8(p.val[2]), cyr);
      lo = vmlal_u8(lo, vget_low_u8(p.val[1]), cyg);
      lo = vmlal_u8(lo, vget_low_u8(p.val[0]), cyb);
      lo = vaddq_u16(lo, rnd16);
      uint16x8_t hi = vmull_u8(vget_high_u8(p.val[2]), cyr);
      hi = vmlal_u8(hi, vget_high_u8(p.val[1]), cyg);
      hi = vmlal_u8(hi, vget_high_u8(p.val[0]), cyb);
      hi = vaddq_u16(hi, rnd16);
      uint8x16_t yv = vcombine_u8(vshrn_n_u16(lo, 8), vshrn_n_u16(hi, 8));
      vst1q_u8(out, vaddq_u8(yv, yoff));
    };
    auto chroma = [&](int16x8_t r, int16x8_t g, int16x8_t b, int16_t kr, int16_t kg, int16_t kb) {
      int32x4_t lo = vmull_n_s16(vget_low_s16(r), kr);
      lo = vmlal_n_s16(lo, vget_low_s16(g), kg);
      lo = vmlal_n_s16(lo, vget_low_s16(b), kb);
      lo = vaddq_s32(lo, rnd32);
      int32x4_t hi = vmull_n_s16(vget_high_s16(r), kr);
      hi = vmlal_n_s16(hi, vget_high_s16(g), kg);
      hi = vmlal_n_s16(hi, vget_high_s16(b), kb);
      hi = vaddq_s32(hi, rnd32);
      int16x8_t v = vcombine_s16(vshrn_n_s32(lo, 8), vshrn_n_s32(hi, 8));
      return vqmovun_s16(vaddq_s16(v, c128));
    };

    for (int y = rb; y < re; y += 2) {
      const uint8_t *s0 = src + y * ss;
      const uint8_t *s1 = s0 + ss;
      uint8_t *y0 = dst + y * ds;
      uint8_t *y1 = y0 + ds;
      uint8_t *uv = dst + ds * y_rows + (y / 2) * ds;
      for (int x = 0; x < wv; x += 16) {
        uint8x16x4_t p0 = vld4q_u8(s0 + x * 4);
        uint8x16x4_t p1 = vld4q_u8(s1 + x * 4);
        yplane(p0, y0 + x);
        yplane(p1, y1 + x);
        uint16x8_t sb = vaddq_u16(vpaddlq_u8(p0.val[0]), vpaddlq_u8(p1.val[0]));
        uint16x8_t sg = vaddq_u16(vpaddlq_u8(p0.val[1]), vpaddlq_u8(p1.val[1]));
        uint16x8_t sr = vaddq_u16(vpaddlq_u8(p0.val[2]), vpaddlq_u8(p1.val[2]));
        int16x8_t b = vreinterpretq_s16_u16(vshrq_n_u16(vaddq_u16(sb, two), 2));
        int16x8_t g = vreinterpretq_s16_u16(vshrq_n_u16(vaddq_u16(sg, two), 2));
        int16x8_t r = vreinterpretq_s16_u16(vshrq_n_u16(vaddq_u16(sr, two), 2));
        uint8x8x2_t out;
        out.val[0] = chroma(r, g, b, c.ur, c.ug, c.ub);
        out.val[1] = chroma(r, g, b, c.vr, c.vg, c.vb);
        vst2_u8(uv + x, out);
      }
      if (wv < w) {
        scalar_cols(s0, s1, y0, y1, uv, wv, w, c);
      }
    }
#else
    for (int y = rb; y < re; y += 2) {
      const uint8_t *s0 = src + y * ss;
      scalar_cols(s0, s0 + ss, dst + y * ds, dst + (y + 1) * ds, dst + ds * y_rows + (y / 2) * ds, 0, w, c);
    }
#endif
  }

  void bgra_to_nv12(const uint8_t *src, size_t ss, uint8_t *dst, size_t ds, int y_rows, int w, int h, const yuv_coeffs &c) {
    bgra_to_nv12_rows(src, ss, dst, ds, y_rows, w, 0, h, c);
  }

}  // namespace v4l2enc
