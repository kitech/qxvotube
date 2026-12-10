#include "cxffdec.h"
#include "cxframe.h"
#include "cffhw.h"
#include <stdio.h>
#include <string.h>

// M4-A:get_format 回调(命中 hw pixfmt 才走硬路径;未命中取首个软路格式)
// opaque 指回 decoder,多实例互不串味(旧文件级静态已删)
static AVPixelFormat cxHwGetFormatCb(AVCodecContext* ctx,
                                     const AVPixelFormat* fmts)
{
    CxDecoder* self = (CxDecoder*)ctx->opaque;
    const int cxCurHwPix = (self != 0) ? self->hwPixFmt() : AV_PIX_FMT_NONE;
    if (cxCurHwPix != AV_PIX_FMT_NONE) {
        for (int i = 0; fmts[i] != AV_PIX_FMT_NONE; i++) {
            if (fmts[i] == (AVPixelFormat)cxCurHwPix)
                return (AVPixelFormat)cxCurHwPix;
        }
    }
    for (int i = 0; fmts[i] != AV_PIX_FMT_NONE; i++) {
        const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(fmts[i]);
        if (d != 0 && (d->flags & AV_PIX_FMT_FLAG_HWACCEL) == 0)
            return fmts[i]; // 首个软路格式
    }
    return fmts[0];
}

CxDecoder::CxDecoder()
    : m_ctx(0), m_stream(0), m_frame(0), m_out(0), m_sws(0),
      m_swsW(-1), m_swsH(-1), m_swsPix(-1), m_flushed(false)
      , m_hwLogged(false), m_hwOut(0)
{
}

CxDecoder::~CxDecoder()
{
    close();
}

bool CxDecoder::init(AVStream* s, QString* err, const char* hwPrefer)
{
    m_stream = s;
    if (s == 0 || s->codecpar == 0) {
        if (err) *err = QString("no video stream");
        return false;
    }
    const AVCodec* dec = avcodec_find_decoder(s->codecpar->codec_id);
    if (dec == 0) {
        if (err) *err = QString("decoder not found");
        return false;
    }
    m_ctx = avcodec_alloc_context3(dec);
    if (m_ctx == 0) {
        if (err) *err = QString("alloc ctx failed");
        return false;
    }
    avcodec_parameters_to_context(m_ctx, s->codecpar);
    m_ctx->pkt_timebase = s->time_base; // FFmpeg 7: pts 换算必要

    // M4-A:硬解优先(运行期枚举,按设置筛选);不命中静默落软解(非失败)
    initHw(dec, hwPrefer);
    if (avcodec_open2(m_ctx, dec, 0) < 0) {
        if (err) *err = QString("open decoder failed");
        close();
        return false;
    }
    m_codecName = QString::fromLatin1(dec->name);
    m_frame = av_frame_alloc();
    if (m_frame == 0) {
        if (err) *err = QString("alloc frame failed");
        close();
        return false;
    }
    return true;
}

// M4-A:按 codec + 设置挑硬解;命中则挂 device ctx + get_format 回调
bool CxDecoder::initHw(const AVCodec* dec, const char* prefer)
{
    CxFFHwChoice c;
    if (!cffHwSelect(dec, prefer, &c, &m_hwWhy))
        return false;
    AVBufferRef* dev = 0;
    if (!cffHwDeviceCtxCreate(c.deviceType, &dev))
        return false;
    m_ctx->opaque = this;              // get_format 回调按实例取 pixfmt
    m_ctx->get_format = cxHwGetFormatCb;
    m_ctx->hw_device_ctx = dev;        // 所有权交给解码器 ctx
    m_hw = c;
    return true;
}

void CxDecoder::flush()
{
    if (m_ctx != 0)
        avcodec_flush_buffers(m_ctx);
    if (m_out != 0) {
        av_frame_free(&m_out);
        m_out = 0;
    }
    for (size_t i = 0; i < m_stash.size(); i++)
        av_frame_free(&m_stash[i]);
    m_stash.clear();
    m_flushed = false;
}

void CxDecoder::close()
{
    if (m_hwOut != 0) {
        av_frame_free(&m_hwOut);
        m_hwOut = 0;
    }
    m_hw = CxFFHwChoice();
    m_hwWhy = QString();
    if (m_sws != 0) {
        sws_freeContext(m_sws);
        m_sws = 0;
    }
    m_swsW = m_swsH = m_swsPix = -1;
    if (m_out != 0) {
        av_frame_free(&m_out);
        m_out = 0;
    }
    for (size_t i = 0; i < m_stash.size(); i++)
        av_frame_free(&m_stash[i]);
    m_stash.clear();
    if (m_frame != 0)
        av_frame_free(&m_frame);
    if (m_ctx != 0)
        avcodec_free_context(&m_ctx);
    m_stream = 0;
}

AVFrame* CxDecoder::decode(AVPacket* pkt)
{
    if (m_ctx == 0)
        return 0;
    if (m_out != 0) { // 回收上一次出借的帧
        av_frame_free(&m_out);
        m_out = 0;
    }
    if (!m_stash.empty()) { // 余帧优先
        m_out = m_stash.front();
        m_stash.pop_front();
        return m_out;
    }
    if (pkt != 0) {
        if (m_flushed)
            m_flushed = false; // 正常新包恢复
        if (avcodec_send_packet(m_ctx, pkt) < 0)
            return 0;
    } else {
        // 尾部 drain(仅一次;重复调用立即 0)
        if (m_flushed)
            return 0;
        avcodec_send_packet(m_ctx, 0);
        m_flushed = true;
    }
    while (true) {
        int r = avcodec_receive_frame(m_ctx, m_frame);
        if (r == 0) {
            // M4-A:hw surface(格式非 SW)当场下载;失败丢本帧不毒管线
            bool isHw = (m_hw.deviceType != AV_HWDEVICE_TYPE_NONE) &&
                        av_pix_fmt_desc_get((AVPixelFormat)m_frame->format) != 0 &&
                        (av_pix_fmt_desc_get((AVPixelFormat)m_frame->format)->flags &
                         AV_PIX_FMT_FLAG_HWACCEL) != 0;
            bool ok = false;
            if (isHw) {
                if (m_hwOut == 0)
                    m_hwOut = av_frame_alloc();
                if (m_hwOut != 0) {
                    av_frame_unref(m_hwOut);
                    if (cffHwDownload(m_frame, m_hwOut)) {
                        // M7-fix(mac 取证):下载后的系统内存帧形态(仅首帧)
                        if (!m_hwLogged) {
                            m_hwLogged = true;
                            qWarning("[dec] hw dl fmt=%d -> sw fmt=%d %dx%d",
                                     m_frame->format, m_hwOut->format,
                                     m_hwOut->width, m_hwOut->height);
                        }
                        AVFrame* c = av_frame_clone(m_hwOut);
                        if (c != 0) {
                            m_stash.push_back(c);
                            ok = true;
                        }
                    } else {
                        // 解码器给了 hw 帧却下载失败:记入进程内黑名单,
                        // 本片丢帧继续,下个视频不再选它
                        cffHwMarkFailed(m_hw.deviceType, m_ctx->codec_id);
                        m_hwWhy = QString::fromUtf8("hw 帧下载失败");
                    }
                }
            } else {
                // 探活命中但 get_format 失败 → decoder 内部回软路:
                // 熄火 hw 名(报告真实形态)
                if (m_hw.deviceType != AV_HWDEVICE_TYPE_NONE) {
                    // 设备能建但该 codec 解不动(如本机 cuda):记入失败记忆,
                    // 下个同 codec 视频不再重试
                    cffHwMarkFailed(m_hw.deviceType, m_ctx->codec_id);
                    m_hwWhy = QString::fromUtf8("get_format 回退软解");
                    m_hw = CxFFHwChoice();
                }
                AVFrame* c = av_frame_clone(m_frame);
                if (c != 0) {
                    m_stash.push_back(c);
                    ok = true;
                }
            }
            (void)ok;
            continue;
        }
        break; // EAGAIN / EOF / 错误
    }
    if (!m_stash.empty()) {
        m_out = m_stash.front();
        m_stash.pop_front();
        return m_out;
    }
    return 0;
}

QImage CxDecoder::convert(AVFrame* avf)
{
    if (avf == 0 || avf->width <= 0 || avf->height <= 0)
        return QImage();
    // M7-fix(mac 取证):坏帧/超大帧直接丢,不给 sws 越界机会
    if (avf->width > 8192 || avf->height > 8192 || avf->linesize[0] <= 0) {
        qWarning("[dec] drop bad frame %dx%d ls0=%d",
                 avf->width, avf->height, avf->linesize[0]);
        return QImage();
    }
    int pix = avf->format;
    if (m_sws == 0 || m_swsW != avf->width || m_swsH != avf->height ||
        m_swsPix != pix) {
        m_sws = sws_getCachedContext(m_sws, avf->width, avf->height,
                                     (AVPixelFormat)pix,
                                     avf->width, avf->height,
                                     AV_PIX_FMT_RGB32, SWS_BILINEAR,
                                     0, 0, 0);
        if (m_sws == 0)
            return QImage();
        m_swsW = avf->width;
        m_swsH = avf->height;
        m_swsPix = pix;
    }
    QImage img = cxNewImage(avf->width, avf->height);
    if (img.isNull() || img.bits() == 0)
        return QImage();
    // M7-fix(mac 取证):尺寸/格式变化打一条;崩溃前最后一条即现场
    static int s_logW = -1, s_logH = -1, s_logPix = -1;
    if (s_logW != avf->width || s_logH != avf->height || s_logPix != pix) {
        s_logW = avf->width; s_logH = avf->height; s_logPix = pix;
        qWarning("[dec] frame %dx%d fmt=%d ls0=%d | img %dx%d bpl=%d bits=%p sws=%p",
                 avf->width, avf->height, pix, avf->linesize[0],
                 img.width(), img.height(), img.bytesPerLine(),
                 (void*)img.bits(), (void*)m_sws);
    }
    if (img.bytesPerLine() < img.width() * 4) {
        qWarning("[dec] drop short bpl %d < %d", img.bytesPerLine(),
                 img.width() * 4);
        return QImage();
    }
    uint8_t* dst[4] = { 0, 0, 0, 0 };
    int dstLine[4] = { 0, 0, 0, 0 };
    // mac/libswscale 的 SIMD 输出会写满向量块,紧凑 QImage(w*4) 在行尾/末行越界
    // (竖屏 360x640 末行写越过分配尾页 → EXC_BAD_ACCESS)。改为写带 padding 的
    // 独立缓冲,再逐行拷回 QImage,对所有平台统一规避。
    const int align = 64;
    const int rowBytes = avf->width * 4;
    const int stride = ((rowBytes + align) / align) * align;
    const size_t need = (size_t)stride * (avf->height + 1);
    if (m_swsBuf.size() < need) {
        m_swsBuf.resize(need);
    }
    unsigned char* base = &m_swsBuf[0];
    dst[0] = base;
    dstLine[0] = stride;
    if (sws_scale(m_sws, (const uint8_t* const*)avf->data, avf->linesize, 0,
                  avf->height, dst, dstLine) <= 0) {
        qWarning("[dec] sws_scale rc<=0 %dx%d", avf->width, avf->height);
        return QImage();
    }
    unsigned char* ob = img.bits();
    const int obpl = img.bytesPerLine();
    for (int y = 0; y < avf->height; y++) {
        memcpy(ob + (size_t)y * obpl, base + (size_t)y * stride, rowBytes);
    }
    return img;
}

static long cxTimeToMs(long long pts, AVRational tb)
{
    if (pts == AV_NOPTS_VALUE)
        return -1;
    if (tb.den == 0)
        return -1;
    return (long)(av_rescale_q(pts, tb, AV_TIME_BASE_Q) / 1000);
}

long CxDecoder::framePtsMs(AVFrame* avf) const
{
    if (avf == 0)
        return -1;
    // FFmpeg 7: send 时设 pkt_timebase,receive 出的 pts 即该基
    AVRational tb = (m_ctx != 0) ? m_ctx->pkt_timebase : AVRational();
    if (tb.den == 0 && m_stream != 0)
        tb = m_stream->time_base;
    long long pts = avf->best_effort_timestamp;
    if (pts == AV_NOPTS_VALUE)
        pts = avf->pts;
    return cxTimeToMs(pts, tb);
}

long CxDecoder::frameDurationMs(AVFrame* avf) const
{
    if (avf != 0 && avf->duration > 0 && m_stream != 0 &&
        m_stream->time_base.den != 0)
        return (long)(av_rescale_q(avf->duration, m_stream->time_base,
                                   AV_TIME_BASE_Q) / 1000);
    double fps = 0.0;
    if (m_stream != 0 && m_stream->r_frame_rate.den != 0)
        fps = av_q2d(m_stream->r_frame_rate);
    if (fps <= 0.0)
        fps = 25.0;
    return (long)(1000.0 / fps + 0.5);
}
