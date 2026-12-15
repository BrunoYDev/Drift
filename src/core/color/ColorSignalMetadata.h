#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>

#include <optional>

namespace drift {

// Typed video color signal metadata (CICP / ITU-T H.273 subset).
// Unknown = tag absent/unspecified; Unsupported = explicitly tagged outside
// the supported SDR (BT.709 / sRGB) and HDR10 (PQ BT.2020 NCL limited 10-bit) contract.
enum class ColorPrimaries {
    Unknown,
    Bt709,
    Bt2020,
    Unsupported,
};

enum class ColorTransfer {
    Unknown,
    Bt709,
    Srgb,
    Pq,
    Unsupported,
};

enum class ColorMatrix {
    Unknown,
    Bt709,
    Bt2020Ncl,
    Rgb,
    Unsupported,
};

enum class ColorRange {
    Unknown,
    Limited,
    Full,
    Unsupported,
};

// SMPTE ST 2086 mastering display color volume metadata.
// Only populated when explicitly present on a stream or frame; never invented.
struct MasteringDisplayMetadata
{
    double redX = 0.0;
    double redY = 0.0;
    double greenX = 0.0;
    double greenY = 0.0;
    double blueX = 0.0;
    double blueY = 0.0;
    double whiteX = 0.0;
    double whiteY = 0.0;
    bool hasPrimaries = false;

    double minLuminanceNits = 0.0;
    double maxLuminanceNits = 0.0;
    bool hasLuminance = false;

    bool isValid() const;
    bool operator==(const MasteringDisplayMetadata &) const = default;
};

// CTA-861.3 content light level metadata (cd/m^2).
// Only populated when explicitly present on a stream or frame; never invented.
struct ContentLightLevelMetadata
{
    int maxCll = 0;
    int maxFall = 0;

    bool isValid() const;
    bool operator==(const ContentLightLevelMetadata &) const = default;
};

struct ColorSignalMetadata
{
    ColorPrimaries primaries = ColorPrimaries::Unknown;
    ColorTransfer transfer = ColorTransfer::Unknown;
    ColorMatrix matrix = ColorMatrix::Unknown;
    ColorRange range = ColorRange::Unknown;
    int bitDepth = 0; // Luma bit depth; 0 = unknown, -1 = invalid/unverified surface. Never implies HDR by itself.

    std::optional<MasteringDisplayMetadata> masteringDisplay;
    std::optional<ContentLightLevelMetadata> contentLightLevel;

    bool isEmpty() const;
    bool operator==(const ColorSignalMetadata &) const = default;
};

enum class ColorSignalKind {
    Unspecified,
    Sdr,
    Hdr10,
    Unsupported,
};

enum class ColorConflictField {
    Primaries,
    Transfer,
    Matrix,
    Range,
    BitDepth,
    MasteringDisplay,
    ContentLightLevel,
};

struct ColorResolutionResult
{
    ColorSignalMetadata resolved;
    QList<ColorConflictField> conflicts;

    bool hasConflicts() const { return !conflicts.isEmpty(); }
};

// Classifies a signal strictly under the E1 contract:
// - Hdr10 requires PQ + BT.2020 primaries + BT.2020 NCL matrix + Limited range + 10-bit depth.
// - Missing tags never invent HDR (e.g. 10-bit depth alone stays Unspecified).
// - Explicit non-contract tags (e.g. HLG, BT.2020 CL, PQ with Full range or 8-bit) yield Unsupported.
ColorSignalKind classifyColorSignal(const ColorSignalMetadata &signal);
bool isSupportedHdr10(const ColorSignalMetadata &signal);

// Resolves stream-level and frame-level metadata:
// - Explicit frame tags override stream tags per field.
// - Missing frame tags fall back to stream tags.
// - Explicit disagreements between stream and frame tags are recorded in conflicts.
ColorResolutionResult resolveColorSignal(const ColorSignalMetadata &streamSignal,
                                         const ColorSignalMetadata &frameSignal);

QString colorPrimariesToString(ColorPrimaries value);
ColorPrimaries colorPrimariesFromString(const QString &value);

QString colorTransferToString(ColorTransfer value);
ColorTransfer colorTransferFromString(const QString &value);

QString colorMatrixToString(ColorMatrix value);
ColorMatrix colorMatrixFromString(const QString &value);

QString colorRangeToString(ColorRange value);
ColorRange colorRangeFromString(const QString &value);

QString colorConflictFieldToString(ColorConflictField field);

QJsonObject colorSignalToJson(const ColorSignalMetadata &signal);
ColorSignalMetadata colorSignalFromJson(const QJsonObject &object);

} // namespace drift
