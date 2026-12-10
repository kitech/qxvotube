#include "cffhw.h"
#include <stdio.h>
#include <string.h>
#include <vector>
#include <utility>
#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

// 探测期临时静音 stderr:libvdpau/libva/AMF/OpenCL 会直接往 fd 2 打,
// av_log 级别管不到;窗口只覆盖设备创建,结束即恢复。
class CxStderrSilencer
{
public:
    CxStderrSilencer() : m_saved(-1)
    {
        fflush(stderr);
#ifdef _WIN32
        m_saved = _dup(2);
        const int fd = _open("NUL", _O_WRONLY);
        if (fd >= 0) { _dup2(fd, 2); _close(fd); }
#else
        m_saved = dup(2);
        const int fd = ::open("/dev/null", O_WRONLY);
        if (fd >= 0) { dup2(fd, 2); close(fd); }
#endif
    }
    ~CxStderrSilencer()
    {
        if (m_saved >= 0) {
#ifdef _WIN32
            _dup2(m_saved, 2);
            _close(m_saved);
#else
            dup2(m_saved, 2);
            close(m_saved);
#endif
        }
        fflush(stderr);
    }
private:
    int m_saved;
};

// 偏好序:通用性优先,未列出的类型排最后(不排除新后端)
static int cffHwRank(int t)
{
    static const int kOrder[] = {
        AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
        AV_HWDEVICE_TYPE_D3D11VA,
        AV_HWDEVICE_TYPE_DXVA2,
        AV_HWDEVICE_TYPE_CUDA,
        AV_HWDEVICE_TYPE_VAAPI,
        AV_HWDEVICE_TYPE_QSV,
        AV_HWDEVICE_TYPE_VDPAU,
        AV_HWDEVICE_TYPE_VULKAN,
        AV_HWDEVICE_TYPE_DRM,
        AV_HWDEVICE_TYPE_OPENCL
    };
    for (int i = 0; i < (int)(sizeof(kOrder) / sizeof(kOrder[0])); ++i)
        if (kOrder[i] == t) return i;
    return 1000;
}

// 失败记忆:仅进程内,重启重新探测
static std::vector<std::pair<int, int> >& cffHwBad()
{
    static std::vector<std::pair<int, int> > v;
    return v;
}

void cffHwMarkFailed(int deviceType, int codecId)
{
    std::vector<std::pair<int, int> >& v = cffHwBad();
    for (size_t i = 0; i < v.size(); ++i)
        if (v[i].first == deviceType && v[i].second == codecId)
            return;
    v.push_back(std::make_pair(deviceType, codecId));
}

static bool cffHwIsFailed(int deviceType, int codecId)
{
    const std::vector<std::pair<int, int> >& v = cffHwBad();
    for (size_t i = 0; i < v.size(); ++i)
        if (v[i].first == deviceType && v[i].second == codecId)
            return true;
    return false;
}

// 设备+格式不可用(与 codec 无关):进程内不再重复探测
static std::vector<std::pair<int, int> >& cffHwBadDev()
{
    static std::vector<std::pair<int, int> > v;
    return v;
}

static bool cffHwDevBad(int deviceType, int pixFmt)
{
    const std::vector<std::pair<int, int> >& v = cffHwBadDev();
    for (size_t i = 0; i < v.size(); ++i)
        if (v[i].first == deviceType && v[i].second == pixFmt)
            return true;
    return false;
}

static void cffHwDevMarkBad(int deviceType, int pixFmt)
{
    std::vector<std::pair<int, int> >& v = cffHwBadDev();
    for (size_t i = 0; i < v.size(); ++i)
        if (v[i].first == deviceType && v[i].second == pixFmt)
            return;
    v.push_back(std::make_pair(deviceType, pixFmt));
}

bool cffHwDeviceCtxCreate(int deviceType, AVBufferRef** dev)
{
    *dev = 0;
    if (deviceType == AV_HWDEVICE_TYPE_NONE)
        return false;
    if (av_hwdevice_ctx_create(dev, (AVHWDeviceType)deviceType, 0, 0, 0) < 0)
        return false;
    return *dev != 0;
}

// 设备创建后真实建一次 hwframe ctx:只看 device 会误报(cuda 能建不能解)
static bool cffHwUsable(int deviceType, int pixFmt)
{
    AVBufferRef* dev = 0;
    if (!cffHwDeviceCtxCreate(deviceType, &dev)) {
        cffHwDevMarkBad(deviceType, AV_PIX_FMT_NONE);
        return false;
    }
    bool ok = false;
    AVBufferRef* fr = av_hwframe_ctx_alloc(dev);
    if (fr != 0) {
        AVHWFramesContext* fc = (AVHWFramesContext*)fr->data;
        fc->format = (AVPixelFormat)pixFmt;
        fc->sw_format = AV_PIX_FMT_NV12;
        fc->width = 64;
        fc->height = 64;
        ok = av_hwframe_ctx_init(fr) >= 0;
        av_buffer_unref(&fr);
    }
    av_buffer_unref(&dev);
    return ok;
}

QStringList cffHwNames()
{
    // 进程内只探测一次(设置页反复打开不再重试/刷日志)
    static bool probed = false;
    static QStringList cached;
    if (probed)
        return cached;
    probed = true;

    CxStderrSilencer quiet;
    QStringList out;
    AVHWDeviceType t = AV_HWDEVICE_TYPE_NONE;
    while ((t = av_hwdevice_iterate_types(t)) != AV_HWDEVICE_TYPE_NONE) {
        const char* n = av_hwdevice_get_type_name(t);
        if (n == 0)
            continue;
        if (cffHwDevBad((int)t, AV_PIX_FMT_NONE))
            continue;
        AVBufferRef* dev = 0;
        if (!cffHwDeviceCtxCreate((int)t, &dev)) {
            cffHwDevMarkBad((int)t, AV_PIX_FMT_NONE);
            continue;
        }
        av_buffer_unref(&dev);
        out << QString::fromLatin1(n);
    }
    cached = out;
    return cached;
}

bool cffHwSelect(const AVCodec* dec, const char* prefer,
                 CxFFHwChoice* out, QString* why)
{
    if (out == 0)
        return false;
    *out = CxFFHwChoice();
    if (why != 0)
        *why = QString();
    if (dec == 0) {
        if (why) *why = QString::fromUtf8("无解码器");
        return false;
    }
    const bool wantAuto = (prefer == 0 || prefer[0] == '\0'
                           || strcmp(prefer, "auto") == 0);
    if (!wantAuto && strcmp(prefer, "off") == 0) {
        if (why) *why = QString::fromUtf8("已关闭");
        return false;
    }
    int wantType = AV_HWDEVICE_TYPE_NONE;
    if (!wantAuto) {
        wantType = av_hwdevice_find_type_by_name(prefer);
        if (wantType == AV_HWDEVICE_TYPE_NONE) {
            if (why) *why = QString::fromUtf8("未知后端 %1")
                                .arg(QString::fromLatin1(prefer));
            return false;
        }
    }

    struct Cand { int dev; int pix; };
    std::vector<Cand> c;
    for (int i = 0;; ++i) {
        const AVCodecHWConfig* cfg = avcodec_get_hw_config(dec, i);
        if (cfg == 0)
            break;
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) == 0)
            continue;
        if (cfg->device_type == AV_HWDEVICE_TYPE_NONE)
            continue;
        if (!wantAuto && (int)cfg->device_type != wantType)
            continue;
        if (cffHwIsFailed((int)cfg->device_type, dec->id))
            continue;
        if (cffHwDevBad((int)cfg->device_type, (int)cfg->pix_fmt)
            || cffHwDevBad((int)cfg->device_type, AV_PIX_FMT_NONE))
            continue;
        Cand x;
        x.dev = (int)cfg->device_type;
        x.pix = (int)cfg->pix_fmt;
        c.push_back(x);
    }
    if (c.empty()) {
        if (why) {
            if (!wantAuto)
                *why = QString::fromUtf8("codec %1 不支持 %2").arg(
                           QString::fromLatin1(dec->name),
                           QString::fromLatin1(prefer));
            else
                *why = QString::fromUtf8("codec %1 不支持硬解").arg(
                           QString::fromLatin1(dec->name));
        }
        return false;
    }
    // 偏好序(插入排序,候选很少)
    for (size_t i = 1; i < c.size(); ++i) {
        Cand k = c[i];
        size_t j = i;
        while (j > 0 && cffHwRank(c[j - 1].dev) > cffHwRank(k.dev)) {
            c[j] = c[j - 1];
            --j;
        }
        c[j] = k;
    }
    {
        CxStderrSilencer quiet;
        for (size_t i = 0; i < c.size(); ++i) {
            if (!cffHwUsable(c[i].dev, c[i].pix)) {
                cffHwDevMarkBad(c[i].dev, c[i].pix);
                continue;
            }
            out->deviceType = c[i].dev;
            out->pixFmt = c[i].pix;
            out->name = av_hwdevice_get_type_name((AVHWDeviceType)c[i].dev);
            return true;
        }
    }
    if (why) {
        *why = QString::fromUtf8("%1 设备不可用").arg(QString::fromLatin1(
                   av_hwdevice_get_type_name((AVHWDeviceType)c[0].dev)));
    }
    return false;
}

bool cffHwDownload(AVFrame* src, AVFrame* dst)
{
    if (src == 0 || dst == 0)
        return false;
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get((AVPixelFormat)src->format);
    if (d == 0 || (d->flags & AV_PIX_FMT_FLAG_HWACCEL) == 0)
        return false;
    // 目标用该 hw 帧声明的软格式(NV12 / P010 ...);NV12 只作兜底,
    // 否则 macOS HEVC 10bit(VT 出 P010)下载会失败
    int swFmt = AV_PIX_FMT_NV12;
    if (src->hw_frames_ctx != 0) {
        const AVHWFramesContext* fc =
            (const AVHWFramesContext*)src->hw_frames_ctx->data;
        if (fc != 0 && fc->sw_format != AV_PIX_FMT_NONE)
            swFmt = fc->sw_format;
    }
    dst->format = (AVPixelFormat)swFmt;
    if (av_hwframe_transfer_data(dst, src, 0) < 0)
        return false;
    dst->pts = src->pts;
    dst->best_effort_timestamp = src->best_effort_timestamp;
    dst->duration = src->duration;
    return true;
}
