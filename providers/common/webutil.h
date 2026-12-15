#pragma once
// 抓取型 provider 共用的小工具: URL 编码 / HTML 实体解码 / 去标签。
// 纯字符串处理, 不引入任何 Qt5+ 专有 API(Qt3/Qt4/Qt6 同码)。
#include "compat.h"

namespace qxv {

/* UTF-8 URL 编码(保留 RFC 3986 unreserved)。
 * Qt3 的 QByteArray size 含尾 NUL, 按 strlen 取有效长度。 */
inline QString urlEncode(const QString& s)
{
    const QByteArray b = qToUtf8(s);
    static const char* hex = "0123456789ABCDEF";
    const char* p = b.data();
    const int n = (int)::strlen(p);
    QString out;
    for (int i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)p[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '-' || c == '_'
            || c == '.' || c == '~') {
            out += QChar((char)c);
        } else {
            out += QChar('%');
            out += QChar(hex[c >> 4]);
            out += QChar(hex[c & 0x0f]);
        }
    }
    return out;
}

/* HTML 实体解码:常用命名实体 + 数字实体(十进制/十六进制)。 */
inline QString htmlDecode(const QString& s)
{
    if (qIndexOf(s, qFromUtf8("&")) < 0) return s;
    QString out;
    for (int i = 0; i < (int)s.length(); ++i) {
        const QChar c = s[i];
        if (c != QChar('&')) { out += c; continue; }
        const int semi = qIndexOf(s, qFromUtf8(";"), i + 1);
        if (semi < 0 || semi - i > 10) { out += c; continue; }
        const QString ent = s.mid(i + 1, semi - i - 1);
        QString rep;
        if      (ent == qFromUtf8("amp"))  rep = qFromUtf8("&");
        else if (ent == qFromUtf8("lt"))   rep = qFromUtf8("<");
        else if (ent == qFromUtf8("gt"))   rep = qFromUtf8(">");
        else if (ent == qFromUtf8("quot")) rep = qFromUtf8("\"");
        else if (ent == qFromUtf8("apos")) rep = qFromUtf8("'");
        else if (ent == qFromUtf8("nbsp")) rep = qFromUtf8(" ");
        else if (ent.length() > 1 && ent[0] == QChar('#')) {
            int code = 0;
            const bool hexNum = (ent[1] == QChar('x') || ent[1] == QChar('X'));
            int k = hexNum ? 2 : 1;
            bool bad = (k >= (int)ent.length());
            for (; k < (int)ent.length() && !bad; ++k) {
                /* 全 UTF-16 码元比较, 不用 latin1 转换。 */
                const ushort uc = ent[k].unicode();
                int v = -1;
                if (uc >= '0' && uc <= '9') v = uc - '0';
                else if (hexNum && uc >= 'a' && uc <= 'f') v = uc - 'a' + 10;
                else if (hexNum && uc >= 'A' && uc <= 'F') v = uc - 'A' + 10;
                if (v < 0) { bad = true; break; }
                code = code * (hexNum ? 16 : 10) + v;
                if (code > 0x10FFFF) { bad = true; break; }
            }
            if (!bad && code > 0) rep = QChar((ushort)code);
        }
        if (rep.isEmpty()) { out += c; continue; }
        out += rep;
        i = semi;
    }
    return out;
}

/* 去 HTML 标签 → 纯文本(实体解码 + 空白折叠)。 */
inline QString stripTags(const QString& s)
{
    QString out;
    bool inTag = false;
    for (int i = 0; i < (int)s.length(); ++i) {
        const QChar c = s[i];
        if (c == QChar('<')) { inTag = true; continue; }
        if (c == QChar('>')) { inTag = false; out += QChar(' '); continue; }
        if (!inTag) out += c;
    }
    return qTrim(htmlDecode(out));
}

/* 取 `attr="value"` 的属性值。 */
inline QString attrOf(const QString& block, const QString& attr)
{
    const QString pat = attr + qFromUtf8("=\"");
    const int p = qIndexOf(block, pat);
    if (p < 0) return QString();
    const int st = p + pat.length();
    const int en = qIndexOf(block, qFromUtf8("\""), st);
    if (en < 0) return QString();
    return block.mid(st, en - st);
}

/* attr 所在标签的 '>' 之后、closeTag 之前的文本并去标签(取链接/元素文字)。 */
inline QString textAfterAttr(const QString& block, const QString& attr,
                             const QString& closeTag)
{
    const int p = qIndexOf(block, attr);
    if (p < 0) return QString();
    const int gt = qIndexOf(block, qFromUtf8(">"), p);
    if (gt < 0) return QString();
    const int en = qIndexOf(block, closeTag, gt);
    if (en < 0) return QString();
    return stripTags(block.mid(gt + 1, en - gt - 1));
}

} // namespace qxv
