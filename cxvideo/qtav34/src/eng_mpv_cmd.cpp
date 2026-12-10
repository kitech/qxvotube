#include "eng_mpv_cmd.h"
#include "compat34.h"
#include "cxvideo_global.h"
#include <qprocess.h>
#include <qtimer.h>
#include <qstring.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

#ifndef _WIN32
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <unistd.h>
#include <errno.h>
#endif

// ── 可用性探测:PATH 上找 mpv 可执行(unix;win32 留 M4)──

#ifndef _WIN32

#include <sys/wait.h>

static bool cxProbeMpvBinaryOnce(QString& outPath)
{
    FILE* fp = popen("command -v mpv 2>/dev/null", "r");
    if (fp == 0)
        return false;
    char buf[512];
    bool found = fgets(buf, sizeof(buf), fp) != 0;
    int rc = pclose(fp);
    (void)rc;
    if (!found)
        return false;
    buf[sizeof(buf) - 1] = 0;
    char* nl = strchr(buf, '\n');
    if (nl != 0)
        *nl = 0;
    if (buf[0] == '\0')
        return false;
    outPath = QString::fromLatin1(buf);
    return true;
}

#else

static bool cxProbeMpvBinaryOnce(QString& outPath)
{
    (void)outPath; // win32 M4 打包阶段再补 PATH 搜索
    return false;  // M1 不宣称可用
}

#endif

bool CXEngineMpvCmd::isAvailable() const
{
    static bool probed = false;
    static QString cached;
    if (!probed) {
        probed = true;
        cxProbeMpvBinaryOnce(cached);
    }
    return !cached.isEmpty();
}

// ── 本 app 设置 → mpv 参数 ──
static QString cxMpvCmdHwdec(const QString& pref)
{
    if (pref == qFromUtf8("off"))
        return qFromUtf8("no");
    if (pref.isEmpty() || pref == qFromUtf8("auto"))
        return qFromUtf8("auto-safe");
    return pref;
}

// ── IPC:mpv --input-ipc-server 单次请求(本地 unix socket)──
#ifndef _WIN32
static bool cxIpcExchange(const QString& sock, const QString& cmd,
                          QString* resp)
{
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    const QByteArray p = qToUtf8(sock);
    if (p.size() <= 0 || p.size() >= (int)sizeof(a.sun_path)) {
        ::close(fd);
        return false;
    }
    memcpy(a.sun_path, p.data(), p.size());
    if (::connect(fd, (struct sockaddr*)&a, sizeof(a)) < 0) {
        ::close(fd);
        return false;
    }
    std::string line(qToUtf8(cmd).data());
    line += '\n';
    if (::write(fd, line.data(), line.size()) < 0) {
        ::close(fd);
        return false;
    }
    std::string buf;
    for (int i = 0; i < 8; ++i) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (::poll(&pfd, 1, 200) <= 0)
            break;
        char tmp[1024];
        const ssize_t n = ::read(fd, tmp, sizeof(tmp));
        if (n <= 0)
            break;
        buf.append(tmp, (size_t)n);
        if (buf.find('\n') != std::string::npos)
            break;
    }
    ::close(fd);
    if (buf.empty())
        return false;
    if (resp != 0)
        *resp = QString::fromUtf8(buf.c_str());
    return true;
}
#endif

// Qt3/Qt4 字符串查找(Qt3 只有 find,Qt4 只有 indexOf)
static int cxStrFind(const QString& s, const QString& sub)
{
#ifdef QT3_BUILD
    return s.find(sub);
#else
    return s.indexOf(sub);
#endif
}

// 取 "data": 的值(字符串/数字/null);容错空白
static bool cxIpcData(const QString& r, QString* val, bool* isNull)
{
    const int k = cxStrFind(r, qFromUtf8("\"data\":"));
    if (k < 0)
        return false;
    int p = k + 7;
    const int n = r.length();
    while (p < n && (r[p] == ' ' || r[p] == '\t'))
        ++p;
    if (r.mid(p, 4) == qFromUtf8("null")) {
        if (isNull) *isNull = true;
        *val = QString();
        return true;
    }
    if (isNull) *isNull = false;
    if (p < n && r[p] == '"') {
        ++p;
        QString s;
        while (p < n) {
            const QChar c = r[p];
            if (c == '\\' && p + 1 < n) {
                s += r[p + 1];
                p += 2;
                continue;
            }
            if (c == '"') {
                ++p;
                break;
            }
            s += c;
            ++p;
        }
        *val = s;
        return true;
    }
    QString s;
    while (p < n && r[p] != ',' && r[p] != '}')
        s += r[p++];
    while (!s.isEmpty() && (s[0] == ' ' || s[0] == '\t'))
        s = s.mid(1);
    while (!s.isEmpty() && (s[s.length() - 1] == ' '
                            || s[s.length() - 1] == '\t'))
        s = s.left(s.length() - 1);
    *val = s;
    return true;
}

// 发命令,只关心 error=success
static bool cxIpcCmd(const QString& sock, const QString& cmd)
{
#ifndef _WIN32
    QString resp;
    if (!cxIpcExchange(sock, cmd, &resp))
        return false;
    return cxStrFind(resp, qFromUtf8("\"error\":\"success\"")) >= 0;
#else
    (void)sock; (void)cmd;
    return false;
#endif
}

static bool cxIpcProp(const QString& sock, const char* prop,
                      QString* val, bool* isNull)
{
#ifndef _WIN32
    QString cmd = qFromUtf8("{\"command\":[\"get_property\",\"")
                  + QString::fromLatin1(prop) + qFromUtf8("\"]}");
    QString resp;
    if (!cxIpcExchange(sock, cmd, &resp))
        return false;
    if (cxStrFind(resp, qFromUtf8("\"error\":\"success\"")) < 0)
        return false;
    return cxIpcData(resp, val, isNull);
#else
    (void)sock; (void)prop; (void)val; (void)isNull;
    return false;
#endif
}

// ── 生命周期 ──

CXEngineMpvCmd::CXEngineMpvCmd()
    : CXEngine(), p_proc(0), m_running(false), m_binPath("mpv")
    , m_ipcPosMs(0), m_ipcDurMs(0)
    , m_tick(0), m_lastPosEmit(-1), m_lastDurEmit(0)
{
    QString path;
    if (cxProbeMpvBinaryOnce(path))
        m_binPath = path;
}

CXEngineMpvCmd::~CXEngineMpvCmd()
{
    killProcess();
    m_url = QString();
}

// 环境旋钮(测试 headless 用;生产无设定时不追加):
// CX_MPV_AO / CX_MPV_VO = 输出后端名(null / alsa / pulse ...)
static void cxMpvCmdAppendArgs(QStringList& args, const QString& hwPref)
{
    // 进程型,输出静默,不抢键盘;播放结束即退出(keep-open=no)
    args += "--no-osc";
    args += "--no-terminal";
    args += "--really-quiet";
    args += "--input-default-bindings=no";
    args += "--input-vo-keyboard=no";
    args += "--pause=no";
    args += "--cache=yes";
    args += "--keep-open=no";
    // 本 app 说了算:不读命令行播放器的全局配置/脚本
    args += "--no-config";
    // 硬解:auto-safe = mpv 白名单逐个试;显式值原样下发
    args += QString("--hwdec=") + cxMpvCmdHwdec(hwPref);
    const char* ao = getenv("CX_MPV_AO");
    if (ao != 0 && ao[0] != '\0')
        args += QString("--ao=") + ao;
    const char* vo = getenv("CX_MPV_VO");
    if (vo != 0 && vo[0] != '\0')
        args += QString("--vo=") + vo;
}

bool CXEngineMpvCmd::open(const QString& url)
{
    if (!isAvailable()) {
        emit noticedError((int)CxErrEngine, QString("mpv binary not found"));
        return false;
    }
    if (m_running)
        killProcess(); // 换源即重启进程

    m_url = url;
    m_running = false;

    QProcess* proc = 0;
    proc = new QProcess(this);

    QStringList args;
    cxMpvCmdAppendArgs(args, m_hwPref);

#ifndef _WIN32
    // IPC:播放信息回读(hwdec-current/宽高/codec/fps)
    {
        char sbuf[128];
        snprintf(sbuf, sizeof(sbuf), "/tmp/qlvotube-mpv-%ld.sock",
                 (long)getpid());
        m_ipcSock = QString::fromLatin1(sbuf);
        ::unlink(sbuf);
        args += QString("--input-ipc-server=") + m_ipcSock;
    }
#endif

    if (p_host != 0) {
        // wid 原生嵌入(与 libmpv 内核同等渲染路)
        char buf[32];
        snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)p_host->winId());
        args += QString("--wid=") + buf;
    }
    args += url;

#ifndef QT3_BUILD
    connect(proc, SIGNAL(finished(int,QProcess::ExitStatus)), this, SLOT(procFinished()));
    proc->start(m_binPath, args);
    bool didStart = (proc->state() != QProcess::NotRunning);
    if (!didStart) {
        // start 未成功(如 binary 缺位);回收
        delete proc;
        emit noticedError((int)CxErrOpenFail, m_url);
        return false;
    }
#else // QT3_BUILD
    // Qt3: QProcess 无独立 program 参数;args[0]=mpv 路径,余为选项
    proc->addArgument(m_binPath);
    const QStringList::Iterator itEnd = args.end();
    for (QStringList::Iterator it = args.begin(); it != itEnd; ++it)
        proc->addArgument(*it);
    connect(proc, SIGNAL(processExited()), this, SLOT(procFinished()));
    if (!proc->start()) {
        delete proc;
        emit noticedError((int)CxErrOpenFail, m_url);
        return false;
    }
#endif

    p_proc = proc;
    m_running = true;
    if (m_tick == 0) {
        m_tick = new QTimer(this);
        connect(m_tick, SIGNAL(timeout()), this, SLOT(procTick()));
    }
    m_lastPosEmit = -1;
    m_lastDurEmit = 0;
    m_tick->start(500);
    emit started(); // 进程已启动(M1 当时无 mpv 内部 loaded 事件;M2 接 IPC 后精化)
    return true;
}

void CXEngineMpvCmd::procFinished()
{
    if (m_tick != 0)
        m_tick->stop();
    m_running = false;
    if (p_proc != 0) {
#ifndef QT3_BUILD
        p_proc->deleteLater();
#else
        delete p_proc; // Qt3: 就地回收 Qt3 QProcess(已退完)
#endif
        p_proc = 0;
    }
    emit finished(); // 播完/退出(进程型最简映射)
}

void CXEngineMpvCmd::killProcess()
{
    if (m_tick != 0)
        m_tick->stop();
#ifndef _WIN32
    if (!m_ipcSock.isEmpty())
        ::unlink(qToUtf8(m_ipcSock).data());
    m_ipcSock = QString();
#endif
    if (p_proc == 0) {
        m_running = false;
        return;
    }
    QProcess* proc = p_proc;
    p_proc = 0;
    m_running = false;
#ifndef QT3_BUILD
    disconnect(proc, SIGNAL(finished(int,QProcess::ExitStatus)), this, SLOT(procFinished()));
    if (proc->state() != QProcess::NotRunning)
        proc->kill();
    proc->waitForFinished(1500);
    delete proc;
#else // QT3_BUILD
    disconnect(proc, SIGNAL(processExited()), this, SLOT(procFinished()));
    proc->tryTerminate();
    delete proc; // Qt3 QProcess 析构会回收残余进程
#endif
}

void CXEngineMpvCmd::close()
{
    killProcess();
    m_url = QString();
    emit stopped();
}

bool CXEngineMpvCmd::play()
{
    // 进程型:已在播;恢复 = 撤 pause
    if (!m_running || m_ipcSock.isEmpty())
        return m_running;
    if (!cxIpcCmd(m_ipcSock, qFromUtf8("{\"command\":[\"set_property\",\"pause\",false]}")))
        return m_running;   // IPC 不可用:保持原状态,不假装
    emit started();
    return true;
}

bool CXEngineMpvCmd::pause()
{
    if (!m_running || m_ipcSock.isEmpty())
        return false;
    if (!cxIpcCmd(m_ipcSock, qFromUtf8("{\"command\":[\"set_property\",\"pause\",true]}")))
        return false;
    emit paused();
    return true;
}

bool CXEngineMpvCmd::seek(long ms)
{
    if (!m_running || m_ipcSock.isEmpty())
        return false;
    if (ms < 0) ms = 0;
    const QString sec = QString::number((double)ms / 1000.0, 'f', 3);
    const QString cmd = qFromUtf8("{\"command\":[\"seek\",")
                        + sec + qFromUtf8(",\"absolute\"]}");
    if (!cxIpcCmd(m_ipcSock, cmd))
        return false;
    m_ipcPosMs = ms;
    emit seekFinished(ms);
    return true;
}

bool CXEngineMpvCmd::setVolume(int pct)
{
    if (!m_running || m_ipcSock.isEmpty())
        return false;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    const QString cmd = qFromUtf8("{\"command\":[\"set_property\",\"volume\",")
                        + QString::number(pct) + qFromUtf8("]}");
    return cxIpcCmd(m_ipcSock, cmd);
}

bool CXEngineMpvCmd::setMute(bool on)
{
    if (!m_running || m_ipcSock.isEmpty())
        return false;
    const QString cmd = qFromUtf8("{\"command\":[\"set_property\",\"mute\",")
                        + (on ? qFromUtf8("true") : qFromUtf8("false"))
                        + qFromUtf8("]}");
    return cxIpcCmd(m_ipcSock, cmd);
}

long CXEngineMpvCmd::position() const
{
    if (!m_running || m_ipcSock.isEmpty())
        return m_ipcPosMs;
    QString s;
    bool nul = false;
    if (cxIpcProp(m_ipcSock, "time-pos", &s, &nul) && !nul) {
        const double t = s.toDouble();
        if (t >= 0.0)
            m_ipcPosMs = (long)(t * 1000.0 + 0.5);
    }
    return m_ipcPosMs;
}

long CXEngineMpvCmd::duration() const
{
    if (!m_running || m_ipcSock.isEmpty())
        return m_ipcDurMs;
    QString s;
    bool nul = false;
    if (cxIpcProp(m_ipcSock, "duration", &s, &nul) && !nul) {
        const double t = s.toDouble();
        if (t > 0.0)
            m_ipcDurMs = (long)(t * 1000.0 + 0.5);
    }
    return m_ipcDurMs;
}

bool CXEngineMpvCmd::stop()
{
    if (!m_running)
        return false;
    killProcess();
    emit stopped();
    return true;
}

CxVideoInfo CXEngineMpvCmd::videoInfo() const
{
    CxVideoInfo info = m_info;
    info.url = m_url;
    if (!m_running || m_ipcSock.isEmpty())
        return info;

    QString s;
    bool nul = false;
    if (cxIpcProp(m_ipcSock, "hwdec-current", &s, &nul)) {
        if (nul || s.isEmpty() || s == qFromUtf8("no")) {
            info.hw = QString();
            info.hwReason = QString::fromUtf8("mpv hwdec 未启用或已回落");
        } else {
            info.hw = s;
            info.hwReason = QString();
        }
    }
    if (cxIpcProp(m_ipcSock, "video-params/w", &s, &nul) && !nul) {
        const int w = s.toInt();
        if (w > 0) info.width = w;
    }
    if (cxIpcProp(m_ipcSock, "video-params/h", &s, &nul) && !nul) {
        const int h = s.toInt();
        if (h > 0) info.height = h;
    }
    if (cxIpcProp(m_ipcSock, "video-codec", &s, &nul) && !nul && !s.isEmpty())
        info.codec = s;
    if (cxIpcProp(m_ipcSock, "container-fps", &s, &nul) && !nul) {
        const double f = s.toDouble();
        if (f > 0.01) info.fps = f;
    }
    m_info = info;
    return info;
}

void CXEngineMpvCmd::procTick()
{
    if (!m_running)
        return;
    const long p = position();
    if (p != m_lastPosEmit) {
        m_lastPosEmit = p;
        emit positionChanged(p);
    }
    const long d = duration();
    if (d > 0 && d != m_lastDurEmit) {
        m_lastDurEmit = d;
        emit durationChanged(d);
    }
}
