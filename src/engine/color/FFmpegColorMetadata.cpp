#include "engine/color/FFmpegColorMetadata.h"

extern "C" {
#include <libavcodec/codec_par.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
}

#include <cmath>
#include <limits>

namespace drift {

namespace {

bool isYuvjPixelFormat(AVPixelFormat fmt)
{
    switch (fmt) {
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUVJ422P:
    case AV_PIX_FMT_YUVJ444P:
    case AV_PIX_FMT_YUVJ440P:
    case AV_PIX_FMT_YUVJ411P:
        return true;
    default:
        return false;
    }
}

ColorPrimaries mapPrimaries(AVColorPrimaries primaries)
{
    switch (primaries) {
    case AVCOL_PRI_RESERVED0:
    case AVCOL_PRI_UNSPECIFIED:
    case AVCOL_PRI_RESERVED:
        return ColorPrimaries::Unknown;
    case AVCOL_PRI_BT709:
        return ColorPrimaries::Bt709;
    case AVCOL_PRI_BT2020:
        return ColorPrimaries::Bt2020;
    default:
        return ColorPrimaries::Unsupported;
    }
}

ColorTransfer mapTransfer(AVColorTransferCharacteristic trc)
{
    switch (trc) {
    case AVCOL_TRC_RESERVED0:
    case AVCOL_TRC_UNSPECIFIED:
    case AVCOL_TRC_RESERVED:
        return ColorTransfer::Unknown;
    case AVCOL_TRC_BT709:
        return ColorTransfer::Bt709;
    case AVCOL_TRC_IEC61966_2_1:
        return ColorTransfer::Srgb;
    case AVCOL_TRC_SMPTE2084:
        return ColorTransfer::Pq;
    default:
        return ColorTransfer::Unsupported;
    }
}

ColorMatrix mapMatrix(AVColorSpace space)
{
    switch (space) {
    case AVCOL_SPC_UNSPECIFIED:
    case AVCOL_SPC_RESERVED:
        return ColorMatrix::Unknown;
    case AVCOL_SPC_RGB:
        return ColorMatrix::Rgb;
    case AVCOL_SPC_BT709:
        return ColorMatrix::Bt709;
    case AVCOL_SPC_BT2020_NCL:
        return ColorMatrix::Bt2020Ncl;
    default:
        return ColorMatrix::Unsupported;
    }
}

ColorRange mapRange(AVColorRange range, AVPixelFormat pixFmt)
{
    switch (range) {
    case AVCOL_RANGE_MPEG:
        return ColorRange::Limited;
    case AVCOL_RANGE_JPEG:
        return ColorRange::Full;
    case AVCOL_RANGE_UNSPECIFIED:
        return isYuvjPixelFormat(pixFmt) ? ColorRange::Full : ColorRange::Unknown;
    default:
        return ColorRange::Unsupported;
    }
}

int mapBitDepth(AVPixelFormat pixFmt)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(pixFmt);
    if (!desc || desc->nb_components <= 0)
        return 0;
    return desc->comp[0].depth > 0 ? desc->comp[0].depth : 0;
}

double rationalOrNan(AVRational r)
{
    return r.den != 0 ? av_q2d(r) : std::numeric_limits<double>::quiet_NaN();
}

std::optional<MasteringDisplayMetadata> parseMasteringDisplay(const uint8_t *data, size_t size)
{
    if (!data || size < sizeof(AVMasteringDisplayMetadata))
        return std::nullopt;
    const auto *src = reinterpret_cast<const AVMasteringDisplayMetadata *>(data);
    MasteringDisplayMetadata out;
    if (src->has_primaries) {
        out.hasPrimaries = true;
        out.redX = rationalOrNan(src->display_primaries[0][0]);
        out.redY = rationalOrNan(src->display_primaries[0][1]);
        out.greenX = rationalOrNan(src->display_primaries[1][0]);
        out.greenY = rationalOrNan(src->display_primaries[1][1]);
        out.blueX = rationalOrNan(src->display_primaries[2][0]);
        out.blueY = rationalOrNan(src->display_primaries[2][1]);
        out.whiteX = rationalOrNan(src->white_point[0]);
        out.whiteY = rationalOrNan(src->white_point[1]);
    }
    if (src->has_luminance) {
        out.hasLuminance = true;
        out.minLuminanceNits = rationalOrNan(src->min_luminance);
        out.maxLuminanceNits = rationalOrNan(src->max_luminance);
    }
    if (!out.isValid())
        return std::nullopt;
    return out;
}

std::optional<ContentLightLevelMetadata> parseContentLightLevel(const uint8_t *data, size_t size)
{
    if (!data || size < sizeof(AVContentLightMetadata))
        return std::nullopt;
    const auto *src = reinterpret_cast<const AVContentLightMetadata *>(data);
    if (src->MaxCLL > static_cast<unsigned>(std::numeric_limits<int>::max())
        || src->MaxFALL > static_cast<unsigned>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    ContentLightLevelMetadata out{static_cast<int>(src->MaxCLL), static_cast<int>(src->MaxFALL)};
    if (!out.isValid())
        return std::nullopt;
    return out;
}

} // namespace

ColorSignalMetadata colorSignalFromCodecParameters(const AVCodecParameters *par)
{
    ColorSignalMetadata meta;
    if (!par)
        return meta;

    const auto pixFmt = static_cast<AVPixelFormat>(par->format);
    meta.primaries = mapPrimaries(par->color_primaries);
    meta.transfer = mapTransfer(par->color_trc);
    meta.matrix = mapMatrix(par->color_space);
    meta.range = mapRange(par->color_range, pixFmt);
    meta.bitDepth = mapBitDepth(pixFmt);
    if (meta.bitDepth == 0 && par->bits_per_raw_sample > 0 && par->bits_per_raw_sample <= 64)
        meta.bitDepth = par->bits_per_raw_sample;

    if (const AVPacketSideData *md = av_packet_side_data_get(
            par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_MASTERING_DISPLAY_METADATA)) {
        meta.masteringDisplay = parseMasteringDisplay(md->data, md->size);
    }
    if (const AVPacketSideData *cll = av_packet_side_data_get(
            par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_CONTENT_LIGHT_LEVEL)) {
        meta.contentLightLevel = parseContentLightLevel(cll->data, cll->size);
    }
    return meta;
}

ColorSignalMetadata colorSignalFromStream(const AVStream *stream)
{
    if (!stream || !stream->codecpar)
        return {};
    return colorSignalFromCodecParameters(stream->codecpar);
}

ColorSignalMetadata colorSignalFromFrame(const AVFrame *frame)
{
    ColorSignalMetadata meta;
    if (!frame)
        return meta;

    auto pixFmt = static_cast<AVPixelFormat>(frame->format);
    const auto *desc = av_pix_fmt_desc_get(pixFmt);
    const bool hardware = desc && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL);
    if (hardware) {
        pixFmt = AV_PIX_FMT_NONE;
        if (frame->hw_frames_ctx && frame->hw_frames_ctx->data
            && frame->hw_frames_ctx->size >= sizeof(AVHWFramesContext)) {
            const auto *ctx = reinterpret_cast<const AVHWFramesContext *>(frame->hw_frames_ctx->data);
            pixFmt = ctx->sw_format;
        }
    }
    meta.primaries = mapPrimaries(frame->color_primaries);
    meta.transfer = mapTransfer(frame->color_trc);
    meta.matrix = mapMatrix(frame->colorspace);
    meta.range = mapRange(frame->color_range, pixFmt);
    meta.bitDepth = mapBitDepth(pixFmt);
    // An actual HW frame with unknown surface depth cannot inherit a claimed stream depth.
    if (hardware && meta.bitDepth == 0)
        meta.bitDepth = -1;

    if (const AVFrameSideData *md =
            av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA)) {
        meta.masteringDisplay = parseMasteringDisplay(md->data, md->size);
    }
    if (const AVFrameSideData *cll =
            av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL)) {
        meta.contentLightLevel = parseContentLightLevel(cll->data, cll->size);
    }
    return meta;
}

ColorResolutionResult resolveStreamAndFrameColorSignal(const ColorSignalMetadata &streamSignal,
                                                       const AVFrame *frame)
{
    ColorSignalMetadata frameSignal = colorSignalFromFrame(frame);
    if (frame && streamSignal.bitDepth == 10) {
        auto pixFmt = static_cast<AVPixelFormat>(frame->format);
        const auto *desc = av_pix_fmt_desc_get(pixFmt);
        if (desc && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL) && frame->hw_frames_ctx
            && frame->hw_frames_ctx->data
            && frame->hw_frames_ctx->size >= sizeof(AVHWFramesContext)) {
            pixFmt = reinterpret_cast<const AVHWFramesContext *>(frame->hw_frames_ctx->data)->sw_format;
        }
        // P016 is a 16-bit MSB-aligned container that preserves 10-bit samples losslessly
        // when a decoder (such as NVDEC) chooses P016 for a 10-bit stream.
        if (pixFmt == AV_PIX_FMT_P016LE)
            frameSignal.bitDepth = 10;
    }
    return resolveColorSignal(streamSignal, frameSignal);
}

} // namespace drift
