#pragma once

#include "core/color/ColorSignalMetadata.h"

struct AVCodecParameters;
struct AVFrame;
struct AVStream;

namespace drift {

// Maps FFmpeg stream/codecpar and decoded AVFrame color tags + HDR static side data
// into core ColorSignalMetadata. Missing tags stay Unknown / std::nullopt; 10-bit depth
// alone never infers HDR.
ColorSignalMetadata colorSignalFromCodecParameters(const AVCodecParameters *par);
ColorSignalMetadata colorSignalFromStream(const AVStream *stream);
ColorSignalMetadata colorSignalFromFrame(const AVFrame *frame);

// E2 frame-tag resolver: prefers explicit AVFrame tags/side data over stream-level
// ColorSignalMetadata and records any explicit contradictions.
ColorResolutionResult resolveStreamAndFrameColorSignal(const ColorSignalMetadata &streamSignal,
                                                       const AVFrame *frame);

} // namespace drift
