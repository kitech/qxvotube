#pragma once
#include "common/provider.h"
#include "common/netclient.h"
#include <qstringlist.h>
#include <functional>
#include <vector>
#include <map>

struct cJSON;

namespace qxv {

// MacCMS 聚合站点(直连采集 API,不依赖 retv/LibreTV):
//   - 源表:源码写死(kMacSources),不落配置/缓存
//   - 探活:GET {api}?ac=list&pg=1 (仅内存,12h TTL)
//   - 搜索:GET {api}?ac=detail&wd=&pg= (多源并发聚合,失败补位)
//   - 详情:GET {api}?ac=detail&ids=
//   - 播放:解析 vod_play_url 直连 m3u8/mp4(不走代理)
class MaccmsProvider : public VideoProvider {
public:
    MaccmsProvider();
    ~MaccmsProvider() override = default;

    QString id() const override { return qFromUtf8("maccms"); }
    QString lastRequestUrl() const override { return m_net.lastUrl(); }
    bool supportsSeparateAv() const override { return false; }
    bool supportsHls() const override { return true; }

    void search(const QString& kw, int page, SearchCb cb) override;
    void homeFeed(int page, SearchCb cb) override;
    void categories(std::function<void(const Result&,
                                       const QList36<CategoryItem>&)>) override;
    void categoryFeed(const QString& key, int page, SearchCb cb) override;
    void detail(const QString& id, DetailCb cb) override;
    void resolve(const QString& id, ResolveCb cb) override;
    void resolvePlaybackFallback(const QString& id, const QString& failedUrl,
                                 int attempt, ResolveCb cb) override;

    void setProxy(const ProxyConfig& p) override { m_proxy = p; }
    void setCredentials(const QVariantMap&) override {}
    void cancel() override;

private:
    struct Source {
        QString key, name, url;
    };
    struct SearchCtx {
        std::vector<Source> sources;
        QString kw;
        int page;
        bool recentMode;
        size_t next;
        int inFlight;
        int okCount;
        int want;
        bool done;
        int gen;
        QStringList seen;
        QList36<VideoItem> items;
        QStringList errors;
        SearchCb cb;
    };

    void ensureSources(std::function<void(const Result&)> cb);
    void startSourceTests();
    void finishSourceTests();
    void fetchJson(const QString& url, NetClient::Callback cb);
    void searchOnce(const Source& src, const QString& kw, int page,
                    std::function<void(const Result&, const QList36<VideoItem>&)> cb);
    void fetchRecentOnce(const Source& src, int page,
                         std::function<void(const Result&, const QList36<VideoItem>&)> cb);
    void doAggregate(const QString& kw, int page, bool recentMode, SearchCb cb);
    void pumpAggregate(const std::shared_ptr<SearchCtx>& ctx);
    void fetchDetail(const QString& sourceUrl, const QString& vodId,
                     std::function<void(const Result&, const VideoItem&,
                                        const QStringList&)> cb);
    void playDetail(const QString& sourceUrl, const QString& vodId,
                    int ep, ResolveCb cb);
    void playWithFallback(const QString& title, const QString& sourceUrl,
                          const QString& vodId, int ep,
                          const Result& origErr, ResolveCb cb);
    void resolveFromSources(const std::vector<Source>& sources, size_t idx,
                            const QString& title, const QString& failedSourceUrl,
                            const QString& failedUrl, int ep,
                            const Result& origErr, ResolveCb cb);
    static QString cacheKey(const QString& sourceUrl, const QString& vodId);
    void rememberTitle(const QString& sourceUrl, const QString& vodId, const QString& title);
    QString cachedTitle(const QString& sourceUrl, const QString& vodId) const;
    static QString buildApiUrl(const QString& base, const QString& query);
    static QList36<VideoItem> parseVodList(const cJSON* root,
                                           const QString& sourceName,
                                           const QString& sourceUrl);
    static bool parseEpisodes(const cJSON* vod, QStringList& eps);

    ProxyConfig m_proxy;
    NetClient m_net;
    std::vector<Source> m_sources;
    bool m_sourcesTested;
    bool m_sourcesTesting;
    qint64 m_sourcesAt;
    std::vector<Source> m_testPending;
    size_t m_testPos;
    int m_testInFlight;
    std::vector<Source> m_testPassed;
    std::vector<std::function<void(const Result&)>> m_sourceWaiters;
    QString m_firstTestError;
    int m_gen;
    std::map<QString, QString> m_titleCache;
};

} // namespace qxv
