#include "videothumbcache.h"
#include "filecache.h"
#include "config.h"

#include "providers/common/compat.h"
#include <atomic>
#include <qapplication.h>
#include <qmap.h>
#include <qstringlist.h>
#include <qfileinfo.h>
#include <qdir.h>
#include <qfile.h>
#include <qdatetime.h>
#if QT_VERSION >= 0x040000
#include <QDebug>
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if QT_VERSION >= 0x040000
#include <QImageReader>
#endif
#include <thread>
#include <mutex>
#include <deque>
#ifdef Q_OS_UNIX
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#endif

/* stb_image：Qt 缺 imageformats 插件时的外部解码兜底。
 * 实现体在 vendor/uc_apng_loader/stb_image.c，此处仅声明。 */
#include "stb_image.h"

namespace {

QMap<QString, QPixmap>& cache() { static QMap<QString, QPixmap> m; return m; }
QMap<QString, int>& state() { static QMap<QString, int> m; return m; }
QStringList& lru() { static QStringList l; return l; }
int g_requested = 0;
int g_failed = 0;
const int kMaxThumbs = 300;
/* 封面只保留显示尺寸并按字节淘汰: 原图常见 2560x1440≈14.7MB,
 * 仅按 300 张限制会堆到 GB 级. */
const int kThumbMaxEdge = 480;
const long long kMaxThumbBytes = 64LL * 1024 * 1024;
/* 图片磁盘缓存上限(GUI 线程刷新,泵线程只读) */
std::atomic<long long> g_imageLimit(500LL * 1024 * 1024);

struct ThumbCtx {
    QString url;
    QWidget* target;
};

static std::mutex g_localMu;
static std::deque<ThumbCtx*> g_localQ;
static bool g_localRunning = false;

void thumbLog(const QString& s)
{
    if (!getenv("QLVOTUBE_DEBUG")) return;
#if QT_VERSION >= 0x060000
    qDebug().noquote() << s;
#else
    qDebug("%s", qToUtf8(s).data());
#endif
}

/* 解码/拉取失败必须可见(不受 QLVOTUBE_DEBUG 限制):
 * webp/avif 插件缺失、403、磁盘坏图等在生产环境也要能定位. */
static void thumbErr(const QString& s)
{
    const QByteArray b = qToUtf8(s);
    fputs(b.data(), stderr);
    fputc('\n', stderr);
    fflush(stderr);
}

/* 魔数识别格式（按内容，不看扩展名）——移植 qlmusic extensionForData 口径 */
static const char* sniffFormat(const uchar* p, int n)
{
    if (n >= 3 && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) return "JPEG";
    if (n >= 8 && p[0] == 0x89 && ::memcmp(p + 1, "PNG", 3) == 0) return "PNG";
    if (n >= 12 && ::memcmp(p, "RIFF", 4) == 0 && ::memcmp(p + 8, "WEBP", 4) == 0) return "WEBP";
    if (n >= 4 && ::memcmp(p, "GIF8", 4) == 0) return "GIF";
    if (n >= 2 && p[0] == 'B' && p[1] == 'M') return "BMP";
    return "";
}

static QString headHex(const uchar* p, int n)
{
    const int m = n < 8 ? n : 8;
    QString h;
    for (int i = 0; i < m; ++i) {
        QString b = QString::number((int)p[i], 16);
        if (b.length() < 2) b = QChar('0') + b;
        h += b;
    }
    return h;
}

/* 启动期格式能力日志（Qt4+ QImageReader / Qt3 inputFormatList）*/
static void logImageCaps()
{
    static bool done = false;
    if (done || !getenv("QLVOTUBE_DEBUG")) return;
    done = true;
#if QT_VERSION >= 0x040000
    const QList<QByteArray> fmts = QImageReader::supportedImageFormats();
    QStringList names;
    for (int i = 0; i < fmts.size(); ++i)
        names.append(QString::fromLatin1(fmts.at(i).constData()));
    thumbLog(qFromUtf8("[thumb] decodable formats: ") + names.join(qFromUtf8(",")));
#else
    thumbLog(qFromUtf8("[thumb] decodable formats: ")
             + QImage::inputFormatList().join(qFromUtf8(",")));
#endif
}

/* 协议相对封面(//i0.hdslb.com/...)补 https:curl 要求绝对 URL */
QString normUrl(const QString& url)
{
    if (url.startsWith(qFromUtf8("//"))) return qFromUtf8("https:") + url;
    return url;
}

/* 图床防盗链:按封面域名给 Referer(取不到 → 空,不发无谓头) */
QString refererFor(const QString& url)
{
    const int p = qIndexOf(url, qFromUtf8("://"));
    const int slash = qIndexOf(url, qFromUtf8("/"), p + 3);
    const QString host = (p >= 0 && slash > p) ? url.mid(p + 3, slash - p - 3)
                                               : QString();
    if (host.endsWith(qFromUtf8("hdslb.com")))
        return qFromUtf8("https://www.bilibili.com/");
    if (host.contains(qFromUtf8("xiaohongshu"))
        || host.contains(qFromUtf8("xhscdn")))
        return qFromUtf8("https://www.xiaohongshu.com/");
    if (host.endsWith(qFromUtf8("ytimg.com")))
        return qFromUtf8("https://www.youtube.com/");
    if (host.contains(qFromUtf8("byteimg"))
        || host.contains(qFromUtf8("douyinpic"))
        || host.contains(qFromUtf8("bytedance")))
        return qFromUtf8("https://hongguoduanju.com/");
    /* 豆瓣图床无 Referer 返回 418(实测), 带电影页 Referer 才给图. */
    if (host.endsWith(qFromUtf8("doubanio.com")))
        return qFromUtf8("https://movie.douban.com/");
    return QString();
}

QString proxyFromEnv()
{
    const char* px = getenv("QXVOTUBE_PROXY");
    if (!px || !*px) return QString();
    const QString s = qFromUtf8(px);
    if (s.startsWith(qFromUtf8("http://"))
        || s.startsWith(qFromUtf8("socks5://")))
        return s;
    return qFromUtf8("http://") + s;
}

static QString localThumbPrefix() { return qFromUtf8("localthumb:"); }
static bool isLocalThumb(const QString& url) { return url.startsWith(localThumbPrefix()); }
static QString localThumbPath(const QString& url) { return url.mid(localThumbPrefix().length()); }

static QString vthumbDir()
{
#ifdef QT3_BUILD
    const QString home = QDir::homeDirPath();
#else
    const QString home = QDir::homePath();
#endif
    return QDir(QDir(home).filePath(qFromUtf8(".cache/qlvotube"))).filePath(qFromUtf8("vthumbs"));
}

static QString vthumbKey(const QString& path)
{
    QFileInfo fi(path);
#if QT_VERSION >= 0x060000
    const double mt = (double)fi.lastModified().toSecsSinceEpoch();
#else
    const double mt = (double)fi.lastModified().toTime_t();
#endif
    QString ks = path;
    ks += QChar('|');
    ks += QString::number((double)fi.size());
    ks += QChar('|');
    ks += QString::number(mt);
    QByteArray s = qToUtf8(ks);
    quint64 h = 14695981039346656037ULL;
    for (int i = 0; i < s.size(); ++i) {
        h ^= (unsigned char)s.at((uint)i);
        h *= 1099511628211ULL;
    }
    return QString::number((unsigned long long)h, 16);
}

static void ensureDir(const QString& path)
{
#ifdef QT3_BUILD
    QString p = QDir::cleanDirPath(path);
    if (p.isEmpty()) return;
    QString cur;
    for (int i = 0; i < (int)p.length(); ++i) {
        const QChar c = p[i];
        cur += c;
        const bool sep = (c == QChar('/') || c == QChar('\\'));
        const bool last = (i == (int)p.length() - 1);
        if (!sep && !last) continue;
        if (cur.isEmpty()) continue;
        // Windows 盘符 "C:" 不单独 mkdir
        if (cur.length() == 2 && cur[1] == QChar(':')) continue;
        QDir d(cur);
        if (!d.exists()) d.mkdir(cur);
    }
#else
    QDir().mkpath(path);
#endif
}

static void localThumbSleepMs(int ms)
{
#ifdef Q_OS_UNIX
    usleep((useconds_t)(ms * 1000));
#else
    (void)ms;
#endif
}

static QImage decodeImageBytes(const uchar* p, int n, const char** usedOut);

/* 解码后立即缩到显示尺寸(网格卡片最宽约 300-400px, 480 足够).
 * 泵线程/本地抽帧线程都会走这里, 避免整张原图经事件队列进 GUI. */
static QImage shrinkThumb(const QImage& img)
{
    if (img.isNull()) return img;
    const int w0 = img.width();
    const int h0 = img.height();
    if (w0 <= kThumbMaxEdge && h0 <= kThumbMaxEdge) return img;
    int w = w0;
    int h = h0;
    if (w0 >= h0) {
        w = kThumbMaxEdge;
        h = h0 * kThumbMaxEdge / w0;
    } else {
        h = kThumbMaxEdge;
        w = w0 * kThumbMaxEdge / h0;
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
#ifdef QT3_BUILD
    return img.smoothScale(w, h, QImage::ScaleFree);
#else
    return img.scaled(w, h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
#endif
}

static bool runFfmpegThumb(const QString& inPath, const QString& outPath, int ssSec)
{
    ensureDir(vthumbDir());
#ifdef Q_OS_UNIX
    const QByteArray in = QFile::encodeName(inPath);
    const QByteArray out = QFile::encodeName(outPath);
    const QByteArray ss = qToUtf8(QString::number(ssSec));
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        const char* argv[] = {
            "ffmpeg",
            "-nostdin", "-y",
            "-loglevel", "error",
            "-ss", ss.data(),
            "-i", in.data(),
            "-an",
            "-frames:v", "1",
            "-vf", "scale=320:-2",
            out.data(),
            0
        };
        execvp("ffmpeg", (char* const*)argv);
        _exit(127);
    }
    int status = 0;
    int waited = 0;
    while (waited < 15000) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            return WIFEXITED(status) && WEXITSTATUS(status) == 0 && QFile::exists(outPath);
        }
        if (r < 0) return false;
        localThumbSleepMs(20);
        waited += 20;
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return false;
#else
    (void)inPath;
    (void)outPath;
    (void)ssSec;
    return false;
#endif
}

static void processLocalThumbQueue()
{
    for (;;) {
        ThumbCtx* ctx = 0;
        {
            std::lock_guard<std::mutex> lk(g_localMu);
            if (g_localQ.empty()) {
                g_localRunning = false;
                return;
            }
            ctx = g_localQ.front();
            g_localQ.pop_front();
        }
        QImage img;
        const QString video = localThumbPath(ctx->url);
        const QString key = vthumbKey(video);
        const QString out = vthumbDir() + QChar('/') + key + qFromUtf8(".jpg");
        QByteArray raw = filecache::readFile(vthumbDir(), key + qFromUtf8(".jpg"));
        if (!raw.isEmpty()) {
            const char* used = "-";
            img = decodeImageBytes(reinterpret_cast<const uchar*>(raw.data()),
                                   raw.size(), &used);
        }
        if (img.isNull()) {
            bool ok = runFfmpegThumb(video, out, 1);
            if (!ok) ok = runFfmpegThumb(video, out, 0);
            if (ok) {
                QFile f(out);
#ifdef QT3_BUILD
                if (f.open(IO_ReadOnly)) {
#else
                if (f.open(QIODevice::ReadOnly)) {
#endif
                    raw = f.readAll();
                    f.close();
                }
                if (!raw.isEmpty()) {
                    const char* used = "-";
                    img = decodeImageBytes(reinterpret_cast<const uchar*>(raw.data()),
                                           raw.size(), &used);
                }
            }
        }
        if (img.isNull())
            thumbErr(qFromUtf8("[thumb] local decode FAIL path=")
                     + localThumbPath(ctx->url));
        if (ctx->target) {
            QApplication::postEvent(ctx->target,
                                    new ThumbReadyEvent(ctx->url, shrinkThumb(img)));
        }
        delete ctx;
    }
}

static void enqueueLocalThumb(ThumbCtx* ctx)
{
    std::lock_guard<std::mutex> lk(g_localMu);
    g_localQ.push_back(ctx);
    if (g_localRunning) return;
    g_localRunning = true;
    std::thread([]() { processLocalThumbQueue(); }).detach();
}

/* 从内存字节解码(原 onThumbDone 内联逻辑抽出,供磁盘命中复用) */
QImage decodeImageBytes(const uchar* p, int n, const char** usedOut)
{
    const char* fmt = sniffFormat(p, n);
    QImage img;
    bool ok = false;
    const char* used = "-";
#ifdef QT3_BUILD
    if (*fmt && img.loadFromData(p, (uint)n, fmt) && !img.isNull()) { ok = true; used = "qt-hint"; }
    if (!ok) { img = QImage(); if (img.loadFromData(p, (uint)n) && !img.isNull()) { ok = true; used = "qt-auto"; } }
#else
    if (*fmt) { img = QImage::fromData(p, n, QByteArray(fmt)); if (!img.isNull()) { ok = true; used = "qt-hint"; } }
    if (!ok) { img = QImage::fromData(p, n); if (!img.isNull()) { ok = true; used = "qt-auto"; } }
#endif
    if (!ok) {
        int w = 0, h = 0, ch = 0;
        stbi_uc* raw = stbi_load_from_memory(p, n, &w, &h, &ch, 4);
        if (raw && w > 0 && h > 0) {
#ifdef QT3_BUILD
            QImage tmp(w, h, 32);
#else
            QImage tmp(w, h, QImage::Format_ARGB32);
#endif
            for (int y = 0; y < h; ++y) {
                uchar* dst = tmp.scanLine(y);
                const stbi_uc* src = raw + (size_t)y * w * 4;
                for (int x = 0; x < w; ++x) {
                    dst[x*4+0] = src[x*4+2];
                    dst[x*4+1] = src[x*4+1];
                    dst[x*4+2] = src[x*4+0];
                    dst[x*4+3] = src[x*4+3];
                }
            }
            stbi_image_free(raw);
            img = tmp;
            ok = !img.isNull();
            used = ok ? "stb" : "-";
        }
        if (!raw && getenv("QLVOTUBE_DEBUG"))
            thumbLog(qFromUtf8("[thumb] stb fail ")
                     + qFromUtf8(stbi_failure_reason() ? stbi_failure_reason() : "?"));
    }
    if (usedOut) *usedOut = used;
    return img;
}

void onThumbDone(const HttpResponse& resp, void* udata)
{
    ThumbCtx* ctx = static_cast<ThumbCtx*>(udata);
    QImage img;
    if (resp.httpCode == 200 && !resp.body.empty()) {
        const uchar* p = reinterpret_cast<const uchar*>(resp.body.data());
        const int n = static_cast<int>(resp.body.size());
        const char* used = "-";
        img = decodeImageBytes(p, n, &used);
        if (!img.isNull()) {
            /* 落盘:原始字节 → covers/<key>;每 50 次异步 trim */
            const QByteArray rawBytes = qbaFromData((const char*)p, n);
            filecache::writeFile(filecache::coversDir(),
                                 filecache::keyForUrl(ctx->url), rawBytes);
            static std::atomic<int> s_writes(0);
            if (++s_writes % 50 == 0)
                filecache::requestTrim(filecache::coversDir(),
                                       thumbcache::imageLimitBytes());
        }
        const char* fmt = sniffFormat(p, n);
        if (img.isNull()) {
            thumbErr(QString(qFromUtf8(
                "[thumb] decode FAIL http=%1 bytes=%2 fmt=%3 head=%4 url=%5"))
                .arg(resp.httpCode).arg(n)
                .arg(qFromUtf8(*fmt ? fmt : "?"))
                .arg(headHex(p, n)).arg(ctx ? ctx->url : QString()));
        } else {
            thumbLog(QString(qFromUtf8("thumb: decode http=%1 size=%2 head=%3 fmt=%4 path=%5 %6"))
                     .arg(resp.httpCode).arg(n).arg(headHex(p, n))
                     .arg(qFromUtf8(fmt)).arg(qFromUtf8(used))
                     .arg(ctx ? ctx->url : QString()));
        }
    } else {
        thumbErr(QString(qFromUtf8("[thumb] fetch FAIL http=%1 curl=%2 url=%3"))
                 .arg(resp.httpCode).arg(qFromUtf8(resp.curlErrStr.c_str()))
                 .arg(ctx ? ctx->url : QString()));
    }
    img = shrinkThumb(img);
    if (ctx && ctx->target) {
        QApplication::postEvent(ctx->target, new ThumbReadyEvent(ctx->url, img));
    }
    delete ctx;
}

} // namespace

namespace thumbcache {

void refreshImageLimit()
{
    int mb = Config::value(qFromUtf8("cache.image_max_mb")).toInt();
    if (mb <= 0) mb = 500;
    g_imageLimit.store((long long)mb * 1024 * 1024);
}

long long imageLimitBytes() { return g_imageLimit.load(); }

void request(const QString& urlRaw, QWidget* target)
{
    if (isLocalThumb(urlRaw)) {
        if (urlRaw.isEmpty() || !target) return;
        logImageCaps();
        if (cache().contains(urlRaw) || state().contains(urlRaw)) return;
        /* 本地封面:只读本地缓存/ffmpeg 抽帧,不发任何网络请求 */
        state()[urlRaw] = 1;
        ++g_requested;
        ThumbCtx* ctx = new ThumbCtx;
        ctx->url = urlRaw;
        ctx->target = target;
        enqueueLocalThumb(ctx);
        return;
    }
    const QString url = normUrl(urlRaw);
    if (url.isEmpty() || !target) return;
    logImageCaps();
    if (cache().contains(url) || state().contains(url)) return;

    /* 磁盘命中:解码后回投,不发网络;损坏则删掉再走网络 */
    {
        const QString key = filecache::keyForUrl(url);
        QByteArray raw = filecache::readFile(filecache::coversDir(), key);
        if (!raw.isEmpty()) {
            const char* used = "-";
            const char* dfmt = sniffFormat(
                reinterpret_cast<const uchar*>(raw.data()), raw.size());
            QImage dimg = decodeImageBytes(
                reinterpret_cast<const uchar*>(raw.data()), raw.size(), &used);
            if (!dimg.isNull()) {
                dimg = shrinkThumb(dimg);
                QApplication::postEvent(target, new ThumbReadyEvent(url, dimg));
                return;
            }
            thumbErr(QString(qFromUtf8(
                "[thumb] disk decode FAIL key=%1 bytes=%2 fmt=%3 head=%4 url=%5"))
                .arg(key).arg((int)raw.size())
                .arg(qFromUtf8(*dfmt ? dfmt : "?"))
                .arg(headHex(reinterpret_cast<const uchar*>(raw.data()),
                             raw.size()))
                .arg(url));
            filecache::removeFile(filecache::coversDir(), key);
        }
    }

    HttpRequest req;
    req.url = qToUtf8(url).data();
    req.timeoutSec = 20;
    req.followRedirects = true;
    req.extraHeaders["User-Agent"] =
        "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36 Edg/124.0.0.0";
    const QString ref = refererFor(url);
    if (!ref.isEmpty()) req.extraHeaders["Referer"] = qToUtf8(ref).data();
    const QString px = proxyFromEnv();
    if (!px.isEmpty()) req.proxy = qToUtf8(px).data();

    ThumbCtx* ctx = new ThumbCtx;
    ctx->url = url;
    ctx->target = target;
    state()[url] = 1;
    ++g_requested;
    if (getenv("QLVOTUBE_DEBUG") != 0) {
#if QT_VERSION >= 0x060000
        qDebug() << "thumb: GET" << url << "referer" << ref;
#else
        qDebug("thumb: GET %s referer %s", qToUtf8(url).data(),
               qToUtf8(ref).data());
#endif
    }
    EventPoller::addRequest(req, onThumbDone, ctx);
}

QPixmap pixmap(const QString& urlRaw)
{
    const QString url = normUrl(urlRaw);
    if (cache().contains(url)) {
        qstrListRemoveOne(lru(), url);
        lru().prepend(url);
        return cache()[url];
    }
    return QPixmap();
}

int requested() { return g_requested; }
int failed() { return g_failed; }
int cachedCount() { return cache().size(); }
int stateCount() { return state().size(); }
long long cachedBytes()
{
    /* 仅诊断:按 Qt 口径 (w*h*depth/8) 估算封面内存,不修改缓存. */
    long long n = 0;
    for (QMap<QString, QPixmap>::ConstIterator it = cache().begin();
         it != cache().end(); ++it) {
        const QPixmap& pm = *it;
        if (!pm.isNull())
            n += (long long)pm.width() * pm.height() * (pm.depth() / 8);
    }
    return n;
}

void accept(const QString& url, const QImage& image)
{
    const QImage img = shrinkThumb(image);
    if (img.isNull()) {
        state()[url] = 2;
        ++g_failed;
        if (getenv("QLVOTUBE_DEBUG") != 0) {
#if QT_VERSION >= 0x060000
            qWarning() << "thumb: FAILED (decode)" << url;
#else
            qWarning("thumb: FAILED (decode) %s", qToUtf8(url).data());
#endif
        }
        return;
    }
#ifdef QT3_BUILD
    QPixmap pm;
    pm.convertFromImage(img);
    cache().insert(url, pm);
#else
    cache().insert(url, QPixmap::fromImage(img));
#endif
    state()[url] = 3;
    qstrListRemoveOne(lru(), url);
    lru().prepend(url);
    while (!lru().isEmpty()
           && (lru().size() > (uint)kMaxThumbs
               || cachedBytes() > kMaxThumbBytes)) {
        const QString victim = lru().last();
        qstrListRemoveOne(lru(), victim);
        cache().remove(victim);
        state().remove(victim);
        if (getenv("QLVOTUBE_DEBUG") != 0) {
#if QT_VERSION >= 0x060000
            qDebug() << "thumb: evicted" << victim;
#else
            qDebug("thumb: evicted %s", qToUtf8(victim).data());
#endif
        }
    }
}

} // namespace thumbcache
