#ifndef CXENGMPVCMD_H
#define CXENGMPVCMD_H

#include "cxengine.h"

// cmdmpv 内核:mpv 命令行子进程(与 libmpv 内核分引擎实现)
// - 探测顺序在 cxengine 工厂里优先于 libmpv(用户要求)
// - QProcess 生命周期映射:启动→started,退出(播放结束)→finished
// - M1 范围:进程级开/停可控;play 内步进暂停/seek/音量等走后续 IPC 扩展(M2)

#include <qstring.h>

class QProcess;
class QTimer;

class CXEngineMpvCmd : public CXEngine {
    Q_OBJECT
public:
    const char* name() const { return "mpv-cmd"; }
    bool isAvailable() const;

    bool open(const QString& url);
    void setHwPreference(const QString& p) { m_hwPref = p; }
    void close();
    bool play();           // IPC:set pause no
    bool pause();          // IPC:set pause yes
    bool stop();
    bool seek(long ms);    // IPC:seek absolute
    bool setRate(double) { return false; }
    bool setVolume(int pct); // IPC:set volume
    bool setMute(bool on);   // IPC:set mute
    long position() const;   // IPC:time-pos(缓存)
    long duration() const;   // IPC:duration(缓存)
    // IPC 回读(hwdec-current/宽高/codec/fps);无 IPC 返回缓存(空)
    CxVideoInfo videoInfo() const;

    ~CXEngineMpvCmd();

private slots:
    void procFinished();
    void procTick();       // IPC 轮询进度(500ms)

private:
    CXEngineMpvCmd();
    void killProcess();
    friend CXEngine* cxEngineCreateDefault();
    friend CXEngine* cxEngineCreateFor(CxEngineType type);

    QProcess* p_proc; // 仅在 cpp 中析构(头部此前定义)
    bool m_running;
    QString m_binPath;
    QString m_hwPref;     // 硬解偏好("auto"/"off"/API 名)
    QString m_ipcSock;    // --input-ipc-server 路径(unix)
    mutable CxVideoInfo m_info; // IPC 回读缓存
    mutable long m_ipcPosMs;    // time-pos 缓存
    mutable long m_ipcDurMs;    // duration 缓存
    QTimer* m_tick;             // 进度轮询
    long m_lastPosEmit;
    long m_lastDurEmit;
};

#endif // CXENGMPVCMD_H
