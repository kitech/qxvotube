#include "imdbprovider.h"
#include "common/qcjson.h"
#include "common/webutil.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

namespace qxv {

static const char* kMod = "imdb";

static QString suggestionBase()
{
    return qFromUtf8("https://v3.sg.media-imdb.com/suggestion/x/");
}

static QString browserUA()
{
    return qFromUtf8("Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                     "AppleWebKit/537.36 (KHTML, like Gecko) "
                     "Chrome/131.0.0.0 Safari/537.36");
}

static Result mkErr(Err code, const QString& where, const QString& detail)
{
    return Result::fail(code, qFromUtf8("imdb ") + where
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

static void ilog(const char* level, const char* fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[PROVIDERS][imdb][%s] %s\n", level, buf);
    std::fflush(stderr);
}

/* 分类 = 关键词(用户确认的 8 个)。suggestion 按片名匹配, 故只选片名常见词;
 * name 为显示名, key 为实际查询词。 */
struct ImdbKeyword { const char* name; const char* query; };
static const ImdbKeyword kImdbKeywords[] = {
    { "最新", "2026" },
    { "漫威", "marvel" },
    { "韩剧", "korean" },
    { "战争", "war" },
    { "恐怖", "horror" },
    { "动画", "anime" },
    { "动作", "action" },
    { "爱情", "love" },
};
static const int kImdbKeywordCount =
    (int)(sizeof(kImdbKeywords) / sizeof(kImdbKeywords[0]));

static int yearOf(const VideoItem& vi)
{
    return qMapValue(vi.extra, qFromUtf8("year"), QVariant(QString()))
               .toString().toInt();
}

ImdbProvider::ImdbProvider() : m_gen(0) {}

void ImdbProvider::setCredentials(const QVariantMap& c)
{
    m_omdbKey = qMapValue(c, qFromUtf8("omdbApiKey"), QVariant()).toString();
}

void ImdbProvider::cancel()
{
    ++m_gen;
    m_net.cancel();
}

void ImdbProvider::suggestion(const QString& query, NetClient::Callback cb)
{
    NetRequest req;
    req.url = suggestionBase() + urlEncode(query) + qFromUtf8(".json");
    req.timeoutSec = 10;
    req.maxAttempts = 1;
    req.autoCookie = false;
    req.proxy = effectiveProxy(m_proxy, mustProxy(), kMod);
    NetHeaders hs;
    hs.append(qMakePair(qFromUtf8("User-Agent"), browserUA()));
    req.headers = hs;
    ilog("Debug", "req %s", qToUtf8(req.url).data());
    m_net.send(req, cb);
}

bool ImdbProvider::parseSuggestion(const QByteArray& body, const QString& wantId,
                                   QList36<VideoItem>& out)
{
    JRoot j(body);
    if (!j.p) return false;
    cJSON* arr = jarr(j.p, "d");
    for (int i = 0; i < jsize(arr); ++i) {
        cJSON* it = jat(arr, i);
        const QString id = jstr(it, "id");
        if (!id.startsWith(qFromUtf8("tt"))) continue;   /* 跳过人名/导航项 */
        if (!wantId.isEmpty() && id != wantId) continue;
        VideoItem vi;
        vi.id = id;
        vi.title = jstr(it, "l");
        if (vi.title.isEmpty()) continue;
        vi.cover = jstr(jobj(it, "i"), "imageUrl");
        vi.author = jstr(it, "s");                      /* 主演 */
        const QString year = jstr(it, "y");
        if (!year.isEmpty()) vi.extra.insert(qFromUtf8("year"), QVariant(year));
        const QString typ = jstr(it, "qid");
        if (!typ.isEmpty()) vi.extra.insert(qFromUtf8("type"), QVariant(typ));
        out.append(vi);
        if (!wantId.isEmpty()) break;
    }
    return true;
}

void ImdbProvider::search(const QString& kw, int page, SearchCb cb)
{
    Q_UNUSED(page);   /* suggestion 无分页 */
    suggestion(kw, [cb](const NetResponse& nr) {
        if (!nr.error.isEmpty()) {
            cb(netFail(nr, qFromUtf8("search")), QList36<VideoItem>(), false);
            return;
        }
        if (!nr.ok()) {
            cb(httpFail(nr, qFromUtf8("search")), QList36<VideoItem>(), false);
            return;
        }
        QList36<VideoItem> out;
        JRoot j(nr.body);
        if (!j.p) {
            cb(parseFail(qFromUtf8("search")), QList36<VideoItem>(), false);
            return;
        }
        cJSON* arr = jarr(j.p, "d");
        for (int i = 0; i < jsize(arr); ++i) {
            cJSON* it = jat(arr, i);
            const QString id = jstr(it, "id");
            if (!id.startsWith(qFromUtf8("tt"))) continue;
            VideoItem vi;
            vi.id = id;
            vi.title = jstr(it, "l");
            if (vi.title.isEmpty()) continue;
            vi.cover = jstr(jobj(it, "i"), "imageUrl");
            vi.author = jstr(it, "s");
            const QString year = jstr(it, "y");
            if (!year.isEmpty()) vi.extra.insert(qFromUtf8("year"), QVariant(year));
            const QString typ = jstr(it, "qid");
            if (!typ.isEmpty()) vi.extra.insert(qFromUtf8("type"), QVariant(typ));
            out.append(vi);
        }
        cb(Result::ok(), out, false);
    });
}

void ImdbProvider::homeFeed(int page, SearchCb cb)
{
    Q_UNUSED(page);
    cb(Result::fail(Err::Unsupported,
                    qFromUtf8("imdb: 站点被 AWS WAF 拦截, 无榜单接口; 请用搜索或分类")),
       QList36<VideoItem>(), false);
}

void ImdbProvider::categories(
    std::function<void(const Result&, const QList36<CategoryItem>&)> cb)
{
    QList36<CategoryItem> cats;
    for (int i = 0; i < kImdbKeywordCount; ++i)
        cats.append(CategoryItem(qFromUtf8(kImdbKeywords[i].query),
                                 qFromUtf8(kImdbKeywords[i].name)));
    cb(Result::ok(), cats);
}

void ImdbProvider::categoryFeed(const QString& key, int page, SearchCb cb)
{
    if (page > 1) {   /* suggestion 无分页: 后续页返回空, 不重复 */
        cb(Result::ok(), QList36<VideoItem>(), false);
        return;
    }
    const QString query = key.isEmpty() ? qFromUtf8("2026") : key;
    suggestion(query, [cb](const NetResponse& nr) {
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
        cJSON* arr = jarr(j.p, "d");
        for (int i = 0; i < jsize(arr); ++i) {
            cJSON* it = jat(arr, i);
            const QString id = jstr(it, "id");
            if (!id.startsWith(qFromUtf8("tt"))) continue;
            bool dup = false;
            for (int k = 0; k < out.size(); ++k)
                if (out[k].id == id) { dup = true; break; }
            if (dup) continue;
            VideoItem vi;
            vi.id = id;
            vi.title = jstr(it, "l");
            if (vi.title.isEmpty()) continue;
            vi.cover = jstr(jobj(it, "i"), "imageUrl");
            vi.author = jstr(it, "s");
            const QString year = jstr(it, "y");
            if (!year.isEmpty()) vi.extra.insert(qFromUtf8("year"), QVariant(year));
            const QString typ = jstr(it, "qid");
            if (!typ.isEmpty()) vi.extra.insert(qFromUtf8("type"), QVariant(typ));
            out.append(vi);
        }
        /* 新的在前: 分类页的目标是"尽量看到最新". */
        for (int i = 0; i < out.size(); ++i) {
            for (int k = i + 1; k < out.size(); ++k) {
                if (yearOf(out[k]) > yearOf(out[i])) {
                    const VideoItem tmp = out[i];
                    out[i] = out[k];
                    out[k] = tmp;
                }
            }
        }
        cb(Result::ok(), out, false);
    });
}

void ImdbProvider::detail(const QString& id, DetailCb cb)
{
    suggestion(id, [this, id, cb](const NetResponse& nr) {
        if (!nr.error.isEmpty()) { cb(netFail(nr, qFromUtf8("detail")), VideoItem(), QList36<VideoItem>()); return; }
        if (!nr.ok()) { cb(httpFail(nr, qFromUtf8("detail")), VideoItem(), QList36<VideoItem>()); return; }
        QList36<VideoItem> found;
        if (!parseSuggestion(nr.body, id, found)) {
            cb(parseFail(qFromUtf8("detail")), VideoItem(), QList36<VideoItem>());
            return;
        }
        if (found.size() > 0 && !m_omdbKey.isEmpty()) {
            /* IMDb 网页被 WAF 拦截: 配了 OMDb key 时用它补完整详情。 */
            NetRequest req;
            req.url = qFromUtf8("https://www.omdbapi.com/?i=") + urlEncode(id)
                      + qFromUtf8("&plot=full&apikey=") + urlEncode(m_omdbKey);
            req.timeoutSec = 10;
            req.maxAttempts = 1;
            req.autoCookie = false;
            req.proxy = effectiveProxy(m_proxy, mustProxy(), kMod);
            NetHeaders hs;
            hs.append(qMakePair(qFromUtf8("User-Agent"), browserUA()));
            req.headers = hs;
            m_net.send(req, [cb](const NetResponse& orr) {
                if (!orr.error.isEmpty() || !orr.ok()) {
                    cb(netFail(orr, qFromUtf8("omdb")), VideoItem(), QList36<VideoItem>());
                    return;
                }
                JRoot j(orr.body);
                if (!j.p) {
                    cb(parseFail(qFromUtf8("omdb")), VideoItem(), QList36<VideoItem>());
                    return;
                }
                if (jstr(j.p, "Response") == qFromUtf8("False")) {
                    cb(mkErr(Err::NotFound, qFromUtf8("omdb"), jstr(j.p, "Error")),
                       VideoItem(), QList36<VideoItem>());
                    return;
                }
                VideoItem vi;
                vi.id = jstr(j.p, "imdbID");
                vi.title = jstr(j.p, "Title");
                vi.cover = jstr(j.p, "Poster");
                vi.webUrl = qFromUtf8("https://www.imdb.com/title/") + vi.id
                            + qFromUtf8("/");
                const QString plot = jstr(j.p, "Plot");
                if (!plot.isEmpty() && plot != qFromUtf8("N/A"))
                    vi.extra.insert(qFromUtf8("description"), QVariant(plot));
                const QString genre = jstr(j.p, "Genre");
                if (!genre.isEmpty() && genre != qFromUtf8("N/A"))
                    vi.extra.insert(qFromUtf8("genres"), QVariant(genre));
                const QString year = jstr(j.p, "Year");
                if (!year.isEmpty()) vi.extra.insert(qFromUtf8("year"), QVariant(year));
                const QString dir = jstr(j.p, "Director");
                if (!dir.isEmpty() && dir != qFromUtf8("N/A"))
                    vi.extra.insert(qFromUtf8("director"), QVariant(dir));
                const QString cast = jstr(j.p, "Actors");
                if (!cast.isEmpty() && cast != qFromUtf8("N/A"))
                    vi.extra.insert(qFromUtf8("cast"), QVariant(cast));
                QString rt = jstr(j.p, "imdbRating");
                if (!rt.isEmpty() && rt != qFromUtf8("N/A")) {
                    const QString votes = jstr(j.p, "imdbVotes");
                    if (!votes.isEmpty() && votes != qFromUtf8("N/A"))
                        rt += qFromUtf8(" (") + votes + qFromUtf8("票)");
                    vi.extra.insert(qFromUtf8("rating"), QVariant(rt));
                }
                cb(Result::ok(), vi, QList36<VideoItem>());
            });
            return;
        }
        VideoItem vi;
        if (found.size() > 0) {
            vi = found[0];
            vi.extra.insert(
                qFromUtf8("hint"),
                QVariant(qFromUtf8("IMDb 网页受 AWS WAF 访问限制, 简介/评分不可用; "
                                   "配置 OMDb key 后可获取完整详情")));
        } else {
            cb(mkErr(Err::NotFound, qFromUtf8("detail"), qFromUtf8("no such title")),
               VideoItem(), QList36<VideoItem>());
            return;
        }
        vi.webUrl = qFromUtf8("https://www.imdb.com/title/") + id + qFromUtf8("/");
        cb(Result::ok(), vi, QList36<VideoItem>());
    });
}

void ImdbProvider::resolve(const QString& id, ResolveCb cb)
{
    Q_UNUSED(id);
    cb(Result::fail(Err::Unsupported,
                    qFromUtf8("imdb: 仅元数据站点, 不支持播放")),
       PlayResult());
}

void ImdbProvider::comments(const QString& id, const QString& cursor, CommentsCb cb)
{
    Q_UNUSED(id);
    Q_UNUSED(cursor);
    cb(Result::fail(Err::Unsupported,
                    qFromUtf8("imdb: 评论页受 WAF 限制, 且 OMDb 不提供评论")),
       QList36<CommentItem>(), QString());
}

} // namespace qxv
