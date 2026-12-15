#pragma once

#include "engine/color/HdrColorMath.h"
#include "engine/color/HdrFrameConverter.h"

#include <QColor>
#include <QImage>
#include <QRectF>

namespace drift::hdr {

// Independent CPU float/double reference operations in linear Rec.2020 absolute luminance
// (cd/m^2, nits). Every output LinearRec2020Frame holds straight-alpha RGBA floats; bilinear
// filtering and Porter-Duff composition execute in premultiplied linear light without clamping
// above SDR reference white.

LinearRec2020Frame makeSolidLinearRec2020Canvas(int width, int height, const QColor &backgroundColor,
                                              double sdrWhiteNits = kDefaultSdrWhiteNits);

bool convertQImageToLinearRec2020Nits(const QImage &image, LinearRec2020Frame &out,
                                      double sdrWhiteNits = kDefaultSdrWhiteNits,
                                      SdrTransfer transfer = SdrTransfer::Srgb);

LinearRec2020Frame rotateLinearRec2020Frame(const LinearRec2020Frame &src, int rotationDeg);

LinearRec2020Frame cropLinearRec2020Frame(const LinearRec2020Frame &src, const QRectF &crop,
                                          double cropAngleDeg = 0.0);

bool compositeLayerOver(LinearRec2020Frame &canvas, const LinearRec2020Frame &layer,
                        const QRectF &destRect, double rotationDeg = 0.0,
                        bool flipH = false, bool flipV = false, double opacity = 1.0);

bool dissolveLinearRec2020Frames(const LinearRec2020Frame &from, const LinearRec2020Frame &to,
                                 double progress, LinearRec2020Frame &out);

} // namespace drift::hdr
