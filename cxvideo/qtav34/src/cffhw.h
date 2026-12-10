#ifndef CXFFHW_H
#define CXFFHW_H

#include "cxff_wrap.h"
#include <qstring.h>
#include <qstringlist.h>

// M4-A:ffmpeg 硬解探活 + hw 帧下载(detail.md §7.6)
// 运行期枚举 libavutil 编入的 hw device,按 codec 的 avcodec_get_hw_config
// 过滤;任一不可用静默落软解(现路径零改动)。

struct CxFFHwChoice {
    int deviceType;   // AVHWDeviceType;AV_HWDEVICE_TYPE_NONE = 无
    int pixFmt;       // get_format 要挑的解码帧格式
    const char* name; // av_hwdevice_get_type_name();无 = 0
    CxFFHwChoice()
        : deviceType(AV_HWDEVICE_TYPE_NONE), pixFmt(AV_PIX_FMT_NONE), name(0) {}
};

// 按 codec + 设置挑硬解:prefer = "auto"/"off"/AVHWDeviceType 名。
// 设备创建 + 64x64 hwframe 初始化都通过才返回 true。
// why 非空时填不可用原因(给详情页如实显示)。
bool cffHwSelect(const AVCodec* dec, const char* prefer,
                 CxFFHwChoice* out, QString* why);

// 创建 hwdevice ctx;失败 false(调用方落软解)
bool cffHwDeviceCtxCreate(int deviceType, AVBufferRef** dev);

// 本机可创建设备的后端名(设置页候选用)
QStringList cffHwNames();

// hw 帧 → 系统内存帧(dst 已 alloc 的空帧);成功 true
bool cffHwDownload(AVFrame* src, AVFrame* dst);

// 进程内记一次解码/下载失败:后续同 (codec, device) 直接跳过
void cffHwMarkFailed(int deviceType, int codecId);

#endif // CXFFHW_H
