#pragma once

#include <algorithm>
#include <cmath>
#include <optional>

namespace drift::hdr {

// Reference math for HDR10. RGB linear components are absolute luminance in
// cd/m² (nits), not normalized to the SDR white or the display peak. These
// functions are not wired into the legacy SDR decoder/compositor/exporter.
struct Rgb
{
    double r, g, b;
};
struct Ycbcr
{
    double y, cb, cr;
};

inline constexpr double kPqPeakNits = 10000.0;
inline constexpr double kDefaultSdrWhiteNits = 203.0;
inline constexpr double kM1 = 2610.0 / 16384.0;
inline constexpr double kM2 = 2523.0 / 32.0;
inline constexpr double kC1 = 3424.0 / 4096.0;
inline constexpr double kC2 = 2413.0 / 128.0;
inline constexpr double kC3 = 2392.0 / 128.0;

// SMPTE ST 2084. Reject out-of-domain input rather than hiding clipping or
// double application of a transfer function. Zero is explicitly black.
inline std::optional<double> pqToNits(double signal)
{
    if (!std::isfinite(signal) || signal < 0.0 || signal > 1.0)
        return std::nullopt;
    const double p = std::pow(signal, 1.0 / kM2);
    return kPqPeakNits * std::pow(std::max(p - kC1, 0.0) / (kC2 - kC3 * p), 1.0 / kM1);
}

inline std::optional<double> nitsToPq(double nits)
{
    if (!std::isfinite(nits) || nits < 0.0 || nits > kPqPeakNits)
        return std::nullopt;
    const double p = std::pow(nits / kPqPeakNits, kM1);
    return std::pow((kC1 + kC2 * p) / (1.0 + kC3 * p), kM2);
}

// BT.2020 non-constant luminance matrix operates on NONLINEAR R'G'B'.
// Keep excursions intact here; gamut mapping is an explicit later operation.
inline constexpr double kKr = 0.2627;
inline constexpr double kKb = 0.0593;
inline constexpr double kKg = 1.0 - kKr - kKb;

inline Ycbcr rgbPrimeToYcbcr(Rgb rgb)
{
    const double y = kKr * rgb.r + kKg * rgb.g + kKb * rgb.b;
    return {y, (rgb.b - y) / (2.0 * (1.0 - kKb)), (rgb.r - y) / (2.0 * (1.0 - kKr))};
}

inline Rgb ycbcrToRgbPrime(Ycbcr v)
{
    const double r = v.y + 2.0 * (1.0 - kKr) * v.cr;
    const double b = v.y + 2.0 * (1.0 - kKb) * v.cb;
    return {r, (v.y - kKr * r - kKb * b) / kKg, b};
}

// 10-bit narrow range: luma 64..940, chroma 64..960 with neutral 512.
// Storage packing (e.g. P010 high bits) is deliberately not part of the math.
// Footroom/headroom are preserved, never silently clamped at decode.
inline Ycbcr decodeLimited10(int y, int cb, int cr)
{
    return {(y - 64) / 876.0, (cb - 512) / 896.0, (cr - 512) / 896.0};
}

// Linear Rec.709 -> linear Rec.2020, D65, derived from the standard primaries.
// Same units on input and output (relative or absolute); no transfer or clamp.
inline Rgb linear709To2020(Rgb v)
{
    return {0.627403896 * v.r + 0.329283038 * v.g + 0.043313066 * v.b,
            0.069097289 * v.r + 0.919540395 * v.g + 0.011362316 * v.b,
            0.016391439 * v.r + 0.088013308 * v.g + 0.895595253 * v.b};
}

} // namespace drift::hdr
