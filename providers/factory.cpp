#include "common/provider.h"
#include "bilibili/bilibiliprovider.h"
#include "youtube/youtubeprovider.h"
#include "hongguo/hongguoprovider.h"
#include "douyin/douyinprovider.h"
#include "xiaohongshu/xiaohongshuprovider.h"
#include "netflix/netflixprovider.h"
#include "retv/retvprovider.h"
#include "maccms/maccmsprovider.h"
#include "imdb/imdbprovider.h"
#include "rottentomatoes/rottentomatoesprovider.h"
#include "douban/doubanprovider.h"

namespace qxv {

QList36<VideoProvider*> createProviders() {
    QList36<VideoProvider*> l;
    l.append(new BilibiliProvider());
    l.append(new YoutubeProvider());
    l.append(new HongguoProvider());
    l.append(new DouyinProvider());
    l.append(new XiaohongshuProvider());
    l.append(new NetflixProvider());
    l.append(new RetvProvider());
    l.append(new MaccmsProvider());
    l.append(new ImdbProvider());
    l.append(new RottenTomatoesProvider());
    l.append(new DoubanProvider());
    return l;
}

} // namespace qxv
