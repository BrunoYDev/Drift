# E7 — Native HDR preview capability and fallback

## Decision

**Keep the existing tone-mapped SDR preview; do not enable PQ tagging on the editor window.** HDR10 project composition and export remain linear Rec.2020 RGBA16F / HEVC Main 10 PQ. Preview display mode does not determine project/export color settings. E7 is approved under the fallback condition in the roadmap, **not** as a native HDR preview delivery.

On the tested stack (Nobara KDE Wayland, Qt 6.11.3, GeForce RTX 2060 SUPER, NVIDIA 620.85.02), a real display advertises CTA static HDR/PQ support (AOC 27G50F, EDID desired maximum ~417.7 cd/m², not a calibrated measurement). KWin advertises wp_color_manager_v1 v3 with PQ and BT.2020. Its enabled output target report was 640 cd/m² with 410 cd/m² reference; this is compositor metadata, not a physical luminance measurement.

| Real Wayland Qt Quick test | Desktop HDR off | Desktop HDR on |
|---|---|---|
| OpenGL default SDR surface | 8/8/8 RGB, SDR swapchain | 8/8/8 RGB, SDR swapchain |
| OpenGL requesting BT.2100 PQ and 10 bits | PQ image description accepted by Wayland; actual GL framebuffer 8/8/8; HDR10/scRGB swapchain unsupported | Same result |
| Vulkan requesting BT.2100 PQ and 10 bits | HDR10/scRGB formats reported supported; actual Qt Quick swapchain remains SDR | Same result |

Requesting a color space is not proof of an HDR backbuffer. The Qt Quick editor's upstream OpenGL shared-context path directly presents the compositor texture; changing to Vulkan currently forces a readback path, and the default Qt Quick swapchain is still SDR. An actual native HDR implementation would require controlling a verified HDR swapchain, a PQ or scRGB presentation conversion, alpha/UI color mapping, output capability changes, and GPU interop/performance validation. Do not relabel SDR pixels as PQ, do not force a private swapchain format into an existing Qt Quick frame loop, and do not switch the user's compositor settings permanently.

Qt reference: https://doc.qt.io/qt-6/qsurfaceformat.html and https://doc.qt.io/qt-6/qrhiswapchain.html. Standalone probe: tools/hdrlab/qt-wayland-hdr.cpp (uses version-specific QRhi headers for capability inspection, deliberately not part of the editor build).

## Local validation

- HDR and wide-gamut were originally disabled; temporary HDR-on probe followed by restore of both settings, with independent watchdog.
- Offline NVENC export of the same copied HDR project with display HDR on and off: identical decoded YUV420P10 pixel SHA-256, and matching Main 10, BT.2020 NCL, PQ, limited signaling.
- Installed HDR Lab r3, real Wayland OpenGL window, original 4K60 HDR source read-only, full preview for 20 seconds: playhead 19.984 s, seek and clean exit. Telemetry delivered 58.6 frames/s, 0 reported drops, 21 coalesces, CUDA interop. Displayed/refresh telemetry unavailable (zero in this render loop); do not claim a physical presentation rate. No colorimeter/visual HDR mastering claim or long-duration guarantee. HDR project copy checksum preserved.
- Existing project settings, export dialog and scopes already explicitly identify the SDR preview. No new binary behavior or recompilation was necessary.
- Current downloaded core effect packages drop_shadow and long_shadow reported unsupported layout:padding (require a later Drift). They are skipped rather than pretending to load. Record for the requested post-plan upstream compatibility assessment, not an E7 change.

E8 remains the long-run final acceptance; evaluation/integration of the newer official release is scheduled after finishing the plan, per user direction.
