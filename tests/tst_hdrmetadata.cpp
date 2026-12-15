#include <QtTest>

#include "app/bin/AssetLibrary.h"
#include "core/color/ColorSignalMetadata.h"
#include "core/color/ProjectColorConfig.h"
#include "core/project/Project.h"
#include "engine/color/FFmpegColorMetadata.h"
#include "engine/encode/export/Exporter.h"

#include <QFile>
#include <QProcess>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>

#include <cmath>
#include <cstring>

extern "C" {
#include <libavcodec/codec_par.h>
#include <libavcodec/packet.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/buffer.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixfmt.h>
}

using namespace drift;

namespace {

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

bool generateSyntheticClip(const QString &ffmpeg, const QString &outPath, const QStringList &extraArgs)
{
    QStringList args{
        QStringLiteral("-y"),
        QStringLiteral("-f"), QStringLiteral("lavfi"),
        QStringLiteral("-i"), QStringLiteral("color=c=gray:s=64x64:r=25:d=0.2"),
        QStringLiteral("-c:v"), QStringLiteral("ffv1"),
    };
    // FFV1 in Matroska requires frame tags as well as codec options; otherwise
    // the muxer can omit primaries/transfer even though ffmpeg exits successfully.
    const auto option = [&extraArgs](const QString &key) {
        const int index = extraArgs.indexOf(key);
        return index >= 0 && index + 1 < extraArgs.size() ? extraArgs.at(index + 1) : QString{};
    };
    const QString prim = option(QStringLiteral("-color_primaries"));
    const QString trc = option(QStringLiteral("-color_trc"));
    const QString matrix = option(QStringLiteral("-colorspace"));
    const QString pixFmt = option(QStringLiteral("-pix_fmt"));
    if (!prim.isEmpty() && !trc.isEmpty() && !matrix.isEmpty() && !pixFmt.isEmpty()) {
        args << QStringLiteral("-vf")
             << QStringLiteral("format=%1,setparams=range=limited:color_primaries=%2:color_trc=%3:colorspace=%4")
                    .arg(pixFmt, prim, trc, matrix);
    }
    args.append(extraArgs);
    args.append(outPath);

    QProcess proc;
    proc.start(ffmpeg, args);
    return proc.waitForFinished(30000) && proc.exitCode() == 0;
}

} // namespace

class TestHdrMetadata : public QObject
{
    Q_OBJECT

private slots:
    void classificationContract();
    void streamAndFrameResolutionPrefersFrameAndRecordsConflicts();
    void ffmpegCodecParametersAndFrameExtraction();
    void hardwareSurfaceDepthAndInvalidMetadata();
    void assetLibraryImportLazyProbeRefreshAndRelink();
    void exporterRejectsHdrProjectWithoutSilentSdrFallback();
};

void TestHdrMetadata::classificationContract()
{
    // Exact HDR10 PQ BT2020 NCL limited 10-bit contract.
    const ColorSignalMetadata hdr10 = makeHdr10Signal();
    QCOMPARE(classifyColorSignal(hdr10), ColorSignalKind::Hdr10);
    QVERIFY(isSupportedHdr10(hdr10));

    // Missing any required HDR10 field must never invent HDR10.
    {
        ColorSignalMetadata missingPrim = hdr10;
        missingPrim.primaries = ColorPrimaries::Unknown;
        QCOMPARE(classifyColorSignal(missingPrim), ColorSignalKind::Unsupported);
    }
    {
        ColorSignalMetadata missingTrc = hdr10;
        missingTrc.transfer = ColorTransfer::Unknown;
        QCOMPARE(classifyColorSignal(missingTrc), ColorSignalKind::Unsupported);
    }
    {
        ColorSignalMetadata missingMatrix = hdr10;
        missingMatrix.matrix = ColorMatrix::Unknown;
        QCOMPARE(classifyColorSignal(missingMatrix), ColorSignalKind::Unsupported);
    }
    {
        ColorSignalMetadata missingRange = hdr10;
        missingRange.range = ColorRange::Unknown;
        QCOMPARE(classifyColorSignal(missingRange), ColorSignalKind::Unsupported);
    }
    {
        ColorSignalMetadata missingDepth = hdr10;
        missingDepth.bitDepth = 0;
        QCOMPARE(classifyColorSignal(missingDepth), ColorSignalKind::Unsupported);
    }

    // Wrong range, bit depth, matrix, or transfer -> Unsupported.
    {
        ColorSignalMetadata fullPq = hdr10;
        fullPq.range = ColorRange::Full;
        QCOMPARE(classifyColorSignal(fullPq), ColorSignalKind::Unsupported);
    }
    {
        ColorSignalMetadata pq8 = hdr10;
        pq8.bitDepth = 8;
        QCOMPARE(classifyColorSignal(pq8), ColorSignalKind::Unsupported);
    }
    {
        ColorSignalMetadata pq12 = hdr10;
        pq12.bitDepth = 12;
        QCOMPARE(classifyColorSignal(pq12), ColorSignalKind::Unsupported);
    }
    {
        ColorSignalMetadata bt2020Cl = hdr10;
        bt2020Cl.matrix = ColorMatrix::Unsupported;
        QCOMPARE(classifyColorSignal(bt2020Cl), ColorSignalKind::Unsupported);
    }
    {
        ColorSignalMetadata hlg = hdr10;
        hlg.transfer = ColorTransfer::Unsupported;
        QCOMPARE(classifyColorSignal(hlg), ColorSignalKind::Unsupported);
    }

    // 10-bit depth alone (untagged) must NOT infer HDR.
    {
        ColorSignalMetadata untagged10;
        untagged10.bitDepth = 10;
        untagged10.range = ColorRange::Limited;
        QCOMPARE(classifyColorSignal(untagged10), ColorSignalKind::Unspecified);
        QVERIFY(!isSupportedHdr10(untagged10));
    }

    // 10-bit Rec.709 / sRGB is explicitly SDR, never HDR.
    {
        ColorSignalMetadata sdr10;
        sdr10.primaries = ColorPrimaries::Bt709;
        sdr10.transfer = ColorTransfer::Bt709;
        sdr10.matrix = ColorMatrix::Bt709;
        sdr10.range = ColorRange::Limited;
        sdr10.bitDepth = 10;
        QCOMPARE(classifyColorSignal(sdr10), ColorSignalKind::Sdr);
        QVERIFY(!isSupportedHdr10(sdr10));

        sdr10.transfer = ColorTransfer::Srgb;
        sdr10.range = ColorRange::Full;
        QCOMPARE(classifyColorSignal(sdr10), ColorSignalKind::Sdr);
    }

    // Static metadata alone without HDR10 signal tags does not invent HDR.
    {
        ColorSignalMetadata staticOnly;
        staticOnly.contentLightLevel = ContentLightLevelMetadata{1000, 400};
        QCOMPARE(classifyColorSignal(staticOnly), ColorSignalKind::Unsupported);
        QVERIFY(!isSupportedHdr10(staticOnly));
    }
}

void TestHdrMetadata::streamAndFrameResolutionPrefersFrameAndRecordsConflicts()
{
    ColorSignalMetadata stream;
    stream.primaries = ColorPrimaries::Bt709;
    stream.transfer = ColorTransfer::Bt709;
    stream.matrix = ColorMatrix::Bt709;
    stream.range = ColorRange::Limited;
    stream.bitDepth = 8;

    // Missing frame tags fall back to stream tags with no conflicts.
    {
        const ColorSignalMetadata emptyFrame;
        const ColorResolutionResult res = resolveColorSignal(stream, emptyFrame);
        QVERIFY(!res.hasConflicts());
        QCOMPARE(res.resolved, stream);
    }

    // Frame overrides stream on every tagged field and records contradictions.
    {
        ColorSignalMetadata frame = makeHdr10Signal();
        frame.contentLightLevel = ContentLightLevelMetadata{1200, 350};
        stream.contentLightLevel = ContentLightLevelMetadata{1000, 400};
        const ColorResolutionResult res = resolveColorSignal(stream, frame);
        QCOMPARE(res.resolved, frame);
        QCOMPARE(classifyColorSignal(res.resolved), ColorSignalKind::Hdr10);
        QVERIFY(res.hasConflicts());
        QCOMPARE(res.conflicts.size(), 5);
        QVERIFY(res.conflicts.contains(ColorConflictField::Primaries));
        QVERIFY(res.conflicts.contains(ColorConflictField::Transfer));
        QVERIFY(res.conflicts.contains(ColorConflictField::Matrix));
        QVERIFY(res.conflicts.contains(ColorConflictField::BitDepth));
        QVERIFY(res.conflicts.contains(ColorConflictField::ContentLightLevel));
        QVERIFY(res.conflicts.contains(ColorConflictField::MasteringDisplay) == false);
        QVERIFY(res.conflicts.contains(ColorConflictField::Range) == false); // both Limited
    }

    // Missing tags in both stay Unknown (never invent HDR).
    {
        ColorSignalMetadata partialStream;
        partialStream.primaries = ColorPrimaries::Bt2020;
        ColorSignalMetadata partialFrame;
        partialFrame.bitDepth = 10;
        const ColorResolutionResult res = resolveColorSignal(partialStream, partialFrame);
        QVERIFY(!res.hasConflicts());
        QCOMPARE(res.resolved.primaries, ColorPrimaries::Bt2020);
        QCOMPARE(res.resolved.bitDepth, 10);
        QCOMPARE(res.resolved.transfer, ColorTransfer::Unknown);
        QVERIFY(!isSupportedHdr10(res.resolved));
    }
}

void TestHdrMetadata::ffmpegCodecParametersAndFrameExtraction()
{
    // Stream codecpar extraction with no static metadata keeps optionals absent.
    AVCodecParameters *par = avcodec_parameters_alloc();
    QVERIFY(par != nullptr);
    par->format = AV_PIX_FMT_YUV420P10LE;
    par->color_primaries = AVCOL_PRI_BT2020;
    par->color_trc = AVCOL_TRC_SMPTE2084;
    par->color_space = AVCOL_SPC_BT2020_NCL;
    par->color_range = AVCOL_RANGE_MPEG;

    const ColorSignalMetadata streamSig = colorSignalFromCodecParameters(par);
    QCOMPARE(classifyColorSignal(streamSig), ColorSignalKind::Hdr10);
    QVERIFY(!streamSig.masteringDisplay.has_value());
    QVERIFY(!streamSig.contentLightLevel.has_value());

    // Add packet side data for mastering display + content light level.
    AVPacketSideData *mdSd = av_packet_side_data_new(
        &par->coded_side_data, &par->nb_coded_side_data,
        AV_PKT_DATA_MASTERING_DISPLAY_METADATA, sizeof(AVMasteringDisplayMetadata), 0);
    QVERIFY(mdSd != nullptr);
    auto *md = reinterpret_cast<AVMasteringDisplayMetadata *>(mdSd->data);
    std::memset(md, 0, sizeof(*md));
    md->has_primaries = 1;
    md->display_primaries[0][0] = AVRational{35400, 50000};
    md->display_primaries[0][1] = AVRational{14600, 50000};
    md->display_primaries[1][0] = AVRational{8500, 50000};
    md->display_primaries[1][1] = AVRational{39850, 50000};
    md->display_primaries[2][0] = AVRational{6550, 50000};
    md->display_primaries[2][1] = AVRational{2300, 50000};
    md->white_point[0] = AVRational{15635, 50000};
    md->white_point[1] = AVRational{16450, 50000};
    md->has_luminance = 1;
    md->min_luminance = AVRational{1, 10000};
    md->max_luminance = AVRational{1000, 1};

    AVPacketSideData *cllSd = av_packet_side_data_new(
        &par->coded_side_data, &par->nb_coded_side_data,
        AV_PKT_DATA_CONTENT_LIGHT_LEVEL, sizeof(AVContentLightMetadata), 0);
    QVERIFY(cllSd != nullptr);
    auto *cll = reinterpret_cast<AVContentLightMetadata *>(cllSd->data);
    cll->MaxCLL = 1000;
    cll->MaxFALL = 400;

    const ColorSignalMetadata streamWithStatic = colorSignalFromCodecParameters(par);
    QVERIFY(streamWithStatic.masteringDisplay.has_value());
    QVERIFY(std::abs(streamWithStatic.masteringDisplay->maxLuminanceNits - 1000.0) < 1e-9);
    QVERIFY(streamWithStatic.contentLightLevel.has_value());
    QCOMPARE(streamWithStatic.contentLightLevel->maxCll, 1000);
    QCOMPARE(streamWithStatic.contentLightLevel->maxFall, 400);

    // Frame overrides stream tags and frame-level static side data records conflict.
    AVFrame *frame = av_frame_alloc();
    QVERIFY(frame != nullptr);
    frame->format = AV_PIX_FMT_YUV420P10LE;
    frame->color_primaries = AVCOL_PRI_BT2020;
    frame->color_trc = AVCOL_TRC_ARIB_STD_B67; // HLG frame inside PQ-tagged stream -> conflict!
    frame->colorspace = AVCOL_SPC_BT2020_NCL;
    frame->color_range = AVCOL_RANGE_MPEG;

    AVFrameSideData *frameCllSd = av_frame_new_side_data(
        frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL, sizeof(AVContentLightMetadata));
    QVERIFY(frameCllSd != nullptr);
    auto *frameCll = reinterpret_cast<AVContentLightMetadata *>(frameCllSd->data);
    frameCll->MaxCLL = 0;
    frameCll->MaxFALL = 0; // Zeroed CTA-861.3 side data stays absent (falls back to stream).

    const ColorResolutionResult resolvedHlg =
        resolveStreamAndFrameColorSignal(streamWithStatic, frame);
    QCOMPARE(resolvedHlg.resolved.transfer, ColorTransfer::Unsupported);
    QCOMPARE(classifyColorSignal(resolvedHlg.resolved), ColorSignalKind::Unsupported);
    QVERIFY(resolvedHlg.conflicts.contains(ColorConflictField::Transfer));
    QCOMPARE(resolvedHlg.resolved.contentLightLevel->maxCll, 1000);

    // Non-zero frame CLL overrides stream CLL and reports conflict.
    frameCll->MaxCLL = 1500;
    frameCll->MaxFALL = 500;
    frame->color_trc = AVCOL_TRC_SMPTE2084;
    const ColorResolutionResult resolvedOverride =
        resolveStreamAndFrameColorSignal(streamWithStatic, frame);
    QCOMPARE(classifyColorSignal(resolvedOverride.resolved), ColorSignalKind::Hdr10);
    QCOMPARE(resolvedOverride.resolved.contentLightLevel->maxCll, 1500);
    QVERIFY(resolvedOverride.conflicts.contains(ColorConflictField::ContentLightLevel));
    QVERIFY(!resolvedOverride.conflicts.contains(ColorConflictField::Transfer));

    // YUVJ* with unspecified color_range maps to Full; normal yuv420p stays Unknown.
    AVFrame *yuvjFrame = av_frame_alloc();
    QVERIFY(yuvjFrame != nullptr);
    yuvjFrame->format = AV_PIX_FMT_YUVJ420P;
    yuvjFrame->color_range = AVCOL_RANGE_UNSPECIFIED;
    QCOMPARE(colorSignalFromFrame(yuvjFrame).range, ColorRange::Full);

    av_frame_free(&yuvjFrame);
    av_frame_free(&frame);
    avcodec_parameters_free(&par);
}

void TestHdrMetadata::hardwareSurfaceDepthAndInvalidMetadata()
{
    const auto stream = makeHdr10Signal();
    AVFrame *frame = av_frame_alloc();
    QVERIFY(frame);
    frame->format = AV_PIX_FMT_CUDA;
    auto resolved = resolveStreamAndFrameColorSignal(stream, frame);
    QCOMPARE(resolved.resolved.bitDepth, -1);
    QCOMPARE(classifyColorSignal(resolved.resolved), ColorSignalKind::Unsupported);
    frame->hw_frames_ctx = av_buffer_allocz(sizeof(AVHWFramesContext));
    QVERIFY(frame->hw_frames_ctx);
    auto *ctx = reinterpret_cast<AVHWFramesContext *>(frame->hw_frames_ctx->data);
    ctx->sw_format = AV_PIX_FMT_P010LE;
    resolved = resolveStreamAndFrameColorSignal(stream, frame);
    QCOMPARE(resolved.resolved.bitDepth, 10);
    QCOMPARE(classifyColorSignal(resolved.resolved), ColorSignalKind::Hdr10);
    ctx->sw_format = AV_PIX_FMT_NV12;
    resolved = resolveStreamAndFrameColorSignal(stream, frame);
    QCOMPARE(resolved.resolved.bitDepth, 8);
    QVERIFY(resolved.conflicts.contains(ColorConflictField::BitDepth));
    QCOMPARE(classifyColorSignal(resolved.resolved), ColorSignalKind::Unsupported);
    av_buffer_unref(&frame->hw_frames_ctx);
    frame->format = AV_PIX_FMT_P010LE;
    QCOMPARE(colorSignalFromFrame(frame).bitDepth, 10);
    frame->format = AV_PIX_FMT_RGB24;
    frame->color_primaries = AVCOL_PRI_BT709;
    frame->color_trc = AVCOL_TRC_IEC61966_2_1;
    frame->colorspace = AVCOL_SPC_RGB;
    frame->color_range = AVCOL_RANGE_JPEG;
    QCOMPARE(classifyColorSignal(colorSignalFromFrame(frame)), ColorSignalKind::Sdr);
    av_frame_free(&frame);
    QVERIFY(colorSignalFromFrame(nullptr).isEmpty());
    QVERIFY(colorSignalFromStream(nullptr).isEmpty());
    MasteringDisplayMetadata md;
    md.hasPrimaries = true;
    QVERIFY(!md.isValid());
    md.redX = 0.708; md.redY = 0.292;
    md.greenX = 0.170; md.greenY = 0.797;
    md.blueX = 0.131; md.blueY = 0.046;
    md.whiteX = 0.3127; md.whiteY = 0.329;
    QVERIFY(md.isValid());
    auto bad = md;
    bad.redY = 0.0;
    QVERIFY(!bad.isValid());
    bad = md; bad.redX = 0.9;
    QVERIFY(!bad.isValid());
    bad = md; bad.greenX = bad.redX; bad.greenY = bad.redY;
    QVERIFY(!bad.isValid());
    bad = md; bad.hasLuminance = true; bad.minLuminanceNits = 1000; bad.maxLuminanceNits = 1000;
    QVERIFY(!bad.isValid());
    auto invalid = stream;
    invalid.masteringDisplay = bad;
    QCOMPARE(classifyColorSignal(invalid), ColorSignalKind::Unsupported);
    QCOMPARE(classifyColorSignal(colorSignalFromJson(colorSignalToJson(invalid))), ColorSignalKind::Unsupported);
}

void TestHdrMetadata::assetLibraryImportLazyProbeRefreshAndRelink()
{
    const QString ffmpeg = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg not available to generate synthetic test clips");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QString mediaPath = dir.filePath(QStringLiteral("clip.mkv"));
    const QString relinkHdrPath = dir.filePath(QStringLiteral("relink_hdr.mkv"));

    // Start with an SDR BT.709 clip.
    QVERIFY(generateSyntheticClip(ffmpeg, mediaPath, {
        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
        QStringLiteral("-color_primaries"), QStringLiteral("bt709"),
        QStringLiteral("-color_trc"), QStringLiteral("bt709"),
        QStringLiteral("-colorspace"), QStringLiteral("bt709"),
        QStringLiteral("-color_range"), QStringLiteral("tv"),
    }));
    QVERIFY(generateSyntheticClip(ffmpeg, relinkHdrPath, {
        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p10le"),
        QStringLiteral("-color_primaries"), QStringLiteral("bt2020"),
        QStringLiteral("-color_trc"), QStringLiteral("smpte2084"),
        QStringLiteral("-colorspace"), QStringLiteral("bt2020nc"),
        QStringLiteral("-color_range"), QStringLiteral("tv"),
    }));

    Project project;
    Project legacyProject;
    AssetLibrary library;
    library.setDeferPreviews(true);
    library.setProject(&project, true);
    QObject::connect(&library, &AssetLibrary::assetSourceProbed, &library,
                     [&library](const QString &assetId, const MediaAsset &filled, bool ok) {
        if (ok)
            library.applyProbedSource(assetId, filled);
    });

    // 1. Import populates colorSignal on the asset.
    const QStringList ids = library.importLocalPaths({mediaPath});
    QCOMPARE(ids.size(), 1);
    const QString assetId = ids.first();
    QTRY_VERIFY_WITH_TIMEOUT(!library.isImportPending(assetId), 15000);
    QTRY_COMPARE_WITH_TIMEOUT(library.pendingProbeCount(), 0, 15000);

    const MediaAsset *imported = project.asset(assetId);
    QVERIFY(imported != nullptr);
    QCOMPARE(classifyColorSignal(imported->colorSignal), ColorSignalKind::Sdr);

    // 2. Replace file in place with HDR10 clip and trigger refresh probe.
    QFile::remove(mediaPath);
    QVERIFY(QFile::copy(relinkHdrPath, mediaPath));
    QVERIFY(library.startRefreshProbe(0));
    QTRY_VERIFY_WITH_TIMEOUT(!library.isImportPending(assetId), 15000);
    QVERIFY(library.takeRefresh(assetId));
    QCOMPARE(classifyColorSignal(project.asset(assetId)->colorSignal), ColorSignalKind::Hdr10);

    // 3. Relink to SDR clip via startReplaceProbe updates colorSignal back to SDR.
    const QString sdrAltPath = dir.filePath(QStringLiteral("alt_sdr.mkv"));
    QVERIFY(generateSyntheticClip(ffmpeg, sdrAltPath, {
        QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
        QStringLiteral("-color_primaries"), QStringLiteral("bt709"),
        QStringLiteral("-color_trc"), QStringLiteral("bt709"),
        QStringLiteral("-colorspace"), QStringLiteral("bt709"),
        QStringLiteral("-color_range"), QStringLiteral("tv"),
    }));
    QVERIFY(library.startReplaceProbe(0, sdrAltPath));
    QTRY_VERIFY_WITH_TIMEOUT(!library.isImportPending(assetId), 15000);
    QCOMPARE(classifyColorSignal(project.asset(assetId)->colorSignal), ColorSignalKind::Sdr);

    // 4. Legacy asset (hasAudioKnown=false, empty colorSignal) gets backfilled lazily by ensureAudioPresence.
    MediaAsset legacyAsset;
    legacyAsset.id = QStringLiteral("legacy-id");
    legacyAsset.name = QStringLiteral("clip.mkv");
    legacyAsset.path = mediaPath; // HDR10 on disk
    legacyAsset.kind = MediaKind::Video;
    legacyAsset.width = 64;
    legacyAsset.height = 64;
    legacyAsset.hasAudioKnown = false;
    legacyProject.addAsset(legacyAsset);

    library.setProject(&legacyProject, true);
    library.ensureAudioPresence(legacyAsset.id);
    QTRY_COMPARE_WITH_TIMEOUT(library.pendingProbeCount(), 0, 15000);
    QVERIFY(legacyProject.asset(legacyAsset.id)->hasAudioKnown);
    QCOMPARE(classifyColorSignal(legacyProject.asset(legacyAsset.id)->colorSignal),
             ColorSignalKind::Hdr10);
}

void TestHdrMetadata::exporterRejectsHdrProjectWithoutSilentSdrFallback()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString outPath = dir.filePath(QStringLiteral("hdr_blocked.mp4"));

    Project hdrProject;
    hdrProject.setColorMode(ProjectColorMode::Hdr10Pq);

    ExportSettings settings = Exporter::defaultSettings();
    QString error;
    const bool ok = Exporter::run(hdrProject, settings, outPath, &error);
    QVERIFY(!ok);
    QVERIFY(!error.isEmpty());
    QVERIFY(error.contains(QStringLiteral("HDR10"), Qt::CaseInsensitive));
    QVERIFY(!QFile::exists(outPath));
}

QTEST_MAIN(TestHdrMetadata)
#include "tst_hdrmetadata.moc"
