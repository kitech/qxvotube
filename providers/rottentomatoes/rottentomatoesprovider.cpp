#include "rottentomatoesprovider.h"
#include "common/qcjson.h"
#include "common/webutil.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace qxv {

static const char* kMod = "rottentomatoes";

static QString siteBase() { return qFromUtf8("https://www.rottentomatoes.com"); }

/* Qt3 头里 qMin 模板不总是可见: 本地最小实现。 */
static int imin(int a, int b) { return a < b ? a : b; }

static QString browserUA()
{
    return qFromUtf8("Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                     "AppleWebKit/537.36 (KHTML, like Gecko) "
                     "Chrome/131.0.0.0 Safari/537.36");
}

static Result mkErr(Err code, const QString& where, const QString& detail)
{
    return Result::fail(code, qFromUtf8("rottentomatoes ") + where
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

static void rlog(const char* level, const char* fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[PROVIDERS][rottentomatoes][%s] %s\n", level, buf);
    std::fflush(stderr);
}

/* QString → UTF-8 字节(去 Qt3 尾 NUL):给 cJSON 解析内嵌 JSON-LD 用。 */
static QByteArray utf8Bytes(const QString& s)
{
    const QByteArray b = qToUtf8(s);
    int n = (int)b.size();
    while (n > 0 && b.data()[n - 1] == '\0') --n;
    return qbaFromData(b.data(), n);
}

/* https://www.rottentomatoes.com/m/inception → m/inception */
static QString rtIdFromHref(const QString& href)
{
    const QString base = siteBase() + qFromUtf8("/");
    if (qToLower(href).left(base.length()) == qToLower(base))
        return href.mid(base.length());
    if (href.startsWith(qFromUtf8("/"))) return href.mid(1);
    return QString();
}

/* "Mar 20, 2024" → Unix 秒(解析不了返回 0, UI 不显示时间)。 */
static qint64 parseRtDate(const QString& s)
{
    static const char* mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    const QString t = qTrim(s);
    if (t.length() < 6) return 0;
    int m = -1;
    for (int i = 0; i < 12; ++i)
        if (t.left(3) == qFromUtf8(mon[i])) { m = i; break; }
    if (m < 0) return 0;
    int d = 0, y = 0;
    const QByteArray b = qToUtf8(t);
    if (::sscanf(b.data(), "%*3s %d, %d", &d, &y) != 2) return 0;
    struct tm tmv;
    ::memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = y - 1900;
    tmv.tm_mon = m;
    tmv.tm_mday = d;
#ifdef _WIN32
    return (qint64)::_mkgmtime(&tmv);
#else
    return (qint64)::timegm(&tmv);
#endif
}

/* 评论正文: <span slot="review">…</span> 或 drawer-more 内的
 * <span slot="content">…</span>(取最近的闭合标签)。 */
static QString reviewText(const QString& block)
{
    const int p = qIndexOf(block, qFromUtf8("slot=\"review\""));
    if (p < 0) return QString();
    const int gt = qIndexOf(block, qFromUtf8(">"), p);
    if (gt < 0) return QString();
    const int e1 = qIndexOf(block, qFromUtf8("</span>"), gt);
    const int e2 = qIndexOf(block, qFromUtf8("</drawer-more>"), gt);
    int en = -1;
    if (e1 >= 0 && e2 >= 0) en = e1 < e2 ? e1 : e2;
    else en = e1 >= 0 ? e1 : e2;
    if (en < 0) return QString();
    return stripTags(block.mid(gt + 1, en - gt - 1));
}

RottenTomatoesProvider::RottenTomatoesProvider() : m_gen(0) {}

void RottenTomatoesProvider::cancel()
{
    ++m_gen;
    m_net.cancel();
}

void RottenTomatoesProvider::get(const QString& url, NetClient::Callback cb)
{
    NetRequest req;
    req.url = url;
    req.timeoutSec = 10;
    req.maxAttempts = 1;
    req.autoCookie = false;
    req.proxy = effectiveProxy(m_proxy, mustProxy(), kMod);
    NetHeaders hs;
    hs.append(qMakePair(qFromUtf8("User-Agent"), browserUA()));
    hs.append(qMakePair(qFromUtf8("Referer"), siteBase() + qFromUtf8("/")));
    req.headers = hs;
    rlog("Debug", "req %s", qToUtf8(url).data());
    m_net.send(req, cb);
}

void RottenTomatoesProvider::fetchPage(
    const QString& url,
    std::function<void(const Result&, const QString&)> cb)
{
    get(url, [cb](const NetResponse& nr) {
        if (!nr.error.isEmpty()) { cb(netFail(nr, qFromUtf8("page")), QString()); return; }
        if (!nr.ok()) { cb(httpFail(nr, qFromUtf8("page")), QString()); return; }
        cb(Result::ok(), QString::fromUtf8(nr.body.data(), nr.body.size()));
    });
}

/* browse 页的 poster-tile → 条目列表。标题/评分在同一条目的
 * 后续兄弟节点里(不在 </poster-tile> 内), 故区块取到下一个 tile 为止。 */
static void parseBrowseItems(const QString& html, QList36<VideoItem>& out)
{
    int pos = 0;
    const QString open = qFromUtf8("<poster-tile");
    for (;;) {
        const int p = qIndexOf(html, open, pos);
        if (p < 0) break;
        int next = qIndexOf(html, open, p + open.length());
        if (next < 0) next = imin(p + 12000, (int)html.length());
        const QString block = html.mid(p, next - p);
        pos = next;
        const QString mu = attrOf(block, qFromUtf8("media-url"));
        if (mu.isEmpty()) continue;
        const QString id = rtIdFromHref(siteBase() + mu);
        if (id.isEmpty()) continue;
        bool dup = false;
        for (int i = 0; i < out.size(); ++i)
            if (out[i].id == id) { dup = true; break; }
        if (dup) continue;
        VideoItem vi;
        vi.id = id;
        vi.title = textAfterAttr(
            block, qFromUtf8("data-qa=\"discovery-media-list-item-title\""),
            qFromUtf8("</rt-text>"));
        if (vi.title.isEmpty()) vi.title = id;
        vi.cover = attrOf(block, qFromUtf8("src"));
        const QString score = textAfterAttr(block, qFromUtf8("slot=\"criticsScore\""),
                                            qFromUtf8("</rt-text>"));
        if (!score.isEmpty()) vi.extra.insert(qFromUtf8("rating"), QVariant(score));
        out.append(vi);
    }
}

void RottenTomatoesProvider::search(const QString& kw, int page, SearchCb cb)
{
    Q_UNUSED(page);   // 搜索页翻页由 JS 驱动, 只取第一页
    fetchPage(siteBase() + qFromUtf8("/search?search=") + urlEncode(kw),
              [cb](const Result& r, const QString& html) {
        if (r.code != Err::Ok) { cb(r, QList36<VideoItem>(), false); return; }
        QList36<VideoItem> out;
        int pos = 0;
        const QString open = qFromUtf8("<search-page-media-row");
        const QString close = qFromUtf8("</search-page-media-row>");
        for (;;) {
            const int p = qIndexOf(html, open, pos);
            if (p < 0) break;
            int en = qIndexOf(html, close, p);
            if (en < 0) en = imin(p + 5000, (int)html.length());
            const QString block = html.mid(p, en - p);
            pos = en + 1;
            const QString id = rtIdFromHref(attrOf(block, qFromUtf8("href")));
            if (id.isEmpty()) continue;
            VideoItem vi;
            vi.id = id;
            vi.title = textAfterAttr(block, qFromUtf8("data-qa=\"info-name\""),
                                     qFromUtf8("</a>"));
            if (vi.title.isEmpty()) vi.title = id;
            vi.cover = attrOf(block, qFromUtf8("src"));
            const QString cast = attrOf(block, qFromUtf8("cast"));
            if (!cast.isEmpty()) vi.extra.insert(qFromUtf8("cast"), QVariant(cast));
            const QString year = attrOf(block, qFromUtf8("release-year"));
            if (!year.isEmpty()) vi.extra.insert(qFromUtf8("year"), QVariant(year));
            const QString score = attrOf(block, qFromUtf8("tomatometer-score"));
            if (!score.isEmpty())
                vi.extra.insert(qFromUtf8("rating"),
                                QVariant(score + qFromUtf8("%")));
            out.append(vi);
        }
        cb(Result::ok(), out, false);
    });
}

void RottenTomatoesProvider::homeFeed(int page, SearchCb cb)
{
    Q_UNUSED(page);
    fetchPage(siteBase() + qFromUtf8("/browse/movies_at_home/sort:popular"),
              [cb](const Result& r, const QString& html) {
        if (r.code != Err::Ok) { cb(r, QList36<VideoItem>(), false); return; }
        QList36<VideoItem> out;
        parseBrowseItems(html, out);
        cb(Result::ok(), out, false);
    });
}

void RottenTomatoesProvider::categories(
    std::function<void(const Result&, const QList36<CategoryItem>&)> cb)
{
    fetchPage(siteBase() + qFromUtf8("/browse/movies_in_theaters/"),
              [cb](const Result& r, const QString& html) {
        if (r.code != Err::Ok) { cb(r, QList36<CategoryItem>()); return; }
        QList36<CategoryItem> cats;
        QStringList seen;
        int pos = 0;
        const QString open = qFromUtf8("href=\"/browse/");
        for (;;) {
            const int p = qIndexOf(html, open, pos);
            if (p < 0) break;
            const int st = p + open.length();
            int en = qIndexOf(html, qFromUtf8("\""), st);
            if (en < 0) break;
            QString key = html.mid(st, en - st);
            pos = en + 1;
            /* 形如 movies_in_theaters/sort:popular:~x: 只取首段作为分类 key。 */
            const int cut = qIndexOf(key, qFromUtf8("/"));
            if (cut >= 0) key = key.left(cut);
            if (key.isEmpty() || seen.contains(key)) continue;
            seen.append(key);
            QString name = key;
            name.replace(QChar('_'), QChar(' '));
            cats.append(CategoryItem(key, name));
        }
        cb(Result::ok(), cats);
    });
}

void RottenTomatoesProvider::categoryFeed(const QString& key, int page, SearchCb cb)
{
    Q_UNUSED(page);
    if (key.isEmpty()) { homeFeed(page, cb); return; }
    fetchPage(siteBase() + qFromUtf8("/browse/") + key + qFromUtf8("/"),
              [cb](const Result& r, const QString& html) {
        if (r.code != Err::Ok) { cb(r, QList36<VideoItem>(), false); return; }
        QList36<VideoItem> out;
        parseBrowseItems(html, out);
        cb(Result::ok(), out, false);
    });
}

void RottenTomatoesProvider::detail(const QString& id, DetailCb cb)
{
    fetchPage(siteBase() + qFromUtf8("/") + id,
              [id, cb](const Result& r, const QString& html) {
        if (r.code != Err::Ok) { cb(r, VideoItem(), QList36<VideoItem>()); return; }
        VideoItem vi;
        int pos = 0;
        const QString open = qFromUtf8("<script type=\"application/ld+json\"");
        for (;;) {
            const int p = qIndexOf(html, open, pos);
            if (p < 0) break;
            const int gt = qIndexOf(html, qFromUtf8(">"), p);
            const int en = gt >= 0 ? qIndexOf(html, qFromUtf8("</script>"), gt) : -1;
            if (gt < 0 || en < 0) break;
            pos = en + 1;
            JRoot j(utf8Bytes(html.mid(gt + 1, en - gt - 1)));
            if (!j.p) continue;
            const QString typ = jstr(j.p, "@type");
            if (typ != qFromUtf8("Movie") && typ != qFromUtf8("TVSeries")
                && typ != qFromUtf8("TVSeason") && typ != qFromUtf8("TVEpisode"))
                continue;
            vi.title = jstr(j.p, "name");
            vi.cover = jstr(j.p, "image");
            const QString desc = jstr(j.p, "description");
            if (!desc.isEmpty()) vi.extra.insert(qFromUtf8("description"), QVariant(desc));
            const QString genre = [] (const cJSON* root) {
                QString g;
                const cJSON* arr = jarr(root, "genre");
                for (int i = 0; i < jsize(arr); ++i) {
                    const QString s = jstrVal(jat(arr, i));
                    if (s.isEmpty()) continue;
                    if (!g.isEmpty()) g += qFromUtf8(" ");
                    g += s;
                }
                return g;
            }(j.p);
            if (!genre.isEmpty()) vi.extra.insert(qFromUtf8("genres"), QVariant(genre));
            const QString date = jstr(j.p, "dateCreated");
            if (!date.isEmpty()) vi.extra.insert(qFromUtf8("year"), QVariant(date.left(4)));
            const QString cast = [] (const cJSON* root) {
                QString out;
                const cJSON* arr = jarr(root, "actor");
                for (int i = 0; i < jsize(arr); ++i) {
                    const QString s = jstr(jat(arr, i), "name");
                    if (s.isEmpty()) continue;
                    if (!out.isEmpty()) out += qFromUtf8(" ");
                    out += s;
                }
                return out;
            }(j.p);
            if (!cast.isEmpty()) vi.extra.insert(qFromUtf8("cast"), QVariant(cast));
            const QString director = [] (const cJSON* root) {
                QString out;
                const cJSON* arr = jarr(root, "director");
                for (int i = 0; i < jsize(arr); ++i) {
                    const QString s = jstr(jat(arr, i), "name");
                    if (s.isEmpty()) continue;
                    if (!out.isEmpty()) out += qFromUtf8(" ");
                    out += s;
                }
                return out;
            }(j.p);
            if (!director.isEmpty()) vi.extra.insert(qFromUtf8("director"), QVariant(director));
            const cJSON* rating = jobj(j.p, "aggregateRating");
            if (rating) {
                QString rt = jstr(rating, "ratingValue");
                const QString cnt = jstr(rating, "ratingCount");
                if (!rt.isEmpty()) {
                    rt += qFromUtf8("%");
                    if (!cnt.isEmpty())
                        rt += qFromUtf8(" (") + cnt + qFromUtf8("条)");
                    vi.extra.insert(qFromUtf8("rating"), QVariant(rt));
                }
            }
            break;
        }
        /* 页面里的真实简介优先于 JSON-LD 的通用 meta 描述。 */
        const QString syn = textAfterAttr(html, qFromUtf8("data-qa=\"synopsis-value\""),
                                          qFromUtf8("</rt-text>"));
        if (!syn.isEmpty()) vi.extra.insert(qFromUtf8("description"), QVariant(syn));
        const QString aud = textAfterAttr(html, qFromUtf8("slot=\"audienceScore\""),
                                          qFromUtf8("</rt-text>"));
        if (!aud.isEmpty() && aud != qFromUtf8(" "))
            vi.extra.insert(qFromUtf8("audience"), QVariant(aud));
        vi.id = id;
        vi.webUrl = siteBase() + qFromUtf8("/") + id;
        if (vi.title.isEmpty()) {
            cb(parseFail(qFromUtf8("detail")), VideoItem(), QList36<VideoItem>());
            return;
        }
        cb(Result::ok(), vi, QList36<VideoItem>());
    });
}

void RottenTomatoesProvider::resolve(const QString& id, ResolveCb cb)
{
    Q_UNUSED(id);
    cb(Result::fail(Err::Unsupported,
                    qFromUtf8("rottentomatoes: 仅元数据站点, 不支持播放")),
       PlayResult());
}

void RottenTomatoesProvider::comments(const QString& id, const QString& cursor,
                                      CommentsCb cb)
{
    Q_UNUSED(cursor);   // 详情页内嵌评论卡, 无翻页游标
    fetchPage(siteBase() + qFromUtf8("/") + id,
              [cb](const Result& r, const QString& html) {
        if (r.code != Err::Ok) { cb(r, QList36<CommentItem>(), QString()); return; }
        QList36<CommentItem> out;
        int pos = 0;
        for (;;) {
            const int pc = qIndexOf(html, qFromUtf8("<review-card-critic"), pos);
            const int pa = qIndexOf(html, qFromUtf8("<review-card-audience"), pos);
            if (pc < 0 && pa < 0) break;
            const bool critic = (pc >= 0 && (pa < 0 || pc < pa));
            const int p = critic ? pc : pa;
            const QString closeTag = critic ? qFromUtf8("</review-card-critic>")
                                            : qFromUtf8("</review-card-audience>");
            int en = qIndexOf(html, closeTag, p);
            if (en < 0) en = imin(p + 6000, (int)html.length());
            const QString block = html.mid(p, en - p);
            pos = en + 1;
            CommentItem ci;
            ci.author = textAfterAttr(block, qFromUtf8("slot=\"name\""),
                                      qFromUtf8("</rt-link>"));
            if (critic) {
                const QString pub = textAfterAttr(block, qFromUtf8("slot=\"publication\""),
                                                  qFromUtf8("</rt-link>"));
                if (!pub.isEmpty()) ci.author += qFromUtf8(" · ") + pub;
            } else {
                const QString score = attrOf(block, qFromUtf8("score"));
                if (!score.isEmpty()) ci.author += qFromUtf8(" · ") + score + qFromUtf8("★");
            }
            ci.text = reviewText(block);
            ci.time = parseRtDate(textAfterAttr(block, qFromUtf8("slot=\"timestamp\""),
                                                qFromUtf8("</span>")));
            ci.author = (critic ? qFromUtf8("[影评人] ") : qFromUtf8("[观众] "))
                        + ci.author;
            if (ci.text.isEmpty()) continue;
            out.append(ci);
        }
        cb(Result::ok(), out, QString());
    });
}

} // namespace qxv
