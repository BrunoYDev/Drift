// HDR10 & SDR preview decode/compositor capability probe and throughput benchmark.
// Generates deterministic synthetic clips via ffmpeg in a temporary directory
// (or accepts explicit clip paths) and times GpuCompositor preview texture
// rendering across 1080p60 SDR, 1080p60 HDR10, and 4K60 -> 1080p HDR10 scenarios.
//
//   benchhdr [--require-real-gpu] [--software] [--frames N] [--sdr <clip>] [--hdr1080 <clip>] [--hdr4k <clip>]

#include "core/project/clip/Clip.h"
#include "core/project/Project.h"
#include "core/project/Track.h"
#include "engine/compositor/FrameCompositor.h"
#include "engine/compositor/GpuCompositor.h"
#include "engine/decode/hw/HwAccel.h"
#include "engine/decode/readers/ClipReader.h"
#include "engine/decode/readers/ClipReaderPool.h"
#include "engine/packages/assets/FontCatalog.h"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>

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

struct ScenarioResult
{
    QString name;
    bool ok = false;
    QString error;
    int frames = 0;
    double meanMs = 0.0;
    double medianMs = 0.0;
    double p95Ms = 0.0;
    double fps = 0.0;
    GpuCompositor::VideoPreviewTelemetry telemetry;
};

ScenarioResult runScenario(const QString &name, const QString &clipPath,
                           int projW, int projH, int fps, double previewScale,
                           int frames, int warmupFrames)
{
    ScenarioResult res;
    res.name = name;
    res.frames = frames;

    drift::Project project;
    project.setResolution(projW, projH);
    project.setFps(fps);
    project.tracks().clear();

    const drift::TimeUs durationUs = 2'500'000;
    drift::Track track;
    track.type = drift::TrackType::Video;
    drift::Clip clip;
    clip.id = name;
    clip.type = drift::ClipType::Video;
    clip.path = clipPath;
    clip.timelineStart = 0;
    clip.timelineDuration = durationUs;
    clip.srcIn = 0;
    clip.srcOut = durationUs;
    track.clips << clip;
    project.tracks() << track;

    FrameCompositor compositor;
    compositor.setProject(&project);

    FrameCompositor::RenderOptions opts;
    opts.previewScale = previewScale;
    opts.readAheadUs = 200'000;

    const drift::TimeUs stepUs = 1'000'000 / std::max(1, fps);
    for (int i = 0; i < warmupFrames; ++i) {
        const drift::TimeUs t = (static_cast<drift::TimeUs>(i) * stepUs) % (durationUs - stepUs);
        const GpuFrameTexture warm = compositor.compositeToTextureAt(t, opts);
        if (!warm.isValid()) {
            res.error = QStringLiteral("compositeToTextureAt returned invalid warmup frame");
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
            res.error = QStringLiteral("compositeToTextureAt failed at frame %1").arg(i);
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
    o.insert(QStringLiteral("fallbackReason"), t.fallbackReason);
    o.insert(QStringLiteral("importLatencyMs"), t.importLatencyMs);
    o.insert(QStringLiteral("isHardwareDecode"), t.isHardwareDecode);
    o.insert(QStringLiteral("hasColorConflicts"), t.hasColorConflicts);
    return o;
}

} // namespace

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    reloadFontCatalog();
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
    results.push_back(runScenario(QStringLiteral("sdr_1080p60"), sdrPath, 1920, 1080, 60, 1.0, frames, 10));
    results.push_back(runScenario(QStringLiteral("hdr10_1080p60"), hdr1080Path, 1920, 1080, 60, 1.0, frames, 10));
    results.push_back(runScenario(QStringLiteral("hdr10_4k60_1080p"), hdr4kPath, 3840, 2160, 60, 0.5, frames, 10));

    QJsonArray scenariosJson;
    bool allOk = true;
    bool realGpuGatePassed = !status.software && status.isReady();
    for (const auto &r : results) {
        allOk = allOk && r.ok;
        if (requireRealGpu && r.name.startsWith(QStringLiteral("hdr10_"))) {
            if (r.telemetry.uploadBitDepth < 10
                || r.telemetry.colorSignal != QStringLiteral("hdr10")
                || r.telemetry.toneMapMode != QStringLiteral("hdr10-preview-sdr")
                || (status.vendor.contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive)
                    && r.telemetry.uploadPath != QStringLiteral("cuda-interop"))) {
                realGpuGatePassed = false;
            }
        }
        QJsonObject s;
        s.insert(QStringLiteral("name"), r.name);
        s.insert(QStringLiteral("ok"), r.ok);
        if (!r.error.isEmpty())
            s.insert(QStringLiteral("error"), r.error);
        s.insert(QStringLiteral("frames"), r.frames);
        s.insert(QStringLiteral("fps"), r.fps);
        s.insert(QStringLiteral("meanMs"), r.meanMs);
        s.insert(QStringLiteral("medianMs"), r.medianMs);
        s.insert(QStringLiteral("p95Ms"), r.p95Ms);
        s.insert(QStringLiteral("telemetry"), telemetryToJson(r.telemetry));
        scenariosJson.append(s);
    }

    QJsonObject glJson;
    glJson.insert(QStringLiteral("vendor"), status.vendor);
    glJson.insert(QStringLiteral("renderer"), status.renderer);
    glJson.insert(QStringLiteral("version"), QStringLiteral("%1.%2").arg(status.major).arg(status.minor));
    glJson.insert(QStringLiteral("software"), status.software);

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
        err << "--require-real-gpu failed: 10-bit HDR10 GPU path or cuda-interop did not stay active\n";
        return 2;
    }
    return 0;
}
