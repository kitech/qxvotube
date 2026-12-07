#include "fav_store.h"
#include "common/qcjson.h"
#include "cJSON.h"

#include <qdir.h>
#include <stdio.h>
#include <string>

using namespace qxv;

namespace {

QString dirPath()
{
#ifdef QT3_BUILD
    return QDir::homeDirPath() + qFromUtf8("/.config/qlvotube");
#else
    return QDir::homePath() + qFromUtf8("/.config/qlvotube");
#endif
}

QString filePath() { return dirPath() + qFromUtf8("/favorites.json"); }

bool writeAll(const QString& path, const std::string& data)
{
    FILE* f = fopen(qToUtf8(path).data(), "wb");
    if (f == 0) return false;
    const size_t n = fwrite(data.data(), 1, data.size(), f);
    fclose(f);
    return n == data.size();
}

std::string readAll(const QString& path)
{
    std::string out;
    FILE* f = fopen(qToUtf8(path).data(), "rb");
    if (f == 0) return out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return out;
}

} // namespace

namespace fav_store {

QString keyOf(const QString& provider, const QString& id)
{
    return provider + qFromUtf8("\n") + id;
}

bool load(std::vector<FavVideo>* out)
{
    if (out == 0) return false;
    out->clear();
    const std::string raw = readAll(filePath());
    if (raw.empty()) return true;
    cJSON* root = cJSON_Parse(raw.data());
    if (root == 0) return false;
    cJSON* items = cJSON_GetObjectItem(root, "items");
    if (cJSON_IsArray(items)) {
        for (int i = 0; i < jsize(items); ++i) {
            const cJSON* it = jat(items, i);
            if (it == 0) continue;
            FavVideo v;
            v.provider = jstr(it, "provider");
            v.id = jstr(it, "id");
            v.title = jstr(it, "title");
            v.author = jstr(it, "author");
            v.cover = jstr(it, "cover");
            v.durationMs = jint(it, "durationMs", 0);
            v.webUrl = jstr(it, "webUrl");
            if (v.provider.isEmpty() || v.id.isEmpty()) continue;
            out->push_back(v);
        }
    }
    cJSON_Delete(root);
    return true;
}

static void ensureDir(const QString& path)
{
    QDir d(path);
    if (d.exists()) return;
#ifdef QT3_BUILD
    /* Qt3 无 mkpath,逐级 mkdir */
    QString p = path;
    QString acc;
    int i = 0;
    while (i < (int)p.length()) {
        int j = p.find(QChar('/'), i);
        QString part;
        if (j < 0) { part = p.mid(i); i = p.length(); }
        else { part = p.mid(i, j - i); i = j + 1; }
        if (part.isEmpty()) {
            if (j == 0) acc = qFromUtf8("/");
            continue;
        }
        if (acc.isEmpty()) acc = part;
        else if (acc == qFromUtf8("/")) acc = acc + part;
        else acc = acc + qFromUtf8("/") + part;
        QDir dd(acc);
        if (!dd.exists()) dd.mkdir(acc);
    }
#else
    d.mkpath(path);
#endif
}

bool save(const std::vector<FavVideo>& items)
{
    ensureDir(dirPath());
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    cJSON_AddItemToObject(root, "items", arr);
    for (size_t i = 0; i < items.size(); ++i) {
        const FavVideo& v = items[i];
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "provider", qToUtf8(v.provider).data());
        cJSON_AddStringToObject(o, "id", qToUtf8(v.id).data());
        cJSON_AddStringToObject(o, "title", qToUtf8(v.title).data());
        cJSON_AddStringToObject(o, "author", qToUtf8(v.author).data());
        cJSON_AddStringToObject(o, "cover", qToUtf8(v.cover).data());
        cJSON_AddNumberToObject(o, "durationMs", (double)v.durationMs);
        cJSON_AddStringToObject(o, "webUrl", qToUtf8(v.webUrl).data());
        cJSON_AddItemToArray(arr, o);
    }
    char* raw = cJSON_Print(root);
    std::string data = raw ? std::string(raw) : std::string("{}");
    if (raw) cJSON_free(raw);
    cJSON_Delete(root);
    return writeAll(filePath(), data);
}

bool contains(const QString& provider, const QString& id)
{
    std::vector<FavVideo> items;
    if (!load(&items)) return false;
    const QString k = keyOf(provider, id);
    for (size_t i = 0; i < items.size(); ++i)
        if (keyOf(items[i].provider, items[i].id) == k) return true;
    return false;
}

bool addOrUpdate(const FavVideo& item)
{
    if (item.provider.isEmpty() || item.id.isEmpty()) return false;
    std::vector<FavVideo> items;
    load(&items);
    const QString k = keyOf(item.provider, item.id);
    std::vector<FavVideo> out;
    out.push_back(item); /* 最新在前,去重 */
    for (size_t i = 0; i < items.size(); ++i) {
        if (keyOf(items[i].provider, items[i].id) == k) continue;
        out.push_back(items[i]);
    }
    return save(out);
}

bool remove(const QString& provider, const QString& id)
{
    std::vector<FavVideo> items;
    load(&items);
    const QString k = keyOf(provider, id);
    std::vector<FavVideo> out;
    bool changed = false;
    for (size_t i = 0; i < items.size(); ++i) {
        if (keyOf(items[i].provider, items[i].id) == k) { changed = true; continue; }
        out.push_back(items[i]);
    }
    if (!changed) return true;
    return save(out);
}

} // namespace fav_store
