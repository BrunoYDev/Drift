# E8 — Final release validation (HDR Lab 0.9.4-hdr.r3)

Validated 2026-12-26/27 on the actual installed experimental Flatpak
org.cutwire.Drift.HdrLab, RTX 2060 SUPER 8 GiB, KDE Wayland. The tested
binary is E6 (c83ae848); E7 added documentation and an independent surface
probe. R3 OSTree: 8c69cfc179973119d4a698e292c8acc5690ad5d25ceee587e8a3cf6ab625af4c.
The official app remained at its prior system commit. No rebuild, hardware
or display setting changes, external agents, upload of private media, or
upstream integration were necessary.

## Evidence and gates

- CTest 54/54 (80 s); real GPU compositor 12/12 and export 6/6,
  no failures or skips. Add-on install, marketplace manifest and search
  passed on the installed package.
- Actual Wayland GUI, full-quality preview of the original 3840x2160 HDR
  recording for 480 seconds, isolated copy with only its track muted
  (not a change to the source). Playhead reached 469.546 s at the last
  periodic sample; session closed normally. Playback telemetry reported
  58.4 delivered FPS, zero reported drops, 167 coalesced frames, CUDA
  interop, composite 0.81/1.50 ms, 240-sample window. Physical display and
  refresh counters were unavailable, so this is not a full-session
  rendered-FPS distribution or a measurement of monitor refresh.
  GPU total VRAM peak 2594 MiB including other processes; Drift RSS
  760.1–765.2 MiB across 45 process samples after warm-up. No notable
  sustained growth in this workload. Earlier E2 repeatable SDR workloads
  regressed 3.92% / 2.15% (within the 10% target); E8 reran regression
  tests, not the same original comparative throughput benchmark.
- Practical timeline: split, crossfade 0.5 s, brightness, saturation,
  text, undo/redo, save-as, reopen and validate (zero issues). The 6 s
  edited export passed independent FFmpeg/FFprobe/container/SPS checks:
  360 frames, 3840x2160, 60 fps, 126 s render. Incompatible HDR masks
  and plugin paths remain explicitly guarded per E5, not asserted to
  support HDR just because the application offers them in SDR.
- Entire real recording: 478.2154 s, original VFR 28324 frames, avg
  ~59.23 fps, explicit project/export CFR 60; input has -180 degree
  display-matrix rotation, output normalizes orientation into pixels.
  Export 28693 frames, 478.216667 s, HEVC NVENC Main 10 yuv420p10le,
  limited range, BT.2020 non-constant luminance, ST2084 PQ; AAC LC
  478.215 s, stream duration difference 1.667 ms. Output size
  1,931,042,634 bytes. Export took 10030.9 s (2h47m11s, ~2.86 fps),
  followed by complete error-free FFmpeg decode with -xerror.
  Independent SPS/VUI and MP4 colr/nclx verification passed.
- Five source/output 10-bit luminance and audio samples at 0, 120,
  240, 360, 470 s: mean Y code difference <=0.56, pixel MAE
  0.56–7.04 codes, audio RMS difference <=0.09 dB. VFR-to-CFR sample
  timing and lossy encoding mean these are indicative comparisons,
  not bit-exact fidelity or proof of per-frame lip sync.
- Source first decoded frames contain HDR10+ dynamic metadata and
  mastering display/content light metadata. R3 is an HDR10 PQ
  workflow; it does not preserve HDR10+ dynamic metadata and does not
  emit mastering display or MaxCLL/MaxFALL. No values invented.
  The result has real 10-bit PQ imagery and verified PQ signalling,
  not an SDR image merely retagged; HDR10+ preservation is out of scope.
- Original test project checksum and pre-existing desktop patch
  unchanged. Full logs and private video outputs remain on the
  user's machine only, outside Git.

## Practical release limitations and rollback

Preview is explicitly SDR tone-mapped because native Qt/Wayland PQ
surface was not viable in E7. It is independent of actual HDR export.
Basic editing controls work within the E5 compatibility matrix; use
SDR or a compatible effect where an HDR route is refused. AV1 HDR is
not required on this GPU; do not silently pretend an unavailable
encoder exists. Use HEVC Main 10 for HDR; no promise of real-time
4K60 export. Do not use the fork's experimental HDR project format
as an interchange format for the unmodified official app. Back up
projects before changing versions.

The installed R3 package stays alongside the official one. To roll
back the Lab alone to the E6 validated previous packaging revision:

    flatpak update --user --commit=788b32eeaa3596728c99fcae083d02adbb6da1b94680d85c904d1026341b9de3 org.cutwire.Drift.HdrLab

Return to local current revision:

    flatpak update --user org.cutwire.Drift.HdrLab

Preserve the local hdrlab-local repository and isolated profile. No
automatic YouTube or other publication; user can manually validate
playback on a compatible HDR screen/service if desired.
This is acceptance for the planned personal-use HDR Lab scope, not
certification of native HDR preview, all effects, exact parity with
FilmCraft, or all external services. The E7 fallback and E5 guards
are explicit accepted limits. Follow-up: upstream update/conflict
evaluation is separate; no upstream merge in E8.
