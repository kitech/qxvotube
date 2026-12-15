#ifndef SIDENAV_H
#define SIDENAV_H

#include "qlcompat34.h"
#include "musicmodel.h"
#include "LimeScrollBar.h"
#include <qwidget.h>
#include <qstringlist.h>
#include <vector>

class SearchLineEdit;
class UserInfoPanel;
class QComboBox;
class QLabel;
class QPushButton;

struct LocalVideoDir {
    QString path;
    bool builtin;   /* 默认目录:不可删除 */
    LocalVideoDir() : builtin(false) {}
    LocalVideoDir(const QString& p, bool b) : path(p), builtin(b) {}
};

class SideNav : public QWidget {
    Q_OBJECT
public:
    enum NavSelectionKind {
        SelNone = 0,
        SelPlaylist,
        SelMusicCategory,
        SelHot,
        SelVideoCategory,
        SelFavorites,
        SelLocalDir,
        SelNetTvRegion
    };
    struct NavSelection {
        NavSelectionKind kind;
        int id;
        QString key;
        NavSelection() : kind(SelNone), id(-1) {}
    };

    explicit SideNav(QWidget* parent = 0);
    void setLibrary(const std::vector<Playlist>& lib);
    void setCurrentPlaylist(int playlistId);      /* 兼容入口:内部走 setSelection */
    void setCurrentCategory(const QString& key);   /* 兼容入口:内部走 setSelection */
    void retranslateUi();

    void setCategories(const QStringList& hot, const QStringList& groupNames,
                       const QStringList& groupCounts, const QStringList& categoryMatrix);

    /* 左上角用户区（搜索框上方两行块）；Phase 2 登录成功后调用 */
    void setUserLoggedIn(const QString& name, const QString& avatarSeed);
    UserInfoPanel* userPanel() { return m_user; }

    /* 视频站点（用户区下、搜索框上）。ids 为空 → 整行隐藏（Qt3/Qt4 stub）。
     * 显示名走 i18n "site.<id>"；缺译回退 id 原文。 */
    void setVideoSites(const QStringList& ids,
                       const QStringList& tips = QStringList(),
                       const QStringList& homes = QStringList());
    QString currentSiteId() const;

    /* 视频源动态分类(左侧栏;首个「推荐」= 空 key) */
    void setVideoCategories(const QStringList& names, const QStringList& keys,
                            const QString& currentKey);
    void clearVideoCategories();
    void setCurrentVideoCategory(const QString& key); /* 兼容入口 */
    /* 「视频分类」分组标题右侧的联网加载标识(静态省略号 …) */
    void setVideoCategoriesLoading(bool on);

    /* 网络电视地区子项(地区 key 来自 tvlist::regions)：切换当前高亮 */
    void setCurrentNetTvRegion(const QString& region); /* 兼容入口 */

    /* 本地视频目录子分类(默认目录 builtin=true 不可删除) */
    void setLocalVideoDirs(const std::vector<LocalVideoDir>& dirs);
    void setCurrentLocalDir(const QString& path);      /* 兼容入口 */
    void setFavoritesSelected(bool on);                 /* 兼容入口 */

    /* 统一选中状态(单一真源) */
    void setSelection(const NavSelection& sel);
    void clearSelection();
    NavSelection selection() const { return m_sel; }
    void emitCurrentSite();

public slots:
    void onNavScroll(int v);
    void onSiteChanged(int index);
    void onSiteHomeClicked();
    void onSearchSubmitted(const QString& text);
    void onSiteMaybeReselect();
    void onSearchHistoryCleared();

signals:
    void playlistSelected(int playlistId);
    void categorySelected(const QString& cat);
    void actionTriggered(int actionId);
    void loginRequested();
    void siteChanged(const QString& providerId);
    void videoCategorySelected(const QString& key);
    void netTvRegionSelected(const QString& region);
    void searchSubmitted(const QString& kw);
    void localDirSelected(const QString& path);
    void localDirAddRequested();
    void localDirRemoveRequested(const QString& path);
    void favoritesRequested();

protected:
    void paintEvent(QPaintEvent* e);
    void mousePressEvent(QMouseEvent* e);
    void mouseMoveEvent(QMouseEvent* e);
    void leaveEvent(QEvent* e);
    void resizeEvent(QResizeEvent* e);
    void wheelEvent(QWheelEvent* e);
    void contextMenuEvent(QContextMenuEvent* e);
    bool eventFilter(QObject* o, QEvent* e);

private:
    static bool sameSelection(const NavSelection& a, const NavSelection& b);
    enum NavKind {
        NavHeader,      /* 分组标题（不可点） */
        NavPlaylist,    /* 本地歌单（id = playlist id） */
        NavCategory,    /* 远端歌单分类（cat = 分类名） */
        NavHotPlaylists,/* 推荐 → 热门歌单 */
        NavRank,        /* 排行榜 → 暂缓提示 */
        NavMyMusic,     /* 我的视频 → 需登录提示(沿用 key) */
        NavFavorites,   /* 我的收藏 */
        NavLocalVideo,  /* 本地视频 → 占位提示 */
        NavLocalDir,    /* 本地视频目录子分类(cat=path) */
        NavSiteLive,    /* 站点直播 → 占位提示 */
        NavNetTvRegion, /* 网络电视地区子项(cat = 地区 key) */
        NavVideoCategory, /* 视频源动态分类(key 存在 cat 字段) */
    };
    struct NavItem {
        NavKind kind;
        int id;
        QString text;
        QString cat;
        int y;
        int h;
        int count;      /* 右端灰字计数；<0 不绘制 */
    };
    bool isSelected(const NavItem& it) const;
    void relayout();
    void updateSiteToolTip();
    void updateSiteHomeTip();
    void applyScrollBar();
    int itemAt(const QPoint& p) const;
    bool canScroll() const { return m_contentH > height() - 4; }
    void clampScroll() { if (m_contentH < height() - 4) m_scroll = 0; }

    SearchLineEdit* m_search;
    UserInfoPanel* m_user;
    QPushButton* m_siteLabel; /* "视频站点": 平按钮, 点击打开当前站点主页 */
    QComboBox* m_site;
    QStringList m_siteIds;    /* 索引 → provider id（不按文本匹配） */
    QStringList m_siteTips;   /* 索引 → 站点能力 tooltip */
    QStringList m_siteHomeUrls; /* 索引 → 站点主页(空=聚合源无单一主页) */
    bool m_hasSite;           /* 显式标志:构造期 isVisible() 还不可靠 */
    bool m_siteComboActivated; /* activated 刚触发的去重标志 */
    int m_lastSiteIndex;      /* 最近一次发出的站点索引 */
    LimeScrollBar* m_scrollBar;
    int m_scroll;
    int m_contentH;
    std::vector<Playlist> m_lib;
    std::vector<NavItem> m_items;
    NavSelection m_sel;
    int m_hover;
    QString m_navRecommend;
    QString m_navRank;
    QString m_navMine;
    QString m_navLocalVideo;
    QString m_navSiteLive;
    QString m_navNetTv;      /* 网络电视分组标题 */
    QStringList m_netTvRegionNames;  /* 与 tvlist::regions() 顺序对应 */
    QString m_groupCreated;
    QString m_groupCollected;
    QString m_groupCategories;
    QStringList m_hotCats;
    QStringList m_catGroups;      /* 组名（按序） */
    QStringList m_catGroupCounts; /* 与组名对应：该组分类个数 */
    QStringList m_catMatrix;      /* 与组名对应：该组全部分类名 */
    QStringList m_videoCatNames;
    QStringList m_videoCatKeys;
    QString m_groupVideoCats;
    bool m_videoCatsLoading;      /* 分类网络请求进行中 → 标题右侧画 … */
    std::vector<LocalVideoDir> m_localDirs;
    QString m_toolTipText;
};

#endif // SIDENAV_H
