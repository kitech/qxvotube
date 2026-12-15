#pragma once
#include "common/provider.h"
#include "common/netclient.h"
#include <functional>

namespace qxv {

// 烂番茄(只读元数据站点, 不支持播放): 抓公开 HTML 页面。
//   - 搜索:  /search?search={kw}            (search-page-media-row)
//   - 列表:  /browse/{key}/                (poster-tile)
//   - 分类:  从 browse 页的 /browse/ 链接派生
//   - 详情:  /{id}                        (JSON-LD: Movie/TVSeries)
//   - 评论:  详情页内嵌的 review-card-critic / review-card-audience
// 官方 API 已下线, 现仅 Fandango/Fabric 合作伙伴授权; 页面抓取无翻页。
class RottenTomatoesProvider : public VideoProvider {
public:
    RottenTomatoesProvider();
    ~RottenTomatoesProvider() override = default;

    QString id() const override { return qFromUtf8("rottentomatoes"); }
    QString lastRequestUrl() const override { return m_net.lastUrl(); }
    bool supportsSeparateAv() const override { return false; }
    bool supportsHls() const override { return false; }
    bool supportsPlayback() const override { return false; }

    void search(const QString& kw, int page, SearchCb cb) override;
    void homeFeed(int page, SearchCb cb) override;
    void categories(std::function<void(const Result&,
                                       const QList36<CategoryItem>&)>) override;
    void categoryFeed(const QString& key, int page, SearchCb cb) override;
    void detail(const QString& id, DetailCb cb) override;
    void resolve(const QString& id, ResolveCb cb) override;
    void comments(const QString& id, const QString& cursor, CommentsCb cb) override;

    void setProxy(const ProxyConfig& p) override { m_proxy = p; }
    void setCredentials(const QVariantMap&) override {}
    void cancel() override;

private:
    void get(const QString& url, NetClient::Callback cb);
    void browse(const QString& list, int page, SearchCb cb);
    void fetchPage(const QString& url, std::function<void(const Result&,
                                                          const QString&)> cb);

    ProxyConfig m_proxy;
    NetClient m_net;
    int m_gen;
    QMap<QString, QString> m_browseNext;   /* list → cnapi 下一页游标 */
};

} // namespace qxv
