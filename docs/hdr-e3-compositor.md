# Drift HDR Phase E3: Linear Rec.2020 Float Compositor

> [!NOTE]
> Phase E3 builds on the Phase E1 color contract ([hdr-color-contract.md](hdr-color-contract.md)) and Phase E2 10-bit decode/interop foundation ([hdr-e2-decode-preview.md](hdr-e2-decode-preview.md)). It introduces an explicit linear Rec.2020 absolute-nits floating-point compositing pipeline (`GL_RGBA16F` on GPU, float/double CPU reference) for `ProjectColorMode::Hdr10Pq` projects while preserving legacy SDR (`ProjectColorMode::SdrRec709`) bit-for-bit and keeping E4 HDR export, E5 blanket effects rewrite, and E7 native HDR display output disabled.

## 1. E3.1 Render Domain Inventory & Downconversion Boundaries

### Working Color Domains

1. **Legacy SDR (`GpuScene::ColorSpace::SdrRec709`, default for `ProjectColorMode::SdrRec709`)**
   - **Working pixels:** Nonlinear sRGB / Rec.709 `[0.0, 1.0]` in `GL_RGBA8` FBOs.
   - **Shaders & blends:** Unchanged `__nv12__`, `__rgba_rotate__`, `__mediacodec__`, `__layer__`, `__layer_blend__`, `runPipeline`, Skia Ganesh `kRGBA_8888_SkColorType`, and `GL_RGBA8` `m_presentRing`.
   - **HDR10 clips in an SDR project:** Retain E2 preview-only tone mapping (`kYuv10FragShader` with `u_outputLinearNits = 0.0`, `u_isHdr10Pq = 1.0`, `toneMapMode = "hdr10-preview-sdr"`).

2. **HDR Compositor (`GpuScene::ColorSpace::HdrLinearRec2020Nits`, for `ProjectColorMode::Hdr10Pq`)**
   - **Working pixels:** Linear-light ITU-R BT.2020 primaries, D65 white point, **direct absolute luminance in $\text{cd/m}^2$ (nits)** (`1.0 == 1.0 cd/m²`, ST 2084 nominal domain `[0.0, 10000.0]`).
   - **GPU format & precision (`GL_RGBA16F`):** IEEE 754 binary16 half-float per channel (`8 bytes/pixel` color attachment).
     - Max representable finite value: `65504.0` (10,000 nits peak uses ~15.3% of range, avoiding overflow during intermediate blends).
     - Normal binary16 range: `[2^-14, 65504]` (`~6.1035e-5` to `65504.0`), 10 explicit + 1 implicit mantissa bits (`~0.098%` worst-case relative step):
       - At `203.0` nits (ITU-R BT.2408 diffuse SDR white): ULP = `0.125` nits.
       - At `1000.0` nits: ULP = `0.5` nits.
       - At `10000.0` nits: ULP = `8.0` nits.
     - Subnormal binary16 range: `[5.96e-8, 6.10e-5)` nits.
   - **Alpha representation:**
     - `GlTarget::premultiplied` tracks straight vs premultiplied state explicitly.
     - Canvas accumulation and mipmap filtering operate in **premultiplied linear Rec.2020 nits** (`GL_ONE, GL_ONE_MINUS_SRC_ALPHA`, `out_rgb = src_rgb_premul + dst_rgb_premul * (1.0 - src_a)`).
     - SDR graphics (`QImage`, Skia `VectorPainter` text/subtitles) are **un-premultiplied in sRGB first**, converted via IEC 61966-2-1 sRGB EOTF to linear Rec.709, scaled by `sdrWhiteNits` (default `203.0`), transformed via `linear709To2020`, and **re-premultiplied in linear light** before entering `GL_RGBA16F` targets.

### Complete Downconversion & Precision Boundaries

| Stage | SDR Project (`SdrRec709`) | HDR Project (`Hdr10Pq`) | Guard / Invariant |
| --- | --- | --- | --- |
| **Bake cache (`FrameCompositor::prepareFromBake`)** | Allowed (8-bit NV12/H.264) | **Disabled** (`returns false`) | Prevents 8-bit SDR bake substitution in HDR |
| **Proxy substitution (`resolveVideoRead`)** | Allowed when `options.allowProxies` | **Disabled** (`allowProxies && !isHdr`) | Prevents 8-bit SDR proxy substitution in HDR |
| **10-bit decode (`ClipReader`, `HwAccel`)** | `P010LE`/`P016LE`/`YUV420P10LE` or CUDA `P010` | Same 10-bit preservation; refuses 8-bit `NV12` surface | `hwGetFormat` + `advanceVideoTo` + `scaleHwFrame` refuse truncation |
| **10-bit GL upload (`GlRuntime`)** | CUDA `GL_R16`/`GL_RG16` or PBO `R16`/`RG16` (`R16F`/`RG16F` on GLES) | Same `GL_R16`/`GL_RG16` (`R16F`/`RG16F` on GLES) | `u_sampleScale = 65535/65472` preserves exact 10-bit codes |
| **10-bit YUV->RGB (`kYuv10FragShader`)** | PQ EOTF + `hdrPreviewToneMapToSdrVec` -> `RGBA16F`/`RGBA8` | PQ EOTF **once**, NO tone map, NO SDR clamp -> mandatory `GL_RGBA16F` | Fails cleanly if `!supportsFloatTargets()` |
| **8-bit SDR video (`NV12`/`VAAPI`/`D3D11`/`MediaCodec`/`RGBA`)** | `RGBA8` nonlinear `[0, 1]` | `__nv12_hdr__` / `__rgba_rotate_hdr__` / `__mediacodec_hdr__` -> BT.1886/sRGB EOTF once -> `sdrWhiteNits` -> `linear709To2020` -> `GL_RGBA16F` | Separate shaders keep SDR path untouched |
| **Still images & Skia SDR text/subtitles** | `RGBA8` premul/straight sRGB | `__sdr_to_hdr__` (unpremul sRGB -> sRGB EOTF once -> `sdrWhiteNits` -> `linear709To2020` -> premul linear) -> `GL_RGBA16F` | No gamma-space alpha fringing |
| **Crop / Straighten / Mipmap / Isolated / Nested** | `RGBA8` FBOs | All `GL_RGBA16F` (`floatColor = true`), shader crop (no `glBlitFramebuffer` float restriction) | Zero intermediate 8-bit quantization |
| **Dissolve (`crossfade`)** | `transitions/crossfade/main.frag` (`RGBA8`) | `__hdr_dissolve__` (`mix(A_premul, B_premul, p)`) in `GL_RGBA16F` | Energy-conserving linear-light mix |
| **Unsupported HDR paths** | Legacy SDR path | **Explicitly rejected** (clip/lane effects, shader anims, non-`crossfade` transitions, non-`Normal` blend modes, masks/cutouts, `Adjustment`/`Shape`/`Vector`/`Pdf`/`Model3d`/`Procedural`/`Composite` nested scenes, `editorView`, `BackgroundKind::Blur`, `Unsupported` color signal, non-float GL) | Never silently runs SDR shaders or truncates to `RGBA8` |
| **Float readback / E4 handoff** | N/A | `GpuCompositor::renderLinearRec2020` / `FrameCompositor::compositeLinearRec2020At` -> `LinearRec2020Frame` (`glReadPixels GL_RGBA GL_FLOAT`, un-premultiplied) | No tone map, no clamp above SDR white |
| **Preview / `QImage` output (`renderToTexture`, `render`)** | Direct `RGBA8` `presentRing` / `readTarget` | Post-composition `__hdr_preview_tonemap__` (`hdrCanvas` `RGBA16F` -> `presentRing` / `sdrCanvas` `RGBA8`) | Tone mapping occurs strictly **after** composition |
| **Export (`Exporter::run`, `beginExportNv12`)** | Legacy BT.709 NV12/SDR export | **Blocked** (`Exporter::run` & `beginExportNv12` reject HDR) | E4 remains disabled until HDR encode phase |

## 2. E3.2–E3.5 Architecture & E2 Residual Fixes

- **Scene Color Contract (`GpuScene`):** Carries `ColorSpace` (`SdrRec709` vs `HdrLinearRec2020Nits`), `sdrWhiteNits`, and `unsupportedReason`.
- **Single Source of Math Truth:** `HdrColorMath.h` / `HdrFrameConverter.h` / `HdrReferenceCompositor.h` implement the CPU float/double reference (PQ EOTF, BT.1886 / sRGB EOTF, BT.709 / BT.2020 primary transforms, linear-light Porter-Duff over, linear-light dissolve, post-composition preview tone map) matching `kHdrColorGlslLib` in `GlRuntime.cpp`.
- **E4 Handoff & Post-Composition Preview:**
  - `FrameCompositor::compositeLinearRec2020At` / `GpuCompositor::renderLinearRec2020` deliver an un-premultiplied `LinearRec2020Frame` (`rgbaNits`, no tone map, no clamp above SDR white).
  - `GpuCompositor::renderToTexture` / `render` keep `m_presentRing` and returned `QImage` in SDR `RGBA8` by running `__hdr_preview_tonemap__` on the composited `hdrCanvas` **after** composition completes.
- **Bounded GPU Resources, Thread Ownership & Telemetry:**
  - All GL work executes on `GlRuntime`'s dedicated `DriftGL` thread (`rt.exec`).
  - `m_targetPool` tracks `RGBA16F` targets at `8 bytes/pixel` against `targetPoolMax` / `targetPoolMiB`.
  - `m_videoSourceLru` (`kMaxCachedVideoSources = 4` / `2` on Android) keys cached video targets on color domain (`hdrLinearRec2020`, `sdrWhiteNitsMilli`) and `floatColor` so SDR and HDR composites never cross-contaminate cached targets.
  - `m_presentRing` remains `RGBA8` (`kPresentRingSize = 3`, `kPresentStreams = 2`), fed post-composition by `__hdr_preview_tonemap__`.
  - `GlRuntime::memoryTelemetry()` and `GpuCompositor::memoryTelemetry()` expose live counts and byte totals across target pools, image upload cache, video source LRU cache, PBO/upload slots, and presentation ring.
- **Pertinent E2 Residual Guards & Telemetry Fixes Addressed:**
  - Persistent CUDA interop decline reasons (`m_cudaDeclineReason`, `m_cuda10DeclineReason`) so once `m_cudaImportFailed` / `m_cuda10ImportFailed` latches, telemetry preserves the real decline reason instead of clearing it on subsequent frames.
  - `m_videoSourceLru` cache hits restore `VideoPreviewTelemetry` and `premultiplied` state instead of serving stale zeroed telemetry or mismatched alpha state.
  - Non-HW software decode uploads clear `zeroCopyDeclineReason` (`noteZeroCopyDecline(QString())`).
  - `ClipReader::hwGetFormat` guards `request` null dereference before checking `request->maxSurfaces`, and `ClipReader::advanceVideoTo` checks `qMax(m_streamColorSignal.bitDepth, pixelFormatBitDepth(sw_pix_fmt))` when verifying 10-bit HW surface depth against stream bit depth.

## 3. Reproducible Validation Commands (Isolated SDK)

> [!IMPORTANT]
> Do not build inside the source repository. Use an out-of-tree / isolated build directory managed by the supervisor.

### Headless Build & Unit / Synthetic Fixture Tests

```bash
cmake -S "<SOURCE_DIR>" -B "<BUILD_DIR>" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build "<BUILD_DIR>" --target tst_hdrcolormath tst_hdrmetadata tst_hdrdecode tst_hdrcompositor tst_engine benchhdr benchcomposite

# Run all 53 test groups (52 baseline + HdrCompositor) or targeted HDR + Engine suites
QT_QPA_PLATFORM=xcb xvfb-run -a -s "-screen 0 1280x1024x24" \
  ctest --test-dir "<BUILD_DIR>" --output-on-failure \
  -R "^(Core|HdrColorMath|HdrMetadata|HdrDecode|HdrCompositor|MediaProbe|Engine)$"
```

### Real-GPU Supervisor Validation (NVIDIA + X11/XWayland, never `llvmpipe`)

```bash
# 1. E2 + E3 real-GPU pixel & interop proof (strictly fails on software GL or fallback)
DRIFT_REQUIRE_REAL_GPU=1 QT_QPA_PLATFORM=xcb \
  "<BUILD_DIR>/tests/tst_hdrdecode" nvdecP010CudaGlInteropCapability
DRIFT_REQUIRE_REAL_GPU=1 QT_QPA_PLATFORM=xcb \
  "<BUILD_DIR>/tests/tst_hdrcompositor" realNvidiaHdrCompositorProof

# 2. E2 + E3 throughput, RAM/VRAM, latency, and GUI delivery benchmark
# Scenarios: sdr_1080p60, hdr10_1080p60, hdr10_4k60_1080p,
#            hdr10_e3_1080p60, hdr10_e3_mixed_text_dissolve_1080p60, hdr10_e3_gui_delivery_1080p60
QT_QPA_PLATFORM=xcb "<BUILD_DIR>/tools/benchhdr" --require-real-gpu

# 3. E2-comparable SDR baseline regression check (<= 10% threshold)
QT_QPA_PLATFORM=xcb DRIFT_BENCH_SINGLE=1 DRIFT_BENCH_TEXTURE=1 \
  "<BUILD_DIR>/tools/benchcomposite" "<CLIP_A>" "<CLIP_B>" 0.5
QT_QPA_PLATFORM=xcb DRIFT_BENCH_TEXTURE=1 \
  "<BUILD_DIR>/tools/benchcomposite" "<CLIP_A>" "<CLIP_B>" 1.0
```

## 4. Explicit Limitations (Deferred to Subsequent Phases)

- **E4 (HDR10 Export):** `Exporter::run` and `GpuCompositor::beginExportNv12` explicitly reject `Hdr10Pq` projects.
- **E5 (HDR Effects / Color Tools / Transitions / Nested Composites):** Clip/lane effects, shader intro/outro animations, non-`Normal` blend modes, non-`crossfade` transitions, masks, `Adjustment`/`Shape`/`Vector`/`Pdf`/`Model3d`/`Procedural`/`Composite` clips, `BackgroundKind::Blur`, and `editorView` are explicitly rejected in HDR mode (while legacy SDR nested composites remain preserved).
- **E7 (Native HDR Display Surface):** Preview window (`m_presentRing` -> QML `PreviewItem`) remains 8-bit SDR post-composition tone-mapped output (`toneMapMode = "post-composite-sdr"`), not native 10-bit PQ/scRGB swapchain presentation.
