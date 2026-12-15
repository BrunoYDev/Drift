#pragma once

#include <QJsonObject>
#include <QString>

#include <optional>

namespace drift {

inline constexpr double kProjectDefaultSdrWhiteNits = 203.0;
inline constexpr double kProjectMaxWhiteNits = 10000.0;

// Project-level color working/output mode.
// Default is SdrRec709 so existing v32 projects preserve legacy behavior and byte compatibility.
enum class ProjectColorMode {
    SdrRec709,
    Hdr10Pq,
};

struct ProjectColorSettings
{
    ProjectColorMode mode = ProjectColorMode::SdrRec709;
    // ITU-R BT.2408 diffuse SDR white level when SDR content is mapped into HDR10.
    double sdrWhiteNits = kProjectDefaultSdrWhiteNits;

    bool isHdr() const { return mode == ProjectColorMode::Hdr10Pq; }
    bool isDefaultSdr() const;
    bool isValid() const;

    bool operator==(const ProjectColorSettings &) const = default;
};

QString projectColorModeToString(ProjectColorMode mode);
std::optional<ProjectColorMode> projectColorModeFromString(const QString &value);

// Parses and validates "colorMode" and "sdrWhiteNits" from a project root JSON object.
// Absent fields resolve to default SdrRec709 (203 nits). Malformed types, unknown modes,
// or out-of-domain white levels return std::nullopt and populate errorOut.
std::optional<ProjectColorSettings> parseProjectColorSettings(const QJsonObject &object,
                                                              QString *errorOut = nullptr);

// Writes "colorMode" and "sdrWhiteNits" onto root only when non-default (HDR10), keeping
// default SDR projects byte-identical to format version 32.
void writeProjectColorSettings(QJsonObject &object, const ProjectColorSettings &settings);

} // namespace drift
