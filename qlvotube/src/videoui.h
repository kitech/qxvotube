#ifndef VIDEOUI_H
#define VIDEOUI_H

#include "qlcompat34.h"
#include "eventpoller.h"
#include "providers/common/result.h"

#include <qstring.h>
#include <qstringlist.h>
#include <qlist.h>
#include <vector>

/* providers 回调运行在 httplib 工作线程 → 统一 postEvent 回 GUI 线程 */

struct VideoCardData {
    QString id, title, author, cover;
    QString uid;           /* 作者 id(空=该源不提供作者页) */
    qint64 durationMs;
    qint64 playCount;
    qint64 replyCount;     /* 评论数(0=未知/该源未提供) */
    qint64 publishMs;      /* M7:发布时间(0=未知) */
    QString dateText;      /* 只有年份/文本时的日期显示(优先于 publishMs) */
    QString webUrl;        /* M7:网页地址(空=该源未提供) */
    VideoCardData() : durationMs(0), playCount(0), replyCount(0), publishMs(0) {}
};

const EventType34 VideoUiEventType = toEventType34(QEvent::User + 120);

class VideoUiEvent : public CustomEventBase {
public:
    enum Kind { Categories, CategoriesRefresh, Page, Error, Status };
    VideoUiEvent(Kind k)
        : CustomEventBase(VideoUiEventType), kind(k), hasMore(false),
          loading(false), degraded(false), page(0), gen(0) {}
    Kind kind;
    QStringList catKeys, catNames;   /* Categories */
    std::vector<VideoCardData> cards;      /* Page */
    QString text;                    /* Error/Status 文案;Page/Categories 带站点前缀 */
    QString chipKey;                 /* Page: 本次分类;Status: 视频 id */
    QString referer, userAgent, proxy;  /* Status: 直链所需网络选项 */
    /* M7:档位信息(实际/请求/是否降级) */
    QString quality, requestedQuality;
    bool degraded;
    bool hasMore;
    bool loading;
    int page;
    int gen;            /* 请求代际:与 MainWindow::m_gridGen 不符即丢弃 */
};

// 评论异步结果(工作线程 → GUI):dialog 由 MainWindow 持有并填充
const EventType34 CommentUiEventType = toEventType34(QEvent::User + 121);
class CommentUiEvent : public CustomEventBase {
public:
    CommentUiEvent()
        : CustomEventBase(CommentUiEventType), hasMore(false) {}
    qxv::Result result;
    QList36<qxv::CommentItem> comments;
    QString cursor;      /* 下一页游标(空=无更多) */
    QString title;       /* 视频标题(窗口抬头) */
    bool hasMore;
};

// 字幕异步结果(YouTube yt-dlp 回调 → GUI)
const EventType34 SubtitleUiEventType = toEventType34(QEvent::User + 122);
class SubtitleUiEvent : public CustomEventBase {
public:
    SubtitleUiEvent() : CustomEventBase(SubtitleUiEventType), gen(0) {}
    qxv::Result result;
    QList36<qxv::SubtitleTrack> tracks;
    QString id;
    QString title;       /* 视频标题(窗口抬头) */
    int gen;             /* 与 m_gridGen 不符即丢弃(切源串台) */
};

// 本地目录扫描结果(后台线程 -> GUI)
const EventType34 LocalVideoScanEventType = toEventType34(QEvent::User + 124);
class LocalVideoScanEvent : public CustomEventBase {
public:
    LocalVideoScanEvent()
        : CustomEventBase(LocalVideoScanEventType), hasMore(false), page(0),
          total(0), gen(0) {}
    QString dir;
    std::vector<VideoCardData> cards;
    QStringList allFiles;   /* 全量匹配文件(供翻页切片) */
    bool hasMore;
    int page;
    int total;
    int gen;
    QString error;
};

#endif // VIDEOUI_H
