#pragma once
#include "compat.h"
#include "common/provider.h"
#include "common/netclient.h"
#include "common/cookiejar.h"
#include "common/streamcache.h"

#include <qmap.h>

namespace qxv {

// YouTube:InnerTube /youtubei/v1/player(游客,免 API key/PoToken)
// 资料:yt-dlp INNERTUBE_CLIENTS、pytubefix;ANDRIOD/IOS client 校验最松
// 认证:游客可播(非年龄限制);年龄限制 → NeedAuth;地区锁 → GeoBlocked
// ★ 网络:YouTube 墙外站点(mustProxy=true)。代理来源 QXVOTUBE_PROXY(最高) > setProxy();
//   无显式代理时警告+直连——VPN 环境下系统级已代理也能连通,不硬失败。
//   (测试口径:http://127.0.0.1:10809;代理慢,验证视频只拉开头)
class YoutubeProvider : public VideoProvider {
public:
    QString id() const override { return qFromUtf8("youtube"); }
    QString lastRequestUrl() const override { return m_net.lastUrl(); }
    bool supportsSeparateAv() const override { return true; }
    bool supportsHls() const override { return true; }

    void search(const QString& kw, int page, SearchCb cb) override;
    void homeFeed(int page, SearchCb cb) override;
    void categories(std::function<void(const Result&,
                                       const QList36<CategoryItem>&)>) override;
    void categoryFeed(const QString& key, int page, SearchCb cb) override;
    void detail(const QString& id, DetailCb cb) override;
    void resolve(const QString& id, ResolveCb cb) override;
    void resolveQuality(const QString& id, const QString& quality,
                        ResolveCb cb) override;
    void subtitles(const QString& id, SubtitlesCb cb) override;
    bool supportsUserPage() const override { return true; }
    void userInfo(const QString& uid, UserInfoCb cb) override;
    void userVideos(const QString& uid, int page, SearchCb cb) override;

    void setProxy(const ProxyConfig& p) override { m_proxy = p; }
    void setCredentials(const QVariantMap& c) override { m_cred = c; }
    void cancel() override;

private:
    void webGetHtml(const QString& path,
                    std::function<void(const Result&, const QByteArray&)> cb);
    // 作者页 browse(uid 级缓存:userInfo/userVideos 只发一次请求)
    void fetchChannel(const QString& uid,
                      std::function<void(const Result&, const QByteArray&)> cb);
    // 搜索分页(ANDROID 客户端):continuation token 只能由上一页响应给出,
    // 因此必须按序翻页。key=关键词;value: page → 取该页所需 token。
    // 上限 16 个关键词(超出清空,防长跑泄漏)。
    QMap<QString, QMap<int, QString>> m_searchTokens;
    // 作者页 browse 响应缓存(uid → body):userInfo 与 userVideos 共用一次请求。
    // 上限 16 个 uid(超出清空,防长跑泄漏)。
    QMap<QString, QByteArray> m_channelCache;
    // visitorId:X-Goog-Visitor-Id 头(与 body 里 client.visitorData 同值)。
    // 实测:缺此头时 search/player 一律 backgroundPromoRenderer(空结果/需登录),
    // 有它 + Origin/Referer 即正常(WEB 游客态)。
    // 高清晰度(DASH)路径:yt-dlp 取 adaptive 直链 + ffmpeg 合流(异步)
    void resolveDash(const QString& id, const QString& quality, int wantHeight,
                     ResolveCb cb);
    // progressive 路径(itag18 360p;原逻辑)
    void resolveProgressive(const QString& id, const QString& quality,
                            ResolveCb cb);
    void innertube(const QString& endpoint, const QByteArray& body,
                   const char* ua,
                   std::function<void(const NetResponse&)> cb,
                   const QString& visitorId = QString(),
                   bool noCookie = false);
    ProxyConfig m_proxy;
    QVariantMap m_cred;
    NetClient m_net;
    CookieJar m_jar;
    bool m_jarInit = false;
    streamcache::Cache m_cache;
    // 首页预热时抓到的 visitorData(访客身份;缺失时 search/player 一律空结果/需登录)
    QString m_visitorData;
};

} // namespace qxv
