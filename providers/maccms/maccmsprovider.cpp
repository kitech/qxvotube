#include "maccmsprovider.h"
#include "common/qcjson.h"
#include "common/debuglog.h"

#include <ctime>
#include <cstdlib>
#include <cstdarg>
#include <cstdio>
#include <utility>
#include <memory>

namespace qxv {

static const char* kMod = "maccms";

struct SeedSource {
    const char* name;
    const char* url;
};

// 源列表只写死在源码中，不落任何配置/缓存文件。
static const SeedSource kMacSources[] = {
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

static qint64 nowSec()
{
    return (qint64)std::time(NULL);
}

/* Qt3 QString::utf8() 返回的 QByteArray size 可能含结尾 NUL,按字节循环时必须剔除 */
static int utf8Len(const QByteArray& b)
{
    int n = (int)b.size();
    while (n > 0 && b[(int)(n - 1)] == '\0') --n;
    return n;
}

static QString urlEnc(const QString& s)
{
    const QByteArray b = qToUtf8(s);
    static const char* hex = "0123456789ABCDEF";
    QString out;
    const int n = utf8Len(b);
    for (int i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)b[(int)i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                     || (c >= '0' && c <= '9')
                     || c == '-' || c == '_' || c == '.' || c == '~';
        if (ok) { out += QChar((char)c); continue; }
        out += QChar('%');
        out += QChar(hex[(c >> 4) & 0xF]);
        out += QChar(hex[c & 0xF]);
    }
    return out;
}

static QByteArray hexEnc(const QString& s)
{
    const QByteArray b = qToUtf8(s);
    static const char* hex = "0123456789abcdef";
    const int n = utf8Len(b);
    QByteArray out;
    out.resize(n * 2);
    for (int i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)b[(int)i];
        out[(int)i * 2] = hex[(c >> 4) & 0xF];
        out[(int)i * 2 + 1] = hex[c & 0xF];
    }
    return out;
}

static QString hexDec(const QString& h)
{
    const QByteArray b = qToUtf8(h);
    const int n = utf8Len(b);
    QByteArray out;
    out.resize(n / 2);
    int oi = 0;
    for (int i = 0; i + 1 < n; i += 2) {
        auto hv = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = hv(b[(int)i]);
        const int lo = hv(b[(int)i + 1]);
        if (hi < 0 || lo < 0) return QString();
        out[(int)oi++] = (char)((hi << 4) | lo);
    }
    out.resize(oi);
    return qFromUtf8(out.data());
}

static QString originOf(const QString& url)
{
    const int scheme = qIndexOf(url, qFromUtf8("://"));
    if (scheme < 0) return QString();
    const int start = scheme + 3;
    const int slash = qIndexOf(url, QChar('/'), start);
    if (slash < 0) return url;
    return url.left(slash);
}

static QString browserUA()
{
    return qFromUtf8("Mozilla/5.0 (X11; Linux x86_64) "
                     "AppleWebKit/537.36 (KHTML, like Gecko) "
                     "Chrome/124.0 Safari/537.36");
}

static Result mkErr(Err code, const QString& where,
                      const QString& detail)
{
    return Result::fail(code, qFromUtf8("maccms ") + where
                                   + qFromUtf8(": ") + detail);
}

static Result httpFail(const NetResponse& nr, const QString& where)
{
    return mkErr(Err::Network, where,
                   qFromUtf8("HTTP ") + QString::number(nr.status));
}

static Result netFail(const NetResponse& nr, const QString& where)
{
    return mkErr(Err::Network, where,
                   nr.error.isEmpty() ? qFromUtf8("network error") : nr.error);
}

static Result parseFail(const QString& where)
{
    return mkErr(Err::Parse, where, qFromUtf8("invalid response"));
}

static void mlog(const char* level, const char* fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[PROVIDERS][maccms][%s] %s\n", level, buf);
    std::fflush(stderr);
}

static void logReq(const QString& method, const QString& url)
{
    mlog("Debug", "req %s %s", qToUtf8(method).data(),
         qToUtf8(url).data());
}

static void logResp(const QString& url, const NetResponse& nr)
{
    mlog("Debug", "resp status=%d err=%s url=%s", nr.status,
         qToUtf8(nr.error).data(), qToUtf8(url).data());
}

static QStringList splitStr(const QString& str, const QString& sep, bool keepEmpty)
{
    QStringList out = qSplit(str, sep);
    if (keepEmpty) return out;
    QStringList r;
    for (int i = 0; i < (int)out.size(); ++i) {
        if (!out[i].isEmpty()) r.append(out[i]);
    }
    return r;
}

MaccmsProvider::MaccmsProvider()
    : m_sourcesTested(false), m_sourcesTesting(false), m_sourcesAt(0),
      m_testPos(0), m_testInFlight(0), m_gen(0)
{}

QString MaccmsProvider::buildApiUrl(const QString& base, const QString& query)
{
    if (base.isEmpty()) return base;
    const int qpos = qIndexOf(base, QChar('?'));
    if (qpos < 0) return base + QChar('?') + query;
    const QChar last = base[(int)base.length() - 1];
    if (last == QChar('?') || last == QChar('&')) return base + query;
    return base + QChar('&') + query;
}

void MaccmsProvider::cancel()
{
    m_gen++;
    m_net.cancel();
}

void MaccmsProvider::fetchJson(const QString& url, NetClient::Callback cb)
{
    NetRequest req;
    req.url = url;
    req.timeoutSec = 10;
    req.maxAttempts = 1;
    req.autoCookie = false;
    req.proxy = effectiveProxy(m_proxy, false, kMod);
    const QString full = req.url;
    logReq(qFromUtf8("GET"), full);
    m_net.send(req, [full, cb](const NetResponse& nr) {
        logResp(full, nr);
        cb(nr);
    });
}

void MaccmsProvider::ensureSources(std::function<void(const Result&)> cb)
{
    const qint64 now = nowSec();
    if (m_sourcesTested && !m_sources.empty()
        && (now - m_sourcesAt) < 12 * 3600) {
        cb(Result::ok());
        return;
    }
    if (m_sourcesTested && m_sources.empty()
        && (now - m_sourcesAt) < 10 * 60) {
        cb(mkErr(Err::NotFound, qFromUtf8("source"),
                   qFromUtf8("no available maccms source")));
        return;
    }
    m_sourceWaiters.push_back(std::move(cb));
    if (m_sourcesTesting) return;
    startSourceTests();
}

void MaccmsProvider::startSourceTests()
{
    m_sourcesTesting = true;
    m_sourcesTested = false;
    m_sources.clear();
    m_testPending.clear();
    m_testPassed.clear();
    m_testPos = 0;
    m_testInFlight = 0;
    m_firstTestError = QString();
    for (size_t i = 0; i < sizeof(kMacSources) / sizeof(kMacSources[0]); ++i) {
        Source s;
        s.key = qFromUtf8(kMacSources[i].name);
        s.name = s.key;
        s.url = qFromUtf8(kMacSources[i].url);
        m_testPending.push_back(s);
    }
    mlog("Info", "source test start: %d", (int)m_testPending.size());

    std::shared_ptr<std::function<void()> > launchNext(new std::function<void()>());
    *launchNext = [this, launchNext]() {
        while (m_testInFlight < 6 && m_testPos < m_testPending.size()) {
            const Source src = m_testPending[m_testPos++];
            m_testInFlight++;
            const QString url = buildApiUrl(src.url, qFromUtf8("ac=list&pg=1"));
            fetchJson(url, [this, src, launchNext](const NetResponse& nr) {
                bool ok = false;
                if (nr.error.isEmpty() && nr.ok()) {
                    JRoot j(nr.body);
                    cJSON* root = j.p;
                    cJSON* code = root ? cJSON_GetObjectItem(root, "code") : NULL;
                    cJSON* list = root ? cJSON_GetObjectItem(root, "list") : NULL;
                    int codeVal = -1;
                    if (code && cJSON_IsNumber(code)) codeVal = code->valueint;
                    else if (code && cJSON_IsString(code))
                        codeVal = atoi(code->valuestring ? code->valuestring : "0");
                    ok = (codeVal == 1 && list && cJSON_IsArray(list));
                    if (ok) mlog("Info", "source ok: %s url=%s",
                                  qToUtf8(src.name).data(), qToUtf8(src.url).data());
                } else if (m_firstTestError.isEmpty()) {
                    m_firstTestError = nr.error.isEmpty()
                        ? (qFromUtf8("HTTP ") + QString::number(nr.status)) : nr.error;
                }
                if (ok) m_testPassed.push_back(src);
                m_testInFlight--;
                if (m_testPos >= m_testPending.size() && m_testInFlight <= 0)
                    finishSourceTests();
                else
                    (*launchNext)();
            });
        }
        if (m_testPending.empty()) finishSourceTests();
        if (m_testPos >= m_testPending.size() && m_testInFlight <= 0 && !m_testPending.empty())
            finishSourceTests();
    };

    if (m_testPending.empty()) {
        finishSourceTests();
        return;
    }
    (*launchNext)();
}

void MaccmsProvider::finishSourceTests()
{
    if (!m_sourcesTesting && m_sourcesTested) return;
    m_sources = m_testPassed;
    m_sourcesTested = true;
    m_sourcesTesting = false;
    m_sourcesAt = nowSec();
    mlog("Info", "source test done: %d/%d passed",
          (int)m_sources.size(), (int)m_testPending.size());
    const bool ok = !m_sources.empty();
    Result r = ok ? Result::ok()
                  : mkErr(Err::NotFound, qFromUtf8("source"),
                            m_firstTestError.isEmpty()
                                ? qFromUtf8("no available maccms source")
                                : m_firstTestError);
    std::vector<std::function<void(const Result&)>> ws;
    ws.swap(m_sourceWaiters);
    for (size_t i = 0; i < ws.size(); ++i) ws[i](r);
}

QList36<VideoItem> MaccmsProvider::parseVodList(const cJSON* root,
                                                const QString& sourceName,
                                                const QString& sourceUrl)
{
    QList36<VideoItem> out;
    cJSON* list = root ? cJSON_GetObjectItem(const_cast<cJSON*>(root), "list") : NULL;
    if (!list || !cJSON_IsArray(list)) return out;
    for (cJSON* it = list->child; it; it = it->next) {
        if (!cJSON_IsObject(it)) continue;
        QString vodId = jstr(it, "vod_id");
        if (vodId.isEmpty()) {
            const long long n = jint(it, "vod_id", 0);
            if (n > 0) vodId = QString::number(n);
        }
        const QString name = jstr(it, "vod_name");
        if (vodId.isEmpty() || name.isEmpty()) continue;
        VideoItem vi;
        vi.id = qFromUtf8("cms|") + QString::fromUtf8(hexEnc(sourceUrl))
              + qFromUtf8("|") + QString::fromUtf8(hexEnc(vodId))
              + qFromUtf8("|0");
        vi.title = name;
        vi.cover = jstr(it, "vod_pic");
        vi.author = jstr(it, "type_name");
        vi.durationMs = 0;
        vi.extra.insert(qFromUtf8("sourceName"), sourceName);
        vi.extra.insert(qFromUtf8("sourceUrl"), sourceUrl);
        vi.extra.insert(qFromUtf8("remarks"), jstr(it, "vod_remarks"));
        vi.extra.insert(qFromUtf8("year"), jstr(it, "vod_year"));
        out.append(vi);
    }
    return out;
}

bool MaccmsProvider::parseEpisodes(const cJSON* vod, QStringList& eps)
{
    eps.clear();
    if (!vod || !cJSON_IsObject(vod)) return false;
    const QString url = jstr(vod, "vod_play_url");
    if (url.isEmpty()) return false;
    const QStringList groups = splitStr(url, qFromUtf8("$$$"), false);
    int pick = 0;
    for (int i = 0; i < (int)groups.size(); ++i) {
        if (qIndexOf(groups[i], qFromUtf8(".m3u8")) >= 0) { pick = i; break; }
    }
    if (pick >= (int)groups.size()) pick = 0;
    const QString g = groups.isEmpty() ? QString() : groups[pick];
    const QStringList parts = splitStr(g, QString(QChar('#')), false);
    for (int i = 0; i < (int)parts.size(); ++i) {
        QString p = parts[i];
        const int dollar = qIndexOf(p, QChar('$'));
        if (dollar >= 0) p = p.mid(dollar + 1);
        p = qTrim(p);
        if (p.left(7) == qFromUtf8("http://")
            || p.left(8) == qFromUtf8("https://"))
            eps.append(p);
    }
    return !eps.isEmpty();
}

void MaccmsProvider::searchOnce(
    const Source& src, const QString& kw, int page,
    std::function<void(const Result&, const QList36<VideoItem>&)> cb)
{
    const QString url = buildApiUrl(src.url,
        qFromUtf8("ac=detail&wd=") + urlEnc(kw)
        + qFromUtf8("&pg=") + QString::number(page < 1 ? 1 : page));
    fetchJson(url, [src, cb](const NetResponse& nr) {
        if (!nr.error.isEmpty()) { cb(netFail(nr, qFromUtf8("search")), QList36<VideoItem>()); return; }
        if (!nr.ok()) { cb(httpFail(nr, qFromUtf8("search")), QList36<VideoItem>()); return; }
        JRoot j(nr.body);
        cJSON* root = j.p;
        cJSON* code = root ? cJSON_GetObjectItem(root, "code") : NULL;
        int codeVal = -1;
        if (code && cJSON_IsNumber(code)) codeVal = code->valueint;
        else if (code && cJSON_IsString(code))
            codeVal = atoi(code->valuestring ? code->valuestring : "0");
        if (codeVal != 1) {
            cb(mkErr(Err::Http, qFromUtf8("search"),
                       qFromUtf8("code=") + QString::number(codeVal)),
               QList36<VideoItem>());
            return;
        }
        cb(Result::ok(), parseVodList(root, src.name, src.url));
    });
}

void MaccmsProvider::fetchRecentOnce(
    const Source& src, int page,
    std::function<void(const Result&, const QList36<VideoItem>&)> cb)
{
    const QString url = buildApiUrl(src.url,
        qFromUtf8("ac=detail&pg=") + QString::number(page < 1 ? 1 : page));
    fetchJson(url, [src, cb](const NetResponse& nr) {
        if (!nr.error.isEmpty()) { cb(netFail(nr, qFromUtf8("recent")), QList36<VideoItem>()); return; }
        if (!nr.ok()) { cb(httpFail(nr, qFromUtf8("recent")), QList36<VideoItem>()); return; }
        JRoot j(nr.body);
        cJSON* root = j.p;
        cJSON* code = root ? cJSON_GetObjectItem(root, "code") : NULL;
        int codeVal = -1;
        if (code && cJSON_IsNumber(code)) codeVal = code->valueint;
        else if (code && cJSON_IsString(code))
            codeVal = atoi(code->valuestring ? code->valuestring : "0");
        if (codeVal != 1) {
            cb(mkErr(Err::Http, qFromUtf8("recent"),
                       qFromUtf8("code=") + QString::number(codeVal)),
               QList36<VideoItem>());
            return;
        }
        cb(Result::ok(), parseVodList(root, src.name, src.url));
    });
}

void MaccmsProvider::pumpAggregate(const std::shared_ptr<SearchCtx>& ctx)
{
    if (ctx->done || ctx->gen != m_gen) return;
    const int maxInFlight = 6;
    while (!ctx->done && ctx->inFlight < maxInFlight
           && ctx->next < ctx->sources.size()) {
        // 打满 want 个成功源；失败会补位（okCount 不增则继续启动下一个）
        if ((ctx->okCount + ctx->inFlight) >= ctx->want) break;
        const Source src = ctx->sources[ctx->next++];
        ctx->inFlight++;
        mlog("Debug", "aggregate start: %s url=%s",
              qToUtf8(src.name).data(), qToUtf8(src.url).data());
        auto onOne = [this, ctx, src](const Result& r, const QList36<VideoItem>& items) {
            if (ctx->done || ctx->gen != m_gen) return;
            ctx->inFlight--;
            if (r.code == Err::Ok) {
                ctx->okCount++;
                for (int i = 0; i < items.size(); ++i) {
                    const QString k = items[i].id;
                    bool dup = false;
                    for (int j = 0; j < ctx->seen.size(); ++j) {
                        if (ctx->seen[j] == k) { dup = true; break; }
                    }
                    if (dup) continue;
                    ctx->seen.append(k);
                    ctx->items.append(items[i]);
                }
                mlog("Debug", "aggregate ok: %s +%d total=%d okSources=%d/%d",
                      qToUtf8(src.name).data(), (int)items.size(),
                      (int)ctx->items.size(), ctx->okCount, ctx->want);
            } else {
                ctx->errors.append(src.name + qFromUtf8(": ") + r.message);
                mlog("Warn", "aggregate fail: %s err=%s (will backfill)",
                      qToUtf8(src.name).data(), qToUtf8(r.message).data());
            }

            const bool enough = (ctx->okCount >= ctx->want) || (ctx->next >= ctx->sources.size());
            const bool canFinish = (ctx->inFlight <= 0) && enough;
            if (!ctx->done && canFinish) {
                ctx->done = true;
                if (ctx->items.isEmpty()) {
                    QString msg = qFromUtf8("no result");
                    if (!ctx->errors.isEmpty()) msg = ctx->errors[0];
                    ctx->cb(mkErr(Err::NotFound,
                                    ctx->recentMode ? qFromUtf8("recent") : qFromUtf8("search"),
                                    msg), QList36<VideoItem>(), false);
                } else {
                    ctx->cb(Result::ok(), ctx->items, false);
                }
                return;
            }
            if (!ctx->done) pumpAggregate(ctx);
        };

        if (ctx->recentMode)
            fetchRecentOnce(src, ctx->page, onOne);
        else
            searchOnce(src, ctx->kw, ctx->page, onOne);
    }

    if (!ctx->done && ctx->inFlight <= 0
        && ((ctx->okCount >= ctx->want) || ctx->next >= ctx->sources.size())) {
        ctx->done = true;
        if (ctx->items.isEmpty()) {
            QString msg = qFromUtf8("no result");
            if (!ctx->errors.isEmpty()) msg = ctx->errors[0];
            ctx->cb(mkErr(Err::NotFound,
                            ctx->recentMode ? qFromUtf8("recent") : qFromUtf8("search"),
                            msg), QList36<VideoItem>(), false);
        } else {
            ctx->cb(Result::ok(), ctx->items, false);
        }
    }
}

void MaccmsProvider::doAggregate(const QString& kw, int page, bool recentMode, SearchCb cb)
{
    std::shared_ptr<SearchCtx> ctx(new SearchCtx());
    ctx->kw = kw;
    ctx->page = page < 1 ? 1 : page;
    ctx->recentMode = recentMode;
    ctx->next = 0;
    ctx->inFlight = 0;
    ctx->okCount = 0;
    ctx->want = 8; // 至少打满 N 个可用源，失败补位
    ctx->done = false;
    ctx->gen = m_gen;
    ctx->cb = cb;
    for (size_t i = 0; i < m_sources.size(); ++i) ctx->sources.push_back(m_sources[i]);
    if (ctx->sources.empty()) {
        cb(mkErr(Err::NotFound, qFromUtf8("source"),
                   qFromUtf8("no available maccms source")),
           QList36<VideoItem>(), false);
        return;
    }
    pumpAggregate(ctx);
}

void MaccmsProvider::search(const QString& kw, int page, SearchCb cb)
{
    const QString q = qTrim(kw);
    if (q.isEmpty()) {
        cb(mkErr(Err::Parse, qFromUtf8("search"),
                   qFromUtf8("empty keyword")), QList36<VideoItem>(), false);
        return;
    }
    ensureSources([this, q, page, cb](const Result& r) {
        if (r.code != Err::Ok) { cb(r, QList36<VideoItem>(), false); return; }
        doAggregate(q, page < 1 ? 1 : page, false, cb);
    });
}

void MaccmsProvider::homeFeed(int page, SearchCb cb)
{
    ensureSources([this, page, cb](const Result& r) {
        if (r.code != Err::Ok) { cb(r, QList36<VideoItem>(), false); return; }
        doAggregate(QString(), page < 1 ? 1 : page, true, cb);
    });
}

void MaccmsProvider::categories(std::function<void(const Result&, const QList36<CategoryItem>&)> cb)
{
    QList36<CategoryItem> cats;
    cats.append(CategoryItem(qFromUtf8("recent"), qFromUtf8("最近更新")));
    cb(Result::ok(), cats);
}

void MaccmsProvider::categoryFeed(const QString& key, int page, SearchCb cb)
{
    Q_UNUSED(key);
    homeFeed(page, cb);
}

void MaccmsProvider::fetchDetail(const QString& sourceUrl, const QString& vodId,
                                 std::function<void(const Result&, const VideoItem&, const QStringList&)> cb)
{
    const QString url = buildApiUrl(sourceUrl, qFromUtf8("ac=detail&ids=") + urlEnc(vodId));
    fetchJson(url, [sourceUrl, vodId, cb](const NetResponse& nr) {
        if (!nr.error.isEmpty()) { cb(netFail(nr, qFromUtf8("detail")), VideoItem(), QStringList()); return; }
        if (!nr.ok()) { cb(httpFail(nr, qFromUtf8("detail")), VideoItem(), QStringList()); return; }
        JRoot j(nr.body);
        cJSON* root = j.p;
        if (!root) { cb(parseFail(qFromUtf8("detail")), VideoItem(), QStringList()); return; }
        cJSON* code = cJSON_GetObjectItem(root, "code");
        int codeVal = -1;
        if (code && cJSON_IsNumber(code)) codeVal = code->valueint;
        else if (code && cJSON_IsString(code)) codeVal = atoi(code->valuestring ? code->valuestring : "0");
        if (codeVal != 1) {
            const QString msg = jstr(root, "msg");
            cb(mkErr(Err::Http, qFromUtf8("detail"),
                     qFromUtf8("code=") + QString::number(codeVal)
                     + (msg.isEmpty() ? QString() : (qFromUtf8(" ") + msg))),
               VideoItem(), QStringList());
            return;
        }
        cJSON* list = cJSON_GetObjectItem(root, "list");
        cJSON* vod = (list && cJSON_IsArray(list)) ? cJSON_GetArrayItem(list, 0) : NULL;
        if (!vod || !cJSON_IsObject(vod)) {
            cb(mkErr(Err::NotFound, qFromUtf8("detail"), qFromUtf8("empty detail")),
               VideoItem(), QStringList());
            return;
        }
        VideoItem vi;
        vi.id = qFromUtf8("cms|") + QString::fromUtf8(hexEnc(sourceUrl))
              + qFromUtf8("|") + QString::fromUtf8(hexEnc(vodId)) + qFromUtf8("|0");
        vi.title = jstr(vod, "vod_name");
        vi.cover = jstr(vod, "vod_pic");
        vi.author = jstr(vod, "vod_actor");
        vi.extra.insert(qFromUtf8("sourceUrl"), sourceUrl);
        vi.extra.insert(qFromUtf8("sourceName"), originOf(sourceUrl));
        vi.extra.insert(qFromUtf8("remarks"), jstr(vod, "vod_remarks"));
        vi.extra.insert(qFromUtf8("year"), jstr(vod, "vod_year"));
        QStringList eps;
        parseEpisodes(vod, eps);
        // cache title for playback-time fallback
        // (const_cast is safe here; cache is mutable state)
        // but we are in static-like lambda? no, fetchDetail is member; callback has no this.
        // we'll remember title in callers where `this` is available.
        cb(Result::ok(), vi, eps);
    });
}

void MaccmsProvider::detail(const QString& id, DetailCb cb)
{
    const QStringList parts = splitStr(id, QString(QChar('|')), false);
    if (parts.size() < 3) { cb(parseFail(qFromUtf8("id")), VideoItem(), QList36<VideoItem>()); return; }
    const QString sourceUrl = hexDec(parts[1]);
    const QString vodId = hexDec(parts[2]);
    if (sourceUrl.isEmpty() || vodId.isEmpty()) { cb(parseFail(qFromUtf8("id")), VideoItem(), QList36<VideoItem>()); return; }
    fetchDetail(sourceUrl, vodId, [cb, sourceUrl, vodId](const Result& r,
                                                       const VideoItem& vi,
                                                       const QStringList& eps) {
        if (r.code != Err::Ok) { cb(r, VideoItem(), QList36<VideoItem>()); return; }
        QList36<VideoItem> epItems;
        for (int i = 0; i < (int)eps.size(); ++i) {
            VideoItem p = vi;
            p.id = qFromUtf8("cms|") + QString::fromUtf8(hexEnc(sourceUrl))
                 + qFromUtf8("|") + QString::fromUtf8(hexEnc(vodId))
                 + qFromUtf8("|") + QString::number(i);
            p.title = vi.title + qFromUtf8(" 第")
                    + QString::number(i + 1) + qFromUtf8("集");
            epItems.append(p);
        }
        if (epItems.isEmpty()) epItems.append(vi);
        cb(Result::ok(), vi, epItems);
    });
}

void MaccmsProvider::playDetail(const QString& sourceUrl, const QString& vodId,
                                int ep, ResolveCb cb)
{
    fetchDetail(sourceUrl, vodId,
                [sourceUrl, ep, cb](const Result& r, const VideoItem& vi,
                                    const QStringList& eps) {
        if (r.code != Err::Ok) { cb(r, PlayResult()); return; }
        if (eps.isEmpty()) {
            cb(mkErr(Err::NotFound, qFromUtf8("play"),
                       qFromUtf8("no episode url")), PlayResult());
            return;
        }
        int idx = ep;
        if (idx < 0 || idx >= (int)eps.size()) idx = 0;
        Stream st;
        st.url = eps[idx];
        st.kind = qIndexOf(st.url, qFromUtf8(".m3u8")) >= 0
                ? qFromUtf8("hls") : qFromUtf8("mp4");
        const QString ref = originOf(sourceUrl);
        if (!ref.isEmpty()) st.extra.insert(qFromUtf8("referer"), ref);
        st.extra.insert(qFromUtf8("userAgent"), browserUA());
        mlog("Info", "play url=%s referer=%s", qToUtf8(st.url).data(),
              qToUtf8(ref).data());
        PlayResult pr;
        pr.item = vi;
        pr.streams.append(st);
        cb(Result::ok(), pr);
    });
}

QString MaccmsProvider::cacheKey(const QString& sourceUrl, const QString& vodId)
{
    return sourceUrl + qFromUtf8("|") + vodId;
}

void MaccmsProvider::rememberTitle(const QString& sourceUrl, const QString& vodId,
                                   const QString& title)
{
    if (sourceUrl.isEmpty() || vodId.isEmpty() || title.isEmpty()) return;
    m_titleCache[cacheKey(sourceUrl, vodId)] = title;
}

QString MaccmsProvider::cachedTitle(const QString& sourceUrl, const QString& vodId) const
{
    std::map<QString, QString>::const_iterator it = m_titleCache.find(cacheKey(sourceUrl, vodId));
    if (it == m_titleCache.end()) return QString();
    return it->second;
}

void MaccmsProvider::resolveFromSources(const std::vector<Source>& sources, size_t idx,
                                        const QString& title,
                                        const QString& failedSourceUrl,
                                        const QString& failedUrl,
                                        int ep,
                                        const Result& origErr,
                                        ResolveCb cb)
{
    // 顺序尝试候选源，找到第一个可解析出可播流的源即视为“换源成功 1 次”。
    for (; idx < sources.size(); ++idx) {
        const Source& pick = sources[idx];
        if (!failedSourceUrl.isEmpty() && pick.url == failedSourceUrl) continue;
        mlog("Info", "fallback try source=%s title=%s",
             qToUtf8(pick.name).data(), qToUtf8(title).data());
        searchOnce(pick, title, 1,
                   [this, sources, idx, title, failedSourceUrl, failedUrl, ep, origErr, cb, pick]
                   (const Result& r2, const QList36<VideoItem>& items) {
            if (r2.code != Err::Ok || items.isEmpty()) {
                mlog("Warn", "fallback source miss: %s err=%s",
                     qToUtf8(pick.name).data(), qToUtf8(r2.message).data());
                resolveFromSources(sources, idx + 1, title, failedSourceUrl,
                                   failedUrl, ep, origErr, cb);
                return;
            }
            int best = 0;
            for (int i = 0; i < items.size(); ++i) {
                if (items[i].title == title) { best = i; break; }
                if (qIndexOf(items[i].title, title) >= 0) { best = i; break; }
            }
            const QString id2 = items[best].id;
            const QStringList parts = splitStr(id2, QString(QChar('|')), false);
            if (parts.size() < 3) {
                resolveFromSources(sources, idx + 1, title, failedSourceUrl,
                                   failedUrl, ep, origErr, cb);
                return;
            }
            const QString sUrl = hexDec(parts[1]);
            const QString vId = hexDec(parts[2]);
            if (sUrl.isEmpty() || vId.isEmpty()) {
                resolveFromSources(sources, idx + 1, title, failedSourceUrl,
                                   failedUrl, ep, origErr, cb);
                return;
            }
            mlog("Info", "fallback resolve: source=%s url=%s vod=%s title=%s",
                 qToUtf8(pick.name).data(), qToUtf8(sUrl).data(),
                 qToUtf8(vId).data(), qToUtf8(items[best].title).data());
            playDetail(sUrl, vId, ep,
                       [this, sources, idx, title, failedSourceUrl, failedUrl, ep, origErr, cb, sUrl, vId]
                       (const Result& r3, const PlayResult& pr3) {
                if (r3.code == Err::Ok && !pr3.streams.isEmpty()) {
                    const QString newUrl = pr3.streams.first().url;
                    if (!failedUrl.isEmpty() && newUrl == failedUrl) {
                        mlog("Warn", "fallback got same failed url, skip: %s",
                             qToUtf8(newUrl).data());
                        resolveFromSources(sources, idx + 1, title, failedSourceUrl,
                                           failedUrl, ep, origErr, cb);
                        return;
                    }
                    rememberTitle(sUrl, vId, pr3.item.title);
                    mlog("Info", "fallback success: new_url=%s", qToUtf8(newUrl).data());
                    cb(r3, pr3);
                    return;
                }
                mlog("Warn", "fallback playDetail failed: %s", qToUtf8(r3.message).data());
                resolveFromSources(sources, idx + 1, title, failedSourceUrl,
                                   failedUrl, ep, origErr, cb);
            });
        });
        return; // async branch launched
    }
    mlog("Warn", "fallback exhausted, no alternate source");
    cb(origErr, PlayResult());
}

void MaccmsProvider::playWithFallback(const QString& title,
                                      const QString& sourceUrl,
                                      const QString& vodId,
                                      int ep,
                                      const Result& origErr,
                                      ResolveCb cb)
{
    (void)vodId;
    mlog("Warn", "play failed, try fallback: %s",
         qToUtf8(origErr.message).data());
    if (title.isEmpty()) { cb(origErr, PlayResult()); return; }
    ensureSources([this, title, sourceUrl, ep, origErr, cb](const Result& sr) {
        if (sr.code != Err::Ok) { cb(origErr, PlayResult()); return; }
        std::vector<Source> sources = m_sources;
        if (sources.empty()) { cb(origErr, PlayResult()); return; }
        mlog("Info", "fallback start: title=%s failedSource=%s candidates=%d",
             qToUtf8(title).data(), qToUtf8(sourceUrl).data(), (int)sources.size());
        resolveFromSources(sources, 0, title, sourceUrl, QString(), ep, origErr, cb);
    });
}

void MaccmsProvider::resolve(const QString& id, ResolveCb cb)
{
    const QStringList parts = splitStr(id, QString(QChar('|')), false);
    if (parts.size() < 4) { cb(parseFail(qFromUtf8("id")), PlayResult()); return; }
    const QString sourceUrl = hexDec(parts[1]);
    const QString vodId = hexDec(parts[2]);
    const int ep = parts[3].toInt();
    if (sourceUrl.isEmpty() || vodId.isEmpty()) { cb(parseFail(qFromUtf8("id")), PlayResult()); return; }

    // 先取详情拿标题用于失败换源；成功则直接返回播放结果。
    fetchDetail(sourceUrl, vodId,
                [this, sourceUrl, vodId, ep, cb](const Result& r, const VideoItem& vi,
                                                 const QStringList& eps) {
        if (r.code != Err::Ok) {
            const QString t = !vi.title.isEmpty() ? vi.title : cachedTitle(sourceUrl, vodId);
            playWithFallback(t, sourceUrl, vodId, ep, r, cb);
            return;
        }
        rememberTitle(sourceUrl, vodId, vi.title);
        if (eps.isEmpty()) {
            playWithFallback(vi.title, sourceUrl, vodId, ep,
                             mkErr(Err::NotFound, qFromUtf8("play"), qFromUtf8("no episode url")),
                             cb);
            return;
        }
        int idx = ep;
        if (idx < 0 || idx >= (int)eps.size()) idx = 0;
        Stream st;
        st.url = eps[idx];
        st.kind = qIndexOf(st.url, qFromUtf8(".m3u8")) >= 0
                ? qFromUtf8("hls") : qFromUtf8("mp4");
        const QString ref = originOf(sourceUrl);
        if (!ref.isEmpty()) st.extra.insert(qFromUtf8("referer"), ref);
        st.extra.insert(qFromUtf8("userAgent"), browserUA());
        mlog("Info", "resolve play url=%s source=%s",
              qToUtf8(st.url).data(), qToUtf8(sourceUrl).data());
        PlayResult pr;
        pr.item = vi;
        pr.streams.append(st);
        cb(Result::ok(), pr);
    });
}


void MaccmsProvider::resolvePlaybackFallback(const QString& id, const QString& failedUrl,
                                             int attempt, ResolveCb cb)
{
    const QStringList parts = splitStr(id, QString(QChar('|')), false);
    if (parts.size() < 4) { cb(parseFail(qFromUtf8("fallback id")), PlayResult()); return; }
    const QString sourceUrl = hexDec(parts[1]);
    const QString vodId = hexDec(parts[2]);
    const int ep = parts[3].toInt();
    if (sourceUrl.isEmpty() || vodId.isEmpty()) { cb(parseFail(qFromUtf8("fallback id")), PlayResult()); return; }

    mlog("Warn", "playback failed, fallback attempt=%d failedUrl=%s idSource=%s vod=%s",
         attempt, qToUtf8(failedUrl).data(), qToUtf8(sourceUrl).data(), qToUtf8(vodId).data());

    auto doFallback = [this, sourceUrl, vodId, ep, failedUrl, cb](const QString& title) {
        if (title.isEmpty()) {
            cb(mkErr(Err::NotFound, qFromUtf8("fallback"), qFromUtf8("missing title for fallback")),
               PlayResult());
            return;
        }
        ensureSources([this, title, sourceUrl, ep, failedUrl, cb](const Result& sr) {
            if (sr.code != Err::Ok) { cb(sr, PlayResult()); return; }
            std::vector<Source> sources = m_sources;
            if (sources.empty()) {
                cb(mkErr(Err::NotFound, qFromUtf8("fallback"), qFromUtf8("no available maccms source")),
                   PlayResult());
                return;
            }
            mlog("Info", "playback fallback start: title=%s failedSource=%s candidates=%d",
                 qToUtf8(title).data(), qToUtf8(sourceUrl).data(), (int)sources.size());
            resolveFromSources(sources, 0, title, sourceUrl, failedUrl, ep,
                               mkErr(Err::NotFound, qFromUtf8("fallback"),
                                     qFromUtf8("no alternate playable source")),
                               cb);
        });
    };

    const QString cached = cachedTitle(sourceUrl, vodId);
    if (!cached.isEmpty()) {
        doFallback(cached);
        return;
    }

    // 缓存缺失时先取详情拿标题
    fetchDetail(sourceUrl, vodId,
                [this, sourceUrl, vodId, doFallback](const Result& r, const VideoItem& vi, const QStringList&) {
        QString title = vi.title;
        if (title.isEmpty()) title = cachedTitle(sourceUrl, vodId);
        if (r.code == Err::Ok && !vi.title.isEmpty()) rememberTitle(sourceUrl, vodId, vi.title);
        if (title.isEmpty()) {
            mlog("Warn", "fallback cannot resolve title: %s", qToUtf8(r.message).data());
        }
        doFallback(title);
    });
}

} // namespace qxv
