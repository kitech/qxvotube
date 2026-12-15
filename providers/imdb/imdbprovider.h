#pragma once
#include "common/provider.h"
#include "common/netclient.h"
#include <functional>

namespace qxv {

// IMDb(只读元数据站点, 不支持播放)。
// 2026 年 4 月起 IMDb 全站启用 AWS WAF 挑战(202 + x-amzn-waf-action),
// 标题页/榜单/影评页纯 HTTP 均不可达(需执行 JS 或破解挑战, 本项目不做)。
// 因此只用公开的搜索建议接口:
//   - 搜索: v3.sg.media-imdb.com/suggestion/x/{kw}.json
//   - 详情: 同一接口按 tt id 查询(片名/年份/类型/演员/海报)
//   - 分类: 关键词表(用户确认的 8 个), categoryFeed = 搜索 + 按年份倒序
//   - 列表/评论: 无可用数据源 → 明确 Unsupported
// 配置 OMDb key(env OMDB_API_KEY 或 config omdb.api_key)后详情改走 OMDb。
class ImdbProvider : public VideoProvider {
public:
    ImdbProvider();
    ~ImdbProvider() override = default;

    QString id() const override { return qFromUtf8("imdb"); }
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
    void setCredentials(const QVariantMap& c) override;
    void cancel() override;

private:
    void suggestion(const QString& query, NetClient::Callback cb);
    bool parseSuggestion(const QByteArray& body, const QString& wantId,
                         QList36<VideoItem>& out);

    ProxyConfig m_proxy;
    NetClient m_net;
    int m_gen;
    QString m_omdbKey;
};

} // namespace qxv
