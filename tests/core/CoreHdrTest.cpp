#include <QtTest>
#include <QUndoStack>
#include <QJsonDocument>
#include <limits>
#include "CoreTest.h"
#include "core/project/Project.h"
#include "core/project/ProjectDiff.h"
#include "core/project/parts/SaveParts.h"
#include "core/edit/commands/ProjectCommands.h"

void CoreTest::projectHdrColorModeSerializationAndVersionGate()
{
    // Default project is SDR Rec.709 (203 nits), serializes at version 32 with no HDR keys.
    drift::Project sdr;
    QCOMPARE(sdr.colorMode(), drift::ProjectColorMode::SdrRec709);
    QVERIFY(!sdr.isHdr());
    QCOMPARE(sdr.colorSettings().sdrWhiteNits, 203.0);

    const QJsonObject sdrJson = sdr.toJson();
    QCOMPARE(sdrJson.value(QStringLiteral("version")).toInt(), drift::Project::kCurrentVersion);
    QVERIFY(!sdrJson.contains(QStringLiteral("colorMode")));
    QVERIFY(!sdrJson.contains(QStringLiteral("sdrWhiteNits")));

    // Old v32 JSON round-trips byte-identically when no new fields are set.
    const auto sdrLoadedResult = drift::Project::fromJson(sdrJson);
    QVERIFY2(sdrLoadedResult.has_value(), qPrintable(sdrLoadedResult ? QString() : sdrLoadedResult.error()));
    const drift::Project &sdrLoaded = *sdrLoadedResult;
    QCOMPARE(sdrLoaded.toCompactJson(), sdr.toCompactJson());
    QCOMPARE(sdrLoaded.contentHash(), sdr.contentHash());

    // Opting into HDR10 bumps serialized version to kHdrMinVersion (10000) so older v32 builds
    // reject the document instead of silently dropping HDR intent.
    drift::Project hdr = sdr.detachedCopy();
    hdr.setColorMode(drift::ProjectColorMode::Hdr10Pq);
    QVERIFY(hdr.isHdr());
    QCOMPARE(hdr.colorMode(), drift::ProjectColorMode::Hdr10Pq);
    QVERIFY(hdr.contentHash() != sdr.contentHash());
    QCOMPARE(drift::diffProjects(sdr, hdr).settings, QStringList{QStringLiteral("color_mode")});

    const QJsonObject hdrJson = hdr.toJson();
    QCOMPARE(hdrJson.value(QStringLiteral("version")).toInt(), drift::Project::kHdrMinVersion);
    QCOMPARE(hdrJson.value(QStringLiteral("colorMode")).toString(), QStringLiteral("hdr10_pq"));
    QCOMPARE(hdrJson.value(QStringLiteral("sdrWhiteNits")).toDouble(), 203.0);

    const auto hdrLoadedResult = drift::Project::fromJson(hdrJson);
    QVERIFY2(hdrLoadedResult.has_value(), qPrintable(hdrLoadedResult ? QString() : hdrLoadedResult.error()));
    const drift::Project &hdrLoaded = *hdrLoadedResult;
    QVERIFY(hdrLoaded.isHdr());
    QCOMPARE(hdrLoaded.colorSettings(), hdr.colorSettings());
    QCOMPARE(hdrLoaded.contentHash(), hdr.contentHash());

    // Custom diffuse white round-trips; invalid color settings are rejected cleanly.
    drift::Project customHdr = hdr.detachedCopy();
    QVERIFY(customHdr.setColorSettings({drift::ProjectColorMode::Hdr10Pq, 100.0}));
    QVERIFY(!customHdr.setColorSettings({drift::ProjectColorMode::Hdr10Pq, 0.0}));
    QVERIFY(!customHdr.setColorSettings({drift::ProjectColorMode::Hdr10Pq, -10.0}));
    QVERIFY(!customHdr.setColorSettings({drift::ProjectColorMode::Hdr10Pq, 10001.0}));
    QVERIFY(!customHdr.setColorSettings({drift::ProjectColorMode::SdrRec709, 100.0}));
    QVERIFY(!customHdr.setColorSettings({static_cast<drift::ProjectColorMode>(99), 203.0}));
    QVERIFY(!customHdr.setColorSettings({drift::ProjectColorMode::Hdr10Pq, std::numeric_limits<double>::quiet_NaN()}));
    QVERIFY(!customHdr.setColorSettings({drift::ProjectColorMode::Hdr10Pq, std::numeric_limits<double>::infinity()}));
    QVERIFY(!customHdr.setColorSettings({drift::ProjectColorMode::SdrRec709, 203.0 + 5e-10}));
    customHdr.setColorMode(static_cast<drift::ProjectColorMode>(99));
    QVERIFY(customHdr.isHdr());
    QCOMPARE(drift::diffProjects(hdr, customHdr).settings, QStringList{QStringLiteral("color_mode")});
    auto reset = customHdr.detachedCopy();
    reset.setColorMode(drift::ProjectColorMode::SdrRec709);
    QCOMPARE(reset.colorSettings().sdrWhiteNits, 203.0);
    QCOMPARE(customHdr.colorSettings().sdrWhiteNits, 100.0);

    const auto customLoadedResult = drift::Project::fromJson(customHdr.toJson());
    QVERIFY2(customLoadedResult.has_value(), qPrintable(customLoadedResult ? QString() : customLoadedResult.error()));
    const drift::Project &customLoaded = *customLoadedResult;
    QCOMPARE(customLoaded.colorSettings().sdrWhiteNits, 100.0);

    // Copy and undo/redo + history serialization preserve HDR state.
    drift::Project work = sdr.detachedCopy();
    const drift::Project before = work.detachedCopy();
    work.setColorMode(drift::ProjectColorMode::Hdr10Pq);
    drift::ProjectSnapshotCommand cmd(&work, before, work.detachedCopy(), QStringLiteral("hdr"));
    cmd.undo();
    QVERIFY(!work.isHdr());
    cmd.redo();
    QVERIFY(work.isHdr());

    QUndoStack stack;
    stack.push(new drift::ProjectSnapshotCommand(&work, before, work.detachedCopy(),
                                                 QStringLiteral("hdr")));
    const drift::HistoryDocument histDoc = drift::historyToJson(drift::captureHistory(stack));
    const auto restoredHist = drift::historyFromJson(histDoc.json);
    QVERIFY(restoredHist.has_value());
    QCOMPARE(restoredHist->states.size(), 2);
    QVERIFY(!restoredHist->states.at(0).isHdr());
    QVERIFY(restoredHist->states.at(1).isHdr());

    // Version policy & malformed/unknown HDR mode rejection.
    {
        QJsonObject downgraded = hdrJson;
        downgraded[QStringLiteral("version")] = 32;
        const auto result = drift::Project::fromJson(downgraded);
        QVERIFY(!result);
    }
    {
        QJsonObject futureHdr = hdrJson;
        futureHdr[QStringLiteral("version")] = drift::Project::kHdrMinVersion + 1;
        const auto result = drift::Project::fromJson(futureHdr);
        QVERIFY(!result);
        QVERIFY(result.error().contains(QStringLiteral("newer version")));
    }
    {
        QJsonObject sdrAt33 = sdrJson;
        sdrAt33[QStringLiteral("version")] = drift::Project::kHdrMinVersion;
        const auto result = drift::Project::fromJson(sdrAt33);
        QVERIFY(!result);
        QVERIFY(result.error().contains(QStringLiteral("newer version")));
    }
    for (int upstreamVersion : {58, 9999, 10002}) {
        auto newer = sdrJson;
        newer[QStringLiteral("version")] = upstreamVersion;
        newer[QStringLiteral("colorMode")] = QStringLiteral("future_upstream_mode");
        const auto result = drift::Project::fromJson(newer);
        QVERIFY(!result);
        QVERIFY(result.error().contains(QStringLiteral("newer version")));
    }
    for (const QJsonValue &badMode : {QJsonValue(QStringLiteral("hlg")),
                                      QJsonValue(QStringLiteral("dolby_vision")),
                                      QJsonValue(QStringLiteral("")),
                                      QJsonValue(42),
                                      QJsonValue(true)}) {
        QJsonObject bad = hdrJson;
        bad[QStringLiteral("colorMode")] = badMode;
        const auto result = drift::Project::fromJson(bad);
        QVERIFY(!result);
    }
    for (const QJsonValue &badWhite : {QJsonValue(0.0),
                                       QJsonValue(-203.0),
                                       QJsonValue(10001.0),
                                       QJsonValue(QStringLiteral("203"))}) {
        QJsonObject bad = hdrJson;
        bad[QStringLiteral("sdrWhiteNits")] = badWhite;
        const auto result = drift::Project::fromJson(bad);
        QVERIFY(!result);
    }
    {
        QJsonObject badSdrWhite = sdrJson;
        badSdrWhite[QStringLiteral("colorMode")] = QStringLiteral("sdr_rec709");
        badSdrWhite[QStringLiteral("sdrWhiteNits")] = 100.0;
        const auto result = drift::Project::fromJson(badSdrWhite);
        QVERIFY(!result);
    }
}

void CoreTest::assetColorSignalSerializationAndDiff()
{
    drift::Project project;
    drift::MediaAsset legacy;
    legacy.id = QStringLiteral("a-legacy");
    legacy.name = QStringLiteral("legacy.mp4");
    legacy.kind = drift::MediaKind::Video;
    legacy.width = 1920;
    legacy.height = 1080;
    legacy.durationUs = drift::secondsToUs(5.0);
    project.addAsset(legacy);

    // Empty colorSignal is omitted from JSON for legacy byte-compatibility.
    const QJsonObject legacyJson = drift::assetJson(legacy);
    QVERIFY(!legacyJson.contains(QStringLiteral("colorSignal")));
    QCOMPARE(drift::classifyColorSignal(legacy.colorSignal), drift::ColorSignalKind::Unspecified);

    drift::MediaAsset hdrAsset;
    hdrAsset.id = QStringLiteral("a-hdr");
    hdrAsset.name = QStringLiteral("hdr10.mkv");
    hdrAsset.kind = drift::MediaKind::Video;
    hdrAsset.width = 3840;
    hdrAsset.height = 2160;
    hdrAsset.durationUs = drift::secondsToUs(10.0);
    hdrAsset.colorSignal.primaries = drift::ColorPrimaries::Bt2020;
    hdrAsset.colorSignal.transfer = drift::ColorTransfer::Pq;
    hdrAsset.colorSignal.matrix = drift::ColorMatrix::Bt2020Ncl;
    hdrAsset.colorSignal.range = drift::ColorRange::Limited;
    hdrAsset.colorSignal.bitDepth = 10;
    drift::MasteringDisplayMetadata md;
    md.hasPrimaries = true;
    md.redX = 0.708;
    md.redY = 0.292;
    md.greenX = 0.170;
    md.greenY = 0.797;
    md.blueX = 0.131;
    md.blueY = 0.046;
    md.whiteX = 0.3127;
    md.whiteY = 0.3290;
    md.hasLuminance = true;
    md.minLuminanceNits = 0.0001;
    md.maxLuminanceNits = 1000.0;
    hdrAsset.colorSignal.masteringDisplay = md;
    hdrAsset.colorSignal.contentLightLevel = drift::ContentLightLevelMetadata{1000, 400};
    QCOMPARE(drift::classifyColorSignal(hdrAsset.colorSignal), drift::ColorSignalKind::Hdr10);
    for (const auto &bad : {QJsonValue(-10), QJsonValue(QStringLiteral("ten")), QJsonValue(10.5)}) {
        auto json = drift::colorSignalToJson(hdrAsset.colorSignal);
        json[QStringLiteral("bitDepth")] = bad;
        QCOMPARE(drift::classifyColorSignal(drift::colorSignalFromJson(json)), drift::ColorSignalKind::Unsupported);
    }
    auto malformed = drift::colorSignalToJson(hdrAsset.colorSignal);
    malformed[QStringLiteral("masteringDisplay")] = QJsonObject{{QStringLiteral("redX"), 0.0}};
    QCOMPARE(drift::classifyColorSignal(drift::colorSignalFromJson(malformed)), drift::ColorSignalKind::Unsupported);
    malformed = drift::colorSignalToJson(hdrAsset.colorSignal);
    malformed[QStringLiteral("contentLightLevel")] = QJsonObject{{QStringLiteral("maxCll"), 1000.5}, {QStringLiteral("maxFall"), 400}};
    QCOMPARE(drift::classifyColorSignal(drift::colorSignalFromJson(malformed)), drift::ColorSignalKind::Unsupported);
    project.addAsset(hdrAsset);

    const auto loadedResult = drift::Project::fromJson(project.toJson());
    QVERIFY2(loadedResult.has_value(), qPrintable(loadedResult ? QString() : loadedResult.error()));
    const drift::Project &loaded = *loadedResult;
    const drift::MediaAsset *backLegacy = loaded.asset(QStringLiteral("a-legacy"));
    const drift::MediaAsset *backHdr = loaded.asset(QStringLiteral("a-hdr"));
    QVERIFY(backLegacy && backHdr);
    QVERIFY(backLegacy->colorSignal.isEmpty());
    QCOMPARE(backHdr->colorSignal, hdrAsset.colorSignal);

    // Unknown/malformed colorSignal strings deserialize as Unsupported, never Hdr10.
    const QJsonObject badSignalJson{
        {QStringLiteral("primaries"), QStringLiteral("bt2020")},
        {QStringLiteral("transfer"), QStringLiteral("arib-std-b67")},
        {QStringLiteral("matrix"), 42},
        {QStringLiteral("range"), QStringLiteral("limited")},
        {QStringLiteral("bitDepth"), -10},
    };
    const drift::ColorSignalMetadata parsedBad = drift::colorSignalFromJson(badSignalJson);
    QCOMPARE(parsedBad.primaries, drift::ColorPrimaries::Bt2020);
    QCOMPARE(parsedBad.transfer, drift::ColorTransfer::Unsupported);
    QCOMPARE(parsedBad.matrix, drift::ColorMatrix::Unsupported);
    QCOMPARE(parsedBad.bitDepth, -1);
    QCOMPARE(drift::classifyColorSignal(parsedBad), drift::ColorSignalKind::Unsupported);

    // Lazy colorSignal backfill on an already-probed legacy asset is not a user edit;
    // changing known colorSignal afterwards IS detected by diffProjects.
    drift::Project beforeBackfill;
    beforeBackfill.addAsset(legacy);
    drift::Project afterBackfill = beforeBackfill.detachedCopy();
    afterBackfill.assets()[legacy.id].colorSignal.primaries = drift::ColorPrimaries::Bt709;
    afterBackfill.assets()[legacy.id].colorSignal.transfer = drift::ColorTransfer::Bt709;
    afterBackfill.assets()[legacy.id].colorSignal.matrix = drift::ColorMatrix::Bt709;
    afterBackfill.assets()[legacy.id].colorSignal.range = drift::ColorRange::Limited;
    afterBackfill.assets()[legacy.id].colorSignal.bitDepth = 8;
    QVERIFY(drift::diffProjects(beforeBackfill, afterBackfill).isEmpty());

    drift::Project replacedHdr = afterBackfill.detachedCopy();
    replacedHdr.assets()[legacy.id].colorSignal = hdrAsset.colorSignal;
    QCOMPARE(drift::diffProjects(afterBackfill, replacedHdr).assets.size(), 1);
}

void CoreTest::hdrPartsAndLegacyR3Migration()
{
    drift::Project hdr;
    hdr.setColorMode(drift::ProjectColorMode::Hdr10Pq);
    hdr.setResolution(3840, 2160);
    hdr.setFps(60);
    const auto parts = drift::parts::writeParts(hdr, {});
    const auto projectPart = QJsonDocument::fromJson(parts.value(QStringLiteral("project.json"))).object();
    QCOMPARE(projectPart.value(QStringLiteral("$version")).toInt(), drift::Project::kHdrPartVersion);
    QVERIFY(!projectPart.contains(QStringLiteral("$minReader")));
    QCOMPARE(projectPart.value(QStringLiteral("colorMode")).toString(), QStringLiteral("hdr10_pq"));
    const auto loaded = drift::parts::readParts(parts);
    QVERIFY2(loaded.has_value(), qPrintable(loaded ? QString() : loaded.error()));
    QVERIFY(loaded->project.isHdr());
    QCOMPARE(loaded->project.colorSettings(), hdr.colorSettings());
    auto corrupted = parts;
    auto bad = projectPart;
    bad.insert(QStringLiteral("sdrWhiteNits"), -1);
    corrupted[QStringLiteral("project.json")] = QJsonDocument(bad).toJson();
    QVERIFY(!drift::parts::readParts(corrupted));
    QJsonObject legacy = hdr.toJson();
    legacy.insert(QStringLiteral("version"), drift::Project::kLegacyHdrVersion);
    const auto migrated = drift::Project::fromJson(legacy);
    QVERIFY2(migrated.has_value(), qPrintable(migrated ? QString() : migrated.error()));
    QVERIFY(migrated->isHdr());
    QCOMPARE(migrated->width(), 3840);
    QCOMPARE(migrated->fps(), 60);
    drift::Project sdr;
    const auto sdrParts = drift::parts::writeParts(sdr, {});
    QCOMPARE(QJsonDocument::fromJson(sdrParts.value(QStringLiteral("project.json"))).object().value(QStringLiteral("$version")).toInt(), 1);
}
