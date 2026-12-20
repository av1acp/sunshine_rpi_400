# Phase 2.0 — Design note: V4L2 H.264 backend for Sunshine (tag v2026.914.233613)

Findings come from reading upstream source (line numbers are for this tag). Nothing here is compiled/tested yet.

## 1. How upstream dispatches encoders (src/video.cpp)
- `encode_session_t` (video.h) = abstract: `convert(img)`, `request_idr_frame()`, `request_normal_frame()`, `invalidate_ref_frames(first,last)`.
- Two implementations: `avcodec_encode_session_t` (~L430) and `nvenc_encode_session_t` (~L546, own non-FFmpeg path = our template).
- Dispatch is **dynamic_cast chains** in 4 places:
  1. `encode()` ~L1940 -> `encode_avcodec` / `encode_nvenc` (nvenc: `session.encode_frame(frame_nr)` -> `packet_raw_generic(data, index, idr)` -> `packets->raise`)
  2. `make_encode_session()` ~L2375
  3. `make_encode_device()` ~L2576 (via `encoder.platform_formats` dynamic_cast; avcodec/nvenc ask the *display* for a device)
  4. `encoders` vector ~L1449 (probe order; `software` last, has ALWAYS_REPROBE)
- Capture loop `encode_run` (~L2406): per frame -> `session->convert(*img)` then `encode(...)`; IDR requests come via mail `idr_events` -> `request_idr_frame()`; `invalidate_ref_frames_events` -> `invalidate_ref_frames()`.
- `validate_encoder` (~L3068) probes with 1080p60 configs: needs display with `encoder.platform_formats->dev_type`, `disp->is_codec_supported(...)`, `make_encode_device` + session + first packet must be IDR. Set `H264_ONLY` so HEVC/AV1 probes are skipped.
- `packet_raw_generic` (video.h ~L590) already exists for non-FFmpeg encoders: VUI check is skipped for non-avcodec packets.

## 2. Key design decision: do NOT touch per-platform display classes
avcodec/nvenc devices are created by `display_t::make_*_encode_device()` overrides in each capture backend (kms/wlgrab/pipewire/...).
For `mem_type_e::system` (CPU RGB frames, e.g. `wlr_ram_t`) no such device is needed: upstream's software encoder builds its own device in video.cpp.
=> our `make_encode_device()` branch constructs `v4l2_encode_device_t` **directly** (no display hook), requires `dev_type = mem_type_e::system`.
Result: works with every existing system-memory capture backend (wlr-screencopy, KMS ram, X11, portal) with zero changes in src/platform/linux/*grab.cpp.

## 3. Planned file/patch layout (patches/0001-*.patch)
| File | Change |
|---|---|
| `src/video.h` | `struct encoder_platform_formats_v4l2 : encoder_platform_formats_t` (dev_type=system, nv12) |
| `src/video.cpp` | `v4l2_encode_session_t` (mirror nvenc), `encode_v4l2()`, branches in `encode()`, `make_encode_session()`, `make_encode_device()`; `encoder_t v4l2 {...}` flags `H264_ONLY|PARALLEL_ENCODING`; add `&v4l2` before `&software` (Linux, ifdef) |
| `src/platform/linux/v4l2_encoder.{h,cpp}` (new) | raw V4L2 M2M device class: open, formats, controls, buffers, QBUF/DQBUF, IDR, bitrate |
| `cmake/compile_definitions/linux.cmake` | add the two files (+ `SUNSHINE_BUILD_V4L2`) |
Keep v4l2 code in its own files so the patch to video.cpp stays small and rebases easily onto newer upstream tags.

## 4. V4L2 device layer (v4l2_encoder.cpp)
- Node: auto-detect `V4L2_CAP_VIDEO_M2M_MPLANE` device whose CAPTURE side lists H264 (expect `/dev/video11`, driver bcm2835-codec); config override.
- OUTPUT queue: NV12 (Milestone A), WxH from client config, MMAP, N=4 buffers. CAPTURE queue: H264, MMAP, N=4.
- Controls (Phase 0 verified): `video_bitrate_mode=VBR` (NOT CBR: STREAMON fails), `video_bitrate`, `video_gop_size` (large), `repeat_sequence_header=1`, `h264_profile`/`h264_level`, QP min/max, no B-frames.
- Frame flow (synchronous like nvenc): `convert()` fills OUTPUT buffer -> `QBUF`; `encode_frame()` sets `force_key_frame` if requested, `poll()` CAPTURE with timeout, `DQBUF`, copy bytes into `std::vector<uint8_t>`, re-queue buffer; IDR flag from `V4L2_BUF_FLAG_KEYFRAME`.
- `invalidate_ref_frames()` -> not supported by HW -> just request IDR (same as nvenc fallback).
- Teardown: STREAMOFF both queues, munmap, close; resolution/bitrate change = full re-init.
- Resolution: width/height step 2, 32..1920. Client >1920 wide must be rejected at probe (return failure so Sunshine falls back / client picks lower).

## 5. Milestones
- **A (first working)**: CPU BGRA(img_t, pixel_pitch 4) -> NV12 using NEON-friendly loop (or swscale: already linked). Colorspace from `encode_device_t::colorspace` (rec709, limited range default).
  - A0 shortcut to test on the Pi: set OUTPUT format to BGR3/RGB3 (firmware does colour conversion; CPU only drops alpha). Unknown: which matrix/range firmware applies -> compare colours; keep only if correct.
- **B (zero-copy)**: needs a capture path that yields dma-buf on a non-VAAPI/CUDA display (upstream vram paths are tied to vaapi/cuda `mem_type_e`), i.e. new `mem_type_e::dmabuf` handling in wlgrab/kmsgrab + GLES/V3D RGB->NV12 into a CMA dma-buf, then `V4L2_MEMORY_DMABUF`. Do only after A works and CPU/latency numbers show it is needed. Cheaper intermediate (B'): one memcpy of RGB into a CMA dma-buf and let firmware convert.

## 6. Risks / open questions (verify on Pi, not assumed)
1. CMA pressure (free CMA 1–27 MB seen): 4+4 buffers at 1080p NV12 ≈ 3 MB each OUTPUT + CAPTURE sizes; may need `cma-<N>` overlay. Make buffer count configurable.
2. Does firmware set VUI colour/range correctly? Sunshine sends colorspace separately; check Moonlight output colours.
3. Is wlr-screencopy on labwc delivering SHM frames fast enough at 1080p60 (CPU copy + convert on Cortex-A72)? Measure capture fps independent of encode.
4. `validate_encoder` / `probe_encoders` may contain more avcodec-specific assumptions than seen (L3266–3440 not fully read yet).
5. Sunshine web-UI/config: add `encoder = v4l2` name so it can be forced; auto-probe order must not break stock behaviour on other hardware (guard with `#ifdef __linux__` and a runtime check that the V4L2 device exists).

## 7. Next concrete steps (2.1)
1. Read remaining probe code (L3266–3440) + `config.cpp` encoder option handling.
2. Write `v4l2_encoder.{h,cpp}` standalone, plus a tiny test tool (CI-built) that encodes a synthetic NV12 stream to a .h264 file -> run on the Pi to validate the device layer before integrating with Sunshine.
3. Then wire into video.cpp as patch 0001.

## 8. Phase 2.1 results (measured on the Pi 400, tool release v4l2enc-N, driver bcm2835-codec 6.18.50)
Device layer `src/v4l2/v4l2_encoder.{h,cpp}` + `tools/v4l2enc_test.cpp` work. Findings:
- Node `/dev/video11` is **multiplanar** M2M. Input formats incl. NV12, BGR3/RGB3, `BGR4`, `AB24`, YUYV...
- **STREAMON failed with ESRCH** until fixed: H.264 level must fit the stream's macroblock rate. 1080p60 under level 4.0 is rejected (`S_PARM` fps=60 on OUTPUT). Fix = auto level (<=245760 MB/s -> 4.0, else 4.2) and set level BEFORE the fps hint. 24/30 fps worked with 4.0.
- **GOP**: `video_gop_size` is accepted/read back but the firmware ignores it (IDR every 60 frames). `h264_i_period` is the effective control (verified: keyframes only at 0 and 300 with 300). On-demand IDR via `force_key_frame` works.
- Rate control: VBR + fps hint gives target bitrate accurately (15 Mbps target -> 15008 kbps, 1080p60 realtime, 600/600 frames, 36 C, no throttling).
- Throughput (as fast as possible, includes the tool's synthetic frame generation): 1080p NV12 ~72 fps, BGR4 ~65 fps.
- Encoder pipeline latency (submit -> packet): ~33 ms avg at 1080p60 realtime (p95 ~39 ms) ~ 2 frames. Phase 4 should look for lower-latency settings.
- First packet has SPS+PPS+IDR (repeat_sequence_header works); level reported 4.2 by ffprobe.
- **Colour (decoded with ffmpeg, solid colours)**:
  - NV12 path with our CPU BT.709 limited conversion: matches expected 709 within +-1 (red 62/102/240, green 172/42/26, blue 32/240/118).
  - Firmware RGB->YUV conversion uses **BT.601 limited** regardless of the V4L2 colorspace fields (driver echoes 709, firmware ignores). VUI in the stream says bt709, so using it for a 709 stream shifts colours.
  - Byte order: use fourcc `AB24` (V4L2_PIX_FMT_RGBA32) for Sunshine's B,G,R,A memory: red decodes as red. `BGR4` swaps R/B.
  - Decision: use firmware conversion (AB24, zero CPU colour work) only when the negotiated Sunshine colourspace is rec601 limited; otherwise CPU NEON BGRA->NV12 with BT.709 (or the negotiated matrix/range).
- Pitfall: `wget -O file` truncates the existing binary when a download stalls; use a temp file + mv.

## 9. Next (2.2)
1. NEON BGRA->NV12 converter (709/601, limited/full) as a unit-testable function; benchmark on Pi at 1080p.
2. Wire `v4l2_encode_session_t` into video.cpp (patch 0001) per section 3, using `h264_i_period`, auto level, AB24 for rec601, NV12 otherwise.
3. CI copies `src/v4l2/*` into the upstream tree before building (single source of truth), patch only adds hooks + CMake lines.

## 10. Phase 2.2 results: NEON BGRA->NV12 (src/v4l2/bgra_to_nv12.{h,cpp}, tools/conv_bench.cpp)
- Q8 integer coefficients for BT.709/BT.601 x limited/full; 4:2:0 chroma = rounded 2x2 RGB average then converted.
- **NEON is bit-exact with the scalar reference** (checked in CI on the arm64 runner and on the Pi) for all 4 matrix/range combos; max error vs double-precision ideal ~1.3 levels.
- Pi 400 (Cortex-A72), 1080p: **scalar 17 ms, NEON 3.1 ms/frame** (~18% of one core at 60 fps). 4 threads were *slower* (3.6 ms, memory-bound + thread overhead) -> keep single-threaded.
- `bgra_to_nv12_rows()` exists for row-range splitting if ever needed. Requires even width/height.
- Pipeline decision unchanged: rec601-limited -> firmware (AB24), else NEON 709/601/full into the NV12 input buffer.

## 11. Next (2.3): patch 0001 wiring into upstream video.cpp (see section 3), CI copies src/v4l2/* into the upstream tree.

## 12. Phase 2.3 status: patch 0001 integrated, probe PASSES on the Pi (build-7)
- Patch `patches/0001-v4l2-hardware-h264-encoder.patch` (video.cpp hooks + linux.cmake) applies cleanly; our sources are copied from `src/v4l2/*` into the upstream tree by CI before `git apply`. Full CI build 3m40s (cold deps, warm ccache).
- On the Pi (labwc/wlroots, `capture = wlr`, `encoder = v4l2`): Sunshine logs `Found H.264 encoder: h264_v4l2 [v4l2]`, `PASSED supported`, `VUI_PARAMETERS supported`, HEVC/AV1/HDR/444 correctly unsupported. Web UI + mDNS come up.
- Gotchas found:
  - Default capture order tries `portalgrab` first and blocks on a xdg-desktop-portal permission dialog; use `capture = wlr` in sunshine.conf (until we change the default/order).
  - The .deb ships NO systemd unit; Sunshine is started manually: `XDG_RUNTIME_DIR=/run/user/1000 WAYLAND_DISPLAY=wayland-0 sunshine` (Phase 5: write a proper user unit).
  - Probe runs several test configs (display+EGL init each) -> noisy log, harmless.
  - Captured frame size must equal stream size (no scaling yet): convert() logs an error and fails otherwise -> client must use 1920x1080 on this display.
  - SPS from the HW encoder has bitstream_restriction (num_reorder=0, max_dec_frame_buffering=1) but NO colour description (video_signal_type_present=0): check client colours; may need SPS injection later.
- Remaining for 2.3: real Moonlight end-to-end test (pairing is done by the user via https://<pi>:47990), then measure CPU/latency (Phase 4).

## 13. Phase 2.3 field results (real Moonlight stream, Pi 400, Android client over Wi-Fi) and the latency analysis
First end-to-end stream works (1080p60 request, picture + colours ok after SPS colour injection, see s.8/9). Smoothness was poor. Measured:
- Encoder is NOT the bottleneck: hardware ~20-21 ms submit->packet, pipelined; our convert ~3-5 ms (NEON). Sync-per-frame design capped fps (~45 @1080p) -> replaced by async receiver thread (build-10).
- Whole machine CPU-saturated while streaming YouTube in Brave: idle avg 6.8% (min 0.6%) of 4 cores. Brave ~160-170% (VP9 software decode; YouTube stats showed 1029/2572 frames dropped by Brave itself), Sunshine ~95%:
  `video::capture` 48% (!), audio::encode 16%, pipewire/pulse ~30%, session::video 10%, labwc 17%.
- Why capture is expensive: this Sunshine's `wlr_ram_t` captures via **DMA-BUF -> EGL import -> glGetTextureSubImage readback** (src/platform/linux/wlgrab.cpp). Sunshine allocates the GBM BO itself (`gbm_bo_create_with_modifiers2(..., GBM_BO_USE_RENDERING)` in wayland.cpp) -> on this Pi the modifier is Broadcom UIF (0x700000000000006, tiled), so the CPU cannot read it directly. ~17 ms CPU per captured frame.
- `gbm_map_test` (tools/): `GBM_BO_USE_LINEAR` works (modifier 0x0) BUT CPU reads of a mapped GBM dma-buf are slow: ~13 ms per 1080p frame (600 MB/s, write-combined mapping). So "mmap + NEON convert" only saves ~20% vs GL readback. Not worth it alone.
- Renicing Sunshine threads to -10 (CAP_SYS_NICE cap exists but Sunshine logs it cannot use it): small improvement only. Wi-Fi power save was ON (disabled at runtime with `iw dev wlan0 set power_save off`; resets on reboot). Pi uses wlan0 2.4 GHz (ch 11), eth0 down.
- Sunshine's "Frame processing latency" (75-300 ms) includes waiting for the next damaged frame (capture timestamp is taken when the capture cycle starts), so it overstates real lag; use Moonlight's overlay for true host/network/decode numbers.
- Pi state: CMA total 512 MB but only ~22 MB free during desktop use (dma_heap: linux,cma / vidbuf_cached / system; user pi is in group video).

### Options to reduce CPU (not implemented yet)
A. Quick, no code: lower the Pi desktop to 1280x720 (readback/convert cost /2.25) and stream 720p; test with a light workload (no VP9 video).
B. True zero-copy: Sunshine allocates LINEAR XRGB8888 buffers from the CMA dma-heap (contiguous), passes them to the compositor through zwp_linux_dmabuf (screencopy target), and hands the same fds to the V4L2 encoder as `V4L2_MEMORY_DMABUF` OUTPUT buffers (AB24; firmware RGB->YUV is BT.601 -> declare matrix 601 in the SPS we already patch). CPU never touches pixels. Needs: CMA enlarged (`dtoverlay=vc4-kms-v3d,cma-<N>` in config.txt + reboot), a feasibility test that the encoder imports heap buffers and that labwc renders into them, ring of >= in-flight buffers, new capture plumbing in wlgrab/wayland.cpp.
C. Reduce audio cost (Opus + pipewire ~45% of a core): option to disable/lower audio.
