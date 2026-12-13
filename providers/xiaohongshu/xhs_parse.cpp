#include "parse.h"

// 口径:docs/providers/xiaohongshu-research.md §2

namespace qxv {
namespace xiaohongshu {
namespace parse {

namespace {

// interactInfo 字符串 → 数值("1.2万"→12000,"1.3w"→13000,解析失败=0)
static qint64 parseCountStr(const QString& s) {
    const QString t = qTrim(s);
    if (t.isEmpty()) return 0;
    bool ok = false;
    double v = t.toDouble(&ok);
    if (ok) return (qint64)v;
    int cut = 0;
    while (cut < t.length() && (t[cut].isDigit() || t[cut] == QChar('.'))) ++cut;
    if (cut == 0) return 0;
    v = t.left(cut).toDouble(&ok);
    if (!ok) return 0;
    const QString suffix = qToLower(qTrim(t.mid(cut)));
    if (suffix.startsWith(qFromUtf8("万")) || suffix == qFromUtf8("w"))
        v *= 10000;
    return (qint64)v;
}

QString coverUrl(const cJSON* cover) {
    if (!cover) return QString();
    QString u = jstr(cover, "urlDefault");
    if (u.isEmpty()) u = jstr(cover, "urlPre");
    if (u.isEmpty()) u = jstr(cover, "url");
    if (u.isEmpty()) {
        cJSON* info = jarr(cover, "infoList");
        u = jstr(jat(info, 0), "url");
    }
    return u;
}

// 从 noteCard(首页/用户页通用)构造 VideoItem
VideoItem fromNoteCard(const cJSON* card, const QString& noteId,
                       const QString& tokenIn) {
    VideoItem vi;
    vi.id = noteId;
    if (vi.id.isEmpty()) vi.id = jstr(card, "noteId");
    QString token = tokenIn;
    if (token.isEmpty()) token = jstr(card, "xsecToken");
    vi.title = jstr(card, "displayTitle");
    const cJSON* user = jobj(card, "user");
    vi.author = jstr(user, "nickname");
    if (vi.author.isEmpty()) vi.author = jstr(user, "nickName");
    vi.uid = jstr(user, "userId");
    vi.cover = coverUrl(jobj(card, "cover"));
    const cJSON* inter = jobj(card, "interactInfo");
    vi.extra.insert(qFromUtf8("type"), jstr(card, "type"));
    if (!token.isEmpty())
        vi.extra.insert(qFromUtf8("xsecToken"), token);
    if (!jstr(inter, "likedCount").isEmpty())
        vi.extra.insert(qFromUtf8("likedCount"), jstr(inter, "likedCount"));
    vi.extra.insert(qFromUtf8("noteId"), noteId);
    /* M7:笔记页地址;带 xsec_token 才能稳定打开. */
    if (!vi.id.isEmpty()) {
        vi.webUrl = qFromUtf8("https://www.xiaohongshu.com/explore/") + vi.id;
        if (!token.isEmpty())
            vi.webUrl += qFromUtf8("?xsec_token=") + token
                         + qFromUtf8("&xsec_source=pc_feed");
    }
    return vi;
}

} // namespace

// SSR 频道列表探测(多候选键,命中即返回;条目需 id+name 齐全)
static QString chField(const cJSON* o, const char* a, const char* b) {
    QString v = jstr(o, a);
    if (v.isEmpty()) v = jstr(o, b);
    return v;
}

QList36<CategoryItem> channelList(cJSON* root) {
    static const char* kKeys[] = { "channel_list", "channels", "channel",
                                   "homefeedChannel" };
    for (size_t k = 0; k < sizeof(kKeys) / sizeof(kKeys[0]); ++k) {
        cJSON* arr = jarr(root, kKeys[k]);
        QList36<CategoryItem> out;
        for (int i = 0; i < jsize(arr); ++i) {
            const cJSON* it = jat(arr, i);
            const QString id   = chField(it, "id", "channel_id");
            const QString name = chField(it, "name", "channel_name");
            if (id.isEmpty() || name.isEmpty()) continue;
            bool dup = false;
            for (int j = 0; j < out.size(); ++j)
                if (out[j].key == id) { dup = true; break; }
            if (!dup) out.append(CategoryItem(id, name));
        }
        if (!out.isEmpty()) return out;   // 命中即用,不再试其它键
    }
    return QList36<CategoryItem>();
}

QList36<VideoItem> feedNotes(cJSON* root) {    QList36<VideoItem> out;
    const cJSON* feed = jobj(root, "feed");
    cJSON* feeds = jarr(feed, "feeds");
    for (int i = 0; i < jsize(feeds); ++i) {
        const cJSON* f = jat(feeds, i);
        const QString id = jstr(f, "id");
        if (id.isEmpty()) continue;
        const cJSON* card = jobj(f, "noteCard");
        if (!card) continue;
        out.append(fromNoteCard(card, id, jstr(f, "xsecToken")));
    }
    return out;
}

QList36<VideoItem> userNotes(cJSON* root) {
    QList36<VideoItem> out;
    const cJSON* user = jobj(root, "user");
    cJSON* tabs = jarr(user, "notes");   // [[{id,noteCard,xsecToken}...], ...]
    for (int t = 0; t < jsize(tabs); ++t) {
        const cJSON* tab = jat(tabs, t);
        if (!cJSON_IsArray(tab)) continue;
        for (int i = 0; i < jsize(tab); ++i) {
            const cJSON* it = jat(tab, i);
            const cJSON* card = jobj(it, "noteCard");
            if (!card) continue;
            // 实测:用户页 SSR 的 id/noteCard.noteId 常为空(需登录才带 id),
            // 此时只能给出元数据 + xsecToken → 标 playable=false
            const QString id = jstr(it, "id");
            VideoItem vi = fromNoteCard(card, id, jstr(it, "xsecToken"));
            if (vi.id.isEmpty()) {
                vi.extra.insert(qFromUtf8("playable"), false);
                vi.extra.insert(qFromUtf8("needLoginForId"), true);
            }
            out.append(vi);
        }
    }
    return out;
}

// 计数文本("1.2万" / "1234")取数值前缀
static qint64 countText(const QString& s) {
    QString digits;
    for (int i = 0; i < (int)s.length(); ++i) {
        const QChar c = s[i];
        if ((c >= QChar('0') && c <= QChar('9')) || c == QChar('.')) digits += c;
        else if (!digits.isEmpty()) break;
    }
    if (digits.isEmpty()) return 0;
    bool ok = false;
    const double v = digits.toDouble(&ok);
    if (!ok) return 0;
    qint64 mult = 1;
    if (qIndexOf(s, qFromUtf8("万")) >= 0) mult = 10000;
    else if (qIndexOf(s, qFromUtf8("亿")) >= 0) mult = 100000000;
    return (qint64)(v * (double)mult);
}

UserInfo userInfo(cJSON* root) {
    UserInfo ui;
    const cJSON* data = jobj(jobj(root, "user"), "userPageData");
    const cJSON* basic = jobj(data, "basicInfo");
    ui.name = jstr(basic, "nickname");
    ui.avatar = jstr(basic, "image");
    ui.sign = jstr(basic, "desc");
    cJSON* inter = jarr(data, "interactions");
    for (int i = 0; i < jsize(inter); ++i) {
        const cJSON* it = jat(inter, i);
        const QString type = jstr(it, "type");
        if (type == qFromUtf8("fans")) ui.followers = countText(jstr(it, "count"));
        else if (type == qFromUtf8("follows")) ui.following = countText(jstr(it, "count"));
    }
    return ui;
}

Result noteDetail(cJSON* root, const QString& noteId, VideoItem* viOut,
                  QList36<Stream>* streamsOut) {
    const cJSON* noteRoot = jobj(root, "note");
    const cJSON* map = jobj(noteRoot, "noteDetailMap");
    if (!map) return Result::fail(Err::Parse, qFromUtf8("xhs: no noteDetailMap"));

    const cJSON* entry = nullptr;
    if (!noteId.isEmpty()) entry = jobj(map, qToUtf8(noteId).data());
    if (!entry) {
        // 分享链接里 id 与返回 key 可能大小写/后缀不同:取第一个
        const cJSON* it = nullptr;
        cJSON_ArrayForEach(it, const_cast<cJSON*>(map)) {
            if (cJSON_IsObject(it)) { entry = it; break; }
        }
    }
    if (!entry) return Result::fail(Err::Parse, qFromUtf8("xhs: no note entry"));
    const cJSON* note = jobj(entry, "note");
    if (!note) return Result::fail(Err::Parse, qFromUtf8("xhs: no note"));

    VideoItem vi;
    vi.id = jstr(note, "noteId");
    if (vi.id.isEmpty()) vi.id = noteId;
    if (!vi.id.isEmpty())
        vi.webUrl = qFromUtf8("https://www.xiaohongshu.com/explore/") + vi.id;
    vi.title = jstr(note, "title");
    const cJSON* user = jobj(note, "user");
    vi.author = jstr(user, "nickname");
    if (vi.author.isEmpty()) vi.author = jstr(user, "nickName");
    vi.uid = jstr(user, "userId");
    vi.extra.insert(qFromUtf8("desc"), jstr(note, "desc"));
    vi.extra.insert(qFromUtf8("type"), jstr(note, "type"));
    const cJSON* inter = jobj(note, "interactInfo");
    vi.extra.insert(qFromUtf8("likedCount"), jstr(inter, "likedCount"));
    vi.extra.insert(qFromUtf8("collectedCount"), jstr(inter, "collectedCount"));
    vi.extra.insert(qFromUtf8("commentCount"), jstr(inter, "commentCount"));
    if (inter) {
        vi.stats.replyCount    = parseCountStr(jstr(inter, "commentCount"));
        vi.stats.likeCount     = parseCountStr(jstr(inter, "likedCount"));
        vi.stats.favoriteCount = parseCountStr(jstr(inter, "collectedCount"));
    }

    cJSON* images = jarr(note, "imageList");
    if (jsize(images) > 0) vi.cover = coverUrl(jat(images, 0));

    QList36<Stream> streams;
    const cJSON* video = jobj(note, "video");
    if (video) {
        const cJSON* streamRoot = jobj(jobj(video, "media"), "stream");
        // 编码优先级:h264(兼容最好) > h265 > av1
        const char* codecs[] = { "h264", "h265", "av1" };
        for (const char* codec : codecs) {
            cJSON* list = streamRoot ? jarr(streamRoot, codec) : nullptr;
            for (int i = 0; i < jsize(list); ++i) {
                const cJSON* s = jat(list, i);
                QString url = jstr(s, "masterUrl");
                if (url.isEmpty()) continue;
                if (url.startsWith(qFromUtf8("http://")))
                    url.replace(0, 7, qFromUtf8("https://"));
                Stream st;
                st.url = url;
                st.quality = qFromUtf8("%1x%2")
                                 .arg(static_cast<int>(jint(s, "width")))
                                 .arg(static_cast<int>(jint(s, "height")));
                st.kind = qFromUtf8("mp4");
                st.extra.insert(qFromUtf8("codec"), qFromUtf8(codec));
                st.extra.insert(qFromUtf8("size"),
                                (long long)jint(s, "size"));
                st.extra.insert(qFromUtf8("fps"), (long long)jint(s, "fps"));
                st.extra.insert(qFromUtf8("bitrate"),
                                (long long)jint(s, "avgBitrate"));
                st.extra.insert(qFromUtf8("audioCodec"), jstr(s, "audioCodec"));
                cJSON* bk = jarr(s, "backupUrls");
                QStringList backups;
                for (int k = 0; k < jsize(bk); ++k) {
                    QString b = jstrVal(jat(bk, k));
                    if (b.startsWith(qFromUtf8("http://")))
                        b.replace(0, 7, qFromUtf8("https://"));
                    if (!b.isEmpty()) backups << b;
                }
                if (!backups.isEmpty())
                    st.extra.insert(qFromUtf8("backupUrls"),
                                    backups.join(qFromUtf8("\n")));
                // 官方客户端需要 Referer 防盗链(部分 CDN)
                st.extra.insert(qFromUtf8("Referer"),
                                qFromUtf8("https://www.xiaohongshu.com/"));
                streams.append(st);
            }
            if (!streams.isEmpty()) break;   // 只用首个可用编码族
        }
    }
    if (streams.isEmpty()) {
        if (viOut) *viOut = vi;
        if (streamsOut) streamsOut->clear();
        return Result::fail(Err::Unsupported,
                            qFromUtf8("xhs: 图文笔记无视频流"));
    }
    if (viOut) *viOut = vi;
    if (streamsOut) *streamsOut = streams;
    return Result::ok();
}

bool parseShareUrl(const QString& url, QString* noteId, QString* xsecToken) {
    // 形如 .../explore/<24hex>?xsec_token=xxx&xsec_source=pc_share
    const int ex = qIndexOf(url, qFromUtf8("/explore/"));
    if (ex >= 0) {
        const int start = ex + 9;
        int end = qIndexOf(url, qFromUtf8("?"), start);
        if (end < 0) end = qIndexOf(url, qFromUtf8("/"), start);
        if (end < 0) end = url.length();
        const QString id = url.mid(start, end - start);
        if (!id.isEmpty() && noteId) *noteId = id;
    }
    const int t = qIndexOf(url, qFromUtf8("xsec_token="));
    if (t >= 0) {
        const int start = t + 11;
        int end = qIndexOf(url, qFromUtf8("&"), start);
        if (end < 0) end = url.length();
        if (xsecToken) *xsecToken = url.mid(start, end - start);
    }
    return (noteId && !noteId->isEmpty());
}

} // namespace parse
} // namespace xiaohongshu
} // namespace qxv
