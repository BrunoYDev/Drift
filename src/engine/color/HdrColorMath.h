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
struct Ycbcr10
{
    int y = 64;
    int cb = 512;
    int cr = 512;

    bool operator==(const Ycbcr10 &) const = default;
};

// Explicit 10-bit narrow-range quantization policy (ITU-R BT.2100 Table 9).
// Out-of-domain or non-finite inputs are never silently clamped.
enum class LimitedQuantizePolicy {
    // Reject normalized values outside nominal narrow range:
    // Y in [0, 1] (codes 64..940) and Cb/Cr in [-0.5, 0.5] (codes 64..960).
    RejectOutsideNominal,
    // Preserve footroom/headroom while rejecting non-finite values or codes outside [0, 1023].
    RejectOutsideCodeRange,
    // Reject non-finite values; explicitly clip finite values to nominal 64..940 / 64..960.
    ClipToNominal,
    // Reject non-finite values; explicitly clip finite values to 10-bit 0..1023.
    ClipToCodeRange,
};

enum class SdrTransfer {
    // ITU-R BT.1886 reference EOTF with black level 0 (pure gamma 2.4) for SDR Rec.709 video.
    Bt1886,
    // IEC 61966-2-1 piecewise sRGB EOTF for graphics/UI/sRGB-tagged media.
    Srgb,
};

inline constexpr double kPqPeakNits = 10000.0;
// ITU-R BT.2408 diffuse reference white in cd/m² (nits).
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

// ITU-R BT.1886 (ideal reference display, Lb = 0, Lw = 1): L = V^2.4.
inline std::optional<double> bt1886ToLinear(double signal)
{
    if (!std::isfinite(signal) || signal < 0.0 || signal > 1.0)
        return std::nullopt;
    return signal == 0.0 ? 0.0 : std::pow(signal, 2.4);
}

inline std::optional<double> linearToBt1886(double linear)
{
    if (!std::isfinite(linear) || linear < 0.0 || linear > 1.0)
        return std::nullopt;
    return linear == 0.0 ? 0.0 : std::pow(linear, 1.0 / 2.4);
}

// IEC 61966-2-1 sRGB EOTF and inverse OETF.
inline std::optional<double> srgbToLinear(double signal)
{
    if (!std::isfinite(signal) || signal < 0.0 || signal > 1.0)
        return std::nullopt;
    return signal <= 0.04045 ? signal / 12.92 : std::pow((signal + 0.055) / 1.055, 2.4);
}

inline std::optional<double> linearToSrgb(double linear)
{
    if (!std::isfinite(linear) || linear < 0.0 || linear > 1.0)
        return std::nullopt;
    return linear <= 0.0031308 ? 12.92 * linear : 1.055 * std::pow(linear, 1.0 / 2.4) - 0.055;
}

inline std::optional<double> sdrSignalToLinear(double signal, SdrTransfer transfer)
{
    switch (transfer) {
    case SdrTransfer::Bt1886: return bt1886ToLinear(signal);
    case SdrTransfer::Srgb: return srgbToLinear(signal);
    }
    return std::nullopt;
}

inline std::optional<double> linearToSdrSignal(double linear, SdrTransfer transfer)
{
    switch (transfer) {
    case SdrTransfer::Bt1886: return linearToBt1886(linear);
    case SdrTransfer::Srgb: return linearToSrgb(linear);
    }
    return std::nullopt;
}

inline std::optional<double> sdrLinearToNits(double linear, double sdrWhiteNits = kDefaultSdrWhiteNits)
{
    if (!std::isfinite(linear) || linear < 0.0 || linear > 1.0
        || !std::isfinite(sdrWhiteNits) || sdrWhiteNits <= 0.0 || sdrWhiteNits > kPqPeakNits) {
        return std::nullopt;
    }
    return linear * sdrWhiteNits;
}

inline std::optional<double> nitsToSdrLinear(double nits, double sdrWhiteNits = kDefaultSdrWhiteNits)
{
    if (!std::isfinite(nits) || nits < 0.0 || !std::isfinite(sdrWhiteNits)
        || sdrWhiteNits <= 0.0 || sdrWhiteNits > kPqPeakNits || nits > sdrWhiteNits) {
        return std::nullopt;
    }
    return nits / sdrWhiteNits;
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

inline std::optional<Ycbcr> tryDecodeLimited10(int y, int cb, int cr)
{
    if (y < 0 || y > 1023 || cb < 0 || cb > 1023 || cr < 0 || cr > 1023)
        return std::nullopt;
    return decodeLimited10(y, cb, cr);
}

inline std::optional<Ycbcr10> encodeLimited10(
    Ycbcr v, LimitedQuantizePolicy policy = LimitedQuantizePolicy::RejectOutsideNominal)
{
    if (!std::isfinite(v.y) || !std::isfinite(v.cb) || !std::isfinite(v.cr))
        return std::nullopt;

    constexpr double kTol = 1e-12;
    switch (policy) {
    case LimitedQuantizePolicy::RejectOutsideNominal:
        if (v.y < -kTol || v.y > 1.0 + kTol
            || v.cb < -0.5 - kTol || v.cb > 0.5 + kTol
            || v.cr < -0.5 - kTol || v.cr > 0.5 + kTol) {
            return std::nullopt;
        }
        return Ycbcr10{
            std::clamp(static_cast<int>(std::lround(v.y * 876.0 + 64.0)), 64, 940),
            std::clamp(static_cast<int>(std::lround(v.cb * 896.0 + 512.0)), 64, 960),
            std::clamp(static_cast<int>(std::lround(v.cr * 896.0 + 512.0)), 64, 960),
        };
    case LimitedQuantizePolicy::RejectOutsideCodeRange: {
        // Bound before lround to avoid signed overflow on extreme finite doubles.
        if (v.y < -1.0 || v.y > 2.0 || v.cb < -1.0 || v.cb > 1.0 || v.cr < -1.0 || v.cr > 1.0)
            return std::nullopt;
        const long yi = std::lround(v.y * 876.0 + 64.0);
        const long cbi = std::lround(v.cb * 896.0 + 512.0);
        const long cri = std::lround(v.cr * 896.0 + 512.0);
        if (yi < 0 || yi > 1023 || cbi < 0 || cbi > 1023 || cri < 0 || cri > 1023)
            return std::nullopt;
        return Ycbcr10{static_cast<int>(yi), static_cast<int>(cbi), static_cast<int>(cri)};
    }
    case LimitedQuantizePolicy::ClipToNominal: {
        const double y = std::clamp(v.y, 0.0, 1.0);
        const double cb = std::clamp(v.cb, -0.5, 0.5);
        const double cr = std::clamp(v.cr, -0.5, 0.5);
        return Ycbcr10{
            std::clamp(static_cast<int>(std::lround(y * 876.0 + 64.0)), 64, 940),
            std::clamp(static_cast<int>(std::lround(cb * 896.0 + 512.0)), 64, 960),
            std::clamp(static_cast<int>(std::lround(cr * 896.0 + 512.0)), 64, 960),
        };
    }
    case LimitedQuantizePolicy::ClipToCodeRange: {
        const double y = std::clamp(v.y, -64.0 / 876.0, 959.0 / 876.0);
        const double cb = std::clamp(v.cb, -512.0 / 896.0, 511.0 / 896.0);
        const double cr = std::clamp(v.cr, -512.0 / 896.0, 511.0 / 896.0);
        return Ycbcr10{
            std::clamp(static_cast<int>(std::lround(y * 876.0 + 64.0)), 0, 1023),
            std::clamp(static_cast<int>(std::lround(cb * 896.0 + 512.0)), 0, 1023),
            std::clamp(static_cast<int>(std::lround(cr * 896.0 + 512.0)), 0, 1023),
        };
    }
    }
    return std::nullopt;
}

// Linear Rec.709 -> linear Rec.2020, D65, derived from the standard primaries.
// Same units on input and output (relative or absolute); no transfer or clamp.
inline Rgb linear709To2020(Rgb v)
{
    return {0.6274038959346991 * v.r + 0.3292830383778838 * v.g + 0.0433130656874172 * v.b,
            0.0690972893582320 * v.r + 0.9195403950754587 * v.g + 0.0113623155663092 * v.b,
            0.0163914388751502 * v.r + 0.0880133078772258 * v.g + 0.8955952532476240 * v.b};
}

// Linear Rec.2020 -> linear Rec.709, D65 (ITU-R BT.2087-0).
// Preserves out-of-Rec.709-gamut excursions (negative values); never silently clamps.
inline Rgb linear2020To709(Rgb v)
{
    return {1.6604910021084338 * v.r - 0.5876411387885497 * v.g - 0.0728498633198848 * v.b,
            -0.1245504745215906 * v.r + 1.1328998971259603 * v.g - 0.0083494226043695 * v.b,
            -0.0181507633549052 * v.r - 0.1005788980080074 * v.g + 1.1187296613629125 * v.b};
}

// Single-step SDR (nonlinear Rec.709/BT.1886 or sRGB) -> linear Rec.2020 in cd/m² (nits).
// Applies the selected SDR EOTF once (no double EOTF) and maps SDR white to sdrWhiteNits.
inline std::optional<Rgb> sdr709ToLinear2020Nits(
    Rgb sdrSignal, SdrTransfer transfer, double sdrWhiteNits = kDefaultSdrWhiteNits)
{
    const auto lr = sdrSignalToLinear(sdrSignal.r, transfer);
    const auto lg = sdrSignalToLinear(sdrSignal.g, transfer);
    const auto lb = sdrSignalToLinear(sdrSignal.b, transfer);
    if (!lr || !lg || !lb)
        return std::nullopt;
    const auto nr = sdrLinearToNits(*lr, sdrWhiteNits);
    const auto ng = sdrLinearToNits(*lg, sdrWhiteNits);
    const auto nb = sdrLinearToNits(*lb, sdrWhiteNits);
    if (!nr || !ng || !nb)
        return std::nullopt;
    return linear709To2020({*nr, *ng, *nb});
}

inline std::optional<Rgb> pqNitsToRgbPrime(Rgb nits)
{
    const auto r = nitsToPq(nits.r);
    const auto g = nitsToPq(nits.g);
    const auto b = nitsToPq(nits.b);
    if (!r || !g || !b)
        return std::nullopt;
    return Rgb{*r, *g, *b};
}

inline std::optional<Rgb> rgbPrimeToPqNits(Rgb rgbPrime)
{
    const auto r = pqToNits(rgbPrime.r);
    const auto g = pqToNits(rgbPrime.g);
    const auto b = pqToNits(rgbPrime.b);
    if (!r || !g || !b)
        return std::nullopt;
    return Rgb{*r, *g, *b};
}

inline std::optional<Ycbcr10> pqNitsToLimited10(
    Rgb nits, LimitedQuantizePolicy policy = LimitedQuantizePolicy::RejectOutsideNominal)
{
    const auto prime = pqNitsToRgbPrime(nits);
    if (!prime)
        return std::nullopt;
    return encodeLimited10(rgbPrimeToYcbcr(*prime), policy);
}

// Decodes 10-bit narrow-range Y'CbCr to nonlinear R'G'B', preserving matrix excursions.
inline std::optional<Rgb> limited10ToRgbPrime(int y, int cb, int cr)
{
    const auto ycbcr = tryDecodeLimited10(y, cb, cr);
    if (!ycbcr)
        return std::nullopt;
    return ycbcrToRgbPrime(*ycbcr);
}

// Temporary deterministic SDR preview tone mapping (E2 preview-only, never used on export or
// source working frames). Converts linear Rec.2020 absolute luminance in cd/m^2 (nits) to
// sRGB-encoded Rec.709 [0, 1] via:
//   1. Max-RGB hue-preserving tone curve anchored to sdrWhiteNits (linear below k = 0.5,
//      smooth C1 soft-knee compression above k: k + (1 - k) * (x - k) / ((1 - k) + (x - k))).
//   2. Linear Rec.2020 -> linear Rec.709 (ITU-R BT.2087-0).
//   3. Luminance-preserving gamut compression for negative Rec.709 excursions, then [0, 1] clamp.
//   4. IEC 61966-2-1 sRGB OETF.
inline std::optional<Rgb> hdrPreviewToneMapToSdr(
    Rgb linear2020Nits, double sdrWhiteNits = kDefaultSdrWhiteNits)
{
    if (!std::isfinite(linear2020Nits.r) || !std::isfinite(linear2020Nits.g)
        || !std::isfinite(linear2020Nits.b) || !std::isfinite(sdrWhiteNits)
        || sdrWhiteNits <= 0.0 || sdrWhiteNits > kPqPeakNits) {
        return std::nullopt;
    }
    if (linear2020Nits.r < 0.0 || linear2020Nits.g < 0.0 || linear2020Nits.b < 0.0
        || linear2020Nits.r > kPqPeakNits || linear2020Nits.g > kPqPeakNits
        || linear2020Nits.b > kPqPeakNits) {
        return std::nullopt;
    }

    const double peak = std::max({linear2020Nits.r, linear2020Nits.g, linear2020Nits.b});
    if (peak <= 0.0)
        return Rgb{0.0, 0.0, 0.0};

    constexpr double kKnee = 0.5;
    const double x = peak / sdrWhiteNits;
    const double xToned = (x <= kKnee)
        ? x
        : (kKnee + (1.0 - kKnee) * (x - kKnee) / ((1.0 - kKnee) + (x - kKnee)));
    const double scale = xToned / peak;

    const Rgb toned2020{
        linear2020Nits.r * scale,
        linear2020Nits.g * scale,
        linear2020Nits.b * scale,
    };

    Rgb rgb709 = linear2020To709(toned2020);
    const double lum = std::clamp(0.2126 * rgb709.r + 0.7152 * rgb709.g + 0.0722 * rgb709.b,
                                  0.0, 1.0);
    const double minComp = std::min({rgb709.r, rgb709.g, rgb709.b});
    if (minComp < 0.0) {
        const double t = lum / std::max(lum - minComp, 1e-12);
        rgb709.r = lum + (rgb709.r - lum) * t;
        rgb709.g = lum + (rgb709.g - lum) * t;
        rgb709.b = lum + (rgb709.b - lum) * t;
    }

    rgb709.r = std::clamp(rgb709.r, 0.0, 1.0);
    rgb709.g = std::clamp(rgb709.g, 0.0, 1.0);
    rgb709.b = std::clamp(rgb709.b, 0.0, 1.0);

    const auto sr = linearToSrgb(rgb709.r);
    const auto sg = linearToSrgb(rgb709.g);
    const auto sb = linearToSrgb(rgb709.b);
    if (!sr || !sg || !sb)
        return std::nullopt;
    return Rgb{*sr, *sg, *sb};
}

} // namespace drift::hdr
