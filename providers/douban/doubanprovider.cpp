#include "doubanprovider.h"
#include "common/qcjson.h"
#include "common/webutil.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace qxv {

static const char* kMod = "douban";

static QString apiBase() { return qFromUtf8("https://m.douban.com/rexxar/api/v2"); }
static QString mobReferer() { return qFromUtf8("https://m.douban.com/"); }
static QString webReferer() { return qFromUtf8("https://movie.douban.com/"); }

static QString browserUA()
{
    return qFromUtf8("Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                     "AppleWebKit/537.36 (KHTML, like Gecko) "
                     "Chrome/131.0.0.0 Safari/537.36");
}

static Result mkErr(Err code, const QString& where, const QString& detail)
{
    return Result::fail(code, qFromUtf8("douban ") + where
                                   + qFromUtf8(": ") + detail);
}

static Result httpFail(const NetResponse& nr, const QString& where)
{
    return mkErr(Err::Http, where,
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

static void dlog(const char* level, const char* fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[PROVIDERS][douban][%s] %s\n", level, buf);
    std::fflush(stderr);
}

/* 数值字段 → 字符串(缺省空, 不造 0 分)。 */
static QString jnumStr(const cJSON* o, const char* key)
{
    const cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, key) : nullptr;
    if (!it || !cJSON_IsNumber(it)) return QString();
    return QString::number(it->valuedouble, 'f', 1);
}

static QString joinNames(const cJSON* arr)
{
    QString out;
    for (int i = 0; i < jsize(arr); ++i) {
        const cJSON* it = jat(arr, i);
        const QString n = (it && cJSON_IsObject(it)) ? jstr(it, "name") : jstrVal(it);
        if (n.isEmpty()) continue;
        if (!out.isEmpty()) out += qFromUtf8(" ");
        out += n;
    }
    return out;
}

static QString joinStrings(const cJSON* arr)
{
    QString out;
    for (int i = 0; i < jsize(arr); ++i) {
        const QString n = jstrVal(jat(arr, i));
        if (n.isEmpty()) continue;
        if (!out.isEmpty()) out += qFromUtf8(" ");
        out += n;
    }
    return out;
}

/* "2010-09-01 10:06:31" → Unix 秒(本地时区即豆瓣显示时区, 只作展示)。 */
static qint64 parseDbTime(const QString& s)
{
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    const QByteArray b = qToUtf8(s);
    if (::sscanf(b.data(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6)
        return 0;
    struct tm t;
    ::memset(&t, 0, sizeof(t));
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = se;
#ifdef _WIN32
    return (qint64)::_mkgmtime(&t);
#else
    return (qint64)::timegm(&t);
#endif
}

DoubanProvider::DoubanProvider() : m_gen(0) {}

void DoubanProvider::cancel()
{
    ++m_gen;
    m_net.cancel();
}

void DoubanProvider::get(const QString& url, const QString& referer,
                         NetClient::Callback cb)
{
    NetRequest req;
    req.url = url;
    req.timeoutSec = 10;
    req.maxAttempts = 1;
    req.autoCookie = false;
    req.proxy = effectiveProxy(m_proxy, mustProxy(), kMod);
    NetHeaders hs;
    hs.append(qMakePair(qFromUtf8("User-Agent"), browserUA()));
    if (!referer.isEmpty())
        hs.append(qMakePair(qFromUtf8("Referer"), referer));
    req.headers = hs;
    dlog("Debug", "req %s", qToUtf8(url).data());
    m_net.send(req, cb);
}

void DoubanProvider::search(const QString& kw, int page, SearchCb cb)
{
    const int count = 20;
    const int start = (page > 0 ? page - 1 : 0) * count;
    const QString url = apiBase() + qFromUtf8("/search/movie?q=") + urlEncode(kw)
        + qFromUtf8("&start=") + QString::number(start)
        + qFromUtf8("&count=") + QString::number(count);
    get(url, mobReferer(), [cb, start, count](const NetResponse& nr) {
        if (!nr.error.isEmpty()) {
            cb(netFail(nr, qFromUtf8("search")), QList36<VideoItem>(), false);
            return;
        }
        if (!nr.ok()) {
            cb(httpFail(nr, qFromUtf8("search")), QList36<VideoItem>(), false);
            return;
        }
        JRoot j(nr.body);
        if (!j.p) {
            cb(parseFail(qFromUtf8("search")), QList36<VideoItem>(), false);
            return;
        }
        QList36<VideoItem> out;
        cJSON* items = jarr(j.p, "items");
        for (int i = 0; i < jsize(items); ++i) {
            cJSON* it = jat(items, i);
            cJSON* t = jobj(it, "target");
            if (!t) continue;
            const QString id = jstr(t, "id");
            if (id.isEmpty()) continue;
            VideoItem vi;
            vi.id = id;
            vi.title = jstr(t, "title");
            vi.cover = jstr(t, "cover_url");
            const QString sub = jstr(t, "card_subtitle");
            if (!sub.isEmpty()) vi.extra.insert(qFromUtf8("subtitle"), QVariant(sub));
            const QString yr = jstr(t, "year");
            if (!yr.isEmpty()) vi.extra.insert(qFromUtf8("year"), QVariant(yr));
            const QString rt = jnumStr(jobj(t, "rating"), "value");
            if (!rt.isEmpty()) vi.extra.insert(qFromUtf8("rating"), QVariant(rt));
            out.append(vi);
        }
        const qint64 total = jint(j.p, "total");
        const bool more = total > 0 ? (start + out.size() < total)
                                    : (out.size() >= count);
        cb(Result::ok(), out, more);
    });
}

void DoubanProvider::homeFeed(int page, SearchCb cb)
{
    hotFeed(qFromUtf8("movie"), qFromUtf8("热门"), qFromUtf8("全部"), page, cb);
}

/* 电影/剧集/综艺热榜: 同一 rexxar 结构, 仅 kind/category/type 不同。 */
void DoubanProvider::hotFeed(const QString& kind, const QString& category,
                             const QString& type, int page, SearchCb cb)
{
    const int count = 20;
    const int start = (page > 0 ? page - 1 : 0) * count;
    const QString url = apiBase() + qFromUtf8("/subject/recent_hot/")
        + kind + qFromUtf8("?start=")
        + QString::number(start)
        + qFromUtf8("&limit=") + QString::number(count)
        + qFromUtf8("&category=") + urlEncode(category)
        + qFromUtf8("&type=") + urlEncode(type);
    get(url, mobReferer(), [cb, start, count](const NetResponse& nr) {
        if (!nr.error.isEmpty()) {
            cb(netFail(nr, qFromUtf8("home")), QList36<VideoItem>(), false);
            return;
        }
        if (!nr.ok()) {
            cb(httpFail(nr, qFromUtf8("home")), QList36<VideoItem>(), false);
            return;
        }
        JRoot j(nr.body);
        if (!j.p) {
            cb(parseFail(qFromUtf8("home")), QList36<VideoItem>(), false);
            return;
        }
        QList36<VideoItem> out;
        cJSON* items = jarr(j.p, "items");
        for (int i = 0; i < jsize(items); ++i) {
            cJSON* it = jat(items, i);
            const QString id = jstr(it, "id");
            if (id.isEmpty()) continue;
            VideoItem vi;
            vi.id = id;
            vi.title = jstr(it, "title");
            vi.cover = jstr(jobj(it, "pic"), "large");
            const QString sub = jstr(it, "card_subtitle");
            if (!sub.isEmpty()) vi.extra.insert(qFromUtf8("subtitle"), QVariant(sub));
            const QString rt = jnumStr(jobj(it, "rating"), "value");
            if (!rt.isEmpty()) vi.extra.insert(qFromUtf8("rating"), QVariant(rt));
            out.append(vi);
        }
        const qint64 total = jint(j.p, "total");
        const bool more = total > 0 ? (start + out.size() < total)
                                    : (out.size() >= count);
        cb(Result::ok(), out, more);
    });
}

void DoubanProvider::categories(
    std::function<void(const Result&, const QList36<CategoryItem>&)> cb)
{
    const QString url = qFromUtf8("https://movie.douban.com/j/search_tags?type=movie");
    get(url, webReferer(), [cb](const NetResponse& nr) {
        if (!nr.error.isEmpty()) { cb(netFail(nr, qFromUtf8("cats")), QList36<CategoryItem>()); return; }
        if (!nr.ok()) { cb(httpFail(nr, qFromUtf8("cats")), QList36<CategoryItem>()); return; }
        JRoot j(nr.body);
        if (!j.p) { cb(parseFail(qFromUtf8("cats")), QList36<CategoryItem>()); return; }
        QList36<CategoryItem> cats;
        cJSON* tags = jarr(j.p, "tags");
        for (int i = 0; i < jsize(tags); ++i) {
            const QString t = jstrVal(jat(tags, i));
            if (!t.isEmpty()) cats.append(CategoryItem(t, t));
        }
        /* 剧集/综艺: j/ 标签没有, 走 rexxar 的 tv 热榜; @ 前缀避免与标签同名。 */
        cats.append(CategoryItem(qFromUtf8("@tv"), qFromUtf8("电视剧")));
        cats.append(CategoryItem(qFromUtf8("@show"), qFromUtf8("综艺")));
        cb(Result::ok(), cats);
    });
}

void DoubanProvider::categoryFeed(const QString& key, int page, SearchCb cb)
{
    if (key.isEmpty()) { homeFeed(page, cb); return; }
    if (key == qFromUtf8("@tv"))
        { hotFeed(qFromUtf8("tv"), qFromUtf8("tv"), qFromUtf8("tv"), page, cb); return; }
    if (key == qFromUtf8("@show"))
        { hotFeed(qFromUtf8("tv"), qFromUtf8("show"), qFromUtf8("show"), page, cb); return; }
    const int count = 20;
    const int start = (page > 0 ? page - 1 : 0) * count;
    const QString url = qFromUtf8("https://movie.douban.com/j/search_subjects?type=movie&tag=")
        + urlEncode(key)
        + qFromUtf8("&sort=recommend&page_limit=") + QString::number(count)
        + qFromUtf8("&page_start=") + QString::number(start);
    get(url, webReferer(), [cb, count](const NetResponse& nr) {
        if (!nr.error.isEmpty()) {
            cb(netFail(nr, qFromUtf8("feed")), QList36<VideoItem>(), false);
            return;
        }
        if (!nr.ok()) {
            cb(httpFail(nr, qFromUtf8("feed")), QList36<VideoItem>(), false);
            return;
        }
        JRoot j(nr.body);
        if (!j.p) {
            cb(parseFail(qFromUtf8("feed")), QList36<VideoItem>(), false);
            return;
        }
        QList36<VideoItem> out;
        cJSON* items = jarr(j.p, "subjects");
        for (int i = 0; i < jsize(items); ++i) {
            cJSON* it = jat(items, i);
            const QString id = jstr(it, "id");
            if (id.isEmpty()) continue;
            VideoItem vi;
            vi.id = id;
            vi.title = jstr(it, "title");
            vi.cover = jstr(it, "cover");
            const QString rt = jstr(it, "rate");
            if (!rt.isEmpty()) vi.extra.insert(qFromUtf8("rating"), QVariant(rt));
            out.append(vi);
        }
        cb(Result::ok(), out, out.size() >= count);
    });
}

void DoubanProvider::detail(const QString& id, DetailCb cb)
{
    const QString url = apiBase() + qFromUtf8("/movie/") + id;
    get(url, mobReferer(), [this, id, cb](const NetResponse& nr) {
        if (!nr.error.isEmpty()) { cb(netFail(nr, qFromUtf8("detail")), VideoItem(), QList36<VideoItem>()); return; }
        if (!nr.ok()) { cb(httpFail(nr, qFromUtf8("detail")), VideoItem(), QList36<VideoItem>()); return; }
        JRoot j(nr.body);
        if (!j.p) { cb(parseFail(qFromUtf8("detail")), VideoItem(), QList36<VideoItem>()); return; }
        cJSON* r = j.p;
        VideoItem vi;
        vi.id = id;
        vi.title = jstr(r, "title");
        vi.cover = jstr(jobj(r, "pic"), "large");
        vi.webUrl = jstr(r, "url");
        if (vi.webUrl.isEmpty())
            vi.webUrl = qFromUtf8("https://movie.douban.com/subject/") + id
                        + qFromUtf8("/");
        const QString intro = jstr(r, "intro");
        if (!intro.isEmpty()) vi.extra.insert(qFromUtf8("description"), QVariant(intro));
        const QString year = jstr(r, "year");
        if (!year.isEmpty()) vi.extra.insert(qFromUtf8("year"), QVariant(year));
        const QString genre = joinStrings(jarr(r, "genres"));
        if (!genre.isEmpty()) vi.extra.insert(qFromUtf8("genres"), QVariant(genre));
        const QString country = joinStrings(jarr(r, "countries"));
        if (!country.isEmpty()) vi.extra.insert(qFromUtf8("country"), QVariant(country));
        const QString director = joinNames(jarr(r, "directors"));
        if (!director.isEmpty()) vi.extra.insert(qFromUtf8("director"), QVariant(director));
        const QString cast = joinNames(jarr(r, "actors"));
        if (!cast.isEmpty()) vi.extra.insert(qFromUtf8("cast"), QVariant(cast));
        cJSON* rating = jobj(r, "rating");
        if (rating) {
            QString rt = jnumStr(rating, "value");
            const qint64 cnt = jint(rating, "count");
            if (!rt.isEmpty() && cnt > 0)
                rt += qFromUtf8(" (") + QString::number(cnt) + qFromUtf8("人)");
            else if (!rt.isEmpty())
                rt += qFromUtf8(" (") + QString::number(cnt) + QChar(')');
            if (!rt.isEmpty()) vi.extra.insert(qFromUtf8("rating"), QVariant(rt));
        }
        /* 评分分布: 附加请求, 失败不影响详情。 */
        const QString rurl = apiBase() + qFromUtf8("/movie/") + id
                             + qFromUtf8("/rating");
        get(rurl, mobReferer(), [this, vi, cb](const NetResponse& nr2) {
            VideoItem out = vi;
            if (nr2.error.isEmpty() && nr2.ok()) {
                JRoot jr(nr2.body);
                cJSON* stats = jr.p ? jarr(jr.p, "stats") : 0;
                QString dist;
                for (int i = jsize(stats) - 1; i >= 0; --i) {
                    const cJSON* v = jat(stats, i);
                    if (!cJSON_IsNumber(v)) continue;
                    if (!dist.isEmpty()) dist += qFromUtf8(" · ");
                    dist += QString::number(i + 1) + qFromUtf8("星 ")
                          + QString::number(v->valuedouble * 100.0, 'f', 0)
                          + QChar('%');
                }
                if (!dist.isEmpty())
                    out.extra.insert(qFromUtf8("ratingDist"), QVariant(dist));
            }
            cb(Result::ok(), out, QList36<VideoItem>());
        });
    });
}

void DoubanProvider::resolve(const QString& id, ResolveCb cb)
{
    Q_UNUSED(id);
    cb(Result::fail(Err::Unsupported,
                    qFromUtf8("douban: 仅元数据站点, 不支持播放")),
       PlayResult());
}

void DoubanProvider::comments(const QString& id, const QString& cursor, CommentsCb cb)
{
    /* 游标带流前缀: "i<start>"=短评, "r<start>"=长评; 短评翻完自动接长评。 */
    const int count = 20;
    bool longForm = false;
    int start = 0;
    if (!cursor.isEmpty()) {
        longForm = (cursor[0] == QChar('r'));
        start = cursor.mid(1).toInt();
    }
    QString url = apiBase() + qFromUtf8("/movie/") + id + qFromUtf8("/")
        + (longForm ? qFromUtf8("reviews") : qFromUtf8("interests"))
        + qFromUtf8("?count=") + QString::number(count)
        + qFromUtf8("&start=") + QString::number(start);
    if (!longForm) url += qFromUtf8("&order_by=hot");
    get(url, mobReferer(), [cb, start, count, longForm](const NetResponse& nr) {
        if (!nr.error.isEmpty()) { cb(netFail(nr, qFromUtf8("comments")), QList36<CommentItem>(), QString()); return; }
        if (!nr.ok()) { cb(httpFail(nr, qFromUtf8("comments")), QList36<CommentItem>(), QString()); return; }
        JRoot j(nr.body);
        if (!j.p) { cb(parseFail(qFromUtf8("comments")), QList36<CommentItem>(), QString()); return; }
        QList36<CommentItem> out;
        cJSON* arr = jarr(j.p, longForm ? "reviews" : "interests");
        for (int i = 0; i < jsize(arr); ++i) {
            cJSON* it = jat(arr, i);
            CommentItem ci;
            ci.id = jstr(it, "id");
            ci.author = jstr(jobj(it, "user"), "name");
            ci.time = parseDbTime(jstr(it, "create_time"));
            if (longForm) {
                const QString title = jstr(it, "title");
                const QString ab = jstr(it, "abstract");
                ci.text = title.isEmpty() ? ab
                                         : (title + qFromUtf8(": ") + ab);
                ci.replyCount = jint(it, "comments_count");
            } else {
                ci.text = jstr(it, "comment");
            }
            if (ci.text.isEmpty()) continue;
            out.append(ci);
        }
        const qint64 total = jint(j.p, "total");
        QString next;
        if (total > 0 && start + count < total) {
            next = (longForm ? qFromUtf8("r") : qFromUtf8("i"))
                   + QString::number(start + count);
        } else if (!longForm) {
            next = qFromUtf8("r0");   /* 短评到底: 继续长评 */
        }
        /* 匿名短评上限(实测 start>=140 返回空, total 仍很大): 别让"加载更多"空转。 */
        if (!longForm && out.isEmpty())
            next = qFromUtf8("r0");
        cb(Result::ok(), out, next);
    });
}

} // namespace qxv
