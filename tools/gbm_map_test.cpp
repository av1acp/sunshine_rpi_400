// gbm_map_test: can the CPU read a (linear) GBM dma-buf quickly? Measures what a "skip glReadPixels" capture would cost.
//   ./gbm_map_test [W H iters]
#include "../src/v4l2/bgra_to_nv12.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

using clk = std::chrono::steady_clock;
static double ms(clk::time_point a) {
  return std::chrono::duration<double, std::milli>(clk::now() - a).count();
}

static void run(gbm_device *dev, int W, int H, int iters, uint32_t flags, const char *label) {
  gbm_bo *bo = gbm_bo_create(dev, W, H, GBM_FORMAT_XRGB8888, flags);
  if (!bo) {
    printf("[%s] gbm_bo_create FAILED\n", label);
    return;
  }
  uint64_t mod = gbm_bo_get_modifier(bo);
  uint32_t stride = gbm_bo_get_stride_for_plane(bo, 0);
  int planes = gbm_bo_get_plane_count(bo);
  int fd = gbm_bo_get_fd_for_plane(bo, 0);
  printf("[%s] modifier=0x%llx stride=%u planes=%d fd=%d\n", label, (unsigned long long) mod, stride, planes, fd);
  size_t size = size_t(stride) * H;
  void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) {
    printf("[%s] mmap FAILED: %s\n", label, strerror(errno));
    gbm_bo_destroy(bo);
    return;
  }
  auto sync = [&](uint64_t flags_) {
    dma_buf_sync s {flags_};
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
  };
  // write (simulates the compositor/GPU having filled it; here by CPU)
  sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
  auto t = clk::now();
  for (int i = 0; i < iters; ++i) memset(p, i, size);
  double w = ms(t) / iters;
  sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);

  std::vector<uint8_t> dst(size), nv12(size_t(W) * H * 3 / 2);
  sync(DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
  t = clk::now();
  for (int i = 0; i < iters; ++i) memcpy(dst.data(), p, size);
  double r = ms(t) / iters;
  auto c = v4l2enc::coeffs_for(v4l2enc::yuv_matrix::bt709, v4l2enc::yuv_range::limited);
  t = clk::now();
  for (int i = 0; i < iters; ++i) v4l2enc::bgra_to_nv12(static_cast<const uint8_t *>(p), stride, nv12.data(), W, H, W, H, c);
  double cv = ms(t) / iters;
  sync(DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
  printf("[%s] %dx%d (%.1f MB): CPU write %.2f ms | CPU read memcpy %.2f ms (%.0f MB/s) | NEON convert straight from the mapping %.2f ms\n",
         label, W, H, size / 1048576.0, w, r, size / 1048576.0 / (r / 1000), cv);
  munmap(p, size);
  close(fd);
  gbm_bo_destroy(bo);
}

int main(int argc, char **argv) {
  int W = argc > 1 ? atoi(argv[1]) : 1920, H = argc > 2 ? atoi(argv[2]) : 1080, iters = argc > 3 ? atoi(argv[3]) : 20;
  const char *nodes[] = {"/dev/dri/renderD128", "/dev/dri/renderD129", "/dev/dri/card1", "/dev/dri/card0"};
  for (auto n : nodes) {
    int drm = open(n, O_RDWR | O_CLOEXEC);
    if (drm < 0) continue;
    gbm_device *dev = gbm_create_device(drm);
    if (!dev) {
      close(drm);
      continue;
    }
    printf("== %s (backend %s)\n", n, gbm_device_get_backend_name(dev));
    run(dev, W, H, iters, GBM_BO_USE_RENDERING, "RENDERING");
    run(dev, W, H, iters, GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR, "RENDERING|LINEAR");
    run(dev, W, H, iters, GBM_BO_USE_LINEAR | GBM_BO_USE_WRITE, "LINEAR|WRITE");
    gbm_device_destroy(dev);
    close(drm);
  }
  return 0;
}
