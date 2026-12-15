#include "engine/color/HdrFrameConverter.h"

#include "engine/color/FFmpegColorMetadata.h"
#include "engine/decode/SwsColorRange.h"

#include <QTransform>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

namespace drift::hdr {
namespace {

uint16_t readU16Le(const uint8_t *ptr)
{
    return static_cast<uint16_t>(ptr[0]) | (static_cast<uint16_t>(ptr[1]) << 8);
}

double samplePlaneBilinear(const uint8_t *plane, int strideBytes, int planeW, int planeH,
                           double sx, double sy, bool is16Bit, int strideStepBytes,
                           int byteOffset, double shiftDivisor, double maskVal)
{
    const double cx = std::clamp(sx, 0.0, double(planeW - 1));
    const double cy = std::clamp(sy, 0.0, double(planeH - 1));
    const int x0 = static_cast<int>(std::floor(cx));
    const int y0 = static_cast<int>(std::floor(cy));
    const int x1 = std::min(x0 + 1, planeW - 1);
    const int y1 = std::min(y0 + 1, planeH - 1);
    const double fx = cx - x0;
    const double fy = cy - y0;

    auto at = [&](int x, int y) -> double {
        const uint8_t *p = plane + size_t(y) * size_t(strideBytes)
                           + size_t(x) * size_t(strideStepBytes) + size_t(byteOffset);
        if (!is16Bit)
            return double(*p);
        const uint16_t raw = readU16Le(p);
        if (maskVal > 0.0)
            return double(raw & static_cast<uint16_t>(maskVal));
        return double(raw) / shiftDivisor;
    };

    const double v00 = at(x0, y0);
    const double v10 = at(x1, y0);
    const double v01 = at(x0, y1);
    const double v11 = at(x1, y1);
    const double top = v00 + (v10 - v00) * fx;
    const double bot = v01 + (v11 - v01) * fx;
    return top + (bot - top) * fy;
}

} // namespace

void chromaSitingOffset(int chromaLocation, double *offsetX, double *offsetY)
{
    double ox = 0.0;
    double oy = -0.25; // AVCHROMA_LOC_LEFT (MPEG-2 / H.264 default)
    switch (chromaLocation) {
    case AVCHROMA_LOC_TOPLEFT:
        ox = 0.0;
        oy = 0.0;
        break;
    case AVCHROMA_LOC_CENTER:
        ox = -0.25;
        oy = -0.25;
        break;
    case AVCHROMA_LOC_TOP:
        ox = -0.25;
        oy = 0.0;
        break;
    case AVCHROMA_LOC_BOTTOMLEFT:
        ox = 0.0;
        oy = -0.5;
        break;
    case AVCHROMA_LOC_BOTTOM:
        ox = -0.25;
        oy = -0.5;
        break;
    case AVCHROMA_LOC_LEFT:
    case AVCHROMA_LOC_UNSPECIFIED:
    default:
        ox = 0.0;
        oy = -0.25;
        break;
    }
    if (offsetX)
        *offsetX = ox;
    if (offsetY)
        *offsetY = oy;
}

void chromaSitingUvTransform(int chromaLocation, int codedW, int codedH,
                             float *scaleX, float *scaleY,
                             float *offsetX, float *offsetY)
{
    const int cw = std::max(1, (codedW + 1) / 2);
    const int ch = std::max(1, (codedH + 1) / 2);
    double cxOff = 0.0;
    double cyOff = 0.0;
    chromaSitingOffset(chromaLocation, &cxOff, &cyOff);

    if (scaleX)
        *scaleX = float(double(codedW) / (2.0 * double(cw)));
    if (scaleY)
        *scaleY = float(double(codedH) / (2.0 * double(ch)));
    if (offsetX)
        *offsetX = float((0.25 + cxOff) / double(cw));
    if (offsetY)
        *offsetY = float((0.25 + cyOff) / double(ch));
}

bool convertFrameToLinearRec2020Nits(const AVFrame *frame,
                                    const ColorSignalMetadata &streamSignal,
                                    LinearRec2020Frame &out,
                                    QString *errorOut,
                                    double sdrWhiteNits)
{
    out = {};
    if (!frame || frame->width <= 0 || frame->height <= 0) {
        if (errorOut)
            *errorOut = QStringLiteral("Invalid or empty AVFrame");
        return false;
    }
    if (!std::isfinite(sdrWhiteNits) || sdrWhiteNits <= 0.0 || sdrWhiteNits > kPqPeakNits) {
        if (errorOut)
            *errorOut = QStringLiteral("Invalid sdrWhiteNits");
        return false;
    }

    const auto fmt = static_cast<AVPixelFormat>(frame->format);
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(fmt);
    if (!desc || (desc->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
        if (errorOut)
            *errorOut = QStringLiteral("CPU reference converter requires a software AVFrame");
        return false;
    }

    const ColorResolutionResult res = resolveStreamAndFrameColorSignal(streamSignal, frame);
    const ColorSignalKind kind = classifyColorSignal(res.resolved);

    const int w = frame->width;
    const int h = frame->height;
    const int cw = (w + 1) / 2;
    const int ch = (h + 1) / 2;

    const bool isP010 = (fmt == AV_PIX_FMT_P010LE);
    const bool isP016 = (fmt == AV_PIX_FMT_P016LE);
    const bool isYuv420p10 = (fmt == AV_PIX_FMT_YUV420P10LE);
    const bool isNv12 = (fmt == AV_PIX_FMT_NV12);
    const bool isYuv420p = (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P);

    if (!isP010 && !isP016 && !isYuv420p10 && !isNv12 && !isYuv420p) {
        if (errorOut)
            *errorOut = QStringLiteral("Unsupported pixel format for CPU reference conversion");
        return false;
    }

    // Never silently accept an 8-bit frame or invalid/conflicting HDR10 contract as HDR10.
    if (kind == ColorSignalKind::Unsupported) {
        if (errorOut)
            *errorOut = QStringLiteral("Unsupported or conflicting color signal metadata (cannot treat as HDR10 or SDR)");
        return false;
    }
    if (kind == ColorSignalKind::Hdr10 && (isNv12 || isYuv420p)) {
        if (errorOut)
            *errorOut = QStringLiteral("8-bit pixel format cannot satisfy HDR10 10-bit contract");
        return false;
    }

    const bool is16 = (isP010 || isP016 || isYuv420p10);
    const bool semiPlanar = (isP010 || isP016 || isNv12);
    const int lumaElemBytes = is16 ? 2 : 1;
    const int chromaElemBytes = semiPlanar ? (is16 ? 4 : 2) : (is16 ? 2 : 1);

    if (!frame->data[0] || int64_t(frame->linesize[0]) < int64_t(w) * lumaElemBytes) {
        if (errorOut)
            *errorOut = QStringLiteral("Invalid luma plane pointer or stride");
        return false;
    }
    if (!frame->data[1] || int64_t(frame->linesize[1]) < int64_t(cw) * chromaElemBytes) {
        if (errorOut)
            *errorOut = QStringLiteral("Invalid chroma plane pointer or stride");
        return false;
    }
    if (!semiPlanar && (!frame->data[2] || int64_t(frame->linesize[2]) < int64_t(cw) * chromaElemBytes)) {
        if (errorOut)
            *errorOut = QStringLiteral("Invalid V plane pointer or stride");
        return false;
    }

    // P010LE / P016LE store 10-bit codes left-shifted by 6 in 16-bit words;
    // YUV420P10LE stores 10-bit codes in the low 10 bits (0..1023).
    const double shiftDiv = (isP010 || isP016) ? 64.0 : 1.0;
    const double maskVal = isYuv420p10 ? 1023.0 : 0.0;

    double chromaOffX = 0.0;
    double chromaOffY = 0.0;
    chromaSitingOffset(frame->chroma_location, &chromaOffX, &chromaOffY);

    out.width = w;
    out.height = h;
    out.rgbaNits.resize(size_t(w) * size_t(h) * 4u);
    out.signal = res.resolved;
    out.conflicts = res.conflicts;
    out.actualBitDepth = res.resolved.bitDepth;
    out.chromaLocation = frame->chroma_location;

    const SdrTransfer sdrTransfer = (res.resolved.transfer == ColorTransfer::Srgb)
        ? SdrTransfer::Srgb
        : SdrTransfer::Bt1886;
    const bool fullRange = (res.resolved.range == ColorRange::Full);

    for (int y = 0; y < h; ++y) {
        const double sy = double(y) * 0.5 + chromaOffY;
        const uint8_t *yRow = frame->data[0] + size_t(y) * size_t(frame->linesize[0]);
        float *dst = out.rgbaNits.data() + size_t(y) * size_t(w) * 4u;

        for (int x = 0; x < w; ++x) {
            const double sx = double(x) * 0.5 + chromaOffX;
            double yCode = 0.0;
            if (!is16) {
                yCode = double(yRow[x]);
            } else {
                const uint16_t raw = readU16Le(yRow + size_t(x) * 2u);
                yCode = isYuv420p10 ? double(raw & 0x3FFu) : (double(raw) / shiftDiv);
            }

            double cbCode = 0.0;
            double crCode = 0.0;
            if (semiPlanar) {
                cbCode = samplePlaneBilinear(frame->data[1], frame->linesize[1], cw, ch, sx, sy,
                                             is16, chromaElemBytes, 0, shiftDiv, maskVal);
                crCode = samplePlaneBilinear(frame->data[1], frame->linesize[1], cw, ch, sx, sy,
                                             is16, chromaElemBytes, is16 ? 2 : 1, shiftDiv, maskVal);
            } else {
                cbCode = samplePlaneBilinear(frame->data[1], frame->linesize[1], cw, ch, sx, sy,
                                             is16, chromaElemBytes, 0, shiftDiv, maskVal);
                crCode = samplePlaneBilinear(frame->data[2], frame->linesize[2], cw, ch, sx, sy,
                                             is16, chromaElemBytes, 0, shiftDiv, maskVal);
            }

            Rgb nits{0.0, 0.0, 0.0};
            if (kind == ColorSignalKind::Hdr10) {
                // ITU-R BT.2100 Table 9 10-bit narrow range -> nonlinear R'G'B' -> PQ EOTF (once).
                const Ycbcr ycbcr{
                    (yCode - 64.0) / 876.0,
                    (cbCode - 512.0) / 896.0,
                    (crCode - 512.0) / 896.0,
                };
                const Rgb rgbPrime = ycbcrToRgbPrime(ycbcr);
                const auto nr = pqToNits(std::clamp(rgbPrime.r, 0.0, 1.0));
                const auto ng = pqToNits(std::clamp(rgbPrime.g, 0.0, 1.0));
                const auto nb = pqToNits(std::clamp(rgbPrime.b, 0.0, 1.0));
                nits = Rgb{nr.value_or(0.0), ng.value_or(0.0), nb.value_or(0.0)};
            } else {
                // SDR (8-bit or 10-bit Rec.709 / sRGB / Unspecified) -> linear Rec.2020 nits.
                Ycbcr ycbcr{};
                if (is16) {
                    if (fullRange) {
                        ycbcr = {yCode / 1023.0, (cbCode - 512.0) / 1023.0, (crCode - 512.0) / 1023.0};
                    } else {
                        ycbcr = {(yCode - 64.0) / 876.0, (cbCode - 512.0) / 896.0, (crCode - 512.0) / 896.0};
                    }
                } else {
                    if (fullRange) {
                        ycbcr = {yCode / 255.0, (cbCode - 128.0) / 255.0, (crCode - 128.0) / 255.0};
                    } else {
                        ycbcr = {(yCode - 16.0) / 219.0, (cbCode - 128.0) / 224.0, (crCode - 128.0) / 224.0};
                    }
                }
                // BT.709 Y'CbCr matrix (Kr = 0.2126, Kb = 0.0722).
                constexpr double kKr709 = 0.2126;
                constexpr double kKb709 = 0.0722;
                constexpr double kKg709 = 1.0 - kKr709 - kKb709;
                const double rPrime = ycbcr.y + 2.0 * (1.0 - kKr709) * ycbcr.cr;
                const double bPrime = ycbcr.y + 2.0 * (1.0 - kKb709) * ycbcr.cb;
                const double gPrime = (ycbcr.y - kKr709 * rPrime - kKb709 * bPrime) / kKg709;
                const Rgb clampedPrime{
                    std::clamp(rPrime, 0.0, 1.0),
                    std::clamp(gPrime, 0.0, 1.0),
                    std::clamp(bPrime, 0.0, 1.0),
                };
                if (const auto mapped = sdr709ToLinear2020Nits(clampedPrime, sdrTransfer, sdrWhiteNits))
                    nits = *mapped;
            }

            dst[0] = float(nits.r);
            dst[1] = float(nits.g);
            dst[2] = float(nits.b);
            dst[3] = 1.0f;
            dst += 4;
        }
    }

    return true;
}

QImage toneMapLinearRec2020ToSdrQImage(const LinearRec2020Frame &linear, double sdrWhiteNits)
{
    if (!linear.isValid())
        return {};

    QImage img(linear.width, linear.height, QImage::Format_RGBA8888);
    if (img.isNull())
        return {};

    for (int y = 0; y < linear.height; ++y) {
        const float *src = linear.rgbaNits.data() + size_t(y) * size_t(linear.width) * 4u;
        uint8_t *dst = img.scanLine(y);
        for (int x = 0; x < linear.width; ++x) {
            const Rgb nits{
                std::clamp(double(src[0]), 0.0, kPqPeakNits),
                std::clamp(double(src[1]), 0.0, kPqPeakNits),
                std::clamp(double(src[2]), 0.0, kPqPeakNits),
            };
            const auto sdr = hdrPreviewToneMapToSdr(nits, sdrWhiteNits);
            const Rgb rgb = sdr.value_or(Rgb{0.0, 0.0, 0.0});
            dst[0] = static_cast<uint8_t>(std::clamp(std::lround(rgb.r * 255.0), 0L, 255L));
            dst[1] = static_cast<uint8_t>(std::clamp(std::lround(rgb.g * 255.0), 0L, 255L));
            dst[2] = static_cast<uint8_t>(std::clamp(std::lround(rgb.b * 255.0), 0L, 255L));
            dst[3] = 255;
            src += 4;
            dst += 4;
        }
    }
    return img;
}

QImage convertHdr10FrameToPreviewSdrQImage(const AVFrame *frame,
                                           const ColorSignalMetadata &streamSignal,
                                           int targetWidth,
                                           int targetHeight,
                                           int rotation,
                                           QString *errorOut,
                                           double sdrWhiteNits)
{
    if (!frame || frame->width <= 0 || frame->height <= 0) {
        if (errorOut)
            *errorOut = QStringLiteral("Invalid AVFrame for HDR10 preview QImage");
        return {};
    }

    const AVFrame *source = frame;
    AVFrame *scaled = nullptr;

    const int dstW = targetWidth > 0 ? targetWidth : frame->width;
    const int dstH = targetHeight > 0 ? targetHeight : frame->height;
    const auto srcFmt = static_cast<AVPixelFormat>(frame->format);
    const bool nativeSupported = (srcFmt == AV_PIX_FMT_P010LE || srcFmt == AV_PIX_FMT_P016LE
                                  || srcFmt == AV_PIX_FMT_YUV420P10LE);
    if (dstW != frame->width || dstH != frame->height || !nativeSupported) {
        const int sw = std::max(2, dstW & ~1);
        const int sh = std::max(2, dstH & ~1);
        SwsContext *sws = sws_getContext(
            frame->width, frame->height,
            drift::swsSourceFormat(static_cast<AVPixelFormat>(frame->format)),
            sw, sh, AV_PIX_FMT_P010LE, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws) {
            if (errorOut)
                *errorOut = QStringLiteral("Failed to allocate 10-bit P010LE preview scaler");
            return {};
        }
        drift::configureSwsRangePreserving(sws, frame);

        scaled = av_frame_alloc();
        if (scaled) {
            scaled->format = AV_PIX_FMT_P010LE;
            scaled->width = sw;
            scaled->height = sh;
            if (av_frame_get_buffer(scaled, 0) >= 0 && av_frame_copy_props(scaled, frame) >= 0) {
                sws_scale(sws, frame->data, frame->linesize, 0, frame->height,
                          scaled->data, scaled->linesize);
                source = scaled;
            } else {
                av_frame_free(&scaled);
            }
        }
        sws_freeContext(sws);
    }

    LinearRec2020Frame linear;
    const bool ok = convertFrameToLinearRec2020Nits(source, streamSignal, linear, errorOut, sdrWhiteNits);
    if (scaled)
        av_frame_free(&scaled);
    if (!ok)
        return {};

    QImage img = toneMapLinearRec2020ToSdrQImage(linear, sdrWhiteNits);
    if (img.isNull())
        return {};
    if (rotation != 0)
        return img.transformed(QTransform().rotate(rotation));
    return img;
}

} // namespace drift::hdr
