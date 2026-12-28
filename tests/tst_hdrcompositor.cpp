#include <QtTest>

#include "core/color/ColorSignalMetadata.h"
#include "core/color/ProjectColorConfig.h"
#include "core/edit/TimelineOps.h"
#include "core/effects/Mask.h"
#include "core/project/Project.h"
#include "core/project/Track.h"
#include "core/project/Transition.h"
#include "core/project/clip/Clip.h"
#include "engine/color/HdrColorMath.h"
#include "engine/color/HdrFrameConverter.h"
#include "engine/color/HdrReferenceCompositor.h"
#include "engine/compositor/FrameCompositor.h"
#include "engine/compositor/GpuCompositor.h"
#include "engine/decode/hw/HwAccel.h"
#include "engine/decode/readers/ClipReader.h"
#include "engine/decode/readers/ClipReaderPool.h"
#include "engine/decode/readers/PreviewVideoFrame.h"
#include "engine/encode/export/Exporter.h"
#include "engine/gpu/GlRuntime.h"
#include "engine/packages/animations/AnimationCatalog.h"
#include "engine/packages/assets/FontCatalog.h"
#include "engine/packages/effects/EffectCatalog.h"
#include "engine/packages/transitions/TransitionCatalog.h"

#include <QColor>
#include <QFileInfo>
#include <QImage>
#include <QPainter>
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

void writeU16Le(uint8_t *dst, uint16_t v)
{
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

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

UniqueAvFrame makeYuv420P10Frame(int width, int height, AVChromaLocation chroma = AVCHROMA_LOC_TOPLEFT)
{
    UniqueAvFrame f(av_frame_alloc());
    if (!f)
        return nullptr;
    f->format = AV_PIX_FMT_YUV420P10LE;
    f->width = width;
    f->height = height;
    f->color_primaries = AVCOL_PRI_BT2020;
    f->color_trc = AVCOL_TRC_SMPTE2084;
    f->colorspace = AVCOL_SPC_BT2020_NCL;
    f->color_range = AVCOL_RANGE_MPEG;
    f->chroma_location = chroma;
    if (av_frame_get_buffer(f.get(), 32) < 0)
        return nullptr;
    return f;
}

void fillYuv420P10PatchRect(AVFrame *f, int x0, int y0, int x1, int y1, const Ycbcr10 &c)
{
    for (int y = y0; y < y1; ++y) {
        uint8_t *yRow = f->data[0] + size_t(y) * size_t(f->linesize[0]);
        for (int x = x0; x < x1; ++x)
            writeU16Le(yRow + size_t(x) * 2u, static_cast<uint16_t>(c.y));
    }
    const int cx0 = x0 / 2;
    const int cx1 = (x1 + 1) / 2;
    const int cy0 = y0 / 2;
    const int cy1 = (y1 + 1) / 2;
    for (int cy = cy0; cy < cy1; ++cy) {
        uint8_t *uRow = f->data[1] + size_t(cy) * size_t(f->linesize[1]);
        uint8_t *vRow = f->data[2] + size_t(cy) * size_t(f->linesize[2]);
        for (int cx = cx0; cx < cx1; ++cx) {
            writeU16Le(uRow + size_t(cx) * 2u, static_cast<uint16_t>(c.cb));
            writeU16Le(vRow + size_t(cx) * 2u, static_cast<uint16_t>(c.cr));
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

QByteArray packYuv420P10Bytes(const AVFrame *f)
{
    const int w = f->width;
    const int h = f->height;
    const int cw = (w + 1) / 2;
    const int ch = (h + 1) / 2;
    QByteArray out;
    out.reserve((w * h + cw * ch * 2) * 2);
    for (int y = 0; y < h; ++y)
        out.append(reinterpret_cast<const char *>(f->data[0] + size_t(y) * size_t(f->linesize[0])), w * 2);
    for (int cy = 0; cy < ch; ++cy)
        out.append(reinterpret_cast<const char *>(f->data[1] + size_t(cy) * size_t(f->linesize[1])), cw * 2);
    for (int cy = 0; cy < ch; ++cy)
        out.append(reinterpret_cast<const char *>(f->data[2] + size_t(cy) * size_t(f->linesize[2])), cw * 2);
    return out;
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

Rgb meanRgbaRegion(const LinearRec2020Frame &frame, int x0, int y0, int x1, int y1, double *alphaOut = nullptr)
{
    double sr = 0.0, sg = 0.0, sb = 0.0, sa = 0.0;
    int count = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const size_t idx = (size_t(y) * size_t(frame.width) + size_t(x)) * 4u;
            sr += frame.rgbaNits[idx + 0u];
            sg += frame.rgbaNits[idx + 1u];
            sb += frame.rgbaNits[idx + 2u];
            sa += frame.rgbaNits[idx + 3u];
            ++count;
        }
    }
    if (count == 0)
        return {};
    if (alphaOut)
        *alphaOut = sa / count;
    return {sr / count, sg / count, sb / count};
}

double maxDeltaRegion(const LinearRec2020Frame &a, const LinearRec2020Frame &b,
                      int x0, int y0, int x1, int y1)
{
    double maxD = 0.0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const size_t idx = (size_t(y) * size_t(a.width) + size_t(x)) * 4u;
            for (size_t c = 0; c < 3; ++c)
                maxD = std::max(maxD, std::abs(double(a.rgbaNits[idx + c]) - double(b.rgbaNits[idx + c])));
        }
    }
    return maxD;
}

double maxSdrRgbDelta(const QImage &a, const QImage &b, int x0, int y0, int x1, int y1)
{
    const QImage ia = a.convertToFormat(QImage::Format_RGBA8888);
    const QImage ib = b.convertToFormat(QImage::Format_RGBA8888);
    double maxD = 0.0;
    for (int y = y0; y < y1; ++y) {
        const uint8_t *pa = ia.constScanLine(y);
        const uint8_t *pb = ib.constScanLine(y);
        for (int x = x0; x < x1; ++x) {
            for (int c = 0; c < 3; ++c) {
                maxD = std::max(maxD, std::abs(double(pa[x * 4 + c]) - double(pb[x * 4 + c])));
            }
        }
    }
    return maxD;
}

Project makeHdrProject(int w, int h, int fps = 25, double sdrWhiteNits = 203.0)
{
    Project p;
    p.setResolution(w, h);
    p.setFps(fps);
    ProjectColorSettings cs;
    cs.mode = ProjectColorMode::Hdr10Pq;
    cs.sdrWhiteNits = sdrWhiteNits;
    p.setColorSettings(cs);
    p.tracks().clear();
    return p;
}

Clip makeVideoClip(const QString &id, const QString &path, TimeUs start, TimeUs dur)
{
    Clip c;
    c.id = id;
    c.type = ClipType::Video;
    c.path = path;
    c.timelineStart = start;
    c.timelineDuration = dur;
    c.srcIn = 0;
    c.srcOut = dur;
    return c;
}

Clip makeImageClip(const QString &id, const QString &path, TimeUs start, TimeUs dur)
{
    Clip c;
    c.id = id;
    c.type = ClipType::Image;
    c.path = path;
    c.timelineStart = start;
    c.timelineDuration = dur;
    return c;
}

} // namespace

class TestHdrCompositor : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void hdrFloatWorkingSpacePrecisionAndNoSdrClamp();
    void hdrGradientPreservesSmoothMonotonicAboveSdrWhite();
    void sdrContentAndPremultipliedAlphaInHdr();
    void hdrCutsCropTransformAndDissolve();
    void hdrSdrTextOverlay();
    void hdrPostCompositionPreviewVsFloatReadbackAndRejectSdrExport();
    void hdrColorEffectsPreserveHighlightsAndAlpha();
    void hdrRejectsUnsupportedPathsExplicitly();
    void sdrLegacyParityAndBoundedMemory();
    void realNvidiaHdrCompositorProof();
};

void TestHdrCompositor::initTestCase()
{
    reloadEffectCatalog({QString::fromUtf8(DRIFT_TEST_EFFECTS_DIR)});
    reloadTransitionCatalog({QString::fromUtf8(DRIFT_TEST_TRANSITIONS_DIR)});
#ifdef DRIFT_TEST_ANIMATIONS_DIR
    reloadAnimationCatalog({QString::fromUtf8(DRIFT_TEST_ANIMATIONS_DIR)});
#else
    reloadAnimationCatalog();
#endif
#ifdef DRIFT_TEST_FONTS_DIR
    reloadFontCatalog({QString::fromUtf8(DRIFT_TEST_FONTS_DIR)});
#else
    reloadFontCatalog();
#endif
}

void TestHdrCompositor::hdrFloatWorkingSpacePrecisionAndNoSdrClamp()
{
    if (!GpuCompositor::isAvailable())
        QSKIP("OpenGL compositor unavailable");
    if (!GpuCompositor::supportsHdrFloatCompositing())
        QSKIP("GL_RGBA16F float targets unavailable on this GL context");

    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg executable not available");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const int W = 192;
    const int H = 128;
    UniqueAvFrame src = makeYuv420P10Frame(W, H);
    QVERIFY(src);

    // 6 calibrated patches (3x2): 203 white, 1000 white, 4000 white, 1000 R, 1000 G, 1000 B.
    const auto pGray203 = pqNitsToLimited10({203.0, 203.0, 203.0});
    const auto pWhite1000 = pqNitsToLimited10({1000.0, 1000.0, 1000.0});
    const auto pWhite4000 = pqNitsToLimited10({4000.0, 4000.0, 4000.0});
    const auto pRed1000 = pqNitsToLimited10({1000.0, 0.0, 0.0});
    const auto pGreen1000 = pqNitsToLimited10({0.0, 1000.0, 0.0});
    const auto pBlue1000 = pqNitsToLimited10({0.0, 0.0, 1000.0});
    QVERIFY(pGray203 && pWhite1000 && pWhite4000 && pRed1000 && pGreen1000 && pBlue1000);

    fillYuv420P10PatchRect(src.get(), 0, 0, 64, 64, *pGray203);
    fillYuv420P10PatchRect(src.get(), 64, 0, 128, 64, *pWhite1000);
    fillYuv420P10PatchRect(src.get(), 128, 0, 192, 64, *pWhite4000);
    fillYuv420P10PatchRect(src.get(), 0, 64, 64, 128, *pRed1000);
    fillYuv420P10PatchRect(src.get(), 64, 64, 128, 128, *pGreen1000);
    fillYuv420P10PatchRect(src.get(), 128, 64, 192, 128, *pBlue1000);

    const QString clipPath = dir.filePath(QStringLiteral("hdr_patches_lossless.mkv"));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, clipPath, W, H, 25, 6, QStringLiteral("ffv1"),
                                   packYuv420P10Bytes(src.get()), {QStringLiteral("-threads"), QStringLiteral("2")}));

    LinearRec2020Frame cpuRef;
    QString err;
    QVERIFY2(convertFrameToLinearRec2020Nits(src.get(), makeHdr10Signal(), cpuRef, &err), qPrintable(err));

    ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Software);
    const auto restoreHw = qScopeGuard([] {
        ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Auto, {});
        ClipReaderPool::instance().releaseAll();
    });

    Project project = makeHdrProject(W, H, 25, 203.0);
    Track track;
    track.type = TrackType::Video;
    track.clips << makeVideoClip(QStringLiteral("hdr_patches"), clipPath, 0, 240'000);
    project.tracks() << track;

    FrameCompositor compositor;
    compositor.setProject(&project);
    FrameCompositor::RenderOptions opts;
    opts.previewScale = 1.0;

    LinearRec2020Frame gpuOut;
    QVERIFY2(compositor.compositeLinearRec2020At(0, opts, gpuOut, &err), qPrintable(err));
    QCOMPARE(gpuOut.width, W);
    QCOMPARE(gpuOut.height, H);

    const GpuCompositor::VideoPreviewTelemetry tel = GpuCompositor::videoPreviewTelemetry();
    QCOMPARE(tel.sourceBitDepth, 10);
    QVERIFY(tel.uploadBitDepth >= 10);
    QCOMPARE(tel.colorSignal, QStringLiteral("hdr10"));
    QCOMPARE(tel.workingColorSpace, QStringLiteral("hdr-linear-rec2020-nits"));
    QCOMPARE(tel.toneMapMode, QStringLiteral("none"));
    QVERIFY(tel.floatTarget);

    // Compare interior patches against CPU float reference and verify NO SDR clamp or double PQ.
    QVERIFY(maxDeltaRegion(gpuOut, cpuRef, 8, 8, 56, 56) <= 1.0);
    QVERIFY(maxDeltaRegion(gpuOut, cpuRef, 72, 8, 120, 56) <= 2.0);
    QVERIFY(maxDeltaRegion(gpuOut, cpuRef, 136, 8, 184, 56) <= 8.0);
    QVERIFY(maxDeltaRegion(gpuOut, cpuRef, 8, 72, 56, 120) <= 2.0);
    QVERIFY(maxDeltaRegion(gpuOut, cpuRef, 72, 72, 120, 120) <= 2.0);
    QVERIFY(maxDeltaRegion(gpuOut, cpuRef, 136, 72, 184, 120) <= 2.0);

    const Rgb m203 = meanRgbaRegion(gpuOut, 8, 8, 56, 56);
    const Rgb m1000 = meanRgbaRegion(gpuOut, 72, 8, 120, 56);
    const Rgb m4000 = meanRgbaRegion(gpuOut, 136, 8, 184, 56);
    const Rgb mRed = meanRgbaRegion(gpuOut, 8, 72, 56, 120);
    QVERIFY(std::abs(m203.r - 203.0) < 2.0);
    QVERIFY(m1000.r > 990.0 && m1000.r < 1010.0);
    QVERIFY(m4000.r > 3970.0 && m4000.r < 4030.0);
    QVERIFY(mRed.r > 990.0 && mRed.g < 2.0 && mRed.b < 2.0);
}

void TestHdrCompositor::hdrGradientPreservesSmoothMonotonicAboveSdrWhite()
{
    if (!GpuCompositor::isAvailable() || !GpuCompositor::supportsHdrFloatCompositing())
        QSKIP("Float OpenGL compositor unavailable");
    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg unavailable");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const int W = 256;
    const int H = 32;
    UniqueAvFrame grad = makeYuv420P10Frame(W, H);
    QVERIFY(grad);

    for (int x = 0; x < W; ++x) {
        const double nits = (double(x) / double(W - 1)) * 4000.0;
        const auto code = pqNitsToLimited10({nits, nits, nits}, LimitedQuantizePolicy::ClipToNominal);
        QVERIFY(code.has_value());
        for (int y = 0; y < H; ++y) {
            writeU16Le(grad->data[0] + size_t(y) * size_t(grad->linesize[0]) + size_t(x) * 2u,
                       static_cast<uint16_t>(code->y));
        }
    }
    for (int cy = 0; cy < H / 2; ++cy) {
        uint8_t *uRow = grad->data[1] + size_t(cy) * size_t(grad->linesize[1]);
        uint8_t *vRow = grad->data[2] + size_t(cy) * size_t(grad->linesize[2]);
        for (int cx = 0; cx < W / 2; ++cx) {
            writeU16Le(uRow + size_t(cx) * 2u, 512);
            writeU16Le(vRow + size_t(cx) * 2u, 512);
        }
    }

    const QString clipPath = dir.filePath(QStringLiteral("hdr_grad.mkv"));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, clipPath, W, H, 25, 4, QStringLiteral("ffv1"),
                                   packYuv420P10Bytes(grad.get()), {QStringLiteral("-threads"), QStringLiteral("2")}));

    LinearRec2020Frame cpuRef;
    QVERIFY(convertFrameToLinearRec2020Nits(grad.get(), makeHdr10Signal(), cpuRef));

    Project project = makeHdrProject(W, H);
    Track track;
    track.type = TrackType::Video;
    track.clips << makeVideoClip(QStringLiteral("grad"), clipPath, 0, 160'000);
    project.tracks() << track;

    FrameCompositor compositor;
    compositor.setProject(&project);
    LinearRec2020Frame gpuOut;
    QString err;
    QVERIFY2(compositor.compositeLinearRec2020At(0, {}, gpuOut, &err), qPrintable(err));

    const int row = H / 2;
    float prev = -1.0f;
    for (int x = 0; x < W; ++x) {
        const size_t idx = (size_t(row) * size_t(W) + size_t(x)) * 4u;
        const float r = gpuOut.rgbaNits[idx];
        const float refR = cpuRef.rgbaNits[idx];
        QVERIFY(r >= prev - 0.5f);
        QVERIFY(std::abs(r - refR) <= std::max(1.0f, refR * 0.005f));
        prev = r;
    }
    QVERIFY(prev > 3950.0f);
}

void TestHdrCompositor::sdrContentAndPremultipliedAlphaInHdr()
{
    if (!GpuCompositor::isAvailable() || !GpuCompositor::supportsHdrFloatCompositing())
        QSKIP("Float OpenGL compositor unavailable");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const int W = 128;
    const int H = 128;

    // Straight-alpha PNG: opaque white left, 50% alpha white right, plus saturated red patch.
    QImage sdrImg(W, H, QImage::Format_RGBA8888);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            if (y < H / 2)
                sdrImg.setPixelColor(x, y, x < W / 2 ? QColor(255, 255, 255, 255) : QColor(255, 255, 255, 128));
            else
                sdrImg.setPixelColor(x, y, x < W / 2 ? QColor(255, 0, 0, 255) : QColor(0, 0, 0, 0));
        }
    }
    const QString sdrPath = dir.filePath(QStringLiteral("sdr_overlay.png"));
    QVERIFY(sdrImg.save(sdrPath));

    // HDR10 1000-nit neutral background frame supplied directly in GpuScene for exact reference test.
    UniqueAvFrame bgFrame = makeYuv420P10Frame(W, H);
    QVERIFY(bgFrame);
    const auto bgCode = pqNitsToLimited10({1000.0, 1000.0, 1000.0});
    QVERIFY(bgCode);
    fillYuv420P10PatchRect(bgFrame.get(), 0, 0, W, H, *bgCode);

    PreviewVideoFrame bgPv = makePreviewFrame(bgFrame.get(), 0, makeHdr10Signal());
    QVERIFY(bgPv.isHdr10());

    GpuScene scene;
    scene.canvasSize = QSize(W, H);
    scene.colorSpace = GpuScene::ColorSpace::HdrLinearRec2020Nits;
    scene.sdrWhiteNits = 203.0;

    GpuItem bgItem;
    bgItem.layer.valid = true;
    bgItem.layer.video = bgPv;
    bgItem.layer.rect = QRectF(0, 0, W, H);
    scene.items << bgItem;

    GpuItem fgItem;
    fgItem.layer.valid = true;
    fgItem.layer.source = sdrImg;
    fgItem.layer.rect = QRectF(0, 0, W, H);
    scene.items << fgItem;

    LinearRec2020Frame gpuOut;
    QString err;
    QVERIFY2(GpuCompositor::renderLinearRec2020(scene, gpuOut, &err), qPrintable(err));

    // CPU reference composite.
    LinearRec2020Frame cpuCanvas;
    QVERIFY(convertFrameToLinearRec2020Nits(bgFrame.get(), makeHdr10Signal(), cpuCanvas));
    const double bgRefNits = meanRgbaRegion(cpuCanvas, 0, 0, W, H).r;
    QVERIFY(bgRefNits > 995.0 && bgRefNits < 1006.0);
    LinearRec2020Frame sdrLin;
    QVERIFY(convertQImageToLinearRec2020Nits(sdrImg, sdrLin, 203.0, SdrTransfer::Srgb));
    QVERIFY(compositeLayerOver(cpuCanvas, sdrLin, QRectF(0, 0, W, H)));

    QVERIFY(maxDeltaRegion(gpuOut, cpuCanvas, 8, 8, 56, 56) <= 1.0);
    QVERIFY(maxDeltaRegion(gpuOut, cpuCanvas, 72, 8, 120, 56) <= 2.0);
    QVERIFY(maxDeltaRegion(gpuOut, cpuCanvas, 8, 72, 56, 120) <= 1.0);
    QVERIFY(maxDeltaRegion(gpuOut, cpuCanvas, 72, 72, 120, 120) <= 2.0);

    const Rgb opaqueWhite = meanRgbaRegion(gpuOut, 8, 8, 56, 56);
    const Rgb halfAlphaMix = meanRgbaRegion(gpuOut, 72, 8, 120, 56);
    const Rgb sdrRed = meanRgbaRegion(gpuOut, 8, 72, 56, 120);
    const Rgb transparentBg = meanRgbaRegion(gpuOut, 72, 72, 120, 120);

    // Opaque sRGB white -> 203 nits.
    QVERIFY(std::abs(opaqueWhite.r - 203.0) < 1.0);
    // 128/255 alpha white over decoded 10-bit 1000-nit HDR background in linear light.
    const double a = 128.0 / 255.0;
    const double expectedMix = a * 203.0 + (1.0 - a) * bgRefNits;
    QVERIFY(std::abs(halfAlphaMix.r - expectedMix) < 1.0);
    // sRGB red -> linear709To2020({203, 0, 0}) = {127.36, 14.03, 3.33}.
    QVERIFY(std::abs(sdrRed.r - 127.36) < 1.0);
    QVERIFY(std::abs(sdrRed.g - 14.03) < 0.5);
    QVERIFY(std::abs(sdrRed.b - 3.33) < 0.5);
    // Transparent region leaves decoded 10-bit HDR background untouched (code 723 -> ~1004.2 nits).
    QVERIFY(std::abs(transparentBg.r - bgRefNits) < 1.0);

    // Transparent HDR canvas preserves alpha=0 in empty quadrant and straight un-premul ~203 nits in 50%-alpha quadrant.
    {
        GpuScene transScene;
        transScene.canvasSize = QSize(W, H);
        transScene.colorSpace = GpuScene::ColorSpace::HdrLinearRec2020Nits;
        transScene.sdrWhiteNits = 203.0;
        transScene.backgroundColor = QColor(0, 0, 0, 0);
        transScene.items << fgItem;
        LinearRec2020Frame transOut;
        QVERIFY2(GpuCompositor::renderLinearRec2020(transScene, transOut, &err), qPrintable(err));
        double halfAlpha = 0.0;
        double emptyAlpha = 1.0;
        const Rgb halfStraight = meanRgbaRegion(transOut, 72, 8, 120, 56, &halfAlpha);
        const Rgb emptyStraight = meanRgbaRegion(transOut, 72, 72, 120, 120, &emptyAlpha);
        QVERIFY(std::abs(halfAlpha - a) < 0.01);
        QVERIFY(std::abs(halfStraight.r - 203.0) < 1.5);
        QVERIFY(emptyAlpha < 1e-4 && emptyStraight.r < 1e-4);
    }

    // Custom project sdrWhiteNits = 100.0 via FrameCompositor.
    Project customProj = makeHdrProject(W, H, 25, 100.0);
    Track t;
    t.type = TrackType::Video;
    t.clips << makeImageClip(QStringLiteral("sdr_100"), sdrPath, 0, 200'000);
    customProj.tracks() << t;
    FrameCompositor comp;
    comp.setProject(&customProj);
    LinearRec2020Frame out100;
    QVERIFY2(comp.compositeLinearRec2020At(0, {}, out100, &err), qPrintable(err));
    const Rgb white100 = meanRgbaRegion(out100, 8, 8, 56, 56);
    QVERIFY(std::abs(white100.r - 100.0) < 1.0);

    // Premultiplied alpha filtering check: scaled/rotated SDR white card over 1000-nit HDR10 background
    // must not dip below 203 nits at alpha edges (no black fringe).
    QImage card(32, 32, QImage::Format_RGBA8888);
    card.fill(Qt::transparent);
    {
        QPainter p(&card);
        p.fillRect(4, 4, 24, 24, Qt::white);
    }
    GpuScene edgeScene;
    edgeScene.canvasSize = QSize(W, H);
    edgeScene.colorSpace = GpuScene::ColorSpace::HdrLinearRec2020Nits;
    edgeScene.sdrWhiteNits = 203.0;
    edgeScene.items << bgItem;
    GpuItem cardItem;
    cardItem.layer.valid = true;
    cardItem.layer.source = card;
    cardItem.layer.rect = QRectF(32, 32, 64, 64);
    cardItem.layer.rotation = 23.0;
    edgeScene.items << cardItem;

    LinearRec2020Frame edgeOut;
    QVERIFY2(GpuCompositor::renderLinearRec2020(edgeScene, edgeOut, &err), qPrintable(err));
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const float r = edgeOut.rgbaNits[(size_t(y) * size_t(W) + size_t(x)) * 4u];
            QVERIFY2(r >= 200.0f && r <= float(bgRefNits + 2.0), "Edge filtering produced out-of-bounds dark fringe");
        }
    }

    // Downscaled (minifies -> mipmappedLayerCopy) semi-transparent SDR image over 1000-nit HDR background:
    // must NOT double-premultiply rgb * a^2 or clamp background highlights above SDR white.
    {
        GpuScene downScene;
        downScene.canvasSize = QSize(W, H);
        downScene.colorSpace = GpuScene::ColorSpace::HdrLinearRec2020Nits;
        downScene.sdrWhiteNits = 203.0;
        downScene.items << bgItem;
        GpuItem miniItem;
        miniItem.layer.valid = true;
        miniItem.layer.source = sdrImg; // 128x128 drawn at 48x48 -> mipmappedLayerCopy triggers
        miniItem.layer.rect = QRectF(40, 40, 48, 48);
        downScene.items << miniItem;

        LinearRec2020Frame downOut;
        QVERIFY2(GpuCompositor::renderLinearRec2020(downScene, downOut, &err), qPrintable(err));
        const Rgb downOpaque = meanRgbaRegion(downOut, 44, 44, 60, 60);
        const Rgb downHalf = meanRgbaRegion(downOut, 68, 44, 84, 60);
        const Rgb downBg = meanRgbaRegion(downOut, 4, 4, 24, 24);
        QVERIFY(std::abs(downOpaque.r - 203.0) < 2.0);
        QVERIFY(std::abs(downHalf.r - expectedMix) < 2.0);
        QVERIFY(std::abs(downBg.r - bgRefNits) < 1.0);
    }

    // AV_PIX_FMT_RGBA straight-alpha SDR video frame in HDR (both composited over HDR10 and rotated):
    // must premultiply after sRGB->linear Rec.2020 nits and preserve zero-halo edges.
    {
        UniqueAvFrame rgbaAv(av_frame_alloc());
        QVERIFY(rgbaAv);
        rgbaAv->format = AV_PIX_FMT_RGBA;
        rgbaAv->width = W;
        rgbaAv->height = H;
        rgbaAv->color_primaries = AVCOL_PRI_BT709;
        rgbaAv->color_trc = AVCOL_TRC_IEC61966_2_1;
        rgbaAv->colorspace = AVCOL_SPC_RGB;
        rgbaAv->color_range = AVCOL_RANGE_JPEG;
        QVERIFY(av_frame_get_buffer(rgbaAv.get(), 32) >= 0);
        for (int y = 0; y < H; ++y)
            std::memcpy(rgbaAv->data[0] + size_t(y) * size_t(rgbaAv->linesize[0]), sdrImg.constScanLine(y), size_t(W) * 4u);

        ColorSignalMetadata srgbSig;
        srgbSig.primaries = ColorPrimaries::Bt709;
        srgbSig.transfer = ColorTransfer::Srgb;
        srgbSig.range = ColorRange::Full;
        srgbSig.bitDepth = 8;
        PreviewVideoFrame rgbaPv = makePreviewFrame(rgbaAv.get(), 0, srgbSig);
        QVERIFY(rgbaPv.isValid());

        GpuScene rgbaScene;
        rgbaScene.canvasSize = QSize(W, H);
        rgbaScene.colorSpace = GpuScene::ColorSpace::HdrLinearRec2020Nits;
        rgbaScene.sdrWhiteNits = 203.0;
        rgbaScene.items << bgItem;
        GpuItem rgbaItem;
        rgbaItem.layer.valid = true;
        rgbaItem.layer.video = rgbaPv;
        rgbaItem.layer.rect = QRectF(0, 0, W, H);
        rgbaScene.items << rgbaItem;

        LinearRec2020Frame rgbaOut;
        QVERIFY2(GpuCompositor::renderLinearRec2020(rgbaScene, rgbaOut, &err), qPrintable(err));
        QVERIFY(maxDeltaRegion(rgbaOut, cpuCanvas, 8, 8, 56, 56) <= 1.5);
        QVERIFY(maxDeltaRegion(rgbaOut, cpuCanvas, 72, 8, 120, 56) <= 2.0);
        QVERIFY(maxDeltaRegion(rgbaOut, cpuCanvas, 8, 72, 56, 120) <= 1.5);
        QVERIFY(maxDeltaRegion(rgbaOut, cpuCanvas, 72, 72, 120, 120) <= 1.5);

        // Rotated & cropped AV_PIX_FMT_RGBA card over 1000-nit HDR background: zero dark filtering fringe.
        UniqueAvFrame cardAv(av_frame_alloc());
        QVERIFY(cardAv);
        cardAv->format = AV_PIX_FMT_RGBA;
        cardAv->width = 32;
        cardAv->height = 32;
        cardAv->color_primaries = AVCOL_PRI_BT709;
        cardAv->color_trc = AVCOL_TRC_IEC61966_2_1;
        cardAv->colorspace = AVCOL_SPC_RGB;
        cardAv->color_range = AVCOL_RANGE_JPEG;
        QVERIFY(av_frame_get_buffer(cardAv.get(), 32) >= 0);
        const QImage cardRgba = card.convertToFormat(QImage::Format_RGBA8888);
        for (int y = 0; y < 32; ++y)
            std::memcpy(cardAv->data[0] + size_t(y) * size_t(cardAv->linesize[0]), cardRgba.constScanLine(y), 32u * 4u);

        GpuScene cardVidScene;
        cardVidScene.canvasSize = QSize(W, H);
        cardVidScene.colorSpace = GpuScene::ColorSpace::HdrLinearRec2020Nits;
        cardVidScene.sdrWhiteNits = 203.0;
        cardVidScene.items << bgItem;
        GpuItem cardVidItem;
        cardVidItem.layer.valid = true;
        cardVidItem.layer.video = makePreviewFrame(cardAv.get(), 0, srgbSig);
        cardVidItem.layer.rect = QRectF(32, 32, 64, 64);
        cardVidItem.layer.rotation = 23.0;
        cardVidScene.items << cardVidItem;

        LinearRec2020Frame cardVidOut;
        QVERIFY2(GpuCompositor::renderLinearRec2020(cardVidScene, cardVidOut, &err), qPrintable(err));
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const float r = cardVidOut.rgbaNits[(size_t(y) * size_t(W) + size_t(x)) * 4u];
                QVERIFY2(r >= 200.0f && r <= float(bgRefNits + 2.0),
                         "AV_PIX_FMT_RGBA video edge produced dark fringe in HDR");
            }
        }
    }
}

void TestHdrCompositor::hdrCutsCropTransformAndDissolve()
{
    if (!GpuCompositor::isAvailable() || !GpuCompositor::supportsHdrFloatCompositing())
        QSKIP("Float OpenGL compositor unavailable");
    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg unavailable");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const int W = 128;
    const int H = 128;

    // Clip A: left half = 200 nits gray, right half = 400 nits gray (so crop x=[0.5, 1.0] isolates 400 nits).
    UniqueAvFrame fA = makeYuv420P10Frame(W, H);
    QVERIFY(fA);
    const auto c200 = pqNitsToLimited10({200.0, 200.0, 200.0});
    const auto c400 = pqNitsToLimited10({400.0, 400.0, 400.0});
    QVERIFY(c200 && c400);
    fillYuv420P10PatchRect(fA.get(), 0, 0, W / 2, H, *c200);
    fillYuv420P10PatchRect(fA.get(), W / 2, 0, W, H, *c400);
    const QString pathA = dir.filePath(QStringLiteral("clipA.mkv"));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, pathA, W, H, 25, 30, QStringLiteral("ffv1"),
                                   packYuv420P10Bytes(fA.get()), {QStringLiteral("-threads"), QStringLiteral("2")}));

    // Clip B: 1200 nits saturated red.
    UniqueAvFrame fB = makeYuv420P10Frame(W, H);
    QVERIFY(fB);
    const auto cRed1200 = pqNitsToLimited10({1200.0, 0.0, 0.0});
    QVERIFY(cRed1200);
    fillYuv420P10PatchRect(fB.get(), 0, 0, W, H, *cRed1200);
    const QString pathB = dir.filePath(QStringLiteral("clipB.mkv"));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, pathB, W, H, 25, 30, QStringLiteral("ffv1"),
                                   packYuv420P10Bytes(fB.get()), {QStringLiteral("-threads"), QStringLiteral("2")}));

    // Test 1: Cut + Crop + Transform + Opacity.
    Project proj = makeHdrProject(W, H, 25, 203.0);
    Track track;
    track.type = TrackType::Video;

    Clip clipA = makeVideoClip(QStringLiteral("A"), pathA, 0, 1'000'000);
    clipA.sourceFrame = QRectF(0.5, 0.0, 0.5, 1.0); // crops right half (400 nits)
    clipA.scaleX.setKeyframe(0, 0.5);
    clipA.scaleY.setKeyframe(0, 0.5);
    clipA.opacity.setKeyframe(0, 0.5);

    Clip clipB = makeVideoClip(QStringLiteral("B"), pathB, 1'000'000, 1'000'000);
    track.clips << clipA << clipB;

    Transition tr;
    tr.id = QStringLiteral("dissolve0");
    tr.fromClipId = clipA.id;
    tr.toClipId = clipB.id;
    tr.kindId = QStringLiteral("crossfade");
    tr.durationUs = 400'000; // [800ms .. 1200ms], midpoint at 1000ms
    track.transitions << tr;
    proj.tracks() << track;

    FrameCompositor compositor;
    compositor.setProject(&proj);
    QString err;

    // t = 200ms: cropped 400-nit clipA scaled to centre 64x64 at 0.5 opacity over black -> 200 nits centre, 0 outer.
    LinearRec2020Frame outCutA;
    QVERIFY2(compositor.compositeLinearRec2020At(200'000, {}, outCutA, &err), qPrintable(err));
    const Rgb centreA = meanRgbaRegion(outCutA, 48, 48, 80, 80);
    const Rgb cornerA = meanRgbaRegion(outCutA, 4, 4, 20, 20);
    QVERIFY(std::abs(centreA.r - 200.0) < 2.0);
    QVERIFY(cornerA.r < 0.5);

    // t = 1000ms: exact dissolve midpoint (progress = 0.5) between clipA (400 nits @ 0.5 opacity in centre,
    // transparent outside) and clipB (1200 nits red full frame).
    LinearRec2020Frame outDissolve;
    QVERIFY2(compositor.compositeLinearRec2020At(1'000'000, {}, outDissolve, &err), qPrintable(err));

    LinearRec2020Frame refA = makeSolidLinearRec2020Canvas(W, H, QColor(0, 0, 0, 0));
    LinearRec2020Frame linA;
    QVERIFY(convertFrameToLinearRec2020Nits(fA.get(), makeHdr10Signal(), linA));
    linA = cropLinearRec2020Frame(linA, clipA.sourceFrame);
    QVERIFY(compositeLayerOver(refA, linA, QRectF(32, 32, 64, 64), 0.0, false, false, 0.5));

    LinearRec2020Frame refB;
    QVERIFY(convertFrameToLinearRec2020Nits(fB.get(), makeHdr10Signal(), refB));
    LinearRec2020Frame refDissolve;
    QVERIFY(dissolveLinearRec2020Frames(refA, refB, 0.5, refDissolve));
    // Project uses opaque black canvas (BackgroundKind::Color = Qt::black), so isolated dissolve
    // output (centre alpha=0.75, outer alpha=0.5) composites over opaque black just like GpuCompositor.
    LinearRec2020Frame refFinal = makeSolidLinearRec2020Canvas(W, H, Qt::black);
    QVERIFY(compositeLayerOver(refFinal, refDissolve, QRectF(0, 0, W, H)));

    // Centre: 0.5 * (0.5*400) + 0.5 * (1200, 0, 0) ~ (700, 100, 100).
    // Outer (where A has alpha=0): 0.5 * (0,0,0,0) + 0.5 * (1200, 0, 0, 1) over black -> ~ (600, 0, 0).
    QVERIFY(maxDeltaRegion(outDissolve, refFinal, 48, 48, 80, 80) <= 3.0);
    QVERIFY(maxDeltaRegion(outDissolve, refFinal, 4, 4, 20, 20) <= 3.0);

    // t = 1500ms: after transition -> pure clipB (~1200 nits red; matches 10-bit PQ refB within 1.5 nits).
    LinearRec2020Frame outCutB;
    QVERIFY2(compositor.compositeLinearRec2020At(1'500'000, {}, outCutB, &err), qPrintable(err));
    const Rgb centreB = meanRgbaRegion(outCutB, 20, 20, 108, 108);
    const Rgb refBMean = meanRgbaRegion(refB, 20, 20, 108, 108);
    QVERIFY(std::abs(centreB.r - refBMean.r) < 1.5 && centreB.r > 1190.0 && centreB.r < 1215.0
            && centreB.g < 2.0);
}

void TestHdrCompositor::hdrSdrTextOverlay()
{
    if (!GpuCompositor::isAvailable() || !GpuCompositor::supportsHdrFloatCompositing())
        QSKIP("Float OpenGL compositor unavailable");
#ifndef DRIFT_WITH_SKIA
    QSKIP("Text clips require DRIFT_WITH_SKIA");
#endif
    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg unavailable");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const int W = 320;
    const int H = 180;
    UniqueAvFrame bg = makeYuv420P10Frame(W, H);
    QVERIFY(bg);
    const auto c1000 = pqNitsToLimited10({1000.0, 1000.0, 1000.0});
    QVERIFY(c1000);
    fillYuv420P10PatchRect(bg.get(), 0, 0, W, H, *c1000);

    const QString bgPath = dir.filePath(QStringLiteral("hdr_bg_text.mkv"));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, bgPath, W, H, 25, 4, QStringLiteral("ffv1"),
                                   packYuv420P10Bytes(bg.get()), {QStringLiteral("-threads"), QStringLiteral("2")}));

    Project proj = makeHdrProject(W, H, 25, 203.0);
    Track bgTrack;
    bgTrack.type = TrackType::Video;
    bgTrack.clips << makeVideoClip(QStringLiteral("bg"), bgPath, 0, 160'000);

    Track textTrack;
    textTrack.type = TrackType::Text;
    Clip textClip;
    textClip.id = QStringLiteral("title");
    textClip.type = ClipType::Text;
    textClip.textContent = QStringLiteral("IIII");
    textClip.timelineStart = 0;
    textClip.timelineDuration = 160'000;
    textClip.textStyle.pixelSize = 96;
    textClip.textStyle.layers = {solidFillLayer(QColor(255, 255, 255, 255))};
    textTrack.clips << textClip;

    // Top track composites in front in Drift.
    proj.tracks() << textTrack << bgTrack;

    FrameCompositor compositor;
    compositor.setProject(&proj);
    LinearRec2020Frame lin;
    QString err;
    QVERIFY2(compositor.compositeLinearRec2020At(0, {}, lin, &err), qPrintable(err));

    float minVal = 1e9f;
    float maxVal = -1.0f;
    int nearTextWhiteCount = 0;
    int nearHdrBgCount = 0;
    for (size_t i = 0; i < size_t(W) * size_t(H); ++i) {
        const float r = lin.rgbaNits[i * 4u];
        minVal = std::min(minVal, r);
        maxVal = std::max(maxVal, r);
        if (std::abs(r - 203.0f) < 5.0f)
            ++nearTextWhiteCount;
        if (std::abs(r - 1000.0f) < 5.0f)
            ++nearHdrBgCount;
    }

    // White text interior hits ~203 nits, background stays ~1000 nits, and NO pixel dips below 200 nits (no dark halo).
    QVERIFY(nearTextWhiteCount > 50);
    QVERIFY(nearHdrBgCount > 10000);
    QVERIFY2(minVal >= 198.0f, qPrintable(QStringLiteral("Dark halo minVal=%1").arg(minVal)));
    QVERIFY(maxVal >= 990.0f);

    // Preview QImage & texture must also succeed with post-composition tone map.
    const QImage preview = compositor.compositeAt(0);
    QVERIFY(!preview.isNull());
    QCOMPARE(GpuCompositor::videoPreviewTelemetry().toneMapMode, QStringLiteral("post-composite-sdr"));

    // Equal-luminance text edge check: 203-nit white SDR text (both 1:1 and 0.4x downscaled via
    // mipmappedLayerCopy) over an equal-luminance 203-nit HDR10 background. Any gamma-space premul
    // or double-premultiplication dark halo causes anti-aliased glyph edges to dip well below 201 nits.
    UniqueAvFrame eqBg = makeYuv420P10Frame(W, H);
    QVERIFY(eqBg);
    const auto c203 = pqNitsToLimited10({203.0, 203.0, 203.0});
    QVERIFY(c203);
    fillYuv420P10PatchRect(eqBg.get(), 0, 0, W, H, *c203);
    LinearRec2020Frame eqBgRef;
    QVERIFY(convertFrameToLinearRec2020Nits(eqBg.get(), makeHdr10Signal(), eqBgRef));
    const double eqBgNits = meanRgbaRegion(eqBgRef, 0, 0, W, H).r;
    QVERIFY(eqBgNits > 200.0 && eqBgNits < 206.0);

    const QString eqBgPath = dir.filePath(QStringLiteral("hdr_bg_203.mkv"));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, eqBgPath, W, H, 25, 4, QStringLiteral("ffv1"),
                                   packYuv420P10Bytes(eqBg.get()), {QStringLiteral("-threads"), QStringLiteral("2")}));

    for (const double textScale : {1.0, 0.4}) {
        Project eqProj = makeHdrProject(W, H, 25, 203.0);
        Track eqBgTrack;
        eqBgTrack.type = TrackType::Video;
        eqBgTrack.clips << makeVideoClip(QStringLiteral("bg203"), eqBgPath, 0, 160'000);

        Track eqTextTrack;
        eqTextTrack.type = TrackType::Text;
        Clip eqText = textClip;
        eqText.textContent = QStringLiteral("OOXX");
        eqText.scaleX.setKeyframe(0, textScale);
        eqText.scaleY.setKeyframe(0, textScale);
        eqTextTrack.clips << eqText;
        eqProj.tracks() << eqTextTrack << eqBgTrack;

        FrameCompositor eqComp;
        eqComp.setProject(&eqProj);
        LinearRec2020Frame eqOut;
        QVERIFY2(eqComp.compositeLinearRec2020At(0, {}, eqOut, &err), qPrintable(err));
        float eqMin = 1e9f;
        float eqMax = -1.0f;
        for (size_t i = 0; i < size_t(W) * size_t(H); ++i) {
            const float r = eqOut.rgbaNits[i * 4u];
            eqMin = std::min(eqMin, r);
            eqMax = std::max(eqMax, r);
        }
        QVERIFY2(eqMin >= float(eqBgNits - 2.0) && eqMax <= float(eqBgNits + 2.5),
                 qPrintable(QStringLiteral("Equal-luminance text edge fringe at scale %1: min=%2 max=%3 bg=%4")
                                .arg(textScale).arg(eqMin).arg(eqMax).arg(eqBgNits)));
    }
}

void TestHdrCompositor::hdrPostCompositionPreviewVsFloatReadbackAndRejectSdrExport()
{
    if (!GpuCompositor::isAvailable() || !GpuCompositor::supportsHdrFloatCompositing())
        QSKIP("Float OpenGL compositor unavailable");
    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg unavailable");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const int W = 128;
    const int H = 64;
    UniqueAvFrame bg = makeYuv420P10Frame(W, H);
    QVERIFY(bg);
    const auto c1000 = pqNitsToLimited10({1000.0, 1000.0, 1000.0});
    QVERIFY(c1000);
    fillYuv420P10PatchRect(bg.get(), 0, 0, W, H, *c1000);
    const QString bgPath = dir.filePath(QStringLiteral("hdr_preview_post.mkv"));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, bgPath, W, H, 25, 4, QStringLiteral("ffv1"),
                                   packYuv420P10Bytes(bg.get()), {QStringLiteral("-threads"), QStringLiteral("2")}));

    QImage halfSdr(W, H, QImage::Format_RGBA8888);
    halfSdr.fill(QColor(0, 0, 0, 128));
    const QString overlayPath = dir.filePath(QStringLiteral("dark_half.png"));
    QVERIFY(halfSdr.save(overlayPath));

    Project proj = makeHdrProject(W, H, 25, 203.0);
    Track top, bot;
    top.type = TrackType::Video;
    bot.type = TrackType::Video;
    top.clips << makeImageClip(QStringLiteral("top"), overlayPath, 0, 160'000);
    bot.clips << makeVideoClip(QStringLiteral("bot"), bgPath, 0, 160'000);
    proj.tracks() << top << bot;

    FrameCompositor compositor;
    compositor.setProject(&proj);
    LinearRec2020Frame lin;
    QString err;
    QVERIFY2(compositor.compositeLinearRec2020At(0, {}, lin, &err), qPrintable(err));

    const QImage gpuPreview = compositor.compositeAt(0);
    QVERIFY(!gpuPreview.isNull());
    const QImage expectedPreview = toneMapLinearRec2020ToSdrQImage(lin, 203.0);
    QCOMPARE(gpuPreview.size(), expectedPreview.size());
    QVERIFY(maxSdrRgbDelta(gpuPreview, expectedPreview, 8, 8, W - 8, H - 8) <= 3.0);

    const GpuFrameTexture tex = compositor.compositeToTextureAt(0, {});
    QVERIFY(tex.isValid());
    QCOMPARE(tex.size, QSize(W, H));

    // HDR projects must still reject an SDR/unsupported encoder.
    ExportSettings exportSettings = Exporter::defaultSettings();
    const auto rejected = Exporter::run(proj, exportSettings, dir.filePath(QStringLiteral("blocked.mp4")));
    QVERIFY(!rejected);
    QVERIFY(!rejected.error().isEmpty());

    GpuScene hdrScene;
    QVERIFY(compositor.buildSceneAt(0, {}, &hdrScene));
    QVERIFY(!GpuCompositor::beginExportNv12(hdrScene, W, H, 0));
    QVERIFY(!GpuCompositor::lastHdrError().isEmpty());
}

void TestHdrCompositor::hdrColorEffectsPreserveHighlightsAndAlpha()
{
    if (!GpuCompositor::isAvailable() || !GpuCompositor::supportsHdrFloatCompositing())
        QSKIP("Float OpenGL compositor unavailable");
    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg unavailable");
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const int W = 128, H = 64;
    UniqueAvFrame src = makeYuv420P10Frame(W, H);
    QVERIFY(src);
    auto white = pqNitsToLimited10({1000.0, 1000.0, 1000.0});
    auto red = pqNitsToLimited10({1000.0, 0.0, 0.0});
    QVERIFY(white && red);
    fillYuv420P10PatchRect(src.get(), 0, 0, 64, H, *white);
    fillYuv420P10PatchRect(src.get(), 64, 0, W, H, *red);
    const QString path = dir.filePath(QStringLiteral("hdr_fx.mkv"));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, path, W, H, 25, 4, QStringLiteral("ffv1"),
                                   packYuv420P10Bytes(src.get()), {QStringLiteral("-threads"), QStringLiteral("2")}));
    ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Software);
    const auto restore = qScopeGuard([] {
        ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Auto, {});
        ClipReaderPool::instance().releaseAll();
    });
    auto fx = [](const char *id, const char *key, double amount) {
        Effect effect;
        effect.catalogId = QString::fromLatin1(id);
        if (*key) effect.parameters.insert(QString::fromLatin1(key), amount);
        return effect;
    };
    auto check = [&](const QList<Effect> &effects, double w, double r, double g, double b) {
        Project project = makeHdrProject(W, H);
        Track track;
        track.type = TrackType::Video;
        Clip clip = makeVideoClip(QStringLiteral("hdrfx"), path, 0, 160'000);
        clip.effects = effects;
        track.clips << clip;
        project.tracks() << track;
        FrameCompositor compositor;
        compositor.setProject(&project);
        LinearRec2020Frame frame;
        QString err;
        QVERIFY2(compositor.compositeLinearRec2020At(0, {}, frame, &err), qPrintable(err));
        double alpha = 0;
        const Rgb bright = meanRgbaRegion(frame, 8, 8, 56, 56, &alpha);
        const Rgb color = meanRgbaRegion(frame, 72, 8, 120, 56);
        QVERIFY(std::abs(alpha - 1.0) < 0.001);
        QVERIFY2(std::abs(bright.r - w) < 9.0, qPrintable(QString::number(bright.r)));
        QVERIFY(std::abs(bright.g - w) < 9.0);
        QVERIFY(std::abs(bright.b - w) < 9.0);
        QVERIFY2(std::abs(color.r - r) < 9.0, qPrintable(QString::number(color.r)));
        QVERIFY(std::abs(color.g - g) < 9.0);
        QVERIFY(std::abs(color.b - b) < 9.0);
    };
    check({fx("adjust.brightness", "brightness", 0.5)}, 1101.5, 1101.5, 101.5, 101.5);
    check({fx("adjust.contrast", "contrast", 1.5)}, 1449.25, 1449.25, 0, 0);
    const double gamma = 203.0 * std::sqrt(1000.0 / 203.0);
    check({fx("adjust.gamma", "gamma", 2)}, gamma, gamma, 0, 0);
    check({fx("adjust.saturation", "saturation", 0)}, 1000, 262.7, 262.7, 262.7);
    check({fx("stylize.grayscale", "", 0), fx("adjust.brightness", "brightness", 0.5)},
          1101.5, 364.2, 364.2, 364.2);
    Effect disabled = fx("unknown.external", "", 0);
    disabled.enabled = false;
    check({disabled, fx("adjust.contrast", "contrast", 1)}, 1000, 1000, 0, 0);

    // Transparent SDR pixels promoted into HDR retain their original alpha.
    const QString imagePath = dir.filePath(QStringLiteral("half.png"));
    QImage half(W, H, QImage::Format_RGBA8888);
    half.fill(QColor(255, 255, 255, 128));
    QVERIFY(half.save(imagePath));
    Project transparent = makeHdrProject(W, H);
    Background bg;
    bg.kind = BackgroundKind::Transparent;
    transparent.setBackground(bg);
    Track track;
    track.type = TrackType::Video;
    Clip image = makeImageClip(QStringLiteral("half"), imagePath, 0, 100'000);
    image.effects << fx("adjust.brightness", "brightness", 0.5);
    track.clips << image;
    transparent.tracks() << track;
    FrameCompositor compositor;
    compositor.setProject(&transparent);
    LinearRec2020Frame frame;
    QString error;
    QVERIFY2(compositor.compositeLinearRec2020At(0, {}, frame, &error), qPrintable(error));
    double alpha = 0;
    const Rgb pixel = meanRgbaRegion(frame, 8, 8, 56, 56, &alpha);
    QVERIFY(std::abs(alpha - 128.0 / 255.0) < 0.005);
    QVERIFY(std::abs(pixel.r - 304.5) < 2.0);
}

void TestHdrCompositor::hdrRejectsUnsupportedPathsExplicitly()
{
    if (!GpuCompositor::isAvailable() || !GpuCompositor::supportsHdrFloatCompositing())
        QSKIP("Float OpenGL compositor unavailable");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QImage img(64, 64, QImage::Format_RGBA8888);
    img.fill(Qt::white);
    const QString imgPath = dir.filePath(QStringLiteral("white.png"));
    QVERIFY(img.save(imgPath));

    auto expectRejected = [](const Project &p, const FrameCompositor::RenderOptions &opts = {}) {
        FrameCompositor comp;
        comp.setProject(&p);
        LinearRec2020Frame lin;
        QString err;
        QVERIFY(!comp.compositeLinearRec2020At(0, opts, lin, &err));
        QVERIFY(!err.isEmpty());
        QVERIFY(comp.compositeAt(0, opts).isNull());
        QVERIFY(!comp.compositeToTextureAt(0, opts).isValid());
        QVERIFY(!GpuCompositor::lastHdrError().isEmpty());
    };

    // 1. Clip effect
    {
        Project p = makeHdrProject(64, 64);
        Track t;
        t.type = TrackType::Video;
        Clip c = makeImageClip(QStringLiteral("fx"), imgPath, 0, 100'000);
        Effect fx;
        fx.catalogId = QStringLiteral("cinematic_grade");
        c.effects << fx;
        t.clips << c;
        p.tracks() << t;
        expectRejected(p);
    }

    // 2. Non-Normal blend mode
    {
        Project p = makeHdrProject(64, 64);
        Track t;
        t.type = TrackType::Video;
        Clip c = makeImageClip(QStringLiteral("blend"), imgPath, 0, 100'000);
        c.blendMode = BlendMode::Multiply;
        t.clips << c;
        p.tracks() << t;
        expectRejected(p);
    }

    // 3. Unsupported transition (not crossfade)
    {
        Project p = makeHdrProject(64, 64);
        Track t;
        t.type = TrackType::Video;
        Clip a = makeImageClip(QStringLiteral("a"), imgPath, 0, 100'000);
        Clip b = makeImageClip(QStringLiteral("b"), imgPath, 100'000, 100'000);
        t.clips << a << b;
        Transition tr;
        tr.id = QStringLiteral("tr");
        tr.fromClipId = a.id;
        tr.toClipId = b.id;
        tr.kindId = QStringLiteral("wipe_left");
        tr.durationUs = 100'000;
        t.transitions << tr;
        p.tracks() << t;
        FrameCompositor comp;
        comp.setProject(&p);
        LinearRec2020Frame lin;
        QString err;
        QVERIFY(!comp.compositeLinearRec2020At(100'000, {}, lin, &err));
        QVERIFY(!err.isEmpty());
    }

    // 4. Adjustment layer
    {
        Project p = makeHdrProject(64, 64);
        Track t;
        t.type = TrackType::Video;
        Clip adj;
        adj.id = QStringLiteral("adj");
        adj.type = ClipType::Adjustment;
        adj.adjustmentKind = AdjustmentKind::VideoEffects;
        adj.timelineStart = 0;
        adj.timelineDuration = 100'000;
        t.clips << adj;
        p.tracks() << t;
        expectRejected(p);
    }

    // 5. Mask / Shape / Composite (deferred to E5) / Shader Animation / Blurred background / Editor 3D view
    {
        Project p = makeHdrProject(64, 64);
        Track t;
        t.type = TrackType::Video;
        t.clips << makeImageClip(QStringLiteral("c"), imgPath, 0, 100'000);
        p.tracks() << t;
        FrameCompositor::RenderOptions opts;
        opts.editor.active = true;
        expectRejected(p, opts);

        Background bg;
        bg.kind = BackgroundKind::Blur;
        p.setBackground(bg);
        expectRejected(p);
    }

    // 5b. Lane mask on clip in HDR
    {
        Project p = makeHdrProject(64, 64);
        Track t;
        t.type = TrackType::Video;
        t.clips << makeImageClip(QStringLiteral("masked"), imgPath, 0, 100'000);
        p.tracks() << t;
        p.ensureTrackIds();
        Mask mask;
        mask.shape = MaskShape::Ellipse;
        mask.x = 0.5;
        mask.y = 0.5;
        mask.w = 0.5;
        mask.h = 0.5;
        QVERIFY(drift::addLaneMask(p, 0, mask, 0, 100'000).trackIndex >= 0);
        expectRejected(p);
    }

    // 5c. Unsupported clip type (Shape) and nested composite (Composite deferred to E5)
    {
        Project p = makeHdrProject(64, 64);
        Track t;
        t.type = TrackType::Shape;
        Clip sh;
        sh.id = QStringLiteral("shape");
        sh.type = ClipType::Shape;
        sh.timelineStart = 0;
        sh.timelineDuration = 100'000;
        sh.shapeStyle.kind = ShapeKind::Rectangle;
        sh.shapeStyle.setSolidFill(Qt::white);
        t.clips << sh;
        p.tracks() << t;
        expectRejected(p);

        Project nestedProj = makeHdrProject(64, 64);
        Track inner;
        inner.type = TrackType::Video;
        inner.clips << makeImageClip(QStringLiteral("inner"), imgPath, 0, 100'000);
        const QString seqId = nestedProj.addSequence({inner});
        Track outerTrack;
        outerTrack.type = TrackType::Video;
        Clip compClip;
        compClip.id = QStringLiteral("comp");
        compClip.type = ClipType::Composite;
        compClip.sequenceId = seqId;
        compClip.timelineStart = 0;
        compClip.timelineDuration = 100'000;
        compClip.srcOut = 100'000;
        outerTrack.clips << compClip;
        nestedProj.tracks() << outerTrack;
        expectRejected(nestedProj);
    }

    // 5d. Shader clip animation in HDR
    {
        Project p = makeHdrProject(64, 64);
        Track t;
        t.type = TrackType::Video;
        Clip c = makeImageClip(QStringLiteral("anim"), imgPath, 0, 200'000);
        c.animIn.kindId = QStringLiteral("forge_sample_dissolve");
        c.animIn.durationUs = 100'000;
        t.clips << c;
        p.tracks() << t;
        expectRejected(p);
    }

    // 6. Unsupported color signal (HLG) & truncated 8-bit NV12 tagged HDR10 in GpuScene
    {
        UniqueAvFrame hlg = makeYuv420P10Frame(64, 64);
        QVERIFY(hlg);
        hlg->color_trc = AVCOL_TRC_ARIB_STD_B67;
        PreviewVideoFrame pv = makePreviewFrame(hlg.get(), 0);
        QCOMPARE(pv.colorKind, ColorSignalKind::Unsupported);

        GpuScene s;
        s.canvasSize = QSize(64, 64);
        s.colorSpace = GpuScene::ColorSpace::HdrLinearRec2020Nits;
        GpuItem item;
        item.layer.valid = true;
        item.layer.video = pv;
        item.layer.rect = QRectF(0, 0, 64, 64);
        s.items << item;
        LinearRec2020Frame lin;
        QString err;
        QVERIFY(!GpuCompositor::renderLinearRec2020(s, lin, &err));
        QVERIFY(!err.isEmpty());

        // 8-bit NV12 falsely carrying PQ/BT2020 signaling must fail 10-bit PQ contract in HDR.
        UniqueAvFrame truncNv12(av_frame_alloc());
        QVERIFY(truncNv12);
        truncNv12->format = AV_PIX_FMT_NV12;
        truncNv12->width = 64;
        truncNv12->height = 64;
        truncNv12->color_primaries = AVCOL_PRI_BT2020;
        truncNv12->color_trc = AVCOL_TRC_SMPTE2084;
        truncNv12->colorspace = AVCOL_SPC_BT2020_NCL;
        truncNv12->color_range = AVCOL_RANGE_MPEG;
        QVERIFY(av_frame_get_buffer(truncNv12.get(), 32) >= 0);
        PreviewVideoFrame truncPv = makePreviewFrame(truncNv12.get(), 0, makeHdr10Signal());
        QCOMPARE(truncPv.bitDepth(), 8);
        QVERIFY(!truncPv.isHdr10());

        GpuScene ts;
        ts.canvasSize = QSize(64, 64);
        ts.colorSpace = GpuScene::ColorSpace::HdrLinearRec2020Nits;
        GpuItem titem;
        titem.layer.valid = true;
        titem.layer.video = truncPv;
        titem.layer.rect = QRectF(0, 0, 64, 64);
        ts.items << titem;
        err.clear();
        QVERIFY(!GpuCompositor::renderLinearRec2020(ts, lin, &err));
        QVERIFY(!err.isEmpty());
    }

    // 7. Missing RGBA16F float target support must reject, never fall back to RGBA8.
    {
        drift::gl::runtime().exec([] { drift::gl::runtime().setFloatTargetsDisabledForTest(true); });
        const auto reenable = qScopeGuard([] {
            drift::gl::runtime().exec([] { drift::gl::runtime().setFloatTargetsDisabledForTest(false); });
        });
        Project p = makeHdrProject(64, 64);
        Track t;
        t.type = TrackType::Video;
        t.clips << makeImageClip(QStringLiteral("c"), imgPath, 0, 100'000);
        p.tracks() << t;
        expectRejected(p);
    }
}

void TestHdrCompositor::sdrLegacyParityAndBoundedMemory()
{
    if (!GpuCompositor::isAvailable())
        QSKIP("OpenGL compositor unavailable");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QImage sdrImg(128, 128, QImage::Format_RGBA8888);
    sdrImg.fill(QColor(80, 140, 200));
    const QString imgPath = dir.filePath(QStringLiteral("sdr.png"));
    QVERIFY(sdrImg.save(imgPath));

    // Legacy SDR project keeps effects, nested composites, and renders exact expected pixels.
    Project sdrProj;
    sdrProj.setResolution(128, 128);
    sdrProj.setFps(30);
    QVERIFY(!sdrProj.isHdr());
    sdrProj.tracks().clear();
    Track t;
    t.type = TrackType::Video;
    Clip c = makeImageClip(QStringLiteral("sdr"), imgPath, 0, 100'000);
    Effect fx;
    fx.catalogId = QStringLiteral("adjust.contrast");
    fx.parameters.insert(QStringLiteral("contrast"), 2.0);
    c.effects << fx;
    t.clips << c;
    sdrProj.tracks() << t;

    FrameCompositor comp;
    comp.setProject(&sdrProj);
    const QImage sdrOut = comp.compositeAt(0);
    QCOMPARE(sdrOut.size(), QSize(128, 128));
    QVERIFY(!sdrOut.isNull());
    // adjust.contrast(contrast=2.0) on (80, 140, 200): ((v/255 - 0.5) * 2 + 0.5) * 255 -> (33, 153, 255).
    const QColor sdrPx = sdrOut.pixelColor(64, 64);
    QVERIFY2(std::abs(sdrPx.red() - 33) <= 3 && std::abs(sdrPx.green() - 153) <= 3 && sdrPx.blue() >= 252,
             qPrintable(QStringLiteral("Unexpected SDR contrast output: %1,%2,%3")
                            .arg(sdrPx.red()).arg(sdrPx.green()).arg(sdrPx.blue())));

    // Nested ClipType::Composite remains fully operational in SDR projects.
    {
        QImage greenImg(64, 64, QImage::Format_RGBA8888);
        greenImg.fill(QColor(0, 220, 40));
        const QString greenPath = dir.filePath(QStringLiteral("green.png"));
        QVERIFY(greenImg.save(greenPath));

        Project sdrNested;
        sdrNested.setResolution(64, 64);
        sdrNested.setFps(30);
        QVERIFY(!sdrNested.isHdr());
        sdrNested.tracks().clear();
        Track inner;
        inner.type = TrackType::Video;
        inner.clips << makeImageClip(QStringLiteral("g"), greenPath, 0, 100'000);
        const QString seqId = sdrNested.addSequence({inner});
        Track outerTrack;
        outerTrack.type = TrackType::Video;
        Clip compClip;
        compClip.id = QStringLiteral("sdr_comp");
        compClip.type = ClipType::Composite;
        compClip.sequenceId = seqId;
        compClip.timelineStart = 0;
        compClip.timelineDuration = 100'000;
        compClip.srcOut = 100'000;
        outerTrack.clips << compClip;
        sdrNested.tracks() << outerTrack;

        FrameCompositor nestedComp;
        nestedComp.setProject(&sdrNested);
        const QImage nestedOut = nestedComp.compositeAt(0);
        QCOMPARE(nestedOut.size(), QSize(64, 64));
        const QColor np = nestedOut.pixelColor(32, 32);
        QVERIFY(np.red() < 5 && std::abs(np.green() - 220) <= 3 && std::abs(np.blue() - 40) <= 3);
    }

    // E2 preview parity: HDR10 clip placed inside an SDR project retains E2 hdr10-preview-sdr tone map.
    {
        UniqueAvFrame hdrInSdr = makeYuv420P10Frame(64, 64);
        QVERIFY(hdrInSdr);
        const auto c1000 = pqNitsToLimited10({1000.0, 1000.0, 1000.0});
        QVERIFY(c1000);
        fillYuv420P10PatchRect(hdrInSdr.get(), 0, 0, 64, 64, *c1000);
        LinearRec2020Frame linRef;
        QVERIFY(convertFrameToLinearRec2020Nits(hdrInSdr.get(), makeHdr10Signal(), linRef));
        const double decodedNits = meanRgbaRegion(linRef, 0, 0, 64, 64).r;
        const auto expectedSrgb = hdrPreviewToneMapToSdr({decodedNits, decodedNits, decodedNits});
        QVERIFY(expectedSrgb);

        GpuScene sdrPreviewScene;
        sdrPreviewScene.canvasSize = QSize(64, 64);
        sdrPreviewScene.colorSpace = GpuScene::ColorSpace::SdrRec709;
        GpuItem item;
        item.layer.valid = true;
        item.layer.video = makePreviewFrame(hdrInSdr.get(), 0, makeHdr10Signal());
        item.layer.rect = QRectF(0, 0, 64, 64);
        sdrPreviewScene.items << item;

        const QImage tonedSdr = GpuCompositor::render(sdrPreviewScene);
        QCOMPARE(tonedSdr.size(), QSize(64, 64));
        const GpuCompositor::VideoPreviewTelemetry tel = GpuCompositor::videoPreviewTelemetry();
        QCOMPARE(tel.toneMapMode, QStringLiteral("hdr10-preview-sdr"));
        QCOMPARE(tel.workingColorSpace, QStringLiteral("sdr-rec709"));
        const QColor px = tonedSdr.pixelColor(32, 32);
        const int expR = int(std::lround(expectedSrgb->r * 255.0));
        QVERIFY2(std::abs(px.red() - expR) <= 3 && std::abs(px.green() - expR) <= 3
                     && std::abs(px.blue() - expR) <= 3,
                 qPrintable(QStringLiteral("HDR10-in-SDR E2 preview mismatch: got %1 vs expected %2")
                                .arg(px.red()).arg(expR)));
    }

    // Repeated HDR composites keep GPU pool/cache memory bounded.
    if (GpuCompositor::supportsHdrFloatCompositing()) {
        Project hdrProj = makeHdrProject(128, 128);
        Track ht;
        ht.type = TrackType::Video;
        ht.clips << makeImageClip(QStringLiteral("h"), imgPath, 0, 100'000);
        hdrProj.tracks() << ht;
        FrameCompositor hComp;
        hComp.setProject(&hdrProj);
        for (int i = 0; i < 6; ++i)
            QVERIFY(hComp.compositeToTextureAt(0, {}).isValid());
        const GpuCompositor::MemoryTelemetry memBase = GpuCompositor::memoryTelemetry();
        for (int i = 0; i < 20; ++i)
            QVERIFY(hComp.compositeToTextureAt(0, {}).isValid());
        const GpuCompositor::MemoryTelemetry memAfter = GpuCompositor::memoryTelemetry();
        QCOMPARE(memAfter.totalTrackedGpuBytes, memBase.totalTrackedGpuBytes);
        QVERIFY(memAfter.pooledTargetCount <= 32);
    }
}

void TestHdrCompositor::realNvidiaHdrCompositorProof()
{
    const bool requireRealGpu = qEnvironmentVariableIntValue("DRIFT_REQUIRE_REAL_GPU") > 0;
    if (!GpuCompositor::isAvailable()) {
        if (requireRealGpu)
            QFAIL("DRIFT_REQUIRE_REAL_GPU=1 set, but GpuCompositor::isAvailable() is false");
        QSKIP("OpenGL compositor unavailable");
    }
    const drift::gl::GlStatusInfo glStatus = GpuCompositor::status();
    if (!glStatus.isReady() || glStatus.software) {
        const QString msg = QStringLiteral("Software/unready GL renderer (%1 / %2)")
                                .arg(glStatus.vendor, glStatus.renderer);
        if (requireRealGpu)
            QFAIL(qPrintable(msg));
        QSKIP(qPrintable(msg));
    }
    if (!glStatus.vendor.contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive)) {
        const QString msg = QStringLiteral("GL vendor is '%1', not NVIDIA").arg(glStatus.vendor);
        if (requireRealGpu)
            QFAIL(qPrintable(msg));
        QSKIP(qPrintable(msg));
    }
    if (!GpuCompositor::supportsHdrFloatCompositing())
        QFAIL("NVIDIA OpenGL context unexpectedly lacks RGBA16F float targets");

    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty()) {
        if (requireRealGpu)
            QFAIL("ffmpeg unavailable");
        QSKIP("ffmpeg unavailable");
    }

    QStringList encArgs;
    const QString encoder = findTenBitHwFriendlyEncoder(ffmpeg, encArgs);
    if (encoder.isEmpty()) {
        if (requireRealGpu)
            QFAIL("No 10-bit HEVC/VP9/AV1 encoder available");
        QSKIP("No 10-bit HEVC/VP9/AV1 encoder available");
    }

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const int W = 256;
    const int H = 256;
    UniqueAvFrame f = makeYuv420P10Frame(W, H);
    QVERIFY(f);
    const auto c1000 = pqNitsToLimited10({1000.0, 1000.0, 1000.0});
    QVERIFY(c1000);
    fillYuv420P10PatchRect(f.get(), 0, 0, W, H, *c1000);

    const QString clipPath = dir.filePath(QStringLiteral("nvdec_hdr10_256.mkv"));
    QVERIFY(encodeRawYuv420P10Clip(ffmpeg, clipPath, W, H, 30, 15, encoder,
                                   packYuv420P10Bytes(f.get()), encArgs));

    ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Hardware,
                                      drift::hwaccel::Backend::Cuda);
    const auto restoreHw = qScopeGuard([] {
        ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Auto, {});
        ClipReaderPool::instance().releaseAll();
    });

    Project proj = makeHdrProject(W, H, 30, 203.0);
    Track vidTrack;
    vidTrack.type = TrackType::Video;
    vidTrack.clips << makeVideoClip(QStringLiteral("nvdec"), clipPath, 0, 500'000);
    proj.tracks() << vidTrack;

    FrameCompositor comp;
    comp.setProject(&proj);

    LinearRec2020Frame out;
    QString err;
    QVERIFY2(comp.compositeLinearRec2020At(0, {}, out, &err), qPrintable(err));
    const GpuCompositor::VideoPreviewTelemetry tel = GpuCompositor::videoPreviewTelemetry();
    QCOMPARE(tel.uploadPath, QStringLiteral("cuda-interop"));
    QCOMPARE(tel.sourceBitDepth, 10);
    QCOMPARE(tel.uploadBitDepth, 10);
    QCOMPARE(tel.colorSignal, QStringLiteral("hdr10"));
    QCOMPARE(tel.workingColorSpace, QStringLiteral("hdr-linear-rec2020-nits"));
    QCOMPARE(tel.toneMapMode, QStringLiteral("none"));
    QVERIFY(tel.floatTarget);
    QVERIFY(tel.isHardwareDecode);
    QVERIFY2(tel.fallbackReason.isEmpty(), qPrintable(tel.fallbackReason));

    const Rgb mean = meanRgbaRegion(out, 24, 24, W - 24, H - 24);
    QVERIFY(std::abs(mean.r - 1000.0) < 25.0);
    QVERIFY(std::abs(mean.g - 1000.0) < 25.0);
    QVERIFY(std::abs(mean.b - 1000.0) < 25.0);

    const GpuFrameTexture tex = comp.compositeToTextureAt(0, {});
    QVERIFY(tex.isValid());
    QCOMPARE(GpuCompositor::videoPreviewTelemetry().toneMapMode, QStringLiteral("post-composite-sdr"));
}

QTEST_MAIN(TestHdrCompositor)
#include "tst_hdrcompositor.moc"
