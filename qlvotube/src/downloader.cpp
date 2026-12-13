#include "downloader.h"

#include <qapplication.h>
#include <qdatetime.h>
#include <qdir.h>
#include <qfile.h>
#include <qprocess.h>
#include <qstringlist.h>
#include <stdio.h>

namespace {

QString sanitizeName(const QString& s)
{
    QString t;
    for (int i = 0; i < (int)s.length() && t.length() < 80; ++i) {
        const QChar c = s[i];
        if (c == QChar('/') || c == QChar('\\') || c == QChar(':')
            || c == QChar('*') || c == QChar('?') || c == QChar('"')
            || c == QChar('<') || c == QChar('>') || c == QChar('|'))
            continue;
        t += c;
    }
    t = qTrim(t);
    return t.isEmpty() ? qFromUtf8("video") : t;
}

static QString downloadDirDefault()
{
#ifdef QT3_BUILD
    const QString home = QDir::homeDirPath();
#else
    const QString home = QDir::homePath();
#endif
    return QDir(home).filePath(qFromUtf8("Downloads/qlvotube"));
}

} // namespace

Downloader::Downloader(QObject* parent)
    : QObject(parent), m_proc(0), m_durMs(0), m_lastOutMs(0), m_lastPct(-1),
      m_audioOnly(false), m_inputSawVideo(false), m_inputSawAudio(false)
{
}

Downloader::~Downloader() { cancel(); }

bool Downloader::start(const QString& url, const QString& title, long durationMs,
                       ProgressFn onPct, DoneFn onDone, const QString& outDir,
                       const QString& referer, const QString& ua,
                       const QString& proxy,
                       bool audioOnly)
{
    if (m_proc != 0) return false;   // 并发 1
    if (url.isEmpty()) return false;
    QString dir = outDir.isEmpty() ? defaultDownloadDir() : outDir;
    QDir d(dir);
    if (!d.exists()) d.mkdir(dir);
    QString ext = qFromUtf8(".mp4");
    if (audioOnly) {
        const QString u = qToLower(url);
        if (qIndexOf(u, qFromUtf8(".webm")) >= 0 || qIndexOf(u, qFromUtf8("mime=audio/webm")) >= 0)
            ext = qFromUtf8(".webm");
        else if (qIndexOf(u, qFromUtf8(".mp3")) >= 0)
            ext = qFromUtf8(".mp3");
        else
            ext = qFromUtf8(".m4a");
    }
    QString out = dir + QChar('/') + sanitizeName(title) + ext;
    /* 同名避开覆盖 */
    if (QFile::exists(out)) {
        for (int i = 2; i < 1000; ++i) {
            QString cand = dir + QChar('/') + sanitizeName(title)
                         + qFromUtf8(" (%1)").arg(i) + ext;
            if (!QFile::exists(cand)) { out = cand; break; }
        }
    }

    m_out = out;
    m_durMs = durationMs;
    m_lastOutMs = 0;
    m_lastPct = -1;
    m_errTail = QString();
    m_audioOnly = audioOnly;
    m_inputSawVideo = false;
    m_inputSawAudio = false;
    m_onPct = onPct;
    m_onDone = onDone;

    QStringList args;
    args << qFromUtf8("ffmpeg")
         << qFromUtf8("-nostdin") << qFromUtf8("-y");
    if (!ua.isEmpty())
        args << qFromUtf8("-user_agent") << ua;
    if (!referer.isEmpty())
        args << qFromUtf8("-headers")
             << qFromUtf8("Referer: %1\r\n").arg(referer);
    if (!proxy.isEmpty())
        args << qFromUtf8("-http_proxy") << proxy;
    args << qFromUtf8("-i") << url;
    if (m_audioOnly)
        args << qFromUtf8("-vn") << qFromUtf8("-c:a") << qFromUtf8("copy");
    else
        args << qFromUtf8("-c") << qFromUtf8("copy");
    args << qFromUtf8("-progress") << qFromUtf8("pipe:1")
         << qFromUtf8("-nostats")
         << out;
#ifdef QT3_BUILD
    QProcess* p = new QProcess(this);
    p->setArguments(args);              /* Qt3: args[0]=程序 */
    QObject::connect(p, SIGNAL(readyReadStdout()), this, SLOT(onProgressData()));
    QObject::connect(p, SIGNAL(readyReadStderr()), this, SLOT(onProgressData()));
    QObject::connect(p, SIGNAL(processExited()), this, SLOT(onExited()));
    if (!p->start()) { delete p; return false; }
#else
    QProcess* p = new QProcess(this);
    p->setProcessChannelMode(QProcess::SeparateChannels);
    QObject::connect(p, SIGNAL(readyReadStandardOutput()), this, SLOT(onProgressData()));
    QObject::connect(p, SIGNAL(readyReadStandardError()), this, SLOT(onProgressData()));
    QObject::connect(p, SIGNAL(finished(int, QProcess::ExitStatus)),
                     this, SLOT(onExited()));
    p->start(args.first(), args.mid(1));
    if (!p->waitForStarted(3000)) { delete p; return false; }
#endif
    m_proc = p;
    emitPct(0);
    return true;
}

QString Downloader::defaultDownloadDir()
{
    return downloadDirDefault();
}

void Downloader::cancel()
{
    if (m_proc == 0) return;
    QProcess* p = m_proc;
    m_proc = 0;
#ifdef QT3_BUILD
    if (p->isRunning()) p->kill();
    p->disconnect(this);
    p->deleteLater();
#else
    if (p->state() != QProcess::NotRunning) p->kill();
    p->disconnect(this);
    p->deleteLater();
#endif
}

void Downloader::emitPct(int pct)
{
    if (pct == m_lastPct) return;
    m_lastPct = pct;
    if (m_onPct) m_onPct(pct);
}

static void probeStreamsLocal(const QString& path, bool* hasVideo, bool* hasAudio, bool* ok)
{
    if (hasVideo) *hasVideo = false;
    if (hasAudio) *hasAudio = false;
    if (ok) *ok = false;
#ifndef QT3_BUILD
    QStringList args;
    args << qFromUtf8("ffprobe")
         << qFromUtf8("-v") << qFromUtf8("error")
         << qFromUtf8("-show_entries") << qFromUtf8("stream=codec_type")
         << qFromUtf8("-of") << qFromUtf8("default=nw=1:nk=1")
         << path;
    QProcess p;
    p.start(args.first(), args.mid(1));
    if (!p.waitForFinished(5000)) {
        p.kill();
        return;
    }
    const QByteArray out = p.readAllStandardOutput() + p.readAllStandardError();
    const QString txt = QString::fromLocal8Bit(out);
    const QStringList lines = txt.split(QChar('\n'));
    for (int i = 0; i < (int)lines.size(); ++i) {
        const QString line = qToLower(qTrim(lines[i]));
        if (line == qFromUtf8("video")) { if (hasVideo) *hasVideo = true; if (ok) *ok = true; }
        else if (line == qFromUtf8("audio")) { if (hasAudio) *hasAudio = true; if (ok) *ok = true; }
    }
#else
    (void)path;
#endif
}

void Downloader::onProgressData()
{
    if (m_proc == 0) return;
    QByteArray buf;
#ifdef QT3_BUILD
    buf = m_proc->readStdout();
    const QByteArray err = m_proc->readStderr();
#else
    buf = m_proc->readAllStandardOutput();
    const QByteArray err = m_proc->readAllStandardError();
#endif
    if (!err.isEmpty()) {
        const QString e = QString::fromUtf8(err);
        m_errTail += e;
        if (m_errTail.length() > 2000) m_errTail = m_errTail.right(2000);
        /* 运行时自验证:从 ffmpeg 日志识别输入流是否含视频/音频 */
        if (qIndexOf(e, qFromUtf8("Video:")) >= 0)
            m_inputSawVideo = true;
        if (qIndexOf(e, qFromUtf8("Audio:")) >= 0)
            m_inputSawAudio = true;
    }
    if (buf.isEmpty()) return;
    const QString txt = QString::fromUtf8(buf);
    int at = 0;
    while ((at = qIndexOf(txt, qFromUtf8("out_time_ms="), at)) >= 0) {
        at += 12;
        const int eol = qIndexOf(txt, qFromUtf8("\n"), at);
        const QString num = (eol > 0) ? qSimplified(txt.mid(at, eol - at))
                                      : qSimplified(txt.mid(at));
        bool ok = false;
        const long long us = num.toLongLong(&ok);
        if (!ok) continue;
        m_lastOutMs = (long)(us / 1000);
        if (m_durMs > 0) {
            int pct = (int)(us / 1000 * 100 / m_durMs);
            if (pct < 0) pct = 0;
            if (pct > 99) pct = 99;      /* 100 留给进程正常退出 */
            emitPct(pct);
        } else {
            emitPct(-1);                 /* 未知时长:未定态 */
        }
    }
}

void Downloader::onExited()
{
    if (m_proc == 0) return;
    QProcess* p = m_proc;
    m_proc = 0;
    bool ok = false;
#ifdef QT3_BUILD
    ok = p->normalExit() && p->exitStatus() == 0;
#else
    ok = p->exitStatus() == QProcess::NormalExit && p->exitCode() == 0;
#endif
    p->disconnect(this);
    p->deleteLater();
    /* ffmpeg 对“源提前 EOF”按正常结束返回 0:用 progress 校验完整性. */
    QString shortErr;
    if (ok && m_durMs > 0 && m_lastOutMs > 0) {
        const long long tol = (m_durMs / 50 > 10000) ? (m_durMs / 50) : 10000;
        if ((long long)m_lastOutMs + tol < (long long)m_durMs) {
            ok = false;
            shortErr = QString::fromUtf8("下载不完整: %1s/%2s")
                           .arg(m_lastOutMs / 1000).arg(m_durMs / 1000);
        }
    }
    fprintf(stderr, "[download] out=%lds expected=%lds ok=%d file=%s\n",
            m_lastOutMs / 1000, m_durMs / 1000, ok ? 1 : 0,
            qToUtf8(m_out).data());
    if (ok) {
        emitPct(100);
        finish(true, QString());
    } else {
        emitPct(-2);
        QString err = shortErr.isEmpty() ? qTrim(m_errTail) : shortErr;
        if (err.length() > 300) err = err.right(300);
        finish(false, err.isEmpty() ? qFromUtf8("ffmpeg exit != 0") : err);
    }
}

void Downloader::finish(bool ok, const QString& err)
{
    QString verifyMsg;
    if (ok && m_audioOnly) {
        bool outHasVideo = false;
        bool outHasAudio = false;
        bool probeOk = false;
        probeStreamsLocal(m_out, &outHasVideo, &outHasAudio, &probeOk);
        if (m_inputSawVideo)
            verifyMsg = qFromUtf8("验证:输入含视频流(合流源抽音,可能已下载视频数据)");
        else if (m_inputSawAudio)
            verifyMsg = qFromUtf8("验证:输入未见视频流,仅见音频流");
        else
            verifyMsg = qFromUtf8("验证:未从ffmpeg日志识别到输入流类型");
        if (probeOk) {
            if (outHasVideo)
                verifyMsg += qFromUtf8(";输出含视频(异常)");
            else if (outHasAudio)
                verifyMsg += qFromUtf8(";输出仅音频");
            else
                verifyMsg += qFromUtf8(";输出流类型未知");
        }
        fprintf(stderr, "[QLVOTUBE][audio-only-verify] %s out=%s\n",
                qToUtf8(verifyMsg).data(), qToUtf8(m_out).data());
    }
    if (m_onDone) {
        DoneFn cb = m_onDone;
        m_onDone = DoneFn();
        m_onPct = ProgressFn();
        cb(ok, m_out, verifyMsg.isEmpty() ? err : (err.isEmpty() ? verifyMsg : (err + qFromUtf8(" | ") + verifyMsg)));
    }
}
