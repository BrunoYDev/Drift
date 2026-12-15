# Drift HDR Color Contract (Phase E1)

> [!NOTE]
> Phase E1 establishes the reference math, typed color signal metadata, FFmpeg stream/frame metadata extraction, project-level HDR10 opt-in persistence, and an explicit export safety guard. Phase E2 ([hdr-e2-decode-preview.md](hdr-e2-decode-preview.md)) adds 10-bit decode preservation, live frame/stream metadata resolution, CUDA/GL 10-bit import with 10-bit software fallback, CPU reference conversion, and temporary preview-only SDR tone mapping. The compositor working space (E3), HDR encode (E4), and native HDR output (E7) remain separate.

## 1. Initial Supported HDR Contract

Only **HDR10** is supported in the initial HDR contract:

- **Color primaries:** ITU-R BT.2020 (`ColorPrimaries::Bt2020`, CICP `9`)
- **Transfer function (EOTF):** SMPTE ST 2084 / ITU-R BT.2100 PQ (`ColorTransfer::Pq`, CICP `16`)
- **Matrix coefficients:** ITU-R BT.2020 non-constant luminance (`ColorMatrix::Bt2020Ncl`, CICP `9`)
- **Sample range:** Narrow / limited (`ColorRange::Limited`)
- **Bit depth:** 10 bits per component (`bitDepth == 10`)

Any other combination (including HLG `ARIB STD-B67`, BT.2020 constant luminance, PQ with full range, PQ at 8-bit or 12-bit, BT.2020 primaries without PQ, or incomplete PQ tags) is explicitly classified as `ColorSignalKind::Unsupported` rather than silently coerced to HDR10 or SDR.

## 2. Reference Math (`src/engine/color/HdrColorMath.h`)

- **Linear HDR working space:** Absolute luminance in $\text{cd/m}^2$ (nits), `[0, 10000]` for ST 2084 PQ (`kPqPeakNits = 10000.0`).
- **SMPTE ST 2084 PQ (`pqToNits`, `nitsToPq`):** Rejects non-finite and out-of-domain inputs (`std::nullopt`) to prevent hidden clipping or double EOTF application.
- **SDR transfer distinction (`bt1886ToLinear`, `srgbToLinear`):**
  - `SdrTransfer::Bt1886`: ITU-R BT.1886 reference display EOTF ($L = V^{2.4}$, $L_B = 0, L_W = 1$) for Rec.709 SDR video.
  - `SdrTransfer::Srgb`: IEC 61966-2-1 piecewise transfer ($V/12.92$ for $V \le 0.04045$, $((V + 0.055)/1.055)^{2.4}$ otherwise) for sRGB graphics/media.
- **Diffuse SDR white mapping (`sdrLinearToNits`, `sdr709ToLinear2020Nits`):** Maps normalized SDR white `1.0` to `203.0` $\text{cd/m}^2$ by default (`kDefaultSdrWhiteNits = 203.0`, ITU-R BT.2408). Applies the SDR EOTF once (no double EOTF).
- **Primary conversion (`linear709To2020`, `linear2020To709`):** D65 primary-derived $3\times 3$ matrices (ITU-R BT.709, BT.2020, BT.2087-0). Preserves out-of-gamut excursions (including negative values in `linear2020To709`) without silent clamping.
- **BT.2020 NCL Y'CbCr (`rgbPrimeToYcbcr`, `ycbcrToRgbPrime`):** Operates strictly on **nonlinear** $R'G'B'$ using $K_R = 0.2627$, $K_B = 0.0593$, $K_G = 1 - K_R - K_B$, preserving matrix excursions.
- **10-bit narrow-range quantization (`decodeLimited10`, `tryDecodeLimited10`, `encodeLimited10`):**
  - ITU-R BT.2100 Table 9 offsets/scales: luma `64..940` ($64 + 876 \cdot Y'$), chroma `64..960` ($512 + 896 \cdot C'$).
  - Non-finite inputs are always rejected (`std::nullopt`) under all policies.
  - Default `LimitedQuantizePolicy::RejectOutsideNominal` rejects values outside nominal `[0, 1]` / `[-0.5, 0.5]`.
  - `RejectOutsideCodeRange` preserves footroom and headroom while rejecting codes outside `[0, 1023]`.
  - `ClipToNominal` and `ClipToCodeRange` clip finite values only when explicitly requested.

## 3. Typed Signal Metadata & Resolution (`src/core/color/`, `src/engine/color/FFmpegColorMetadata.*`)

- `driftcore` holds pure Qt/C++20 metadata types (`ColorSignalMetadata`, `ProjectColorSettings`) with **zero FFmpeg dependency**.
- **No inference from bit depth alone:** An untagged 10-bit stream stays `ColorSignalKind::Unspecified` (never HDR10). A 10-bit Rec.709 stream classifies as `ColorSignalKind::Sdr`.
- **Static HDR metadata:** `MasteringDisplayMetadata` (SMPTE ST 2086) and `ContentLightLevelMetadata` (CTA-861.3 `MaxCLL`/`MaxFALL`) are stored as `std::optional` and remain `std::nullopt` unless explicitly present in the stream or frame; zeroed/empty side data is not fabricated into synthetic mastering bounds.
- **Stream vs. frame resolution (`resolveColorSignal`, `resolveStreamAndFrameColorSignal`):**
  1. Explicit frame tags (`AVFrame`) override stream tags (`AVStream`/`AVCodecParameters`) field-by-field.
  2. Missing frame tags fall back to stream tags.
  3. Contradictions between explicit stream and explicit frame values are recorded in `ColorResolutionResult::conflicts`.
  4. Missing tags in both stay `Unknown` and never invent HDR.

## 4. Media Probe, Asset Serialization & Refresh (`MediaProbe`, `MediaAsset`, `AssetLibrary`, `ProjectDiff`)

- `MediaProbe::probe` populates `StreamInfo::colorSignal` from `AVStream::codecpar` (including stream-level `AV_PKT_DATA_MASTERING_DISPLAY_METADATA` and `AV_PKT_DATA_CONTENT_LIGHT_LEVEL` side data).
- `MediaAsset::colorSignal` defaults to empty/unknown for legacy assets and is omitted from JSON when empty so legacy v32 assets remain byte-compatible.
- `AssetLibrary` propagates `colorSignal` on import (`buildProbedAsset`, `applyImportResult`), updates it on relink/refresh (`startReplaceProbe`, `startRefreshProbe`, `applyProbedSource`), and lazily backfills empty `colorSignal` when `ensureAudioPresence` probes a legacy asset.
- `ProjectDiff` ignores lazy initial population of `colorSignal` (matching `hasAudio`/`sourceSize`) while reporting subsequent changes as asset edits.

## 5. Project Opt-In, Versioning Policy, and Export Guard (`Project`, `Exporter`)

- **Default:** New and legacy v32 projects default to `ProjectColorMode::SdrRec709` (`sdrWhiteNits = 203.0`) and serialize at `version = 32` without new JSON keys (byte-compatible with v32).
- **HDR10 opt-in:** Enabling `ProjectColorMode::Hdr10Pq` is internal at E1 (no UI or MCP opt-in until the render/export pipeline supports HDR).
- **Version protection:** HDR10 projects serialize at `version = 10000` (`Project::kHdrMinVersion`) with `"colorMode": "hdr10_pq"` and `"sdrWhiteNits"`. Older builds and ordinary upstream versions below 10000 reject the reserved format rather than silently loading and dropping HDR intent. Conversely, `Project::fromJson` rejects any `<= 32` document carrying HDR10 settings, any unrecognized newer version, and reserved version 10000 lacking explicit HDR10 intent, and any unknown or malformed `"colorMode"` / `"sdrWhiteNits"`.
- **Export guard (`Exporter::run`):** Because HDR render/encode is not implemented in E1, `Exporter::run` explicitly fails with an unsupported error when `project.isHdr()` is true rather than silently exporting an HDR project as SDR.

## 6. Public Standards Referenced

- **SMPTE ST 2084:** High Dynamic Range Electro-Optical Transfer Function of Mastering Reference Displays (PQ)
- **SMPTE ST 2086:** Mastering Display Color Volume Metadata Supporting High Luminance and Wide Color Gamut Images
- **CTA-861.3:** HDR Static Metadata Extension
- **ITU-R BT.2020-2:** Parameter values for ultra-high definition television systems
- **ITU-R BT.2100-2:** Image parameter values for high dynamic range television (PQ & narrow-range 10-bit Table 9)
- **ITU-R BT.2087-0:** Colour conversion from Recommendation ITU-R BT.709 to Recommendation ITU-R BT.2020
- **ITU-R BT.2408-5:** Operational practices in HDR television production (203 $\text{cd/m}^2$ reference diffuse white)
- **ITU-R BT.1886:** Reference electro-optical transfer function for flat panel displays used in HDTV studio production
- **IEC 61966-2-1:** Default RGB colour space — sRGB
- **ITU-T H.273 (CICP):** Coding-independent code points for video signal type identification

## E1 audit hardening

Reserved fork project version 10000 avoids foreseeable upstream collisions (reference main already v50); a future fork migration must use a separate explicit version and retain the upstream format baseline. Unknown hardware surface depth is invalid (`-1`), never silently inherited from stream; actual HW frames resolve their `AVHWFramesContext::sw_format`. RGB identity matrix is recognized for SDR. Invalid explicit JSON static metadata and malformed bit depth fail classification rather than inventing HDR. Mastering coordinates must be nondegenerate and physically plausible. Empty/invalid FFmpeg static side data is discarded rather than fabricated. Lazy color backfill currently occurs only during the existing audio-presence probe; already-probed legacy assets require refresh or frame/stream resolution during E2.
