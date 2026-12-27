#include <QGuiApplication>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSurfaceFormat>
#include <QColorSpace>
#include <QScreen>
#include <QTimer>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QDebug>
#include <rhi/qrhi.h>
#include <atomic>
int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    const QString mode=app.arguments().value(1, "sdr");
    const bool pq=mode=="pq" || mode=="pq-vulkan";
    const bool vulkan=mode=="pq-vulkan";
    QQuickWindow::setGraphicsApi(vulkan?QSGRendererInterface::Vulkan:QSGRendererInterface::OpenGL);
    QQuickWindow w;
    w.setTitle("Drift HDR Lab: surface capability probe");
    w.resize(160,120);
    w.setColor(QColor(32,32,32));
    QSurfaceFormat requested=w.requestedFormat();
    if(pq){
        requested.setRedBufferSize(10);requested.setGreenBufferSize(10);requested.setBlueBufferSize(10);requested.setAlphaBufferSize(2);
        requested.setColorSpace(QColorSpace(QColorSpace::Bt2100Pq));
    }
    w.setFormat(requested);
    qInfo()<<"PROBE_REQUEST"<<mode<<QGuiApplication::platformName()<<"screen"<<w.screen()->name()
           <<"rgb_bits"<<requested.redBufferSize()<<requested.greenBufferSize()<<requested.blueBufferSize()
           <<"pq"<<(requested.colorSpace()==QColorSpace(QColorSpace::Bt2100Pq));
    std::atomic_bool emitted=false;
    QObject::connect(&w,&QQuickWindow::afterRendering,&w,[&]{
        if(emitted.exchange(true))return;
        const auto actual=w.format();
        qInfo()<<"PROBE_WINDOW_FORMAT"<<"rgb_bits"<<actual.redBufferSize()<<actual.greenBufferSize()<<actual.blueBufferSize()
               <<"pq"<<(actual.colorSpace()==QColorSpace(QColorSpace::Bt2100Pq))<<"transfer"<<int(actual.colorSpace().transferFunction());
        qInfo()<<"PROBE_GRAPHICS_API"<<w.rendererInterface()->graphicsApi();
        if(auto *sc=w.swapChain()){
            qInfo()<<"PROBE_SWAPCHAIN"<<"format"<<int(sc->format())
                   <<"supports_SDR"<<sc->isFormatSupported(QRhiSwapChain::SDR)
                   <<"supports_HDR10"<<sc->isFormatSupported(QRhiSwapChain::HDR10)
                   <<"supports_scRGB"<<sc->isFormatSupported(QRhiSwapChain::HDRExtendedSrgbLinear);
            const auto hdr=sc->hdrInfo();
            qInfo()<<"PROBE_HDR_INFO"<<"limits_type"<<int(hdr.limitsType)<<"sdr_white"<<hdr.sdrWhiteLevel;
        }else qInfo()<<"PROBE_NO_SWAPCHAIN";
        if(auto *ctx=QOpenGLContext::currentContext()) {
            auto *f=ctx->functions(); GLint r=0,g=0,b=0;
            f->glGetIntegerv(GL_RED_BITS,&r);f->glGetIntegerv(GL_GREEN_BITS,&g);f->glGetIntegerv(GL_BLUE_BITS,&b);
            qInfo()<<"PROBE_GL_FRAMEBUFFER"<<r<<g<<b<<"renderer"<<reinterpret_cast<const char*>(f->glGetString(GL_RENDERER));
        }
        QMetaObject::invokeMethod(&app,"quit",Qt::QueuedConnection);
    },Qt::DirectConnection);
    QObject::connect(&w,&QQuickWindow::sceneGraphError,&w,[&](QQuickWindow::SceneGraphError e,const QString &msg){qWarning()<<"PROBE_SCENEGRAPH_ERROR"<<e<<msg; app.exit(2);});
    QTimer::singleShot(6000,&app,[&]{qWarning()<<"PROBE_TIMEOUT";app.exit(3);});
    w.show();
    return app.exec();
}
