// conv_bench: verifies NEON == scalar (bit-exact), error vs double-precision reference, and speed.
#include "../src/v4l2/bgra_to_nv12.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

using namespace v4l2enc;
using clk = std::chrono::steady_clock;

static double ms_since(clk::time_point t) {
  return std::chrono::duration<double, std::milli>(clk::now() - t).count();
}

static void ideal(yuv_matrix m, yuv_range rg, double r, double g, double b, double &y, double &u, double &v) {
  double kr = m == yuv_matrix::bt709 ? 0.2126 : 0.299, kb = m == yuv_matrix::bt709 ? 0.0722 : 0.114, kg = 1 - kr - kb;
  double ey = kr * r + kg * g + kb * b;
  double ys = rg == yuv_range::limited ? 219.0 / 255 : 1.0, cs = rg == yuv_range::limited ? 224.0 / 255 : 1.0;
  y = (rg == yuv_range::limited ? 16 : 0) + ey * ys;
  u = 128 + (b - ey) / (2 * (1 - kb)) * cs;
  v = 128 + (r - ey) / (2 * (1 - kr)) * cs;
}

int main(int argc, char **argv) {
  int W = argc > 1 ? atoi(argv[1]) : 1920, H = argc > 2 ? atoi(argv[2]) : 1080, iters = argc > 3 ? atoi(argv[3]) : 60;
  size_t ss = size_t(W) * 4, ds = W;
  int y_rows = H;
  std::vector<uint8_t> src(ss * H), a(ds * H * 3 / 2), b(ds * H * 3 / 2);
  uint32_t s = 12345;
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      s ^= s << 13; s ^= s >> 17; s ^= s << 5;
      uint8_t *p = &src[y * ss + x * 4];
      bool noisy = (y / 64) % 2;  // alternate smooth gradient / pure noise bands
      p[0] = noisy ? (s & 255) : uint8_t(x * 255 / W);
      p[1] = noisy ? ((s >> 8) & 255) : uint8_t(y * 255 / H);
      p[2] = noisy ? ((s >> 16) & 255) : uint8_t((x + y) & 255);
      p[3] = 255;
    }
  }
  // extremes
  for (int i = 0; i < 64 && i < W; ++i) { uint8_t *p = &src[i * 4]; p[0] = p[1] = p[2] = (i & 1) ? 255 : 0; }

  printf("neon=%d  %dx%d\n", have_neon(), W, H);
  int rc = 0;
  for (auto m : {yuv_matrix::bt709, yuv_matrix::bt601}) {
    for (auto rg : {yuv_range::limited, yuv_range::full}) {
      yuv_coeffs c = coeffs_for(m, rg);
      bgra_to_nv12_scalar(src.data(), ss, a.data(), ds, y_rows, W, H, c);
      bgra_to_nv12(src.data(), ss, b.data(), ds, y_rows, W, H, c);
      bool exact = a == b;
      // error vs double reference (sampled)
      double maxe = 0, sum = 0;
      long n = 0;
      for (int y = 0; y < H; y += 2) {
        for (int x = 0; x < W; x += 2) {
          double R = 0, G = 0, B = 0, Y0, U, V;
          for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
            const uint8_t *p = &src[(y + dy) * ss + (x + dx) * 4];
            B += p[0]; G += p[1]; R += p[2];
          }
          ideal(m, rg, R / 4, G / 4, B / 4, Y0, U, V);
          const uint8_t *p = &src[y * ss + x * 4];
          double yy, uu, vv;
          ideal(m, rg, p[2], p[1], p[0], yy, uu, vv);
          double ey = std::fabs(std::clamp(yy, 0.0, 255.0) - b[y * ds + x]);
          double eu = std::fabs(std::clamp(U, 0.0, 255.0) - b[ds * y_rows + (y / 2) * ds + x]);
          double ev = std::fabs(std::clamp(V, 0.0, 255.0) - b[ds * y_rows + (y / 2) * ds + x + 1]);
          double e = std::max({ey, eu, ev});
          maxe = std::max(maxe, e); sum += e; n++;
        }
      }
      auto t = clk::now();
      for (int i = 0; i < iters; ++i) bgra_to_nv12_scalar(src.data(), ss, a.data(), ds, y_rows, W, H, c);
      double t_s = ms_since(t) / iters;
      t = clk::now();
      for (int i = 0; i < iters; ++i) bgra_to_nv12(src.data(), ss, b.data(), ds, y_rows, W, H, c);
      double t_n = ms_since(t) / iters;
      // 4 threads
      t = clk::now();
      for (int i = 0; i < iters; ++i) {
        std::vector<std::thread> th;
        for (int k = 0; k < 4; ++k) {
          int rb = (H / 4 / 2 * 2) * k, re = k == 3 ? H : (H / 4 / 2 * 2) * (k + 1);
          th.emplace_back([&, rb, re] { bgra_to_nv12_rows(src.data(), ss, b.data(), ds, y_rows, W, rb, re, c); });
        }
        for (auto &x : th) x.join();
      }
      double t_4 = ms_since(t) / iters;
      printf("%s %-7s  bit-exact=%s  max|err| vs ideal=%.2f (mean %.3f)  scalar %.2f ms  neon %.2f ms  neon x4 threads %.2f ms\n",
             m == yuv_matrix::bt709 ? "BT.709" : "BT.601", rg == yuv_range::limited ? "limited" : "full", exact ? "YES" : "NO", maxe, sum / n, t_s, t_n, t_4);
      if (!exact) rc = 1;
      if (maxe > 2.5) rc = 2;
    }
  }
  return rc;
}
