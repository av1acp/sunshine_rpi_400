# SESSION STATE (read this first)

**Latest session code:** `SUN400-261223-A08B38-V`  (verify: `tools/session-code.sh --verify SUN400-261223-A08B38-V`; make a new code for a new session: `tools/session-code.sh`)
Previous code: `SUN400-261219-BE152F-E`

To resume in a new chat: say the session code, repo `av1acp/sunshine_rpi_400`, and ask Claude to read this file + `docs/PHASE2_DESIGN.md` (sections 8-13 hold all measurements). The user wants: **full hardware video acceleration for Sunshine on Raspberry Pi 400** (user replies in Hinglish; always answer in Hinglish). A temporary GitHub token is given by the user in chat each time - never store it.

## Where we stopped (end of session SUN400-261223-A08B38-V)
DONE and verified on the Pi 400:
- CI (ccache): ~4.5 min builds. Workflows: `build.yml` (Sunshine .deb -> release `build-N`), `v4l2-tool.yml` (test tools -> release `v4l2enc-N`).
- Hardware H.264 encoder via V4L2 (`src/v4l2/v4l2_encoder.*`): 1080p60, level auto (4.2 for 1080p60), i_period control (gop_size is ignored by firmware), VBR bitrate accurate, async packet receiver thread, thread-safe, ~20 ms hardware latency pipelined.
- NEON BGRA->NV12 (`bgra_to_nv12.*`) bit-exact, 3.1 ms/frame; SPS colour injection (`sps_vui.*`) verified by ffprobe.
- Patch `patches/0001-v4l2-hardware-h264-encoder.patch` (video.cpp hooks + wayland.h/.cpp + wlgrab.cpp + linux.cmake). Our files in `src/v4l2/*` are copied into the upstream tree by CI. Sunshine on the Pi finds `h264_v4l2 [v4l2]`, real Moonlight (Android) streams the desktop (1080p60, colours ok after SPS fix).
- Zero-copy (Option B) code written, CI build-12 OK and installed on the Pi, probe passed with `ZERO-COPY dma-buf` message: pooled CMA dma-bufs (`dmabuf_pool.*`), compositor screencopy renders into them, encoder imports fd (V4L2 DMABUF external mode), firmware RGB->YUV (BT.601, declared in SPS). Feasibility proven separately: encoder imports CMA heap buffers, pixel data correct.

NOT YET VERIFIED (next steps, in order):
1. **End-to-end zero-copy stream with real Moonlight** (never tested live): start Sunshine, connect Moonlight 1920x1080@60, check log for `[wlgrab] zero-copy capture enabled`, `[wayland] zero-copy capture:` warnings, `v4l2 stats`, picture + colours (client may ignore SPS 601 -> colour shift; if so consider env/override). 
2. Measure CPU (`top -H`): expect `video::capture` thread to drop from ~48% to a few %.
3. Fix/handle: **CMA free fluctuates wildly (22 MB .. 265 MB .. 372 kB)**; zero-copy needs ~8 x 8.3 MB. If `dmabuf pool` allocation fails the v4l2 encoder probe fails. Investigate who holds CMA (Brave/compositor/leaked V4L2 buffers?), consider fewer pool buffers (6) or `cma-size` bytes param. NOTE: overlay param `cma-768` is INVALID (max predefined `cma-512`, default already 512 MB); config.txt was restored to the original `dtoverlay=vc4-kms-v3d`. Valid larger form would be `dtoverlay=vc4-kms-v3d,cma-size=<bytes>` (only /boot/firmware/config.txt may be edited, with user permission).
4. Stream scaling: client resolution != display resolution (e.g. 720p) currently fails (black screen, "scaling is not implemented"). Fix options: only offer display resolution, or implement scaling (zero-copy path cannot scale with the CPU).
5. Audio uses ~45% of a core (Opus + pipewire): consider options to lower it.
6. Phase 5 (productization): systemd user unit (the .deb ships none), udev/permissions, default `capture = wlr` (portalgrab blocks on a dialog), CSRF origins for the web UI, persistent Wi-Fi power-save off (resets on reboot; 2.4 GHz Wi-Fi, eth0 down), rollback instructions.

## Pi runtime facts (for the next session)
- Pi 400, Debian trixie, kernel 6.18 rpt, labwc (wlroots), HDMI-A-2 1920x1080 monitor, MCP server "Tailfc895e MCP" reaches the Pi (load with tool_search `start_process`; tools: start_process, interact_with_process, read_process_output ...). /tmp is cleared on reboot: keep work in `~/v4l2t` (tools, .debs), `~/sun-test` (logs).
- Run Sunshine manually: `XDG_RUNTIME_DIR=/run/user/1000 WAYLAND_DISPLAY=wayland-0 setsid nohup sunshine > ~/sun-test/runN.log 2>&1 < /dev/null &` (wait for ports to free after `pkill -x sunshine`). Config `~/.config/sunshine/sunshine.conf`: `encoder = v4l2`, `capture = wlr`, `min_log_level = 1`, `csrf_allowed_origins = https://192.168.1.103:47990,https://192.168.5.242:47990`. Web UI https://192.168.1.103:47990 (user set credentials himself).
- `/usr/bin/sunshine` caps must stay `cap_sys_admin,cap_sys_nice=p` (a `setcap` without cap_sys_admin removes it; restore with `sudo setcap cap_sys_admin,cap_sys_nice+p /usr/bin/sunshine`).
- Download release assets with `wget -T 30 -t 1 -O file.new URL && mv` (a stalled `wget -O file` truncates the old file).
- Wi-Fi power save: `sudo iw dev wlan0 set power_save off` (not persistent).
- Findings: YouTube in Brave uses VP9 software decode (~170% CPU, drops frames by itself); test smoothness with lighter workloads.

## Live zero-copy test (2026-12-24, build-12)
- video::capture CPU ~48% -> ~4%; Sunshine total ~70-85% and fluctuating (audio ~18%, session/stream threads). Stream 36-46 fps of 60; encode submit->packet ~30 ms avg (spikes 200 ms).
- User saw tearing + laggy mouse. Suspected: wlroots `ready` before GPU finished; V4L2 ignores implicit fences. Fix: poll(POLLIN) on the dma-buf in convert(); stats line shows "GPU fence pending". NOT verified live.
- CMA free 184-228 MB during test, no alloc failures. v3d GEM BOs (desktop clients, /sys/kernel/debug/dri/0/bo_stats) cause the fluctuation; Sunshine pool = 8x8.3 MB, held even when idle.
- Open: fps < 60, CPU fluctuation, release pool when idle. Use `sudo -n` (MCP root=true asks a password). Monitor: ~/sun-test/mon.sh <out>.

## Automated loopback test (2026-12-25, build-13 = fence fix)
- Headless client: release `moonlight-client-2` (moonlight-embedded built in debian:trixie by workflow moonlight-test-client.yml). Run: `LD_LIBRARY_PATH=. ./moonlight-embedded stream 127.0.0.1 -app Desktop -1080 -fps 60 -platform fake -viewonly`. Needs `-viewonly` (no gamepad mapping file). Pairing: web creds are only hashed in state, so a test cert was added to named_devices as `AUTOTEST-claude` (scripts ~/sun-test/autotest-add-client.sh / -del-client.sh; Sunshine must be stopped while editing). Test driver: ~/sun-test/autotest.sh <tag> <secs>.
- RESULT: the GPU fence race was real. With the light load (ffplay 320x180 scaled fullscreen) the GPU write was still pending on ~100% of frames, wait avg ~24 ms. With heavier desktop load ~50-60% of frames, wait ~10-13 ms.
- fps with fence wait: 35-38 fps (light load), 24-26 fps (heavy load: load avg 10+). Before the fix 40-46 fps but with torn frames. encode submit->packet 23-25 ms (light). Frame processing latency avg ~57 ms.
- Bottleneck is now the GPU screencopy copy (~24 ms per 1080p XRGB frame, v3d). Ideas: keep 2+ screencopy requests in flight (pipelining), smaller capture size, damage-based skipping, check if labwc renders the copy at vblank.
- CPU: arm clock fixed 1.8 GHz (ondemand), no throttling -> governor NOT the cause of fluctuation. Audio is: Sunshine audio thread 15-22% + pipewire ~17% + pipewire-pulse ~13%. A root `usbip` process (not ours) spiked to ~95% of a core once.
- CMA: free dropped to ~60 MB while ffplay + stream ran (v3d BOs ~250 MB + dma-bufs ~180 MB); no allocation failures.

---
# HISTORY (older notes from earlier sessions)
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
