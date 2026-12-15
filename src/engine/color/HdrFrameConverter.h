#pragma once

#include "core/color/ColorSignalMetadata.h"
#include "engine/color/HdrColorMath.h"

#include <QImage>
#include <QList>
#include <QString>

#include <vector>

struct AVFrame;

namespace drift::hdr {

// Decoded CPU working frame in linear Rec.2020 absolute luminance (cd/m^2, nits).
struct LinearRec2020Frame
{
    int width = 0;
    int height = 0;
    // Interleaved RGBA floats: RGB in linear Rec.2020 nits ([0, 10000] for HDR10), A = 1.0.
    std::vector<float> rgbaNits;
    ColorSignalMetadata signal;
    QList<ColorConflictField> conflicts;
    int actualBitDepth = 0;
    int chromaLocation = 0;

    bool isValid() const
    {
        return width > 0 && height > 0
               && rgbaNits.size() == size_t(width) * size_t(height) * 4u;
    }
};

// Returns 4:2:0 chroma sample offset in chroma-index units relative to (x * 0.5, y * 0.5).
// Shared between the CPU reference converter and the GPU YUV10 shader so siting stays identical.
void chromaSitingOffset(int chromaLocation, double *offsetX, double *offsetY);

// Computes normalized chroma texture affine (uv_chroma = uv_luma * scale + offset) for 4:2:0.
void chromaSitingUvTransform(int chromaLocation, int codedW, int codedH,
                             float *scaleX, float *scaleY,
                             float *offsetX, float *offsetY);

// CPU reference conversion from a software AVFrame (P010LE, P016LE, YUV420P10LE, NV12, YUV420P)
// to linear Rec.2020 absolute luminance (cd/m^2, nits) via E1 HdrColorMath.
// - Rejects hardware frames, unsupported pixel formats, invalid strides, and 8-bit frames labeled HDR10.
// - Supports odd dimensions and arbitrary byte strides (linesize).
// - Applies PQ EOTF once (no double PQ).
bool convertFrameToLinearRec2020Nits(const AVFrame *frame,
                                    const ColorSignalMetadata &streamSignal,
                                    LinearRec2020Frame &out,
                                    QString *errorOut = nullptr,
                                    double sdrWhiteNits = kDefaultSdrWhiteNits);

// Temporary deterministic SDR preview tone mapping from linear Rec.2020 nits -> sRGB RGBA8888.
QImage toneMapLinearRec2020ToSdrQImage(const LinearRec2020Frame &linear,
                                       double sdrWhiteNits = kDefaultSdrWhiteNits);

// Scales (in 10-bit P010LE when resize is needed), converts via CPU reference to linear Rec.2020 nits,
// tone maps for preview-only SDR display, and applies display rotation.
QImage convertHdr10FrameToPreviewSdrQImage(const AVFrame *frame,
                                           const ColorSignalMetadata &streamSignal,
                                           int targetWidth,
                                           int targetHeight,
                                           int rotation,
                                           QString *errorOut = nullptr,
                                           double sdrWhiteNits = kDefaultSdrWhiteNits);

} // namespace drift::hdr
