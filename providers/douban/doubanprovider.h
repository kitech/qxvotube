#pragma once
#include "common/provider.h"
#include "common/netclient.h"
#include <functional>

namespace qxv {

// 豆瓣(只读元数据站点, 不支持播放):
//   - 列表:  m.douban.com/rexxar/api/v2/subject/recent_hot/movie
//   - 搜索:  m.douban.com/rexxar/api/v2/search/movie
//   - 分类:  movie.douban.com/j/search_tags + /j/search_subjects
//   - 详情:  m.douban.com/rexxar/api/v2/movie/{id}
//   - 评论:  m.douban.com/rexxar/api/v2/movie/{id}/interests
// rexxar 是豆瓣移动网页自身的 JSON 接口(免费, 无需 key, 仅需 Referer);
// 官方 api.douban.com/v2 对个人关闭, 普通网页则被 sec.douban.com 反爬拦截。
class DoubanProvider : public VideoProvider {
public:
    DoubanProvider();
    ~DoubanProvider() override = default;

    QString id() const override { return qFromUtf8("douban"); }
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
    void get(const QString& url, const QString& referer, NetClient::Callback cb);
    void hotFeed(const QString& kind, const QString& category, const QString& type,
                 int page, SearchCb cb);

    ProxyConfig m_proxy;
    NetClient m_net;
    int m_gen;
};

} // namespace qxv
