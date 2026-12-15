#include "mediadetaildialog.h"

#include <qlabel.h>
#include <qlayout.h>
#include <qpushbutton.h>
#include <qtextedit.h>
#include <qfont.h>

/* extra 里的值:QMap<QString,QVariant> 取值(Qt3/4/6 同码)。 */
static QString ex(const QVariantMap& m, const char* key)
{
    return qMapValue(m, qFromUtf8(key), QVariant()).toString();
}

/* Qt3 的 QLabel 没有 setWordWrap: 用富文本(内容先转义)实现换行。 */
static void setWrapLabel(QLabel* l, const QString& text)
{
#ifdef QT3_BUILD
    QString esc;
    for (int i = 0; i < (int)text.length(); ++i) {
        const QChar c = text[i];
        if (c == QChar('<')) esc += qFromUtf8("&lt;");
        else if (c == QChar('>')) esc += qFromUtf8("&gt;");
        else if (c == QChar('&')) esc += qFromUtf8("&amp;");
        else if (c == QChar('\n')) esc += qFromUtf8("<br>");
        else esc += c;
    }
    l->setTextFormat(QLabel::RichText);
    l->setText(esc);
#else
    l->setWordWrap(true);
    l->setText(text);
#endif
}

MediaDetailDialog::MediaDetailDialog(const qxv::VideoItem& item, QWidget* parent)
    : QDialog(parent), m_item(item), m_comments(false)
{
#ifdef QT3_BUILD
    setCaption(qFromUtf8("视频详情"));
#else
    setWindowTitle(qFromUtf8("视频详情"));
#endif
    QBoxLayout* lay = qNewBoxLayout(this, QBoxLayout::TopToBottom, 10, 10);

    QLabel* title = new QLabel(this);
    QFont f = title->font();
    f.setBold(true);
    f.setPointSize(f.pointSize() + 3);
    title->setFont(f);
    setWrapLabel(title, m_item.title);
    lay->addWidget(title, 0);

    /* 元信息:按 provider 填了哪些就显示哪些。 */
    QStringList meta;
    const QString year = ex(m_item.extra, "year");
    if (!year.isEmpty()) meta.append(qFromUtf8("年份: ") + year);
    const QString typ = ex(m_item.extra, "type");
    if (!typ.isEmpty()) meta.append(qFromUtf8("类型: ") + typ);
    const QString genres = ex(m_item.extra, "genres");
    if (!genres.isEmpty()) meta.append(qFromUtf8("题材: ") + genres);
    const QString country = ex(m_item.extra, "country");
    if (!country.isEmpty()) meta.append(qFromUtf8("地区: ") + country);
    const QString rating = ex(m_item.extra, "rating");
    if (!rating.isEmpty()) meta.append(qFromUtf8("评分: ") + rating);
    const QString dist = ex(m_item.extra, "ratingDist");
    if (!dist.isEmpty()) meta.append(qFromUtf8("评分分布: ") + dist);
    const QString audience = ex(m_item.extra, "audience");
    if (!audience.isEmpty()) meta.append(qFromUtf8("观众分: ") + audience);
    const QString director = ex(m_item.extra, "director");
    if (!director.isEmpty()) meta.append(qFromUtf8("导演: ") + director);
    const QString cast = ex(m_item.extra, "cast");
    if (!cast.isEmpty()) meta.append(qFromUtf8("主演: ") + cast);
    else if (!m_item.author.isEmpty())
        meta.append(qFromUtf8("主演: ") + m_item.author);

    if (!meta.isEmpty()) {
        QLabel* metaL = new QLabel(this);
        setWrapLabel(metaL, meta.join(qFromUtf8("\n")));
        lay->addWidget(metaL, 0);
    }

    QTextEdit* desc = new QTextEdit(this);
    desc->setReadOnly(true);
    QString text = ex(m_item.extra, "description");
    if (text.isEmpty()) text = ex(m_item.extra, "hint");
    if (text.isEmpty()) text = qFromUtf8("该站点未提供简介");
    desc->setText(text);
    lay->addWidget(desc, 1);

    QBoxLayout* btns = qNewBoxLayout(0, QBoxLayout::LeftToRight, 6, 0);
    if (!m_item.webUrl.isEmpty()) {
        QPushButton* web = new QPushButton(qFromUtf8("打开网页"), this);
        QObject::connect(web, SIGNAL(clicked()), this, SLOT(onOpenWeb()));
        btns->addWidget(web, 0);
    }
    QPushButton* cm = new QPushButton(qFromUtf8("查看评论"), this);
    QPushButton* close = new QPushButton(qFromUtf8("关闭"), this);
    QObject::connect(cm, SIGNAL(clicked()), this, SLOT(onComments()));
    QObject::connect(close, SIGNAL(clicked()), this, SLOT(accept()));
    btns->addStretch(1);
    btns->addWidget(cm, 0);
    btns->addWidget(close, 0);
    lay->addLayout(btns);

    resize(560, 420);
}

void MediaDetailDialog::onComments()
{
    m_comments = true;
    accept();
}

void MediaDetailDialog::onOpenWeb()
{
    if (!m_item.webUrl.isEmpty()) qOpenUrl(m_item.webUrl);
}
