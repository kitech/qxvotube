#include "compat.h"
#include "bilibiliprovider.h"
#include "common/netclient.h"
#include "common/cookiejar.h"
#include "common/fingerprint.h"
#include "common/debuglog.h"
#include "common/qcjson.h"
#include "parse.h"
#include "common/quality.h"
#include "common/autherror.h"

#include <functional>
#include <ctime>
#include <algorithm>
#include <vector>

#include "md5.h"          // qlcomp MD5(WBI w_rid)

// bilibili web REST(游客口径,bilibili-API-collect):
//   搜索  GET https://api.bilibili.com/x/web-interface/search/all/v2?keyword=
//   视频信息 GET https://api.bilibili.com/x/web-interface/view?bvid=
//   播放地址 GET https://api.bilibili.com/x/player/playurl?bvid=&cid=&qn=64&platform=html5
//     → html5 平台游客直出 mp4(durl,单段);高清 dash 需登录 → NeedAuth
// 风控:无 UA/Referer → -412;搜索建议先 GET 首页种 buvid3 cookie
// 解析:cJSON(qlcomp 同源份,Qt3 兼容);禁 QJson

namespace qxv {

static const char* kCatRcmd    = "@rcmd";
static const char* kCatDynamic = "@dynamic";

void BilibiliProvider::cancel() {
    m_net.cancel();      // 在途/重试/待投递回调全部作废
    m_cache.clear();     // 直链缓存一并清(避免播到已取消请求对应的旧地址)
    m_dynOffsets.clear(); // 个人动态游标作废
}


static const char* kMod = "bilibili";

/* Qt3 的 qToUtf8 size() 含尾 NUL: 签名/哈希前按有效长度取字节。 */
static int utf8Len(const QByteArray& b) {
    int n = (int)b.size();
    while (n > 0 && b[n - 1] == '\0') --n;
    return n;
}

// 校验 REST 信封:code!=0 → 风控映射;root 在 root 输出(调用方持 JRoot)
// ctx:凭证状态(用于区分"游客需登录"与"凭证失效")
static Result checkApi(const QByteArray& body, JRoot& root,
                       const AuthContext& ctx = AuthContext()) {
    root.parse(body);
    if (!root.ok())
        return Result::fail(Err::Parse, qFromUtf8("bilibili: body not json"));
    const int code = static_cast<int>(jint(root.p, "code", -1));
    if (code != 0) {
        const QString msg = jstr(root.p, "message");
        const QString codeStr = QString::number(code);
        // -412 风控 / -101 未登录 / -404 不存在
        if (code == -101) {
            AuthContext c = ctx;
            c.expired = ctx.provided;   // 有凭证仍 -101 = 失效
            return authFail(c.provided ? Err::AuthExpired : Err::NeedAuth, c,
                            qFromUtf8("bilibili code=%1 %2").arg(code).arg(msg),
                            200, codeStr, msg);
        }
        Err e = code == -412 ? Err::RateLimit
              : code == -404 ? Err::NotFound : Err::Parse;
        return withServer(
            Result::fail(e, qFromUtf8("bilibili code=%1 %2").arg(code).arg(msg)),
            200, codeStr, msg);
    }
    return Result::ok();
}


void BilibiliProvider::apiGet(const QString& path, const QString& query,
                              std::function<void(const NetResponse&)> cb,
                              const QString& referer) {
    /* CookieJar 必须挂到 NetClient,否则 buvid3/登录 cookie 都不会被回存 */
    if (!m_jarInit) {
        m_net.setCookieJar(&m_jar);
        m_jarInit = true;
    }
    if (m_jar.cookieForUrl(qFromUtf8("https://www.bilibili.com")).isEmpty()
        && !m_warmTried) {
        m_warmTried = true;
        NetRequest warm;
        warm.url = qFromUtf8("https://www.bilibili.com/");
        for (const auto& h : Fingerprint::chromeWeb(
                 qFromUtf8("zh-CN,en-US")).headers)
            warm.headers.append(h);
        warm.headers.append(qMakePair(qFromUtf8("Referer"),
            qFromUtf8("https://www.bilibili.com/")));
        warm.maxAttempts = 2;
        const QString warmPx = effectiveProxy(m_proxy, mustProxy(), kMod);
        if (!warmPx.isEmpty()) warm.proxy = warmPx;
        /* 预热完成后再发真实请求(顺序化,确保 buvid3 已就绪) */
        m_net.send(warm, [this, path, query, cb, referer](const NetResponse&) {
            this->apiGet(path, query, cb, referer);
        });
        return;
    }

    NetRequest req;
    req.url = qFromUtf8("https://api.bilibili.com%1?%2").arg(path, query);
    for (const auto& h : Fingerprint::chromeWeb(
             qFromUtf8("zh-CN,en-US")).headers)
        req.headers.append(h);
    req.headers.append(qMakePair(qFromUtf8("Referer"),
        referer.isEmpty() ? qFromUtf8("https://www.bilibili.com/") : referer));
    if (!referer.isEmpty()) {
        /* Origin = scheme://authority: 空间接口校验同源。 */
        const int se = qIndexOf(referer, qFromUtf8("://"));
        const int sl = se >= 0 ? qIndexOf(referer, QChar('/'), se + 3) : -1;
        req.headers.append(qMakePair(qFromUtf8("Origin"),
            sl > 0 ? referer.left(sl) : referer));
    }
    const QString token = qMapValue(m_cred, qFromUtf8("cookie"), QVariant()).toString();
    if (!token.isEmpty()) {
        req.headers.append({ "Cookie", token });
        req.autoCookie = false;   /* 手工 Cookie 完整优先,避免被 jar 的 buvid 覆盖 */
    }
    const QString px = effectiveProxy(m_proxy, mustProxy(), kMod);
    if (!px.isEmpty()) req.proxy = px;
    DBG_P(kMod, Debug, "GET %s", qToUtf8(req.url).data());
    m_net.send(req, std::move(cb));
}

void BilibiliProvider::search(const QString& kw, int page, SearchCb cb) {
    QUrlQuery q;
    q.addQueryItem("keyword", kw);
    q.addQueryItem("page", QString::number(page));
    q.addQueryItem("page_size", "20");   // 实测:pagesize=20,numPages=50
    apiGet("/x/web-interface/search/all/v2", q.toString(),
           [this, cb, page, kw](const NetResponse& r) {
        if (!r.ok()) {
            cb(withServer(Result::fail(Err::Network, r.error.isEmpty()
                   ? qFromUtf8("http %1").arg(r.status) : r.error),
                   r.status, QString(), qbaHead(r.body, 200)),
               {}, false);
            return;
        }
        Result res;
        JRoot root;
        res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) { cb(res, {}, false); return; }
        const cJSON* data = jobj(root.p, "data");
        const QList36<VideoItem> items = bilibili::parse::searchResult(root.p);
        // 服务端给总页数(实测 numPages=50);缺失时退化为"本页满 20 条即还有"
        const long long numPages = jint(data, "numPages", 0);
        const bool hasMore = numPages > 0 ? (page < numPages)
                                          : items.size() >= 20;
        DBG_P(kMod, Debug, "search '%s' p%d -> %d items (numPages=%lld)",
              qToUtf8(kw).data(), page, items.size(), numPages);
        cb(Result::ok(), items, hasMore);
    });
}

// 固定分区表(50 项):20 主分区 + 30 个从 popular/ranking 接口采样的高频二级分区。
// tid/name 均取自接口真实配对,非手敲;key 格式 "<tid>|<tname>" 与热门派生一致。
static const char* kFixedRegions[][2] = {
    // 主分区(20)
    { "1", "动画" },    { "13", "番剧" },   { "167", "国创" },  { "3", "音乐" },
    { "129", "舞蹈" },  { "4", "游戏" },    { "36", "知识" },   { "188", "科技" },
    { "234", "运动" },  { "223", "汽车" },  { "160", "生活" },  { "211", "美食" },
    { "217", "动物圈" },{ "119", "鬼畜" },  { "155", "时尚" },  { "5", "娱乐" },
    { "181", "影视" },  { "177", "纪录片" },{ "23", "电影" },   { "11", "电视剧" },
    // 二级分区(30,接口采样)
    { "17", "单机游戏" }, { "171", "电子竞技" }, { "172", "手机游戏" },
    { "21", "日常" },     { "31", "翻唱" },       { "28", "原创音乐" },
    { "20", "宅舞" },     { "201", "科学科普" },  { "95", "数码" },
    { "164", "健身" },    { "76", "美食制作" },   { "218", "喵星人" },
    { "219", "汪星人" },  { "22", "鬼畜调教" },   { "26", "音MAD" },
    { "157", "美妆护肤" },{ "241", "娱乐杂谈" },  { "182", "影视杂谈" },
    { "183", "影视剪辑" },{ "145", "欧美电影" },  { "147", "国产电影" },
    { "185", "国产剧" },  { "24", "MAD·AMV" },    { "130", "音乐综合" },
    { "178", "科学·探索·自然" }, { "162", "绘画" }, { "138", "搞笑" },
    { "212", "美食侦探" },{ "198", "街舞" },      { "173", "桌游棋牌" },
};

// ── 分类:固定表 + popular 热门派生合并(热门在前,显示热度) ─────────
// 缓存 30min(分区变化极慢;失败不缓存,下次重试)
static QList36<CategoryItem> g_regions;
static long long g_regionsAt = 0;
static const int kRegionsTtlSec = 30 * 60;

void BilibiliProvider::categories(
    std::function<void(const Result&, const QList36<CategoryItem>&)> cb) {
    const long long now = (long long)::time(0);
    if (!g_regions.isEmpty() && now - g_regionsAt < kRegionsTtlSec) {
        DBG_P(kMod, Debug, "categories: cache hit (%d)", g_regions.size());
        cb(Result::ok(), g_regions);
        return;
    }
    QUrlQuery q;
    q.addQueryItem("pn", "1");
    q.addQueryItem("ps", "20");
    DBG_P(kMod, Info, "categories: GET popular (derive regions)");
    apiGet("/x/web-interface/popular", q.toString(),
           [this, cb](const NetResponse& r) {
        if (!r.ok()) {
            DBG_P(kMod, Warn, "categories: popular http=%d err=%s", r.status,
                  qToUtf8(r.error).data());
            cb(withServer(Result::fail(Err::Network, r.error.isEmpty()
                   ? qFromUtf8("http %1").arg(r.status) : r.error),
                   r.status, QString(), qbaHead(r.body, 200)), {});
            return;
        }
        JRoot root;
        const Result res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) {
            DBG_P(kMod, Warn, "categories: checkApi code=%d %s",
                  (int)res.code, qToUtf8(res.message).data());
            cb(res, {});
            return;
        }
        const QList36<CategoryItem> hot = bilibili::parse::popularRegions(root.p);
        DBG_P(kMod, Info, "categories: %d hot regions from popular", hot.size());

        // 热门在前(已带热度),固定表补齐未出现的分区(热度 0),按 key 去重
        QList36<CategoryItem> regs;
        QStringList seen;
        for (int i = 0; i < hot.size(); ++i) {
            regs.append(hot[i]);
            seen.append(hot[i].key);
        }
        for (int i = 0;
             i < (int)(sizeof(kFixedRegions) / sizeof(kFixedRegions[0])); ++i) {
            const QString key = qFromUtf8(kFixedRegions[i][0])
                                + qFromUtf8("|")
                                + qFromUtf8(kFixedRegions[i][1]);
            if (seen.contains(key)) {
                continue;
            }
            regs.append(CategoryItem(key, qFromUtf8(kFixedRegions[i][1])
                                          + qFromUtf8(" · 0")));
            seen.append(key);
        }
        /* 顺序固定:个人动态 → 首页推荐 → 全站热门 → 分区 */
        regs.prepend(CategoryItem(QString(), qFromUtf8("全站热门")));
        regs.prepend(CategoryItem(qFromUtf8(kCatRcmd), qFromUtf8("首页推荐")));
        regs.prepend(CategoryItem(qFromUtf8(kCatDynamic), qFromUtf8("个人动态")));
        g_regions = regs;
        g_regionsAt = (long long)::time(0);
        cb(Result::ok(), regs);
    });
}

void BilibiliProvider::categoryFeed(const QString& key, int page, SearchCb cb) {
    if (key == qFromUtf8(kCatDynamic)) {
        const QString cookie =
            qMapValue(m_cred, qFromUtf8("cookie"), QVariant()).toString();
        if (qTrim(cookie).isEmpty()) {
            cb(Result::fail(Err::NeedAuth,
                            qFromUtf8("个人动态需要登录后查看")), {}, false);
            return;
        }
        dynamicFeed(page, std::move(cb));
        return;
    }
    if (key == qFromUtf8(kCatRcmd)) {
        recommendFeed(page, std::move(cb));
        return;
    }
    if (key.isEmpty()) {   // 全站热门
        DBG_P(kMod, Debug, "categoryFeed: 全站热门 -> homeFeed p%d", page);
        homeFeed(page, cb);
        return;
    }
    if (page < 1) page = 1;
    /* key = "<tid>|<tname>"(categories() 产出,UI 不解释)。
     * 二级分区 tid 在 newlist 常为空 → 用分区名走站内搜索兜底(可翻页)。 */
    QString rid = key, tname;
    const int bar = qIndexOf(key, qFromUtf8("|"));
    if (bar >= 0) { rid = key.left(bar); tname = key.mid(bar + 1); }
    const bool hasRid = rid.toLongLong() > 0;

    if (!hasRid) {
        if (tname.isEmpty()) {
            DBG_P(kMod, Warn, "categoryFeed: 非法 key='%s'", qToUtf8(key).data());
            cb(Result::fail(Err::Unsupported,
               qFromUtf8("bilibili: 分类 key 无效")), {}, false);
            return;
        }
        DBG_P(kMod, Info, "categoryFeed: '%s' 无 rid → 搜索兜底 p%d",
              qToUtf8(tname).data(), page);
        search(tname, page, cb);
        return;
    }

    QUrlQuery q;
    q.addQueryItem("rid", rid);
    q.addQueryItem("pn", QString::number(page));
    q.addQueryItem("ps", "20");
    DBG_P(kMod, Info, "categoryFeed: rid=%s p%d", qToUtf8(rid).data(), page);
    apiGet("/x/web-interface/newlist", q.toString(),
           [this, cb, rid, tname, key, page](const NetResponse& r) {
        if (!r.ok()) {
            DBG_P(kMod, Warn, "categoryFeed rid=%s p%d http=%d err=%s",
                  qToUtf8(rid).data(), page, r.status, qToUtf8(r.error).data());
            cb(withServer(Result::fail(Err::Network, r.error.isEmpty()
                   ? qFromUtf8("http %1").arg(r.status) : r.error),
                   r.status, QString(), qbaHead(r.body, 200)),
               {}, false);
            return;
        }
        JRoot root;
        const Result res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) {
            DBG_P(kMod, Warn, "categoryFeed rid=%s p%d code=%d",
                  qToUtf8(rid).data(), page, (int)res.code);
            cb(res, {}, false);
            return;
        }
        bool hasMore = false;
        const QList36<VideoItem> items =
            bilibili::parse::newlist(root.p, page, &hasMore);
        DBG_P(kMod, Debug, "categoryFeed rid=%s p%d -> %d items (hasMore=%d)",
              qToUtf8(rid).data(), page, items.size(), int(hasMore));
        if (items.isEmpty() && !tname.isEmpty()) {
            DBG_P(kMod, Warn,
                  "categoryFeed rid=%s p%d empty → '%s' 搜索兜底(key=%s)",
                  qToUtf8(rid).data(), page, qToUtf8(tname).data(), qToUtf8(key).data());
            search(tname, page, cb);
            return;
        }
        if (items.isEmpty())
            DBG_P(kMod, Warn, "categoryFeed rid=%s p%d empty (无内容/rid 失效)",
                  qToUtf8(rid).data(), page);
        cb(Result::ok(), items, hasMore);
    });
}

// ── homeFeed(热门榜,游客口)─────────────────────────────────────────
// GET /x/web-interface/popular?pn=&ps=20 → data.list[] + data.no_more
void BilibiliProvider::homeFeed(int page, SearchCb cb) {
    if (page < 1) page = 1;
    QUrlQuery q;
    q.addQueryItem("pn", QString::number(page));
    q.addQueryItem("ps", "20");
    apiGet("/x/web-interface/popular", q.toString(),
           [this, cb, page](const NetResponse& r) {
        if (!r.ok()) {
            cb(withServer(Result::fail(Err::Network, r.error.isEmpty()
                   ? qFromUtf8("http %1").arg(r.status) : r.error),
                   r.status, QString(), qbaHead(r.body, 200)),
               {}, false);
            return;
        }
        JRoot root;
        const Result res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) { cb(res, {}, false); return; }
        bool hasMore = false;
        const QList36<VideoItem> items = bilibili::parse::popular(root.p, &hasMore);
        DBG_P(kMod, Debug, "homeFeed p%d -> %d items (hasMore=%d)",
              page, items.size(), int(hasMore));
        cb(Result::ok(), items, hasMore);
    });
}

/* 首页推荐:游客可用(实测 code=0),不强制 WBI;失败按网络错误上报。
 * 换一换 = fresh_idx 递增;同一 fresh_idx 永远返回同一批。 */
void BilibiliProvider::recommendFeed(int page, SearchCb cb) {
    if (page < 1) page = 1;
    int fresh = 0;
    if (page <= 1) {
        if (!m_rcmdSeeded) {
            m_rcmdSeeded = true;
            /* 进程级随机起点:同一 fresh_idx 永远同一批,
             * 固定从 1 开始会导致短时间重启看到相同列表 */
            unsigned seed = (unsigned)::time(0)
                          ^ (unsigned)(size_t)this;
            m_rcmdFresh = (int)(seed % 10000) + 1;
        } else {
            ++m_rcmdFresh;          // 刷新/再点入口 = 换一换
        }
        if (m_rcmdFresh < 1) m_rcmdFresh = 1;
        fresh = m_rcmdFresh;
    } else {
        fresh = m_rcmdFresh + page - 1;
        if (fresh > m_rcmdFresh) m_rcmdFresh = fresh;  // 翻页也推进批次
    }
    QUrlQuery q;
    q.addQueryItem("fresh_type", "4");
    q.addQueryItem("ps", "20");
    q.addQueryItem("fresh_idx", QString::number(fresh));
    q.addQueryItem("fresh_idx_1h", QString::number(fresh));
    q.addQueryItem("brush", QString::number(fresh));
    q.addQueryItem("fetch_row", "16");
    q.addQueryItem("y_num", "4");
    q.addQueryItem("web_location", "1430650");
    q.addQueryItem("homepage_ver", "1");
    apiGet("/x/web-interface/wbi/index/top/feed/rcmd", q.toString(),
           [this, cb, page, fresh](const NetResponse& r) {
        if (!r.ok()) {
            cb(withServer(Result::fail(Err::Network, r.error.isEmpty()
                   ? qFromUtf8("http %1").arg(r.status) : r.error),
                   r.status, QString(), qbaHead(r.body, 200)),
               {}, false);
            return;
        }
        JRoot root;
        const Result res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) { cb(res, {}, false); return; }
        bool hasMore = false;
        const QList36<VideoItem> items =
            bilibili::parse::homeRecommend(root.p, &hasMore);
        DBG_P(kMod, Debug, "rcmd fresh=%d p%d -> %d items (first=%s)",
              fresh, page, items.size(),
              items.isEmpty() ? "" : qToUtf8(items[0].id).data());
        cb(Result::ok(), items, hasMore);
    });
}

/* 个人动态:必须 SESSDATA;page→offset 游标缓存 */
void BilibiliProvider::dynamicFeed(int page, SearchCb cb) {
    if (page < 1) page = 1;
    QString offset;
    if (page > 1) {
        const int idx = page - 2;
        if (idx < 0 || idx >= m_dynOffsets.size()) {
            cb(Result::ok(), {}, false);   // 已到末尾
            return;
        }
        offset = m_dynOffsets[idx];
        if (offset.isEmpty()) { cb(Result::ok(), {}, false); return; }
    }
    QUrlQuery q;
    q.addQueryItem("type", "video");
    q.addQueryItem("page", QString::number(page));
    q.addQueryItem("offset", offset);
    q.addQueryItem("timezone_offset", "-480");
    q.addQueryItem("features", "itemOpusStyle");
    apiGet("/x/polymer/web-dynamic/v1/feed/all", q.toString(),
           [this, cb, page](const NetResponse& r) {
        if (!r.ok()) {
            cb(withServer(Result::fail(Err::Network, r.error.isEmpty()
                   ? qFromUtf8("http %1").arg(r.status) : r.error),
                   r.status, QString(), qbaHead(r.body, 200)),
               {}, false);
            return;
        }
        JRoot root;
        const Result res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) { cb(res, {}, false); return; }
        QString nextOffset;
        bool hasMore = false;
        const QList36<VideoItem> items =
            bilibili::parse::dynamicVideoFeed(root.p, &nextOffset, &hasMore);
        if (page == 1) m_dynOffsets.clear();
        if (!nextOffset.isEmpty()) m_dynOffsets.append(nextOffset);
        DBG_P(kMod, Debug, "dynamic p%d -> %d video items (more=%d)",
              page, items.size(), int(hasMore));
        cb(Result::ok(), items, hasMore);
    });
}

void BilibiliProvider::verifyAuth(
        std::function<void(const Result&, const QString&)> cb) {
    const QString cookie =
        qMapValue(m_cred, qFromUtf8("cookie"), QVariant()).toString();
    if (qTrim(cookie).isEmpty()) {
        cb(Result::fail(Err::NeedAuth, qFromUtf8("未设置 Cookie")), QString());
        return;
    }
    apiGet("/x/web-interface/nav", QString(),
           [this, cb](const NetResponse& r) {
        if (!r.ok()) {
            cb(withServer(Result::fail(Err::Network, qFromUtf8("http %1")
                   .arg(r.status)), r.status, QString(),
                   qbaHead(r.body, 200)), QString());
            return;
        }
        JRoot root;
        const Result res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) { cb(res, QString()); return; }
        const cJSON* data = jobj(root.p, "data");
        if (!jbool(data, "isLogin")) {
            cb(Result::fail(Err::AuthExpired,
                            qFromUtf8("登录已过期，请更新 Cookie")), QString());
            return;
        }
        cb(Result::ok(), jstr(data, "uname"));
    });
}

void BilibiliProvider::detail(const QString& id, DetailCb cb) {
    QUrlQuery q;
    q.addQueryItem("bvid", id);
    apiGet("/x/web-interface/view", q.toString(),
           [this, cb, id](const NetResponse& r) {
        if (!r.ok()) { cb(Result::fail(Err::Network, r.error), {}, {}); return; }
        JRoot root;
        const Result res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) { cb(res, {}, {}); return; }
        VideoItem vi;
        QList36<VideoItem> parts;
        const Result dres = bilibili::parse::detailFromView(root.p, &vi, &parts);
        if (dres.code != Err::Ok) { cb(dres, {}, {}); return; }
        if (!parts.isEmpty()) { cb(Result::ok(), vi, parts); return; }

        // pages 缺失(部分老稿件/接口裁剪)→ 用 pagelist 兜底
        QUrlQuery q2;
        q2.addQueryItem("bvid", vi.id);
        apiGet("/x/player/pagelist", q2.toString(),
               [this, cb, vi](const NetResponse& r2) {
            if (!r2.ok()) {
                cb(withServer(Result::fail(Err::Network, r2.error), r2.status,
                              QString(), qbaHead(r2.body, 200)),
                   vi, {});
                return;
            }
            JRoot root2;
            const Result res2 = checkApi(r2.body, root2, credContext(m_cred));
            QList36<VideoItem> parts2;
            if (res2.code == Err::Ok)
                parts2 = bilibili::parse::pageList(root2.p, vi.id);
            if (parts2.isEmpty()) parts2.append(vi);   // 单 P:主项即唯一分集
            cb(Result::ok(), vi, parts2);
        });
    });
}

// 清晰度 → qn(html5 平台实测只支持 16=360P / 64=720P:
// 请求 32 会回 16,请求 80/112 会回 64)。
// 160/240/480 等低档 html5 无对应 qn → 就近取 16(360P)并标 degraded。
static int qnForQuality(const QString& quality, bool* recognized) {
    *recognized = true;
    const int h = quality::heightOf(quality);
    if (h == 0) return 64;          // 空/auto/best
    if (h < 0) { *recognized = false; return 64; }
    if (h <= 360) return 16;        // 160/240/360 → 360(html5 最低)
    if (h <= 540) return 32;        // 480/540 → 服务端回 360
    if (h <= 720) return 64;
    return 80;                      // >720 → 服务端回 720(html5 上限)
}

// 服务端实际档位(quality 字段)→ 展示口径
static QString labelForQn(long long qn) {
    return qn >= 64 ? qFromUtf8("720P") : qFromUtf8("360P");
}

// B站评论:oid 需 aid(数字),先 view 换 aid 再拉 reply;cursor=下一页 pn,空=无更多
void BilibiliProvider::comments(const QString& id, const QString& cursor,
                                CommentsCb cb) {
    QUrlQuery qv;
    qv.addQueryItem("bvid", id);
    apiGet("/x/web-interface/view", qv.toString(),
           [this, cb, cursor](const NetResponse& r) {
        if (!r.ok()) { cb(Result::fail(Err::Network, r.error), {}, QString()); return; }
        JRoot root;
        Result res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) { cb(res, {}, QString()); return; }
        const long long aid = jint(jobj(root.p, "data"), "aid");
        if (aid <= 0) {
            cb(Result::fail(Err::Parse, qFromUtf8("bilibili: no aid for comments")),
               {}, QString());
            return;
        }
        const int pn = cursor.isEmpty() ? 1 : cursor.toInt();
        if (pn < 1) { cb(Result::fail(Err::Parse, qFromUtf8("bilibili: bad cursor")),
                         {}, QString()); return; }
        QUrlQuery qc;
        qc.addQueryItem("type", "1");
        qc.addQueryItem("oid", QString::number(aid));
        qc.addQueryItem("sort", "1");
        qc.addQueryItem("ps", "20");
        qc.addQueryItem("pn", QString::number(pn));
        qc.addQueryItem("nohot", "1");
        apiGet("/x/v2/reply", qc.toString(),
               [cb, pn](const NetResponse& r2) {
            if (!r2.ok()) { cb(Result::fail(Err::Network, r2.error), {}, QString()); return; }
            JRoot root2;
            Result res2 = checkApi(r2.body, root2, credContext(QVariantMap()));
            if (res2.code != Err::Ok) { cb(res2, {}, QString()); return; }
            QList36<CommentItem> items = bilibili::parse::parseComments(root2.p);
            const cJSON* page = jobj(jobj(root2.p, "data"), "page");
            const int count = (int)jint(page, "count", 0);
            const int size  = (int)jint(page, "size", 20);
            // 游客接口 page.count 可能是全站总数且只回 3 条:仅当确有余量才给游标
            const QString next = (size > 0 && pn * size < count)
                                 ? QString::number(pn + 1) : QString();
            cb(Result::ok(), items, next);
        });
    });
}

void BilibiliProvider::resolve(const QString& id, ResolveCb cb) {
    resolveQuality(id, QString(), std::move(cb));
}

void BilibiliProvider::resolveQuality(const QString& id, const QString& quality,
                                      ResolveCb cb) {
    // id 形如 "BV1xx411c7mD@cid123"(detail 出的分集)或纯 bvid(单P)
    QString bvid = id, cid;
    const int at = qIndexOf(id, qFromUtf8("."));
    if (at > 0) { bvid = id.left(at); cid = id.mid(at + 1); }

    bool recognized = true;
    const int qn = qnForQuality(quality, &recognized);
    if (!recognized) {
        cb(Result::fail(Err::Unsupported,
           qFromUtf8("bilibili: 未知清晰度 '%1'(支持 360p/480p/720p)").arg(quality)),
           {});
        return;
    }

    // 直链缓存:CDN URL 约 2h 过期;命中直接返回,过期自动重解析
    const QString ckey = qFromUtf8("bilibili|%1|%2").arg(id, quality);
    {
        PlayResult cached;
        if (m_cache.get(ckey, &cached)) {
            DBG_P(kMod, Debug, "resolve cache hit %s", qToUtf8(id).data());
            cb(Result::ok(), cached);
            return;
        }
    }

    auto playUrl = [this, cb, quality, qn, ckey](const QString& bvid2,
                                           const QString& cid2) {
        QUrlQuery q;
        q.addQueryItem("bvid", bvid2);
        q.addQueryItem("cid", cid2);
        q.addQueryItem("qn", QString::number(qn));
        q.addQueryItem("platform", "html5");
        apiGet("/x/player/playurl", q.toString(),
               [this, cb, bvid2, cid2, qn, quality, ckey](const NetResponse& r) {
            if (!r.ok()) {
                cb(withServer(Result::fail(Err::Network, r.error), r.status,
                              QString(), qbaHead(r.body, 200)), {});
                return;
            }
            JRoot root;
            const Result res = checkApi(r.body, root, credContext(m_cred));
            if (res.code != Err::Ok) { cb(res, {}); return; }
            const cJSON* data = jobj(root.p, "data");
            PlayResult pr;
            QString actual;
            const QString kUA =
                Fingerprint::chromeWeb(qFromUtf8("zh-CN,en-US"))
                    .headers[0].second;
            cJSON* durl = jarr(data, "durl");
            if (durl && jsize(durl) > 0) {
                actual = labelForQn(jint(data, "quality", 0));
                for (int i = 0; i < jsize(durl); ++i) {
                    const cJSON* dv = jat(durl, i);
                    Stream s;
                    s.url = jstr(dv, "url");
                    s.quality = actual;
                    s.kind = qFromUtf8("mp4");
                    s.extra.insert(qFromUtf8("referer"),
                                   qFromUtf8("https://www.bilibili.com/"));
                    s.extra.insert(qFromUtf8("userAgent"), kUA);
                    if (!quality.isEmpty()) {
                        s.extra.insert(qFromUtf8("requestedQuality"), quality);
                        // 请求档与服务端实际档不一致(含"给高了")→ 标降级
                        const int want = quality::heightOf(quality);
                        const int got = quality::heightOf(actual);
                        if (want > 0 && got > 0 && want != got) {
                            s.extra.insert(qFromUtf8("degraded"), true);
                            s.extra.insert(qFromUtf8("actualQuality"), actual);
                        }
                    }
                    pr.streams.append(s);
                }
            }
            /* 追加 DASH 纯音频流: 仅音频播放/下载按 audioOnly 标记选择,
             * 不再回退合流 mp4(那样仍会下载视频数据). */
            QUrlQuery dq;
            dq.addQueryItem("bvid", bvid2);
            dq.addQueryItem("cid", cid2);
            dq.addQueryItem("qn", QString::number(qn));
            dq.addQueryItem("fnval", "16");
            dq.addQueryItem("fnver", "0");
            dq.addQueryItem("fourk", "1");
            apiGet("/x/player/playurl", dq.toString(),
                   [this, cb, ckey, pr, actual, quality, kUA](const NetResponse& r2) {
                PlayResult out = pr;
                if (r2.ok()) {
                    JRoot droot;
                    if (checkApi(r2.body, droot, credContext(m_cred)).code
                        == Err::Ok) {
                        const cJSON* ddata = jobj(droot.p, "data");
                        const cJSON* dash = jobj(ddata, "dash");
                        cJSON* arr = dash ? jarr(dash, "audio") : 0;
                        int best = -1;
                        int bestBw = -1;
                        for (int i = 0; arr && i < jsize(arr); ++i) {
                            const int bw = jint(jat(arr, i), "bandwidth", 0);
                            if (bw > bestBw) { bestBw = bw; best = i; }
                        }
                        if (best >= 0) {
                            const cJSON* a = jat(arr, best);
                            Stream sa;
                            sa.url = jstr(a, "baseUrl");
                            if (sa.url.isEmpty()) sa.url = jstr(a, "base_url");
                            sa.quality = actual;
                            sa.kind = qFromUtf8("audio");
                            sa.extra.insert(qFromUtf8("audioOnly"), true);
                            sa.extra.insert(qFromUtf8("referer"),
                                            qFromUtf8("https://www.bilibili.com/"));
                            sa.extra.insert(qFromUtf8("userAgent"), kUA);
                            if (!quality.isEmpty())
                                sa.extra.insert(qFromUtf8("requestedQuality"), quality);
                            if (!sa.url.isEmpty()) out.streams.append(sa);
                        }
                    }
                }
                if (out.streams.isEmpty()) {
                    cb(Result::fail(Err::NeedAuth,
                       qFromUtf8("bilibili: no guest streams (dash only)")), {});
                    return;
                }
                m_cache.put(ckey, out, streamcache::ttlFromUrl(
                    out.streams.first().url, 90 * 60 * 1000));
                cb(Result::ok(), out);
            });
        });
    };

    if (cid.isEmpty()) {
        detail(bvid, [cb, playUrl](Result res, const VideoItem&,
                                   const QList36<VideoItem>& parts) {
            if (res.code != Err::Ok || parts.isEmpty()) {
                cb(res, {}); return;
            }
            // 分P 的 part.id 是 "bvid.cid" 复合形式,这里必须取 extra.cid
            QString cid = qMapValue(parts.first().extra, qFromUtf8("cid"),
                                    QVariant()).toString();
            if (cid.isEmpty()) cid = parts.first().id;
            playUrl(qMapValue(parts.first().extra, qFromUtf8("bvid"),
                              QVariant()).toString(), cid);
        });
        return;
    }
    playUrl(bvid, cid);
}

// ── WBI 签名(用户空间接口必需) ──────────────────────────────
// 算法: nav → wbi_img.img_url/sub_url 取文件名 → 按固定表重排得 mixinKey;
// 参数按 key 排序、值过滤 !'()* → urlencode → 拼 wts → md5(query+mixinKey)=w_rid.
static const int kWbiMixinKeyTab[] = {
    46,47,18,2,53,8,23,32,15,50,10,31,58,3,45,35,27,43,5,49,33,9,42,19,29,28,
    14,39,12,38,41,13,37,48,7,16,24,55,40,61,26,17,0,1,60,51,30,4,22,25,54,21,
    56,59,6,63,57,62,11,36,20,34,44,52};

static QString wbiFileKey(const QString& url) {
    const int slash = qLastIndexOf(url, qFromUtf8("/"));
    const int dot = qLastIndexOf(url, qFromUtf8("."));
    if (slash < 0 || dot <= slash) return QString();
    return url.mid(slash + 1, dot - slash - 1);
}

static QString wbiPercentEncode(const QString& s) {
    static const char* hex = "0123456789ABCDEF";
    const QByteArray u = qToUtf8(s);
    const int un = utf8Len(u);
    QString out;
    for (int i = 0; i < un; ++i) {
        const unsigned char c = (unsigned char)u[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            out += QChar(c);
        else {
            out += QChar('%');
            out += QChar(hex[c >> 4]);
            out += QChar(hex[c & 15]);
        }
    }
    return out;
}

static QString md5Hex(const QByteArray& data) {
    MD5_CTX ctx;
    MD5_Init(&ctx);
    MD5_Update(&ctx, (const uint8_t*)data.data(), (size_t)data.size());
    uint8_t digest[16];
    MD5_Final(digest, &ctx);
    static const char* hex = "0123456789abcdef";
    char buf[33];
    for (int i = 0; i < 16; ++i) {
        buf[i * 2] = hex[digest[i] >> 4];
        buf[i * 2 + 1] = hex[digest[i] & 15];
    }
    buf[32] = 0;
    return qFromUtf8(buf, 32);
}

static QString wbiSign(std::vector<std::pair<QString, QString> > params,
                       const QString& mixinKey) {
    params.push_back(std::make_pair(qFromUtf8("wts"),
                                    QString::number((qint64)::time(0))));
    std::sort(params.begin(), params.end());
    QString query;
    for (size_t i = 0; i < params.size(); ++i) {
        QString v = params[i].second;
        v.replace(QChar('!'), QChar()).replace(QChar('\''), QChar())
         .replace(QChar('('), QChar()).replace(QChar(')'), QChar())
         .replace(QChar('*'), QChar());
        if (i > 0) query += QChar('&');
        query += wbiPercentEncode(params[i].first) + QChar('=')
                 + wbiPercentEncode(v);
    }
    const QByteArray raw = qToUtf8(query + mixinKey);
    return query + qFromUtf8("&w_rid=")
           + md5Hex(qbaFromData(raw.data(), utf8Len(raw)));
}

void BilibiliProvider::ensureWbi(std::function<void()> done) {
    if (!m_wbiMixinKey.isEmpty()) { done(); return; }
    apiGet(qFromUtf8("/x/web-interface/nav"), QString(),
           [this, done](const NetResponse& r) {
        JRoot root(r.body);
        if (root.ok()) {
            const cJSON* data = jobj(root.p, "data");
            const cJSON* wi = jobj(data, "wbi_img");
            const QString raw = wbiFileKey(jstr(wi, "img_url"))
                                + wbiFileKey(jstr(wi, "sub_url"));
            QString mix;
            for (int i = 0; i < 32 && i < raw.length(); ++i)
                mix += raw.at(kWbiMixinKeyTab[i]);
            if (mix.length() == 32) m_wbiMixinKey = mix;
        }
        done();
    });
}

// ── 作者信息: 名片(card)接口, 游客可用 ────────────────────────
// 实测字段: card.{name,face,sign,fans,attention}
void BilibiliProvider::userInfo(const QString& uid, UserInfoCb cb) {
    QUrlQuery q;
    q.addQueryItem(qFromUtf8("mid"), uid);
    apiGet(qFromUtf8("/x/web-interface/card"), q.toString(),
           [this, cb, uid](const NetResponse& r) {
        if (!r.ok()) {
            cb(Result::fail(Err::Network, r.error), UserInfo());
            return;
        }
        JRoot root;
        const Result res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) { cb(res, UserInfo()); return; }
        const cJSON* card = jobj(jobj(root.p, "data"), "card");
        UserInfo ui;
        ui.uid = uid;
        ui.name = jstr(card, "name");
        ui.avatar = jstr(card, "face");
        ui.sign = jstr(card, "sign");
        ui.followers = jint(card, "fans");
        ui.following = jint(card, "attention");
        cb(Result::ok(), ui);
    });
}

// "mm:ss" → ms(arc/search 的 length 字段)
static qint64 biliLengthMs(const QString& s) {
    const QStringList parts = qStrSplit(s, qFromUtf8(":"), true);
    qint64 v = 0;
    for (int i = 0; i < parts.size(); ++i) v = v * 60 + parts[i].toInt();
    return v * 1000;
}

// ── 作者投稿: WBI 签名空间接口(风控重点, 失败显式 Err) ────────
void BilibiliProvider::userVideos(const QString& uid, int page, SearchCb cb) {
    ensureWbi([this, uid, page, cb]() {
        if (m_wbiMixinKey.isEmpty()) {
            cb(Result::fail(Err::Network,
               qFromUtf8("bilibili: WBI key 获取失败")), {}, false);
            return;
        }
        requestUserVideos(uid, page, cb, 1);
    });
}

/* 空间投稿即使签名正确也常回 -352(风控)/-799(频率): 每次重试都重新签名。 */
void BilibiliProvider::requestUserVideos(const QString& uid, int page,
                                         SearchCb cb, int attempt) {
    std::vector<std::pair<QString, QString> > ps;
    ps.push_back(std::make_pair(qFromUtf8("mid"), uid));
    ps.push_back(std::make_pair(qFromUtf8("pn"),
                                QString::number(page < 1 ? 1 : page)));
    ps.push_back(std::make_pair(qFromUtf8("ps"), QString::number(20)));
    ps.push_back(std::make_pair(qFromUtf8("order"), qFromUtf8("pubdate")));
    ps.push_back(std::make_pair(qFromUtf8("tid"), QString::number(0)));
    /* 风控参数: 缺 dm_img_* 必回 -352; 带上也只是降低概率。 */
    ps.push_back(std::make_pair(qFromUtf8("platform"), qFromUtf8("web")));
    ps.push_back(std::make_pair(qFromUtf8("web_location"), QString::number(1550101)));
    ps.push_back(std::make_pair(qFromUtf8("order_avoided"), qFromUtf8("true")));
    ps.push_back(std::make_pair(qFromUtf8("dm_img_list"), qFromUtf8("[]")));
    ps.push_back(std::make_pair(qFromUtf8("dm_img_str"), qFromUtf8("V2ViR0wgMS")));
    ps.push_back(std::make_pair(qFromUtf8("dm_cover_img_str"),
                                qFromUtf8("SW50ZWwoUikgSEQgR3JhcGhpY3NJbnRlbA")));
    const QString qs = wbiSign(ps, m_wbiMixinKey);
    const QString spaceRef = qFromUtf8("https://space.bilibili.com/") + uid;
    apiGet(qFromUtf8("/x/space/wbi/arc/search"), qs,
           [this, cb, uid, page, attempt, spaceRef](const NetResponse& r) {
        if (!r.ok()) {
            cb(Result::fail(Err::Network, r.error), {}, false);
            return;
        }
        JRoot root;
        const Result res = checkApi(r.body, root, credContext(m_cred));
        if (res.code != Err::Ok) {
            const int code = root.p ? (int)jint(root.p, "code", 0) : 0;
            if ((code == -352 || code == -799) && attempt < 3) {
                requestUserVideos(uid, page, cb, attempt + 1);
                return;
            }
            cb(res, {}, false);
            return;
        }
        const cJSON* data = jobj(root.p, "data");
        cJSON* vlist = jarr(jobj(data, "list"), "vlist");
        QList36<VideoItem> items;
        for (int i = 0; i < jsize(vlist); ++i) {
            const cJSON* v = jat(vlist, i);
            VideoItem vi;
            vi.id = jstr(v, "bvid");
            if (vi.id.isEmpty()) continue;
            vi.title = jstr(v, "title");
            vi.author = jstr(v, "author");
            vi.uid = uid;
            vi.cover = jstr(v, "pic");
            vi.publishMs = jint(v, "created") * 1000;
            vi.durationMs = biliLengthMs(jstr(v, "length"));
            vi.stats.viewCount = jint(v, "play");
            vi.stats.replyCount = jint(v, "comment");
            vi.webUrl = qFromUtf8("https://www.bilibili.com/video/") + vi.id;
            items.append(vi);
        }
        const int count = jint(jobj(data, "page"), "count");
        cb(Result::ok(), items, page * 20 < count);
    }, spaceRef);
}
} // namespace qxv
