#ifndef MEDIADETAILDIALOG_H
#define MEDIADETAILDIALOG_H

#include "qlcompat34.h"
#include "providers/common/result.h"
#include <qdialog.h>
#include <qstring.h>

class QLabel;
class QTextEdit;

// 元数据站点的视频详情(不支持播放的站点点卡片弹出):
// 标题 / 元信息 / 简介, 并提供「查看评论」「打开网页」入口。
// 数据来自 provider->detail() 填充的 VideoItem.extra, 键约定:
//   year / genres / country / director / cast / rating / audience /
//   description / hint / type / subtitle
class MediaDetailDialog : public QDialog {
    Q_OBJECT
public:
    MediaDetailDialog(const qxv::VideoItem& item, QWidget* parent = 0);
    bool commentsRequested() const { return m_comments; }

private slots:
    void onComments();
    void onOpenWeb();

private:
    qxv::VideoItem m_item;
    bool m_comments;
};

#endif // MEDIADETAILDIALOG_H
