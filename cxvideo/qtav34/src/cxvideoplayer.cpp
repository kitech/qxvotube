#include "cxvideoplayer.h"
#include "cxengine.h"
#ifdef WITH_CX_ENGINE_FFMPEG
#include "eng_ffmpeg.h"
#endif

CXVideoPlayer::CXVideoPlayer(QObject* parent)
    : QObject(parent)
    , m_engine(0)
    , m_state(CxStopped)
    , m_rate(1.0)
    , m_volume(100)
    , m_muted(false)
{
}

CXVideoPlayer::~CXVideoPlayer()
{
    unwireEngine();
    close();
}

bool CXVideoPlayer::setEngine(CxEngineType type)
{
    unwireEngine();
    m_engine = 0;
    if (type == CxEngineAuto)
        m_engine = cxEngineCreateDefault();
    else
        m_engine = cxEngineCreateFor(type);
    wireEngine();
    if (m_engine) m_engine->setNetOptions(m_net);
    if (m_engine && !m_hwPref.isEmpty())
        m_engine->setHwPreference(m_hwPref);
    return m_engine != 0;
}

void CXVideoPlayer::setNetOptions(const CxNetOptions& o)
{
    m_net = o;
    if (m_engine) m_engine->setNetOptions(o);
}

void CXVideoPlayer::setHwPreference(const QString& p)
{
    m_hwPref = p;
    if (m_engine) m_engine->setHwPreference(p);
}

void CXVideoPlayer::setRenderer(CXVideoRenderer* r){
    if (m_engine != 0)
        m_engine->setRenderer(r);
}

void CXVideoPlayer::setHostWidget(QWidget* w)
{
    if (m_engine != 0)
        m_engine->setHostWidget(w);
}

bool CXVideoPlayer::open(const QString& url)
{
    setState(CxStopped);
    m_rate = 1.0;
    m_volume = 100;
    m_muted = false;
    if (m_engine == 0) {
        emit noticedError(CxErrEngine, "no engine available");
        return false;
    }
    bool ok = m_engine->open(url);
    if (!ok) {
        emit noticedError(CxErrOpenFail, url);
        return false;
    }
    return true;
}

bool CXVideoPlayer::openAsync(const QString& url)
{
    setState(CxStopped);
    m_rate = 1.0;
    m_volume = 100;
    m_muted = false;
    if (m_engine == 0) {
        emit noticedError(CxErrEngine, "no engine available");
        return false;
    }
#ifdef WITH_CX_ENGINE_FFMPEG
    /* 仅 ffmpeg 引擎有真异步;用 dynamic_cast 分派,不给 CXEngine 加虚方法 */
    CXEngineFfmpeg* fe = dynamic_cast<CXEngineFfmpeg*>(m_engine);
    if (fe != 0)
        return fe->openAsync(url);
#endif
    return m_engine->open(url);   /* mpv/cmdmpv:回退同步 */
}

void CXVideoPlayer::setRotation(int deg)
{
#ifdef WITH_CX_ENGINE_FFMPEG
    CXEngineFfmpeg* fe = dynamic_cast<CXEngineFfmpeg*>(m_engine);
    if (fe != 0) {
        fe->setRotation(deg);
    }
#else
    (void)deg;
#endif
}

void CXVideoPlayer::close()
{
    if (m_engine != 0)
        m_engine->close();
    setState(CxStopped);
}

void CXVideoPlayer::play()
{
    if (m_engine != 0)
        m_engine->play();
}

void CXVideoPlayer::pause()
{
    if (m_engine != 0)
        m_engine->pause();
}

void CXVideoPlayer::stop()
{
    if (m_engine != 0)
        m_engine->stop();
}

void CXVideoPlayer::seek(long ms)
{
    if (m_engine != 0)
        m_engine->seek(ms);
}

void CXVideoPlayer::setRate(double r)
{
    m_rate = r;
    if (m_engine != 0)
        m_engine->setRate(r);
}

void CXVideoPlayer::setVolume(int pct)
{
    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;
    m_volume = pct;
    if (m_engine != 0)
        m_engine->setVolume(pct);
}

void CXVideoPlayer::setMute(bool on)
{
    m_muted = on;
    if (m_engine != 0)
        m_engine->setMute(on);
}

CxVideoInfo CXVideoPlayer::videoInfo() const
{
    return m_engine != 0 ? m_engine->videoInfo() : CxVideoInfo();
}

long CXVideoPlayer::position() const
{
    if (m_engine != 0)
        return m_engine->position();
    return 0;
}

long CXVideoPlayer::duration() const
{
    if (m_engine != 0)
        return m_engine->duration();
    return 0;
}

long CXVideoPlayer::bufferedMs() const
{
    if (m_engine != 0)
        return m_engine->bufferedMs();
    return 0;
}

CxBufferInfo CXVideoPlayer::bufferInfo() const
{
    if (m_engine != 0)
        return m_engine->bufferInfo();
    return CxBufferInfo();
}

// ── M3-A:轨道 + 外挂字幕(passthrough)──

int CXVideoPlayer::audioTrackCount() const
{
    if (m_engine != 0)
        return m_engine->audioTrackCount();
    return 0;
}

int CXVideoPlayer::subtitleTrackCount() const
{
    if (m_engine != 0)
        return m_engine->subtitleTrackCount();
    return 0;
}

bool CXVideoPlayer::setAudioTrack(int idx)
{
    if (m_engine != 0)
        return m_engine->setAudioTrack(idx);
    return false;
}

bool CXVideoPlayer::setVideoTrack(int idx)
{
    if (m_engine != 0)
        return m_engine->setVideoTrack(idx);
    return false;
}

bool CXVideoPlayer::setSubtitleTrack(int idx)
{
    if (m_engine != 0)
        return m_engine->setSubtitleTrack(idx);
    return false;
}

bool CXVideoPlayer::setSubtitleFile(const QString& path)
{
    if (m_engine != 0)
        return m_engine->setSubtitleFile(path);
    return false;
}

bool CXVideoPlayer::setEq(const CXVideoEq& eq)
{
    if (m_engine != 0)
        return m_engine->setEq(eq);
    return false;
}

bool CXVideoPlayer::saveScreenshot(const QString& path)
{
    if (m_engine != 0)
        return m_engine->screenshot(path);
    return false;
}

void CXVideoPlayer::setState(CXVideoState s)
{
    m_state = s;
    emit mediaStatusChanged(int(s));
}

// 引擎信号 → 公共信号(Qt3 字符串签名转发)
void CXVideoPlayer::wireEngine()
{
    if (m_engine == 0)
        return;
    /* 先更新自身 m_state, 再向外转发 started/paused: 否则应用槽在 started()
     * 里同步调 pause() 时, paused() 先把 state 置 CxPaused, 随后原 started()
     * 的 engineStarted() 又把它覆盖回 CxPlaying → "引擎已暂停但状态 Playing",
     * 缓冲看门狗会据此无限触发. */
    connect(m_engine, SIGNAL(started()), this, SLOT(engineStarted()));
    connect(m_engine, SIGNAL(paused()), this, SLOT(enginePaused()));
    connect(m_engine, SIGNAL(stopped()), this, SLOT(engineStopped()));
    connect(m_engine, SIGNAL(finished()), this, SLOT(engineFinished()));
    connect(m_engine, SIGNAL(started()), this, SIGNAL(started()));
    connect(m_engine, SIGNAL(paused()), this, SIGNAL(paused()));
    connect(m_engine, SIGNAL(stopped()), this, SIGNAL(stopped()));
    connect(m_engine, SIGNAL(finished()), this, SIGNAL(finished()));
    connect(m_engine, SIGNAL(positionChanged(long)), this, SIGNAL(positionChanged(long)));
    connect(m_engine, SIGNAL(durationChanged(long)), this, SIGNAL(durationChanged(long)));
    connect(m_engine, SIGNAL(seekFinished(long)), this, SIGNAL(seekFinished(long)));
    connect(m_engine, SIGNAL(videoInfoChanged()), this, SIGNAL(videoInfoChanged()));   // M7
    connect(m_engine, SIGNAL(subtitleChanged(const QString&)), this, SIGNAL(subtitleChanged(const QString&)));
    connect(m_engine, SIGNAL(positionChanged(long)), this, SLOT(enginePositionChanged(long)));
    connect(m_engine, SIGNAL(durationChanged(long)), this, SLOT(engineDurationChanged(long)));
    connect(m_engine, SIGNAL(seekFinished(long)), this, SLOT(engineSeekFinished(long)));
    connect(m_engine, SIGNAL(noticedError(int,const QString&)), this, SLOT(engineError(int,const QString&)));
}

void CXVideoPlayer::unwireEngine()
{
    // 该引擎对象由工厂交给 player 完全持有
}

void CXVideoPlayer::engineStarted() { setState(CxPlaying); }
void CXVideoPlayer::enginePaused() { setState(CxPaused); }
void CXVideoPlayer::engineStopped() { setState(CxStopped); }
void CXVideoPlayer::engineFinished() { setState(CxStopped); }
void CXVideoPlayer::enginePositionChanged(long ms) { Q_UNUSED(ms); }
void CXVideoPlayer::engineDurationChanged(long ms) { Q_UNUSED(ms); }
void CXVideoPlayer::engineSeekFinished(long ms) { Q_UNUSED(ms); }
void CXVideoPlayer::engineError(int code, const QString& msg) { emit noticedError(code, msg); }
