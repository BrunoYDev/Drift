#include "core/color/ProjectColorConfig.h"

#include <QJsonValue>
#include <QCoreApplication>

#include <cmath>

namespace drift {

bool ProjectColorSettings::isDefaultSdr() const
{
    return mode == ProjectColorMode::SdrRec709
        && sdrWhiteNits == kProjectDefaultSdrWhiteNits;
}

bool ProjectColorSettings::isValid() const
{
    if (mode != ProjectColorMode::SdrRec709 && mode != ProjectColorMode::Hdr10Pq)
        return false;
    if (!std::isfinite(sdrWhiteNits) || sdrWhiteNits <= 0.0 || sdrWhiteNits > kProjectMaxWhiteNits)
        return false;
    if (mode == ProjectColorMode::SdrRec709 && !isDefaultSdr())
        return false;
    return true;
}

QString projectColorModeToString(ProjectColorMode mode)
{
    switch (mode) {
    case ProjectColorMode::Hdr10Pq:
        return QStringLiteral("hdr10_pq");
    case ProjectColorMode::SdrRec709:
        return QStringLiteral("sdr_rec709");
    default:
        return QStringLiteral("unsupported");
    }
}

std::optional<ProjectColorMode> projectColorModeFromString(const QString &value)
{
    if (value == QLatin1String("sdr_rec709"))
        return ProjectColorMode::SdrRec709;
    if (value == QLatin1String("hdr10_pq"))
        return ProjectColorMode::Hdr10Pq;
    return std::nullopt;
}

std::optional<ProjectColorSettings> parseProjectColorSettings(const QJsonObject &object,
                                                              QString *errorOut)
{
    const auto fail = [errorOut](const QString &message) {
        if (errorOut)
            *errorOut = message;
        return std::nullopt;
    };

    ProjectColorSettings settings;
    if (object.contains(QStringLiteral("colorMode"))) {
        const QJsonValue modeVal = object.value(QStringLiteral("colorMode"));
        if (!modeVal.isString())
            return fail(QCoreApplication::translate("Project", "Malformed project colorMode."));
        const std::optional<ProjectColorMode> parsed = projectColorModeFromString(modeVal.toString());
        if (!parsed)
            return fail(QCoreApplication::translate("Project", "Unsupported project colorMode: %1").arg(modeVal.toString()));
        settings.mode = *parsed;
    }

    if (object.contains(QStringLiteral("sdrWhiteNits"))) {
        const QJsonValue whiteVal = object.value(QStringLiteral("sdrWhiteNits"));
        if (!whiteVal.isDouble())
            return fail(QCoreApplication::translate("Project", "Malformed project sdrWhiteNits."));
        const double white = whiteVal.toDouble();
        if (!std::isfinite(white) || white <= 0.0 || white > kProjectMaxWhiteNits)
            return fail(QCoreApplication::translate("Project", "Invalid project sdrWhiteNits."));
        settings.sdrWhiteNits = white;
    }

    if (!settings.isValid())
        return fail(QCoreApplication::translate("Project", "Unsupported project color settings combination."));

    return settings;
}

void writeProjectColorSettings(QJsonObject &object, const ProjectColorSettings &settings)
{
    if (settings.isDefaultSdr())
        return;
    object.insert(QStringLiteral("colorMode"), projectColorModeToString(settings.mode));
    object.insert(QStringLiteral("sdrWhiteNits"), settings.sdrWhiteNits);
}

} // namespace drift
