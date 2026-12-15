/* 32 位平台: 视频缓存文件可超 2GB, stdio 需 64 位偏移(必须在系统头之前). */
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include "videocache.h"

#include "config.h"
#include "qlcompat34.h"
#include "providers/common/fingerprint.h"

#include <qfile.h>

#include <curl/curl.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

namespace {

/* 代理回源默认 UA: provider 未提供时也避免 libcurl/x.
 * 用 std::string 缓存:Qt3 QString 引用计数非原子,不能跨线程共享同一份. */
static QString proxyDefaultUa()
{
    static const std::string ua =
        std::string(qToUtf8(qxv::Fingerprint::chromeWeb(
            qFromUtf8("zh-CN,zh;q=0.9")).userAgent).data());
    return QString::fromUtf8(ua.data(), (int)ua.size());
}

static QString proxyUaOr(const QString& ua)
{
    return ua.isEmpty() ? proxyDefaultUa() : ua;
}

static QString trimWs(const QString& s)
{
#ifdef QT3_BUILD
    return s.stripWhiteSpace();
#else
    return s.trimmed();
#endif
}

static char latin1Of(QChar c)
{
#ifdef QT3_BUILD
    return c.latin1();
#else
    return c.toLatin1();
#endif
}

/* Qt3 的 QString 引用计数非原子: 跨线程共享同一份隐式数据会竞态.
 * UTF-8 往返得到不共享底层数据的独立副本, 出锁后只用副本. */
static QString detachString(const QString& s)
{
    return QString::fromUtf8(qToUtf8(s));
}

/* 跨线程使用前把条目里的隐式共享字符串全部脱钩(同上原因). */
static void detachEntryFields(VideoCacheEntry& e)
{
    e.id = detachString(e.id);
    e.quality = detachString(e.quality);
    e.provider = detachString(e.provider);
    e.kind = detachString(e.kind);
    e.lastUrl = detachString(e.lastUrl);
    e.referer = detachString(e.referer);
    e.userAgent = detachString(e.userAgent);
    e.proxy = detachString(e.proxy);
    e.prefix = detachString(e.prefix);
}

#ifdef QT3_BUILD
#define MAP_IT_DATA(it) (it).data()
#else
#define MAP_IT_DATA(it) (it).value()
#endif
static QString qLL(qint64 v){ char b[64]; sprintf(b,"%lld",(long long)v); return QString::fromLatin1(b); }
static QString metaSafe(const QString& s) {
    QString r = s;
    r.replace(QChar('\t'), QChar(' '));
    r.replace(QChar('\n'), QChar(' '));
    r.replace(QChar('\r'), QChar(' '));
    return r;
}

static qint64 nowMs()
{
    return (qint64)time(NULL) * 1000;
}

static std::string qToStd(const QString& s)
{
    const QByteArray u = qToUtf8(s);
    return std::string(u.data(), (size_t)u.size());
}

static qint64 qMin64(qint64 a, qint64 b) { return a < b ? a : b; }

/* 64 位文件偏移: 32 位 long 装不下 >2GB 的缓存文件。 */
static int cxFseek(FILE* fp, qint64 off, int whence)
{
#ifdef _WIN32
    return ::_fseeki64(fp, off, whence);
#else
    return ::fseeko(fp, (off_t)off, whence);
#endif
}

static qint64 cxFtell(FILE* fp)
{
#ifdef _WIN32
    return (qint64)::_ftelli64(fp);
#else
    return (qint64)::ftello(fp);
#endif
}

static bool mkdirP(const QString& path)
{
    const std::string p = qToStd(path);
    if (p.empty()) return false;
    std::string cur;
    for (size_t i = 0; i < p.size(); ++i) {
        cur += p[i];
        if (p[i] == '/' || i + 1 == p.size()) {
            ::mkdir(cur.c_str(), 0755);
        }
    }
    struct stat st;
    return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static bool writeFileAtomic(const QString& path, const QByteArray& data)
{
    const QString tmp = path + qFromUtf8(".part");
    FILE* fp = ::fopen(qToStd(tmp).c_str(), "wb");
    if (!fp) return false;
    size_t wn = ::fwrite(data.data(), 1, (size_t)data.size(), fp);
    ::fclose(fp);
    if (wn != (size_t)data.size()) { ::remove(qToStd(tmp).c_str()); return false; }
    ::remove(qToStd(path).c_str());
    return ::rename(qToStd(tmp).c_str(), qToStd(path).c_str()) == 0;
}

static QByteArray readFileAll(const QString& path)
{
    FILE* fp = ::fopen(qToStd(path).c_str(), "rb");
    if (!fp) return QByteArray();
    cxFseek(fp, 0, SEEK_END);
    const qint64 sz = cxFtell(fp);
    if (sz <= 0) { ::fclose(fp); return QByteArray(); }
    cxFseek(fp, 0, SEEK_SET);
    QByteArray d;
    d.resize((uint)sz);
    size_t rn = ::fread(d.data(), 1, (size_t)sz, fp);
    ::fclose(fp);
    if ((qint64)rn != sz) return QByteArray();
    return d;
}

static bool fileExists(const QString& path)
{
    struct stat st; return ::stat(qToStd(path).c_str(), &st) == 0;
}

/* 清理超时残留的原子写临时文件(*.part), 包括 index.meta.part / *.map.part 等. */
static void cleanStaleParts(const QString& dir, qint64 olderThanMs)
{
    DIR* d = ::opendir(qToStd(dir).c_str());
    if (!d) return;
    struct dirent* de;
    const qint64 now = nowMs();
    int removed = 0;
    while ((de = ::readdir(d)) != NULL) {
        const std::string name = de->d_name;
        if (name.size() < 5 || name.compare(name.size() - 5, 5, ".part") != 0) continue;
        const QString full = dir + qFromUtf8("/") + qFromUtf8(name.c_str());
        struct stat st;
        if (::stat(qToStd(full).c_str(), &st) != 0) continue;
        if ((qint64)st.st_mtime * 1000 + olderThanMs < now) {
            ::remove(qToStd(full).c_str());
            ++removed;
        }
    }
    ::closedir(d);
    if (removed > 0)
        fprintf(stderr, "[cache.video] cleaned %d stale part files in %s\n",
                removed, qToStd(dir).c_str());
}

static qint64 parseI64Str(const QString& s, bool* ok)
{
    const QByteArray b = qToUtf8(trimWs(s));
    if (b.isEmpty()) { if (ok) *ok = false; return 0; }
    char* endp = NULL;
    long long v = strtoll(b.data(), &endp, 10);
    const bool good = (endp && *endp == '\0');
    if (ok) *ok = good;
    return good ? (qint64)v : 0;
}

static bool parseRangeHeader(const QString& h, qint64 total, qint64* start, qint64* end)
{
    /* only bytes=start-end */
    *start = 0;
    *end = -1;
    if (h.isEmpty()) {
        if (total > 0) *end = total - 1;
        return false;
    }
    QString s = trimWs(h);
    const QString pfx = qFromUtf8("bytes=");
    if (qToLower(s.left(pfx.length())) != pfx) return false;
    s = s.mid(pfx.length());
    const int dash = qIndexOf(s, qFromUtf8("-"));
    if (dash < 0) return false;
    const QString a = trimWs(s.left(dash));
    const QString b = trimWs(s.mid(dash + 1));
    if (a.isEmpty()) {
        /* bytes=-N: 末尾 N 字节 */
        bool okn = false;
        const qint64 n = parseI64Str(b, &okn);
        if (!okn || n <= 0 || total <= 0) return false;
        *start = (n >= total) ? 0 : (total - n);
        *end = total - 1;
        return true;
    }
    bool ok1 = false;
    qint64 st = parseI64Str(a, &ok1);
    if (!ok1 || st < 0) return false;
    qint64 en = -1;
    if (!b.isEmpty()) {
        bool ok2 = false;
        en = parseI64Str(b, &ok2);
        if (!ok2 || en < st) return false;
    }
    if (total > 0) {
        if (st >= total) return false;
        if (en < 0 || en >= total) en = total - 1;
    }
    *start = st;
    *end = en;
    return true;
}

static bool sendAll(int fd, const char* data, size_t n)
{
    size_t off = 0;
    while (off < n) {
        ssize_t sn = ::send(fd, data + off, n - off, MSG_NOSIGNAL);
        if (sn < 0 && errno == EINTR) continue;   /* 信号打断不算失败 */
        if (sn <= 0) {
            fprintf(stderr,
                    "[cache.video] send failed fd=%d errno=%d (%s) %zu/%zu\n",
                    fd, errno, strerror(errno), off, n);
            return false;
        }
        off += (size_t)sn;
    }
    return true;
}

static bool sendStr(int fd, const QString& s)
{
    const QByteArray b = qToUtf8(s);
    /* Qt3 的 qToUtf8 走 QCString, size() 含结尾 NUL: 直接发会把一个 0x00
     * 插到响应头之后, 成为响应体第一个字节 → 播放器 probe 失败
     * (ffmpeg: Invalid data found when processing input). 末字节是 NUL 就去掉. */
    size_t n = (size_t)b.size();
    if (n > 0 && b.data()[n - 1] == '\0') --n;
    return sendAll(fd, b.data(), n);
}

/* 文本转 UTF-8 字节: Qt3 的 qToUtf8 size() 含尾 NUL, 写文件/发响应体前去掉,
 * 否则 .norm 比较恒不等(每次都误判 HLS 结构变化重置缓存), Content-Length 也多 1. */
static QByteArray qbaUtf8Text(const QString& s)
{
    const QByteArray b = qToUtf8(s);
    int n = (int)b.size();
    if (n > 0 && b.data()[n - 1] == '\0') --n;
    return qbaFromData(b.data(), n);
}

/* HTTP/1.1 chunked 分块: 无总长时让客户端能识别“上游中断”而非正常 EOF. */
static bool sendChunk(int fd, const char* p, size_t n)
{
    char hdr[32];
    const int hl = ::snprintf(hdr, sizeof(hdr), "%zx\r\n", n);
    if (hl <= 0) return false;
    if (!sendAll(fd, hdr, (size_t)hl)) return false;
    if (!sendAll(fd, p, n)) return false;
    return sendAll(fd, "\r\n", 2);
}

/* 上游中途失败: RST 关闭, 让播放器按网络错误重连, 而不是把短包当 EOF. */
static void abortiveClose(int fd)
{
    struct linger lg;
    lg.l_onoff = 1;
    lg.l_linger = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
}

static QString readLine(int fd)
{
    QString out;
    char c = 0;
    while (out.length() < 8192) {
        ssize_t n = ::recv(fd, &c, 1, 0);
        if (n <= 0) break;
        if (c == '\r') continue;
        if (c == '\n') break;
        out += QChar((unsigned char)c);
    }
    return out;
}

/* ── HLS 辅助 ─────────────────────────────────────────────────── */

static QString stripBom(const QString& s)
{
    if (s.length() > 0 && s[0] == QChar(0xFEFF)) return s.mid(1);
    return s;
}

static void splitLines(const QString& text, QStringList& lines)
{
    lines.clear();
    QString cur;
    for (int i = 0; i < (int)text.length(); ++i) {
        const QChar c = text[i];
        if (c == QChar('\n')) { lines.append(cur); cur = QString(); }
        else if (c == QChar('\r')) continue;
        else cur += c;
    }
    if (!cur.isEmpty()) lines.append(cur);
}

/* URI 属性值: NAME="..." */
static QString attrValue(const QString& line, const QString& name)
{
    const QString pat = name + qFromUtf8("=\"");
    const int p = qIndexOf(line, pat);
    if (p < 0) return QString();
    const int start = p + pat.length();
    const int end = qIndexOf(line, qFromUtf8("\""), start);
    if (end < 0) return QString();
    return line.mid(start, end - start);
}

static QString replaceAttrValue(const QString& line, const QString& name, const QString& value)
{
    const QString pat = name + qFromUtf8("=\"");
    const int p = qIndexOf(line, pat);
    if (p < 0) return line;
    const int start = p + pat.length();
    const int end = qIndexOf(line, qFromUtf8("\""), start);
    if (end < 0) return line;
    return line.left(start) + value + line.mid(end);
}

/* 相对 URI 解析(含 ./ ../ 归一化); 基准是重定向后的最终 URL. */
static QString resolveUrl(const QString& base, const QString& ref)
{
    const QString r = trimWs(ref);
    if (r.isEmpty()) return base;
    const QString lr = qToLower(r);
    if (lr.startsWith(qFromUtf8("http://")) || lr.startsWith(qFromUtf8("https://")))
        return r;
    const int schemeEnd = qIndexOf(base, qFromUtf8("://"));
    if (schemeEnd < 0) return r;
    const QString scheme = base.left(schemeEnd);
    const QString rest = base.mid(schemeEnd + 3);
    if (lr.startsWith(qFromUtf8("//")))
        return scheme + qFromUtf8(":") + r;
    const int hostEnd = qIndexOf(rest, qFromUtf8("/"));
    const QString authority = hostEnd >= 0 ? rest.left(hostEnd) : rest;
    if (r.startsWith(qFromUtf8("/")))
        return scheme + qFromUtf8("://") + authority + r;
    QString basePath = hostEnd >= 0 ? rest.mid(hostEnd) : qFromUtf8("/");
    const int qm = qIndexOf(basePath, qFromUtf8("?"));
    if (qm >= 0) basePath = basePath.left(qm);
    const int lastSlash = qLastIndexOf(basePath, qFromUtf8("/"));
    const QString dir = lastSlash >= 0 ? basePath.left(lastSlash + 1) : qFromUtf8("/");
    const QString joined = dir + r;
    QStringList segs;
    int i = 0;
    for (;;) {
        int j = qIndexOf(joined, qFromUtf8("/"), i);
        if (j < 0) j = joined.length();
        const QString seg = joined.mid(i, j - i);
        if (seg == qFromUtf8(".")) { /* skip */ }
        else if (seg == qFromUtf8("..")) { if (!segs.isEmpty()) segs.erase(--segs.end()); }
        else segs.append(seg);
        if (j >= (int)joined.length()) break;
        i = j + 1;
    }
    QString path;
    for (int k = 0; k < (int)segs.size(); ++k) {
        path += segs[k];
        if (k + 1 < (int)segs.size()) path += QChar('/');
    }
    return scheme + qFromUtf8("://") + authority + path;
}

/* HLS 本地重写后的分片 URI 必须带 ffmpeg 认得的媒体扩展名: hls demuxer 默认
 * extension_picky=1, 无扩展名会被 allowed_segment_extensions 拒收
 * ("URL ... is not in allowed_segment_extensions") → parse_playlist 失败.
 * 优先沿用源 URI 的媒体扩展名(ffmpeg 探针按扩展名加分), 否则用 fallback. */
static QString pickHlsSegExt(const QString& url, const QString& fallback)
{
    QString p = url;
    int cut = qIndexOf(p, qFromUtf8("?"));
    if (cut >= 0) p = p.left(cut);
    cut = qIndexOf(p, qFromUtf8("#"));
    if (cut >= 0) p = p.left(cut);
    const int slash = qLastIndexOf(p, qFromUtf8("/"));
    const QString base = slash >= 0 ? p.mid(slash + 1) : p;
    const int dot = qLastIndexOf(base, qFromUtf8("."));
    if (dot > 0 && dot + 1 < (int)base.length()) {
        const QString ext = qToLower(base.mid(dot + 1));
        static const char* const kAllowed[] = {
            "3gp", "aac", "ac3", "avi", "cmfa", "cmfv", "eac3", "ec3",
            "flac", "fmp4", "html", "m4a", "m4s", "m4v", "mkv", "mov",
            "mp2", "mp3", "mp4", "mpeg", "mpegts", "mpg", "oga", "ogg",
            "ogv", "ts", "vob", "vtt", "wav", "webm", "webvtt", 0
        };
        for (int i = 0; kAllowed[i] != 0; ++i) {
            if (ext == qFromUtf8(kAllowed[i]))
                return qFromUtf8(".") + ext;
        }
    }
    return fallback;
}

static bool hlsIsMaster(const QStringList& lines)
{
    for (QStringList::ConstIterator it = lines.begin(); it != lines.end(); ++it) {
        const QString& l = *it;
        if (l.startsWith(qFromUtf8("#EXT-X-STREAM-INF"))
            || l.startsWith(qFromUtf8("#EXT-X-MEDIA:"))
            || l.startsWith(qFromUtf8("#EXT-X-I-FRAME-STREAM-INF")))
            return true;
    }
    return false;
}

static bool hlsHasEndlist(const QStringList& lines)
{
    for (QStringList::ConstIterator it = lines.begin(); it != lines.end(); ++it)
        if ((*it).startsWith(qFromUtf8("#EXT-X-ENDLIST"))) return true;
    return false;
}

static bool hlsIsDrm(const QStringList& lines)
{
    for (QStringList::ConstIterator it = lines.begin(); it != lines.end(); ++it) {
        const QString& l = *it;
        if (!l.startsWith(qFromUtf8("#EXT-X-KEY"))
            && !l.startsWith(qFromUtf8("#EXT-X-SESSION-KEY")))
            continue;
        if (qIndexOf(l, qFromUtf8("METHOD=NONE")) >= 0) continue;
        if (qIndexOf(l, qFromUtf8("METHOD=SAMPLE-AES")) >= 0) return true;
        const QString kf = attrValue(l, qFromUtf8("KEYFORMAT"));
        if (!kf.isEmpty() && kf != qFromUtf8("identity")) return true;
    }
    return false;
}

/* 结构指纹: URI 值全部占位(签名/token 每次都会变), 只保留标签与顺序. */
static QString normalizeHlsLine(const QString& line)
{
    if (line.isEmpty()) return line;
    if (line.startsWith(qFromUtf8("#"))) {
        QString l = line;
        if (!attrValue(l, qFromUtf8("URI")).isEmpty())
            l = replaceAttrValue(l, qFromUtf8("URI"), qFromUtf8("*"));
        return l;
    }
    return qFromUtf8("*");
}

static void sendHttpResponse(int fd, int code, const QString& reason,
                             const QString& contentType, const QByteArray& body,
                             bool headOnly)
{
    QString resp = qFromUtf8("HTTP/1.1 ");
    resp += QString::number(code) + qFromUtf8(" ") + reason + qFromUtf8("\r\n");
    resp += qFromUtf8("Content-Type: ") + contentType + qFromUtf8("\r\n");
    resp += qFromUtf8("Content-Length: ") + qLL((qint64)body.size()) + qFromUtf8("\r\n");
    resp += qFromUtf8("Connection: close\r\n\r\n");
    if (!sendStr(fd, resp)) return;
    if (!headOnly && !body.isEmpty()) sendAll(fd, body.data(), (size_t)body.size());
}

/* 内存写入回调(manifest/key 等小资源), 上限 8MB. */
static size_t curlMemCb(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    std::string* out = (std::string*)userdata;
    const size_t n = size * nmemb;
    if (out->size() + n > 8 * 1024 * 1024) return 0;
    out->append(ptr, n);
    return n;
}

} // namespace

VideoCache::VideoCache()
    : m_enabled(true), m_maxBytes(2LL * 1024LL * 1024LL * 1024LL),
      m_ttlMs(7LL * 24LL * 3600LL * 1000LL), m_usedBytes(0),
      m_hits(0), m_misses(0), m_hitBytes(0),
      m_started(false), m_listenFd(-1), m_port(0), m_stop(false), m_activeConns(0),
      m_nextToken(1)
{
    pthread_mutex_init(&m_mu, NULL);
    pthread_mutex_init(&m_connMu, NULL);
    pthread_cond_init(&m_connCond, NULL);
    const QString v = Config::value(qFromUtf8("video_cache.enabled"));
    if (!v.isEmpty() && (v == qFromUtf8("0") || qToLower(v) == qFromUtf8("false")))
        m_enabled = false;
    const QString m = Config::value(qFromUtf8("video_cache.max_bytes"));
    if (!m.isEmpty()) {
        bool ok = false;
        qint64 mb = parseI64Str(m, &ok);
        if (ok && mb >= 64LL * 1024LL * 1024LL) m_maxBytes = mb;
    }
    const QString td = Config::value(qFromUtf8("video_cache.ttl_days"));
    if (!td.isEmpty()) {
        bool ok = false;
        const qint64 days = parseI64Str(td, &ok);
        if (ok) m_ttlMs = (days <= 0) ? 0 : days * 24LL * 3600LL * 1000LL;
    }
}

VideoCache::~VideoCache()
{
    stop();
    pthread_mutex_destroy(&m_mu);
    pthread_mutex_destroy(&m_connMu);
    pthread_cond_destroy(&m_connCond);
}

VideoCache* VideoCache::instance()
{
    static VideoCache s;
    return &s;
}

bool VideoCache::enabled() const { return m_enabled; }
void VideoCache::setEnabled(bool on) { m_enabled = on; }

void VideoCache::setOriginStaleCb(std::function<void(const QString& key)> cb)
{
    pthread_mutex_lock(&m_mu);
    m_originStaleCb = cb;
    pthread_mutex_unlock(&m_mu);
}
qint64 VideoCache::maxBytes() const
{
    pthread_mutex_lock((pthread_mutex_t*)&m_mu);   /* 与连接线程的读写串行 */
    const qint64 v = m_maxBytes;
    pthread_mutex_unlock((pthread_mutex_t*)&m_mu);
    return v;
}

void VideoCache::setMaxBytes(qint64 v)
{
    pthread_mutex_lock(&m_mu);
    m_maxBytes = v;
    pthread_mutex_unlock(&m_mu);
}

qint64 VideoCache::usedBytes() const
{
    pthread_mutex_lock((pthread_mutex_t*)&m_mu);
    const qint64 v = m_usedBytes;
    pthread_mutex_unlock((pthread_mutex_t*)&m_mu);
    return v;
}

void VideoCache::stats(qint64* hits, qint64* misses, qint64* hitBytes) const
{
    pthread_mutex_lock((pthread_mutex_t*)&m_mu);
    if (hits) *hits = m_hits;
    if (misses) *misses = m_misses;
    if (hitBytes) *hitBytes = m_hitBytes;
    pthread_mutex_unlock((pthread_mutex_t*)&m_mu);
}

/* 诊断: 内存计数(QLVOTUBE_MEMLOG 用). 只读锁内快照, 不改变状态. */
QString VideoCache::debugStats() const
{
    pthread_mutex_lock((pthread_mutex_t*)&m_mu);
    const int entries = m_entries.size();
    const int tokens = m_tokens.size();
    const int hlsSubs = m_hlsSubs.size();
    const int segLocks = m_segLocks.size();
    const qint64 used = m_usedBytes;
    const qint64 maxb = m_maxBytes;
    const qint64 hits = m_hits;
    const qint64 misses = m_misses;
    pthread_mutex_unlock((pthread_mutex_t*)&m_mu);
    pthread_mutex_lock((pthread_mutex_t*)&m_connMu);
    const int conns = m_activeConns;
    pthread_mutex_unlock((pthread_mutex_t*)&m_connMu);
    QString s;
    s += qFromUtf8("entries=");
    s += QString::number(entries);
    s += qFromUtf8(" used=");
    s += QString::number((long long)used);
    s += qFromUtf8(" max=");
    s += QString::number((long long)maxb);
    s += qFromUtf8(" tokens=");
    s += QString::number(tokens);
    s += qFromUtf8(" hlsSubs=");
    s += QString::number(hlsSubs);
    s += qFromUtf8(" segLocks=");
    s += QString::number(segLocks);
    s += qFromUtf8(" conns=");
    s += QString::number(conns);
    s += qFromUtf8(" hits=");
    s += QString::number((long long)hits);
    s += qFromUtf8(" misses=");
    s += QString::number((long long)misses);
    return s;
}

bool VideoCache::importCompleted(const QString& provider, const QString& videoId,
                                 const QString& quality, bool audioOnly,
                                 const QString& filePath)
{
    if (!m_enabled || filePath.isEmpty()) return false;
    struct stat st;
    if (::stat(qToStd(filePath).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    const qint64 size = (qint64)st.st_size;
    if (size <= 0) return false;
    if (!ensureStarted(Config::configDirPath())) return false;
    QString cacheDir;
    pthread_mutex_lock(&m_mu);
    cacheDir = detachString(m_cacheDir);
    pthread_mutex_unlock(&m_mu);

    /* 先把成品准备到 tmp(硬链接优先, 跨文件系统退化为复制), 不动用户下载文件. */
    const QString tmpPath = cacheDir + qFromUtf8("/tmp/import.")
                            + qLL((qint64)::getpid()) + qFromUtf8(".")
                            + qLL(nowMs()) + qFromUtf8(".part");
    bool staged = (::link(qToStd(filePath).c_str(), qToStd(tmpPath).c_str()) == 0);
    if (!staged) {
        FILE* in = ::fopen(qToStd(filePath).c_str(), "rb");
        FILE* out = in ? ::fopen(qToStd(tmpPath).c_str(), "wb") : NULL;
        staged = (in && out);
        if (staged) {
            char buf[262144];
            size_t rn;
            while ((rn = ::fread(buf, 1, sizeof(buf), in)) > 0) {
                if (::fwrite(buf, 1, rn, out) != rn) { staged = false; break; }
            }
        }
        if (in) ::fclose(in);
        if (out) ::fclose(out);
        if (!staged) { ::remove(qToStd(tmpPath).c_str()); return false; }
    }

    pthread_mutex_lock(&m_mu);
    const QString key = makeKey(videoId, quality, audioOnly);
    VideoCacheEntry* old = findEntryLocked(key);
    if (old && (nowMs() - old->accessedAt) < 60LL * 1000LL) {
        /* 正在播放/写入: 不导入, 避免替换使用中的文件. */
        pthread_mutex_unlock(&m_mu);
        ::remove(qToStd(tmpPath).c_str());
        return false;
    }
    if (old) removeEntryFilesLocked(key);
    VideoCacheEntry ne;
    ne.id = videoId;
    ne.quality = quality.isEmpty() ? qFromUtf8("default") : quality;
    ne.audioOnly = audioOnly;
    ne.provider = provider;
    ne.kind = qFromUtf8("progressive");
    ne.totalSize = size;
    ne.cachedSize = size;
    ne.completed = true;
    ne.accessedAt = nowMs();
    ne.lastValidated = nowMs();
    ne.blockSize = 1024 * 1024;
    ne.prefix = uniquePrefixLocked(itemPrefix(videoId, quality, audioOnly));
    const QString datPath = cacheDir + qFromUtf8("/") + ne.prefix + qFromUtf8(".dat");
    if (::rename(qToStd(tmpPath).c_str(), qToStd(datPath).c_str()) != 0) {
        pthread_mutex_unlock(&m_mu);
        ::remove(qToStd(tmpPath).c_str());
        return false;
    }
    const int blockCount = (int)((size + ne.blockSize - 1) / ne.blockSize);
    std::vector<unsigned char> bits((size_t)((blockCount + 7) / 8), 0);
    for (int b = 0; b < blockCount; ++b) setBlock(bits, b);
    writeMapLocked(ne.prefix, bits, blockCount);
    upsertEntryLocked(ne);
    m_usedBytes += size;
    saveIndexLocked();
    evictIfNeededLocked(0);
    pthread_mutex_unlock(&m_mu);
    fprintf(stderr, "[cache.video] imported id=%s q=%s ao=%d size=%lld\n",
            qToStd(videoId).c_str(), qToStd(quality).c_str(), audioOnly ? 1 : 0,
            (long long)size);
    return true;
}

/* 播放时发现缓存成品明显短于卡片时长(下载截断/试看/直播窗口):
 * 只失效 completed 条目, 避免对源本身就是短片的条目反复失效. */
bool VideoCache::invalidateCompletedEntry(const QString& provider,
                                          const QString& videoId,
                                          const QString& quality, bool audioOnly)
{
    Q_UNUSED(provider);
    pthread_mutex_lock(&m_mu);
    const QString key = makeKey(videoId, quality, audioOnly);
    VideoCacheEntry* e = findEntryLocked(key);
    if (!e || !e->completed) {
        pthread_mutex_unlock(&m_mu);
        return false;
    }
    removeEntryFilesLocked(key);
    saveIndexLocked();
    pthread_mutex_unlock(&m_mu);
    fprintf(stderr, "[cache.video] invalidate completed id=%s q=%s ao=%d\n",
            qToStd(videoId).c_str(), qToStd(quality).c_str(), audioOnly ? 1 : 0);
    return true;
}

qint64 VideoCache::clearAll()
{
    /* 设置页可能在本次会话尚未播放过视频时点击: 先启动以便定位缓存目录. */
    ensureStarted(Config::configDirPath());
    pthread_mutex_lock(&m_mu);
    const qint64 now = nowMs();
    QStringList keys;
    qint64 freed = 0;
    for (QMap<QString, VideoCacheEntry>::Iterator it = m_entries.begin();
         it != m_entries.end(); ++it) {
        /* 最近 60s 访问过(可能正在播放/写入)的不删; 暂停更久则视为已停止. */
        if (now - MAP_IT_DATA(it).accessedAt < 60LL * 1000LL) continue;
        keys.push_back(it.key());
        freed += MAP_IT_DATA(it).cachedSize;
    }
    for (QStringList::ConstIterator k = keys.begin(); k != keys.end(); ++k)
        removeEntryFilesLocked(*k);
    saveIndexLocked();
    pthread_mutex_unlock(&m_mu);
    fprintf(stderr, "[cache.video] cleared %lld bytes (%d entries)\n",
            (long long)freed, (int)keys.size());
    return freed;
}

QString VideoCache::makeKey(const QString& id, const QString& quality, bool audioOnly) const
{
    return id + qFromUtf8("|") + (quality.isEmpty() ? qFromUtf8("default") : quality)
           + qFromUtf8("|") + (audioOnly ? qFromUtf8("ao") : qFromUtf8("av"));
}

QString VideoCache::sanitizeName(const QString& s) const
{
    QString out;
    for (int i = 0; i < (int)s.length(); ++i) {
        const QChar c = s[i];
        const char ch = latin1Of(c);
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
            || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
        out += ok ? c : QChar('_');
        if (out.length() >= 160) { out = out.left(160); break; }
    }
    if (out.isEmpty()) out = qFromUtf8("item");
    return out;
}

QString VideoCache::itemPrefix(const QString& id, const QString& quality, bool audioOnly) const
{
    const QString q = quality.isEmpty() ? qFromUtf8("default") : quality;
    return sanitizeName(id) + qFromUtf8("_") + sanitizeName(q)
           + qFromUtf8("_") + (audioOnly ? qFromUtf8("ao") : qFromUtf8("av"));
}

QString VideoCache::prefixOf(const VideoCacheEntry& e) const
{
    if (!e.prefix.isEmpty()) return e.prefix;
    return itemPrefix(e.id, e.quality, e.audioOnly);
}

/* 清洗后同名(如 a/b 与 a_b)时加序号后缀, 保证磁盘前缀唯一. */
QString VideoCache::uniquePrefixLocked(const QString& base) const
{
    QMap<QString, bool> used;
    for (QMap<QString, VideoCacheEntry>::ConstIterator it = m_entries.begin();
         it != m_entries.end(); ++it) {
        const QString p = MAP_IT_DATA(it).prefix;
        if (!p.isEmpty()) used.insert(p, true);
    }
    if (!used.contains(base)) return base;
    for (int n = 2; n < 1000; ++n) {
        const QString cand = base + qFromUtf8("_") + QString::number(n);
        if (!used.contains(cand)) return cand;
    }
    return base + qFromUtf8("_x");
}

QString VideoCache::itemPath(const QString& prefix, const QString& ext) const
{
    return m_cacheDir + qFromUtf8("/") + prefix + ext;
}

void VideoCache::loadIndex()
{
    m_entries.clear();
    m_usedBytes = 0;
    const QString path = m_cacheDir + qFromUtf8("/index.meta");
    FILE* fp = ::fopen(qToStd(path).c_str(), "rb");
    if (!fp) return;
    char buf[4096];
    while (::fgets(buf, sizeof(buf), fp)) {
        const QString line = trimWs(QString::fromUtf8(buf));
        if (line.isEmpty() || line.startsWith(qFromUtf8("#"))) continue;
        std::vector<QString> parts;
        {
            QString cur;
            for (int i = 0; i < (int)line.length(); ++i) {
                if (line[i] == QChar('\t')) { parts.push_back(cur); cur = QString(); }
                else cur += line[i];
            }
            parts.push_back(cur);
        }
        if ((int)parts.size() < 9) continue;
        VideoCacheEntry e;
        e.id = parts[0];
        e.quality = parts[1];
        e.audioOnly = (parts[2] == qFromUtf8("1") || parts[2] == qFromUtf8("ao"));
        e.provider = parts[3];
        e.kind = parts[4];
        e.totalSize = parseI64Str(parts[5], NULL);
        e.cachedSize = parseI64Str(parts[6], NULL);
        e.completed = (parts[7] == qFromUtf8("1"));
        e.accessedAt = parseI64Str(parts[8], NULL);
        if ((int)parts.size() > 9) e.lastUrl = parts[9];
        if ((int)parts.size() > 10) e.referer = parts[10];
        if ((int)parts.size() > 11) e.userAgent = parts[11];
        if ((int)parts.size() > 12) e.proxy = parts[12];
        e.lastValidated = ((int)parts.size() > 13) ? parseI64Str(parts[13], NULL) : 0;
        e.prefix = ((int)parts.size() > 14 && !parts[14].isEmpty())
                       ? parts[14] : itemPrefix(e.id, e.quality, e.audioOnly);
        e.blockSize = 1024 * 1024;
        const QString key = makeKey(e.id, e.quality, e.audioOnly);
        m_entries.insert(key, e);
        if (e.cachedSize > 0) m_usedBytes += e.cachedSize;
    }
    ::fclose(fp);
}

void VideoCache::saveIndexLocked()
{
    const QString path = m_cacheDir + qFromUtf8("/index.meta");
    QString out;
    out += qFromUtf8("# votube video cache index v1\n");
    for (QMap<QString, VideoCacheEntry>::Iterator it = m_entries.begin(); it != m_entries.end(); ++it) {
        const VideoCacheEntry& e = MAP_IT_DATA(it);
        QString line;
        line += metaSafe(e.id); line += QChar('\t');
        line += metaSafe(e.quality); line += QChar('\t');
        line += e.audioOnly ? qFromUtf8("1") : qFromUtf8("0"); line += QChar('\t');
        line += metaSafe(e.provider); line += QChar('\t');
        line += metaSafe(e.kind); line += QChar('\t');
        line += qLL((qint64)e.totalSize); line += QChar('\t');
        line += qLL((qint64)e.cachedSize); line += QChar('\t');
        line += e.completed ? qFromUtf8("1") : qFromUtf8("0"); line += QChar('\t');
        line += qLL((qint64)e.accessedAt); line += QChar('\t');
        line += metaSafe(e.lastUrl); line += QChar('\t');
        line += metaSafe(e.referer); line += QChar('\t');
        line += metaSafe(e.userAgent); line += QChar('\t');
        line += metaSafe(e.proxy);
        line += QChar('\t');
        line += qLL((qint64)e.lastValidated);
        line += QChar('\t');
        line += metaSafe(e.prefix);
        line += QChar('\n');
        out += line;
    }
    writeFileAtomic(path, qbaUtf8Text(out));
}

VideoCacheEntry* VideoCache::findEntryLocked(const QString& key)
{
    QMap<QString, VideoCacheEntry>::Iterator it = m_entries.find(key);
    if (it == m_entries.end()) return 0;
    return &MAP_IT_DATA(it);
}

void VideoCache::upsertEntryLocked(const VideoCacheEntry& e)
{
    const QString key = makeKey(e.id, e.quality, e.audioOnly);
    m_entries.insert(key, e);
}

static void removeIfExists(const QString& path)
{
    if (fileExists(path)) QFile::remove(path);
}

void VideoCache::removeEntryFilesLocked(const QString& key)
{
    VideoCacheEntry* e = findEntryLocked(key);
    if (!e) return;
    const QString prefix = prefixOf(*e);
    /* 文件名可能同时是别条目的前缀(碰撞后缀 _2 等), 只删最长匹配属于本条目者. */
    QStringList allPrefixes;
    allPrefixes.push_back(prefix);
    for (QMap<QString, VideoCacheEntry>::ConstIterator it = m_entries.begin();
         it != m_entries.end(); ++it) {
        const QString p = prefixOf(MAP_IT_DATA(it));
        if (!p.isEmpty() && p != prefix) allPrefixes.push_back(p);
    }
    /* 统一按前缀清: *.meta/*.map/*.m3u8/*.dat/_p_/_s_/_k_/_i_ 等全部产物 */
    {
        DIR* dir = ::opendir(qToStd(m_cacheDir).c_str());
        if (dir) {
            const QString dirPath = m_cacheDir + qFromUtf8("/");
            struct dirent* de;
            while ((de = ::readdir(dir)) != NULL) {
                const QString name = qFromUtf8(de->d_name);
                QString best;
                for (QStringList::ConstIterator pi = allPrefixes.begin();
                     pi != allPrefixes.end(); ++pi) {
                    if (name.startsWith(*pi) && (*pi).length() > best.length()) best = *pi;
                }
                if (best != prefix) continue;
                ::remove(qToStd(dirPath + name).c_str());
            }
            ::closedir(dir);
        }
    }
    if (e->cachedSize > 0) m_usedBytes -= e->cachedSize;
    if (m_usedBytes < 0) m_usedBytes = 0;
    m_entries.remove(key);
    /* 同步清掉该条目的 HLS 子资源表项. */
    QStringList staleSubs;
    for (QMap<QString, HlsSub>::Iterator hs = m_hlsSubs.begin(); hs != m_hlsSubs.end(); ++hs) {
        if (MAP_IT_DATA(hs).entryKey == key) staleSubs.push_back(hs.key());
    }
    for (QStringList::ConstIterator si = staleSubs.begin(); si != staleSubs.end(); ++si)
        m_hlsSubs.remove(*si);
}

void VideoCache::evictIfNeededLocked(qint64 needBytes)
{
    const qint64 high = (qint64)((double)m_maxBytes * 0.95);
    const qint64 low = (qint64)((double)m_maxBytes * 0.85);
    if (m_usedBytes + needBytes <= high) return;
    /* 本会话注册过(正在播放/写入)的条目不许删: token -> key 即使用中集合. */
    QMap<QString, bool> inUse;
    for (QMap<QString, QString>::ConstIterator t = m_tokens.begin(); t != m_tokens.end(); ++t)
        inUse.insert(MAP_IT_DATA(t), true);
    /* LRU by accessedAt */
    while (m_usedBytes + needBytes > low && !m_entries.isEmpty()) {
        QString oldestKey;
        qint64 oldestAt = 0;
        bool has = false;
        for (QMap<QString, VideoCacheEntry>::Iterator it = m_entries.begin(); it != m_entries.end(); ++it) {
            if (inUse.contains(it.key())) continue;
            if (!has || MAP_IT_DATA(it).accessedAt < oldestAt) {
                has = true;
                oldestAt = MAP_IT_DATA(it).accessedAt;
                oldestKey = it.key();
            }
        }
        if (!has) break;   /* 全部使用中: 宁可超限也不删 */
        {
            QMap<QString, VideoCacheEntry>::Iterator oi = m_entries.find(oldestKey);
            const qint64 osize = (oi != m_entries.end()) ? MAP_IT_DATA(oi).cachedSize : 0;
            fprintf(stderr, "[cache.video] evict key=%s size=%lld total=%lld\n",
                    qToStd(oldestKey).c_str(), (long long)osize, (long long)m_usedBytes);
        }
        removeEntryFilesLocked(oldestKey);
    }
}

bool VideoCache::readMapLocked(const QString& prefix, std::vector<unsigned char>& bits, int& blockCount)
{
    bits.clear();
    blockCount = 0;
    const QString path = itemPath(prefix, qFromUtf8(".map"));
    const QByteArray d = readFileAll(path);
    if (d.isEmpty()) return false;
    /* format: "v1\nblockCount\n" + raw bytes */
    int nl1 = -1;
    int nl2 = -1;
    for (int i = 0; i < d.size(); ++i) {
        if (d[i] == '\n') { nl1 = i; break; }
    }
    if (nl1 < 0) return false;
    for (int i = nl1 + 1; i < d.size(); ++i) {
        if (d[i] == '\n') { nl2 = i; break; }
    }
    if (nl2 < 0) return false;
    blockCount = QString::fromLatin1(d.data() + nl1 + 1, nl2 - (nl1 + 1)).toInt();
    const int need = (blockCount + 7) / 8;
    if (d.size() < nl2 + 1 + need) return false;
    bits.assign((size_t)need, 0);
    for (int i = 0; i < need; ++i) bits[(size_t)i] = (unsigned char)d[nl2 + 1 + i];
    return true;
}

bool VideoCache::writeMapLocked(const QString& prefix, const std::vector<unsigned char>& bits, int blockCount)
{
    std::string d = "v1\n";
    char num[32];
    sprintf(num, "%d\n", blockCount);
    d += num;
    for (size_t i = 0; i < bits.size(); ++i) d += (char)bits[i];
    return writeFileAtomic(itemPath(prefix, qFromUtf8(".map")),
                           qbaFromData(d.data(), (int)d.size()));
}

bool VideoCache::hasBlock(const std::vector<unsigned char>& bits, int block) const
{
    const int idx = block / 8;
    const int bit = block % 8;
    if (idx < 0 || idx >= (int)bits.size()) return false;
    return (bits[(size_t)idx] & (unsigned char)(1 << bit)) != 0;
}

void VideoCache::setBlock(std::vector<unsigned char>& bits, int block)
{
    const int idx = block / 8;
    const int bit = block % 8;
    if (idx < 0) return;
    if (idx >= (int)bits.size()) bits.resize((size_t)idx + 1, 0);
    bits[(size_t)idx] = (unsigned char)(bits[(size_t)idx] | (unsigned char)(1 << bit));
}

bool VideoCache::ensureStarted(const QString& dataDir)
{
    pthread_mutex_lock(&m_mu);
    if (m_started) { pthread_mutex_unlock(&m_mu); return true; }
    m_cacheDir = dataDir + qFromUtf8("/votube_video_cache");
    mkdirP(m_cacheDir);
    mkdirP(m_cacheDir + qFromUtf8("/tmp"));
    /* HLS 本地路径的进程内随机盐: 本机其它进程不可枚举. */
    ::srand((unsigned)time(NULL) ^ (unsigned)::getpid());
    m_hlsSalt = qLL(nowMs()) + qFromUtf8("-") + QString::number((long)::rand())
                + qFromUtf8("-") + qLL((qint64)::getpid());
    /* 多线程使用 libcurl 前必须全局初始化一次. */
    curl_global_init(CURL_GLOBAL_DEFAULT);
    /* 24h 前的半成品视为残留: 正常原子写瞬时完成. */
    cleanStaleParts(m_cacheDir, 24LL * 3600LL * 1000LL);
    cleanStaleParts(m_cacheDir + qFromUtf8("/tmp"), 24LL * 3600LL * 1000LL);
    loadIndex(); /* no scan */
    fprintf(stderr, "[cache.video] start dir=%s entries=%d used=%lld limit=%lld\n",
            qToStd(m_cacheDir).c_str(), (int)m_entries.size(),
            (long long)m_usedBytes, (long long)m_maxBytes);

    m_listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (m_listenFd < 0) { pthread_mutex_unlock(&m_mu); return false; }
    int one = 1;
    setsockopt(m_listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);
    if (::bind(m_listenFd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        ::close(m_listenFd); m_listenFd = -1; pthread_mutex_unlock(&m_mu); return false;
    }
    if (::listen(m_listenFd, 16) != 0) {
        ::close(m_listenFd); m_listenFd = -1; pthread_mutex_unlock(&m_mu); return false;
    }
    struct sockaddr_in got;
    socklen_t gl = sizeof(got);
    if (::getsockname(m_listenFd, (struct sockaddr*)&got, &gl) == 0)
        m_port = (int)ntohs(got.sin_port);
    m_stop = false;
    m_started = true;
    pthread_create(&m_thread, NULL, &VideoCache::serverThreadMain, this);
    pthread_mutex_unlock(&m_mu);
    fprintf(stderr, "[cache.video] proxy listen 127.0.0.1:%d\n", m_port);
    return true;
}

void* VideoCache::serverThreadMain(void* arg)
{
    VideoCache* self = (VideoCache*)arg;
    self->serverLoop();
    return NULL;
}

void VideoCache::stop()
{
    pthread_mutex_lock(&m_mu);
    if (!m_started) { pthread_mutex_unlock(&m_mu); return; }
    m_stop = true;
    int fd = m_listenFd;
    m_listenFd = -1;
    pthread_mutex_unlock(&m_mu);
    /* 先 shutdown 再 close: 仅 close 不会唤醒另一线程阻塞中的 accept(). */
    if (fd >= 0) { ::shutdown(fd, SHUT_RDWR); ::close(fd); }
    pthread_join(m_thread, NULL);
    /* 等待连接线程收尾(最多 5s): 避免析构时仍有线程在用成员. */
    pthread_mutex_lock(&m_connMu);
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 5;
        while (m_activeConns > 0) {
            if (pthread_cond_timedwait(&m_connCond, &m_connMu, &ts) != 0) break;
        }
    }
    pthread_mutex_unlock(&m_connMu);
    pthread_mutex_lock(&m_mu);
    m_started = false;
    saveIndexLocked();
    pthread_mutex_unlock(&m_mu);
}

QString VideoCache::proxyUrlFor(const QString& provider, const QString& videoId,
                                const QString& quality, bool audioOnly,
                                const QString& originUrl, const QString& referer,
                                const QString& userAgent, const QString& proxy)
{
    if (!m_enabled || originUrl.isEmpty()) return originUrl;
    if (qToLower(originUrl.left(7)) == qFromUtf8("file://")) return originUrl;
    /* 避免本地代理环回 */
    if (qToLower(originUrl.left(17)) == qFromUtf8("http://127.0.0.1:")) return originUrl;
    if (!ensureStarted(Config::configDirPath())) return originUrl;

    pthread_mutex_lock(&m_mu);
    const QString key = makeKey(videoId, quality, audioOnly);
    const bool wantHls = isHlsUrl(originUrl);
    const QString ua = proxyUaOr(userAgent);
    VideoCacheEntry* e = findEntryLocked(key);
    if (e && ((e->kind == qFromUtf8("hls")) != wantHls)) {
        /* 同一 key 从 progressive 变 HLS(或反之): 旧分块表/文件作废. */
        removeEntryFilesLocked(key);
        e = 0;
    }
    if (e && m_ttlMs > 0 && (nowMs() - e->lastValidated) > m_ttlMs) {
        /* 过期: 丢弃分块表与文件; 本次播放重新回源校验并缓存. */
        fprintf(stderr, "[cache.video] ttl expired key=%s\n", qToStd(key).c_str());
        removeEntryFilesLocked(key);
        e = 0;
    }
    if (!e) {
        VideoCacheEntry ne;
        ne.id = videoId;
        ne.quality = quality.isEmpty() ? qFromUtf8("default") : quality;
        ne.audioOnly = audioOnly;
        ne.provider = provider;
        ne.kind = wantHls ? qFromUtf8("hls") : qFromUtf8("progressive");
        ne.totalSize = -1;
        ne.cachedSize = 0;
        ne.completed = false;
        ne.accessedAt = nowMs();
        ne.lastUrl = originUrl;
        ne.referer = referer;
        ne.userAgent = ua;
        ne.proxy = proxy;
        ne.blockSize = 1024 * 1024;
        ne.lastValidated = nowMs();
        ne.prefix = uniquePrefixLocked(itemPrefix(videoId, quality, audioOnly));
        upsertEntryLocked(ne);
    } else {
        e->accessedAt = nowMs();
        e->lastUrl = originUrl;
        e->provider = provider;
        e->referer = referer;
        e->userAgent = ua;
        e->proxy = proxy;
        e->lastValidated = nowMs();
        if (e->prefix.isEmpty())
            e->prefix = uniquePrefixLocked(itemPrefix(videoId, quality, audioOnly));
    }
    QString localUrl;
    if (wantHls) {
        VideoCacheEntry* se = findEntryLocked(key);
        const QString prefix = detachString(se ? prefixOf(*se)
                                               : itemPrefix(videoId, quality, audioOnly));
        HlsSub sub;
        sub.entryKey = key;
        sub.kind = qFromUtf8("playlist");
        sub.url = originUrl;
        sub.playlistId = 0;
        sub.index = 0;
        sub.rangeStart = -1;
        sub.rangeEnd = -1;
        m_hlsSubs.insert(prefix + qFromUtf8("/p0.m3u8"), sub);
        localUrl = qFromUtf8("http://127.0.0.1:") + QString::number(m_port)
                   + qFromUtf8("/hls/") + m_hlsSalt + qFromUtf8("/")
                   + prefix + qFromUtf8("/p0.m3u8");
    }
    /* 同一 key 只保留最新 token, 防止 token 表无限增长. */
    QStringList stale;
    for (QMap<QString, QString>::Iterator t = m_tokens.begin(); t != m_tokens.end(); ++t) {
        if (MAP_IT_DATA(t) == key) stale.push_back(t.key());
    }
    for (QStringList::ConstIterator si = stale.begin(); si != stale.end(); ++si) {
        m_tokenUrls.remove(*si);
        m_tokens.remove(*si);
    }
    /* token 带时间/pid 盐, 本机其它进程不可枚举. */
    const QString token = qLL(nowMs()) + qFromUtf8("-") + qLL((qint64)::getpid())
                          + qFromUtf8("-") + QString::number(m_nextToken++);
    m_tokens.insert(token, key);
    m_tokenUrls.insert(token, originUrl);
    saveIndexLocked();
    pthread_mutex_unlock(&m_mu);

    if (!localUrl.isEmpty()) return localUrl;
    return qFromUtf8("http://127.0.0.1:") + QString::number(m_port)
           + qFromUtf8("/v/") + token;
}

void VideoCache::updateOriginUrl(const QString& provider, const QString& videoId,
                                 const QString& quality, bool audioOnly,
                                 const QString& originUrl)
{
    pthread_mutex_lock(&m_mu);
    const QString key = makeKey(videoId, quality, audioOnly);
    VideoCacheEntry* e = findEntryLocked(key);
    if (e) {
        e->lastUrl = originUrl;
        e->provider = provider;
        for (QMap<QString, QString>::Iterator it = m_tokens.begin(); it != m_tokens.end(); ++it) {
            if (MAP_IT_DATA(it) == key) m_tokenUrls.insert(it.key(), originUrl);
        }
        saveIndexLocked();
    }
    pthread_mutex_unlock(&m_mu);
}

QString VideoCache::lookupOriginLocked(const QString& token, VideoCacheEntry& out, QString& keyOut)
{
    QMap<QString, QString>::Iterator it = m_tokens.find(token);
    if (it == m_tokens.end()) return QString();
    keyOut = detachString(MAP_IT_DATA(it));
    VideoCacheEntry* e = findEntryLocked(keyOut);
    if (!e) return QString();
    out = *e;
    /* 出锁后由连接线程使用, 必须与索引里的数据彻底脱钩. */
    detachEntryFields(out);
    QMap<QString, QString>::Iterator it2 = m_tokenUrls.find(token);
    if (it2 != m_tokenUrls.end()) return detachString(MAP_IT_DATA(it2));
    return detachString(e->lastUrl);
}

void VideoCache::beginConn()
{
    pthread_mutex_lock(&m_connMu);
    ++m_activeConns;
    pthread_mutex_unlock(&m_connMu);
}

void VideoCache::endConn()
{
    pthread_mutex_lock(&m_connMu);
    --m_activeConns;
    pthread_cond_broadcast(&m_connCond);
    pthread_mutex_unlock(&m_connMu);
}

struct ConnArg {
    VideoCache* self;
    int fd;
};

void* VideoCache::connThreadMain(void* arg)
{
    ConnArg* ca = (ConnArg*)arg;
    VideoCache* self = ca->self;
    const int fd = ca->fd;
    delete ca;
    self->handleClient(fd);
    ::close(fd);
    self->endConn();
    return NULL;
}

void VideoCache::serverLoop()
{
    while (!m_stop) {
        struct sockaddr_in caddr;
        socklen_t cl = sizeof(caddr);
        int fd = ::accept(m_listenFd, (struct sockaddr*)&caddr, &cl);
        if (fd < 0) {
            if (m_stop) break;
            continue;
        }
        /* 每连接一线程: 播放器(HLS http_multiple)会并行开连接, 单线程会互相阻塞. */
        ConnArg* ca = new ConnArg;
        ca->self = this;
        ca->fd = fd;
        pthread_t th;
        beginConn();   /* 先计数再建线程: stop() 不会漏等刚创建的连接 */
        if (pthread_create(&th, NULL, &VideoCache::connThreadMain, ca) == 0) {
            pthread_detach(th);
        } else {
            endConn();
            delete ca;
            handleClient(fd);
            ::close(fd);
        }
    }
}

static QString parseRequestTarget(const QString& reqLine)
{
    /* GET /v/123 HTTP/1.1 */
    const int sp1 = qIndexOf(reqLine, qFromUtf8(" "));
    if (sp1 < 0) return QString();
    const int sp2 = qIndexOf(reqLine, qFromUtf8(" "), sp1 + 1);
    if (sp2 < 0) return trimWs(reqLine.mid(sp1 + 1));
    return trimWs(reqLine.mid(sp1 + 1, sp2 - (sp1 + 1)));
}

void VideoCache::handleClient(int fd)
{
    /* 暂停/死连接不能永久占线程和 HLS 分片锁. */
    struct timeval rtv;
    rtv.tv_sec = 15;
    rtv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    struct timeval stv;
    stv.tv_sec = 30;
    stv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
    const QString reqLine = readLine(fd);
    if (reqLine.isEmpty()) return;
    const bool headOnly = qToLower(reqLine.left(5)) == qFromUtf8("head ");
    const QString target = parseRequestTarget(reqLine);
    QString rangeHeader;
    /* read headers */
    for (;;) {
        const QString line = readLine(fd);
        if (line.isEmpty()) break;
        const int colon = qIndexOf(line, qFromUtf8(":"));
        if (colon < 0) continue;
        const QString k = trimWs(qToLower(line.left(colon)));
        const QString v = trimWs(line.mid(colon + 1));
        if (k == qFromUtf8("range")) rangeHeader = v;
    }

    QString token;
    const QString prefix = qFromUtf8("/v/");
    if (qToLower(target.left(prefix.length())) == prefix)
        token = target.mid(prefix.length());
    const QString hlsPrefix = qFromUtf8("/hls/");
    if (qToLower(target.left(hlsPrefix.length())) == hlsPrefix) {
        serveHlsRequest(fd, target, rangeHeader, headOnly);
        return;
    }
    if (token.isEmpty()) {
        sendStr(fd, qFromUtf8("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"));
        return;
    }
    proxyOneRequest(fd, token, rangeHeader, headOnly);
}

struct HeaderCtx {
    qint64 contentLength;
    qint64 rangeStart;
    qint64 rangeEnd;
    qint64 rangeTotal;
    int statusCode;
    bool chunked;      /* 源站 Transfer-Encoding: chunked */
    QString contentType;
    QString lineBuf;   /* 跨回调的半行缓存: 回调不保证"一次=一整行" */
};

/* 解析单行响应头(行尾 \r 由 trimWs 去掉). */
static void parseHeaderLine(HeaderCtx* h, const QString& lineIn)
{
    const QString line = trimWs(lineIn);
    if (line.isEmpty()) return;
    const QString lower = qToLower(line);
    const QString cl = qFromUtf8("content-length:");
    const QString cr = qFromUtf8("content-range:");
    const QString ct = qFromUtf8("content-type:");
    const QString te = qFromUtf8("transfer-encoding:");
    if (qToLower(line.left(cl.length())) == cl) {
        h->contentLength = parseI64Str(trimWs(line.mid(cl.length())), NULL);
    } else if (qToLower(line.left(te.length())) == te) {
        if (qIndexOf(qToLower(line.mid(te.length())), qFromUtf8("chunked")) >= 0)
            h->chunked = true;
    } else if (qToLower(line.left(cr.length())) == cr) {
        /* bytes start-end/total */
        QString v = trimWs(line.mid(cr.length()));
        /* bytes 0-1/2 */
        int sp = qIndexOf(v, qFromUtf8(" "));
        if (sp >= 0) v = v.mid(sp + 1);
        int dash = qIndexOf(v, qFromUtf8("-"));
        int slash = qIndexOf(v, qFromUtf8("/"));
        if (dash > 0 && slash > dash) {
            h->rangeStart = parseI64Str(v.left(dash), NULL);
            h->rangeEnd = parseI64Str(v.mid(dash + 1, slash - (dash + 1)), NULL);
            const QString t = trimWs(v.mid(slash + 1));
            if (t != qFromUtf8("*")) h->rangeTotal = parseI64Str(t, NULL);
        }
    } else if (qToLower(line.left(ct.length())) == ct) {
        h->contentType = trimWs(line.mid(ct.length()));
    } else if (lower.startsWith(qFromUtf8("http/"))) {
        /* HTTP/1.1 206 ... */
        int sp = qIndexOf(line, qFromUtf8(" "));
        if (sp >= 0) h->statusCode = line.mid(sp + 1, 3).toInt();
    }
}

static size_t curlHeaderCb(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    HeaderCtx* h = (HeaderCtx*)userdata;
    const size_t n = size * nmemb;
    /* libcurl 的 header 回调按字节片给数据: 一次可能多行, 也可能把一行切开.
     * 必须跨回调拼行; 否则下一行残片会被并进上一个头的值里, 发出无冒号的
     * 非法响应头(实测 curl: Header without colon, cr 被解析成 0/n). */
    h->lineBuf += QString::fromUtf8(qbaFromData(ptr, (int)n));
    for (;;) {
        const int nl = qIndexOf(h->lineBuf, qFromUtf8("\n"));
        if (nl < 0) break;
        const QString one = h->lineBuf.left(nl);
        h->lineBuf = h->lineBuf.mid(nl + 1);
        parseHeaderLine(h, one);
    }
    if (h->lineBuf.length() > 8192) h->lineBuf = QString();  /* 防御: 无换行超长 */
    return n;
}

struct StreamCtx {
    int clientFd;
    FILE* cacheFp;
    qint64 offset;
    qint64 written;
    qint64 limit;
    bool ok;
    bool headersSent;
    HeaderCtx* hdr;
    QString contentType;
    bool headOnly;
    VideoCache* self;
    QString prefix;
    QString key;
    int blockSize;
    qint64 totalSize;
    bool cacheable;
    bool cacheWriteOk; /* fwrite/fflush 成功才允许标记块已缓存 */
    bool chunked;      /* 无 Content-Length: 用 chunked framing 可检测截断 */
    bool isManifest;   /* 首块为 #EXTM3U: 改走 HLS manifest 流程 */
    QString datPath;
};

static void sendRespHeaders(StreamCtx* s)
{
    if (s->headersSent) return;
    s->headersSent = true;
    /* 只有源站真回 206 才是区间响应; 源站在 200 里附带 Content-Range 时
     * 不能改写成 206 —— 播放器会按"可 seek 分段"解析, 与实际响应不符. */
    const bool partial = (s->hdr->statusCode == 206
                          && s->hdr->rangeStart >= 0
                          && s->hdr->rangeEnd >= s->hdr->rangeStart
                          && s->hdr->rangeTotal > 0);
    bool hasLen = false;
    QString resp;
    if (s->hdr->statusCode >= 400) {
        /* 源站错误(403 过期/404/410 等)原样透传: 播放器据此报错并触发
         * mainwindow 的 fallback 重新 resolve, 不能伪装成 200 喂错误页. */
        resp += qFromUtf8("HTTP/1.1 ");
        resp += QString::number(s->hdr->statusCode);
        resp += qFromUtf8(" Error\r\n");
        if (s->hdr->contentLength >= 0) {
            resp += qFromUtf8("Content-Length: ");
            resp += qLL((qint64)s->hdr->contentLength);
            resp += qFromUtf8("\r\n");
            hasLen = true;
        }
    } else if (partial) {
        resp += qFromUtf8("HTTP/1.1 206 Partial Content\r\n");
        resp += qFromUtf8("Content-Range: bytes ");
        resp += qLL((qint64)s->hdr->rangeStart);
        resp += qFromUtf8("-");
        resp += qLL((qint64)s->hdr->rangeEnd);
        resp += qFromUtf8("/");
        resp += qLL((qint64)s->hdr->rangeTotal);
        resp += qFromUtf8("\r\n");
        const qint64 len = (s->hdr->rangeEnd >= s->hdr->rangeStart)
                               ? (s->hdr->rangeEnd - s->hdr->rangeStart + 1)
                               : s->hdr->contentLength;
        if (len >= 0) {
            resp += qFromUtf8("Content-Length: ");
            resp += qLL((qint64)len);
            resp += qFromUtf8("\r\n");
            hasLen = true;
        }
    } else {
        resp += qFromUtf8("HTTP/1.1 200 OK\r\n");
        if (s->hdr->contentLength >= 0) {
            resp += qFromUtf8("Content-Length: ");
            resp += qLL((qint64)s->hdr->contentLength);
            resp += qFromUtf8("\r\n");
            hasLen = true;
        }
    }
    /* 无总长必须 chunked: 否则上游中断会被客户端当成正常结束. */
    if (!hasLen && !s->headOnly) {
        resp += qFromUtf8("Transfer-Encoding: chunked\r\n");
        s->chunked = true;
    }
    resp += qFromUtf8("Accept-Ranges: bytes\r\n");
    resp += qFromUtf8("Content-Type: ");
    resp += s->hdr->contentType.isEmpty() ? qFromUtf8("video/mp4") : s->hdr->contentType;
    resp += qFromUtf8("\r\nConnection: close\r\n\r\n");
    sendStr(s->clientFd, resp);
}

static size_t curlWriteBodyCb(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    StreamCtx* s = (StreamCtx*)userdata;
    const size_t n = size * nmemb;
    if (!s || !s->ok) return 0;
    if (n == 0) return 0;   /* 空块不能发 0 终止块 */
    if (!s->headersSent) {
        /* 内容嗅探: 无 .m3u8 后缀的 HLS manifest 也要走缓存/重写流程.
         * 先不向客户端发任何数据, 中止本连接后由调用方改走 HLS. */
        if (s->hdr->statusCode == 200 && s->offset == 0
            && ((n >= 7 && memcmp(ptr, "#EXTM3U", 7) == 0)
                || qIndexOf(qToLower(s->hdr->contentType), qFromUtf8("mpegurl")) >= 0)) {
            s->isManifest = true;
            return 0;
        }
        /* 源站实际响应决定缓存写入对齐:
         * 206 按 Content-Range 起点; 200(忽略 Range) 从 0 开始, 否则错位写坏缓存. */
        if (s->hdr->statusCode == 206 && s->hdr->rangeStart >= 0)
            s->offset = s->hdr->rangeStart;
        else
            s->offset = 0;
        s->cacheable = (s->hdr->statusCode < 400);
        sendRespHeaders(s);
    }
    if (s->headOnly) return n;
    /* 先发客户端再写缓存: 慢盘不阻塞播放, 且 .dat 不会出现"已写未发"的块. */
    if (s->chunked) {
        if (!sendChunk(s->clientFd, ptr, n)) { s->ok = false; return 0; }
    } else if (!sendAll(s->clientFd, ptr, n)) {
        s->ok = false;
        return 0;
    }
    const qint64 cacheAt = s->offset + s->written;
    s->written += (qint64)n;
    if (s->cacheable && !s->cacheFp) {
        /* 惰性打开: 错误响应(403 等)不产生空 .dat */
        s->cacheFp = ::fopen(qToStd(s->datPath).c_str(), "rb+");
        if (!s->cacheFp) s->cacheFp = ::fopen(qToStd(s->datPath).c_str(), "wb+");
        if (!s->cacheFp) s->cacheWriteOk = false;
    }
    if (s->cacheFp) {
        if (cxFseek(s->cacheFp, cacheAt, SEEK_SET) != 0) {
            fprintf(stderr, "[cache.video] cache seek failed\n");
            ::fclose(s->cacheFp);
            s->cacheFp = NULL;
            s->cacheWriteOk = false;
        } else {
            size_t wn = ::fwrite(ptr, 1, n, s->cacheFp);
            if (wn != n) {
                /* cache write failed; keep streaming */
                fprintf(stderr, "[cache.video] cache write failed\n");
                ::fclose(s->cacheFp);
                s->cacheFp = NULL;
                s->cacheWriteOk = false;
            } else if (::fflush(s->cacheFp) != 0) {
                fprintf(stderr, "[cache.video] cache flush failed\n");
                ::fclose(s->cacheFp);
                s->cacheFp = NULL;
                s->cacheWriteOk = false;
            }
        }
    }
    return n;
}

bool VideoCache::proxyOneRequest(int fd, const QString& token, const QString& rangeHeader,
                                 bool headOnly)
{
    VideoCacheEntry e;
    QString key;
    QString origin;
    QString cacheDir;
    pthread_mutex_lock(&m_mu);
    cacheDir = detachString(m_cacheDir);
    origin = lookupOriginLocked(token, e, key);
    pthread_mutex_unlock(&m_mu);
    if (origin.isEmpty()) {
        sendStr(fd, qFromUtf8("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"));
        return false;
    }

    const QString prefix = prefixOf(e);
    /* 线程内只用出锁前做好的独立副本, 不直接读 m_cacheDir. */
    const QString datPath = cacheDir + qFromUtf8("/") + prefix + qFromUtf8(".dat");
    const int blockSize = e.blockSize > 0 ? e.blockSize : 1024 * 1024;

    /* try serve from cache when we know total size and range is fully cached */
    qint64 totalKnown = e.totalSize;
    qint64 reqStart = 0;
    qint64 reqEnd = -1;
    const bool hasRange = parseRangeHeader(rangeHeader, totalKnown > 0 ? totalKnown : 0, &reqStart, &reqEnd);
    (void)hasRange;

    pthread_mutex_lock(&m_mu);
    std::vector<unsigned char> bits;
    int blockCount = 0;
    readMapLocked(prefix, bits, blockCount);
    VideoCacheEntry* cur = findEntryLocked(key);
    if (cur) {
        cur->accessedAt = nowMs();
        totalKnown = cur->totalSize;
        /* completed 条目必须与磁盘文件等长; 旧版本截断数据直接作废. */
        if (cur->completed && totalKnown > 0) {
            struct stat st;
            if (::stat(qToStd(datPath).c_str(), &st) != 0
                || (qint64)st.st_size < totalKnown) {
                removeEntryFilesLocked(key);
                cur = 0;
                totalKnown = -1;
                bits.clear();
                blockCount = 0;
            }
        }
    }
    pthread_mutex_unlock(&m_mu);

    if (totalKnown > 0 && reqEnd < 0) reqEnd = totalKnown - 1;
    if (totalKnown > 0 && reqStart >= 0 && reqEnd >= reqStart) {
        int b0 = (int)(reqStart / blockSize);
        int b1 = (int)(reqEnd / blockSize);
        bool allCached = (blockCount > 0);
        for (int b = b0; b <= b1 && allCached; ++b) {
            if (b >= blockCount || !hasBlock(bits, b)) allCached = false;
        }
        if (allCached && fileExists(datPath)) {
            FILE* fp = ::fopen(qToStd(datPath).c_str(), "rb");
            if (fp) {
                qint64 len = reqEnd - reqStart + 1;
                pthread_mutex_lock(&m_mu);
                ++m_hits;
                m_hitBytes += len;
                pthread_mutex_unlock(&m_mu);
                QString resp;
                resp += qFromUtf8("HTTP/1.1 206 Partial Content\r\n");
                resp += qFromUtf8("Accept-Ranges: bytes\r\n");
                resp += qFromUtf8("Content-Type: video/mp4\r\n");
                resp += qFromUtf8("Content-Range: bytes ");
                resp += qLL((qint64)reqStart) + qFromUtf8("-")
                        + qLL((qint64)reqEnd) + qFromUtf8("/")
                        + qLL((qint64)totalKnown) + qFromUtf8("\r\n");
                resp += qFromUtf8("Content-Length: ") + qLL((qint64)len) + qFromUtf8("\r\n");
                resp += qFromUtf8("Connection: close\r\n\r\n");
                if (!sendStr(fd, resp)) { ::fclose(fp); return false; }
                if (!headOnly) {
                    cxFseek(fp, reqStart, SEEK_SET);
                    char buf[65536];
                    qint64 left = len;
                    while (left > 0) {
                        size_t want = (size_t)(left > (qint64)sizeof(buf) ? (qint64)sizeof(buf) : left);
                        size_t rn = ::fread(buf, 1, want, fp);
                        if (rn == 0) break;
                        if (!sendAll(fd, buf, rn)) { ::fclose(fp); return false; }
                        left -= (qint64)rn;
                    }
                }
                ::fclose(fp);
                fprintf(stderr, "[cache.video] hit id=%s q=%s ao=%d range=%lld-%lld\n",
                        qToStd(e.id).c_str(), qToStd(e.quality).c_str(), e.audioOnly ? 1 : 0,
                        (long long)reqStart, (long long)reqEnd);
                return true;
            }
        }
    }

    /* miss/partial: fetch from origin for requested range (or from 0) */
    {
        pthread_mutex_lock(&m_mu);
        ++m_misses;
        pthread_mutex_unlock(&m_mu);
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        sendStr(fd, qFromUtf8("HTTP/1.1 502 Bad Gateway\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"));
        return false;
    }
    HeaderCtx hdr;
    hdr.contentLength = -1; hdr.rangeStart = -1; hdr.rangeEnd = -1; hdr.rangeTotal = -1; hdr.statusCode = 0;
    hdr.chunked = false;
    StreamCtx ctx;
    ctx.clientFd = fd;
    ctx.cacheFp = NULL;
    ctx.offset = reqStart;
    ctx.written = 0;
    ctx.limit = -1;
    ctx.ok = true;
    ctx.headersSent = false;
    ctx.hdr = &hdr;
    ctx.headOnly = headOnly;
    ctx.self = this;
    ctx.prefix = prefix;
    ctx.key = key;
    ctx.blockSize = blockSize;
    ctx.totalSize = totalKnown;
    ctx.cacheable = true;
    ctx.cacheWriteOk = true;
    ctx.chunked = false;
    ctx.isManifest = false;
    ctx.datPath = datPath;

    QString fetchUrl = origin;
    curl_easy_setopt(curl, CURLOPT_URL, qToStd(fetchUrl).c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curlHeaderCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hdr);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteBodyCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (headOnly) curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);

    struct curl_slist* hdrs = NULL;
    if (!rangeHeader.isEmpty()) {
        hdrs = curl_slist_append(hdrs, qToStd(qFromUtf8("Range: ") + rangeHeader).c_str());
    } else {
        /* no range: stream from 0 */
        ctx.offset = 0;
        reqStart = 0;
    }
    const QString ua = proxyUaOr(e.userAgent);
    if (!ua.isEmpty())
        curl_easy_setopt(curl, CURLOPT_USERAGENT, qToStd(ua).c_str());
    if (!e.referer.isEmpty()) {
        hdrs = curl_slist_append(hdrs, qToStd(qFromUtf8("Referer: ") + e.referer).c_str());
    }
    if (!e.proxy.isEmpty()) {
        curl_easy_setopt(curl, CURLOPT_PROXY, qToStd(e.proxy).c_str());
    }
    if (hdrs) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);

    fprintf(stderr, "[cache.video] miss id=%s q=%s ao=%d reqRange=%s origin=%s\n",
            qToStd(e.id).c_str(), qToStd(e.quality).c_str(), e.audioOnly ? 1 : 0,
            qToStd(rangeHeader).c_str(), qToStd(origin).c_str());
    CURLcode rc = curl_easy_perform(curl);
    /* 同一地址瞬时重试一次:只在尚未向客户端发出任何数据时. */
    if (ctx.ok && !ctx.headersSent && !ctx.isManifest
        && (rc != CURLE_OK || hdr.statusCode >= 500)) {
        fprintf(stderr, "[cache.video] retry once id=%s rc=%d http=%d\n",
                qToStd(e.id).c_str(), (int)rc, (int)hdr.statusCode);
        hdr.contentLength = -1; hdr.rangeStart = -1; hdr.rangeEnd = -1;
        hdr.rangeTotal = -1; hdr.statusCode = 0; hdr.chunked = false;
        ctx.written = 0;
        ctx.chunked = false;
        rc = curl_easy_perform(curl);
    }
    fprintf(stderr,
            "[cache.video] done id=%s http=%d rc=%d body=%lld sent=%d "
            "cl=%lld cr=%lld-%lld/%lld\n",
            qToStd(e.id).c_str(), (int)hdr.statusCode, (int)rc,
            (long long)ctx.written, ctx.headersSent ? 1 : 0,
            (long long)hdr.contentLength, (long long)hdr.rangeStart,
            (long long)hdr.rangeEnd, (long long)hdr.rangeTotal);
    if (hdrs) curl_slist_free_all(hdrs);
    if (ctx.cacheFp) { ::fflush(ctx.cacheFp); ::fclose(ctx.cacheFp); ctx.cacheFp = NULL; }
    if (ctx.isManifest) {
        /* 首块是 manifest: 本次传输已中止(未发任何数据), 改走 HLS 重写流程. */
        HlsSub hsub;
        hsub.entryKey = key;
        hsub.kind = qFromUtf8("playlist");
        hsub.url = origin;
        hsub.playlistId = 0;
        hsub.index = 0;
        hsub.rangeStart = -1;
        hsub.rangeEnd = -1;
        serveHlsPlaylist(fd, hsub, e, cacheDir, prefix, headOnly);
        return true;
    }
    if (headOnly && !ctx.headersSent && hdr.statusCode > 0) {
        /* HEAD 无 body 回调, 头在 perform 后统一回给客户端. */
        sendRespHeaders(&ctx);
    }
    if (!ctx.headersSent) {
        /* curl failed before headers */
        sendStr(fd, qFromUtf8("HTTP/1.1 502 Bad Gateway\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"));
    }
    curl_easy_cleanup(curl);

    /* 正常结束才发 chunked 终止块; 上游失败/客户端断开则不发, 并 RST. */
    if (!headOnly && ctx.chunked && ctx.headersSent && ctx.ok && rc == CURLE_OK)
        sendStr(fd, qFromUtf8("0\r\n\r\n"));
    /* 客户端已断开(ctx.ok=false)时普通关闭, 避免 RST 丢弃在途数据. */
    if (!headOnly && ctx.headersSent && ctx.ok && rc != CURLE_OK)
        abortiveClose(fd);
    /* 源地址失效:通知主线程重新解析, 仍走代理. */
    if (hdr.statusCode == 403 || hdr.statusCode == 404 || hdr.statusCode == 410) {
        std::function<void(const QString&)> cb;
        pthread_mutex_lock(&m_mu);
        cb = m_originStaleCb;
        pthread_mutex_unlock(&m_mu);
        if (cb) cb(key);
    }

    /* 中断也提交已完整覆盖的块: 暂停/seek/网络错误不再丢掉整段进度. */
    if (!headOnly && ctx.cacheable && ctx.cacheWriteOk && ctx.written > 0
        && (hdr.statusCode == 200 || hdr.statusCode == 206)) {
        pthread_mutex_lock(&m_mu);
        VideoCacheEntry* ce = findEntryLocked(key);
        std::vector<unsigned char> bits2;
        int blockCount2 = 0;
        readMapLocked(prefix, bits2, blockCount2);
        qint64 total = hdr.rangeTotal > 0 ? hdr.rangeTotal : (hdr.contentLength > 0 && ctx.offset == 0 ? hdr.contentLength : totalKnown);
        if (total <= 0 && ctx.offset == 0 && rc == CURLE_OK && ctx.written > 0
            && hdr.statusCode == 200 && hdr.chunked)
            total = ctx.written;   /* 源站 chunked 正常终止: 总长=已收字节 */
        if (ce && total > 0) ce->totalSize = total;
        const qint64 end = ctx.offset + ctx.written;
        int newBlockCount = (total > 0) ? (int)((total + blockSize - 1) / blockSize)
                                        : (int)((end + blockSize - 1) / blockSize);
        if (newBlockCount < blockCount2) newBlockCount = blockCount2;
        if ((int)bits2.size() < (newBlockCount + 7) / 8) bits2.resize((size_t)((newBlockCount + 7) / 8), 0);
        /* mark fully covered blocks */
        const qint64 start = ctx.offset;
        int b0 = (int)(start / blockSize);
        int b1 = (int)((end - 1) / blockSize);
        for (int b = b0; b <= b1; ++b) {
            const qint64 bs = (qint64)b * blockSize;
            const qint64 be = (total > 0) ? qMin64(bs + blockSize, total)
                                          : bs + blockSize;
            if (start <= bs && end >= be) setBlock(bits2, b);
        }
        writeMapLocked(prefix, bits2, newBlockCount);
        /* recompute cached size roughly */
        qint64 cached = 0;
        for (int b = 0; b < newBlockCount; ++b) {
            if (hasBlock(bits2, b)) {
                const qint64 bs = (qint64)b * blockSize;
                const qint64 be = total > 0 ? qMin64(bs + blockSize, total) : bs + blockSize;
                cached += (be - bs);
            }
        }
        if (ce) {
            const qint64 delta = cached - ce->cachedSize;
            ce->cachedSize = cached;
            m_usedBytes += delta;
            if (m_usedBytes < 0) m_usedBytes = 0;
            ce->completed = (total > 0 && cached >= total);
            ce->accessedAt = nowMs();
        }
        saveIndexLocked();
        evictIfNeededLocked(0);
        pthread_mutex_unlock(&m_mu);
    }

    return rc == CURLE_OK && ctx.ok;
}

/* ── HLS(VOD) 实现 ─────────────────────────────────────────────── */

bool VideoCache::isHlsUrl(const QString& url) const
{
    const QString lower = qToLower(url);
    return qIndexOf(lower, qFromUtf8(".m3u8")) >= 0
           || qIndexOf(lower, qFromUtf8(".m3u")) >= 0;
}

bool VideoCache::fetchHlsToMemory(const VideoCacheEntry& e, const QString& url,
                                  QByteArray* body, QString* effectiveUrl, QString* contentType)
{
    *body = QByteArray();
    *effectiveUrl = QString();
    *contentType = QString();
    CURL* curl = curl_easy_init();
    if (!curl) return false;
    std::string buf;
    curl_easy_setopt(curl, CURLOPT_URL, qToStd(url).c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlMemCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    const QString ua = proxyUaOr(e.userAgent);
    if (!ua.isEmpty())
        curl_easy_setopt(curl, CURLOPT_USERAGENT, qToStd(ua).c_str());
    struct curl_slist* hdrs = NULL;
    if (!e.referer.isEmpty())
        hdrs = curl_slist_append(hdrs, qToStd(qFromUtf8("Referer: ") + e.referer).c_str());
    if (hdrs) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    if (!e.proxy.isEmpty())
        curl_easy_setopt(curl, CURLOPT_PROXY, qToStd(e.proxy).c_str());
    const CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    char* eff = NULL;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);
    char* ct = NULL;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct);
    if (eff) *effectiveUrl = qFromUtf8(eff);
    if (ct) *contentType = qFromUtf8(ct);
    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK || code >= 400) return false;
    *body = qbaFromData(buf.data(), (int)buf.size());
    return true;
}

void VideoCache::serveHlsRequest(int fd, const QString& target,
                                 const QString& rangeHeader, bool headOnly)
{
    Q_UNUSED(rangeHeader);
    QString path = target;
    const int qm = qIndexOf(path, qFromUtf8("?"));
    if (qm >= 0) path = path.left(qm);
    const QString hlsPrefix = qFromUtf8("/hls/");
    if (qToLower(path.left(hlsPrefix.length())) != hlsPrefix) {
        sendStr(fd, qFromUtf8("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"));
        return;
    }
    const QString rest = path.mid(hlsPrefix.length());
    const int slash = qIndexOf(rest, qFromUtf8("/"));
    if (slash < 0) {
        sendStr(fd, qFromUtf8("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"));
        return;
    }
    const QString salt = rest.left(slash);
    const QString subPath = rest.mid(slash + 1);

    HlsSub sub;
    VideoCacheEntry entry;
    QString cacheDir;
    QString prefix;
    bool found = false;
    pthread_mutex_lock(&m_mu);
    if (salt == m_hlsSalt) {
        QMap<QString, HlsSub>::Iterator it = m_hlsSubs.find(subPath);
        if (it != m_hlsSubs.end()) {
            sub = MAP_IT_DATA(it);
            sub.entryKey = detachString(sub.entryKey);
            sub.kind = detachString(sub.kind);
            sub.url = detachString(sub.url);
            VideoCacheEntry* e = findEntryLocked(sub.entryKey);
            if (e) {
                entry = *e;
                detachEntryFields(entry);
                e->accessedAt = nowMs();
                prefix = detachString(prefixOf(entry));
                found = true;
            }
        }
        cacheDir = detachString(m_cacheDir);
    }
    pthread_mutex_unlock(&m_mu);
    if (!found) {
        sendStr(fd, qFromUtf8("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"));
        return;
    }

    if (sub.kind == qFromUtf8("playlist"))
        serveHlsPlaylist(fd, sub, entry, cacheDir, prefix, headOnly);
    else
        serveHlsResource(fd, sub, entry, cacheDir, prefix, headOnly);
}

void VideoCache::serveHlsPlaylist(int fd, const HlsSub& sub, const VideoCacheEntry& entry,
                                  const QString& cacheDir, const QString& prefix, bool headOnly)
{
    QByteArray bodyBytes;
    QString effUrl;
    QString contentType;
    bool ok = fetchHlsToMemory(entry, sub.url, &bodyBytes, &effUrl, &contentType);
    const QString snapPath = cacheDir + qFromUtf8("/") + prefix + qFromUtf8("_pl")
                             + QString::number(sub.playlistId) + qFromUtf8(".m3u8");
    if (!ok || bodyBytes.isEmpty()) {
        const QByteArray snap = readFileAll(snapPath);
        if (!snap.isEmpty()) {
            bodyBytes = snap;
            effUrl = sub.url;
            ok = true;
        }
    }
    if (!ok) {
        sendHttpResponse(fd, 502, qFromUtf8("Bad Gateway"), qFromUtf8("text/plain"),
                         QByteArray(), headOnly);
        return;
    }
    const QString text = stripBom(QString::fromUtf8(bodyBytes));
    if (!text.startsWith(qFromUtf8("#EXTM3U"))) {
        sendHttpResponse(fd, 200, qFromUtf8("OK"),
                         contentType.isEmpty() ? qFromUtf8("application/octet-stream") : contentType,
                         bodyBytes, headOnly);
        return;
    }
    const QString playlistCt = qFromUtf8("application/vnd.apple.mpegurl");
    QStringList lines;
    splitLines(text, lines);
    if (hlsIsDrm(lines)) {
        /* DRM: 原样透传, 子资源由播放器直连源站. */
        sendHttpResponse(fd, 200, qFromUtf8("OK"), playlistCt, qbaUtf8Text(text), headOnly);
        return;
    }
    const bool master = hlsIsMaster(lines);
    if (!master && !hlsHasEndlist(lines)) {
        /* live: 原样透传(只缓存 VOD). */
        sendHttpResponse(fd, 200, qFromUtf8("OK"), playlistCt, qbaUtf8Text(text), headOnly);
        return;
    }

    /* 结构失效: 标签骨架(URI 占位)变化时丢弃旧缓存, 防止分片与位图错配. */
    {
        QString norm;
        for (int i = 0; i < (int)lines.size(); ++i)
            norm += normalizeHlsLine(lines[i]) + QChar('\n');
        const QString normPath = cacheDir + qFromUtf8("/") + prefix + qFromUtf8("_pl")
                                 + QString::number(sub.playlistId) + qFromUtf8(".norm");
        const QByteArray oldNorm = readFileAll(normPath);
        const bool changed = !oldNorm.isEmpty() && QString::fromUtf8(oldNorm) != norm;
        if (changed && master) {
            /* variant 编号会重排: 整个条目重置, 并恢复当前 playlist 的登记. */
            pthread_mutex_lock(&m_mu);
            removeEntryFilesLocked(sub.entryKey);
            VideoCacheEntry ne = entry;
            ne.cachedSize = 0;
            ne.completed = false;
            ne.accessedAt = nowMs();
            m_entries.insert(sub.entryKey, ne);
            HlsSub cur = sub;
            cur.entryKey = detachString(cur.entryKey);
            cur.kind = detachString(cur.kind);
            cur.url = detachString(cur.url);
            m_hlsSubs.insert(prefix + qFromUtf8("/p")
                                 + QString::number(sub.playlistId) + qFromUtf8(".m3u8"), cur);
            saveIndexLocked();
            pthread_mutex_unlock(&m_mu);
            fprintf(stderr, "[cache.video] hls master changed: entry reset\n");
        } else if (changed) {
            invalidateHlsVariant(cacheDir, prefix, sub.playlistId, sub.entryKey);
        }
        if (changed || oldNorm.isEmpty())
            writeFileAtomic(normPath, qbaUtf8Text(norm));
    }

    /* 原始 manifest 快照: 回源失败时回退. */
    writeFileAtomic(snapPath, qbaUtf8Text(text));

    QString salt;
    pthread_mutex_lock(&m_mu);
    salt = detachString(m_hlsSalt);
    pthread_mutex_unlock(&m_mu);
    const QString baseLocal = qFromUtf8("http://127.0.0.1:") + QString::number(m_port)
                              + qFromUtf8("/hls/") + salt + qFromUtf8("/") + prefix
                              + qFromUtf8("/");

    if (master) {
        int nextPlid = 1;
        int keyIdx = 0;
        pthread_mutex_lock(&m_mu);
        for (int i = 0; i < (int)lines.size(); ++i) {
            const QString line = lines[i];
            if (line.startsWith(qFromUtf8("#EXT-X-MEDIA:"))
                || line.startsWith(qFromUtf8("#EXT-X-I-FRAME-STREAM-INF:"))) {
                const QString uri = attrValue(line, qFromUtf8("URI"));
                if (!uri.isEmpty() && !qToLower(uri).startsWith(qFromUtf8("data:"))) {
                    const int plid = nextPlid++;
                    const QString rel = qFromUtf8("p") + QString::number(plid) + qFromUtf8(".m3u8");
                    lines[i] = replaceAttrValue(line, qFromUtf8("URI"), baseLocal + rel);
                    HlsSub s;
                    s.entryKey = sub.entryKey;
                    s.kind = qFromUtf8("playlist");
                    s.url = resolveUrl(effUrl, uri);
                    s.playlistId = plid;
                    s.index = 0;
                    s.rangeStart = -1;
                    s.rangeEnd = -1;
                    m_hlsSubs.insert(prefix + qFromUtf8("/") + rel, s);
                }
                continue;
            }
            if (line.startsWith(qFromUtf8("#EXT-X-SESSION-KEY:"))) {
                const QString uri = attrValue(line, qFromUtf8("URI"));
                if (!uri.isEmpty() && qIndexOf(line, qFromUtf8("METHOD=NONE")) < 0) {
                    const int ki = keyIdx++;
                    const QString rel = qFromUtf8("p0/k") + QString::number(ki);
                    lines[i] = replaceAttrValue(line, qFromUtf8("URI"), baseLocal + rel);
                    HlsSub s;
                    s.entryKey = sub.entryKey;
                    s.kind = qFromUtf8("key");
                    s.url = resolveUrl(effUrl, uri);
                    s.playlistId = 0;
                    s.index = ki;
                    s.rangeStart = -1;
                    s.rangeEnd = -1;
                    m_hlsSubs.insert(prefix + qFromUtf8("/") + rel, s);
                }
                continue;
            }
            if (line.startsWith(qFromUtf8("#"))) continue;
            if (line.isEmpty()) continue;
            const int plid = nextPlid++;
            const QString rel = qFromUtf8("p") + QString::number(plid) + qFromUtf8(".m3u8");
            HlsSub s;
            s.entryKey = sub.entryKey;
            s.kind = qFromUtf8("playlist");
            s.url = resolveUrl(effUrl, line);
            s.playlistId = plid;
            s.index = 0;
            s.rangeStart = -1;
            s.rangeEnd = -1;
            m_hlsSubs.insert(prefix + qFromUtf8("/") + rel, s);
            lines[i] = baseLocal + rel;
        }
        pthread_mutex_unlock(&m_mu);
    } else {
        const int plid = sub.playlistId;
        int seq = 0;
        int keyIdx = 0;
        int initIdx = 0;
        int pendingLen = -1;
        int pendingOff = -1;
        QString lastRangeUri;
        qint64 lastRangeEnd = -1;
        pthread_mutex_lock(&m_mu);
        for (int i = 0; i < (int)lines.size(); ++i) {
            const QString line = lines[i];
            if (line.startsWith(qFromUtf8("#EXT-X-BYTERANGE:"))) {
                const QString v = trimWs(line.mid(17));
                const int at = qIndexOf(v, qFromUtf8("@"));
                bool okLen = false;
                if (at >= 0) {
                    pendingLen = (int)parseI64Str(v.left(at), &okLen);
                    pendingOff = (int)parseI64Str(v.mid(at + 1), NULL);
                } else {
                    pendingLen = (int)parseI64Str(v, &okLen);
                    pendingOff = -1;
                }
                if (!okLen) { pendingLen = -1; pendingOff = -1; }
                /* 去掉 tag: 每个重写后的 URI 都是独立、完整的分片. */
                lines[i] = QString();
                continue;
            }
            if (line.startsWith(qFromUtf8("#EXT-X-KEY:"))) {
                if (qIndexOf(line, qFromUtf8("METHOD=NONE")) < 0) {
                    const QString uri = attrValue(line, qFromUtf8("URI"));
                    if (!uri.isEmpty() && !qToLower(uri).startsWith(qFromUtf8("data:"))) {
                        const int ki = keyIdx++;
                        const QString rel = qFromUtf8("p") + QString::number(plid)
                                            + qFromUtf8("/k") + QString::number(ki);
                        lines[i] = replaceAttrValue(line, qFromUtf8("URI"), baseLocal + rel);
                        HlsSub s;
                        s.entryKey = sub.entryKey;
                        s.kind = qFromUtf8("key");
                        s.url = resolveUrl(effUrl, uri);
                        s.playlistId = plid;
                        s.index = ki;
                        s.rangeStart = -1;
                        s.rangeEnd = -1;
                        m_hlsSubs.insert(prefix + qFromUtf8("/") + rel, s);
                    }
                }
                continue;
            }
            if (line.startsWith(qFromUtf8("#EXT-X-MAP:"))) {
                const QString uri = attrValue(line, qFromUtf8("URI"));
                if (!uri.isEmpty()) {
                    const int ii = initIdx++;
                    qint64 rs = -1;
                    qint64 re = -1;
                    QString l2 = line;
                    const QString br = attrValue(line, qFromUtf8("BYTERANGE"));
                    if (!br.isEmpty()) {
                        const int at = qIndexOf(br, qFromUtf8("@"));
                        bool ok1 = false;
                        qint64 len = 0;
                        qint64 off = 0;
                        if (at >= 0) {
                            len = parseI64Str(br.left(at), &ok1);
                            off = parseI64Str(br.mid(at + 1), NULL);
                        } else {
                            len = parseI64Str(br, &ok1);
                            off = 0;
                        }
                        if (ok1 && len > 0) { rs = off; re = off + len - 1; }
                        /* 移除整个 BYTERANGE 属性(含前导逗号), 由代理内部处理. */
                        const int bp = qIndexOf(l2, qFromUtf8("BYTERANGE=\""));
                        if (bp >= 0) {
                            int bstart = bp;
                            int bend = qIndexOf(l2, qFromUtf8("\""), bp + 11);
                            if (bend >= 0) {
                                bend += 1;
                                if (bstart > 0 && l2[bstart - 1] == QChar(',')) bstart -= 1;
                                l2 = l2.left(bstart) + l2.mid(bend);
                            }
                        }
                    }
                    HlsSub s;
                    s.entryKey = sub.entryKey;
                    s.kind = qFromUtf8("init");
                    s.url = resolveUrl(effUrl, uri);
                    s.playlistId = plid;
                    s.index = ii;
                    s.rangeStart = rs;
                    s.rangeEnd = re;
                    const QString rel = qFromUtf8("p") + QString::number(plid)
                                        + qFromUtf8("/init") + QString::number(ii)
                                        + pickHlsSegExt(s.url, qFromUtf8(".mp4"));
                    lines[i] = replaceAttrValue(l2, qFromUtf8("URI"), baseLocal + rel);
                    m_hlsSubs.insert(prefix + qFromUtf8("/") + rel, s);
                }
                continue;
            }
            if (line.startsWith(qFromUtf8("#"))) continue;
            if (line.isEmpty()) continue;
            const QString uri = line;
            qint64 rs = -1;
            qint64 re = -1;
            if (pendingLen >= 0) {
                qint64 off = pendingOff;
                if (off < 0) off = (uri == lastRangeUri && lastRangeEnd >= 0) ? lastRangeEnd : 0;
                rs = off;
                re = off + pendingLen - 1;
                lastRangeUri = uri;
                lastRangeEnd = re + 1;
            }
            pendingLen = -1;
            pendingOff = -1;
            const int sq = seq++;
            HlsSub s;
            s.entryKey = sub.entryKey;
            s.kind = qFromUtf8("segment");
            s.url = resolveUrl(effUrl, uri);
            s.playlistId = plid;
            s.index = sq;
            s.rangeStart = rs;
            s.rangeEnd = re;
            const QString rel = qFromUtf8("p") + QString::number(plid)
                                + qFromUtf8("/s") + QString::number(sq)
                                + pickHlsSegExt(s.url, qFromUtf8(".ts"));
            m_hlsSubs.insert(prefix + qFromUtf8("/") + rel, s);
            lines[i] = baseLocal + rel;
        }
        pthread_mutex_unlock(&m_mu);
    }

    QString rewritten;
    for (int i = 0; i < (int)lines.size(); ++i) {
        if (lines[i].isEmpty()) continue;
        rewritten += lines[i];
        rewritten += QChar('\n');
    }
    sendHttpResponse(fd, 200, qFromUtf8("OK"), playlistCt, qbaUtf8Text(rewritten), headOnly);
}

namespace {

struct SegCtx {
    int fd;
    FILE* fp;
    bool ok;
    bool writeOk;      /* tmp 写入/fflush 成功才允许 rename + 标记 */
    bool chunked;
    bool headersSent;
    HeaderCtx* hdr;
};

static size_t curlSegCb(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    SegCtx* s = (SegCtx*)userdata;
    const size_t n = size * nmemb;
    if (!s || !s->ok) return 0;
    if (n == 0) return 0;   /* 空块不能发 0 终止块 */
    if (!s->headersSent) {
        s->headersSent = true;
        QString resp;
        qint64 len = -1;
        if (s->hdr->statusCode == 206 && s->hdr->rangeStart >= 0
            && s->hdr->rangeEnd >= s->hdr->rangeStart)
            len = s->hdr->rangeEnd - s->hdr->rangeStart + 1;
        else if (s->hdr->contentLength >= 0)
            len = s->hdr->contentLength;
        if (s->hdr->statusCode >= 400) {
            resp += qFromUtf8("HTTP/1.1 ") + QString::number(s->hdr->statusCode)
                    + qFromUtf8(" Error\r\n");
            if (len >= 0)
                resp += qFromUtf8("Content-Length: ") + qLL(len) + qFromUtf8("\r\n");
        } else {
            resp += qFromUtf8("HTTP/1.1 200 OK\r\nContent-Type: ");
            resp += s->hdr->contentType.isEmpty()
                        ? qFromUtf8("application/octet-stream") : s->hdr->contentType;
            resp += qFromUtf8("\r\n");
            if (len >= 0) {
                resp += qFromUtf8("Content-Length: ") + qLL(len) + qFromUtf8("\r\n");
            } else {
                resp += qFromUtf8("Transfer-Encoding: chunked\r\n");
                s->chunked = true;
            }
        }
        resp += qFromUtf8("Connection: close\r\n\r\n");
        if (!sendStr(s->fd, resp)) { s->ok = false; return 0; }
    }
    if (s->hdr->statusCode < 400 && s->fp) {
        if (::fwrite(ptr, 1, n, s->fp) != n) {
            ::fclose(s->fp);
            s->fp = NULL;
            s->writeOk = false;
        }
    }
    if (s->chunked) {
        if (!sendChunk(s->fd, ptr, n)) { s->ok = false; return 0; }
    } else {
        size_t off = 0;
        while (off < n) {
            const ssize_t sn = ::send(s->fd, ptr + off, n - off, MSG_NOSIGNAL);
            if (sn <= 0) { s->ok = false; return 0; }
            off += (size_t)sn;
        }
    }
    return n;
}

} // namespace

void VideoCache::serveHlsResource(int fd, const HlsSub& sub, const VideoCacheEntry& entry,
                                  const QString& cacheDir, const QString& prefix, bool headOnly)
{
    if (sub.kind == qFromUtf8("key")) {
        /* key 只转发不落盘. */
        QByteArray body;
        QString eff;
        QString ct;
        if (fetchHlsToMemory(entry, sub.url, &body, &eff, &ct))
            sendHttpResponse(fd, 200, qFromUtf8("OK"),
                             ct.isEmpty() ? qFromUtf8("application/octet-stream") : ct,
                             body, headOnly);
        else
            sendHttpResponse(fd, 502, qFromUtf8("Bad Gateway"), qFromUtf8("text/plain"),
                             QByteArray(), headOnly);
        return;
    }

    const int plid = sub.playlistId;
    const int idx = sub.index;
    const QString suffix = (sub.kind == qFromUtf8("init") ? qFromUtf8("_init") : qFromUtf8("_s"))
                           + QString::number(idx);
    const QString name = prefix + qFromUtf8("_v") + QString::number(plid) + suffix;
    const QString finalPath = cacheDir + qFromUtf8("/") + name;
    const QString mapPrefix = prefix + qFromUtf8("_v") + QString::number(plid);

    if (serveHlsCachedFile(fd, finalPath, mapPrefix, idx, headOnly)) return;

    /* 同一分片只允许一个连接回源下载; 其它连接等锁后先复查缓存(去重). */
    pthread_mutex_t* segMu = acquireSegLock(finalPath);
    if (serveHlsCachedFile(fd, finalPath, mapPrefix, idx, headOnly)) {
        releaseSegLock(finalPath, segMu);
        return;
    }

    /* miss: 回源, 边发边写 tmp, 成功后 rename + 标记. */
    {
        pthread_mutex_lock(&m_mu);
        ++m_misses;
        pthread_mutex_unlock(&m_mu);
    }
    const QString tmpPath = cacheDir + qFromUtf8("/tmp/") + name
                            + qFromUtf8(".part.") + qLL((qint64)pthread_self());
    FILE* fp = ::fopen(qToStd(tmpPath).c_str(), "wb");
    const bool canCache = (fp != NULL);

    HeaderCtx hdr;
    hdr.contentLength = -1;
    hdr.rangeStart = -1;
    hdr.rangeEnd = -1;
    hdr.rangeTotal = -1;
    hdr.statusCode = 0;
    hdr.chunked = false;
    SegCtx sctx;
    sctx.fd = fd;
    sctx.fp = fp;
    sctx.ok = true;
    sctx.writeOk = true;
    sctx.chunked = false;
    sctx.headersSent = false;
    sctx.hdr = &hdr;

    CURL* curl = curl_easy_init();
    if (!curl) {
        if (fp) ::fclose(fp);
        ::remove(qToStd(tmpPath).c_str());
        releaseSegLock(finalPath, segMu);
        sendHttpResponse(fd, 502, qFromUtf8("Bad Gateway"), qFromUtf8("text/plain"),
                         QByteArray(), headOnly);
        return;
    }
    curl_easy_setopt(curl, CURLOPT_URL, qToStd(sub.url).c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curlHeaderCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hdr);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlSegCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sctx);
    if (headOnly) curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    const QString ua = proxyUaOr(entry.userAgent);
    if (!ua.isEmpty())
        curl_easy_setopt(curl, CURLOPT_USERAGENT, qToStd(ua).c_str());
    struct curl_slist* hdrs = NULL;
    if (!entry.referer.isEmpty())
        hdrs = curl_slist_append(hdrs, qToStd(qFromUtf8("Referer: ") + entry.referer).c_str());
    if (sub.rangeStart >= 0)
        hdrs = curl_slist_append(hdrs, qToStd(qFromUtf8("Range: bytes=")
                                             + qLL(sub.rangeStart) + qFromUtf8("-")
                                             + qLL(sub.rangeEnd)).c_str());
    if (hdrs) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    if (!entry.proxy.isEmpty())
        curl_easy_setopt(curl, CURLOPT_PROXY, qToStd(entry.proxy).c_str());

    const CURLcode rc = curl_easy_perform(curl);
    if (hdrs) curl_slist_free_all(hdrs);
    /* 用 sctx.fp: 回调内写失败已 fclose 并置空, 不能再对旧 fp 二次 close. */
    if (sctx.fp) {
        if (::fflush(sctx.fp) != 0) sctx.writeOk = false;
        ::fclose(sctx.fp);
        sctx.fp = NULL;
    }
    fp = NULL;
    curl_easy_cleanup(curl);

    if (!headOnly && sctx.chunked && sctx.headersSent && sctx.ok && rc == CURLE_OK)
        sendStr(fd, qFromUtf8("0\r\n\r\n"));
    if (!headOnly && sctx.headersSent && sctx.ok && rc != CURLE_OK)
        abortiveClose(fd);

    if (headOnly && !sctx.headersSent && hdr.statusCode > 0) {
        QString resp = qFromUtf8("HTTP/1.1 ") + QString::number(hdr.statusCode)
                       + qFromUtf8(" Error\r\n");
        if (hdr.contentLength >= 0)
            resp += qFromUtf8("Content-Length: ") + qLL((qint64)hdr.contentLength)
                    + qFromUtf8("\r\n");
        resp += qFromUtf8("Connection: close\r\n\r\n");
        sendStr(fd, resp);
    }
    if (!sctx.headersSent)
        sendStr(fd, qFromUtf8("HTTP/1.1 502 Bad Gateway\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"));

    if (!headOnly && canCache && rc == CURLE_OK && sctx.ok && sctx.writeOk
        && hdr.statusCode < 400
        && (hdr.statusCode == 200 || hdr.statusCode == 206)
        && (hdr.contentLength >= 0 || hdr.chunked || hdr.rangeStart >= 0)
        && (sub.rangeStart < 0 || hdr.statusCode == 206)
        && ::rename(qToStd(tmpPath).c_str(), qToStd(finalPath).c_str()) == 0) {
        pthread_mutex_lock(&m_mu);
        VideoCacheEntry* ce = findEntryLocked(sub.entryKey);
        std::vector<unsigned char> bits;
        int bc = 0;
        readMapLocked(mapPrefix, bits, bc);
        const int newBc = (idx + 1 > bc) ? idx + 1 : bc;
        if ((int)bits.size() < (newBc + 7) / 8) bits.resize((size_t)((newBc + 7) / 8), 0);
        setBlock(bits, idx);
        writeMapLocked(mapPrefix, bits, newBc);
        struct stat st2;
        const qint64 fsz = (::stat(qToStd(finalPath).c_str(), &st2) == 0)
                               ? (qint64)st2.st_size : 0;
        if (ce) {
            ce->cachedSize += fsz;
            ce->accessedAt = nowMs();
        }
        m_usedBytes += fsz;
        saveIndexLocked();
        evictIfNeededLocked(0);
        pthread_mutex_unlock(&m_mu);
    } else {
        ::remove(qToStd(tmpPath).c_str());
    }
    releaseSegLock(finalPath, segMu);
}

/* 命中: 位图标记且文件存在时直接回本地文件. */
bool VideoCache::serveHlsCachedFile(int fd, const QString& finalPath,
                                    const QString& mapPrefix, int idx, bool headOnly)
{
    bool hit = false;
    pthread_mutex_lock(&m_mu);
    {
        std::vector<unsigned char> bits;
        int bc = 0;
        readMapLocked(mapPrefix, bits, bc);
        hit = (idx >= 0 && idx < bc && hasBlock(bits, idx)) && fileExists(finalPath);
        if (hit) {
            struct stat st;
            hit = (::stat(qToStd(finalPath).c_str(), &st) == 0 && st.st_size > 0);
        }
    }
    pthread_mutex_unlock(&m_mu);
    if (!hit) return false;
    FILE* rfp = ::fopen(qToStd(finalPath).c_str(), "rb");
    if (!rfp) return false;
    cxFseek(rfp, 0, SEEK_END);
    qint64 sz = cxFtell(rfp);
    cxFseek(rfp, 0, SEEK_SET);
    if (sz < 0) sz = 0;
    pthread_mutex_lock(&m_mu);
    ++m_hits;
    m_hitBytes += (qint64)sz;
    pthread_mutex_unlock(&m_mu);
    QString resp = qFromUtf8("HTTP/1.1 200 OK\r\n"
                             "Content-Type: application/octet-stream\r\n"
                             "Accept-Ranges: bytes\r\nContent-Length: ");
    resp += qLL((qint64)sz) + qFromUtf8("\r\nConnection: close\r\n\r\n");
    if (sendStr(fd, resp) && !headOnly) {
        char buf[65536];
        size_t rn;
        while ((rn = ::fread(buf, 1, sizeof(buf), rfp)) > 0) {
            if (!sendAll(fd, buf, rn)) break;
        }
    }
    ::fclose(rfp);
    return true;
}

pthread_mutex_t* VideoCache::acquireSegLock(const QString& name)
{
    pthread_mutex_lock(&m_mu);
    QMap<QString, pthread_mutex_t*>::Iterator it = m_segLocks.find(name);
    pthread_mutex_t* mu = 0;
    if (it == m_segLocks.end()) {
        mu = new pthread_mutex_t;
        pthread_mutex_init(mu, NULL);
        m_segLocks.insert(name, mu);
        m_segLockRefs.insert(name, 1);
    } else {
        mu = MAP_IT_DATA(it);
        m_segLockRefs[name] += 1;
    }
    pthread_mutex_unlock(&m_mu);
    pthread_mutex_lock(mu);   // 引用计数已加, 等待期间不会被销毁
    return mu;
}

void VideoCache::releaseSegLock(const QString& name, pthread_mutex_t* mu)
{
    pthread_mutex_unlock(mu);
    bool destroy = false;
    pthread_mutex_lock(&m_mu);
    {
        const int refs = m_segLockRefs[name] - 1;
        if (refs <= 0) {
            m_segLockRefs.remove(name);
            m_segLocks.remove(name);
            destroy = true;
        } else {
            m_segLockRefs.insert(name, refs);
        }
    }
    pthread_mutex_unlock(&m_mu);
    if (destroy) {
        pthread_mutex_destroy(mu);
        delete mu;
    }
}

/* playlist 结构变化: 删掉该 variant 的全部分片/init/位图, 并扣减索引占用. */
void VideoCache::invalidateHlsVariant(const QString& cacheDir, const QString& prefix,
                                      int playlistId, const QString& entryKey)
{
    const QString vp = prefix + qFromUtf8("_v") + QString::number(playlistId);
    qint64 removed = 0;
    DIR* dir = ::opendir(qToStd(cacheDir).c_str());
    if (dir) {
        struct dirent* de;
        while ((de = ::readdir(dir)) != NULL) {
            const QString name = qFromUtf8(de->d_name);
            if (!name.startsWith(vp)) continue;
            const QString rem = name.mid(vp.length());
            /* 精确归属: _v1 不能匹配 _v10_... */
            if (!(rem.startsWith(qFromUtf8("_")) || rem.startsWith(qFromUtf8(".")))) continue;
            const QString full = cacheDir + qFromUtf8("/") + name;
            struct stat st;
            if (::stat(qToStd(full).c_str(), &st) == 0) removed += (qint64)st.st_size;
            ::remove(qToStd(full).c_str());
        }
        ::closedir(dir);
    }
    pthread_mutex_lock(&m_mu);
    VideoCacheEntry* ce = findEntryLocked(entryKey);
    if (ce && ce->cachedSize > 0) {
        ce->cachedSize -= removed;
        if (ce->cachedSize < 0) ce->cachedSize = 0;
    }
    m_usedBytes -= removed;
    if (m_usedBytes < 0) m_usedBytes = 0;
    saveIndexLocked();
    pthread_mutex_unlock(&m_mu);
    fprintf(stderr, "[cache.video] hls variant %d changed, removed %lld bytes\n",
            playlistId, (long long)removed);
}
