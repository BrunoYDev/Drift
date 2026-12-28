#include <QtTest>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <limits>
#include <memory>
#include "core/project/Project.h"
#include "engine/color/HdrExportConverter.h"
#include "engine/compositor/GpuCompositor.h"
#include "engine/encode/export/Exporter.h"
extern "C" {
#include <libavcodec/avcodec.h>
}

using namespace drift;
using namespace drift::hdr;
namespace {
struct AvFrameDelete {
    void operator()(AVFrame *f) const { av_frame_free(&f); }
};
using Frame = std::unique_ptr<AVFrame,AvFrameDelete>;
Frame allocFrame(int w,int h,AVPixelFormat fmt)
{
    Frame f(av_frame_alloc());
    if (!f) return {};
    f->width=w; f->height=h; f->format=fmt;
    if (av_frame_get_buffer(f.get(),32)<0) return {};
    return f;
}
int le16(const char *p) { return int(uchar(p[0])) | (int(uchar(p[1]))<<8); }
int le16(const uint8_t *p) { return le16(reinterpret_cast<const char *>(p)); }
void addCode(QByteArray &b,int c) { b.append(char(c&255)); b.append(char(c>>8)); }
const std::array<Rgb,5> patches{{{0,0,0},{100,100,100},{203,203,203},{1000,1000,1000},{500,100,20}}};
bool runProc(const QString &exe,const QStringList &args,const QByteArray &input,QByteArray &out,QString &err)
{
    QProcess p; p.start(exe,args);
    if (!p.waitForStarted(10000)) { err=p.errorString(); return false; }
    if (!input.isEmpty()) p.write(input);
    p.closeWriteChannel();
    if (!p.waitForFinished(90000)) { p.kill(); p.waitForFinished(); err=QStringLiteral("Process timed out"); return false; }
    out=p.readAllStandardOutput(); err=QString::fromUtf8(p.readAllStandardError());
    return p.exitStatus()==QProcess::NormalExit && p.exitCode()==0;
}
Project makeProject(const QString &path,int w,int h)
{
    Project p; p.setResolution(w,h); p.setFps(25);
    p.setColorMode(ProjectColorMode::Hdr10Pq);
    p.tracks().clear(); Track t; t.type=TrackType::Video;
    Clip c; c.id=QStringLiteral("hdr-fixture"); c.type=ClipType::Video; c.path=path;
    c.timelineStart=0; c.timelineDuration=200000; c.srcIn=0; c.srcOut=200000;
    t.clips<<c; p.tracks()<<t; return p;
}
}
class TestHdrExport: public QObject {
    Q_OBJECT
private slots:
    void packing();
    void rejectsUnsupported();
    void fileExport_data();
    void fileExport();
};
void TestHdrExport::packing()
{
    LinearRec2020Frame f; f.width=20; f.height=2;
    for(int y=0;y<2;++y)for(int x=0;x<20;++x) {
        const auto &c=patches[x/4];
        f.rgbaNits.insert(f.rgbaNits.end(),{float(c.r),float(c.g),float(c.b),1.0f});
    }
    for(auto fmt:{AV_PIX_FMT_YUV420P10LE,AV_PIX_FMT_P010LE}) {
        Frame out=allocFrame(20,2,fmt); QVERIFY(out);
        QString e; QVERIFY2(linearRec2020ToHdr420(f,out.get(),&e),qPrintable(e));
        const int shift=fmt==AV_PIX_FMT_P010LE?6:0;
        for(int i=0;i<5;++i) {
            const auto ref=pqNitsToLimited10(patches[i]); QVERIFY(ref);
            QCOMPARE(le16(out->data[0]+8*i+4)>>shift,ref->y);
            if(shift) {
                QCOMPARE(le16(out->data[1]+8*i+4)>>shift,ref->cb);
                QCOMPARE(le16(out->data[1]+8*i+6)>>shift,ref->cr);
                QCOMPARE(le16(out->data[0]+8*i+4)&63,0);
            } else {
                QCOMPARE(le16(out->data[1]+4*i+2),ref->cb);
                QCOMPARE(le16(out->data[2]+4*i+2),ref->cr);
            }
        }
        QCOMPARE(out->color_trc,AVCOL_TRC_SMPTE2084);
        QCOMPARE(out->chroma_location,AVCHROMA_LOC_LEFT);
    }
    for(double n=0.000001;n<10000;n*=1.12) {
        const double exact=*nitsToPq(n);
        QVERIFY2(std::abs(hdrExportPq(n)-exact)*876<0.5,"PQ lookup exceeds half a code");
    }
    Frame scaled=allocFrame(2,2,AV_PIX_FMT_YUV420P10LE); QVERIFY(scaled);
    LinearRec2020Frame alpha; alpha.width=2;alpha.height=2;
    for(int i=0;i<4;++i) alpha.rgbaNits.insert(alpha.rgbaNits.end(),{1000.f,1000.f,1000.f,0.5f});
    QVERIFY(linearRec2020ToHdr420(alpha,scaled.get()));
    QCOMPARE(le16(scaled->data[0]),pqNitsToLimited10({500,500,500})->y);
    alpha.rgbaNits[0]=std::numeric_limits<float>::quiet_NaN();
    QVERIFY(!linearRec2020ToHdr420(alpha,scaled.get()));
}
void TestHdrExport::rejectsUnsupported()
{
    QTemporaryDir d; QVERIFY(d.isValid());
    Project p=makeProject(QStringLiteral("not-opened.mkv"),320,256);
    ExportSettings s; s.videoCodecId=QStringLiteral("h264");
    const QString path=d.filePath(QStringLiteral("blocked.mp4"));
    const auto rejected = Exporter::run(p,s,path); QVERIFY(!rejected); QVERIFY(rejected.error().contains("HEVC Main 10"));
    QVERIFY(!QFileInfo::exists(path));
    s.videoCodecId=QStringLiteral("h265"); s.gifExport=true;
    QVERIFY(!Exporter::run(p,s,path)); QVERIFY(!QFileInfo::exists(path));
    s.gifExport=false; s.packetSink=std::make_shared<ExportSettings::PacketSink>();
    QVERIFY(!Exporter::run(p,s,path));
}
void TestHdrExport::fileExport_data()
{
    QTest::addColumn<QString>("codec");
    QTest::newRow("x265")<<QStringLiteral("h265");
    QTest::newRow("nvenc")<<QStringLiteral("h265_nvenc");
}
void TestHdrExport::fileExport()
{
    QFETCH(QString,codec);
    const bool nv=codec.endsWith("nvenc");
    if (nv && !qEnvironmentVariableIsSet("DRIFT_REQUIRE_REAL_GPU"))
        QSKIP("NVENC hardware proof is run separately on the real GPU");
    if (!avcodec_find_encoder_by_name(nv?"hevc_nvenc":"libx265"))
        QSKIP("Requested HEVC encoder is absent from this FFmpeg build");
    QVERIFY2(GpuCompositor::isAvailable() && GpuCompositor::supportsHdrFloatCompositing(),"HDR float compositor required");
    const QString ffmpeg=QStandardPaths::findExecutable("ffmpeg"), ffprobe=QStandardPaths::findExecutable("ffprobe");
    QVERIFY(!ffmpeg.isEmpty() && !ffprobe.isEmpty());
    QTemporaryDir temp; QVERIFY(temp.isValid());
    const QString dir=qEnvironmentVariable("DRIFT_E4_OUTPUT_DIR",temp.path());
    QVERIFY(QDir().mkpath(dir));
    const int w=320,h=256,stripe=w/5;
    std::array<Ycbcr10,5> ref;
    for(int i=0;i<5;++i)ref[i]=*pqNitsToLimited10(patches[i]);
    QByteArray raw;
    for(int y=0;y<h;++y)for(int x=0;x<w;++x)addCode(raw,ref[x/stripe].y);
    for(int plane=1;plane<=2;++plane)for(int y=0;y<h/2;++y)for(int x=0;x<w/2;++x)
        addCode(raw,plane==1?ref[x/(stripe/2)].cb:ref[x/(stripe/2)].cr);
    QByteArray frames; for(int i=0;i<5;++i)frames+=raw;
    const QString source=dir+"/hdr-source-"+codec+".mkv", exported=dir+"/hdr-export-"+codec+".mp4";
    QByteArray out; QString err;
    QVERIFY2(runProc(ffmpeg,{"-hide_banner","-loglevel","error","-y","-f","rawvideo","-pix_fmt","yuv420p10le",
        "-s","320x256","-r","25","-i","pipe:0","-vf","setparams=range=limited:color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc",
        "-c:v","ffv1","-threads","2","-color_range","tv","-color_primaries","bt2020","-color_trc","smpte2084","-colorspace","bt2020nc",
        source},frames,out,err),qPrintable(err));
    Project p=makeProject(source,w,h);
    ExportSettings s; s.videoCodecId=codec; s.videoPreset=nv?"p4":"ultrafast"; s.crf=8; s.useBakes=false;
    const auto result = Exporter::run(p,s,exported); QVERIFY2(result.has_value(), qPrintable(result ? QString() : result.error()));
    QVERIFY2(runProc(ffprobe,{"-v","error","-show_streams","-of","json",exported},{},out,err),qPrintable(err));
    const auto streams=QJsonDocument::fromJson(out).object().value("streams").toArray();
    QCOMPARE(streams.size(),2);
    QJsonObject video,audio;
    for(const auto &v:streams) {
        auto o=v.toObject(); if(o.value("codec_type").toString()=="video")video=o; else if(o.value("codec_type").toString()=="audio")audio=o;
    }
    qInfo().noquote()<<QJsonDocument(video).toJson(QJsonDocument::Compact);
    QCOMPARE(video.value("codec_name").toString(),QString("hevc"));
    QCOMPARE(video.value("profile").toString(),QString("Main 10"));
    QCOMPARE(video.value("pix_fmt").toString(),QString("yuv420p10le"));
    QCOMPARE(video.value("color_range").toString(),QString("tv"));
    QCOMPARE(video.value("color_space").toString(),QString("bt2020nc"));
    QCOMPARE(video.value("color_primaries").toString(),QString("bt2020"));
    QCOMPARE(video.value("color_transfer").toString(),QString("smpte2084"));
    QCOMPARE(video.value("width").toInt(),w); QCOMPARE(video.value("height").toInt(),h);
    QCOMPARE(video.value("nb_frames").toString(),QString("5"));
    QCOMPARE(video.value("avg_frame_rate").toString(),QString("25/1"));
    QCOMPARE(video.value("chroma_location").toString(),QString("left"));
    QCOMPARE(audio.value("codec_name").toString(),QString("aac"));
    QVERIFY(std::abs(video.value("duration").toString().toDouble()-0.2)<0.005);
    QVERIFY(std::abs(audio.value("duration").toString().toDouble()-0.2)<0.05);
    QVERIFY2(runProc(ffmpeg,{"-hide_banner","-loglevel","error","-i",exported,"-map","0:v:0","-frames:v","1","-pix_fmt","yuv420p10le","-f","rawvideo","pipe:1"},{},out,err),qPrintable(err));
    QCOMPARE(out.size(),w*h*3);
    // Interior samples avoid chroma edge interpolation. Encode is intentionally lossy;
    // verify actual decoded patches to 10 codes (rather than trusting container labels).
    for(int i=0;i<5;++i) {
        const int x=i*stripe+stripe/2,y=h/2;
        const int ycode=le16(out.constData()+2*(y*w+x));
        const int uc=le16(out.constData()+2*w*h+2*((y/2)*(w/2)+x/2));
        const int vc=le16(out.constData()+2*w*h+w*h/2+2*((y/2)*(w/2)+x/2));
        qInfo()<<"patch"<<i<<"decoded"<<ycode<<uc<<vc<<"reference"<<ref[i].y<<ref[i].cb<<ref[i].cr;
        QVERIFY(std::abs(ycode-ref[i].y)<=10);
        QVERIFY(std::abs(uc-ref[i].cb)<=10);
        QVERIFY(std::abs(vc-ref[i].cr)<=10);
    }
    qInfo().noquote()<<"HDR_EXPORT_PROOF"<<exported;
}
QTEST_MAIN(TestHdrExport)
#include "tst_hdrexport.moc"
