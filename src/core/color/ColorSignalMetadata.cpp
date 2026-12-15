#include "core/color/ColorSignalMetadata.h"

#include <QJsonValue>

#include <cmath>

namespace drift {

namespace {

bool isValidChromaticity(double x, double y)
{
    return std::isfinite(x) && std::isfinite(y) && x >= 0.0 && y > 0.0 && x + y <= 1.0 + 1e-12;
}

template <typename Enum>
void resolveEnumField(Enum streamVal, Enum frameVal, Enum &outVal,
                      ColorConflictField field, QList<ColorConflictField> &conflicts)
{
    if (frameVal != Enum::Unknown) {
        outVal = frameVal;
        if (streamVal != Enum::Unknown && streamVal != frameVal)
            conflicts.append(field);
    } else {
        outVal = streamVal;
    }
}

QJsonObject masteringDisplayToJson(const MasteringDisplayMetadata &md)
{
    QJsonObject o;
    if (md.hasPrimaries) {
        o.insert(QStringLiteral("redX"), md.redX);
        o.insert(QStringLiteral("redY"), md.redY);
        o.insert(QStringLiteral("greenX"), md.greenX);
        o.insert(QStringLiteral("greenY"), md.greenY);
        o.insert(QStringLiteral("blueX"), md.blueX);
        o.insert(QStringLiteral("blueY"), md.blueY);
        o.insert(QStringLiteral("whiteX"), md.whiteX);
        o.insert(QStringLiteral("whiteY"), md.whiteY);
    }
    if (md.hasLuminance) {
        o.insert(QStringLiteral("minLuminanceNits"), md.minLuminanceNits);
        o.insert(QStringLiteral("maxLuminanceNits"), md.maxLuminanceNits);
    }
    return o;
}

std::optional<MasteringDisplayMetadata> masteringDisplayFromJson(const QJsonObject &o)
{
    if (o.isEmpty())
        return std::nullopt;
    MasteringDisplayMetadata md;
    if (o.contains(QStringLiteral("redX")) && o.contains(QStringLiteral("redY"))
        && o.contains(QStringLiteral("greenX")) && o.contains(QStringLiteral("greenY"))
        && o.contains(QStringLiteral("blueX")) && o.contains(QStringLiteral("blueY"))
        && o.contains(QStringLiteral("whiteX")) && o.contains(QStringLiteral("whiteY"))) {
        md.hasPrimaries = true;
        md.redX = o.value(QStringLiteral("redX")).toDouble(-1.0);
        md.redY = o.value(QStringLiteral("redY")).toDouble(-1.0);
        md.greenX = o.value(QStringLiteral("greenX")).toDouble(-1.0);
        md.greenY = o.value(QStringLiteral("greenY")).toDouble(-1.0);
        md.blueX = o.value(QStringLiteral("blueX")).toDouble(-1.0);
        md.blueY = o.value(QStringLiteral("blueY")).toDouble(-1.0);
        md.whiteX = o.value(QStringLiteral("whiteX")).toDouble(-1.0);
        md.whiteY = o.value(QStringLiteral("whiteY")).toDouble(-1.0);
    }
    if (o.contains(QStringLiteral("minLuminanceNits")) && o.contains(QStringLiteral("maxLuminanceNits"))) {
        md.hasLuminance = true;
        md.minLuminanceNits = o.value(QStringLiteral("minLuminanceNits")).toDouble(-1.0);
        md.maxLuminanceNits = o.value(QStringLiteral("maxLuminanceNits")).toDouble(-1.0);
    }
    if (!md.isValid())
        return std::nullopt;
    return md;
}

} // namespace

bool MasteringDisplayMetadata::isValid() const
{
    if (!hasPrimaries && !hasLuminance)
        return false;
    if (hasPrimaries) {
        if (!isValidChromaticity(redX, redY) || !isValidChromaticity(greenX, greenY)
            || !isValidChromaticity(blueX, blueY) || !isValidChromaticity(whiteX, whiteY)
            || whiteX <= 0.0 || whiteX + whiteY >= 1.0
            || std::abs((greenX-redX)*(blueY-redY)-(greenY-redY)*(blueX-redX)) <= 1e-6) {
            return false;
        }
    }
    if (hasLuminance) {
        if (!std::isfinite(minLuminanceNits) || !std::isfinite(maxLuminanceNits)
            || minLuminanceNits < 0.0 || maxLuminanceNits <= 0.0
            || maxLuminanceNits <= minLuminanceNits || maxLuminanceNits > 429496.7295) {
            return false;
        }
    }
    return true;
}

bool ContentLightLevelMetadata::isValid() const
{
    return maxCll >= 0 && maxCll <= 65535 && maxFall >= 0 && maxFall <= 65535
        && (maxCll > 0 || maxFall > 0);
}

bool ColorSignalMetadata::isEmpty() const
{
    return primaries == ColorPrimaries::Unknown
        && transfer == ColorTransfer::Unknown
        && matrix == ColorMatrix::Unknown
        && range == ColorRange::Unknown
        && bitDepth == 0
        && !masteringDisplay.has_value()
        && !contentLightLevel.has_value();
}

ColorSignalKind classifyColorSignal(const ColorSignalMetadata &signal)
{
    if ((signal.primaries != ColorPrimaries::Unknown && signal.primaries != ColorPrimaries::Bt709 && signal.primaries != ColorPrimaries::Bt2020)
        || (signal.transfer != ColorTransfer::Unknown && signal.transfer != ColorTransfer::Bt709 && signal.transfer != ColorTransfer::Srgb && signal.transfer != ColorTransfer::Pq)
        || (signal.matrix != ColorMatrix::Unknown && signal.matrix != ColorMatrix::Bt709 && signal.matrix != ColorMatrix::Bt2020Ncl && signal.matrix != ColorMatrix::Rgb)
        || (signal.range != ColorRange::Unknown && signal.range != ColorRange::Limited && signal.range != ColorRange::Full)
        || signal.bitDepth < 0 || signal.bitDepth > 64
        || (signal.masteringDisplay && !signal.masteringDisplay->isValid())
        || (signal.contentLightLevel && !signal.contentLightLevel->isValid())) {
        return ColorSignalKind::Unsupported;
    }

    if (signal.primaries == ColorPrimaries::Bt2020
        && signal.transfer == ColorTransfer::Pq
        && signal.matrix == ColorMatrix::Bt2020Ncl
        && signal.range == ColorRange::Limited
        && signal.bitDepth == 10) {
        return ColorSignalKind::Hdr10;
    }

    // Any PQ signal that does not satisfy the full HDR10 contract (e.g. Full range,
    // 8-bit, 12-bit, BT.709 primaries, or missing required tags) is unsupported.
    if (signal.transfer == ColorTransfer::Pq)
        return ColorSignalKind::Unsupported;

    // BT.2020 primaries or matrix without PQ (including untagged transfer) cannot be treated
    // as HDR10 or silently collapsed to Rec.709 SDR.
    if (signal.primaries == ColorPrimaries::Bt2020 || signal.matrix == ColorMatrix::Bt2020Ncl)
        return ColorSignalKind::Unsupported;

    // Static HDR metadata without a valid HDR10 signal contract is contradictory/unsupported.
    if (signal.masteringDisplay.has_value() || signal.contentLightLevel.has_value())
        return ColorSignalKind::Unsupported;

    if (signal.transfer == ColorTransfer::Bt709 || signal.transfer == ColorTransfer::Srgb)
        return ColorSignalKind::Sdr;

    return ColorSignalKind::Unspecified;
}

bool isSupportedHdr10(const ColorSignalMetadata &signal)
{
    return classifyColorSignal(signal) == ColorSignalKind::Hdr10;
}

ColorResolutionResult resolveColorSignal(const ColorSignalMetadata &streamSignal,
                                         const ColorSignalMetadata &frameSignal)
{
    ColorResolutionResult result;

    resolveEnumField(streamSignal.primaries, frameSignal.primaries,
                     result.resolved.primaries, ColorConflictField::Primaries, result.conflicts);
    resolveEnumField(streamSignal.transfer, frameSignal.transfer,
                     result.resolved.transfer, ColorConflictField::Transfer, result.conflicts);
    resolveEnumField(streamSignal.matrix, frameSignal.matrix,
                     result.resolved.matrix, ColorConflictField::Matrix, result.conflicts);
    resolveEnumField(streamSignal.range, frameSignal.range,
                     result.resolved.range, ColorConflictField::Range, result.conflicts);

    if (frameSignal.bitDepth != 0) {
        result.resolved.bitDepth = frameSignal.bitDepth;
        if (streamSignal.bitDepth != 0 && streamSignal.bitDepth != frameSignal.bitDepth)
            result.conflicts.append(ColorConflictField::BitDepth);
    } else {
        result.resolved.bitDepth = streamSignal.bitDepth;
    }

    if (frameSignal.masteringDisplay.has_value()) {
        result.resolved.masteringDisplay = frameSignal.masteringDisplay;
        if (streamSignal.masteringDisplay.has_value()
            && *streamSignal.masteringDisplay != *frameSignal.masteringDisplay) {
            result.conflicts.append(ColorConflictField::MasteringDisplay);
        }
    } else {
        result.resolved.masteringDisplay = streamSignal.masteringDisplay;
    }

    if (frameSignal.contentLightLevel.has_value()) {
        result.resolved.contentLightLevel = frameSignal.contentLightLevel;
        if (streamSignal.contentLightLevel.has_value()
            && *streamSignal.contentLightLevel != *frameSignal.contentLightLevel) {
            result.conflicts.append(ColorConflictField::ContentLightLevel);
        }
    } else {
        result.resolved.contentLightLevel = streamSignal.contentLightLevel;
    }

    return result;
}

QString colorPrimariesToString(ColorPrimaries value)
{
    switch (value) {
    case ColorPrimaries::Bt709:
        return QStringLiteral("bt709");
    case ColorPrimaries::Bt2020:
        return QStringLiteral("bt2020");
    case ColorPrimaries::Unsupported:
        return QStringLiteral("unsupported");
    case ColorPrimaries::Unknown:
        return QStringLiteral("unknown");
    default:
        return QStringLiteral("unsupported");
    }
}

ColorPrimaries colorPrimariesFromString(const QString &value)
{
    if (value.isEmpty() || value == QLatin1String("unknown"))
        return ColorPrimaries::Unknown;
    if (value == QLatin1String("bt709"))
        return ColorPrimaries::Bt709;
    if (value == QLatin1String("bt2020"))
        return ColorPrimaries::Bt2020;
    return ColorPrimaries::Unsupported;
}

QString colorTransferToString(ColorTransfer value)
{
    switch (value) {
    case ColorTransfer::Bt709:
        return QStringLiteral("bt709");
    case ColorTransfer::Srgb:
        return QStringLiteral("srgb");
    case ColorTransfer::Pq:
        return QStringLiteral("pq");
    case ColorTransfer::Unsupported:
        return QStringLiteral("unsupported");
    case ColorTransfer::Unknown:
        return QStringLiteral("unknown");
    default:
        return QStringLiteral("unsupported");
    }
}

ColorTransfer colorTransferFromString(const QString &value)
{
    if (value.isEmpty() || value == QLatin1String("unknown"))
        return ColorTransfer::Unknown;
    if (value == QLatin1String("bt709"))
        return ColorTransfer::Bt709;
    if (value == QLatin1String("srgb"))
        return ColorTransfer::Srgb;
    if (value == QLatin1String("pq"))
        return ColorTransfer::Pq;
    return ColorTransfer::Unsupported;
}

QString colorMatrixToString(ColorMatrix value)
{
    switch (value) {
    case ColorMatrix::Bt709:
        return QStringLiteral("bt709");
    case ColorMatrix::Bt2020Ncl:
        return QStringLiteral("bt2020_ncl");
    case ColorMatrix::Rgb:
        return QStringLiteral("rgb");
    case ColorMatrix::Unsupported:
        return QStringLiteral("unsupported");
    case ColorMatrix::Unknown:
        return QStringLiteral("unknown");
    default:
        return QStringLiteral("unsupported");
    }
}

ColorMatrix colorMatrixFromString(const QString &value)
{
    if (value.isEmpty() || value == QLatin1String("unknown"))
        return ColorMatrix::Unknown;
    if (value == QLatin1String("bt709"))
        return ColorMatrix::Bt709;
    if (value == QLatin1String("bt2020_ncl"))
        return ColorMatrix::Bt2020Ncl;
    if (value == QLatin1String("rgb"))
        return ColorMatrix::Rgb;
    return ColorMatrix::Unsupported;
}

QString colorRangeToString(ColorRange value)
{
    switch (value) {
    case ColorRange::Limited:
        return QStringLiteral("limited");
    case ColorRange::Full:
        return QStringLiteral("full");
    case ColorRange::Unsupported:
        return QStringLiteral("unsupported");
    case ColorRange::Unknown:
        return QStringLiteral("unknown");
    default:
        return QStringLiteral("unsupported");
    }
}

ColorRange colorRangeFromString(const QString &value)
{
    if (value.isEmpty() || value == QLatin1String("unknown"))
        return ColorRange::Unknown;
    if (value == QLatin1String("limited"))
        return ColorRange::Limited;
    if (value == QLatin1String("full"))
        return ColorRange::Full;
    return ColorRange::Unsupported;
}

QString colorConflictFieldToString(ColorConflictField field)
{
    switch (field) {
    case ColorConflictField::Primaries:
        return QStringLiteral("primaries");
    case ColorConflictField::Transfer:
        return QStringLiteral("transfer");
    case ColorConflictField::Matrix:
        return QStringLiteral("matrix");
    case ColorConflictField::Range:
        return QStringLiteral("range");
    case ColorConflictField::BitDepth:
        return QStringLiteral("bitDepth");
    case ColorConflictField::MasteringDisplay:
        return QStringLiteral("masteringDisplay");
    case ColorConflictField::ContentLightLevel:
        return QStringLiteral("contentLightLevel");
    }
    return QStringLiteral("unknown");
}

QJsonObject colorSignalToJson(const ColorSignalMetadata &signal)
{
    QJsonObject o;
    if (signal.primaries != ColorPrimaries::Unknown)
        o.insert(QStringLiteral("primaries"), colorPrimariesToString(signal.primaries));
    if (signal.transfer != ColorTransfer::Unknown)
        o.insert(QStringLiteral("transfer"), colorTransferToString(signal.transfer));
    if (signal.matrix != ColorMatrix::Unknown)
        o.insert(QStringLiteral("matrix"), colorMatrixToString(signal.matrix));
    if (signal.range != ColorRange::Unknown)
        o.insert(QStringLiteral("range"), colorRangeToString(signal.range));
    if (signal.bitDepth != 0)
        o.insert(QStringLiteral("bitDepth"), signal.bitDepth);
    if ((signal.masteringDisplay && !signal.masteringDisplay->isValid())
        || (signal.contentLightLevel && !signal.contentLightLevel->isValid()))
        o.insert(QStringLiteral("invalidStaticMetadata"), true);
    if (signal.masteringDisplay && signal.masteringDisplay->isValid())
        o.insert(QStringLiteral("masteringDisplay"), masteringDisplayToJson(*signal.masteringDisplay));
    if (signal.contentLightLevel && signal.contentLightLevel->isValid()) {
        o.insert(QStringLiteral("contentLightLevel"),
                 QJsonObject{
                     {QStringLiteral("maxCll"), signal.contentLightLevel->maxCll},
                     {QStringLiteral("maxFall"), signal.contentLightLevel->maxFall},
                 });
    }
    return o;
}

ColorSignalMetadata colorSignalFromJson(const QJsonObject &object)
{
    ColorSignalMetadata signal;
    if (object.isEmpty())
        return signal;

    const auto readEnum = [&object](const QLatin1String &key, auto fromStr, auto unknownVal,
                                    auto unsupportedVal) {
        if (!object.contains(key))
            return unknownVal;
        const QJsonValue v = object.value(key);
        if (!v.isString())
            return unsupportedVal;
        return fromStr(v.toString());
    };

    signal.primaries = readEnum(QLatin1String("primaries"), colorPrimariesFromString,
                                ColorPrimaries::Unknown, ColorPrimaries::Unsupported);
    signal.transfer = readEnum(QLatin1String("transfer"), colorTransferFromString,
                               ColorTransfer::Unknown, ColorTransfer::Unsupported);
    signal.matrix = readEnum(QLatin1String("matrix"), colorMatrixFromString,
                             ColorMatrix::Unknown, ColorMatrix::Unsupported);
    signal.range = readEnum(QLatin1String("range"), colorRangeFromString,
                            ColorRange::Unknown, ColorRange::Unsupported);

    if (object.contains(QStringLiteral("bitDepth"))) {
        signal.bitDepth = -1;
        const QJsonValue depthVal = object.value(QStringLiteral("bitDepth"));
        if (depthVal.isDouble()) {
            const double d = depthVal.toDouble(0.0);
            if (std::isfinite(d) && d > 0.0 && std::floor(d) == d && d <= 64.0)
                signal.bitDepth = static_cast<int>(d);
        }
    }

    if (object.contains(QStringLiteral("masteringDisplay"))
        && object.value(QStringLiteral("masteringDisplay")).isObject()) {
        signal.masteringDisplay =
            masteringDisplayFromJson(object.value(QStringLiteral("masteringDisplay")).toObject());
    }

    if (object.contains(QStringLiteral("contentLightLevel"))
        && object.value(QStringLiteral("contentLightLevel")).isObject()) {
        const QJsonObject cllObj = object.value(QStringLiteral("contentLightLevel")).toObject();
        const QJsonValue maxCllVal = cllObj.value(QStringLiteral("maxCll"));
        const QJsonValue maxFallVal = cllObj.value(QStringLiteral("maxFall"));
        if (maxCllVal.isDouble() && maxFallVal.isDouble()) {
            const double maxCllD = maxCllVal.toDouble(-1.0);
            const double maxFallD = maxFallVal.toDouble(-1.0);
            if (std::isfinite(maxCllD) && std::isfinite(maxFallD)
                && maxCllD >= 0.0 && maxFallD >= 0.0
                && maxCllD <= 65535.0 && maxFallD <= 65535.0
                && std::floor(maxCllD) == maxCllD && std::floor(maxFallD) == maxFallD) {
                ContentLightLevelMetadata cll{qRound(maxCllD), qRound(maxFallD)};
                if (cll.isValid())
                    signal.contentLightLevel = cll;
            }
        }
    }

    // Invalid explicit JSON metadata must not disappear into an apparently valid HDR signal.
    if (object.contains(QStringLiteral("invalidStaticMetadata"))
        || (object.contains(QStringLiteral("masteringDisplay")) && !signal.masteringDisplay)
        || (object.contains(QStringLiteral("contentLightLevel")) && !signal.contentLightLevel))
        signal.transfer = ColorTransfer::Unsupported;
    return signal;
}

} // namespace drift
