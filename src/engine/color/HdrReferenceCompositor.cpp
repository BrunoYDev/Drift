#include "engine/color/HdrReferenceCompositor.h"

#include <QtMath>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace drift::hdr {
namespace {

struct PremulPixel
{
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
    double a = 0.0;
};

PremulPixel readPremul(const LinearRec2020Frame &frame, int x, int y)
{
    const int cx = std::clamp(x, 0, frame.width - 1);
    const int cy = std::clamp(y, 0, frame.height - 1);
    const size_t idx = (size_t(cy) * size_t(frame.width) + size_t(cx)) * 4u;
    const double a = std::clamp(double(frame.rgbaNits[idx + 3u]), 0.0, 1.0);
    return {
        double(frame.rgbaNits[idx + 0u]) * a,
        double(frame.rgbaNits[idx + 1u]) * a,
        double(frame.rgbaNits[idx + 2u]) * a,
        a,
    };
}

PremulPixel samplePremulBilinear(const LinearRec2020Frame &frame, double u, double v)
{
    const double sx = u * double(frame.width) - 0.5;
    const double sy = v * double(frame.height) - 0.5;
    const double cx = std::clamp(sx, 0.0, double(frame.width - 1));
    const double cy = std::clamp(sy, 0.0, double(frame.height - 1));
    const int x0 = static_cast<int>(std::floor(cx));
    const int y0 = static_cast<int>(std::floor(cy));
    const int x1 = std::min(x0 + 1, frame.width - 1);
    const int y1 = std::min(y0 + 1, frame.height - 1);
    const double fx = cx - x0;
    const double fy = cy - y0;

    const PremulPixel p00 = readPremul(frame, x0, y0);
    const PremulPixel p10 = readPremul(frame, x1, y0);
    const PremulPixel p01 = readPremul(frame, x0, y1);
    const PremulPixel p11 = readPremul(frame, x1, y1);

    const auto lerp = [](double a, double b, double t) { return a + (b - a) * t; };
    const auto bilerp = [&](double c00, double c10, double c01, double c11) {
        return lerp(lerp(c00, c10, fx), lerp(c01, c11, fx), fy);
    };
    return {
        bilerp(p00.r, p10.r, p01.r, p11.r),
        bilerp(p00.g, p10.g, p01.g, p11.g),
        bilerp(p00.b, p10.b, p01.b, p11.b),
        bilerp(p00.a, p10.a, p01.a, p11.a),
    };
}

void writeStraightPixel(LinearRec2020Frame &frame, int x, int y, const PremulPixel &premul)
{
    const size_t idx = (size_t(y) * size_t(frame.width) + size_t(x)) * 4u;
    if (premul.a > 1e-12) {
        const double invA = 1.0 / premul.a;
        frame.rgbaNits[idx + 0u] = float(premul.r * invA);
        frame.rgbaNits[idx + 1u] = float(premul.g * invA);
        frame.rgbaNits[idx + 2u] = float(premul.b * invA);
        frame.rgbaNits[idx + 3u] = float(std::clamp(premul.a, 0.0, 1.0));
    } else {
        frame.rgbaNits[idx + 0u] = 0.0f;
        frame.rgbaNits[idx + 1u] = 0.0f;
        frame.rgbaNits[idx + 2u] = 0.0f;
        frame.rgbaNits[idx + 3u] = 0.0f;
    }
}

LinearRec2020Frame allocateFrame(int width, int height)
{
    LinearRec2020Frame out;
    out.width = width;
    out.height = height;
    out.rgbaNits.assign(size_t(width) * size_t(height) * 4u, 0.0f);
    out.signal.primaries = ColorPrimaries::Bt2020;
    out.signal.transfer = ColorTransfer::Pq;
    out.signal.matrix = ColorMatrix::Bt2020Ncl;
    out.signal.range = ColorRange::Limited;
    out.signal.bitDepth = 10;
    out.actualBitDepth = 10;
    return out;
}

} // namespace

LinearRec2020Frame makeSolidLinearRec2020Canvas(int width, int height, const QColor &backgroundColor,
                                              double sdrWhiteNits)
{
    if (width <= 0 || height <= 0)
        return {};
    const QColor c = backgroundColor.isValid() ? backgroundColor : QColor(Qt::black);
    const auto nitsOpt = sdr709ToLinear2020Nits({c.redF(), c.greenF(), c.blueF()},
                                                SdrTransfer::Srgb, sdrWhiteNits);
    if (!nitsOpt)
        return {};

    LinearRec2020Frame out = allocateFrame(width, height);
    const float a = float(c.alphaF());
    const float r = a > 0.0f ? float(nitsOpt->r) : 0.0f;
    const float g = a > 0.0f ? float(nitsOpt->g) : 0.0f;
    const float b = a > 0.0f ? float(nitsOpt->b) : 0.0f;

    const size_t pixels = size_t(width) * size_t(height);
    for (size_t i = 0; i < pixels; ++i) {
        out.rgbaNits[i * 4u + 0u] = r;
        out.rgbaNits[i * 4u + 1u] = g;
        out.rgbaNits[i * 4u + 2u] = b;
        out.rgbaNits[i * 4u + 3u] = a;
    }
    return out;
}

bool convertQImageToLinearRec2020Nits(const QImage &image, LinearRec2020Frame &out,
                                      double sdrWhiteNits, SdrTransfer transfer)
{
    out = {};
    if (image.isNull() || image.width() <= 0 || image.height() <= 0)
        return false;
    if (!std::isfinite(sdrWhiteNits) || sdrWhiteNits <= 0.0 || sdrWhiteNits > kPqPeakNits)
        return false;

    const bool srcPremul = (image.format() == QImage::Format_ARGB32_Premultiplied
                            || image.format() == QImage::Format_RGBA8888_Premultiplied);
    const QImage rgba = srcPremul
        ? image.convertToFormat(QImage::Format_RGBA8888_Premultiplied)
        : image.convertToFormat(QImage::Format_RGBA8888);
    if (rgba.isNull())
        return false;

    out = allocateFrame(rgba.width(), rgba.height());
    for (int y = 0; y < rgba.height(); ++y) {
        const uint8_t *src = rgba.constScanLine(y);
        float *dst = out.rgbaNits.data() + size_t(y) * size_t(rgba.width()) * 4u;
        for (int x = 0; x < rgba.width(); ++x) {
            const double a = double(src[3]) / 255.0;
            if (a <= 0.0) {
                dst[0] = dst[1] = dst[2] = dst[3] = 0.0f;
                src += 4;
                dst += 4;
                continue;
            }
            double sr = double(src[0]) / 255.0;
            double sg = double(src[1]) / 255.0;
            double sb = double(src[2]) / 255.0;
            if (srcPremul) {
                sr = std::clamp(sr / a, 0.0, 1.0);
                sg = std::clamp(sg / a, 0.0, 1.0);
                sb = std::clamp(sb / a, 0.0, 1.0);
            }
            const auto nits = sdr709ToLinear2020Nits({sr, sg, sb}, transfer, sdrWhiteNits);
            const Rgb rgb = nits.value_or(Rgb{0.0, 0.0, 0.0});
            dst[0] = float(rgb.r);
            dst[1] = float(rgb.g);
            dst[2] = float(rgb.b);
            dst[3] = float(a);
            src += 4;
            dst += 4;
        }
    }
    return true;
}

LinearRec2020Frame rotateLinearRec2020Frame(const LinearRec2020Frame &src, int rotationDeg)
{
    if (!src.isValid())
        return {};
    const int norm = ((rotationDeg % 360) + 360) % 360;
    if (norm == 0)
        return src;

    const bool swap = (norm == 90 || norm == 270);
    LinearRec2020Frame out = allocateFrame(swap ? src.height : src.width, swap ? src.width : src.height);
    for (int y = 0; y < out.height; ++y) {
        for (int x = 0; x < out.width; ++x) {
            int sx = x;
            int sy = y;
            if (norm == 90) {
                sx = y;
                sy = src.height - 1 - x;
            } else if (norm == 180) {
                sx = src.width - 1 - x;
                sy = src.height - 1 - y;
            } else if (norm == 270) {
                sx = src.width - 1 - y;
                sy = x;
            }
            const size_t sIdx = (size_t(sy) * size_t(src.width) + size_t(sx)) * 4u;
            const size_t dIdx = (size_t(y) * size_t(out.width) + size_t(x)) * 4u;
            for (size_t c = 0; c < 4; ++c)
                out.rgbaNits[dIdx + c] = src.rgbaNits[sIdx + c];
        }
    }
    return out;
}

LinearRec2020Frame cropLinearRec2020Frame(const LinearRec2020Frame &src, const QRectF &crop,
                                          double cropAngleDeg)
{
    if (!src.isValid() || crop.width() <= 0.0 || crop.height() <= 0.0)
        return {};
    if (cropAngleDeg == 0.0 && crop == QRectF(0, 0, 1, 1))
        return src;

    const int outW = std::max(1, static_cast<int>(std::lround(crop.width() * src.width)));
    const int outH = std::max(1, static_cast<int>(std::lround(crop.height() * src.height)));
    LinearRec2020Frame out = allocateFrame(outW, outH);

    const double rad = qDegreesToRadians(cropAngleDeg);
    const double cosA = std::cos(rad);
    const double sinA = std::sin(rad);
    const double cx = 0.5 * double(src.width);
    const double cy = 0.5 * double(src.height);

    for (int y = 0; y < outH; ++y) {
        const double v = (double(y) + 0.5) / double(outH);
        for (int x = 0; x < outW; ++x) {
            const double u = (double(x) + 0.5) / double(outW);
            const double px = (crop.x() + u * crop.width()) * double(src.width) - cx;
            const double py = (crop.y() + v * crop.height()) * double(src.height) - cy;
            const double su = (cosA * px + sinA * py + cx) / double(src.width);
            const double sv = (-sinA * px + cosA * py + cy) / double(src.height);
            if (su < 0.0 || su > 1.0 || sv < 0.0 || sv > 1.0) {
                writeStraightPixel(out, x, y, {});
                continue;
            }
            writeStraightPixel(out, x, y, samplePremulBilinear(src, su, sv));
        }
    }
    return out;
}

bool compositeLayerOver(LinearRec2020Frame &canvas, const LinearRec2020Frame &layer,
                        const QRectF &destRect, double rotationDeg,
                        bool flipH, bool flipV, double opacity)
{
    if (!canvas.isValid() || !layer.isValid() || destRect.width() < 0.5 || destRect.height() < 0.5)
        return false;

    const double op = std::clamp(opacity, 0.0, 1.0);
    if (op <= 0.0)
        return true;

    const double cx = destRect.x() + destRect.width() * 0.5;
    const double cy = destRect.y() + destRect.height() * 0.5;
    const double rad = qDegreesToRadians(rotationDeg);
    const double cosA = std::cos(rad);
    const double sinA = std::sin(rad);

    for (int py = 0; py < canvas.height; ++py) {
        const double dy = (double(py) + 0.5) - cy;
        for (int px = 0; px < canvas.width; ++px) {
            const double dx = (double(px) + 0.5) - cx;
            double rx = dx * cosA + dy * sinA;
            double ry = -dx * sinA + dy * cosA;
            if (flipH)
                rx = -rx;
            if (flipV)
                ry = -ry;

            const double u = rx / destRect.width() + 0.5;
            const double v = ry / destRect.height() + 0.5;
            if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0)
                continue;

            PremulPixel src = samplePremulBilinear(layer, u, v);
            src.r *= op;
            src.g *= op;
            src.b *= op;
            src.a *= op;

            const PremulPixel dst = readPremul(canvas, px, py);
            const double invSrcA = 1.0 - src.a;
            const PremulPixel out{
                src.r + dst.r * invSrcA,
                src.g + dst.g * invSrcA,
                src.b + dst.b * invSrcA,
                src.a + dst.a * invSrcA,
            };
            writeStraightPixel(canvas, px, py, out);
        }
    }
    return true;
}

bool dissolveLinearRec2020Frames(const LinearRec2020Frame &from, const LinearRec2020Frame &to,
                                 double progress, LinearRec2020Frame &out)
{
    if (!from.isValid() || !to.isValid() || from.width != to.width || from.height != to.height)
        return false;

    const double p = std::clamp(progress, 0.0, 1.0);
    const double q = 1.0 - p;
    out = allocateFrame(from.width, from.height);
    for (int y = 0; y < from.height; ++y) {
        for (int x = 0; x < from.width; ++x) {
            const PremulPixel a = readPremul(from, x, y);
            const PremulPixel b = readPremul(to, x, y);
            writeStraightPixel(out, x, y, {
                q * a.r + p * b.r,
                q * a.g + p * b.g,
                q * a.b + p * b.b,
                q * a.a + p * b.a,
            });
        }
    }
    return true;
}

} // namespace drift::hdr
