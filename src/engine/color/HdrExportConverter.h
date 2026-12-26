#pragma once

#include "engine/color/HdrFrameConverter.h"
#include <array>
#include <cstdint>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace drift::hdr {

// The compositor readback is straight-alpha. HEVC 4:2:0 has no alpha:
// flatten onto black in linear absolute nits before PQ. Clip finite out-of-gamut
// excursions only here, at the representable Rec.2020/PQ output boundary.
inline Rgb hdrExportOpaquePixel(const float *p)
{
    const double a = std::clamp(double(p[3]), 0.0, 1.0);
    return {double(p[0])*a, double(p[1])*a, double(p[2])*a};
}

// Non-uniform (sqrt-nits) lookup saves six pow calls per pixel at export;
// the denser samples near black preserve the 10-bit PQ quantization.
inline double hdrExportPq(double nits)
{
    constexpr int steps = 65536;
    static const auto table = [] {
        std::array<float, steps+1> t{};
        for (int i=0; i<=steps; ++i) {
            const double x = double(i)/steps;
            t[i] = float(*nitsToPq(kPqPeakNits*x*x));
        }
        return t;
    }();
    const double p = std::sqrt(std::clamp(nits, 0.0, kPqPeakNits)/kPqPeakNits)*steps;
    const int i = std::min(int(p), steps-1);
    return double(table[i]) + (p-i)*(double(table[i+1])-table[i]);
}

// Pack linear Rec.2020 absolute-nits pixels into limited-range 10-bit 4:2:0.
// Vertically average and horizontally low-pass nonlinear Cb/Cr at the left-sited chroma sample.
// Both HEVC encoders use left chroma siting (including NVENC VUI).
// Any resize is in linear light with premultiplication before interpolation.
inline bool linearRec2020ToHdr420(const LinearRec2020Frame &src, AVFrame *dst, QString *err = nullptr)
{
    auto fail = [&](const QString &reason) { if (err) *err=reason; return false; };
    if (!src.isValid() || !dst || dst->width<=0 || dst->height<=0
        || dst->width%2 || dst->height%2
        || (dst->format!=AV_PIX_FMT_P010LE && dst->format!=AV_PIX_FMT_YUV420P10LE))
        return fail(QStringLiteral("Invalid HDR export frame or 10-bit 4:2:0 dimensions"));
    const bool p010 = dst->format==AV_PIX_FMT_P010LE;
    const int w=dst->width, h=dst->height;
    if (!dst->data[0] || !dst->data[1] || (!p010 && !dst->data[2])
        || dst->linesize[0]<2*w || dst->linesize[1]<(p010?2*w:w)
        || (!p010 && dst->linesize[2]<w))
        return fail(QStringLiteral("Invalid HDR export plane layout"));
    auto store = [p010](uint8_t *p, int c) {
        const unsigned v = unsigned(c) << (p010?6:0);
        p[0]=uint8_t(v); p[1]=uint8_t(v>>8);
    };
    const bool direct = src.width==w && src.height==h;
    auto pixel = [&](int x, int y, Rgb &out) {
        const float *p = src.rgbaNits.data()+4*(size_t(y)*src.width+x);
        if (!(std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]) && std::isfinite(p[3])))
            return false;
        out=hdrExportOpaquePixel(p);
        return true;
    };
    auto sample = [&](int x, int y, Rgb &out) {
        if (direct) return pixel(x,y,out);
        const double sx=std::clamp((x+0.5)*src.width/w-0.5, 0.0, double(src.width-1));
        const double sy=std::clamp((y+0.5)*src.height/h-0.5, 0.0, double(src.height-1));
        const int x0=int(sx), y0=int(sy), x1=std::min(x0+1,src.width-1), y1=std::min(y0+1,src.height-1);
        Rgb a,b,c,d;
        if (!pixel(x0,y0,a) || !pixel(x1,y0,b) || !pixel(x0,y1,c) || !pixel(x1,y1,d)) return false;
        const double u=sx-x0,v=sy-y0;
        const auto interp=[&](double A,double B,double C,double D) {
            return (A*(1-u)+B*u)*(1-v)+(C*(1-u)+D*u)*v;
        };
        out={interp(a.r,b.r,c.r,d.r),interp(a.g,b.g,c.g,d.g),interp(a.b,b.b,c.b,d.b)};
        return true;
    };
    for (int y=0; y<h; y+=2) {
        auto *uv=dst->data[1]+size_t(y/2)*dst->linesize[1];
        auto *vrow=p010?nullptr:dst->data[2]+size_t(y/2)*dst->linesize[2];
        double prevCb=0,prevCr=0;
        for (int x=0; x<w; x+=2) {
            double cb[2]{},cr[2]{};
            for (int dy=0;dy<2;++dy) for (int dx=0;dx<2;++dx) {
                Rgb n;
                if (!sample(x+dx,y+dy,n)) return fail(QStringLiteral("Non-finite HDR compositor pixel"));
                const auto v=rgbPrimeToYcbcr({hdrExportPq(n.r),hdrExportPq(n.g),hdrExportPq(n.b)});
                const int q=std::clamp(int(std::lround(64+876*v.y)),64,940);
                store(dst->data[0]+size_t(y+dy)*dst->linesize[0]+2*(x+dx),q);
                cb[dx]+=v.cb; cr[dx]+=v.cr;
            }
            // Horizontal (1,2,1)/4 at even x; vertical 1/2 at y+0.5.
            // Replicate the left edge and retain only two previous chroma sums.
            if (x==0) { prevCb=cb[0]; prevCr=cr[0]; }
            const int u=std::clamp(int(std::lround(512+896*(prevCb+2*cb[0]+cb[1])/8)),64,960);
            const int v=std::clamp(int(std::lround(512+896*(prevCr+2*cr[0]+cr[1])/8)),64,960);
            prevCb=cb[1]; prevCr=cr[1];
            if (p010) { store(uv+2*x,u); store(uv+2*x+2,v); }
            else { store(uv+x,u); store(vrow+x,v); }
        }
    }
    dst->color_range=AVCOL_RANGE_MPEG;
    dst->colorspace=AVCOL_SPC_BT2020_NCL;
    dst->color_primaries=AVCOL_PRI_BT2020;
    dst->color_trc=AVCOL_TRC_SMPTE2084;
    dst->chroma_location=AVCHROMA_LOC_LEFT;
    return true;
}
} // namespace drift::hdr
