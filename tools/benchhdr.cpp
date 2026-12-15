// HDR10 & SDR preview decode/compositor capability probe and throughput benchmark.
// Generates deterministic synthetic clips via ffmpeg in a temporary directory
// (or accepts explicit clip paths) and times GpuCompositor preview texture
// rendering plus CompositorService GUI-delivery cadence across E2 SDR-domain
// scenarios and E3 linear Rec.2020 float HDR scenarios, with RAM and bounded
// GPU resource telemetry.
//
//   benchhdr [--require-real-gpu] [--software] [--frames N] [--sdr <clip>] [--hdr1080 <clip>] [--hdr4k <clip>]

#include "app/platform/ProcessMemory.h"
#include "core/color/ProjectColorConfig.h"
#include "core/project/Project.h"
#include "core/project/Track.h"
#include "core/project/Transition.h"
#include "core/project/clip/Clip.h"
#include "engine/compositor/FrameCompositor.h"
#include "engine/compositor/GpuCompositor.h"
#include "engine/decode/hw/HwAccel.h"
#include "engine/decode/readers/ClipReader.h"
#include "engine/decode/readers/ClipReaderPool.h"
#include "engine/packages/assets/FontCatalog.h"
#include "engine/packages/effects/EffectCatalog.h"
#include "engine/packages/transitions/TransitionCatalog.h"
#include "playback/preview/CompositorService.h"
#include "playback/stats/PlaybackStats.h"

#include <QElapsedTimer>
#include <QEventLoop>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>

#include <algorithm>
#include <vector>

namespace {

QString findCodec(const QString &ffmpeg, bool tenBit, QStringList &extraArgsOut)
{
    QProcess proc;
    proc.start(ffmpeg, {QStringLiteral("-hide_banner"), QStringLiteral("-encoders")});
    if (!proc.waitForFinished(10000) || proc.exitCode() != 0)
        return {};
    const QString out = QString::fromUtf8(proc.readAllStandardOutput());
    extraArgsOut.clear();
    if (tenBit) {
        if (out.contains(QStringLiteral(" libx265 "))) {
            extraArgsOut = {QStringLiteral("-profile:v"), QStringLiteral("main10"),
                            QStringLiteral("-preset"), QStringLiteral("ultrafast"),
                            QStringLiteral("-crf"), QStringLiteral("16"),
                            QStringLiteral("-x265-params"), QStringLiteral("keyint=30")};
            return QStringLiteral("libx265");
        }
        if (out.contains(QStringLiteral(" libvpx-vp9 "))) {
            extraArgsOut = {QStringLiteral("-profile:v"), QStringLiteral("2"),
                            QStringLiteral("-deadline"), QStringLiteral("realtime"),
                            QStringLiteral("-cpu-used"), QStringLiteral("8"),
                            QStringLiteral("-crf"), QStringLiteral("16"),
                            QStringLiteral("-b:v"), QStringLiteral("0")};
            return QStringLiteral("libvpx-vp9");
        }
        if (out.contains(QStringLiteral(" libsvtav1 "))) {
            extraArgsOut = {QStringLiteral("-preset"), QStringLiteral("10"),
                            QStringLiteral("-crf"), QStringLiteral("24")};
            return QStringLiteral("libsvtav1");
        }
        extraArgsOut = {QStringLiteral("-threads"), QStringLiteral("4")};
        return QStringLiteral("ffv1");
    }

    if (out.contains(QStringLiteral(" libx264 "))) {
        extraArgsOut = {QStringLiteral("-preset"), QStringLiteral("ultrafast"),
                        QStringLiteral("-crf"), QStringLiteral("18"),
                        QStringLiteral("-g"), QStringLiteral("30")};
        return QStringLiteral("libx264");
    }
    return QStringLiteral("ffv1");
}

bool generateSyntheticBenchClip(const QString &ffmpeg, const QString &outPath,
                                int width, int height, int fps, double durationSec,
                                bool hdr10)
{
    QStringList codecArgs;
    const QString codec = findCodec(ffmpeg, hdr10, codecArgs);
    if (codec.isEmpty())
        return false;

    const QString pixFmt = hdr10 ? QStringLiteral("yuv420p10le") : QStringLiteral("yuv420p");
    const QString filter = hdr10
        ? QStringLiteral("format=yuv420p10le,setparams=range=limited:color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc")
        : QStringLiteral("format=yuv420p,setparams=range=limited:color_primaries=bt709:color_trc=bt709:colorspace=bt709");

    QStringList args{
        QStringLiteral("-y"),
        QStringLiteral("-f"), QStringLiteral("lavfi"),
        QStringLiteral("-i"),
        QStringLiteral("testsrc2=s=%1x%2:r=%3:d=%4").arg(width).arg(height).arg(fps).arg(durationSec, 0, 'f', 2),
        QStringLiteral("-c:v"), codec,
        QStringLiteral("-pix_fmt"), pixFmt,
        QStringLiteral("-vf"), filter,
        QStringLiteral("-color_range"), QStringLiteral("tv"),
    };
    if (hdr10) {
        args << QStringLiteral("-color_primaries") << QStringLiteral("bt2020")
             << QStringLiteral("-color_trc") << QStringLiteral("smpte2084")
             << QStringLiteral("-colorspace") << QStringLiteral("bt2020nc");
    } else {
        args << QStringLiteral("-color_primaries") << QStringLiteral("bt709")
             << QStringLiteral("-color_trc") << QStringLiteral("bt709")
             << QStringLiteral("-colorspace") << QStringLiteral("bt709");
    }
    args.append(codecArgs);
    args.append(outPath);

    QProcess proc;
    proc.start(ffmpeg, args);
    return proc.waitForFinished(120000) && proc.exitCode() == 0;
}

struct DeliveryMetrics
{
    bool valid = false;
    double targetFps = 0.0;
    double deliveredFps = 0.0;
    double compositeMedianMs = 0.0;
    double compositeP95Ms = 0.0;
    double decodeWaitMedianMs = 0.0;
    double jitterMs = 0.0;
    int droppedFrames = 0;
    int coalescedRequests = 0;
    int inFlightPeak = 0;
    int deliveredCount = 0;
};

struct ScenarioResult
{
    QString name;
    bool ok = false;
    bool isE3Hdr = false;
    QString error;
    int frames = 0;
    double meanMs = 0.0;
    double medianMs = 0.0;
    double p95Ms = 0.0;
    double fps = 0.0;
    GpuCompositor::VideoPreviewTelemetry telemetry;
    GpuCompositor::MemoryTelemetry gpuMemory;
    drift::platform::ProcessMemory processMemory;
    DeliveryMetrics delivery;
};

void buildSingleClipProject(drift::Project &project, const QString &clipId, const QString &clipPath,
                            int projW, int projH, int fps, drift::ProjectColorMode colorMode)
{
    project.setResolution(projW, projH);
    project.setFps(fps);
    drift::ProjectColorSettings cs;
    cs.mode = colorMode;
    cs.sdrWhiteNits = 203.0;
    project.setColorSettings(cs);
    project.tracks().clear();

    const drift::TimeUs durationUs = 2'500'000;
    drift::Track track;
    track.type = drift::TrackType::Video;
    drift::Clip clip;
    clip.id = clipId;
    clip.type = drift::ClipType::Video;
    clip.path = clipPath;
    clip.timelineStart = 0;
    clip.timelineDuration = durationUs;
    clip.srcIn = 0;
    clip.srcOut = durationUs;
    track.clips << clip;
    project.tracks() << track;
}

void buildMixedHdrProject(drift::Project &project, const QString &clipPath,
                          int projW, int projH, int fps)
{
    project.setResolution(projW, projH);
    project.setFps(fps);
    drift::ProjectColorSettings cs;
    cs.mode = drift::ProjectColorMode::Hdr10Pq;
    cs.sdrWhiteNits = 203.0;
    project.setColorSettings(cs);
    project.tracks().clear();

    drift::Track textTrack;
    textTrack.type = drift::TrackType::Text;
    drift::Clip textClip;
    textClip.id = QStringLiteral("hdr_bench_text");
    textClip.type = drift::ClipType::Text;
    textClip.textContent = QStringLiteral("HDR10 BENCHMARK");
    textClip.timelineStart = 0;
    textClip.timelineDuration = 2'500'000;
    textClip.textStyle.pixelSize = 48;
    textClip.textStyle.layers = {drift::solidFillLayer(QColor(255, 255, 255, 255))};
    textClip.positionY.setKeyframe(0, double(projH) * 0.14);
    textTrack.clips << textClip;

    drift::Track videoTrack;
    videoTrack.type = drift::TrackType::Video;
    drift::Clip a;
    a.id = QStringLiteral("cut_a");
    a.type = drift::ClipType::Video;
    a.path = clipPath;
    a.timelineStart = 0;
    a.timelineDuration = 1'250'000;
    a.srcIn = 0;
    a.srcOut = 1'250'000;

    drift::Clip b;
    b.id = QStringLiteral("cut_b");
    b.type = drift::ClipType::Video;
    b.path = clipPath;
    b.timelineStart = 1'250'000;
    b.timelineDuration = 1'250'000;
    b.srcIn = 600'000;
    b.srcOut = 1'850'000;
    b.sourceFrame = QRectF(0.05, 0.05, 0.9, 0.9);
    videoTrack.clips << a << b;

    drift::Transition tr;
    tr.id = QStringLiteral("dissolve");
    tr.fromClipId = a.id;
    tr.toClipId = b.id;
    tr.kindId = QStringLiteral("crossfade");
    tr.durationUs = 400'000;
    videoTrack.transitions << tr;

    project.tracks() << textTrack << videoTrack;
}

ScenarioResult runCompositorScenario(const QString &name, bool isE3Hdr,
                                     const drift::Project &project,
                                     double previewScale, int frames, int warmupFrames)
{
    ScenarioResult res;
    res.name = name;
    res.isE3Hdr = isE3Hdr;
    res.frames = frames;

    FrameCompositor compositor;
    compositor.setProject(&project);

    FrameCompositor::RenderOptions opts;
    opts.previewScale = previewScale;
    opts.readAheadUs = 200'000;

    const drift::TimeUs durationUs = qMax<drift::TimeUs>(100'000, project.durationUs());
    const drift::TimeUs stepUs = 1'000'000 / std::max(1, project.fps());
    for (int i = 0; i < warmupFrames; ++i) {
        const drift::TimeUs t = (static_cast<drift::TimeUs>(i) * stepUs) % (durationUs - stepUs);
        const GpuFrameTexture warm = compositor.compositeToTextureAt(t, opts);
        if (!warm.isValid()) {
            res.error = QStringLiteral("compositeToTextureAt failed during warmup: %1")
                            .arg(GpuCompositor::lastHdrError());
            return res;
        }
    }

    std::vector<double> samples;
    samples.reserve(size_t(frames));
    QElapsedTimer timer;
    for (int i = 0; i < frames; ++i) {
        const drift::TimeUs t = (static_cast<drift::TimeUs>(i + warmupFrames) * stepUs) % (durationUs - stepUs);
        timer.start();
        const GpuFrameTexture tex = compositor.compositeToTextureAt(t, opts);
        const double elapsedMs = timer.nsecsElapsed() / 1e6;
        if (!tex.isValid()) {
            res.error = QStringLiteral("compositeToTextureAt failed at frame %1: %2")
                            .arg(i).arg(GpuCompositor::lastHdrError());
            return res;
        }
        samples.push_back(elapsedMs);
        res.telemetry = GpuCompositor::videoPreviewTelemetry();
    }

    std::vector<double> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0.0;
    for (double v : samples)
        sum += v;

    res.meanMs = sum / samples.size();
    res.medianMs = sorted[sorted.size() / 2];
    res.p95Ms = sorted[static_cast<size_t>(sorted.size() * 0.95)];
    res.fps = res.meanMs > 0.0 ? (1000.0 / res.meanMs) : 0.0;
    res.gpuMemory = GpuCompositor::memoryTelemetry();
    res.processMemory = drift::platform::processMemory();
    res.ok = true;
    return res;
}

ScenarioResult runGuiDeliveryScenario(const QString &name, const drift::Project &project,
                                      double previewScale, int frames)
{
    ScenarioResult res;
    res.name = name;
    res.isE3Hdr = true;
    res.frames = frames;

    PlaybackStats stats;
    stats.setRefreshRate(double(project.fps()));
    stats.setActive(true);
    stats.reset();

    CompositorService service;
    service.setStats(&stats);
    service.setProject(&project);
    service.setPlaybackActive(true);
    service.setDropLateFrames(true);

    FrameCompositor::RenderOptions opts;
    opts.previewScale = previewScale;
    opts.readAheadUs = 200'000;

    const drift::TimeUs durationUs = qMax<drift::TimeUs>(100'000, project.durationUs());
    const drift::TimeUs stepUs = 1'000'000 / std::max(1, project.fps());

    // Warmup first request synchronously through the worker.
    {
        QEventLoop warmLoop;
        bool warmOk = false;
        const auto c = QObject::connect(
            &service, &CompositorService::frameReady, &warmLoop,
            [&](int, const GpuFrameTexture &tex) {
                warmOk = tex.isValid();
                warmLoop.quit();
            });
        service.requestComposite(PreviewStream::Camera, 0, opts);
        QTimer::singleShot(5000, &warmLoop, &QEventLoop::quit);
        warmLoop.exec();
        QObject::disconnect(c);
        if (!warmOk) {
            res.error = QStringLiteral("GUI warmup composite failed: %1").arg(GpuCompositor::lastHdrError());
            return res;
        }
    }

    stats.reset();
    int requested = 0;
    int delivered = 0;
    std::vector<double> deliveryDeltasMs;
    deliveryDeltasMs.reserve(size_t(frames));

    QElapsedTimer runClock;
    runClock.start();
    qint64 lastDeliveredNs = 0;
    QEventLoop loop;

    QObject::connect(&service, &CompositorService::frameReady, &loop,
                     [&](int, const GpuFrameTexture &tex) {
                         if (!tex.isValid())
                             return;
                         const qint64 nowNs = runClock.nsecsElapsed();
                         if (lastDeliveredNs > 0)
                             deliveryDeltasMs.push_back(double(nowNs - lastDeliveredNs) / 1e6);
                         lastDeliveredNs = nowNs;
                         ++delivered;
                         res.telemetry = GpuCompositor::videoPreviewTelemetry();
                     });

    QTimer tickTimer;
    tickTimer.setTimerType(Qt::PreciseTimer);
    const int intervalMs = std::max(1, qRound(1000.0 / double(std::max(1, project.fps()))));
    QObject::connect(&tickTimer, &QTimer::timeout, &loop, [&]() {
        if (requested >= frames) {
            tickTimer.stop();
            QTimer::singleShot(100, &loop, &QEventLoop::quit);
            return;
        }
        const drift::TimeUs t = (static_cast<drift::TimeUs>(requested + 1) * stepUs) % (durationUs - stepUs);
        service.requestComposite(PreviewStream::Camera, t, opts);
        ++requested;
    });

    QTimer::singleShot(30000, &loop, &QEventLoop::quit);
    tickTimer.start(intervalMs);
    loop.exec();
    service.setPlaybackActive(false);

    if (delivered <= 0) {
        res.error = QStringLiteral("GUI delivery produced 0 frames");
        return res;
    }

    res.meanMs = stats.compositeMedianMs();
    res.medianMs = stats.compositeMedianMs();
    res.p95Ms = stats.compositeP95Ms();
    res.fps = stats.deliveredFps();
    if (res.fps <= 0.0 && runClock.elapsed() > 0)
        res.fps = double(delivered) * 1000.0 / double(runClock.elapsed());

    res.delivery.valid = true;
    res.delivery.targetFps = double(project.fps());
    res.delivery.deliveredFps = res.fps;
    res.delivery.compositeMedianMs = stats.compositeMedianMs();
    res.delivery.compositeP95Ms = stats.compositeP95Ms();
    res.delivery.decodeWaitMedianMs = stats.decodeWaitMedianMs();
    res.delivery.jitterMs = stats.jitterMs();
    res.delivery.droppedFrames = stats.droppedFrames();
    res.delivery.coalescedRequests = stats.coalescedRequests();
    res.delivery.inFlightPeak = stats.inFlightPeak();
    res.delivery.deliveredCount = delivered;

    res.gpuMemory = GpuCompositor::memoryTelemetry();
    res.processMemory = drift::platform::processMemory();
    res.ok = true;
    return res;
}

QJsonObject telemetryToJson(const GpuCompositor::VideoPreviewTelemetry &t)
{
    QJsonObject o;
    o.insert(QStringLiteral("sourceBitDepth"), t.sourceBitDepth);
    o.insert(QStringLiteral("uploadBitDepth"), t.uploadBitDepth);
    o.insert(QStringLiteral("pixelFormat"), t.pixelFormat);
    o.insert(QStringLiteral("colorSignal"), t.colorSignal);
    o.insert(QStringLiteral("uploadPath"), t.uploadPath);
    o.insert(QStringLiteral("toneMapMode"), t.toneMapMode);
    o.insert(QStringLiteral("workingColorSpace"), t.workingColorSpace);
    o.insert(QStringLiteral("floatTarget"), t.floatTarget);
    o.insert(QStringLiteral("fallbackReason"), t.fallbackReason);
    o.insert(QStringLiteral("importLatencyMs"), t.importLatencyMs);
    o.insert(QStringLiteral("isHardwareDecode"), t.isHardwareDecode);
    o.insert(QStringLiteral("hasColorConflicts"), t.hasColorConflicts);
    return o;
}

QJsonObject memoryToJson(const GpuCompositor::MemoryTelemetry &gpu,
                         const drift::platform::ProcessMemory &ram)
{
    QJsonObject o;
    o.insert(QStringLiteral("ramResidentBytes"), ram.residentBytes);
    o.insert(QStringLiteral("ramPeakResidentBytes"), ram.peakResidentBytes);
    o.insert(QStringLiteral("gpuTrackedBytes"), qint64(gpu.totalTrackedGpuBytes));
    o.insert(QStringLiteral("gpuPooledTargetCount"), qint64(gpu.pooledTargetCount));
    o.insert(QStringLiteral("gpuPooledTargetBytes"), qint64(gpu.pooledTargetBytes));
    o.insert(QStringLiteral("gpuImageUploadCount"), qint64(gpu.imageUploadCount));
    o.insert(QStringLiteral("gpuImageUploadBytes"), qint64(gpu.imageUploadBytes));
    o.insert(QStringLiteral("gpuVideoSourceCacheCount"), qint64(gpu.videoSourceCacheCount));
    o.insert(QStringLiteral("gpuVideoSourceCacheBytes"), qint64(gpu.videoSourceCacheBytes));
    o.insert(QStringLiteral("gpuUploadSlotCount"), qint64(gpu.uploadSlotCount));
    o.insert(QStringLiteral("gpuUploadSlotBytes"), qint64(gpu.uploadSlotBytes));
    o.insert(QStringLiteral("gpuPresentRingBytes"), qint64(gpu.presentRingBytes));
    return o;
}

QJsonObject deliveryToJson(const DeliveryMetrics &d)
{
    QJsonObject o;
    o.insert(QStringLiteral("targetFps"), d.targetFps);
    o.insert(QStringLiteral("deliveredFps"), d.deliveredFps);
    o.insert(QStringLiteral("deliveredCount"), d.deliveredCount);
    o.insert(QStringLiteral("compositeMedianMs"), d.compositeMedianMs);
    o.insert(QStringLiteral("compositeP95Ms"), d.compositeP95Ms);
    o.insert(QStringLiteral("decodeWaitMedianMs"), d.decodeWaitMedianMs);
    o.insert(QStringLiteral("jitterMs"), d.jitterMs);
    o.insert(QStringLiteral("droppedFrames"), d.droppedFrames);
    o.insert(QStringLiteral("coalescedRequests"), d.coalescedRequests);
    o.insert(QStringLiteral("inFlightPeak"), d.inFlightPeak);
    return o;
}

} // namespace

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
#ifdef DRIFT_BENCH_EFFECTS_DIR
    reloadEffectCatalog({QString::fromUtf8(DRIFT_BENCH_EFFECTS_DIR)});
#endif
#ifdef DRIFT_BENCH_TRANSITIONS_DIR
    reloadTransitionCatalog({QString::fromUtf8(DRIFT_BENCH_TRANSITIONS_DIR)});
#endif
#ifdef DRIFT_BENCH_FONTS_DIR
    reloadFontCatalog({QString::fromUtf8(DRIFT_BENCH_FONTS_DIR)});
#else
    reloadFontCatalog();
#endif

    QTextStream out(stdout);
    QTextStream err(stderr);

    bool requireRealGpu = false;
    bool forceSoftware = false;
    int frames = 120;
    QString customSdr;
    QString customHdr1080;
    QString customHdr4k;

    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        const QString &a = args.at(i);
        if (a == QStringLiteral("--require-real-gpu")) {
            requireRealGpu = true;
        } else if (a == QStringLiteral("--software")) {
            forceSoftware = true;
        } else if (a == QStringLiteral("--frames") && i + 1 < args.size()) {
            frames = std::max(10, args.at(++i).toInt());
        } else if (a == QStringLiteral("--sdr") && i + 1 < args.size()) {
            customSdr = args.at(++i);
        } else if (a == QStringLiteral("--hdr1080") && i + 1 < args.size()) {
            customHdr1080 = args.at(++i);
        } else if (a == QStringLiteral("--hdr4k") && i + 1 < args.size()) {
            customHdr4k = args.at(++i);
        } else if (a == QStringLiteral("--help") || a == QStringLiteral("-h")) {
            out << "usage: benchhdr [--require-real-gpu] [--software] [--frames N] "
                   "[--sdr <clip>] [--hdr1080 <clip>] [--hdr4k <clip>]\n";
            return 0;
        }
    }

    if (!GpuCompositor::isAvailable()) {
        err << "OpenGL compositor is unavailable\n";
        return 1;
    }

    const drift::gl::GlStatusInfo status = GpuCompositor::status();
    if (requireRealGpu && (!status.isReady() || status.software)) {
        err << "--require-real-gpu failed: GL renderer is software/unready ("
            << status.vendor << " / " << status.renderer << ")\n";
        return 2;
    }

    if (forceSoftware) {
        ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Software);
    } else if (requireRealGpu) {
        ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Hardware,
                                          drift::hwaccel::Backend::Cuda);
    }

    const auto cleanup = qScopeGuard([] {
        ClipReader::setHardwareDecodeMode(ClipReader::HardwareDecodeMode::Auto,
                                          drift::hwaccel::Backend::None);
        ClipReaderPool::instance().releaseAll();
    });

    QTemporaryDir tempDir;
    if ((customSdr.isEmpty() || customHdr1080.isEmpty() || customHdr4k.isEmpty()) && !tempDir.isValid()) {
        err << "failed to create temporary directory for synthetic fixtures\n";
        return 1;
    }

    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if ((customSdr.isEmpty() || customHdr1080.isEmpty() || customHdr4k.isEmpty()) && ffmpeg.isEmpty()) {
        err << "ffmpeg executable not found in PATH for synthetic fixture generation\n";
        return 1;
    }

    const QString sdrPath = customSdr.isEmpty()
        ? tempDir.filePath(QStringLiteral("bench_sdr_1080p60.mkv"))
        : customSdr;
    const QString hdr1080Path = customHdr1080.isEmpty()
        ? tempDir.filePath(QStringLiteral("bench_hdr10_1080p60.mkv"))
        : customHdr1080;
    const QString hdr4kPath = customHdr4k.isEmpty()
        ? tempDir.filePath(QStringLiteral("bench_hdr10_4k60.mkv"))
        : customHdr4k;

    if (customSdr.isEmpty() && !generateSyntheticBenchClip(ffmpeg, sdrPath, 1920, 1080, 60, 2.5, false)) {
        err << "failed to generate synthetic 1080p60 SDR fixture\n";
        return 1;
    }
    if (customHdr1080.isEmpty() && !generateSyntheticBenchClip(ffmpeg, hdr1080Path, 1920, 1080, 60, 2.5, true)) {
        err << "failed to generate synthetic 1080p60 HDR10 fixture\n";
        return 1;
    }
    if (customHdr4k.isEmpty() && !generateSyntheticBenchClip(ffmpeg, hdr4kPath, 3840, 2160, 60, 2.5, true)) {
        err << "failed to generate synthetic 4K60 HDR10 fixture\n";
        return 1;
    }

    std::vector<ScenarioResult> results;

    // E2 baseline scenarios (SDR working domain preview).
    {
        drift::Project p;
        buildSingleClipProject(p, QStringLiteral("sdr_1080p60"), sdrPath, 1920, 1080, 60,
                               drift::ProjectColorMode::SdrRec709);
        results.push_back(runCompositorScenario(QStringLiteral("sdr_1080p60"), false, p, 1.0, frames, 10));
    }
    {
        drift::Project p;
        buildSingleClipProject(p, QStringLiteral("hdr10_1080p60"), hdr1080Path, 1920, 1080, 60,
                               drift::ProjectColorMode::SdrRec709);
        results.push_back(runCompositorScenario(QStringLiteral("hdr10_1080p60"), false, p, 1.0, frames, 10));
    }
    {
        drift::Project p;
        buildSingleClipProject(p, QStringLiteral("hdr10_4k60_1080p"), hdr4kPath, 3840, 2160, 60,
                               drift::ProjectColorMode::SdrRec709);
        results.push_back(runCompositorScenario(QStringLiteral("hdr10_4k60_1080p"), false, p, 0.5, frames, 10));
    }

    // E3 linear Rec.2020 float HDR scenarios (post-composition SDR preview).
    if (GpuCompositor::supportsHdrFloatCompositing()) {
        {
            drift::Project p;
            buildSingleClipProject(p, QStringLiteral("hdr10_e3_1080p60"), hdr1080Path, 1920, 1080, 60,
                                   drift::ProjectColorMode::Hdr10Pq);
            results.push_back(runCompositorScenario(QStringLiteral("hdr10_e3_1080p60"), true, p, 1.0, frames, 10));
        }
        {
            drift::Project p;
            buildMixedHdrProject(p, hdr1080Path, 1920, 1080, 60);
            results.push_back(runCompositorScenario(QStringLiteral("hdr10_e3_mixed_text_dissolve_1080p60"),
                                                    true, p, 1.0, frames, 10));
        }
        {
            drift::Project p;
            buildSingleClipProject(p, QStringLiteral("hdr10_e3_gui_delivery_1080p60"), hdr1080Path, 1920, 1080, 60,
                                   drift::ProjectColorMode::Hdr10Pq);
            results.push_back(runGuiDeliveryScenario(QStringLiteral("hdr10_e3_gui_delivery_1080p60"),
                                                     p, 1.0, frames));
        }
    } else if (requireRealGpu) {
        err << "--require-real-gpu failed: GpuCompositor::supportsHdrFloatCompositing() is false\n";
        return 2;
    }

    QJsonArray scenariosJson;
    bool allOk = true;
    bool realGpuGatePassed = !status.software && status.isReady() && GpuCompositor::supportsHdrFloatCompositing();
    for (const auto &r : results) {
        allOk = allOk && r.ok;
        if (requireRealGpu && r.name.startsWith(QStringLiteral("hdr10_"))) {
            const QString expectedToneMap = r.isE3Hdr
                ? QStringLiteral("post-composite-sdr")
                : QStringLiteral("hdr10-preview-sdr");
            if (r.telemetry.uploadBitDepth < 10
                || r.telemetry.colorSignal != QStringLiteral("hdr10")
                || r.telemetry.toneMapMode != expectedToneMap
                || (r.isE3Hdr && (!r.telemetry.floatTarget
                                  || r.telemetry.workingColorSpace != QStringLiteral("hdr-linear-rec2020-nits")))
                || (status.vendor.contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive)
                    && r.telemetry.uploadPath != QStringLiteral("cuda-interop"))) {
                realGpuGatePassed = false;
            }
        }
        QJsonObject s;
        s.insert(QStringLiteral("name"), r.name);
        s.insert(QStringLiteral("ok"), r.ok);
        s.insert(QStringLiteral("e3HdrCompositor"), r.isE3Hdr);
        if (!r.error.isEmpty())
            s.insert(QStringLiteral("error"), r.error);
        s.insert(QStringLiteral("frames"), r.frames);
        s.insert(QStringLiteral("fps"), r.fps);
        s.insert(QStringLiteral("meanMs"), r.meanMs);
        s.insert(QStringLiteral("medianMs"), r.medianMs);
        s.insert(QStringLiteral("p95Ms"), r.p95Ms);
        s.insert(QStringLiteral("telemetry"), telemetryToJson(r.telemetry));
        s.insert(QStringLiteral("memory"), memoryToJson(r.gpuMemory, r.processMemory));
        if (r.delivery.valid)
            s.insert(QStringLiteral("delivery"), deliveryToJson(r.delivery));
        scenariosJson.append(s);
    }

    QJsonObject glJson;
    glJson.insert(QStringLiteral("vendor"), status.vendor);
    glJson.insert(QStringLiteral("renderer"), status.renderer);
    glJson.insert(QStringLiteral("version"), QStringLiteral("%1.%2").arg(status.major).arg(status.minor));
    glJson.insert(QStringLiteral("software"), status.software);
    glJson.insert(QStringLiteral("hdrFloatCompositingSupported"), GpuCompositor::supportsHdrFloatCompositing());

    QJsonObject root;
    root.insert(QStringLiteral("gl"), glJson);
    root.insert(QStringLiteral("forceSoftwareDecode"), forceSoftware);
    root.insert(QStringLiteral("requireRealGpu"), requireRealGpu);
    root.insert(QStringLiteral("realGpuVerified"), realGpuGatePassed);
    root.insert(QStringLiteral("scenarios"), scenariosJson);

    out << QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented)) << "\n";
    out.flush();

    if (!allOk)
        return 1;
    if (requireRealGpu && !realGpuGatePassed) {
        err << "--require-real-gpu failed: 10-bit HDR10 GPU float compositor or cuda-interop did not stay active\n";
        return 2;
    }
    return 0;
}
