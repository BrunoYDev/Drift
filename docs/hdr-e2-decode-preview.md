# Drift HDR Phase E2: Decode & Preliminary Preview

> [!NOTE]
> Phase E2 implements scoped HDR10 10-bit decode, live metadata resolution, CPU reference conversion to linear Rec.2020 absolute nits, isolated CUDA/OpenGL 10-bit texture import with software 10-bit fallback, and temporary preview-only deterministic SDR tone mapping. Native HDR display output (E7), HDR compositor/effect working space (E3), HDR export/encode (E4), and UI/MCP HDR project activation remain separate and disabled.

## 1. E2.1 Pipeline Inventory & Architectural Design

### Existing SDR Path vs. E2 HDR10 Path

1. **Probe (`src/engine/decode/probe/MediaProbe.cpp`)**
   - Reads stream-level CICP color tags (`primaries`, `transfer`, `matrix`, `range`), `bitDepth`, and static HDR side data (`AV_PKT_DATA_MASTERING_DISPLAY_METADATA`, `AV_PKT_DATA_CONTENT_LIGHT_LEVEL`) into `StreamInfo::colorSignal`.
   - **Live metadata rule:** Playback/decode never trusts cached `MediaAsset::colorSignal` alone. `ClipReader::open()` reads live `AVStream` metadata and resolves every decoded `AVFrame` via `resolveStreamAndFrameColorSignal(m_streamColorSignal, frame)`.

2. **Decode (`src/engine/decode/readers/ClipReader.cpp`, `ClipReaderWorker.cpp`, `ClipReaderPool.cpp`)**
   - Legacy SDR 8-bit path remains untouched (`NV12` / `RGBA` -> `kNv12FragShader` / `kRgbaRotateFragShader`).
   - Legacy SDR tags outside the strict HDR10/Rec.709 contract (e.g. BT.601 `SMPTE170M` / `BT470BG`, full-range `YUVJ*`) continue on the legacy SDR path without rejection.
   - **NVDEC capability & 10-bit surface selection (`HwAccel`, `hwGetFormat`, `openHardwareDecoderWith`):**
     - `drift::hwaccel::queryDecoderCapabilityForDevice` resolves `cuvidGetDecoderCaps` against the selected CUDA context (`cuCtxPushCurrent_v2` / `cuCtxPopCurrent_v2`) to distinguish `Supported`, `Unsupported`, and `Unknown` without GPU-name hardcoding or error inference. Only confirmed `Unsupported` (e.g. AV1 on Turing) skips NVDEC proactively and routes cleanly to software decode with a recorded `lastHardwareCapabilitySkip()` diagnostic; `Unknown` preserves cross-platform behavior.
     - `hwGetFormat` validates `AVHWFramesContext::sw_format` against `qMax(expectedBitDepth, pixelFormatBitDepth(sw_pix_fmt))`. If a hardware decoder offers an 8-bit `NV12` surface for a `>= 10`-bit stream, `ClipReader` refuses truncation and falls back to 10-bit software decoding.
     - `scaleHwFrame` / `ensureHwScaler` preserves `P010LE` / `P016LE` bit depth (`format=p010le` or size-only args, never `:format=nv12`) and verifies the scaled `AVHWFramesContext::sw_format` did not truncate bit depth; otherwise it bypasses VPP scaling and keeps full-resolution 10-bit surfaces.
   - **Software 10-bit fallback (`softwareFrameToPreview10Bit`):**
     - Preserves `AV_PIX_FMT_P010LE`, `AV_PIX_FMT_P016LE`, and `AV_PIX_FMT_YUV420P10LE` at decode size via `av_frame_clone()` without `NV12` or `RGBA8888` truncation.
     - When downscaling is required for a smaller preview box, `sws_scale` targets `AV_PIX_FMT_P010LE` (never `NV12`) and preserves `AVFrame` color properties and HDR static side data via `av_frame_copy_props`.
     - VAAPI 10-bit frames (`sw_format != AV_PIX_FMT_NV12`) are downloaded on the decode thread and routed through `softwareFrameToPreview10Bit`.

3. **Typed Frame Contract (`src/engine/decode/readers/PreviewVideoFrame.h`)**
   - `PreviewVideoFrame` carries:
     - `frame` (`std::shared_ptr<AVFrame>`, owning either the GPU surface pool ref or system-memory 10-bit planes)
     - `effectivePixFmt` (live `AVHWFramesContext::sw_format` for HW frames, `AVFrame::format` for SW frames)
     - `chromaLocation` (`AVFrame::chroma_location` preserved for 4:2:0 chroma siting)
     - `colorSignal` (resolved live stream + frame `ColorSignalMetadata`), `colorKind`, and `colorConflicts`
     - `fromHardwareDecode` flag, `rotation`, `colorspace`, `colorRange`, `ptsUs`, `frameDurUs`
   - An 8-bit frame (or HW frame with `sw_format == NV12` or unknown `-1` depth) is never silently labeled `Hdr10`.

4. **GPU Import & Upload (`src/engine/gpu/GlRuntime.cpp`)**
   - **Capability gate for CUDA 10-bit GL interop (`importCudaP010`):**
     - Requires NVIDIA OpenGL vendor (`GL_VENDOR` contains `"NVIDIA"`), non-software renderer (explicitly rejects `llvmpipe`/software GL), `GL_R16` + `GL_RG16` support (Desktop GL >= 3.3 or `GL_EXT_texture_norm16`), valid `cuGraphicsGLRegisterImage` / `cuMemcpy2DAsync_v2` driver symbols, `AV_PIX_FMT_CUDA` with `sw_format` `P010LE` or `P016LE`, and verified `glTexImage2D(..., GL_R16 / GL_RG16, ...)` with no GL error.
     - Maps Y (`w * 2` bytes/row) and validates UV pitch `linesize[1] >= uvW * 4` before copying `uvW * 4` bytes per chroma row on FFmpeg's `CUstream`, unmaps, and runs `cuStreamSynchronize(stream)` before GL sampling.
     - Any failure records an explicit `zeroCopyDeclineReason` / `fallbackReason` and falls back cleanly to 10-bit software upload (never 8-bit).
   - **Software 10-bit upload fallback (`upload10BitPlanesPbo`):**
     - `P010LE` / `P016LE`: uploads `uint16_t` Y and UV planes directly via fenced PBO ring (`kVideoPboCount = 16`) into `GL_R16` + `GL_RG16` (or `GL_R16F` + `GL_RG16F` half-float on GLES without `GL_EXT_texture_norm16`).
     - `YUV420P10LE`: packs LSB 10-bit samples (`<< 6`) and interleaves `U`/`V` directly into the mapped PBO in one pass with zero intermediate allocation and odd-dimension support (`uvW = (w + 1) / 2`, `uvH = (h + 1) / 2`).
     - Render target uses `GL_RGBA16F` when `GlRuntime::supportsFloatTargets()` is available.

5. **CPU Reference & Temporary SDR Preview Tone Mapping (`src/engine/color/HdrColorMath.h`, `HdrFrameConverter.*`, `GlRuntime.cpp`)**
   - **CPU reference (`convertFrameToLinearRec2020Nits`):**
     - Unpacks `P010LE`, `P016LE`, and `YUV420P10LE` honoring byte strides (`linesize`), odd dimensions, and `AVChromaLocation` siting.
     - Applies E1 `decodeLimited10` -> `ycbcrToRgbPrime` -> single `pqToNits` (`[0, 10000]` cd/m², no double PQ) -> `LinearRec2020Frame`.
   - **Temporary SDR preview tone map (`hdrPreviewToneMapToSdr` & `__yuv10__` shader):**
     - Preview-only; never mutates the cached `PreviewVideoFrame` or `AVFrame`.
     - Deterministic curve anchored to `kDefaultSdrWhiteNits = 203.0`:
       - Linear below knee $k = 0.5$ ($x = \max(R, G, B) / 203.0 \le 0.5$, i.e. $\le 101.5\text{ cd/m}^2$).
       - Smooth $C^1$ soft-knee compression above $k$: $x' = k + (1 - k)\frac{x - k}{(1 - k) + (x - k)}$ (maps $203\text{ nits} \to 0.75$, $1000\text{ nits} \to 0.949$, $10000\text{ nits} \to 0.995$).
       - Hue-preserving maxRGB scaling in linear Rec.2020 -> `linear2020To709` (BT.2087-0) -> luminance-preserving gamut clamp for negative Rec.709 excursions -> IEC 61966-2-1 sRGB OETF.
     - `ClipReader::readVideoFrameAt` also routes HDR10 frames through `convertHdr10FrameToPreviewSdrQImage` so CPU-fallback preview, thumbnails, and clip preview match the GPU preview.

6. **Bounded Caches & Telemetry (`ClipReader`, `GlRuntime`, `GpuCompositor`, `DiagnosticsProbe`, `PlaybackDiagnostics`)**
   - `GlRuntime::m_uploadSlots` (`kMaxUploadSlots = 8`) keys slots by `(width, height, UploadPrecision)`.
   - `GlRuntime::m_videoSourceLru` (`kMaxCachedVideoSources`) keys cached targets by frame pointer, rotation, color metadata, bit depth, and chroma siting.
   - `GlRuntime::VideoPreviewTelemetry` (snapshotted/restored by `drift::diag::ProbeScope`) records `sourceBitDepth`, `uploadBitDepth`, `pixelFormat`, `colorSignal`, `uploadPath`, `toneMapMode`, `fallbackReason`, `importLatencyMs`, `isHardwareDecode`, and `hasColorConflicts`.

## 2. Reproducible Validation Commands (Isolated SDK)

> [!IMPORTANT]
> Do not build inside the source repository. Use an out-of-tree / isolated SDK build directory.

### Headless Build & Unit / Synthetic Fixture Tests

```bash
# Configure & build in an isolated build directory (example path outside source repo)
cmake -S "<SOURCE_DIR>" -B "<BUILD_DIR>" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build "<BUILD_DIR>" --target tst_hdrcolormath tst_hdrmetadata tst_hdrdecode tst_mediaprobe tst_core tst_engine benchhdr benchcomposite

# Run E1 + E2 headless tests (use xvfb-run for GL tests on headless hosts)
QT_QPA_PLATFORM=xcb xvfb-run -a -s "-screen 0 1280x1024x24" \
  ctest --test-dir "<BUILD_DIR>" --output-on-failure \
  -R "^(Core|HdrColorMath|HdrMetadata|MediaProbe|HdrDecode|Engine)$"
```

### Real-GPU Supervisor Validation (Isolated XWayland Profile)

Run on the target machine with an NVIDIA GPU + XWayland/X11 session (never on `llvmpipe`):

```bash
# 1. Run real-GPU capability & pixel-proof gate (fails if software GL, non-NVIDIA, or 10-bit fallback occurs)
DRIFT_REQUIRE_REAL_GPU=1 QT_QPA_PLATFORM=xcb \
  "<BUILD_DIR>/tests/tst_hdrdecode" nvdecP010CudaGlInteropCapability

# 2. Run HDR10 + SDR synthetic benchmark & capability report (1080p60 & 4K60 -> 1080p preview)
QT_QPA_PLATFORM=xcb "<BUILD_DIR>/tools/benchhdr" --require-real-gpu

# 3. Run E0-comparable SDR baseline benchmarks (same scenario/settings)
QT_QPA_PLATFORM=xcb DRIFT_BENCH_SINGLE=1 DRIFT_BENCH_TEXTURE=1 \
  "<BUILD_DIR>/tools/benchcomposite" "<CLIP_A>" "<CLIP_B>" 0.5
QT_QPA_PLATFORM=xcb DRIFT_BENCH_TEXTURE=1 \
  "<BUILD_DIR>/tools/benchcomposite" "<CLIP_A>" "<CLIP_B>" 1.0
```

## 3. E2 Gates & Remaining Hardware Validation

- **Verified in code / synthetic tests:** Typed frame contract, live stream+frame metadata resolution, no NV12/RGBA8888 truncation on 10-bit decode/scale/upload, P010/P016/YUV420P10 packing, chroma siting, odd strides/dimensions, CPU reference conversion, deterministic preview tone mapping, telemetry & bounded caches, legacy SDR preservation, and E1 export guard.
- **Requires supervisor real-GPU execution (cannot be claimed from `llvmpipe`):**
  - Real NVDEC `P010` / `P016` decode + `cuda-interop` `GL_R16`/`GL_RG16` zero-copy upload with `DRIFT_REQUIRE_REAL_GPU=1` and `benchhdr --require-real-gpu`.
  - Real-GPU SDR regression measurement against E0 baselines (`50.9/49.0` GUI, `47.68` single bench, `21.74` stress; threshold `<= 10%` regression) and 1080p60 HDR10 preview throughput.
