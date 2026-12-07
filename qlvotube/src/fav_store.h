#pragma once
#include "qlcompat34.h"
#include <qstring.h>
#include <vector>

// 本地收藏(~/.config/qlvotube/favorites.json)
// 按 provider + id 去重；用于“我的收藏”列表展示与播放。
struct FavVideo {
    QString provider;   // "local" 或站点 provider id
    QString id;
    QString title;
    QString author;
    QString cover;
    qint64 durationMs;
    QString webUrl;
    FavVideo() : durationMs(0) {}
};

namespace fav_store {

QString keyOf(const QString& provider, const QString& id);
bool load(std::vector<FavVideo>* out);
bool save(const std::vector<FavVideo>& items);
bool contains(const QString& provider, const QString& id);
bool addOrUpdate(const FavVideo& item);
bool remove(const QString& provider, const QString& id);

} // namespace fav_store
