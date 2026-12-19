// BGRA (memory order B,G,R,A = Sunshine img_t / DRM XRGB8888 little-endian) -> NV12 colour conversion.
// Integer (Q8) coefficients; the NEON path is bit-exact with the scalar reference.
// 4:2:0 chroma = rounded average of each 2x2 RGB block, then converted.
#pragma once

#include <cstddef>
#include <cstdint>

namespace v4l2enc {

  enum class yuv_matrix { bt601, bt709 };
  enum class yuv_range { limited, full };

  struct yuv_coeffs {
    int16_t yr, yg, yb;  ///< Y  = y_off + ((yr*R + yg*G + yb*B + 128) >> 8)
    int16_t ur, ug, ub;  ///< Cb = 128   + ((ur*R + ug*G + ub*B + 128) >> 8)
    int16_t vr, vg, vb;  ///< Cr = 128   + ((vr*R + vg*G + vb*B + 128) >> 8)
    uint8_t y_off;
  };

  yuv_coeffs coeffs_for(yuv_matrix m, yuv_range r);

  /// dst: NV12 buffer, rows of dst_stride bytes. Y plane has y_rows rows; the interleaved UV plane follows at
  /// dst + dst_stride * y_rows. width and height must be even.
  void bgra_to_nv12_scalar(const uint8_t *src, size_t src_stride, uint8_t *dst, size_t dst_stride, int y_rows, int width, int height, const yuv_coeffs &c);

  /// NEON on aarch64, scalar elsewhere.
  void bgra_to_nv12(const uint8_t *src, size_t src_stride, uint8_t *dst, size_t dst_stride, int y_rows, int width, int height, const yuv_coeffs &c);

  /// Same, converting only rows [row_begin, row_end) (both even) so several threads can split a frame.
  void bgra_to_nv12_rows(const uint8_t *src, size_t src_stride, uint8_t *dst, size_t dst_stride, int y_rows, int width, int row_begin, int row_end, const yuv_coeffs &c);

  bool have_neon();

}  // namespace v4l2enc
