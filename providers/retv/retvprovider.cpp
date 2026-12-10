#include "retvprovider.h"
#include "common/qcjson.h"
#include "common/debuglog.h"

#include <ctime>
#include <utility>

namespace qxv {

static const char* kMod = "retv";
static const char* kBase = "http://10.0.0.97:3000";

struct SeedSource {
    const char* name;
    const char* url;
};

// 2026-12-09 实测可搜到结果的源；运行时仍会经 /api/source/test 复检。
// 源列表只写死在源码中，不落任何配置文件。
static const SeedSource kSeedSources[] = {
    {"最大资源",       "http://api.zuidapi.com/api.php/provide/vod"},
    {"最大资源(镜像)", "http://zuidazy.me/api.php/provide/vod"},
    {"无尽资源",       "https://api.wujinapi.com/api.php/provide/vod"},
    {"非凡资源",       "https://api.ffzyapi.com/api.php/provide/vod"},
    {"非凡资源②",      "https://ffzy5.tv/api.php/provide/vod"},
    {"红牛资源",       "https://www.hongniuzy2.com/api.php/provide/vod"},
    {"红牛资源(hls)",  "https://www.hongniuzy2.com/api.php/provide/vod/from/hnm3u8"},
    {"红牛资源③",      "https://www.hongniuzy3.com/api.php/provide/vod"},
    {"虎牙资源",       "https://www.huyaapi.com/api.php/provide/vod"},
    {"光速资源",       "https://api.guangsuapi.com/api.php/provide/vod"},
    {"豪华资源",       "https://hhzyapi.com/api.php/provide/vod"},
    {"猫眼资源",       "https://api.maoyanapi.top/api.php/provide/vod"},
    {"金鹰点播",       "https://jyzyapi.com/provide/vod/from/jinyingyun/at/json"},
    {"金鹰资源(hls)",  "http://jyzyapi.com/provide/vod/from/jinyingm3u8"},
    {"金鹰点播②",      "https://jinyingzy.com/api.php/provide/vod"},
    {"金鹰点播③",      "https://jyzyapi.com/provide/vod"},
    {"魔都资源",       "https://www.mdzyapi.com/api.php/provide/vod"},
    {"魔都资源(c)",    "https://caiji.moduapi.cc/api.php/provide/vod"},
    {"360资源",        "https://360zy.com/api.php/provide/vod"},
    {"360资源(镜像)",  "https://360zyzz.com/api.php/provide/vod"},
    {"爱奇艺资源",     "https://iqiyizyapi.com/api.php/provide/vod"},
    {"U酷影视",        "https://api.ukuapi88.com/api.php/provide/vod"},
    {"百度云资源",     "https://api.apibdzy.com/api.php/provide/vod"},
};

static const int kSeedSourceCount =
    (int)(sizeof(kSeedSources) / sizeof(kSeedSources[0]));

static QString baseUrl() { return qFromUtf8(kBase); }

static QString browserUA()
{
    return qFromUtf8("Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                     "AppleWebKit/537.36 (KHTML, like Gecko) "
                     "Chrome/122.0.0.0 Safari/537.36");
}

/* Qt3 QString::utf8() 返回的 QByteArray size 含结尾 NUL,按字节循环时必须剔除 */
static int utf8Len(const QByteArray& b)
{
    int n = (int)b.size();
    while (n > 0 && b[n - 1] == '\0') --n;
    return n;
}

static QString urlEnc(const QString& s)
{
    const QByteArray b = qToUtf8(s);
    QString out;
    static const char* hex = "0123456789ABCDEF";
    const int n = utf8Len(b);
    for (int i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)b[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '-' || c == '_'
            || c == '.' || c == '~') {
            out += QChar((char)c);
        } else {
            out += QChar('%');
            out += QChar(hex[c >> 4]);
            out += QChar(hex[c & 0x0f]);
        }
    }
    return out;
}

static QString hexEnc(const QByteArray& b)
{
    static const char* hex = "0123456789abcdef";
    QString out;
    const int n = utf8Len(b);
    for (int i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)b[i];
        out += QChar(hex[c >> 4]);
        out += QChar(hex[c & 0x0f]);
    }
    return out;
}

static QString hexEnc(const QString& s) { return hexEnc(qToUtf8(s)); }

static int hexVal(QChar c)
{
#ifdef QT3_BUILD
    const char ch = c.latin1();
#else
    const char ch = c.toLatin1();
#endif
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return 0;
}

static QString hexDecStr(const QString& s)
{
    QByteArray out;
    for (int i = 0; i + 1 < (int)s.length(); i += 2) {
        const int hi = hexVal(s[i]);
        const int lo = hexVal(s[i + 1]);
        const int n = (int)out.size();
        out.resize(n + 1);
        out[n] = (char)((hi << 4) | lo);
    }
    if (out.isEmpty()) return QString();
    return qFromUtf8(out.data(), (int)out.size());
}

static QString originOf(const QString& url)
{
    const int p = qIndexOf(url, qFromUtf8("://"));
    if (p < 0) return QString();
    const int slash = qIndexOf(url, qFromUtf8("/"), p + 3);
    return slash < 0 ? url : url.left(slash);
}

static Result netFail(const NetResponse& r, const char* stage)
{
    QVariantMap d;
    d.insert(qFromUtf8("platform"), qFromUtf8("retv"));
    d.insert(qFromUtf8("stage"), qFromUtf8(stage));
    const QString msg = r.error.isEmpty() ? qFromUtf8("网络请求失败") : r.error;
    DBG_P(kMod, Warn, "%s: %s", stage, qToUtf8(msg).data());
    return Result::fail(Err::Network, msg, d);
}

static Result parseFail(const char* stage)
{
    QVariantMap d;
    d.insert(qFromUtf8("platform"), qFromUtf8("retv"));
    d.insert(qFromUtf8("stage"), qFromUtf8(stage));
    return Result::fail(Err::Parse, qFromUtf8("响应解析失败"), d);
}

static Result httpFail(const NetResponse& r, const char* stage)
{
    QString msg;
    if (!r.body.isEmpty()) {
        JRoot root(r.body);
        if (root.ok()) msg = jstr(root.p, "error");
    }
    if (msg.isEmpty())
        msg = qFromUtf8("HTTP ") + QString::number(r.status);
    QVariantMap d;
    d.insert(qFromUtf8("httpStatus"), r.status);
    d.insert(qFromUtf8("platform"), qFromUtf8("retv"));
    d.insert(qFromUtf8("stage"), qFromUtf8(stage));
    Err e = Err::Http;
    if (r.status == 401 || r.status == 403) e = Err::AuthExpired;
    else if (r.status == 429) e = Err::RateLimit;
    else if (r.status == 503) e = Err::Unsupported;
    DBG_P(kMod, Warn, "%s: HTTP %d %s", stage, r.status,
          qToUtf8(msg).data());
    return Result::fail(e, msg, d);
}

static QString coverUrl(const QString& raw)
{
    if (raw.isEmpty()) return raw;
    if (qIndexOf(raw, qFromUtf8("doubanio.com")) < 0) return raw;
    /* 豆瓣图直连需要 Referer;站点 /api/proxy 又常超过图片缓存 20s 超时。
     * 与站点封面降级链一致,换公共镜像(无需 Referer)。 */
    const int p = qIndexOf(raw, qFromUtf8("://"));
    if (p < 0) return raw;
    const int slash = qIndexOf(raw, qFromUtf8("/"), p + 3);
    if (slash < 0) return raw;
    return qFromUtf8("https://doubanio.viki.moe") + raw.mid(slash);
}

static VideoItem itemFromHot(const cJSON* it)
{
    VideoItem v;
    const QString title = jstr(it, "title");
    v.id = qFromUtf8("rcmd|") + hexEnc(title);
    v.title = title;
    v.cover = coverUrl(jstr(it, "cover"));
    const QString rating = jstr(it, "rating");
    if (!rating.isEmpty())
        v.extra.insert(qFromUtf8("rating"), rating);
    v.extra.insert(qFromUtf8("doubanId"), jstr(it, "id"));
    v.extra.insert(qFromUtf8("isTv"), jbool(it, "isTv"));
    return v;
}

static VideoItem itemFromSearch(const cJSON* it)
{
    VideoItem v;
    const QString sourceUrl = jstr(it, "sourceUrl");
    const QString sourceKey = jstr(it, "sourceKey");
    const QString vodId = jstr(it, "vodId");
    v.id = qFromUtf8("cms|") + hexEnc(sourceUrl) + qFromUtf8("|")
         + hexEnc(vodId) + qFromUtf8("|0");
    v.title = jstr(it, "name");
    v.author = jstr(it, "typeName");
    v.cover = coverUrl(jstr(it, "pic"));
    v.extra.insert(qFromUtf8("sourceKey"), sourceKey);
    v.extra.insert(qFromUtf8("sourceName"), jstr(it, "sourceName"));
    v.extra.insert(qFromUtf8("sourceUrl"), sourceUrl);
    v.extra.insert(qFromUtf8("vodId"), vodId);
    const QString year = jstr(it, "year");
    const QString area = jstr(it, "area");
    const QString remarks = jstr(it, "remarks");
    if (!year.isEmpty()) v.extra.insert(qFromUtf8("year"), year);
    if (!area.isEmpty()) v.extra.insert(qFromUtf8("area"), area);
    if (!remarks.isEmpty()) v.extra.insert(qFromUtf8("remarks"), remarks);
    return v;
}

static bool parseCmsId(const QString& id, QString* srcUrl, QString* vodId,
                       int* ep)
{
    if (!id.startsWith(qFromUtf8("cms|"))) return false;
    const QString rest = id.mid(4);
    const int p1 = qIndexOf(rest, qFromUtf8("|"));
    if (p1 < 0) return false;
    const int p2 = qIndexOf(rest, qFromUtf8("|"), p1 + 1);
    if (p2 < 0) return false;
    *srcUrl = hexDecStr(rest.left(p1));
    *vodId = hexDecStr(rest.mid(p1 + 1, p2 - p1 - 1));
    *ep = rest.mid(p2 + 1).toInt();
    return true;
}

RetvProvider::RetvProvider()
    : m_ready(false), m_authing(false),
      m_sourcesTested(false), m_sourcesTesting(false), m_sourcesAt(0),
      m_testPos(0), m_testInFlight(0), m_testAuthFailed(false)
{
    m_net.setCookieJar(&m_jar);
}

void RetvProvider::setCredentials(const QVariantMap& c)
{
    const QString pw =
        qMapValue(c, qFromUtf8("password"), QVariant()).toString();
    if (pw == m_password) return;
    m_password = pw;
    m_ready = false;
    m_authing = false;
    m_waiters.clear();
    m_sources.clear();
    m_sourcesTested = false;
    m_sourcesTesting = false;
    m_sourcesAt = 0;
    m_testPending.clear();
    m_testPos = 0;
    m_testInFlight = 0;
    m_testPassed.clear();
    m_sourceWaiters.clear();
    m_firstTestError = QString();
    m_testAuthFailed = false;
    m_jar.clear();
    m_net.cancel();
}

void RetvProvider::cancel()
{
    m_net.cancel();
    m_waiters.clear();
    m_authing = false;
    m_sourcesTesting = false;
    m_testInFlight = 0;
    m_testPending.clear();
    m_testPos = 0;
    m_testPassed.clear();
    m_sourceWaiters.clear();
    m_testAuthFailed = false;
}

void RetvProvider::ensureReady(std::function<void(const Result&)> cb)
{
    if (m_ready) { cb(Result::ok()); return; }
    m_waiters.push_back(cb);
    if (m_authing) return;
    m_authing = true;
    fetchStatus(false);
}

void RetvProvider::fetchStatus(bool afterLogin)
{
    requestJson(qFromUtf8("/api/status"),
                [this, afterLogin](const NetResponse& r) {
        if (!r.error.isEmpty()) { failWaiters(netFail(r, "status")); return; }
        if (!r.ok()) { failWaiters(httpFail(r, "status")); return; }
        JRoot root(r.body);
        if (!root.ok()) { failWaiters(parseFail("status")); return; }
        const bool need = jbool(root.p, "passwordRequired");
        const bool verified = jbool(root.p, "verified");
        DBG_P(kMod, Info, "status passwordRequired=%d verified=%d",
              int(need), int(verified));
        if (need && !verified) {
            if (!afterLogin) { postAuth(); return; }
            QVariantMap d;
            d.insert(qFromUtf8("platform"), qFromUtf8("retv"));
            d.insert(qFromUtf8("stage"), qFromUtf8("auth"));
            failWaiters(Result::fail(Err::AuthExpired,
                                     qFromUtf8("登录失败"), d));
            return;
        }
        finishReady();
    });
}

void RetvProvider::postAuth()
{
    if (m_password.isEmpty()) {
        QVariantMap d;
        d.insert(qFromUtf8("platform"), qFromUtf8("retv"));
        d.insert(qFromUtf8("stage"), qFromUtf8("auth"));
        failWaiters(Result::fail(Err::NeedAuth,
                                 qFromUtf8("未配置 retv 密码"
                                           "（环境变量 RETV_PASS 或 PASSWORD）"),
                                 d));
        return;
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "password", qToUtf8(m_password).data());
    char* raw = cJSON_PrintUnformatted(root);
    const QByteArray body = qbaFromCharptr(raw ? raw : "{}");
    if (raw) cJSON_free(raw);
    cJSON_Delete(root);
    DBG_P(kMod, Info, "POST /api/auth");
    postJson(qFromUtf8("/api/auth"), body,
             [this](const NetResponse& r) {
        if (!r.error.isEmpty()) { failWaiters(netFail(r, "auth")); return; }
        if (!r.ok()) { failWaiters(httpFail(r, "auth")); return; }
        fetchStatus(true);
    });
}

void RetvProvider::finishReady()
{
    m_authing = false;
    m_ready = true;
    std::vector<std::function<void(const Result&)>> w;
    w.swap(m_waiters);
    const Result ok = Result::ok();
    for (size_t i = 0; i < w.size(); ++i) w[i](ok);
}

void RetvProvider::failWaiters(const Result& r)
{
    m_authing = false;
    m_ready = false;
    std::vector<std::function<void(const Result&)>> w;
    w.swap(m_waiters);
    for (size_t i = 0; i < w.size(); ++i) w[i](r);
}

void RetvProvider::ensureSources(std::function<void(const Result&)> cb)
{
    const qint64 now = (qint64)time(0);
    if (m_sourcesTested && now - m_sourcesAt < 12 * 3600) {
        if (m_sources.empty()) {
            QVariantMap d;
            d.insert(qFromUtf8("platform"), qFromUtf8("retv"));
            d.insert(qFromUtf8("stage"), qFromUtf8("source-test"));
            cb(Result::fail(Err::Unsupported,
                            qFromUtf8("没有可用的点播源"), d));
        } else {
            cb(Result::ok());
        }
        return;
    }

    m_sourceWaiters.push_back(cb);
    if (m_sourcesTesting) return;
    m_sourcesTesting = true;
    m_sourcesAt = now;
    m_testPassed.clear();
    m_testPending.clear();
    for (int i = 0; i < kSeedSourceCount; ++i) {
        Source s;
        s.key = qFromUtf8("retv_") + QString::number(i);
        s.name = qFromUtf8(kSeedSources[i].name);
        s.url = qFromUtf8(kSeedSources[i].url);
        m_testPending.push_back(s);
    }
    m_testPos = 0;
    m_testInFlight = 0;
    m_firstTestError = QString();
    m_testAuthFailed = false;
    DBG_P(kMod, Info, "source test start: %d", (int)m_testPending.size());
    startSourceTests();
}

void RetvProvider::startSourceTests()
{
    const int kMaxInflight = 6;
    while (m_testInFlight < kMaxInflight && m_testPos < m_testPending.size()) {
        const Source s = m_testPending[m_testPos++];
        ++m_testInFlight;
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "url", qToUtf8(s.url).data());
        char* raw = cJSON_PrintUnformatted(root);
        const QByteArray body = qbaFromCharptr(raw ? raw : "{}");
        if (raw) cJSON_free(raw);
        cJSON_Delete(root);
        postJson(qFromUtf8("/api/source/test"), body,
                 [this, s](const NetResponse& r) {
            if (!m_sourcesTesting) return;
            if (m_testInFlight > 0) --m_testInFlight;
            if (!r.error.isEmpty()) {
                if (m_firstTestError.isEmpty()) m_firstTestError = r.error;
            } else if (!r.ok()) {
                if (r.status == 401 || r.status == 403)
                    m_testAuthFailed = true;
                if (m_firstTestError.isEmpty())
                    m_firstTestError = qFromUtf8("HTTP ")
                                     + QString::number(r.status);
            } else {
                JRoot jr(r.body);
                if (!jr.ok()) {
                    if (m_firstTestError.isEmpty())
                        m_firstTestError = qFromUtf8("探活响应解析失败");
                } else if (jbool(jr.p, "ok") && jint(jr.p, "count", 0) > 0) {
                    m_testPassed.push_back(s);
                }
            }
            if (m_testInFlight == 0 && m_testPos >= m_testPending.size())
                finishSourceTests();
            else
                startSourceTests();
        });
    }
    if (m_testInFlight == 0 && m_testPos >= m_testPending.size())
        finishSourceTests();
}

void RetvProvider::finishSourceTests()
{
    m_sourcesTesting = false;
    m_sourcesTested = true;
    m_sources = m_testPassed;
    m_sourcesAt = (qint64)time(0);
    DBG_P(kMod, Info, "source test done: %d/%d passed",
          (int)m_sources.size(), (int)m_testPending.size());

    std::vector<std::function<void(const Result&)>> w;
    w.swap(m_sourceWaiters);
    if (m_testAuthFailed) {
        m_sourcesTested = false;
        m_sourcesAt = 0;
        QVariantMap d;
        d.insert(qFromUtf8("platform"), qFromUtf8("retv"));
        d.insert(qFromUtf8("stage"), qFromUtf8("source-test"));
        const Result r = Result::fail(Err::AuthExpired,
                                      qFromUtf8("登录已过期，请重试"), d);
        for (size_t i = 0; i < w.size(); ++i) w[i](r);
        return;
    }
    if (m_sources.empty()) {
        /* 全失败:10 分钟后再试,不要 12h 内一直卡死 */
        m_sourcesAt = (qint64)time(0) - (12 * 3600 - 600);
        QVariantMap d;
        d.insert(qFromUtf8("platform"), qFromUtf8("retv"));
        d.insert(qFromUtf8("stage"), qFromUtf8("source-test"));
        const QString msg = m_firstTestError.isEmpty()
            ? qFromUtf8("点播源探活全部失败")
            : qFromUtf8("点播源探活全部失败: ") + m_firstTestError;
        const Result r = Result::fail(Err::Unsupported, msg, d);
        for (size_t i = 0; i < w.size(); ++i) w[i](r);
        return;
    }
    const Result ok = Result::ok();
    for (size_t i = 0; i < w.size(); ++i) w[i](ok);
}

void RetvProvider::requestJson(const QString& pathAndQuery,
                               NetClient::Callback cb)
{
    NetRequest req;
    req.url = baseUrl() + pathAndQuery;
    req.headers.append(qMakePair(qFromUtf8("User-Agent"), browserUA()));
    req.headers.append(qMakePair(qFromUtf8("Accept"),
                                 qFromUtf8("application/json")));
    req.timeoutSec = 25;
    req.proxy = effectiveProxy(m_proxy, mustProxy(), kMod);
    DBG_P(kMod, Info, "GET %s", qToUtf8(req.url).data());
    m_net.send(req, [this, cb](const NetResponse& r) {
        if (r.status == 401) {
            m_ready = false;
            m_sourcesTested = false;
        }
        cb(r);
    });
}

void RetvProvider::postJson(const QString& path, const QByteArray& body,
                            NetClient::Callback cb)
{
    NetRequest req;
    req.method = qFromUtf8("POST");
    req.url = baseUrl() + path;
    req.headers.append(qMakePair(qFromUtf8("Content-Type"),
                                 qFromUtf8("application/json")));
    req.headers.append(qMakePair(qFromUtf8("Accept"),
                                 qFromUtf8("application/json")));
    req.headers.append(qMakePair(qFromUtf8("User-Agent"), browserUA()));
    req.body = body;
    req.timeoutSec = 40;
    req.proxy = effectiveProxy(m_proxy, mustProxy(), kMod);
    DBG_P(kMod, Info, "POST %s", qToUtf8(req.url).data());
    m_net.send(req, [this, cb](const NetResponse& r) {
        if (r.status == 401) {
            m_ready = false;
            m_sourcesTested = false;
        }
        cb(r);
    });
}

void RetvProvider::categories(
    std::function<void(const Result&, const QList36<CategoryItem>&)> cb)
{
    QList36<CategoryItem> out;
    out.append(CategoryItem(qFromUtf8("douban_movie_weekly"),
                            qFromUtf8("电影周榜")));
    out.append(CategoryItem(qFromUtf8("douban_tv_chinese"),
                            qFromUtf8("国产剧周榜")));
    out.append(CategoryItem(qFromUtf8("douban_tv_global"),
                            qFromUtf8("海外剧周榜")));
    out.append(CategoryItem(qFromUtf8("douban_show_chinese"),
                            qFromUtf8("国内综艺")));
    out.append(CategoryItem(qFromUtf8("douban_show_global"),
                            qFromUtf8("海外综艺")));
    out.append(CategoryItem(qFromUtf8("baidu_teleplay"),
                            qFromUtf8("百度热播剧")));
    cb(Result::ok(), out);
}

void RetvProvider::homeFeed(int page, SearchCb cb)
{
    categoryFeed(qFromUtf8("douban_movie_weekly"), page, cb);
}

void RetvProvider::categoryFeed(const QString& key, int page, SearchCb cb)
{
    if (page > 1) {
        cb(Result::ok(), QList36<VideoItem>(), false);
        return;
    }
    const QString use = key.isEmpty()
        ? qFromUtf8("douban_movie_weekly") : key;
    const QString path = qFromUtf8("/api/hot-list?id=") + urlEnc(use);
    ensureReady([this, path, cb](const Result& r) {
        if (r.code != Err::Ok) {
            cb(r, QList36<VideoItem>(), false);
            return;
        }
        requestJson(path, [cb](const NetResponse& nr) {
            if (!nr.error.isEmpty()) {
                cb(netFail(nr, "hot-list"), QList36<VideoItem>(), false);
                return;
            }
            if (!nr.ok()) {
                cb(httpFail(nr, "hot-list"), QList36<VideoItem>(), false);
                return;
            }
            JRoot root(nr.body);
            if (!root.ok()) {
                cb(parseFail("hot-list"), QList36<VideoItem>(), false);
                return;
            }
            QList36<VideoItem> items;
            cJSON* arr = jarr(root.p, "items");
            for (int i = 0; i < jsize(arr); ++i) {
                const cJSON* it = jat(arr, i);
                if (!it) continue;
                const VideoItem v = itemFromHot(it);
                if (!v.title.isEmpty()) items.append(v);
            }
            cb(Result::ok(), items, false);
        });
    });
}

void RetvProvider::search(const QString& kw, int page, SearchCb cb)
{
    if (page > 1) {
        cb(Result::ok(), QList36<VideoItem>(), false);
        return;
    }
    searchOnce(kw, cb);
}

void RetvProvider::searchOnce(const QString& kw, SearchCb cb)
{
    ensureReady([this, kw, cb](const Result& r) {
        if (r.code != Err::Ok) {
            cb(r, QList36<VideoItem>(), false);
            return;
        }
        ensureSources([this, kw, cb](const Result& sr) {
            if (sr.code != Err::Ok) {
                cb(sr, QList36<VideoItem>(), false);
                return;
            }
            doSearch(kw, cb);
        });
    });
}

void RetvProvider::doSearch(const QString& kw, SearchCb cb)
{
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "wd", qToUtf8(kw).data());
    cJSON* arr = cJSON_CreateArray();
    for (size_t i = 0; i < m_sources.size(); ++i) {
        const Source& s = m_sources[i];
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "key", qToUtf8(s.key).data());
        cJSON_AddStringToObject(o, "name", qToUtf8(s.name).data());
        cJSON_AddStringToObject(o, "url", qToUtf8(s.url).data());
        if (!s.detail.isEmpty())
            cJSON_AddStringToObject(o, "detail", qToUtf8(s.detail).data());
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(root, "sources", arr);
    cJSON_AddBoolToObject(root, "filterAdult", 1);
    char* raw = cJSON_PrintUnformatted(root);
    const QByteArray body = qbaFromCharptr(raw ? raw : "{}");
    if (raw) cJSON_free(raw);
    cJSON_Delete(root);
    postJson(qFromUtf8("/api/search"), body,
             [cb](const NetResponse& nr) {
        if (!nr.error.isEmpty()) {
            cb(netFail(nr, "search"), QList36<VideoItem>(), false);
            return;
        }
        if (!nr.ok()) {
            cb(httpFail(nr, "search"), QList36<VideoItem>(), false);
            return;
        }
        JRoot jr(nr.body);
        if (!jr.ok()) {
            cb(parseFail("search"), QList36<VideoItem>(), false);
            return;
        }
        QList36<VideoItem> items;
        cJSON* list = jarr(jr.p, "list");
        for (int i = 0; i < jsize(list); ++i) {
            const cJSON* it = jat(list, i);
            if (!it) continue;
            const VideoItem v = itemFromSearch(it);
            if (!v.id.isEmpty() && !v.title.isEmpty())
                items.append(v);
        }
        if (items.isEmpty()) {
            cJSON* fs = jarr(jr.p, "failures");
            if (jsize(fs) > 0) {
                QString msg = jstr(jat(fs, 0), "error");
                if (msg.isEmpty())
                    msg = qFromUtf8("所有点播源均失败");
                QVariantMap d;
                d.insert(qFromUtf8("platform"), qFromUtf8("retv"));
                d.insert(qFromUtf8("stage"), qFromUtf8("search"));
                cb(Result::fail(Err::Http, msg, d),
                   QList36<VideoItem>(), false);
                return;
            }
        }
        cb(Result::ok(), items, false);
    });
}

void RetvProvider::fetchDetail(
    const QString& sourceUrl, const QString& vodId,
    std::function<void(const Result&, const VideoItem&,
                       const QStringList&)> cb)
{
    ensureReady([this, sourceUrl, vodId, cb](const Result& r) {
        if (r.code != Err::Ok) {
            cb(r, VideoItem(), QStringList());
            return;
        }
        Source src;
        for (size_t i = 0; i < m_sources.size(); ++i) {
            if (m_sources[i].url == sourceUrl) { src = m_sources[i]; break; }
        }
        if (src.url.isEmpty()) {
            src.key = qFromUtf8("retv");
            src.name = qFromUtf8("retv");
            src.url = sourceUrl;
        }
        cJSON* so = cJSON_CreateObject();
        cJSON_AddStringToObject(so, "key", qToUtf8(src.key).data());
        cJSON_AddStringToObject(so, "name", qToUtf8(src.name).data());
        cJSON_AddStringToObject(so, "url", qToUtf8(src.url).data());
        if (!src.detail.isEmpty())
            cJSON_AddStringToObject(so, "detail",
                                    qToUtf8(src.detail).data());
        char* raw = cJSON_PrintUnformatted(so);
        const QString sourceJson = qFromUtf8(raw ? raw : "{}");
        if (raw) cJSON_free(raw);
        cJSON_Delete(so);
        const QString path = qFromUtf8("/api/detail?id=") + urlEnc(vodId)
                           + qFromUtf8("&source=") + urlEnc(sourceJson);
        requestJson(path, [cb](const NetResponse& nr) {
            if (!nr.error.isEmpty()) {
                cb(netFail(nr, "detail"), VideoItem(), QStringList());
                return;
            }
            if (!nr.ok()) {
                cb(httpFail(nr, "detail"), VideoItem(), QStringList());
                return;
            }
            JRoot jr(nr.body);
            if (!jr.ok()) {
                cb(parseFail("detail"), VideoItem(), QStringList());
                return;
            }
            VideoItem v;
            cJSON* vi = jobj(jr.p, "videoInfo");
            v.title = jstr(vi, "title");
            v.cover = coverUrl(jstr(vi, "cover"));
            v.author = jstr(vi, "actor");
            if (v.author.isEmpty()) v.author = jstr(vi, "typeName");
            const QString desc = jstr(vi, "desc");
            if (!desc.isEmpty())
                v.extra.insert(qFromUtf8("desc"), desc);
            const QString year = jstr(vi, "year");
            const QString area = jstr(vi, "area");
            const QString remarks = jstr(vi, "remarks");
            if (!year.isEmpty()) v.extra.insert(qFromUtf8("year"), year);
            if (!area.isEmpty()) v.extra.insert(qFromUtf8("area"), area);
            if (!remarks.isEmpty())
                v.extra.insert(qFromUtf8("remarks"), remarks);
            QStringList eps;
            cJSON* arr = jarr(jr.p, "episodes");
            for (int i = 0; i < jsize(arr); ++i)
                eps.append(jstrVal(jat(arr, i)));
            cb(Result::ok(), v, eps);
        });
    });
}

void RetvProvider::detail(const QString& id, DetailCb cb)
{
    if (id.startsWith(qFromUtf8("rcmd|"))) {
        const QString title = hexDecStr(id.mid(5));
        searchOnce(title, [this, cb](const Result& r,
                                     const QList36<VideoItem>& items, bool) {
            if (r.code != Err::Ok) {
                cb(r, VideoItem(), QList36<VideoItem>());
                return;
            }
            if (items.isEmpty()) {
                cb(Result::fail(Err::NotFound,
                                qFromUtf8("未搜索到可播放资源")),
                   VideoItem(), QList36<VideoItem>());
                return;
            }
            QString srcUrl, vodId;
            int ep = 0;
            if (!parseCmsId(items[0].id, &srcUrl, &vodId, &ep)) {
                cb(parseFail("id"), VideoItem(), QList36<VideoItem>());
                return;
            }
            fetchDetail(srcUrl, vodId,
                        [cb, srcUrl, vodId](const Result& dr,
                                            const VideoItem& vi,
                                            const QStringList& eps) {
                if (dr.code != Err::Ok) {
                    cb(dr, VideoItem(), QList36<VideoItem>());
                    return;
                }
                QList36<VideoItem> parts;
                for (int i = 0; i < (int)eps.size(); ++i) {
                    VideoItem p = vi;
                    p.id = qFromUtf8("cms|") + hexEnc(srcUrl)
                         + qFromUtf8("|") + hexEnc(vodId)
                         + qFromUtf8("|") + QString::number(i);
                    p.title = vi.title + qFromUtf8(" 第")
                            + QString::number(i + 1) + qFromUtf8("集");
                    parts.append(p);
                }
                if (parts.isEmpty()) parts.append(vi);
                cb(Result::ok(), vi, parts);
            });
        });
        return;
    }

    QString srcUrl, vodId;
    int ep = 0;
    if (!parseCmsId(id, &srcUrl, &vodId, &ep)) {
        cb(parseFail("id"), VideoItem(), QList36<VideoItem>());
        return;
    }
    fetchDetail(srcUrl, vodId,
                [cb, srcUrl, vodId](const Result& r, const VideoItem& vi,
                                    const QStringList& eps) {
        if (r.code != Err::Ok) {
            cb(r, VideoItem(), QList36<VideoItem>());
            return;
        }
        QList36<VideoItem> parts;
        for (int i = 0; i < (int)eps.size(); ++i) {
            VideoItem p = vi;
            p.id = qFromUtf8("cms|") + hexEnc(srcUrl)
                 + qFromUtf8("|") + hexEnc(vodId)
                 + qFromUtf8("|") + QString::number(i);
            p.title = vi.title + qFromUtf8(" 第")
                    + QString::number(i + 1) + qFromUtf8("集");
            parts.append(p);
        }
        if (parts.isEmpty()) parts.append(vi);
        cb(Result::ok(), vi, parts);
    });
}

void RetvProvider::resolve(const QString& id, ResolveCb cb)
{
    if (id.startsWith(qFromUtf8("rcmd|"))) {
        const QString title = hexDecStr(id.mid(5));
        searchOnce(title, [this, cb](const Result& r,
                                     const QList36<VideoItem>& items, bool) {
            if (r.code != Err::Ok) { cb(r, PlayResult()); return; }
            if (items.isEmpty()) {
                cb(Result::fail(Err::NotFound,
                                qFromUtf8("未搜索到可播放资源")),
                   PlayResult());
                return;
            }
            QString srcUrl, vodId;
            int ep = 0;
            if (!parseCmsId(items[0].id, &srcUrl, &vodId, &ep)) {
                cb(parseFail("id"), PlayResult());
                return;
            }
            playDetail(srcUrl, vodId, 0, cb);
        });
        return;
    }

    QString srcUrl, vodId;
    int ep = 0;
    if (!parseCmsId(id, &srcUrl, &vodId, &ep)) {
        cb(parseFail("id"), PlayResult());
        return;
    }
    playDetail(srcUrl, vodId, ep, cb);
}

void RetvProvider::playDetail(const QString& sourceUrl, const QString& vodId,
                              int ep, ResolveCb cb)
{
    fetchDetail(sourceUrl, vodId,
                [cb, sourceUrl, ep](const Result& r, const VideoItem& vi,
                                    const QStringList& eps) {
        if (r.code != Err::Ok) { cb(r, PlayResult()); return; }
        if (eps.isEmpty()) {
            cb(Result::fail(Err::NotFound,
                            qFromUtf8("未找到播放地址")), PlayResult());
            return;
        }
        int idx = ep;
        if (idx < 0 || idx >= (int)eps.size()) idx = 0;
        Stream st;
        st.url = eps[idx];
        st.kind = qIndexOf(st.url, qFromUtf8(".m3u8")) >= 0
                ? qFromUtf8("hls") : qFromUtf8("mp4");
        const QString ref = originOf(sourceUrl);
        if (!ref.isEmpty())
            st.extra.insert(qFromUtf8("referer"), ref);
        st.extra.insert(qFromUtf8("userAgent"), browserUA());
        PlayResult pr;
        pr.item = vi;
        pr.streams.append(st);
        cb(Result::ok(), pr);
    });
}

} // namespace qxv
