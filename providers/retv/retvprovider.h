#pragma once
#include "common/provider.h"
#include "common/netclient.h"
#include "common/cookiejar.h"
#include <qstringlist.h>
#include <functional>
#include <vector>

struct cJSON;

namespace qxv {

// retv 美剧(LibreTV Next.js 站点 http://10.0.0.97:3000):
//   - app 只配置密码:POST /api/auth {"password":...} → ltv_session
//   - 数据源:GET /api/status → defaultSources(不落本地)
//   - 列表:GET /api/hot-list?id=<榜单>(不读数据源)
//   - 搜索:POST /api/search {wd,sources}(sources 来自 /api/status)
//   - 详情:GET /api/detail?id=&source=
//   - 播放:episodes[] 直链;榜单卡片是豆瓣元数据,点击后按标题搜索再取详情。
class RetvProvider : public VideoProvider {
public:
    RetvProvider();
    ~RetvProvider() override = default;

    QString id() const override { return qFromUtf8("retv"); }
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

    void setProxy(const ProxyConfig& p) override { m_proxy = p; }
    void setCredentials(const QVariantMap& c) override;
    void cancel() override;

private:
    struct Source {
        QString key, name, url, detail;
    };

    void ensureReady(std::function<void(const Result&)> cb);
    void fetchStatus(bool afterLogin);
    void postAuth();
    void finishReady();
    void failWaiters(const Result& r);
    void ensureSources(std::function<void(const Result&)> cb);
    void startSourceTests();
    void finishSourceTests();

    void requestJson(const QString& pathAndQuery, NetClient::Callback cb);
    void postJson(const QString& path, const QByteArray& body,
                  NetClient::Callback cb);
    void searchOnce(const QString& kw, SearchCb cb);
    void doSearch(const QString& kw, SearchCb cb);
    void fetchDetail(const QString& sourceUrl, const QString& vodId,
                     std::function<void(const Result&, const VideoItem&,
                                        const QStringList&)> cb);
    void playDetail(const QString& sourceUrl, const QString& vodId,
                    int ep, ResolveCb cb);

    ProxyConfig m_proxy;
    NetClient m_net;
    CookieJar m_jar;
    QString m_password;
    bool m_ready;
    bool m_authing;
    std::vector<std::function<void(const Result&)>> m_waiters;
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
    bool m_testAuthFailed;
};

} // namespace qxv
