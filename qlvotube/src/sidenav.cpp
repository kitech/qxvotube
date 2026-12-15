#include "sidenav.h"
#include "musicstyle.h"
#include "searchline.h"
#include "userinfopanel.h"
#include "translator.h"
#include "tvlist.h"
#include "config.h"

#include <qglobal.h>
#include <qpainter.h>
#include <qevent.h>
#include <qfontmetrics.h>
#if QT_VERSION >= 0x040000
#include <QTimer>
#else
#include <qtimer.h>
#endif
#if QT_VERSION >= 0x040000
#include <QDebug>
#endif
#include <qcombobox.h>
#include <qlabel.h>
#include <qpushbutton.h>
#include <qfileinfo.h>
#include <qdir.h>
#include <qtooltip.h>
#ifdef QT3_BUILD
#include <qpopupmenu.h>
#else
#include <QMenu>
#endif

namespace {
static QString elideMiddleText(const QFontMetrics& fm, const QString& text, int w)
{
    if (w <= 0) return QString();
#ifdef QT3_BUILD
    if (fm.width(text) <= w) return text;
    QString ell = qFromUtf8("...");
    int tw = fm.width(ell);
    if (w <= tw) return ell;
    int left = 0;
    int right = (int)text.length();
    QString out = text;
    while ((int)out.length() > 1 && fm.width(out) + tw > w) {
        if (left < (int)text.length() - right) {
            left++;
        } else {
            right--;
        }
        if (right <= left) break;
        out = text.left(left) + text.mid(right);
    }
    return text.left(left) + ell + text.mid(right);
#else
    return fm.elidedText(text, Qt::ElideMiddle, w);
#endif
}

static QString elideRightText(const QFontMetrics& fm, const QString& text, int w)
{
    if (w <= 0) return QString();
#ifdef QT3_BUILD
    if (fm.width(text) <= w) return text;
    QString ell = qFromUtf8("...");
    int tw = fm.width(ell);
    if (w <= tw) return ell;
    QString out = text;
    while (!out.isEmpty() && fm.width(out) + tw > w)
        out = out.left(out.length() - 1);
    return out + ell;
#else
    return fm.elidedText(text, Qt::ElideRight, w);
#endif
}

static QString elideLeftText(const QFontMetrics& fm, const QString& text, int w)
{
    if (w <= 0) return QString();
#ifdef QT3_BUILD
    if (fm.width(text) <= w) return text;
    QString ell = qFromUtf8("...");
    int tw = fm.width(ell);
    if (w <= tw) return ell;
    int left = 0;
    while (left < (int)text.length() && fm.width(text.mid(left)) + tw > w)
        left++;
    return ell + text.mid(left);
#else
    return fm.elidedText(text, Qt::ElideLeft, w);
#endif
}

static QString smartLocalDirLabel(const QString& path)
{
    QString p = path;
#ifdef QT3_BUILD
    const QString home = QDir::homeDirPath();
#else
    const QString home = QDir::homePath();
#endif
    if (!home.isEmpty()) {
        QString hp = home;
        if (p == hp) return qFromUtf8("~");
        QString prefix = hp;
        if (!prefix.endsWith(QChar('/'))) prefix += QChar('/');
        if (p.startsWith(prefix))
            return qFromUtf8("~") + p.mid(hp.length());
    }
    return p;
}
}

#include <cstdio>
#include <cstdlib>

namespace {
const int kTop = 8;
const int kUserH = 60;   /* 用户信息块（两行：昵称 + 副信息），搜索框上方 */
const int kSiteH = 24;   /* 视频站点行（label + combo），搜索框上方 */
const int kSearchH = 28;
const int kItemH = 30;
const int kGroupH = 26;
/* 热门歌单视图的哨兵 key（与分类名不冲突） */
const char* kHotViewKey = "__hot__";

/* i18n 文本兜底：key 未命中返回中文原文，避免把翻译键画到界面上 */
QString siteText(const char* key, const char* fallback)
{
    const QString v = _(key);
    const QString k = qFromUtf8(key);
    return (v.isEmpty() || v == k) ? qFromUtf8(fallback) : v;
}

/* Qt3 的 QComboBox 用 currentItem/insertItem/setCurrentItem，
 * Qt4+ 用 currentIndex/addItem/setCurrentIndex（同名 API 在 Qt3 不存在） */
int comboIndex(QComboBox* c)
{
#ifdef QT3_BUILD
    return c->currentItem();
#else
    return c->currentIndex();
#endif
}

void comboSetIndex(QComboBox* c, int i)
{
#ifdef QT3_BUILD
    c->setCurrentItem(i);
#else
    c->setCurrentIndex(i);
#endif
}

void comboAdd(QComboBox* c, const QString& text)
{
#ifdef QT3_BUILD
    c->insertItem(text);
#else
    c->addItem(text);
#endif
}
}

SideNav::SideNav(QWidget* parent)
    : QWidget(parent), m_search(0), m_user(0), m_siteLabel(0), m_site(0),
      m_hasSite(false), m_siteComboActivated(false), m_lastSiteIndex(-1),
      m_scrollBar(0), m_scroll(0), m_contentH(0), m_hover(-1),
      m_videoCatsLoading(false)
{
    setMouseTracking(true);
    setMinimumWidth(170);
    setMaximumWidth(280);
    m_user = new UserInfoPanel(this);
    connect(m_user, SIGNAL(loginRequested()), this, SIGNAL(loginRequested()));
    /* 视频站点 combo（参考 qxmusic/qlmusic/src/sidenav.cpp）：
     * 只连 activated(int)（Qt3/Qt4+ 都有，程序填充不触发），
     * 索引 → provider id 映射，不做显示文本匹配 */
    m_siteLabel = new QPushButton(siteText("nav.site", "视频站点"), this);
    m_siteLabel->setFlat(true);   /* 平按钮: 外观同文字链接, 点击开站点主页 */
    connect(m_siteLabel, SIGNAL(clicked()), this, SLOT(onSiteHomeClicked()));
    m_site = new QComboBox(this);
    m_siteLabel->hide();
    m_site->hide();
    connect(m_site, SIGNAL(activated(int)), this, SLOT(onSiteChanged(int)));
    m_site->installEventFilter(this);
    m_search = new SearchLineEdit(this);
    connect(m_search, SIGNAL(triggered(const QString&)),
            this, SLOT(onSearchSubmitted(const QString&)));
    connect(m_search, SIGNAL(historyCleared()),
            this, SLOT(onSearchHistoryCleared()));
    {
        const QString raw = Config::value(qFromUtf8("search.history"));
        if (!raw.isEmpty())
            m_search->setHistory(qStrSplit(raw, qFromUtf8("\n"), true));
    }
    m_scrollBar = new LimeScrollBar(Qt::Vertical, this);
    m_scrollBar->hide();
    connect(m_scrollBar, SIGNAL(valueChanged(int)), this, SLOT(onNavScroll(int)));
    retranslateUi();
}

bool SideNav::sameSelection(const NavSelection& a, const NavSelection& b)
{
    return a.kind == b.kind && a.id == b.id && a.key == b.key;
}

void SideNav::setSelection(const NavSelection& sel)
{
    if (sameSelection(m_sel, sel)) return;
    m_sel = sel;
    update();
}

void SideNav::clearSelection()
{
    NavSelection none;
    setSelection(none);
}

void SideNav::emitCurrentSite()
{
    if (!m_site || m_siteIds.isEmpty()) return;
    const int i = comboIndex(m_site);
    if (i >= 0 && i < m_siteIds.size())
        emit siteChanged(m_siteIds[i]);
}

void SideNav::setVideoCategoriesLoading(bool on)
{
    if (m_videoCatsLoading == on) return;
    m_videoCatsLoading = on;
    update();                 /* 只重绘侧栏,不影响网络/网格 */
}

void SideNav::onSearchSubmitted(const QString& text)
{
#ifdef QT3_BUILD
    const QString kw = text.stripWhiteSpace();
#else
    const QString kw = qTrim(text);
#endif
    if (kw.isEmpty()) return;
    m_search->addHistory(kw);
    Config::setValue(qFromUtf8("search.history"),
                     m_search->history().join(qFromUtf8("\n")));
#if QT_VERSION >= 0x060000
    qDebug() << "search submitted:" << kw;
#else
    qDebug("search submitted: %s", qToUtf8(kw).data());
#endif
    emit searchSubmitted(kw);
}

void SideNav::onSearchHistoryCleared()
{
    Config::setValue(qFromUtf8("search.history"), QString());
}

void SideNav::setVideoSites(const QStringList& ids, const QStringList& tips,
                           const QStringList& homes)
{
    m_siteIds = ids;
    m_siteTips = tips;
    m_siteHomeUrls = homes;
    if (!m_site || !m_siteLabel) return;
    const bool show = !ids.isEmpty();
    if (show) m_site->clear();
    for (int i = 0; i < ids.size(); ++i) {
        const QString key = QString::fromUtf8("site.") + ids[i];
        QString label = _(qToUtf8(key).data());
        if (label.isEmpty() || label == key) label = ids[i];   /* 缺译回退 id */
        comboAdd(m_site, label);
    }
    comboSetIndex(m_site, 0);
    m_lastSiteIndex = show ? 0 : -1;
    m_siteComboActivated = false;
    m_hasSite = show;
    if (show) { m_siteLabel->show(); m_site->show(); }
    else { m_siteLabel->hide(); m_site->hide(); }
    if (show) { updateSiteToolTip(); updateSiteHomeTip(); }
    resizeEvent(0);
    update();
    if (show) emit siteChanged(ids[0]);
}

QString SideNav::currentSiteId() const
{
    if (!m_site || m_siteIds.isEmpty()) return QString();
    const int i = comboIndex(m_site);
    return (i >= 0 && i < m_siteIds.size()) ? m_siteIds[i] : QString();
}

void SideNav::onSiteChanged(int index)
{
    if (index < 0 || index >= m_siteIds.size()) return;
    m_siteComboActivated = true;
    m_lastSiteIndex = index;
    updateSiteToolTip();
    updateSiteHomeTip();
    const QString id = m_siteIds[index];
    if (getenv("QLVOTUBE_DEBUG") != 0)
#if QT_VERSION >= 0x060000
        qDebug() << "sidenav: site index" << index << "->" << id;
#else
        qDebug("sidenav: site index %d -> %s", index, qToUtf8(id).data());
#endif
    emit siteChanged(id);
}

void SideNav::updateSiteToolTip()
{
    if (!m_site) return;
    const int i = comboIndex(m_site);
    const QString tip = (i >= 0 && i < m_siteTips.size())
                            ? m_siteTips[i] : QString();
#ifdef QT3_BUILD
    if (tip.isEmpty()) QToolTip::remove(m_site);
    else qSetToolTip(m_site, tip);
#else
    qSetToolTip(m_site, tip);
#endif
}

/* 站点名按钮的 tip = 当前站点主页; 聚合源无主页时退回能力提示。 */
void SideNav::updateSiteHomeTip()
{
    if (!m_site || !m_siteLabel) return;
    const int i = comboIndex(m_site);
    QString tip = (i >= 0 && i < m_siteHomeUrls.size())
                      ? m_siteHomeUrls[i] : QString();
    if (tip.isEmpty() && i >= 0 && i < m_siteTips.size())
        tip = m_siteTips[i];
#ifdef QT3_BUILD
    if (tip.isEmpty()) QToolTip::remove(m_siteLabel);
    else qSetToolTip(m_siteLabel, tip);
#else
    qSetToolTip(m_siteLabel, tip);
#endif
}

void SideNav::onSiteHomeClicked()
{
    const int i = m_site ? comboIndex(m_site) : -1;
    if (i < 0 || i >= m_siteHomeUrls.size()) return;
    const QString url = m_siteHomeUrls[i];
    if (!url.isEmpty()) qOpenUrl(url);
}

bool SideNav::eventFilter(QObject* o, QEvent* e)
{
    if (o == m_site && e != 0 && e->type() == QEvent::MouseButtonRelease) {
        /* activated 对同项重选可能不触发;延后检查补发(避免与 activated 双触发) */
        QTimer::singleShot(0, this, SLOT(onSiteMaybeReselect()));
    }
    return QWidget::eventFilter(o, e);
}

void SideNav::onSiteMaybeReselect()
{
    if (m_siteComboActivated) {
        m_siteComboActivated = false; /* 正常 activated 已处理,清标志 */
        return;
    }
    if (!m_site || m_siteIds.isEmpty()) return;
    const int i = comboIndex(m_site);
    if (i < 0 || i >= m_siteIds.size()) return;
    if (i != m_lastSiteIndex) return; /* 真正切换应由 activated 处理 */
    emit siteChanged(m_siteIds[i]);
}

void SideNav::setUserLoggedIn(const QString& name, const QString& avatarSeed)
{
    if (m_user) m_user->setLoggedIn(name, avatarSeed);
}

void SideNav::retranslateUi()
{
    m_navRecommend = _("nav.recommend");
    m_navRank = _("nav.rank");
    m_navMine = _("nav.mymusic");          /* 文案已改为「我的视频」 */
    m_navLocalVideo = siteText("nav.local_video", "本地视频");
    m_navSiteLive = siteText("nav.site_live", "站点直播");
    m_navNetTv = siteText("nav.net_tv", "网络电视");
    /* 地区子项显示名走 i18n "tv.region.<key>"；缺译回退中文 */
    m_netTvRegionNames.clear();
    {
        int n = 0;
        const char* const* regs = tvlist::regions(n);
        for (int i = 0; i < n; ++i) {
            const QString key = qFromUtf8(regs[i]);
            const QString ikey = tvlist::regionTitleKey(key);
            QString label = _(qToUtf8(ikey).data());
            if (label.isEmpty() || label == ikey) {
                if (key == qFromUtf8("china")) label = qFromUtf8("中国大陆");
                else if (key == qFromUtf8("hongkong")) label = qFromUtf8("港澳台");
                else if (key == qFromUtf8("asia")) label = qFromUtf8("亚洲");
                else if (key == qFromUtf8("international")) label = qFromUtf8("国际");
                else label = key;
            }
            /* 地区子项后缀显示频道个数,如「中国大陆 (111)」 */
            label += qFromUtf8(" (")
                  + QString::number((int)tvlist::byRegion(key).size())
                  + qFromUtf8(")");
            m_netTvRegionNames.push_back(label);
        }
    }
    m_groupCreated = _("nav.created");
    m_groupCollected = _("nav.collected");
    m_groupCategories = _("nav.categories");
    m_groupVideoCats = siteText("nav.video_categories", "视频分类");
    if (m_search)
        m_search->setPlaceholders(_("nav.search"), _("nav.search"));
    if (m_siteLabel) m_siteLabel->setText(siteText("nav.site", "视频站点"));
    if (m_site && !m_siteIds.isEmpty()) {   /* 重建显示名，保持当前索引 */
        const int cur = comboIndex(m_site);
        m_site->clear();
        for (int i = 0; i < m_siteIds.size(); ++i) {
            const QString key = QString::fromUtf8("site.") + m_siteIds[i];
            QString label = _(qToUtf8(key).data());
            if (label.isEmpty() || label == key) label = m_siteIds[i];
            comboAdd(m_site, label);
        }
        const int ni = cur < 0 ? 0 : cur;
        comboSetIndex(m_site, ni);
        m_lastSiteIndex = ni; /* 重建显示名不触发切换 */
        updateSiteToolTip();
        updateSiteHomeTip();
    }
    relayout();
    update();
}

void SideNav::setLibrary(const std::vector<Playlist>& lib)
{
    m_lib = lib;
    relayout();
    update();
}

void SideNav::setCurrentPlaylist(int playlistId)
{
    NavSelection s; s.kind = SelPlaylist; s.id = playlistId;
    setSelection(s);
}

void SideNav::setCurrentCategory(const QString& key)
{
    NavSelection s;
    if (key == QString::fromUtf8(kHotViewKey)) {
        s.kind = SelHot;
        s.key = key;
    } else {
        s.kind = SelMusicCategory;
        s.key = key;
    }
    setSelection(s);
}

void SideNav::setCategories(const QStringList& hot, const QStringList& groupNames,
                            const QStringList& groupCounts, const QStringList& categoryMatrix)
{
    m_hotCats = hot;
    m_catGroups = groupNames;
    m_catGroupCounts = groupCounts;
    m_catMatrix = categoryMatrix;
    relayout();
    update();
}

void SideNav::setVideoCategories(const QStringList& names,
                                 const QStringList& keys,
                                 const QString& currentKey)
{
    m_videoCatNames = names;
    m_videoCatKeys = keys;
    /* 同步选中态(不破坏非视频分类模式的选中) */
    if (m_sel.kind == SelVideoCategory || !currentKey.isEmpty()) {
        m_sel.kind = SelVideoCategory;
        m_sel.id = -1;
        m_sel.key = currentKey;
    }
    relayout();
    update();
}

void SideNav::clearVideoCategories()
{
    m_videoCatNames.clear();
    m_videoCatKeys.clear();
    if (m_sel.kind == SelVideoCategory)
        m_sel = NavSelection();
    relayout();
    update();
}

void SideNav::setCurrentVideoCategory(const QString& key)
{
    NavSelection s; s.kind = SelVideoCategory; s.key = key;
    m_sel = s;
    update();
}

void SideNav::setCurrentNetTvRegion(const QString& region)
{
    NavSelection s;
    if (!region.isEmpty()) { s.kind = SelNetTvRegion; s.key = region; }
    m_sel = s;
    update();
}

void SideNav::setFavoritesSelected(bool on)
{
    NavSelection s;
    if (on) s.kind = SelFavorites;
    m_sel = s;
    update();
}

void SideNav::setCurrentLocalDir(const QString& path)
{
    NavSelection s;
    if (!path.isEmpty()) { s.kind = SelLocalDir; s.key = path; }
    m_sel = s;
    update();
}

void SideNav::relayout()
{
    m_items.clear();
    m_contentH = 0;
    int y = kTop + kUserH + kSearchH + 8;

    NavItem it;
    it.count = -1;
    it.kind = NavHotPlaylists; it.id = -1; it.text = m_navRecommend; it.cat = QString();
    it.y = y; it.h = kItemH; y += kItemH;
    m_items.push_back(it);
    it.kind = NavRank; it.id = -2; it.text = m_navRank; it.cat = QString();
    it.y = y; it.h = kItemH; y += kItemH;
    m_items.push_back(it);
    it.kind = NavMyMusic; it.id = -3; it.text = m_navMine; it.cat = QString();
    it.y = y; it.h = kItemH; y += kItemH;
    m_items.push_back(it);
    it.kind = NavFavorites; it.id = -6; it.text = qFromUtf8("我的收藏"); it.cat = QString();
    it.y = y; it.h = kItemH; y += kItemH;
    m_items.push_back(it);
    it.kind = NavSiteLive; it.id = -5; it.text = m_navSiteLive; it.cat = QString();
    it.y = y; it.h = kItemH; y += kItemH;
    m_items.push_back(it);

    /* 本地视频目录分组 */
    y += 8;
    it.kind = NavHeader; it.id = 0; it.text = m_navLocalVideo; it.cat = qFromUtf8("__local__");
    it.count = (int)m_localDirs.size();
    it.y = y; it.h = kGroupH; y += kGroupH;
    m_items.push_back(it);
    for (size_t i = 0; i < m_localDirs.size(); ++i) {
        const LocalVideoDir& d = m_localDirs[i];
        QString name = smartLocalDirLabel(d.path);
        if (name.isEmpty()) name = d.path;
        it.kind = NavLocalDir; it.id = (int)i;
        it.text = name;
        it.cat = d.path;
        it.count = -1;
        it.y = y; it.h = kItemH; y += kItemH;
        m_items.push_back(it);
    }

    /* 网络电视地区子项(分组标题 + 四类地区) */
    {
        int n = 0;
        const char* const* regs = tvlist::regions(n);
        y += 8;
        it.kind = NavHeader; it.id = 0; it.text = m_navNetTv; it.cat = QString();
        it.count = n;                       /* 网络电视：地区数量 */
        it.y = y; it.h = kGroupH; y += kGroupH;
        m_items.push_back(it);
        for (int i = 0; i < n && i < (int)m_netTvRegionNames.size(); ++i) {
            it.kind = NavNetTvRegion; it.id = 0;
            it.text = m_netTvRegionNames[i]; it.cat = qFromUtf8(regs[i]);
            it.count = -1;
            it.y = y; it.h = kItemH; y += kItemH;
            m_items.push_back(it);
        }
    }

    /* 视频源动态分类(站点下拉之后、音乐分类之前) */
    if (!m_videoCatKeys.isEmpty()) {
        y += 8;
        it.kind = NavHeader; it.id = 0; it.text = m_groupVideoCats;
        it.cat = QString();
        {
            /* 分类个数只算真实分区,不含“个人动态/首页推荐/全站热门”等入口 */
            int cats = 0;
            for (int k = 0; k < (int)m_videoCatKeys.size(); ++k) {
                const QString& ck = m_videoCatKeys[k];
                if (!ck.isEmpty() && !ck.startsWith(qFromUtf8("@")))
                    cats++;
            }
            it.count = cats;
        }
        it.y = y; it.h = kGroupH; y += kGroupH;
        m_items.push_back(it);
        for (int i = 0; i < (int)m_videoCatKeys.size(); ++i) {
            it.kind = NavVideoCategory; it.id = 0;
            it.text = m_videoCatNames[i]; it.cat = m_videoCatKeys[i];
            it.count = -1;                  /* 子分类不显示条目数 */
            it.y = y; it.h = kItemH; y += kItemH;
            m_items.push_back(it);
        }
    }

    if (!m_hotCats.isEmpty() || !m_catGroups.isEmpty()) {
        y += 8;
        it.kind = NavHeader; it.id = 0; it.text = m_groupCategories; it.cat = QString();
        it.count = (int)m_hotCats.size();   /* 分类：热门分类个数 */
        it.y = y; it.h = kGroupH; y += kGroupH;
        m_items.push_back(it);

        /* 热门分类打平列出 */
        for (int i = 0; i < (int)m_hotCats.size(); ++i) {
            it.kind = NavCategory; it.id = 0;
            it.text = m_hotCats[i]; it.cat = m_hotCats[i];
            it.count = -1;
            it.y = y; it.h = kItemH; y += kItemH;
            m_items.push_back(it);
        }

        /* 分组：groupCounts 为每组分类个数（按序），
         * categoryMatrix 为全部分类的扁平列表（顺序与分组一致） */
        int base = 0;
        for (int g = 0; g < (int)m_catGroups.size(); ++g) {
            int cnt = 0;
            if (g < (int)m_catGroupCounts.size())
                cnt = m_catGroupCounts[g].toInt();
            bool hasItems = (cnt > 0);
            if (hasItems) {
                it.kind = NavHeader; it.id = 0; it.text = m_catGroups[g]; it.cat = QString();
                it.count = cnt;             /* 组内分类个数 */
                it.y = y; it.h = kGroupH; y += kGroupH;
                m_items.push_back(it);
            }
            for (int c = 0; c < cnt; ++c) {
                int idx = base + c;
                if (idx >= (int)m_catMatrix.size()) break;
                it.kind = NavCategory; it.id = 0;
                it.text = m_catMatrix[idx]; it.cat = m_catMatrix[idx];
                it.count = -1;
                it.y = y; it.h = kItemH; y += kItemH;
                m_items.push_back(it);
            }
            base += cnt;
        }
    }

    y += 6;
    it.kind = NavHeader; it.id = 0; it.text = m_groupCreated; it.cat = QString();
    it.count = (int)((m_lib.size() + 1) / 2);   /* 创建：歌单个数 */
    it.y = y; it.h = kGroupH; y += kGroupH;
    m_items.push_back(it);
    for (size_t i = 0; i < m_lib.size(); ++i) {
        if (i % 2 != 0) continue;
        it.kind = NavPlaylist; it.id = m_lib[i].id; it.text = m_lib[i].name; it.cat = QString();
        it.count = m_lib[i].trackCount > 0 ? m_lib[i].trackCount
                                           : (int)m_lib[i].tracks.size();
        it.y = y; it.h = kItemH; y += kItemH;
        m_items.push_back(it);
    }

    y += 6;
    it.kind = NavHeader; it.id = 0; it.text = m_groupCollected; it.cat = QString();
    it.count = (int)(m_lib.size() / 2);        /* 收藏：歌单个数 */
    it.y = y; it.h = kGroupH; y += kGroupH;
    m_items.push_back(it);
    for (size_t i = 0; i < m_lib.size(); ++i) {
        if (i % 2 == 0) continue;
        it.kind = NavPlaylist; it.id = m_lib[i].id; it.text = m_lib[i].name; it.cat = QString();
        it.count = m_lib[i].trackCount > 0 ? m_lib[i].trackCount
                                           : (int)m_lib[i].tracks.size();
        it.y = y; it.h = kItemH; y += kItemH;
        m_items.push_back(it);
    }

    m_contentH = y + 8;
    applyScrollBar();
}

void SideNav::applyScrollBar()
{
    if (!m_scrollBar) return;
    int viewport = height() - 4;
    if (m_contentH <= viewport) {
        clampScroll();
        m_scrollBar->hide();
        return;
    }
    m_scrollBar->setGeometry(width() - 6, 2, 6, height() - 4);
    m_scrollBar->setRange(0, m_contentH - viewport);
    m_scrollBar->setPageStep(viewport);
#ifdef QT3_BUILD
    m_scrollBar->setLineStep(kItemH);
#else
    m_scrollBar->setSingleStep(kItemH);
#endif
    if (m_scroll > m_contentH - viewport) {
        m_scroll = m_contentH - viewport;
        m_scrollBar->blockSignals(true);
        m_scrollBar->setValue(m_scroll);
        m_scrollBar->blockSignals(false);
    }
    m_scrollBar->show();
}

void SideNav::onNavScroll(int v)
{
    m_scroll = v;
    update();
}

int SideNav::itemAt(const QPoint& p) const
{
    int yy = p.y() + m_scroll;
    for (size_t i = 0; i < m_items.size(); ++i)
        if (yy >= m_items[i].y && yy < m_items[i].y + m_items[i].h)
            return (int)i;
    return -1;
}

void SideNav::resizeEvent(QResizeEvent* e)
{
    QWidget::resizeEvent(e);
    if (m_user)
        m_user->setGeometry(10, kTop, width() - 20, kUserH);
    const bool hasSite = m_hasSite;
    if (m_siteLabel && hasSite) {
        m_siteLabel->setGeometry(10, kTop + kUserH + 6, 64, kSiteH);
        m_site->setGeometry(76, kTop + kUserH + 4, width() - 86, kSiteH);
    }
    if (m_search)
        m_search->setGeometry(10,
            kTop + kUserH + (hasSite ? kSiteH + 4 : 4),
            width() - 20, kSearchH);
    applyScrollBar();
    update();
}

void SideNav::wheelEvent(QWheelEvent* e)
{
    if (!canScroll() || !m_scrollBar) return;
    const int px = m_scrollBar->wheelScrollPx(qWheelDeltaY(e), kItemH, 3);
    if (px == 0) return;
    int max = m_contentH - (height() - 4);
    int v = m_scroll - px;
    if (v < 0) v = 0;
    if (v > max) v = max;
    if (v != m_scroll) {
        m_scroll = v;
        if (m_scrollBar) {
            m_scrollBar->blockSignals(true);
            m_scrollBar->setValue(v);
            m_scrollBar->blockSignals(false);
        }
        update();
    }
}

bool SideNav::isSelected(const NavItem& it) const
{
    switch (it.kind) {
    case NavPlaylist:      return m_sel.kind == SelPlaylist && m_sel.id == it.id;
    case NavCategory:      return m_sel.kind == SelMusicCategory && m_sel.key == it.cat;
    case NavHotPlaylists:  return m_sel.kind == SelHot;
    case NavVideoCategory: return m_sel.kind == SelVideoCategory && m_sel.key == it.cat;
    case NavNetTvRegion:   return m_sel.kind == SelNetTvRegion && m_sel.key == it.cat;
    case NavLocalDir:      return m_sel.kind == SelLocalDir && m_sel.key == it.cat;
    case NavFavorites:     return m_sel.kind == SelFavorites;
    default:               return false;
    }
}

void SideNav::paintEvent(QPaintEvent*)
{
    const StyleParams::Palette& pal = muiPalette();
    QPainter p(this);
    p.fillRect(rect(), pal.baseBg);

    const int topH = kTop + kUserH
        + (m_hasSite ? kSiteH + 4 : 0) + kSearchH + 4;
    p.setClipRect(QRect(0, topH, width(), height() - topH));

    QFont normal = font();
    QFont bold = font();
    bold.setBold(true);
    QFont small = font();
    small.setPointSize(qMax(7, small.pointSize() - 2));

    int offset = -m_scroll;
    for (size_t i = 0; i < m_items.size(); ++i) {
        const NavItem& it = m_items[i];
        QRect r(0, it.y + offset, width(), it.h);
        if (it.kind == NavHeader) {
            p.setFont(small);
            p.setPen(pal.textMuted);
            const bool vcat = (it.text == m_groupVideoCats) && m_videoCatsLoading;
            const bool showCount = (it.count >= 0);
            int rightPad = (showCount ? 36 : 0) + (vcat ? 22 : 0);
            p.drawText(QRect(18, r.y(), width() - 24 - rightPad, r.height()),
                       Qt::AlignVCenter | Qt::AlignLeft, it.text);
            if (vcat)
                p.drawText(QRect(width() - 24 - (showCount ? 36 : 0),
                                 r.y(), 18, r.height()),
                           Qt::AlignVCenter | Qt::AlignRight, qFromUtf8("…"));
            if (showCount)
                p.drawText(QRect(width() - 46, r.y(), 36, r.height()),
                           Qt::AlignVCenter | Qt::AlignRight,
                           QString::number(it.count));
            continue;
        }
        const bool selected = isSelected(it);
        bool hovered = ((int)i == m_hover);
        if (hovered)
            p.fillRect(r, pal.hoverBg);
        if (selected) {
            p.fillRect(r, pal.activeBg);
            p.fillRect(QRect(0, r.y() + 4, 3, r.height() - 8), pal.accent);
        }
        p.setFont(selected ? bold : normal);
        p.setPen(selected ? pal.accent : pal.textPrimary);
        const bool showCount = (it.count >= 0);
        const bool isLocalDir = (it.kind == NavLocalDir);
        const int left = isLocalDir ? 16 : 20;
        const int rightPad = isLocalDir ? 10 : 8;
        const int textW = width() - left - rightPad - (showCount ? 36 : 0);
        QString shown = it.text;
        if (isLocalDir)
            shown = elideLeftText(p.fontMetrics(), it.text, textW);
        p.drawText(QRect(left, r.y(), textW, r.height()),
                   Qt::AlignVCenter | Qt::AlignLeft, shown);
        if (showCount) {
            p.setFont(small);
            p.setPen(pal.textMuted);
            p.drawText(QRect(width() - 46, r.y(), 36, r.height()),
                       Qt::AlignVCenter | Qt::AlignRight,
                       QString::number(it.count));
        }
    }
}

void SideNav::mousePressEvent(QMouseEvent* e)
{
    if (e->button() == Qt::RightButton) return;
    int idx = itemAt(e->pos());
    if (idx < 0) return;
    const NavItem& it = m_items[idx];

    if (it.kind == NavHeader) return;
    if (it.kind == NavPlaylist) {
        NavSelection s; s.kind = SelPlaylist; s.id = it.id;
        setSelection(s);
        emit playlistSelected(it.id);
        return;
    }
    if (it.kind == NavCategory) {
        NavSelection s; s.kind = SelMusicCategory; s.key = it.cat;
        setSelection(s);
        emit categorySelected(it.cat);
        return;
    }
    if (it.kind == NavVideoCategory) {
        NavSelection s; s.kind = SelVideoCategory; s.key = it.cat;
        setSelection(s);
        emit videoCategorySelected(it.cat); /* MainWindow 负责必要时切回站点浏览 */
        return;
    }
    if (it.kind == NavHotPlaylists) {
        NavSelection s; s.kind = SelHot; s.key = QString::fromUtf8(kHotViewKey);
        setSelection(s);
        emit categorySelected(s.key);
        return;
    }
    if (it.kind == NavRank) {
        emit actionTriggered(0);   /* 暂缓：即将支持 */
        return;
    }
    if (it.kind == NavMyMusic) {
        emit actionTriggered(1);   /* 暂缓：需要登录提示 */
        return;
    }
    if (it.kind == NavFavorites) {
        NavSelection s; s.kind = SelFavorites;
        setSelection(s);
        emit favoritesRequested();
        return;
    }
    if (it.kind == NavLocalVideo) {
        emit actionTriggered(2);   /* 占位：本地视频 */
        return;
    }
    if (it.kind == NavLocalDir) {
        NavSelection s; s.kind = SelLocalDir; s.key = it.cat;
        setSelection(s);
        emit localDirSelected(it.cat);
        return;
    }
    if (it.kind == NavSiteLive) {
        emit actionTriggered(3);   /* 占位：站点直播 */
        return;
    }
    if (it.kind == NavNetTvRegion) {
        NavSelection s; s.kind = SelNetTvRegion; s.key = it.cat;
        setSelection(s);
        emit netTvRegionSelected(it.cat);
        return;
    }
}

void SideNav::mouseMoveEvent(QMouseEvent* e)
{
    int idx = itemAt(e->pos());
    if (idx != m_hover) {
        m_hover = idx;
        update();
    }
    QString tip;
    if (idx >= 0 && idx < (int)m_items.size() && m_items[idx].kind == NavLocalDir)
        tip = m_items[idx].cat;
    if (tip == m_toolTipText) return;
    m_toolTipText = tip;
#ifdef QT3_BUILD
    QToolTip::remove(this);
    if (!tip.isEmpty()) QToolTip::add(this, tip);
#else
    setToolTip(tip);
#endif
}

void SideNav::leaveEvent(QEvent* e)
{
    QWidget::leaveEvent(e);
    if (m_hover != -1) {
        m_hover = -1;
        update();
    }
    if (!m_toolTipText.isEmpty()) {
        m_toolTipText = QString();
#ifdef QT3_BUILD
        QToolTip::remove(this);
#else
        setToolTip(QString());
#endif
    }
}

void SideNav::contextMenuEvent(QContextMenuEvent* e)
{
    int idx = itemAt(e->pos());
    QString path;
    bool onLocal = false;
    bool canRemove = false;
    if (idx >= 0) {
        const NavItem& it = m_items[idx];
        if (it.kind == NavLocalDir) {
            onLocal = true;
            path = it.cat;
            if (it.id >= 0 && it.id < (int)m_localDirs.size())
                canRemove = !m_localDirs[it.id].builtin;
        } else if (it.kind == NavHeader && it.cat == qFromUtf8("__local__")) {
            onLocal = true;
        }
    }
    if (!onLocal) return;
#ifdef QT3_BUILD
    QPopupMenu menu(this);
    int addId = menu.insertItem(qFromUtf8("添加目录..."));
    int rmId = -1;
    if (!path.isEmpty()) {
        rmId = menu.insertItem(qFromUtf8("移除目录"));
        if (!canRemove) menu.setItemEnabled(rmId, false);
    }
    int picked = menu.exec(e->globalPos());
    if (picked == addId) emit localDirAddRequested();
    else if (rmId != -1 && picked == rmId && canRemove) emit localDirRemoveRequested(path);
#else
    QMenu menu(this);
    QAction* addAct = menu.addAction(qFromUtf8("添加目录..."));
    QAction* rmAct = 0;
    if (!path.isEmpty()) {
        rmAct = menu.addAction(qFromUtf8("移除目录"));
        rmAct->setEnabled(canRemove);
    }
    QAction* picked = menu.exec(e->globalPos());
    if (picked == addAct) emit localDirAddRequested();
    else if (rmAct && picked == rmAct && canRemove) emit localDirRemoveRequested(path);
#endif
}

void SideNav::setLocalVideoDirs(const std::vector<LocalVideoDir>& dirs)
{
    m_localDirs = dirs;
    relayout();
    update();
}
