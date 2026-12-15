#include <QtTest>

#include "core/color/ColorSignalMetadata.h"
#include "core/color/ProjectColorConfig.h"
#include "core/project/clip/Clip.h"
#include "core/project/Project.h"
#include "core/project/Track.h"
#include "engine/color/FFmpegColorMetadata.h"
#include "engine/color/HdrColorMath.h"
#include "engine/color/HdrFrameConverter.h"
#include "engine/compositor/FrameCompositor.h"
#include "engine/compositor/GpuCompositor.h"
#include "engine/decode/hw/HwAccel.h"
#include "engine/decode/readers/ClipReader.h"
#include "engine/decode/readers/ClipReaderPool.h"
#include "engine/decode/readers/PreviewVideoFrame.h"
#include "engine/encode/export/Exporter.h"

#include <QColor>
#include <QFile>
#include <QImage>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

using namespace drift;
using namespace drift::hdr;

namespace {

struct AvFrameDeleter
{
    void operator()(AVFrame *f) const
    {
        if (f)
            av_frame_free(&f);
    }
};
using UniqueAvFrame = std::unique_ptr<AVFrame, AvFrameDeleter>;

ColorSignalMetadata makeHdr10Signal()
{
    ColorSignalMetadata m;
    m.primaries = ColorPrimaries::Bt2020;
    m.transfer = ColorTransfer::Pq;
    m.matrix = ColorMatrix::Bt2020Ncl;
    m.range = ColorRange::Limited;
    m.bitDepth = 10;
    return m;
}

void writeU16Le(uint8_t *dst, uint16_t v)
{
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void tagHdr10AvFrame(AVFrame *f, AVChromaLocation chroma = AVCHROMA_LOC_TOPLEFT)
{
    f->color_primaries = AVCOL_PRI_BT2020;
    f->color_trc = AVCOL_TRC_SMPTE2084;
    f->colorspace = AVCOL_SPC_BT2020_NCL;
    f->color_range = AVCOL_RANGE_MPEG;
    f->chroma_location = chroma;
}

// Builds a synthetic frame with custom (possibly odd/unaligned) byte strides.
UniqueAvFrame makeCustomStridedFrame(AVPixelFormat fmt, int width, int height,
                                     int yStride, int uvStride, int vStride = 0)
{
    UniqueAvFrame f(av_frame_alloc());
    if (!f)
        return nullptr;
    f->format = fmt;
    f->width = width;
    f->height = height;
    const int cw = (width + 1) / 2;
    const int ch = (height + 1) / 2;

    const int yBytes = yStride * height;
    const int p1Bytes = uvStride * ch;
    const int p2Bytes = (fmt == AV_PIX_FMT_YUV420P10LE || fmt == AV_PIX_FMT_YUV420P)
                            ? ((vStride > 0 ? vStride : uvStride) * ch)
                            : 0;

    AVBufferRef *buf = av_buffer_allocz(size_t(yBytes + p1Bytes + p2Bytes + 64));
    if (!buf)
        return nullptr;
    f->buf[0] = buf;
    f->data[0] = buf->data;
    f->linesize[0] = yStride;
    f->data[1] = buf->data + yBytes;
    f->linesize[1] = uvStride;
    if (p2Bytes > 0) {
        f->data[2] = buf->data + yBytes + p1Bytes;
        f->linesize[2] = vStride > 0 ? vStride : uvStride;
    }
    return f;
}

void fillConstantPatchFrame(AVFrame *f, uint16_t y10, uint16_t cb10, uint16_t cr10)
{
    const int w = f->width;
    const int h = f->height;
    const int cw = (w + 1) / 2;
    const int ch = (h + 1) / 2;

    if (f->format == AV_PIX_FMT_YUV420P10LE) {
        for (int y = 0; y < h; ++y) {
            uint8_t *row = f->data[0] + y * f->linesize[0];
            for (int x = 0; x < w; ++x)
                writeU16Le(row + x * 2, y10);
        }
        for (int y = 0; y < ch; ++y) {
            uint8_t *uRow = f->data[1] + y * f->linesize[1];
            uint8_t *vRow = f->data[2] + y * f->linesize[2];
            for (int x = 0; x < cw; ++x) {
                writeU16Le(uRow + x * 2, cb10);
                writeU16Le(vRow + x * 2, cr10);
            }
        }
    } else if (f->format == AV_PIX_FMT_P010LE || f->format == AV_PIX_FMT_P016LE) {
        const uint16_t yMsb = static_cast<uint16_t>(y10 << 6);
        const uint16_t uMsb = static_cast<uint16_t>(cb10 << 6);
        const uint16_t vMsb = static_cast<uint16_t>(cr10 << 6);
        for (int y = 0; y < h; ++y) {
            uint8_t *row = f->data[0] + y * f->linesize[0];
            for (int x = 0; x < w; ++x)
                writeU16Le(row + x * 2, yMsb);
        }
        for (int y = 0; y < ch; ++y) {
            uint8_t *row = f->data[1] + y * f->linesize[1];
            for (int x = 0; x < cw; ++x) {
                writeU16Le(row + x * 4, uMsb);
                writeU16Le(row + x * 4 + 2, vMsb);
            }
        }
    }
}

void writeRawYuv420P10QuadrantFrame(std::vector<uint8_t> &raw, int width, int height,
                                     const Ycbcr10 &tl, const Ycbcr10 &tr,
                                     const Ycbcr10 &bl, const Ycbcr10 &br)
{
    const int cw = width / 2;
    const int ch = height / 2;
    const size_t yBytes = size_t(width) * size_t(height) * 2;
    const size_t uBytes = size_t(cw) * size_t(ch) * 2;
    raw.resize(yBytes + uBytes * 2);

    uint8_t *yPlane = raw.data();
    uint8_t *uPlane = raw.data() + yBytes;
    uint8_t *vPlane = uPlane + uBytes;

    for (int y = 0; y < height; ++y) {
        const bool top = y < height / 2;
        for (int x = 0; x < width; ++x) {
            const bool left = x < width / 2;
            const Ycbcr10 &c = top ? (left ? tl : tr) : (left ? bl : br);
            writeU16Le(yPlane + (size_t(y) * size_t(width) + size_t(x)) * 2,
                       static_cast<uint16_t>(c.y));
        }
    }
    for (int y = 0; y < ch; ++y) {
        const bool top = y < ch / 2;
        for (int x = 0; x < cw; ++x) {
            const bool left = x < cw / 2;
            const Ycbcr10 &c = top ? (left ? tl : tr) : (left ? bl : br);
            const size_t idx = (size_t(y) * size_t(cw) + size_t(x)) * 2;
            writeU16Le(uPlane + idx, static_cast<uint16_t>(c.cb));
            writeU16Le(vPlane + idx, static_cast<uint16_t>(c.cr));
        }
    }
}

bool encodeRawYuv420P10Clip(const QString &ffmpeg, const QString &outPath, int width, int height,
                            int fps, int frameCount, const QString &codec,
                            const QByteArray &singleFrameBytes,
                            const QStringList &extraCodecArgs = {})
{
    QStringList args{
        QStringLiteral("-y"),
        QStringLiteral("-f"), QStringLiteral("rawvideo"),
        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p10le"),
        QStringLiteral("-s"), QStringLiteral("%1x%2").arg(width).arg(height),
        QStringLiteral("-r"), QString::number(fps),
        QStringLiteral("-i"), QStringLiteral("pipe:0"),
        QStringLiteral("-c:v"), codec,
        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p10le"),
        QStringLiteral("-vf"),
        QStringLiteral("setparams=range=limited:color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc"),
        QStringLiteral("-color_primaries"), QStringLiteral("bt2020"),
        QStringLiteral("-color_trc"), QStringLiteral("smpte2084"),
        QStringLiteral("-colorspace"), QStringLiteral("bt2020nc"),
        QStringLiteral("-color_range"), QStringLiteral("tv"),
    };
    args.append(extraCodecArgs);
    args.append(outPath);

    QProcess proc;
    proc.start(ffmpeg, args);
    if (!proc.waitForStarted(10000))
        return false;
    for (int i = 0; i < frameCount; ++i)
        proc.write(singleFrameBytes);
    proc.closeWriteChannel();
    return proc.waitForFinished(30000) && proc.exitCode() == 0;
}

bool generateLegacySdrBt601Clip(const QString &ffmpeg, const QString &outPath, int width, int height)
{
    const QStringList args{
        QStringLiteral("-y"),
        QStringLiteral("-f"), QStringLiteral("lavfi"),
        QStringLiteral("-i"), QStringLiteral("color=c=#3388CC:s=%1x%2:r=25:d=0.4").arg(width).arg(height),
        QStringLiteral("-c:v"), QStringLiteral("ffv1"),
        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
        QStringLiteral("-vf"),
        QStringLiteral("format=yuv420p,setparams=range=limited:color_primaries=bt470bg:color_trc=bt709:colorspace=bt470bg"),
        QStringLiteral("-color_primaries"), QStringLiteral("bt470bg"),
        QStringLiteral("-color_trc"), QStringLiteral("bt709"),
        QStringLiteral("-colorspace"), QStringLiteral("bt470bg"),
        QStringLiteral("-color_range"), QStringLiteral("tv"),
        outPath,
    };
    QProcess proc;
    proc.start(ffmpeg, args);
    return proc.waitForFinished(30000) && proc.exitCode() == 0;
}

QString findTenBitHwFriendlyEncoder(const QString &ffmpeg, QStringList &extraArgsOut)
{
    QProcess proc;
    proc.start(ffmpeg, {QStringLiteral("-hide_banner"), QStringLiteral("-encoders")});
    if (!proc.waitForFinished(10000) || proc.exitCode() != 0)
        return {};
    const QString out = QString::fromUtf8(proc.readAllStandardOutput());
    if (out.contains(QStringLiteral(" libx265 "))) {
        extraArgsOut = {QStringLiteral("-profile:v"), QStringLiteral("main10"),
                        QStringLiteral("-preset"), QStringLiteral("ultrafast"),
                        QStringLiteral("-crf"), QStringLiteral("6"),
                        QStringLiteral("-x265-params"), QStringLiteral("keyint=10")};
        return QStringLiteral("libx265");
    }
    if (out.contains(QStringLiteral(" libvpx-vp9 "))) {
        extraArgsOut = {QStringLiteral("-profile:v"), QStringLiteral("2"),
                        QStringLiteral("-crf"), QStringLiteral("10"),
                        QStringLiteral("-b:v"), QStringLiteral("0")};
        return QStringLiteral("libvpx-vp9");
    }
    if (out.contains(QStringLiteral(" libsvtav1 "))) {
        extraArgsOut = {QStringLiteral("-crf"), QStringLiteral("10")};
        return QStringLiteral("libsvtav1");
    }
    return {};
}

double maxDeltaAgainstExpectedToneMap(const QImage &img, int x0, int y0, int x1, int y1,
                                      const Rgb &expectedNits)
{
    const auto expectedOpt = hdrPreviewToneMapToSdr(expectedNits);
    if (!expectedOpt)
        return 1e9;
    const double expR = expectedOpt->r * 255.0;
    const double expG = expectedOpt->g * 255.0;
    const double expB = expectedOpt->b * 255.0;
    double maxDiff = 0.0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const QRgb px = img.pixel(x, y);
            maxDiff = std::max(maxDiff, std::abs(double(qRed(px)) - expR));
            maxDiff = std::max(maxDiff, std::abs(double(qGreen(px)) - expG));
            maxDiff = std::max(maxDiff, std::abs(double(qBlue(px)) - expB));
        }
    }
    return maxDiff;
}

double maxRgbDelta(const QImage &a, const QImage &b, int x0, int y0, int x1, int y1)
{
    double maxDiff = 0.0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const QRgb pa = a.pixel(x, y);
            const QRgb pb = b.pixel(x, y);
            maxDiff = std::max(maxDiff, std::abs(double(qRed(pa)) - double(qRed(pb))));
            maxDiff = std::max(maxDiff, std::abs(double(qGreen(pa)) - double(qGreen(pb))));
            maxDiff = std::max(maxDiff, std::abs(double(qBlue(pa)) - double(qBlue(pb))));
        }
    }
    return maxDiff;
}

} // namespace

class TestHdrDecode : public QObject
{
    Q_OBJECT

private slots:
    void cpuReferencePatchesAndHighlights();
    void cpuReferenceRampsAndNoTruncation();
    void cpuReferenceOddStridesDimensionsAndChromaSiting();
    void cpuReferenceRejectsConflictsAndEightBitHdr();
    void previewVideoFrameContractAndLiveMetadata();
    void clipReaderHdr10DecodeSeekRotationAndFallback();
    void gpuHdr10PreviewPixelProofAndTelemetry();
    void nvdecP010CudaGlInteropCapability();
};

void TestHdrDecode::cpuReferencePatchesAndHighlights()
{
    const ColorSignalMetadata streamSig = makeHdr10Signal();

    struct PatchCase
    {
        const char *name;
        Rgb nits;
        double tolNits;
    };
    const PatchCase cases[] = {
        {"black", {0.0, 0.0, 0.0}, 0.01},
        {"low_shadow", {1.5, 1.5, 1.5}, 0.25},
        {"sdr_white_203", {203.0, 203.0, 203.0}, 2.0},
        {"highlight_1000", {1000.0, 1000.0, 1000.0}, 12.0},
        {"peak_10000", {10000.0, 10000.0, 10000.0}, 120.0},
        {"rec2020_red_1000", {1000.0, 0.0, 0.0}, 15.0},
        {"rec2020_green_1000", {0.0, 1000.0, 0.0}, 15.0},
        {"rec2020_blue_1000", {0.0, 0.0, 1000.0}, 15.0},
    };

    const AVPixelFormat fmts[] = {AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_P010LE, AV_PIX_FMT_P016LE};

    for (const AVPixelFormat fmt : fmts) {
        for (const auto &c : cases) {
            const auto codeOpt = pqNitsToLimited10(c.nits);
            QVERIFY2(codeOpt.has_value(), c.name);
            const Ycbcr10 code = *codeOpt;

            const int w = 16;
            const int h = 16;
            const int uvStride = (fmt == AV_PIX_FMT_YUV420P10LE) ? ((w / 2) * 2) : (w * 2);
            UniqueAvFrame f = makeCustomStridedFrame(fmt, w, h, w * 2, uvStride);
            QVERIFY(f);
            tagHdr10AvFrame(f.get());
            fillConstantPatchFrame(f.get(), uint16_t(code.y), uint16_t(code.cb), uint16_t(code.cr));

            LinearRec2020Frame lin;
            QString err;
            QVERIFY2(convertFrameToLinearRec2020Nits(f.get(), streamSig, lin, &err),
                     qPrintable(err));
            QCOMPARE(lin.width, w);
            QCOMPARE(lin.height, h);
            QVERIFY(!lin.rgbaNits.empty());

            // Verify linear Rec.2020 nits (proving single PQ EOTF, no double PQ)
            const Rgb outRgb{lin.rgbaNits[0], lin.rgbaNits[1], lin.rgbaNits[2]};
            QVERIFY2(std::abs(outRgb.r - c.nits.r) <= c.tolNits, c.name);
            QVERIFY2(std::abs(outRgb.g - c.nits.g) <= c.tolNits, c.name);
            QVERIFY2(std::abs(outRgb.b - c.nits.b) <= c.tolNits, c.name);
        }
    }
}

void TestHdrDecode::cpuReferenceRampsAndNoTruncation()
{
    // Full limited 10-bit nominal range 64..940 has 877 distinct codes.
    // An 8-bit intermediate would quantize groups of ~3.4 consecutive codes together.
    constexpr int kWidth = 878; // even
    constexpr int kHeight = 2;
    const ColorSignalMetadata streamSig = makeHdr10Signal();

    for (const AVPixelFormat fmt : {AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_P010LE}) {
        const int uvStride = (fmt == AV_PIX_FMT_YUV420P10LE) ? ((kWidth / 2) * 2) : (kWidth * 2);
        UniqueAvFrame f = makeCustomStridedFrame(fmt, kWidth, kHeight, kWidth * 2, uvStride);
        QVERIFY(f);
        tagHdr10AvFrame(f.get());

        for (int y = 0; y < kHeight; ++y) {
            uint8_t *row = f->data[0] + y * f->linesize[0];
            for (int x = 0; x < kWidth; ++x) {
                const uint16_t code10 = static_cast<uint16_t>(std::min(940, 64 + x));
                const uint16_t packed = (fmt == AV_PIX_FMT_P010LE) ? static_cast<uint16_t>(code10 << 6) : code10;
                writeU16Le(row + x * 2, packed);
            }
        }
        const int ch = kHeight / 2;
        const int cw = kWidth / 2;
        for (int y = 0; y < ch; ++y) {
            if (fmt == AV_PIX_FMT_YUV420P10LE) {
                uint8_t *uRow = f->data[1] + y * f->linesize[1];
                uint8_t *vRow = f->data[2] + y * f->linesize[2];
                for (int x = 0; x < cw; ++x) {
                    writeU16Le(uRow + x * 2, 512);
                    writeU16Le(vRow + x * 2, 512);
                }
            } else {
                uint8_t *uvRow = f->data[1] + y * f->linesize[1];
                for (int x = 0; x < cw; ++x) {
                    writeU16Le(uvRow + x * 4, static_cast<uint16_t>(512 << 6));
                    writeU16Le(uvRow + x * 4 + 2, static_cast<uint16_t>(512 << 6));
                }
            }
        }

        LinearRec2020Frame lin;
        QString err;
        QVERIFY2(convertFrameToLinearRec2020Nits(f.get(), streamSig, lin, &err), qPrintable(err));

        double prev = -1.0;
        for (int x = 0; x <= 940 - 64; ++x) {
            const double cur = lin.rgbaNits[size_t(x) * 4u];
            QVERIFY2(cur > prev,
                     qPrintable(QStringLiteral("Code %1 collapsed against previous (%2 <= %3)")
                                    .arg(64 + x)
                                    .arg(cur)
                                    .arg(prev)));
            prev = cur;
        }
    }
}

void TestHdrDecode::cpuReferenceOddStridesDimensionsAndChromaSiting()
{
    constexpr int kOddW = 17;
    constexpr int kOddH = 13;
    // Odd byte strides: 17 * 2 = 34 -> use 43; cw = 9 -> 9 * 2 = 18 -> use 23 (yuv420p10) or 9 * 4 = 36 -> 41 (p010).
    for (const AVPixelFormat fmt : {AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_P010LE}) {
        const int yStride = 43;
        const int uvStride = (fmt == AV_PIX_FMT_YUV420P10LE) ? 23 : 41;
        UniqueAvFrame f = makeCustomStridedFrame(fmt, kOddW, kOddH, yStride, uvStride, 25);
        QVERIFY(f);
        tagHdr10AvFrame(f.get(), AVCHROMA_LOC_TOPLEFT);

        // Make left half neutral 203 nits and right half colored chroma to exercise chroma siting & edge clamping.
        const auto gray = pqNitsToLimited10({203.0, 203.0, 203.0});
        const auto red = pqNitsToLimited10({500.0, 10.0, 10.0});
        QVERIFY(gray && red);

        for (int y = 0; y < kOddH; ++y) {
            uint8_t *row = f->data[0] + y * f->linesize[0];
            for (int x = 0; x < kOddW; ++x) {
                const uint16_t y10 = uint16_t(x < 8 ? gray->y : red->y);
                writeU16Le(row + x * 2, fmt == AV_PIX_FMT_P010LE ? uint16_t(y10 << 6) : y10);
            }
        }
        const int cw = (kOddW + 1) / 2;
        const int ch = (kOddH + 1) / 2;
        for (int y = 0; y < ch; ++y) {
            for (int x = 0; x < cw; ++x) {
                const uint16_t u10 = uint16_t(x < 4 ? gray->cb : red->cb);
                const uint16_t v10 = uint16_t(x < 4 ? gray->cr : red->cr);
                if (fmt == AV_PIX_FMT_YUV420P10LE) {
                    writeU16Le(f->data[1] + y * f->linesize[1] + x * 2, u10);
                    writeU16Le(f->data[2] + y * f->linesize[2] + x * 2, v10);
                } else {
                    writeU16Le(f->data[1] + y * f->linesize[1] + x * 4, uint16_t(u10 << 6));
                    writeU16Le(f->data[1] + y * f->linesize[1] + x * 4 + 2, uint16_t(v10 << 6));
                }
            }
        }

        LinearRec2020Frame linTopLeft;
        QString err;
        QVERIFY2(convertFrameToLinearRec2020Nits(f.get(), makeHdr10Signal(), linTopLeft, &err),
                 qPrintable(err));
        QCOMPARE(linTopLeft.width, kOddW);
        QCOMPARE(linTopLeft.height, kOddH);
        for (float v : linTopLeft.rgbaNits)
            QVERIFY(std::isfinite(v) && v >= 0.0f);

        f->chroma_location = AVCHROMA_LOC_CENTER;
        LinearRec2020Frame linCenter;
        QVERIFY2(convertFrameToLinearRec2020Nits(f.get(), makeHdr10Signal(), linCenter, &err),
                 qPrintable(err));

        // Verify siting geometry helper produces distinct chroma phases for TOPLEFT vs CENTER.
        float sxTL = 0.0f;
        float syTL = 0.0f;
        float oxTL = 0.0f;
        float oyTL = 0.0f;
        float sxC = 0.0f;
        float syC = 0.0f;
        float oxC = 0.0f;
        float oyC = 0.0f;
        chromaSitingUvTransform(AVCHROMA_LOC_TOPLEFT, kOddW, kOddH, &sxTL, &syTL, &oxTL, &oyTL);
        chromaSitingUvTransform(AVCHROMA_LOC_CENTER, kOddW, kOddH, &sxC, &syC, &oxC, &oyC);
        QVERIFY(oxTL != oxC || oyTL != oyC);

        // At the transition boundary x=7, TOPLEFT and CENTER chroma siting should differ measurably.
        const size_t idx = (size_t(6) * size_t(kOddW) + 7u) * 4u;
        QVERIFY(std::abs(linTopLeft.rgbaNits[idx] - linCenter.rgbaNits[idx]) > 1.0f);
    }
}

void TestHdrDecode::cpuReferenceRejectsConflictsAndEightBitHdr()
{
    const ColorSignalMetadata hdr10Stream = makeHdr10Signal();

    // 1. 8-bit NV12 frame on an HDR10 stream must be refused (no silent 8-bit HDR).
    UniqueAvFrame nv12(av_frame_alloc());
    QVERIFY(nv12);
    nv12->format = AV_PIX_FMT_NV12;
    nv12->width = 16;
    nv12->height = 16;
    QCOMPARE(av_frame_get_buffer(nv12.get(), 16), 0);
    tagHdr10AvFrame(nv12.get());

    LinearRec2020Frame out;
    QString err;
    QVERIFY(!convertFrameToLinearRec2020Nits(nv12.get(), hdr10Stream, out, &err));
    QVERIFY(!err.isEmpty());

    // 2. Transfer metadata conflict (HLG frame vs HDR10 PQ stream) must be rejected.
    UniqueAvFrame hlg = makeCustomStridedFrame(AV_PIX_FMT_YUV420P10LE, 8, 8, 16, 8);
    QVERIFY(hlg);
    tagHdr10AvFrame(hlg.get());
    hlg->color_trc = AVCOL_TRC_ARIB_STD_B67;
    fillConstantPatchFrame(hlg.get(), 512, 512, 512);
    err.clear();
    QVERIFY(!convertFrameToLinearRec2020Nits(hlg.get(), hdr10Stream, out, &err));
    QVERIFY(!err.isEmpty());

    // 3. Hardware pixel format passed to CPU reference converter must fail cleanly.
    UniqueAvFrame hw(av_frame_alloc());
    QVERIFY(hw);
    hw->format = AV_PIX_FMT_CUDA;
    hw->width = 16;
    hw->height = 16;
    err.clear();
    QVERIFY(!convertFrameToLinearRec2020Nits(hw.get(), hdr10Stream, out, &err));
    QVERIFY(!err.isEmpty());
}

void TestHdrDecode::previewVideoFrameContractAndLiveMetadata()
{
    const ColorSignalMetadata hdr10Stream = makeHdr10Signal();

    // 1. P016LE carrying 10-bit PQ preserves HDR10 classification & 10-bit logical precision.
    UniqueAvFrame p016 = makeCustomStridedFrame(AV_PIX_FMT_P016LE, 16, 16, 32, 32);
    QVERIFY(p016);
    tagHdr10AvFrame(p016.get(), AVCHROMA_LOC_LEFT);
    fillConstantPatchFrame(p016.get(), 512, 512, 512);

    QCOMPARE(effectiveFramePixelFormat(p016.get()), AV_PIX_FMT_P016LE);
    QCOMPARE(pixelFormatBitDepth(AV_PIX_FMT_P016LE), 16);

    const PreviewVideoFrame hdrFrame = makePreviewFrame(p016.get(), 0, hdr10Stream);
    QVERIFY(hdrFrame.isValid());
    QCOMPARE(hdrFrame.resolvedPixelFormat(), AV_PIX_FMT_P016LE);
    QCOMPARE(hdrFrame.containerBitDepth(), 16);
    QCOMPARE(hdrFrame.bitDepth(), 10);
    QVERIFY(hdrFrame.isTenBitOrMore());
    QVERIFY(hdrFrame.isHdr10());
    QCOMPARE(hdrFrame.chromaLocation, int(AVCHROMA_LOC_LEFT));
    QVERIFY(hdrFrame.colorConflicts.isEmpty());

    // 2. 8-bit NV12 with PQ tags must NEVER be classified as HDR10 on PreviewVideoFrame.
    UniqueAvFrame nv12(av_frame_alloc());
    QVERIFY(nv12);
    nv12->format = AV_PIX_FMT_NV12;
    nv12->width = 16;
    nv12->height = 16;
    QCOMPARE(av_frame_get_buffer(nv12.get(), 16), 0);
    tagHdr10AvFrame(nv12.get());

    const PreviewVideoFrame badFrame = makePreviewFrame(nv12.get(), 0, hdr10Stream);
    QVERIFY(badFrame.isValid());
    QCOMPARE(badFrame.bitDepth(), 8);
    QVERIFY(!badFrame.isTenBitOrMore());
    QVERIFY(!badFrame.isHdr10());
    QVERIFY(badFrame.colorConflicts.contains(ColorConflictField::BitDepth));
    QCOMPARE(badFrame.colorKind, ColorSignalKind::Unsupported);

    // 3. Hardware AVFrame with hw_frames_ctx == nullptr (containerBitDepth == -1, e.g. MediaCodec/unknown)
    // must never inherit streamSignal.bitDepth == 10 or be labeled Hdr10.
    for (const AVPixelFormat hwFmt : {AV_PIX_FMT_CUDA, AV_PIX_FMT_MEDIACODEC}) {
        UniqueAvFrame hwUnknown(av_frame_alloc());
        QVERIFY(hwUnknown);
        hwUnknown->format = hwFmt;
        hwUnknown->width = 16;
        hwUnknown->height = 16;
        hwUnknown->buf[0] = av_buffer_allocz(16);
        QVERIFY(hwUnknown->buf[0] != nullptr);
        tagHdr10AvFrame(hwUnknown.get());

        const PreviewVideoFrame hwUnknownFrame = makePreviewFrame(hwUnknown.get(), 0, hdr10Stream);
        QVERIFY(hwUnknownFrame.isValid());
        QCOMPARE(hwUnknownFrame.containerBitDepth(), -1);
        QCOMPARE(hwUnknownFrame.bitDepth(), -1);
        QVERIFY(!hwUnknownFrame.isTenBitOrMore());
        QVERIFY(!hwUnknownFrame.isHdr10());
    }

    // 4. Hardware AVFrame with sw_format == AV_PIX_FMT_NV12 against an HDR10 stream must report
    // 8-bit container/resolved depth and BitDepth conflict, never Hdr10.
    UniqueAvFrame hwNv12(av_frame_alloc());
    QVERIFY(hwNv12);
    hwNv12->format = AV_PIX_FMT_CUDA;
    hwNv12->width = 16;
    hwNv12->height = 16;
    hwNv12->buf[0] = av_buffer_allocz(16);
    hwNv12->hw_frames_ctx = av_buffer_allocz(sizeof(AVHWFramesContext));
    QVERIFY(hwNv12->buf[0] != nullptr && hwNv12->hw_frames_ctx != nullptr);
    reinterpret_cast<AVHWFramesContext *>(hwNv12->hw_frames_ctx->data)->sw_format = AV_PIX_FMT_NV12;
    tagHdr10AvFrame(hwNv12.get());

    const PreviewVideoFrame hwNv12Frame = makePreviewFrame(hwNv12.get(), 0, hdr10Stream);
    QVERIFY(hwNv12Frame.isValid());
    QCOMPARE(hwNv12Frame.resolvedPixelFormat(), AV_PIX_FMT_NV12);
    QCOMPARE(hwNv12Frame.containerBitDepth(), 8);
    QCOMPARE(hwNv12Frame.bitDepth(), 8);
    QVERIFY(!hwNv12Frame.isTenBitOrMore());
    QVERIFY(!hwNv12Frame.isHdr10());
    QVERIFY(hwNv12Frame.colorConflicts.contains(ColorConflictField::BitDepth));
    QCOMPARE(hwNv12Frame.colorKind, ColorSignalKind::Unsupported);
}

void TestHdrDecode::clipReaderHdr10DecodeSeekRotationAndFallback()
{
    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg executable not available in PATH");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString clipPath = dir.filePath(QStringLiteral("hdr10_quad_64x48.mkv"));

    const auto cGray = pqNitsToLimited10({203.0, 203.0, 203.0});
    const auto cRed = pqNitsToLimited10({1000.0, 0.0, 0.0});
    const auto cGreen = pqNitsToLimited10({0.0, 1000.0, 0.0});
    const auto cWhite = pqNitsToLimited10({1000.0, 1000.0, 1000.0});
    QVERIFY(cGray && cRed && cGreen && cWhite);

    std::vector<uint8_t> raw;
    writeRawYuv420P10QuadrantFrame(raw, 64, 48, *cGray, *cRed, *cGreen, *cWhite);
    const QByteArray rawBytes(reinterpret_cast<const char *>(raw.data()), int(raw.size()));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, clipPath, 64, 48, 25, 25, QStringLiteral("ffv1"), rawBytes));

    ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Software);
    const auto restoreHwMode = qScopeGuard([] {
        ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Auto,
                                          drift::hwaccel::Backend::None);
    });

    ClipReader reader;
    QVERIFY(reader.open(clipPath));

    PreviewVideoFrame f0;
    QVERIFY(reader.readPreviewVideoFrame(0, f0, 64, 48));
    QVERIFY(f0.isValid());
    QVERIFY(!f0.fromHardwareDecode);
    QVERIFY(f0.isTenBitOrMore());
    QVERIFY(f0.isHdr10());
    QCOMPARE(f0.displayWidth(), 64);
    QCOMPARE(f0.displayHeight(), 48);

    // Seek forward and back to verify timestamp / cursor stability.
    PreviewVideoFrame fLate;
    QVERIFY(reader.readPreviewVideoFrame(600000, fLate, 64, 48));
    QVERIFY(fLate.isValid());
    QVERIFY(fLate.ptsUs >= 480000);
    QVERIFY(fLate.isHdr10());

    PreviewVideoFrame fEarly;
    QVERIFY(reader.readPreviewVideoFrame(80000, fEarly, 64, 48));
    QVERIFY(fEarly.isValid());
    QVERIFY(fEarly.ptsUs <= 120000);

    // Rotation must rotate display dimensions while preserving 10-bit HDR10 metadata.
    reader.setRotationCorrection(90);
    PreviewVideoFrame fRot;
    QVERIFY(reader.readPreviewVideoFrame(0, fRot, 64, 64));
    QVERIFY(fRot.isValid());
    QCOMPARE(fRot.displayWidth(), 48);
    QCOMPARE(fRot.displayHeight(), 64);
    QVERIFY(fRot.isHdr10());

    // CPU QImage path (readVideoFrameAt) uses HDR10 preview tone mapping and stays upright.
    reader.setRotationCorrection(0);
    QImage sdrThumb;
    QVERIFY(reader.readVideoFrameAt(0, sdrThumb, 64, 48));
    QCOMPARE(sdrThumb.size(), QSize(64, 48));
    const QRgb topLeft = sdrThumb.pixel(16, 12);
    const QRgb botRight = sdrThumb.pixel(48, 36);
    QVERIFY(qRed(botRight) > qRed(topLeft)); // 1000 nits > 203 nits

    // ClipReaderPool ownership check: dropping pool after reading leaves caller's PreviewVideoFrame valid.
    PreviewVideoFrame pooled =
        ClipReaderPool::instance().readPreviewVideoFrame(clipPath, 1001, 0, 64, 48, 0);
    QVERIFY(pooled.isValid());
    QVERIFY(pooled.isHdr10());
    ClipReaderPool::instance().releasePath(clipPath);
    QVERIFY(pooled.isValid());
    QVERIFY(pooled.frame->data[0] != nullptr);
}

void TestHdrDecode::gpuHdr10PreviewPixelProofAndTelemetry()
{
    if (!GpuCompositor::isAvailable())
        QSKIP("OpenGL compositor unavailable");

    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg executable not available in PATH");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString hdrPath = dir.filePath(QStringLiteral("hdr10_calib_128x64.mkv"));
    const QString sdrPath = dir.filePath(QStringLiteral("sdr_bt601_128x64.mkv"));

    const auto cGray = pqNitsToLimited10({203.0, 203.0, 203.0});
    const auto cRed = pqNitsToLimited10({1000.0, 0.0, 0.0});
    const auto cBlue = pqNitsToLimited10({0.0, 0.0, 1000.0});
    const auto cPeak = pqNitsToLimited10({1000.0, 1000.0, 1000.0});
    QVERIFY(cGray && cRed && cBlue && cPeak);

    std::vector<uint8_t> raw;
    writeRawYuv420P10QuadrantFrame(raw, 128, 64, *cGray, *cRed, *cBlue, *cPeak);
    const QByteArray rawBytes(reinterpret_cast<const char *>(raw.data()), int(raw.size()));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, hdrPath, 128, 64, 25, 10, QStringLiteral("ffv1"), rawBytes));
    QVERIFY(generateLegacySdrBt601Clip(ffmpeg, sdrPath, 128, 64));

    // Software decode fallback path on GPU compositor (validates 10-bit PBO upload + shader tone map).
    ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Software);
    const auto restoreHwMode = qScopeGuard([] {
        ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Auto,
                                          drift::hwaccel::Backend::None);
        ClipReaderPool::instance().releaseAll();
    });

    Project hdrProject;
    hdrProject.setResolution(128, 64);
    hdrProject.setFps(25);
    Track hdrTrack;
    hdrTrack.type = TrackType::Video;
    Clip hdrClip;
    hdrClip.id = QStringLiteral("hdr_calib");
    hdrClip.type = ClipType::Video;
    hdrClip.path = hdrPath;
    hdrClip.timelineStart = 0;
    hdrClip.timelineDuration = 400000;
    hdrClip.srcIn = 0;
    hdrClip.srcOut = 400000;
    hdrTrack.clips << hdrClip;
    hdrProject.tracks() << hdrTrack;

    FrameCompositor compositor;
    compositor.setProject(&hdrProject);
    FrameCompositor::RenderOptions opts;
    opts.previewScale = 1.0;

    const QImage gpuOut = compositor.compositeAt(0, opts).convertToFormat(QImage::Format_RGBA8888);
    QCOMPARE(gpuOut.size(), QSize(128, 64));

    const GpuCompositor::VideoPreviewTelemetry hdrTelem = GpuCompositor::videoPreviewTelemetry();
    QCOMPARE(hdrTelem.sourceBitDepth, 10);
    QVERIFY(hdrTelem.uploadBitDepth >= 10);
    QCOMPARE(hdrTelem.colorSignal, QStringLiteral("hdr10"));
    QCOMPARE(hdrTelem.toneMapMode, QStringLiteral("hdr10-preview-sdr"));
    QVERIFY(!hdrTelem.hasColorConflicts);

    // Compare against CPU reference decoded frame at patch interiors (avoid quadrant seams).
    ClipReader refReader;
    QVERIFY(refReader.open(hdrPath));
    QImage cpuRef;
    QVERIFY(refReader.readVideoFrameAt(0, cpuRef, 128, 64));
    cpuRef = cpuRef.convertToFormat(QImage::Format_RGBA8888);
    QCOMPARE(cpuRef.size(), QSize(128, 64));

    QVERIFY(maxRgbDelta(gpuOut, cpuRef, 8, 8, 56, 24) <= 6.0);    // TL 203-nit gray
    QVERIFY(maxRgbDelta(gpuOut, cpuRef, 72, 8, 120, 24) <= 6.0);  // TR 1000-nit red
    QVERIFY(maxRgbDelta(gpuOut, cpuRef, 8, 40, 56, 56) <= 6.0);   // BL 1000-nit blue
    QVERIFY(maxRgbDelta(gpuOut, cpuRef, 72, 40, 120, 56) <= 6.0); // BR 1000-nit white

    // Also prove non-black calibrated pixel accuracy directly against hdrPreviewToneMapToSdr.
    QVERIFY(maxDeltaAgainstExpectedToneMap(gpuOut, 8, 8, 56, 24, {203.0, 203.0, 203.0}) <= 8.0);
    QVERIFY(maxDeltaAgainstExpectedToneMap(gpuOut, 72, 8, 120, 24, {1000.0, 0.0, 0.0}) <= 10.0);
    QVERIFY(maxDeltaAgainstExpectedToneMap(gpuOut, 8, 40, 56, 56, {0.0, 0.0, 1000.0}) <= 10.0);
    QVERIFY(maxDeltaAgainstExpectedToneMap(gpuOut, 72, 40, 120, 56, {1000.0, 1000.0, 1000.0}) <= 8.0);

    // Legacy SDR BT.601 clip must render untouched (8-bit upload, no HDR tone map).
    Project sdrProject;
    sdrProject.setResolution(128, 64);
    sdrProject.setFps(25);
    Track sdrTrack;
    sdrTrack.type = TrackType::Video;
    Clip sdrClip;
    sdrClip.id = QStringLiteral("sdr_bt601");
    sdrClip.type = ClipType::Video;
    sdrClip.path = sdrPath;
    sdrClip.timelineStart = 0;
    sdrClip.timelineDuration = 400000;
    sdrClip.srcIn = 0;
    sdrClip.srcOut = 400000;
    sdrTrack.clips << sdrClip;
    sdrProject.tracks() << sdrTrack;

    FrameCompositor sdrComp;
    sdrComp.setProject(&sdrProject);
    const QImage sdrOut = sdrComp.compositeAt(0, opts).convertToFormat(QImage::Format_RGBA8888);
    QCOMPARE(sdrOut.size(), QSize(128, 64));
    const QRgb sdrPx = sdrOut.pixel(64, 32);
    QVERIFY(qBlue(sdrPx) > qRed(sdrPx));
    const GpuCompositor::VideoPreviewTelemetry sdrTelem = GpuCompositor::videoPreviewTelemetry();
    QCOMPARE(sdrTelem.uploadBitDepth, 8);
    QCOMPARE(sdrTelem.toneMapMode, QStringLiteral("none"));

    // Preserve E1 export block on HDR10 projects.
    hdrProject.setColorMode(ProjectColorMode::Hdr10Pq);
    ExportSettings exportSettings = Exporter::defaultSettings();
    QString exportErr;
    QVERIFY(!Exporter::run(hdrProject, exportSettings, dir.filePath(QStringLiteral("blocked.mp4")),
                           &exportErr));
    QVERIFY(!exportErr.isEmpty());
}

void TestHdrDecode::nvdecP010CudaGlInteropCapability()
{
    const bool requireRealGpu = qEnvironmentVariableIntValue("DRIFT_REQUIRE_REAL_GPU") > 0;

    if (!GpuCompositor::isAvailable()) {
        if (requireRealGpu)
            QFAIL("DRIFT_REQUIRE_REAL_GPU=1 set, but GpuCompositor::isAvailable() is false");
        QSKIP("OpenGL compositor unavailable");
    }

    const drift::gl::GlStatusInfo glStatus = GpuCompositor::status();
    if (!glStatus.isReady() || glStatus.software) {
        const QString msg = QStringLiteral("Software/unready GL renderer (%1 / %2) — cannot validate real GPU NVDEC+GL interop")
                                .arg(glStatus.vendor, glStatus.renderer);
        if (requireRealGpu)
            QFAIL(qPrintable(msg));
        QSKIP(qPrintable(msg));
    }

    if (!glStatus.vendor.contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive)) {
        const QString msg = QStringLiteral("GL vendor is '%1' (%2), not NVIDIA — NVDEC CUDA/GL interop check skipped")
                                .arg(glStatus.vendor, glStatus.renderer);
        if (requireRealGpu)
            QFAIL(qPrintable(msg));
        QSKIP(qPrintable(msg));
    }

    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty()) {
        if (requireRealGpu)
            QFAIL("ffmpeg executable not available in PATH");
        QSKIP("ffmpeg executable not available in PATH");
    }

    QStringList encoderArgs;
    const QString encoder = findTenBitHwFriendlyEncoder(ffmpeg, encoderArgs);
    if (encoder.isEmpty()) {
        if (requireRealGpu)
            QFAIL("No 10-bit HEVC/AV1/VP9 ffmpeg encoder available for NVDEC synthetic fixture");
        QSKIP("No 10-bit HEVC/AV1/VP9 ffmpeg encoder available for NVDEC synthetic fixture");
    }

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    // Use dimensions above the NVDEC HEVC minimum on Turing (144x144).
    const QString hwClipPath = dir.filePath(QStringLiteral("nvdec_hdr10_256x256.mkv"));

    const auto cGray = pqNitsToLimited10({203.0, 203.0, 203.0});
    const auto cRed = pqNitsToLimited10({1000.0, 0.0, 0.0});
    const auto cBlue = pqNitsToLimited10({0.0, 0.0, 1000.0});
    const auto cPeak = pqNitsToLimited10({1000.0, 1000.0, 1000.0});
    QVERIFY(cGray && cRed && cBlue && cPeak);

    std::vector<uint8_t> raw;
    writeRawYuv420P10QuadrantFrame(raw, 256, 256, *cGray, *cRed, *cBlue, *cPeak);
    const QByteArray rawBytes(reinterpret_cast<const char *>(raw.data()), int(raw.size()));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, hwClipPath, 256, 256, 30, 15, encoder, rawBytes, encoderArgs));

    ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Hardware,
                                      drift::hwaccel::Backend::Cuda);
    const auto restoreHwMode = qScopeGuard([] {
        ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Auto,
                                          drift::hwaccel::Backend::None);
        ClipReaderPool::instance().releaseAll();
    });

    const quint64 fallbacksBefore = ClipReader::hardwareFallbackCount();
    ClipReader reader;
    QVERIFY(reader.open(hwClipPath));
    PreviewVideoFrame hwFrame;
    QVERIFY(reader.readPreviewVideoFrame(0, hwFrame, 256, 256));
    QVERIFY(hwFrame.isValid());
    QVERIFY(reader.hardwareAccelActive());
    QVERIFY(hwFrame.isHardware());
    QVERIFY(hwFrame.fromHardwareDecode);
    QVERIFY(hwFrame.resolvedPixelFormat() == AV_PIX_FMT_P010LE
            || hwFrame.resolvedPixelFormat() == AV_PIX_FMT_P016LE);
    QCOMPARE(hwFrame.bitDepth(), 10);
    QVERIFY(hwFrame.isHdr10());
    QCOMPARE(ClipReader::hardwareFallbackCount(), fallbacksBefore);

    Project project;
    project.setResolution(256, 256);
    project.setFps(30);
    Track track;
    track.type = TrackType::Video;
    Clip clip;
    clip.id = QStringLiteral("nvdec_hdr10");
    clip.type = ClipType::Video;
    clip.path = hwClipPath;
    clip.timelineStart = 0;
    clip.timelineDuration = 500000;
    clip.srcIn = 0;
    clip.srcOut = 500000;
    track.clips << clip;
    project.tracks() << track;

    FrameCompositor compositor;
    compositor.setProject(&project);
    FrameCompositor::RenderOptions opts;
    opts.previewScale = 1.0;

    const QImage gpuOut = compositor.compositeAt(0, opts).convertToFormat(QImage::Format_RGBA8888);
    QCOMPARE(gpuOut.size(), QSize(256, 256));

    const GpuCompositor::VideoPreviewTelemetry telem = GpuCompositor::videoPreviewTelemetry();
    QCOMPARE(telem.uploadPath, QStringLiteral("cuda-interop"));
    QCOMPARE(telem.sourceBitDepth, 10);
    QCOMPARE(telem.uploadBitDepth, 10);
    QCOMPARE(telem.colorSignal, QStringLiteral("hdr10"));
    QCOMPARE(telem.toneMapMode, QStringLiteral("hdr10-preview-sdr"));
    QVERIFY2(telem.fallbackReason.isEmpty(), qPrintable(telem.fallbackReason));
    QVERIFY(telem.isHardwareDecode);
    QVERIFY(!telem.hasColorConflicts);

    // Compare against CPU reference rendered from software ffv1 or CPU-converted decoded patches.
    QImage cpuRef;
    QVERIFY(reader.readVideoFrameAt(0, cpuRef, 256, 256));
    cpuRef = cpuRef.convertToFormat(QImage::Format_RGBA8888);
    QCOMPARE(cpuRef.size(), QSize(256, 256));

    QVERIFY(maxRgbDelta(gpuOut, cpuRef, 20, 20, 108, 88) <= 10.0);
    QVERIFY(maxRgbDelta(gpuOut, cpuRef, 148, 20, 236, 88) <= 12.0);
    QVERIFY(maxRgbDelta(gpuOut, cpuRef, 20, 168, 108, 216) <= 12.0);
    QVERIFY(maxRgbDelta(gpuOut, cpuRef, 148, 168, 236, 216) <= 10.0);

    // Direct calibrated reference proof against hdrPreviewToneMapToSdr (lossy HEVC/VP9 quantization tolerance).
    QVERIFY(maxDeltaAgainstExpectedToneMap(gpuOut, 20, 20, 108, 88, {203.0, 203.0, 203.0}) <= 14.0);
    QVERIFY(maxDeltaAgainstExpectedToneMap(gpuOut, 148, 20, 236, 88, {1000.0, 0.0, 0.0}) <= 18.0);
    QVERIFY(maxDeltaAgainstExpectedToneMap(gpuOut, 20, 168, 108, 216, {0.0, 0.0, 1000.0}) <= 18.0);
    QVERIFY(maxDeltaAgainstExpectedToneMap(gpuOut, 148, 168, 236, 216, {1000.0, 1000.0, 1000.0}) <= 14.0);
}

QTEST_MAIN(TestHdrDecode)
#include "tst_hdrdecode.moc"
