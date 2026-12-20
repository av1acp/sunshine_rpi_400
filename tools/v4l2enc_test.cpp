// v4l2enc_test: exercises src/v4l2/v4l2_encoder.* on the Pi with synthetic frames.
//   ./v4l2enc_test --w 1920 --h 1080 --fps 60 --frames 300 --kbps 15000 --fmt bgr4 --out /tmp/t.h264
// Options: --dev PATH  --fmt nv12|bgr4|bgr3  --color RRGGBB (solid colour, for colour-matrix check)
//          --skip a,b,..  (debug: fps,colorspace,gop,repseq,profile,level,bitrate,mode,capsize)  --cap-first  --bisect
//          --sync (submit then wait for the packet: true per-frame encode latency)  --sps 709|601 (patch SPS colour info)
//          --dmabuf [--heap PATH]  (input buffers from the CMA dma-heap, queued as V4L2 DMABUF: the zero-copy feasibility test)  --inbufs N
//          --idr-every N  --bitrate-at N:KBPS  --realtime (pace at --fps)  --info (only print device info)
#include "../src/v4l2/sps_vui.h"
#include "../src/v4l2/v4l2_encoder.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

using clk = std::chrono::steady_clock;
using namespace v4l2enc;

static uint64_t now_us() {
  return std::chrono::duration_cast<std::chrono::microseconds>(clk::now().time_since_epoch()).count();
}

// BT.709 limited-range RGB -> YCbCr (reference CPU conversion for NV12 mode)
static void rgb_to_yuv709(int r, int g, int b, int &y, int &u, int &v) {
  double Y = 16 + 0.18259 * r + 0.61423 * g + 0.06201 * b;
  double U = 128 - 0.10064 * r - 0.33857 * g + 0.43922 * b;
  double V = 128 + 0.43922 * r - 0.39894 * g - 0.04027 * b;
  y = std::clamp(int(Y + 0.5), 16, 235);
  u = std::clamp(int(U + 0.5), 16, 240);
  v = std::clamp(int(V + 0.5), 16, 240);
}

struct nal_info {
  bool sps = false, pps = false, idr = false;
  int count = 0;
};

static nal_info scan_nals(const std::vector<uint8_t> &d) {
  nal_info n;
  for (size_t i = 0; i + 3 < d.size(); ++i) {
    if (d[i] == 0 && d[i + 1] == 0 && (d[i + 2] == 1 || (d[i + 2] == 0 && i + 4 < d.size() && d[i + 3] == 1))) {
      size_t h = i + (d[i + 2] == 1 ? 3 : 4);
      if (h >= d.size()) {
        break;
      }
      int t = d[h] & 0x1f;
      n.count++;
      n.sps |= t == 7;
      n.pps |= t == 8;
      n.idr |= t == 5;
      i = h;
    }
  }
  return n;
}

static void fill_frame(uint8_t *dst, const config &c, const input_layout &L, int t, bool solid, int cr, int cg, int cb) {
  const int W = c.width, H = c.height;
  if (c.in_fmt == input_format::nv12) {
    uint8_t *Y = dst, *UV = dst + size_t(L.stride) * L.y_rows;
    int sy, su, sv;
    rgb_to_yuv709(cr, cg, cb, sy, su, sv);
    for (int y = 0; y < H; ++y) {
      for (int x = 0; x < W; ++x) {
        Y[size_t(y) * L.stride + x] = solid ? sy : uint8_t(16 + ((x + t * 4) * 219 / W + y / 4) % 220);
      }
    }
    for (int y = 0; y < H / 2; ++y) {
      for (int x = 0; x < W / 2; ++x) {
        UV[size_t(y) * L.stride + 2 * x] = solid ? su : uint8_t(64 + (x + t) % 128);
        UV[size_t(y) * L.stride + 2 * x + 1] = solid ? sv : uint8_t(64 + (y * 2 + t) % 128);
      }
    }
  } else {
    int bpp = (c.in_fmt == input_format::bgr4 || c.in_fmt == input_format::rgba32) ? 4 : 3;
    for (int y = 0; y < H; ++y) {
      uint8_t *row = dst + size_t(y) * L.stride;
      for (int x = 0; x < W; ++x) {
        uint8_t *p = row + x * bpp;
        if (solid) {
          p[0] = cb; p[1] = cg; p[2] = cr;
        } else {
          p[0] = uint8_t(x + t * 3);
          p[1] = uint8_t(y);
          p[2] = uint8_t((x ^ y) + t * 5);
        }
        if (bpp == 4) {
          p[3] = 255;
        }
      }
    }
  }
}

int main(int argc, char **argv) {
  config cfg;
  int frames = 120, idr_every = 0, br_at = -1, br_to = 0;
  bool solid = false, realtime = false, info_only = false, bisect = false, sync = false;
  int sps_mode = 0;
  int cr = 0, cg = 0, cb = 0;
  std::string out_path;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--dev") cfg.device = next();
    else if (a == "--w") cfg.width = atoi(next().c_str());
    else if (a == "--h") cfg.height = atoi(next().c_str());
    else if (a == "--fps") cfg.fps = atoi(next().c_str());
    else if (a == "--kbps") cfg.bitrate_kbps = atoi(next().c_str());
    else if (a == "--frames") frames = atoi(next().c_str());
    else if (a == "--out") out_path = next();
    else if (a == "--idr-every") idr_every = atoi(next().c_str());
    else if (a == "--realtime") realtime = true;
    else if (a == "--info") info_only = true;
    else if (a == "--cap-first") cfg.cap_first = true;
    else if (a == "--dmabuf") cfg.dmabuf_input = true;
    else if (a == "--heap") cfg.dma_heap = next();
    else if (a == "--inbufs") cfg.num_input_buffers = atoi(next().c_str());
    else if (a == "--sync") sync = true;
    else if (a == "--sps") sps_mode = atoi(next().c_str());
    else if (a == "--gop") cfg.gop = atoi(next().c_str());
    else if (a == "--level") cfg.h264_level = atoi(next().c_str());
    else if (a == "--fps-queue") cfg.fps_queue = atoi(next().c_str());
    else if (a == "--bisect") bisect = true;
    else if (a == "--skip") {
      std::string l = next();
      size_t p = 0;
      while (p <= l.size()) {
        size_t q = l.find(',', p);
        if (q == std::string::npos) q = l.size();
        if (q > p) cfg.skip.insert(l.substr(p, q - p));
        p = q + 1;
      }
    }
    else if (a == "--fmt") {
      std::string f = next();
      cfg.in_fmt = f == "bgr4" ? input_format::bgr4 : f == "bgr3" ? input_format::bgr3 : f == "rgba" ? input_format::rgba32 : input_format::nv12;
    } else if (a == "--color") {
      unsigned v = strtoul(next().c_str(), nullptr, 16);
      solid = true; cr = (v >> 16) & 255; cg = (v >> 8) & 255; cb = v & 255;
    } else if (a == "--bitrate-at") {
      std::string s = next();
      auto p = s.find(':');
      br_at = atoi(s.substr(0, p).c_str());
      br_to = atoi(s.substr(p + 1).c_str());
    } else {
      fprintf(stderr, "unknown option %s\n", a.c_str());
      return 2;
    }
  }

  if (bisect) {
    const char *names[] = {"fps", "colorspace", "gop", "repseq", "profile", "level", "bitrate", "mode", "capsize"};
    auto try_open = [&](config c, const std::string &label) {
      encoder e;
      std::string er;
      bool ok = e.open(c, er);
      printf("%-34s %s%s\n", label.c_str(), ok ? "OK" : "FAIL ", ok ? "" : er.c_str());
      return ok;
    };
    try_open(cfg, "as configured");
    config c = cfg;
    c.cap_first = !cfg.cap_first;
    try_open(c, cfg.cap_first ? "output-first" : "capture-first");
    for (auto n : names) {
      c = cfg;
      c.skip.insert(n);
      try_open(c, std::string("skip ") + n);
    }
    c = cfg;
    for (auto n : names) c.skip.insert(n);
    try_open(c, "skip ALL");
    c.cap_first = true;
    try_open(c, "skip ALL + capture-first");
    for (int fq = 0; fq < 3; ++fq) {
      for (int fps : {24, 30, 60}) {
        c = cfg;
        c.fps_queue = fq;
        c.fps = fps;
        try_open(c, std::string("fps ") + std::to_string(fps) + " on " + (fq == 0 ? "OUTPUT" : fq == 1 ? "CAPTURE" : "both"));
      }
    }
    return 0;
  }

  encoder enc;
  std::string err;
  if (!enc.open(cfg, err)) {
    printf("%s", enc.describe().c_str());
    fprintf(stderr, "open failed: %s\n", err.c_str());
    return 1;
  }
  printf("%s", enc.describe().c_str());
  if (info_only) {
    return 0;
  }

  FILE *fo = out_path.empty() ? nullptr : fopen(out_path.c_str(), "wb");
  const auto &L = enc.layout();
  std::vector<uint64_t> submit_us(frames + 1, 0);
  std::vector<double> lat_ms;
  std::vector<int> key_idx;
  uint64_t total_bytes = 0, got = 0, first_us = 0;
  int sent = 0;
  bool first_pkt_checked = false;
  const uint64_t frame_period = 1000000ull / cfg.fps;
  const uint64_t t0 = now_us();

  auto drain = [&](int timeout_ms) {
    packet p;
    for (;;) {
      auto r = enc.receive(p, timeout_ms, err);
      if (r == encoder::rx::error) {
        fprintf(stderr, "receive error: %s\n", err.c_str());
        return false;
      }
      if (r == encoder::rx::timeout) {
        return true;
      }
      uint64_t idx = p.pts_us / 1000;  // pts carries frame index * 1000 (microseconds field)
      uint64_t tn = now_us();
      if (idx < submit_us.size() && submit_us[idx]) {
        lat_ms.push_back((tn - submit_us[idx]) / 1000.0);
      }
      if (!first_us) first_us = tn;
      if (p.keyframe) key_idx.push_back(int(idx));
      if (!first_pkt_checked) {
        first_pkt_checked = true;
        auto n = scan_nals(p.data);
        printf("first packet: %zu bytes, keyframe=%d, NALs=%d (SPS=%d PPS=%d IDR=%d)\n", p.data.size(), p.keyframe, n.count, n.sps, n.pps, n.idr);
      }
      if (sps_mode && p.keyframe) set_sps_colour(p.data, false, sps_mode == 601 ? 6 : 1, sps_mode == 601 ? 6 : 1, sps_mode == 601 ? 6 : 1);
      total_bytes += p.data.size();
      got++;
      if (fo) fwrite(p.data.data(), 1, p.data.size(), fo);
      timeout_ms = 0;
    }
  };

  for (int i = 0; i < frames; ++i) {
    if (realtime) {
      uint64_t due = t0 + uint64_t(i) * frame_period;
      uint64_t n = now_us();
      if (due > n) std::this_thread::sleep_for(std::chrono::microseconds(due - n));
    }
    uint8_t *buf = enc.acquire_input(1000, err);
    if (!buf) {
      fprintf(stderr, "acquire failed at frame %d: %s\n", i, err.c_str());
      return 1;
    }
    fill_frame(buf, cfg, L, i, solid, cr, cg, cb);
    if (idr_every && i && i % idr_every == 0) enc.request_idr();
    if (i == br_at && !enc.set_bitrate(br_to, err)) fprintf(stderr, "set_bitrate: %s\n", err.c_str());
    submit_us[i] = now_us();
    if (!enc.submit(L.size, uint64_t(i) * 1000, err)) {
      fprintf(stderr, "submit failed at frame %d: %s\n", i, err.c_str());
      return 1;
    }
    sent++;
    if (sync) {
      for (int w = 0; w < 500 && got < uint64_t(sent); ++w) if (!drain(2)) return 1;
    } else if (!drain(0)) return 1;
  }
  // wait for remaining packets
  for (int w = 0; w < 200 && got < uint64_t(sent); ++w) {
    if (!drain(10)) return 1;
  }
  uint64_t t1 = now_us();
  if (fo) fclose(fo);

  std::sort(lat_ms.begin(), lat_ms.end());
  double avg = 0;
  for (double v : lat_ms) avg += v;
  if (!lat_ms.empty()) avg /= lat_ms.size();
  double secs = (t1 - t0) / 1e6;
  printf("frames sent=%d received=%llu in %.2fs -> %.1f fps\n", sent, (unsigned long long)got, secs, got / secs);
  if (!lat_ms.empty())
    printf("latency ms: avg %.1f  p50 %.1f  p95 %.1f  max %.1f\n", avg, lat_ms[lat_ms.size() / 2], lat_ms[size_t(lat_ms.size() * 0.95)], lat_ms.back());
  printf("bytes=%llu  avg bitrate=%.0f kbps (at %d fps nominal)\n", (unsigned long long)total_bytes, got ? total_bytes * 8.0 / (got / double(cfg.fps)) / 1000.0 : 0.0, cfg.fps);
  printf("keyframes at frame idx:");
  for (int k : key_idx) printf(" %d", k);
  printf("\n");
  return got == uint64_t(sent) ? 0 : 3;
}
