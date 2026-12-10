#ifndef CXFFDEC_H
#define CXFFDEC_H

#include "cxff_wrap.h"
#include "cffhw.h"
#include "cxvideo_global.h"
#include <qstring.h>
#include <qimage.h>
#include <deque>
#include <vector>

// M4-A:硬解探活由 initHw 落位;hw 帧当场下载为系统内存帧

// 视频解码 + sws→RGB32 QImage(detail.md §5;"sws 上下文一次缓存")
// 所有权契约:decode() 返回的 AVFrame 在下一次 decode()/flush()/close() 前有效
class CxDecoder {
public:
    CxDecoder();
    ~CxDecoder();

    // stream 提供解码器与时间基;失败返回 false(reason 填 err)
    bool init(AVStream* s, QString* err = 0, const char* hwPrefer = "auto");
    void flush();
    void close();

    // 解码一个包(pkt 由调用方 free);无帧返回 0。
    // pkt=0 → 尾部 drain(仅 avformat 输完 EOS 后调,直到 0)
    AVFrame* decode(AVPacket* pkt);

    // convert(avf) → RGB32 QImage;sws ctx 按 (w,h,pix) 缓存
    QImage convert(AVFrame* avf);

    long framePtsMs(AVFrame* avf) const;
    long frameDurationMs(AVFrame* avf) const;

    const QString& codecName() const { return m_codecName; }
    int width() const { return m_ctx ? m_ctx->width : 0; }
    int height() const { return m_ctx ? m_ctx->height : 0; }

    // M4-A:硬解名("videotoolbox"/"vaapi"/...;未挂 = 0)
    const char* hwName() const { return m_hw.name; }
    // 未挂硬解时给 UI 的原因(空 = 无需说明)
    const QString& hwReason() const { return m_hwWhy; }
    // get_format 回调要挑的格式(0 = 无)
    int hwPixFmt() const { return m_hw.pixFmt; }

private:
    // M4-A:hw 探活 + get_format 挂接(失败静默落软解,false 非致命)
    bool initHw(const AVCodec* dec, const char* prefer);

    AVCodecContext* m_ctx;
    AVStream* m_stream;
    AVFrame* m_frame;      // receive 复用帧
    AVFrame* m_out;        // 交给调用方的当期帧
    SwsContext* m_sws;
    int m_swsW, m_swsH, m_swsPix;
    std::vector<unsigned char> m_swsBuf;  // sws 目标安全缓冲(带行尾/尾部 padding)
    bool m_flushed;
    std::deque<AVFrame*> m_stash;
    QString m_codecName;
    CxFFHwChoice m_hw;      // 选中的硬解(device/pixfmt/name)
    QString m_hwWhy;        // 未挂硬解原因
    bool m_hwLogged;        // hw 下载形态只报一次(避免逐帧刷日志)
    AVFrame* m_hwOut;       // hw 帧下载落地的系统内存帧(复用)
};

#endif // CXFFDEC_H
