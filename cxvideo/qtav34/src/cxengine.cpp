#include "compat34.h"
#include "cxengine.h"
#include "eng_mpv.h"
#include "eng_mpv_cmd.h"
#include "eng_ffmpeg.h"

// 探测顺序:ffmpeg(自研,M2)→ libmpv(dlopen)→ cmdmpv
// (libmpv 与 cmdmpv 分引擎实现;默认取控制能力完整的进程内引擎)
CXEngine* cxEngineCreateFor(CxEngineType type)
{
#ifdef WITH_CX_ENGINE_MPV
    if (type == CxEngineMpv) {
        CXEngineMpv* m = new CXEngineMpv();
        if (m->isAvailable())
            return m;
        delete m;
        return 0;
    }
#endif
    if (type == CxEngineMpvCmd) {
        CXEngineMpvCmd* c = new CXEngineMpvCmd();
        if (c->isAvailable())
            return c;
        delete c;
        return 0;
    }
#ifdef WITH_CX_ENGINE_FFMPEG
    if (type == CxEngineFfmpeg) {
        CXEngineFfmpeg* f = new CXEngineFfmpeg();
        if (f->isAvailable())
            return f;
        delete f;
        return 0;
    }
#endif
    return 0; // 其余未知类型 / 未编入内核
}

CXEngine* cxEngineCreateDefault()
{
    // 1) ffmpeg 自研内核:解码+渲染全在进程内,暂停/seek/字幕/缓冲可控,
    //    且渲染由自绘输出后端独占窗口(不与 --wid 抢画面)
#ifdef WITH_CX_ENGINE_FFMPEG
    {
        CXEngineFfmpeg* f = new CXEngineFfmpeg();
        if (f->isAvailable())
            return f;
        delete f;
    }
#endif
    // 2) libmpv:dlopen 内嵌
#ifdef WITH_CX_ENGINE_MPV
    {
        CXEngineMpv* m = new CXEngineMpv();
        if (m->isAvailable())
            return m;
        delete m;
    }
#endif
    // 3) cmdmpv:mpv 命令行子进程(--wid 原生窗;控制走 IPC)
    {
        CXEngineMpvCmd* c = new CXEngineMpvCmd();
        if (c->isAvailable())
            return c;
        delete c;
    }
    return 0;
}

QStringList cxAvailableEngines()
{
    QStringList l;
    l << qFromUtf8("auto");
    CXEngine* e = cxEngineCreateFor(CxEngineFfmpeg);
    if (e != 0) { l << qFromUtf8("ffmpeg"); delete e; }
    e = cxEngineCreateFor(CxEngineMpv);
    if (e != 0) { l << qFromUtf8("mpv"); delete e; }
    e = cxEngineCreateFor(CxEngineMpvCmd);
    if (e != 0) { l << qFromUtf8("mpv-cmd"); delete e; }
    return l;
}

CXEngine* cxEngineCreatePreferred(const QString& pref)
{
    if (pref.isEmpty() || pref == qFromUtf8("auto"))
        return cxEngineCreateDefault();
    if (pref == qFromUtf8("ffmpeg"))
        return cxEngineCreateFor(CxEngineFfmpeg);
    if (pref == qFromUtf8("mpv"))
        return cxEngineCreateFor(CxEngineMpv);
    if (pref == qFromUtf8("mpv-cmd"))
        return cxEngineCreateFor(CxEngineMpvCmd);
    return 0;
}
