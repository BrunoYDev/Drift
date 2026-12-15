#pragma once

#include "core/base/Time.h"
#include "core/color/ColorSignalMetadata.h"
#include "engine/color/FFmpegColorMetadata.h"

#include <QList>
#include <QMetaType>

#include <memory>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
}

// Resolves the effective pixel format of an AVFrame: AVHWFramesContext::sw_format for
// hardware surfaces, or AVFrame::format for system-memory frames.
inline AVPixelFormat effectiveFramePixelFormat(const AVFrame *frame)
{
    if (!frame)
        return AV_PIX_FMT_NONE;
    const auto fmt = static_cast<AVPixelFormat>(frame->format);
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(fmt);
    if (desc && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
        if (frame->hw_frames_ctx && frame->hw_frames_ctx->data
            && frame->hw_frames_ctx->size >= sizeof(AVHWFramesContext)) {
            return reinterpret_cast<const AVHWFramesContext *>(frame->hw_frames_ctx->data)->sw_format;
        }
        return AV_PIX_FMT_NONE;
    }
    return fmt;
}

inline int pixelFormatBitDepth(AVPixelFormat fmt)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(fmt);
    if (!desc || desc->nb_components <= 0)
        return 0;
    return desc->comp[0].depth > 0 ? desc->comp[0].depth : 0;
}

// A decoded preview frame still owned as an AVFrame: hardware surfaces stay in the
// decoder pool, software frames stay in their original (or NV12 / 10-bit P010/YUV420P10)
// system-memory buffers. The GL importer samples this on the compositor's GL thread — nothing
// here is packed for CPU upload.
struct PreviewVideoFrame
{
    std::shared_ptr<AVFrame> frame;
    // Display-matrix rotation the GL convert shader applies (0/90/180/270). The
    // stored frame is coded-orientation; displayWidth/Height swap on 90/270.
    int rotation = 0;
    int colorspace = AVCOL_SPC_UNSPECIFIED;
    int colorRange = AVCOL_RANGE_UNSPECIFIED;
    int chromaLocation = AVCHROMA_LOC_UNSPECIFIED;
    // Effective surface/pixel format (AVHWFramesContext::sw_format for HW frames).
    AVPixelFormat effectivePixFmt = AV_PIX_FMT_NONE;
    // Live stream+frame resolved color signal metadata (never derived from cached asset tags).
    drift::ColorSignalMetadata colorSignal;
    drift::ColorSignalKind colorKind = drift::ColorSignalKind::Unspecified;
    QList<drift::ColorConflictField> colorConflicts;
    bool fromHardwareDecode = false;
    // Where the frame sits on the reader's timeline and how long the stream's frames last, when the
    // reader that produced it knows (-1 and 0 otherwise). Neighbour reads for source-unit effects
    // step from these instead of guessing the media's grid.
    drift::TimeUs ptsUs = -1;
    drift::TimeUs frameDurUs = 0;

    // VAAPI and VideoToolbox surfaces live in data[3] and leave data[0] null, so testing
    // data[0] alone rejected every one of them — and ClipReader reads that rejection as a
    // decoder failure and disables hardware decode for the rest of the reader's life.
    //
    // data[3] is not a pointer either: for VAAPI it is a VASurfaceID cast to one, and id 0 is
    // a legal surface that iHD hands out first. So what says a hardware frame holds a surface
    // is the buffer reference, not either data slot.
    bool isValid() const
    {
        if (!frame || frame->width <= 0 || frame->height <= 0)
            return false;
        if (isHardware())
            return frame->buf[0] != nullptr;
        return frame->data[0] != nullptr;
    }

    int codedWidth() const { return frame ? frame->width : 0; }
    int codedHeight() const { return frame ? frame->height : 0; }

    int displayWidth() const
    {
        return (rotation == 90 || rotation == 270) ? codedHeight() : codedWidth();
    }
    int displayHeight() const
    {
        return (rotation == 90 || rotation == 270) ? codedWidth() : codedHeight();
    }

    bool isHardware() const
    {
        if (!frame)
            return false;
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
        return desc && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL);
    }

    AVPixelFormat resolvedPixelFormat() const
    {
        if (effectivePixFmt != AV_PIX_FMT_NONE)
            return effectivePixFmt;
        return effectiveFramePixelFormat(frame.get());
    }

    int containerBitDepth() const
    {
        const AVPixelFormat fmt = resolvedPixelFormat();
        if (fmt == AV_PIX_FMT_NONE && isHardware())
            return -1;
        return pixelFormatBitDepth(fmt);
    }

    int bitDepth() const
    {
        const int cDepth = containerBitDepth();
        if (cDepth < 0)
            return cDepth;
        if (cDepth > 0 && colorSignal.bitDepth > 0 && cDepth < colorSignal.bitDepth)
            return cDepth;
        if (colorSignal.bitDepth > 0)
            return colorSignal.bitDepth;
        return cDepth;
    }

    bool isTenBitOrMore() const
    {
        return containerBitDepth() >= 10 && bitDepth() >= 10;
    }

    bool isHdr10() const
    {
        return colorKind == drift::ColorSignalKind::Hdr10
               && containerBitDepth() >= 10
               && bitDepth() == 10
               && colorSignal.transfer == drift::ColorTransfer::Pq;
    }
};

inline bool pixelFormatHasAlpha(AVPixelFormat fmt)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(fmt);
    return desc && (desc->flags & AV_PIX_FMT_FLAG_ALPHA);
}

inline void avFrameDeleter(AVFrame *f)
{
    av_frame_free(&f);
}

inline void populatePreviewFrameMetadata(PreviewVideoFrame &out,
                                         const AVFrame *src,
                                         const drift::ColorSignalMetadata &streamSignal = {})
{
    if (!src)
        return;
    out.chromaLocation = src->chroma_location;
    out.effectivePixFmt = effectiveFramePixelFormat(src);
    const drift::ColorResolutionResult res = drift::resolveStreamAndFrameColorSignal(streamSignal, src);
    out.colorSignal = res.resolved;
    out.colorKind = drift::classifyColorSignal(res.resolved);
    out.colorConflicts = res.conflicts;
    if (out.colorKind == drift::ColorSignalKind::Hdr10) {
        out.colorspace = AVCOL_SPC_BT2020_NCL;
        out.colorRange = AVCOL_RANGE_MPEG;
    } else {
        out.colorspace = src->colorspace;
        out.colorRange = src->color_range;
    }
}

// Clones `src` (refs hardware buffers, copies nothing) and snapshots colour/rotation/metadata.
inline PreviewVideoFrame makePreviewFrame(const AVFrame *src,
                                          int rotation,
                                          const drift::ColorSignalMetadata &streamSignal = {})
{
    PreviewVideoFrame out;
    if (!src)
        return out;
    AVFrame *clone = av_frame_clone(src);
    if (!clone)
        return out;
    out.frame.reset(clone, avFrameDeleter);
    out.rotation = rotation;
    populatePreviewFrameMetadata(out, src, streamSignal);
    return out;
}

// Takes ownership of `owned` and snapshots colour/rotation/metadata.
inline PreviewVideoFrame takePreviewFrame(AVFrame *owned,
                                          int rotation,
                                          const drift::ColorSignalMetadata &streamSignal = {})
{
    PreviewVideoFrame out;
    if (!owned)
        return out;
    out.frame.reset(owned, avFrameDeleter);
    out.rotation = rotation;
    populatePreviewFrameMetadata(out, owned, streamSignal);
    return out;
}

Q_DECLARE_METATYPE(PreviewVideoFrame)
