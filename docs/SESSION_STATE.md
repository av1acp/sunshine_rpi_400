# SESSION STATE — resume point

**Session code:** `SUN400-261219-BE152F-E`  (verify: `tools/session-code.sh --verify SUN400-261219-BE152F-E`; new code for a new session: `tools/session-code.sh`)

To resume in a new chat: say the session code, point to repo `av1acp/sunshine_rpi_400`, and ask Claude to read this file + `docs/PHASE0.md`.
Never put tokens/secrets in this repo or in chat memory — use a fresh GitHub token per session and revoke it afterwards.

## Goal
Upstream LizardByte/Sunshine (stable tag `v2026.914.233613`) running on Raspberry Pi 400 (BCM2711, Debian 13 trixie, arm64, labwc/wlroots)
with *hardware* H.264 encoding via our own V4L2 M2M backend (own code, no third-party PRs). User does NOT compile on own machine -> free GitHub Actions arm64 CI (public repo, no credit card).

## Done
- Phase 0 probes on the Pi (see docs/PHASE0.md): HW encoder /dev/video11 works (720p ~127 fps, 1080p ~68 fps, no throttling); DMABUF import supported; CBR mode breaks STREAMON -> use VBR+bitrate; CMA is mostly used by desktop (free CMA fluctuates).
- Repo + CI: .github/workflows/build.yml builds upstream tag natively on `ubuntu-24.04-arm` inside debian:trixie, applies patches/*.patch, uploads .deb artifact and a public pre-release (build-2 = stock upstream .deb, patches: 0).
- Bug fixed: patch step used `ls` with nullglob (listed whole dir) -> now uses a bash array.
- CI timing of stock build (total 14m44s): disk cleanup 0:50, clone+submodules 2:15, deps 1:30, cmake 0:15, **compile ~9:18 (309 C++ files)**, package 0:04.

## Findings about Sunshine code (tag v2026.914.233613)
- Sunshine already has polymorphic `encode_session_t` in src/video.cpp with avcodec and nvenc (non-FFmpeg) implementations -> our V4L2 backend should be a third implementation (mirror nvenc path), not an FFmpeg wrapper.
- Upstream official release encoders on Linux: NVENC, VAAPI, Vulkan, software. No V4L2 M2M.

## Next steps
1. ~~Speed up CI~~ DONE (commit c4ba6a9): ccache via CMAKE_*_COMPILER_LAUNCHER env + actions/cache; warm run #5 = 4m32s total (container build 137s vs 729s cold). Remaining: upstream fetch 110s (could cache), deps in-container.
2. Download build-2 .deb on the Pi, `apt-get -s install` dry-run (not yet done; /home/pi/sunci on the Pi holds old CI logs only).
3. Phase 2.0 DONE -> see docs/PHASE2_DESIGN.md (key decision: construct v4l2 device directly in make_encode_device, no per-display hooks; system-memory capture only for Milestone A). Phase 2.1 next: standalone v4l2_encoder + test tool, then patch 0001. Phase 2: v4l2_encode_session_t in patches/0001-*.patch (direct V4L2: NV12 in, H.264 out, VBR, IDR on demand via force_key_frame, DMABUF import). Milestone A = CPU RGB->NV12; Milestone B = GPU (GLES/V3D) conversion into a CMA dma-buf, zero-copy.
4. Phase 4/5: tuning, systemd service, udev/uinput, firewall ports, rollback to stock .deb.

## Environment notes
- Pi is reached through an MCP shell connector whose tunnel URL changes; long foreground commands time out -> run long jobs with nohup in background and poll a file.
- Claude's sandbox cannot reach the GitHub log blob host (blob.core.windows.net); fetch job logs via the Pi instead.

## Update (Phase 2.1 done)
- v4l2 device layer + test tool verified on Pi (see docs/PHASE2_DESIGN.md section 8). Tool CI: .github/workflows/v4l2-tool.yml -> releases `v4l2enc-N`. Main build.yml ignores docs/tools/src/v4l2 pushes.
- Next: Phase 2.2 (NEON BGRA->NV12, then patch 0001 wiring into video.cpp).
- Pi has MCP (Tailfc895e): load via tool_search('start_process'); use interact_with_process (raw, empty input) to read output of running procs.
- Phase 2.2 DONE: NEON BGRA->NV12 bit-exact, 3.1 ms/frame @1080p on Pi (docs/PHASE2_DESIGN.md s.10). Next: Phase 2.3 = patch 0001 wiring into video.cpp.
- Phase 2.3: patch 0001 merged & CI-built (build-7); Sunshine on Pi finds h264_v4l2 encoder (probe passed). Installed build-7 .deb on the Pi; run manually (no systemd unit), config ~/.config/sunshine/sunshine.conf: encoder=v4l2, capture=wlr. Next: user pairs Moonlight -> end-to-end test.
- NOTE: token in chat is temporary (user revokes after work); never write it into the repo.
