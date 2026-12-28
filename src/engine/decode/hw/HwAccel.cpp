#include "engine/decode/hw/HwAccel.h"

#include "engine/compositor/GpuCompositor.h"
#include "engine/gpu/device/GpuDevice.h"
#include "engine/gpu/device/GpuPreference.h"
#include "engine/media/FfmpegPtr.h"

#include <QByteArray>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QtGlobal>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/codec.h>
#include <libavutil/buffer.h>
#include <libavutil/hwcontext.h>
#include <libavutil/log.h>
#include <libavutil/pixdesc.h>
}

#include <cstddef>
#include <mutex>

#if defined(Q_OS_WIN)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif !defined(Q_OS_MACOS) && !defined(Q_OS_WASM)
#include <dlfcn.h>
#endif

namespace drift::hwaccel {
namespace {

#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS) && !defined(Q_OS_WASM)
// FFmpeg reaches libva through implib-gen stubs whose generated dlopen failure path is
// assert(0), so asking it about VAAPI on a host with no libva aborts the process instead
// of reporting no device. Load the two the default-device path actually calls into first;
// libva-x11 is not on that path, so its absence is fine. The handles are deliberately
// never closed: FFmpeg dlopens the same sonames moments later, and unloading underneath
// it would undo the check.
//
// The stubs resolve each symbol on first call, through the same assert(0) on failure. FFmpeg
// built against libva >= 2.21 maps surfaces with vaMapBuffer2 (every av_hwframe_transfer_data
// download, and the VAAPI encoders), so an older host libva decodes fine and then aborts on the
// first download. Without it VAAPI is reported unavailable rather than half-usable.
bool vaapiLoadable()
{
    static const bool ok = [] {
        void *va = dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
        if (!va || !dlopen("libva-drm.so.2", RTLD_LAZY | RTLD_LOCAL))
            return false;
        if (!dlsym(va, "vaMapBuffer2")) {
            qWarning("HwAccel: VAAPI disabled: libva.so.2 predates 2.21 (no vaMapBuffer2)");
            return false;
        }
        return true;
    }();
    return ok;
}
#endif

} // namespace

namespace {

QMutex g_renderVendorMutex;
QString g_renderVendor;

} // namespace

QString renderVendor()
{
    {
        QMutexLocker lock(&g_renderVendorMutex);
        if (!g_renderVendor.isEmpty())
            return g_renderVendor;
    }
    // Nothing seeded yet: fall back to whatever the compositor last reported. A snapshot,
    // so this stays empty until GL has actually been brought up somewhere.
    return GpuCompositor::status().vendor;
}

void setRenderVendor(const QString &vendor)
{
    QMutexLocker lock(&g_renderVendorMutex);
    g_renderVendor = vendor;
}

QList<Backend> decodeBackendOrder()
{
    return decodeBackendOrderFor(renderVendor());
}

namespace {

// Name of the first adapter from a PCI vendor, for the "decodes on ..." half of the warning.
QString adapterNameForVendor(quint16 vendorId)
{
    for (const drift::gpu::Adapter &adapter : drift::gpu::enumerateAdapters()) {
        if (adapter.vendorId != vendorId)
            continue;
        return adapter.name.isEmpty() ? adapter.vendor : adapter.name;
    }
    return {};
}

} // namespace

namespace {

// The DRM render node on the GPU `vendor` draws with, empty when that GPU has none — or when
// nothing identifies it. Linux only.
QByteArray renderGpuVaapiNode(const QString &vendor)
{
#if defined(Q_OS_LINUX)
    const drift::gpu::PciId render = drift::gpu::renderPciId(vendor);
    if (!render.isValid())
        return {};
    for (const auto &[node, id] : drift::gpu::drmRenderNodes()) {
        if (id == render)
            return node.toUtf8();
    }
#else
    Q_UNUSED(vendor);
#endif
    return {};
}

} // namespace

RenderMatchInfo describeRenderMatch(Backend backend, const QString &vendorIn)
{
    const QString vendor = vendorIn.isEmpty() ? renderVendor() : vendorIn;

    RenderMatchInfo info;
    info.renderGpu = drift::gpu::adapterName(drift::gpu::renderPciId(vendor));
    if (info.renderGpu.isEmpty())
        info.renderGpu = drift::gpu::pciVendorName(drift::gpu::vendorIdForGlVendor(vendor));

    switch (backend) {
    case Backend::Cuda: {
        // CUDA only ever runs on NVIDIA, so the vendor string settles this without needing to
        // identify either device — which is why this is the one verdict that works on GLX too.
        const quint16 glVendor = drift::gpu::vendorIdForGlVendor(vendor);
        if (glVendor == 0) {
            info.match = RenderMatch::Unknown;
            break;
        }
        info.decodeGpu = adapterNameForVendor(0x10de);
        info.match = glVendor == 0x10de ? RenderMatch::Matches : RenderMatch::Mismatch;
        break;
    }
    case Backend::D3d11va:
#if defined(Q_OS_WIN)
        // deviceString() opens D3D11VA on the adapter GL draws on, so these agree by
        // construction — unless the GL vendor named no adapter, and then nothing is known.
        info.match = drift::gpu::adapterIndexForGlVendor(vendor) >= 0 ? RenderMatch::Matches
                                                                      : RenderMatch::Unknown;
#else
        info.match = RenderMatch::Matches;
#endif
        break;
    case Backend::Vaapi: {
#if defined(Q_OS_LINUX)
        const QList<QPair<QString, drift::gpu::PciId>> nodes = drift::gpu::drmRenderNodes();
        if (!drift::gpu::renderPciId(vendor).isValid() || nodes.isEmpty()) {
            info.match = RenderMatch::Unknown;
            break;
        }
        if (!renderGpuVaapiNode(vendor).isEmpty()) {
            // deviceString() pins libva to that node, so the decoder lands on the render GPU.
            info.match = RenderMatch::Matches;
            info.decodeGpu = info.renderGpu;
            break;
        }
        // The rendering GPU has no render node, so libva must be driving a different card.
        // Note this is sysfs alone: a node that exists but that libva cannot open — an NVIDIA
        // one without nvidia-vaapi-driver — still reads as a match here. That case shows up as
        // a real cpu-roundtrip during playback, which is what the observed warning is for.
        info.match = RenderMatch::Mismatch;
        info.decodeGpu = drift::gpu::adapterName(nodes.first().second);
#else
        info.match = RenderMatch::Matches;
#endif
        break;
    }
    case Backend::VideoToolbox:
    case Backend::MediaCodec:
    case Backend::None:
        info.match = RenderMatch::Matches;
        break;
    }
    return info;
}

bool backendMatchesRenderer(Backend backend, const QString &vendor)
{
    if (vendor.isEmpty())
        return true;
    return describeRenderMatch(backend, vendor).match != RenderMatch::Mismatch;
}

QList<Backend> decodeAttemptOrder(Backend pinned, bool pinnedOnly, const QString &vendor)
{
    if (pinnedOnly && pinned != Backend::None)
        return {pinned};
    QList<Backend> order = decodeBackendOrderFor(vendor);
    if (pinned != Backend::None && backendMatchesRenderer(pinned, vendor)) {
        order.removeOne(pinned);
        order.prepend(pinned);
    }
    return order;
}

QByteArray deviceString(AVHWDeviceType type)
{
#if defined(Q_OS_WIN)
    if (type == AV_HWDEVICE_TYPE_D3D11VA) {
        const int index = drift::gpu::adapterIndexForGlVendor(renderVendor());
        if (index >= 0)
            return QByteArray::number(index);
    }
#elif defined(Q_OS_LINUX)
    if (type == AV_HWDEVICE_TYPE_VAAPI) {
        // Same reasoning as the D3D11VA branch: libva's default node is whichever card the
        // system lists first, not the one drawing, and dma-buf import only works when the two
        // are the same device. Empty when the render GPU has no node of its own — libva's
        // default still decodes there, just on the other card, and saying nothing is better
        // than pinning a node that would drop VAAPI out of the picker altogether.
        return renderGpuVaapiNode(renderVendor());
    }
#else
    Q_UNUSED(type);
#endif
    return {};
}

QList<Backend> decodeBackendOrderFor(const QString &vendor)
{
#if defined(Q_OS_ANDROID)
    Q_UNUSED(vendor);
    return {Backend::MediaCodec};
#elif defined(Q_OS_MACOS)
    Q_UNUSED(vendor);
    return {Backend::VideoToolbox};
#else
#if defined(Q_OS_WIN)
    QList<Backend> order = {Backend::Cuda, Backend::D3d11va};
#else
    QList<Backend> order = {Backend::Cuda, Backend::Vaapi};
#endif

    // CUDA leads because it is the only backend with both a fast readback and a surface
    // scaler — but only when the frames it decodes are already on the GPU that will draw
    // them. On a hybrid laptop whose display is wired to the integrated GPU, putting NVDEC
    // first means every previewed frame is decoded on the discrete card, pulled across PCIe
    // into system memory, and uploaded again to the integrated one: two bus crossings per
    // frame to reach a device that could have decoded it in place. Follow the renderer
    // instead, and leave the order alone when there is no GL context to ask yet.
    if (!vendor.isEmpty() && !vendor.contains(QStringLiteral("NVIDIA"), Qt::CaseInsensitive)) {
        order.removeOne(Backend::Cuda);
        order.append(Backend::Cuda);
    }
    return order;
#endif
}

QList<Backend> availableDecodeBackends()
{
    // Honour the kill switch here, not just at decode time: this is what probes the
    // devices, and a wedged driver would otherwise hang the picker on startup — the
    // exact case someone sets DRIFT_NO_HWACCEL to get out of.
    if (disabledByEnv())
        return {};

    QList<Backend> out;
    for (const Backend backend : decodeBackendOrder()) {
        // deviceAvailable() is the wrong question for MediaCodec: FFmpeg's device init returns
        // success with a null surface on any Android build, so it would list the backend on a
        // device with no usable decoder at all.
        const bool ok = backend == Backend::MediaCodec ? mediaCodecDecodeAvailable()
                                                       : deviceAvailable(deviceType(backend));
        if (ok)
            out.append(backend);
    }
    return out;
}

AVHWDeviceType deviceType(Backend backend)
{
    switch (backend) {
    case Backend::Cuda:
        return AV_HWDEVICE_TYPE_CUDA;
    case Backend::D3d11va:
        return AV_HWDEVICE_TYPE_D3D11VA;
    case Backend::Vaapi:
        return AV_HWDEVICE_TYPE_VAAPI;
    case Backend::VideoToolbox:
        return AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
    case Backend::MediaCodec:
        return AV_HWDEVICE_TYPE_MEDIACODEC;
    case Backend::None:
        break;
    }
    return AV_HWDEVICE_TYPE_NONE;
}

const char *name(Backend backend)
{
    switch (backend) {
    case Backend::Cuda:
        return "NVDEC";
    case Backend::D3d11va:
        return "Direct3D 11";
    case Backend::Vaapi:
        return "VAAPI";
    case Backend::VideoToolbox:
        return "VideoToolbox";
    case Backend::MediaCodec:
        return "MediaCodec";
    case Backend::None:
        break;
    }
    return "";
}

QString id(Backend backend)
{
    switch (backend) {
    case Backend::Cuda:
        return QStringLiteral("nvdec");
    case Backend::D3d11va:
        return QStringLiteral("d3d11va");
    case Backend::Vaapi:
        return QStringLiteral("vaapi");
    case Backend::VideoToolbox:
        return QStringLiteral("videotoolbox");
    case Backend::MediaCodec:
        return QStringLiteral("mediacodec");
    case Backend::None:
        break;
    }
    return {};
}

Backend backendFromId(const QString &id)
{
    for (const Backend backend : {Backend::Cuda, Backend::D3d11va, Backend::Vaapi,
                                  Backend::VideoToolbox, Backend::MediaCodec}) {
        if (drift::hwaccel::id(backend) == id)
            return backend;
    }
    return Backend::None;
}

const char *scaleFilter(Backend backend)
{
    switch (backend) {
    case Backend::Cuda:
        return "scale_cuda";
    case Backend::Vaapi:
        return "scale_vaapi";
    case Backend::VideoToolbox:
        return "scale_vt";
    // MediaCodec cannot downscale on the way out either, so the preview's sws pass stands.
    case Backend::MediaCodec:
    case Backend::D3d11va:
    case Backend::None:
        break;
    }
    return nullptr;
}

bool deviceAvailable(AVHWDeviceType type)
{
    return deviceAvailable(type, deviceString(type));
}

bool deviceAvailable(AVHWDeviceType type, const QByteArray &device)
{
    if (type == AV_HWDEVICE_TYPE_NONE)
        return false;
#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS) && !defined(Q_OS_WASM)
    if (type == AV_HWDEVICE_TYPE_VAAPI && !vaapiLoadable())
        return false;
#endif
    // Keyed on the device string too: for the decode answer it follows the render vendor, which
    // is only seeded once a GL context has been probed, and an encoder may ask about a different
    // adapter entirely.
    const QString key = QStringLiteral("%1:%2").arg(static_cast<int>(type)).arg(QString::fromLatin1(device));

    static QMutex mutex;
    static QHash<QString, bool> cache;
    QMutexLocker lock(&mutex);
    const auto it = cache.constFind(key);
    if (it != cache.cend())
        return it.value();

    AVBufferRef *raw = nullptr;
    const int previousLog = av_log_get_level();
    av_log_set_level(AV_LOG_QUIET);
    const int err = av_hwdevice_ctx_create(&raw, type, device.isEmpty() ? nullptr : device.constData(),
                                           nullptr, 0);
    av_log_set_level(previousLog);
    const AvBufferRefPtr ctx(raw);
    const bool ok = err >= 0;
    cache.insert(key, ok);
    return ok;
}

bool disabledByEnv()
{
    return qEnvironmentVariableIsSet("DRIFT_NO_HWACCEL");
}

const AVCodec *findMediaCodecDecoder(AVCodecID codecId)
{
#ifndef Q_OS_ANDROID
    Q_UNUSED(codecId);
    return nullptr;
#else
    const char *name = nullptr;
    switch (codecId) {
    case AV_CODEC_ID_H264: name = "h264_mediacodec"; break;
    case AV_CODEC_ID_HEVC: name = "hevc_mediacodec"; break;
    case AV_CODEC_ID_VP9:  name = "vp9_mediacodec";  break;
    case AV_CODEC_ID_VP8:  name = "vp8_mediacodec";  break;
    case AV_CODEC_ID_AV1:  name = "av1_mediacodec";  break;
    default: return nullptr;
    }
    return avcodec_find_decoder_by_name(name);
#endif
}

bool mediaCodecDecodeAvailable()
{
#ifndef Q_OS_ANDROID
    return false;
#else
    if (disabledByEnv() || qEnvironmentVariableIsSet("DRIFT_NO_MEDIACODEC"))
        return false;
    for (const AVCodecID id : {AV_CODEC_ID_H264, AV_CODEC_ID_HEVC, AV_CODEC_ID_VP9,
                               AV_CODEC_ID_VP8, AV_CODEC_ID_AV1}) {
        if (findMediaCodecDecoder(id))
            return true;
    }
    return false;
#endif
}

const AVCodec *findDecoder(AVCodecID codecId, AVHWDeviceType type, AVPixelFormat *pixFmt)
{
    if (type == AV_HWDEVICE_TYPE_NONE)
        return nullptr;
    void *iter = nullptr;
    while (const AVCodec *codec = av_codec_iterate(&iter)) {
        if (!av_codec_is_decoder(codec) || codec->id != codecId)
            continue;
        for (int i = 0;; ++i) {
            const AVCodecHWConfig *config = avcodec_get_hw_config(codec, i);
            if (!config)
                break;
            if ((config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)
                && config->device_type == type) {
                if (pixFmt)
                    *pixFmt = config->pix_fmt;
                return codec;
            }
        }
    }
    return nullptr;
}

void syncVaapiFrame(const AVFrame *frame)
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS) || defined(Q_OS_ANDROID) || defined(Q_OS_WASM)
    Q_UNUSED(frame);
#else
    if (!frame || frame->format != AV_PIX_FMT_VAAPI || !frame->hw_frames_ctx)
        return;
    const auto *fc = reinterpret_cast<const AVHWFramesContext *>(frame->hw_frames_ctx->data);
    if (!fc || !fc->device_ctx || fc->device_ctx->type != AV_HWDEVICE_TYPE_VAAPI
        || !fc->device_ctx->hwctx)
        return;
    // AVVAAPIDeviceContext::display is its first member; reading it this way avoids pulling
    // va/va.h into the build just for one pointer.
    void *display = *reinterpret_cast<void *const *>(fc->device_ctx->hwctx);

    using SyncFn = int (*)(void *, unsigned int);
    static const SyncFn sync = [] {
        void *va = dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
        return va ? reinterpret_cast<SyncFn>(dlsym(va, "vaSyncSurface")) : nullptr;
    }();
    if (sync && display)
        sync(display, static_cast<unsigned int>(reinterpret_cast<uintptr_t>(frame->data[3])));
#endif
}

bool shouldSkipHwDecodeForCapability(const DecoderCapabilityInfo &info)
{
    return info.status == DecoderCapability::Unsupported;
}

namespace {

#if defined(Q_OS_WIN) || defined(Q_OS_LINUX)
using CudaContextPtr = void *;
using CudaResult = int;
constexpr CudaResult kCudaSuccess = 0;

// NVIDIA Video Codec SDK ABI (cuviddec.h: CUVIDDECODECAPS / cudaVideoCodec / cudaVideoChromaFormat)
enum CudaVideoCodecAbi : unsigned int {
    kCuvidCodecMpeg1 = 0,
    kCuvidCodecMpeg2 = 1,
    kCuvidCodecMpeg4 = 2,
    kCuvidCodecVc1 = 3,
    kCuvidCodecH264 = 4,
    kCuvidCodecJpeg = 5,
    kCuvidCodecHevc = 8,
    kCuvidCodecVp8 = 9,
    kCuvidCodecVp9 = 10,
    kCuvidCodecAv1 = 11,
};

enum CudaChromaFormatAbi : unsigned int {
    kCuvidChromaMonochrome = 0,
    kCuvidChroma420 = 1,
    kCuvidChroma422 = 2,
    kCuvidChroma444 = 3,
};

struct CuvidDecodeCapsAbi
{
    unsigned int eCodecType = 0;
    unsigned int eChromaFormat = 1;
    unsigned int nBitDepthMinus8 = 0;
    unsigned int reserved1[3]{};

    unsigned char bIsSupported = 0;
    unsigned char nNumNVDECs = 0;
    unsigned short nOutputFormatMask = 0;
    unsigned int nMaxWidth = 0;
    unsigned int nMaxHeight = 0;
    unsigned int nMaxMBCount = 0;
    unsigned short nMinWidth = 0;
    unsigned short nMinHeight = 0;
    unsigned char bIsHistogramSupported = 0;
    unsigned char nCounterBitDepth = 0;
    unsigned short nMaxHistogramBins = 0;
    unsigned int reserved3[16]{};
};

static_assert(offsetof(CuvidDecodeCapsAbi, eCodecType) == 0);
static_assert(offsetof(CuvidDecodeCapsAbi, eChromaFormat) == 4);
static_assert(offsetof(CuvidDecodeCapsAbi, nBitDepthMinus8) == 8);
static_assert(offsetof(CuvidDecodeCapsAbi, bIsSupported) == 24);
static_assert(offsetof(CuvidDecodeCapsAbi, nNumNVDECs) == 25);
static_assert(offsetof(CuvidDecodeCapsAbi, nOutputFormatMask) == 26);
static_assert(offsetof(CuvidDecodeCapsAbi, nMaxWidth) == 28);
static_assert(offsetof(CuvidDecodeCapsAbi, nMaxHeight) == 32);
static_assert(offsetof(CuvidDecodeCapsAbi, nMaxMBCount) == 36);
static_assert(offsetof(CuvidDecodeCapsAbi, nMinWidth) == 40);
static_assert(offsetof(CuvidDecodeCapsAbi, nMinHeight) == 42);

struct CuvidCapsApi
{
    void *cudaLib = nullptr;
    void *cuvidLib = nullptr;
    CudaResult (*cuCtxPushCurrent)(CudaContextPtr) = nullptr;
    CudaResult (*cuCtxPopCurrent)(CudaContextPtr *) = nullptr;
    CudaResult (*cuvidGetDecoderCaps)(CuvidDecodeCapsAbi *) = nullptr;
    bool ok = false;
};

CuvidCapsApi &cuvidCapsApi()
{
    static CuvidCapsApi api;
    static std::once_flag once;
    std::call_once(once, [] {
#if defined(Q_OS_WIN)
        api.cudaLib = static_cast<void *>(LoadLibraryW(L"nvcuda.dll"));
        api.cuvidLib = static_cast<void *>(LoadLibraryW(L"nvcuvid.dll"));
        auto sym = [](void *lib, const char *s) -> void * {
            return lib ? static_cast<void *>(GetProcAddress(static_cast<HMODULE>(lib), s)) : nullptr;
        };
#else
        api.cudaLib = dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
        api.cuvidLib = dlopen("libnvcuvid.so.1", RTLD_LAZY | RTLD_LOCAL);
        auto sym = [](void *lib, const char *s) -> void * { return lib ? dlsym(lib, s) : nullptr; };
#endif
        if (!api.cudaLib || !api.cuvidLib)
            return;
        api.cuCtxPushCurrent = reinterpret_cast<decltype(api.cuCtxPushCurrent)>(
            sym(api.cudaLib, "cuCtxPushCurrent_v2"));
        api.cuCtxPopCurrent = reinterpret_cast<decltype(api.cuCtxPopCurrent)>(
            sym(api.cudaLib, "cuCtxPopCurrent_v2"));
        api.cuvidGetDecoderCaps = reinterpret_cast<decltype(api.cuvidGetDecoderCaps)>(
            sym(api.cuvidLib, "cuvidGetDecoderCaps"));
        api.ok = api.cuCtxPushCurrent && api.cuCtxPopCurrent && api.cuvidGetDecoderCaps;
    });
    return api;
}

bool mapAvCodecToCuvid(AVCodecID codecId, unsigned int &outCodec, const char *&outName)
{
    switch (codecId) {
    case AV_CODEC_ID_MPEG1VIDEO: outCodec = kCuvidCodecMpeg1; outName = "mpeg1"; return true;
    case AV_CODEC_ID_MPEG2VIDEO: outCodec = kCuvidCodecMpeg2; outName = "mpeg2"; return true;
    case AV_CODEC_ID_MPEG4:      outCodec = kCuvidCodecMpeg4; outName = "mpeg4"; return true;
    case AV_CODEC_ID_VC1:        outCodec = kCuvidCodecVc1;   outName = "vc1";   return true;
    case AV_CODEC_ID_H264:       outCodec = kCuvidCodecH264;  outName = "h264";  return true;
    case AV_CODEC_ID_MJPEG:      outCodec = kCuvidCodecJpeg;  outName = "mjpeg"; return true;
    case AV_CODEC_ID_HEVC:       outCodec = kCuvidCodecHevc;  outName = "hevc";  return true;
    case AV_CODEC_ID_VP8:        outCodec = kCuvidCodecVp8;   outName = "vp8";   return true;
    case AV_CODEC_ID_VP9:        outCodec = kCuvidCodecVp9;   outName = "vp9";   return true;
    case AV_CODEC_ID_AV1:        outCodec = kCuvidCodecAv1;   outName = "av1";   return true;
    default: return false;
    }
}

bool mapPixFmtToCuvidChroma(AVPixelFormat pixFmt, unsigned int &outChroma, int &inferredDepth,
                            const char *&outLabel)
{
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(pixFmt);
    if (!desc || desc->nb_components <= 0) {
        outChroma = kCuvidChroma420;
        inferredDepth = 0;
        outLabel = "4:2:0";
        return false;
    }
    inferredDepth = desc->comp[0].depth;
    if (desc->nb_components == 1) {
        outChroma = kCuvidChromaMonochrome;
        outLabel = "4:0:0";
        return true;
    }
    if (desc->log2_chroma_w == 1 && desc->log2_chroma_h == 1) {
        outChroma = kCuvidChroma420;
        outLabel = "4:2:0";
        return true;
    }
    if (desc->log2_chroma_w == 1 && desc->log2_chroma_h == 0) {
        outChroma = kCuvidChroma422;
        outLabel = "4:2:2";
        return true;
    }
    if (desc->log2_chroma_w == 0 && desc->log2_chroma_h == 0) {
        outChroma = kCuvidChroma444;
        outLabel = "4:4:4";
        return true;
    }
    outChroma = kCuvidChroma420;
    outLabel = "4:2:0";
    return false;
}

DecoderCapabilityInfo queryCudaCapsOnDevice(const DecoderCapabilityQuery &query, AVBufferRef *deviceRef)
{
    if (!deviceRef || !deviceRef->data)
        return {DecoderCapability::Unknown, QStringLiteral("CUDA device context unavailable")};
    const auto *devCtx = reinterpret_cast<const AVHWDeviceContext *>(deviceRef->data);
    if (devCtx->type != AV_HWDEVICE_TYPE_CUDA || !devCtx->hwctx)
        return {DecoderCapability::Unknown, QStringLiteral("Non-CUDA hardware device context")};

    unsigned int cudaCodec = 0;
    const char *codecLabel = nullptr;
    if (!mapAvCodecToCuvid(query.codecId, cudaCodec, codecLabel))
        return {DecoderCapability::Unknown, QStringLiteral("No CUVID codec mapping for stream codec")};

    unsigned int cudaChroma = kCuvidChroma420;
    int fmtDepth = 0;
    const char *chromaLabel = "4:2:0";
    const bool chromaKnown = mapPixFmtToCuvidChroma(query.chromaFormat, cudaChroma, fmtDepth, chromaLabel);
    const int bitDepth = query.bitDepth > 0 ? query.bitDepth : (fmtDepth > 0 ? fmtDepth : 8);
    const unsigned int bitDepthMinus8 = static_cast<unsigned int>(qMax(0, bitDepth - 8));

    CuvidCapsApi &api = cuvidCapsApi();
    if (!api.ok)
        return {DecoderCapability::Unknown, QStringLiteral("cuvidGetDecoderCaps symbol unavailable")};

    const CudaContextPtr cudaCtx = *reinterpret_cast<CudaContextPtr const *>(devCtx->hwctx);
    if (!cudaCtx)
        return {DecoderCapability::Unknown, QStringLiteral("CUDA CUcontext is null")};

    if (api.cuCtxPushCurrent(cudaCtx) != kCudaSuccess)
        return {DecoderCapability::Unknown, QStringLiteral("cuCtxPushCurrent_v2 failed")};

    CuvidDecodeCapsAbi caps{};
    caps.eCodecType = cudaCodec;
    caps.eChromaFormat = cudaChroma;
    caps.nBitDepthMinus8 = bitDepthMinus8;
    const CudaResult rc = api.cuvidGetDecoderCaps(&caps);

    // If pixel format/bit depth was unknown at container level and our speculative 4:2:0 check
    // already queried 8-bit and failed, or if higher depth failed, confirm 8-bit 4:2:0 before
    // concluding codec-wide absence.
    CuvidDecodeCapsAbi baselineCaps{};
    CudaResult baselineRc = rc;
    if (rc == kCudaSuccess && !chromaKnown && bitDepthMinus8 > 0 && caps.bIsSupported == 0) {
        baselineCaps.eCodecType = cudaCodec;
        baselineCaps.eChromaFormat = kCuvidChroma420;
        baselineCaps.nBitDepthMinus8 = 0;
        baselineRc = api.cuvidGetDecoderCaps(&baselineCaps);
    }

    CudaContextPtr popped = nullptr;
    api.cuCtxPopCurrent(&popped);

    if (rc != kCudaSuccess) {
        return {DecoderCapability::Unknown,
                QStringLiteral("cuvidGetDecoderCaps returned CUDA error %1").arg(rc)};
    }

    if (!chromaKnown) {
        if (bitDepthMinus8 == 0 && caps.bIsSupported == 0) {
            return {DecoderCapability::Unsupported,
                    QStringLiteral("NVDEC hardware decoder does not support %1 on this CUDA device")
                        .arg(QLatin1String(codecLabel))};
        }
        if (bitDepthMinus8 > 0 && caps.bIsSupported == 0 && baselineRc == kCudaSuccess
            && baselineCaps.bIsSupported == 0) {
            return {DecoderCapability::Unsupported,
                    QStringLiteral("NVDEC hardware decoder does not support %1 on this CUDA device")
                        .arg(QLatin1String(codecLabel))};
        }
        return {DecoderCapability::Unknown,
                QStringLiteral("Chroma/bit-depth unknown prior to decode; deferring NVDEC decision")};
    }

    if (caps.bIsSupported == 0) {
        return {DecoderCapability::Unsupported,
                QStringLiteral("NVDEC hardware decoder does not support %1 (%2-bit %3) on this CUDA device")
                    .arg(QLatin1String(codecLabel))
                    .arg(bitDepth)
                    .arg(QLatin1String(chromaLabel))};
    }

    if (query.width > 0 && query.height > 0 && caps.nMaxWidth > 0 && caps.nMaxHeight > 0
        && (query.width > int(caps.nMaxWidth) || query.height > int(caps.nMaxHeight)
            || (caps.nMinWidth > 0 && query.width < int(caps.nMinWidth))
            || (caps.nMinHeight > 0 && query.height < int(caps.nMinHeight)))) {
        return {DecoderCapability::Unsupported,
                QStringLiteral("NVDEC %1 %2-bit resolution %3x%4 is outside hardware bounds [%5x%6..%7x%8]")
                    .arg(QLatin1String(codecLabel))
                    .arg(bitDepth)
                    .arg(query.width)
                    .arg(query.height)
                    .arg(caps.nMinWidth)
                    .arg(caps.nMinHeight)
                    .arg(caps.nMaxWidth)
                    .arg(caps.nMaxHeight),
                int(caps.nMaxWidth),
                int(caps.nMaxHeight)};
    }

    return {DecoderCapability::Supported,
            QStringLiteral("NVDEC supports %1 (%2-bit %3, max %4x%5, NVDECs=%6)")
                .arg(QLatin1String(codecLabel))
                .arg(bitDepth)
                .arg(QLatin1String(chromaLabel))
                .arg(caps.nMaxWidth)
                .arg(caps.nMaxHeight)
                .arg(caps.nNumNVDECs),
            int(caps.nMaxWidth),
            int(caps.nMaxHeight)};
}
#endif

} // namespace

DecoderCapabilityInfo queryDecoderCapability(const DecoderCapabilityQuery &query)
{
    if (query.backend != Backend::Cuda || disabledByEnv())
        return {DecoderCapability::Unknown, {}};
#if defined(Q_OS_WIN) || defined(Q_OS_LINUX)
    if (!deviceAvailable(AV_HWDEVICE_TYPE_CUDA))
        return {DecoderCapability::Unknown, QStringLiteral("CUDA hardware device unavailable")};

    const QByteArray dev = deviceString(AV_HWDEVICE_TYPE_CUDA);
    AVBufferRef *ctx = nullptr;
    const int previousLog = av_log_get_level();
    av_log_set_level(AV_LOG_QUIET);
    const int err = av_hwdevice_ctx_create(&ctx, AV_HWDEVICE_TYPE_CUDA,
                                           dev.isEmpty() ? nullptr : dev.constData(), nullptr, 0);
    av_log_set_level(previousLog);
    if (err < 0 || !ctx)
        return {DecoderCapability::Unknown, QStringLiteral("Failed to create CUDA device context")};

    const DecoderCapabilityInfo info = queryCudaCapsOnDevice(query, ctx);
    av_buffer_unref(&ctx);
    return info;
#else
    return {DecoderCapability::Unknown, {}};
#endif
}

DecoderCapabilityInfo queryDecoderCapabilityForDevice(const DecoderCapabilityQuery &query,
                                                      AVBufferRef *hwDeviceCtx)
{
    if (query.backend != Backend::Cuda || disabledByEnv())
        return {DecoderCapability::Unknown, {}};
#if defined(Q_OS_WIN) || defined(Q_OS_LINUX)
    return queryCudaCapsOnDevice(query, hwDeviceCtx);
#else
    Q_UNUSED(hwDeviceCtx);
    return {DecoderCapability::Unknown, {}};
#endif
}

} // namespace drift::hwaccel
