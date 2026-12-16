#include "parse.h"

namespace qxv {
namespace hongguo {
namespace parse {

bool extractRouterData(const QByteArray& html, JRoot& out) {
    const QByteArray key = qbaFromCharptr("_ROUTER_DATA");
    const int at = qIndexOf(html, key);
    if (at < 0) return false;
    const char* start = html.data() + at + key.size();
    const size_t left = static_cast<size_t>(html.size() - at - key.size());
    // 跳过到 '=' 之后第一个 '{'
    int off = 0;
    while (off < (int)left && start[off] != '{') ++off;
    if (off >= (int)left) return false;
    out.p = cJSON_ParseWithLengthOpts(start + off, left - (size_t)off,
                                      nullptr, 0);
    return out.ok();
}

/* celebrities → author(前两名, 以 / 连接; 多数条目没有该数据). */
static void fillCelebs(const cJSON* vd, VideoItem* vi) {
    cJSON* celebs = jarr(vd, "celebrities");
    QString authors;
    for (int k = 0; k < jsize(celebs) && k < 2; ++k) {
        const QString nm = jstr(jat(celebs, k), "name");
        if (!nm.isEmpty())
            authors = authors.isEmpty() ? nm : authors + "/" + nm;
    }
    vi->author = authors;
}

/* 红果数值字段多为字符串("2413"), 统一按 number|string 读取. */
static qint64 jnum64(const cJSON* o, const char* key) {
    const cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, key) : nullptr;
    if (!it) return 0;
    if (cJSON_IsNumber(it)) return (qint64)it->valuedouble;
    if (cJSON_IsString(it) && it->valuestring)
        return QString::fromUtf8(it->valuestring).toLongLong();
    return 0;
}

/* 社交数据: 评分/点赞/收藏/评论总数 + 首屏评论(SSR, 无翻页). */
Result socialInfo(cJSON* root, VideoItem* viOut, QList36<CommentItem>* cmtsOut) {
    const cJSON* sd = jobj(jobj(root, "loaderData"), "detail_page");
    const cJSON* si = jobj(sd, "seriesSocialInfo");
    if (!si) return Result::fail(Err::Parse, qFromUtf8("hongguo: no seriesSocialInfo"));
    VideoItem vi;
    const cJSON* rating = cJSON_GetObjectItemCaseSensitive(
        const_cast<cJSON*>(si), "rating");
    if (rating && cJSON_IsNumber(rating))
        vi.extra.insert(qFromUtf8("rating"),
                        QVariant(QString::number(rating->valuedouble, 'f', 1)));
    vi.stats.likeCount = jnum64(si, "series_like_count");
    vi.stats.favoriteCount = jnum64(si, "series_favorite_count");
    const cJSON* rev = jobj(si, "reviews");
    vi.stats.replyCount = jnum64(rev, "total_count");
    QList36<CommentItem> cmts;
    cJSON* arr = jarr(rev, "reviews");
    for (int i = 0; i < jsize(arr); ++i) {
        const cJSON* it = jat(arr, i);
        CommentItem ci;
        ci.author = jstr(it, "user_name");
        ci.text = jstr(it, "content");
        ci.time = jnum64(it, "create_time");
        ci.likeCount = jnum64(it, "digg_count");
        if (ci.text.isEmpty()) continue;
        cmts.append(ci);
    }
    if (viOut) *viOut = vi;
    if (cmtsOut) *cmtsOut = cmts;
    return Result::ok();
}

QList36<VideoItem> searchList(cJSON* root, int page, bool* hasMore) {
    cJSON* list = jarr(root, "searchList");
    QList36<VideoItem> items;
    for (int i = 0; i < jsize(list); ++i) {
        const cJSON* it = jat(list, i);
        const cJSON* vd = jobj(it, "video_data");
        VideoItem vi;
        vi.id    = jstr(vd, "series_id");
        // M7:详情页地址;create_time 为发布时间(Unix 秒)
        if (!vi.id.isEmpty())
            vi.webUrl = qFromUtf8("https://hongguoduanju.com/detail?series_id=")
                        + vi.id;
        vi.title = jstr(vd, "series_title");
        if (vi.title.isEmpty()) vi.title = jstr(it, "name");
        vi.cover = jstr(vd, "series_cover");
        fillCelebs(vd, &vi);
        vi.publishMs = jnum64(vd, "create_time") * 1000;
        QStringList cats;
        cJSON* cls = jarr(vd, "category_list");
        for (int k = 0; k < jsize(cls) && k < 3; ++k)
            cats << jstr(jat(cls, k), "name");
        vi.extra.insert(qFromUtf8("intro"), jstr(vd, "series_intro"));
        vi.extra.insert(qFromUtf8("episodeCnt"),
                        (long long)jint(vd, "episode_cnt"));
        vi.extra.insert(qFromUtf8("payType"), (long long)jint(vd, "pay_type"));
        vi.extra.insert(qFromUtf8("category"), cats.join(qFromUtf8(",")));
        if (!vi.id.isEmpty()) items.append(vi);
    }
    if (hasMore) {
        const long long totalPages = jint(root, "totalPages", 0);
        *hasMore = jbool(root, "hasMore")
                || (totalPages > 0 && page < totalPages);
    }
    return items;
}

// 单个 section 的条目解析(homeSections / homeSection 共用)
static void sectionItems(const cJSON* sec, QList36<VideoItem>* out) {
    cJSON* list = jarr(sec, "video_list");
    const QString tab = jstr(sec, "tab_type");
    for (int i = 0; i < jsize(list); ++i) {
        const cJSON* it = jat(list, i);
        VideoItem vi;
        vi.id     = jstr(it, "series_id");
        vi.title  = jstr(it, "series_title");
        vi.cover  = jstr(it, "series_cover");
        if (!vi.id.isEmpty())
            vi.webUrl = qFromUtf8("https://hongguoduanju.com/detail?series_id=")
                        + vi.id;
        fillCelebs(it, &vi);
        vi.publishMs = jnum64(it, "create_time") * 1000;
        vi.extra.insert(qFromUtf8("intro"), jstr(it, "series_intro"));
        vi.extra.insert(qFromUtf8("episodeCnt"),
                        (long long)jint(it, "episode_cnt"));
        vi.extra.insert(qFromUtf8("payType"),
                        (long long)jint(it, "pay_type"));
        vi.extra.insert(qFromUtf8("rank"), (long long)jint(it, "rank"));
        vi.extra.insert(qFromUtf8("tab"), tab);
        if (!vi.id.isEmpty()) out->append(vi);
    }
}

QList36<VideoItem> homeSections(cJSON* root) {
    const cJSON* pageObj = jobj(jobj(root, "loaderData"), "page");
    cJSON* sections = jarr(pageObj, "homeSections");
    QList36<VideoItem> items;
    for (int s = 0; s < jsize(sections); ++s)
        sectionItems(jat(sections, s), &items);
    return items;
}

QList36<CategoryItem> homeTabs(cJSON* root) {
    const cJSON* pageObj = jobj(jobj(root, "loaderData"), "page");
    cJSON* sections = jarr(pageObj, "homeSections");
    QList36<CategoryItem> out;
    for (int s = 0; s < jsize(sections); ++s) {
        const cJSON* sec = jat(sections, s);
        const QString type = jstr(sec, "tab_type");
        if (type.isEmpty()) continue;
        QString name = jstr(sec, "tab_name");
        if (name.isEmpty()) name = type;   // 兜底用原值,不自造文案
        bool dup = false;
        for (int i = 0; i < out.size(); ++i)
            if (out[i].key == type) { dup = true; break; }
        if (!dup) out.append(CategoryItem(type, name));
    }
    return out;
}

QList36<VideoItem> homeSection(cJSON* root, const QString& tab) {
    const cJSON* pageObj = jobj(jobj(root, "loaderData"), "page");
    cJSON* sections = jarr(pageObj, "homeSections");
    QList36<VideoItem> items;
    for (int s = 0; s < jsize(sections); ++s) {
        const cJSON* sec = jat(sections, s);
        if (jstr(sec, "tab_type") == tab) sectionItems(sec, &items);
    }
    return items;
}

QList36<VideoItem> rankList(cJSON* root, int page, bool* hasMore) {
    const cJSON* ld = jobj(root, "loaderData");
    const cJSON* pg = nullptr;
    if (ld) {
        // 键名带页面名("rank_hot-drama/page"),遍历取第一个含 content 的
        const cJSON* it = nullptr;
        cJSON_ArrayForEach(it, const_cast<cJSON*>(ld)) {
            if (cJSON_IsObject(it) && jobj(it, "content")) { pg = it; break; }
        }
    }
    QList36<VideoItem> items;
    if (!pg) { if (hasMore) *hasMore = false; return items; }
    const cJSON* content = jobj(pg, "content");
    cJSON* list = jarr(content, "rankList");
    for (int i = 0; i < jsize(list); ++i) {
        const cJSON* it = jat(list, i);
        VideoItem vi;
        vi.id = jstr(it, "seriesId");
        if (vi.id.isEmpty()) vi.id = jstr(it, "id");
        vi.title = jstr(it, "title");
        vi.cover = jstr(it, "cover");
        {
            QString u = jstr(it, "href");
            if (!u.isEmpty()) {
                if (!u.startsWith(qFromUtf8("http"))) {
                    if (!u.startsWith(qFromUtf8("/"))) u = qFromUtf8("/") + u;
                    u = qFromUtf8("https://hongguoduanju.com") + u;
                }
                vi.webUrl = u;
            } else if (!vi.id.isEmpty()) {
                vi.webUrl =
                    qFromUtf8("https://hongguoduanju.com/detail?series_id=") + vi.id;
            }
        }
        vi.publishMs = jnum64(it, "create_time") * 1000;   /* 无该字段则保持 0 */
        vi.extra.insert(qFromUtf8("rank"), (long long)jint(it, "rank"));
        vi.extra.insert(qFromUtf8("heatText"), jstr(it, "heatText"));
        vi.extra.insert(qFromUtf8("scoreText"), jstr(it, "scoreText"));
        vi.extra.insert(qFromUtf8("href"), jstr(it, "href"));
        vi.extra.insert(qFromUtf8("tab"), qFromUtf8("rank"));
        if (!vi.id.isEmpty()) items.append(vi);
    }
    const cJSON* pagination = jobj(content, "pagination");
    const long long totalPages = jint(pagination, "totalPages", 0);
    if (hasMore)
        *hasMore = totalPages > 0 ? (page < totalPages) : items.size() >= 20;
    return items;
}

Result seriesDetail(cJSON* root, VideoItem* viOut, QList36<VideoItem>* partsOut) {
    const cJSON* sd = jobj(jobj(jobj(root, "loaderData"), "detail_page"),
                           "seriesDetail");
    if (!sd) return Result::fail(Err::Parse,
                                 qFromUtf8("hongguo: no seriesDetail"));
    VideoItem vi;
    vi.id    = jstr(sd, "series_id");
    vi.title = jstr(sd, "series_name");
    vi.cover = jstr(sd, "series_cover");
    const long long accessible = jint(sd, "accessible_episode_cnt", -1);
    vi.extra.insert(qFromUtf8("intro"), jstr(sd, "series_intro"));
    vi.extra.insert(qFromUtf8("episodeCnt"), (long long)jint(sd, "episode_cnt"));
    QStringList tags;
    cJSON* tg = jarr(sd, "tags");
    for (int i = 0; i < jsize(tg); ++i) tags << jstrVal(jat(tg, i));
    vi.extra.insert(qFromUtf8("tags"), tags.join(qFromUtf8(",")));
    vi.extra.insert(qFromUtf8("accessibleEpisodeCnt"), accessible);
    vi.extra.insert(qFromUtf8("payType"), (long long)jint(sd, "pay_type"));
    /* 社交统计: 评论总数/点赞/收藏(详情页同源; 评论窗与卡片计数共用) */
    {
        VideoItem social;
        QList36<CommentItem> socialCmts;
        if (socialInfo(root, &social, &socialCmts).code == Err::Ok) {
            vi.stats = social.stats;
            const QString srt = qMapValue(social.extra, qFromUtf8("rating"),
                                         QVariant()).toString();
            if (!srt.isEmpty()) vi.extra.insert(qFromUtf8("rating"), QVariant(srt));
        }
    }
    if (!vi.id.isEmpty())
        vi.webUrl = qFromUtf8("https://hongguoduanju.com/detail?series_id=") + vi.id;

    QList36<VideoItem> parts;
    cJSON* vids = jarr(sd, "vid_list");
    for (int i = 0; i < jsize(vids); ++i) {
        VideoItem part;
        part.id = jstrVal(jat(vids, i));
        part.title = qFromUtf8("第%1集").arg(i + 1);
        part.extra.insert(qFromUtf8("seriesId"), vi.id);
        part.webUrl = vi.webUrl;
        // 试看集外的分集打标(UI 可提前灰化;resolve 仍会计费墙)
        part.extra.insert(qFromUtf8("free"), accessible >= 0 && i < accessible);
        parts.append(part);
    }
    if (viOut) *viOut = vi;
    if (partsOut) *partsOut = parts;
    return Result::ok();
}

} // namespace parse
} // namespace hongguo
} // namespace qxv
