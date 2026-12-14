#ifndef VIDEOCACHE_H
#define VIDEOCACHE_H

#include "qlcompat34.h"
#include <qstring.h>
#include <qmap.h>
#include <pthread.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <functional>

struct VideoCacheEntry {
    QString id;
    QString quality;
    bool audioOnly;
    QString provider;
    QString kind;      /* progressive/hls */
    qint64 totalSize;  /* content length, -1 unknown */
    qint64 cachedSize;
    bool completed;
    qint64 accessedAt;
    QString lastUrl;
    QString referer;
    QString userAgent;
    QString proxy;
    int blockSize;
    qint64 lastValidated;   /* 上次确认源内容有效的时间(ms), 用于 TTL */
    QString prefix;         /* 磁盘文件名前缀(唯一, 防清洗碰撞) */
};

class VideoCache {
public:
    static VideoCache* instance();

    bool enabled() const;
    void setEnabled(bool on);
    qint64 maxBytes() const;
    void setMaxBytes(qint64 v);
    qint64 usedBytes() const;
    /* 命中统计: hits=本地命中次数, misses=回源次数, hitBytes=命中字节. */
    void stats(qint64* hits, qint64* misses, qint64* hitBytes) const;
    /* 清空未被播放占用的条目, 返回释放字节数(设置页按钮). */
    qint64 clearAll();
    /* 下载成品入缓存(命中优化): 完整文件导入为已完成条目. */
    bool importCompleted(const QString& provider, const QString& videoId,
                         const QString& quality, bool audioOnly,
                         const QString& filePath);
    /* 诊断: 内存计数(QLVOTUBE_MEMLOG 用). */
    QString debugStats() const;
    /* 源地址失效(403/404/410)时回调;在连接线程触发, 回调需自行跨线程投递. */
    void setOriginStaleCb(std::function<void(const QString& key)> cb);
    /* 播放时发现“缓存成品”明显短于预期: 丢弃该条目(仅 completed 时生效). */
    bool invalidateCompletedEntry(const QString& provider, const QString& videoId,
                                  const QString& quality, bool audioOnly);

    /* 启动代理(只读 index.meta,不扫描目录). */
    bool ensureStarted(const QString& dataDir);
    void stop();

    /* 为播放注册一个可缓存 URL,返回本地代理 URL;不可缓存则返回原 URL. */
    QString proxyUrlFor(const QString& provider, const QString& videoId,
                        const QString& quality, bool audioOnly,
                        const QString& originUrl, const QString& referer,
                        const QString& userAgent, const QString& proxy);

    /* 403/过期时刷新同一条目的源 URL. */
    void updateOriginUrl(const QString& provider, const QString& videoId,
                         const QString& quality, bool audioOnly,
                         const QString& originUrl);

    QString cacheDir() const { return m_cacheDir; }

private:
    VideoCache();
    ~VideoCache();
    VideoCache(const VideoCache&);
    VideoCache& operator=(const VideoCache&);

    QString makeKey(const QString& id, const QString& quality, bool audioOnly) const;
    QString sanitizeName(const QString& s) const;
    QString itemPrefix(const QString& id, const QString& quality, bool audioOnly) const;
    QString prefixOf(const VideoCacheEntry& e) const;
    QString uniquePrefixLocked(const QString& base) const;
    QString itemPath(const QString& prefix, const QString& ext) const;
    void loadIndex();
    void saveIndexLocked();
    VideoCacheEntry* findEntryLocked(const QString& key);
    void upsertEntryLocked(const VideoCacheEntry& e);
    void evictIfNeededLocked(qint64 needBytes);
    void removeEntryFilesLocked(const QString& key);
    bool readMapLocked(const QString& prefix, std::vector<unsigned char>& bits, int& blockCount);
    bool writeMapLocked(const QString& prefix, const std::vector<unsigned char>& bits, int blockCount);
    bool hasBlock(const std::vector<unsigned char>& bits, int block) const;
    void setBlock(std::vector<unsigned char>& bits, int block);

    /* ── HLS(VOD) ── */
    struct HlsSub {
        QString entryKey;
        QString kind;      /* playlist/segment/key/init */
        QString url;
        int playlistId;
        int index;
        qint64 rangeStart; /* -1: 无 */
        qint64 rangeEnd;
    };
    bool isHlsUrl(const QString& url) const;
    void serveHlsRequest(int fd, const QString& target,
                         const QString& rangeHeader, bool headOnly);
    void serveHlsPlaylist(int fd, const HlsSub& sub, const VideoCacheEntry& entry,
                          const QString& cacheDir, const QString& prefix, bool headOnly);
    void serveHlsResource(int fd, const HlsSub& sub, const VideoCacheEntry& entry,
                          const QString& cacheDir, const QString& prefix, bool headOnly);
    void invalidateHlsVariant(const QString& cacheDir, const QString& prefix,
                              int playlistId, const QString& entryKey);
    bool serveHlsCachedFile(int fd, const QString& finalPath, const QString& mapPrefix,
                            int idx, bool headOnly);
    pthread_mutex_t* acquireSegLock(const QString& name);
    void releaseSegLock(const QString& name, pthread_mutex_t* mu);
    bool fetchHlsToMemory(const VideoCacheEntry& e, const QString& url,
                          QByteArray* body, QString* effectiveUrl, QString* contentType);

    static void* serverThreadMain(void* arg);
    static void* connThreadMain(void* arg);
    void serverLoop();
    void handleClient(int fd);
    void beginConn();
    void endConn();
    bool proxyOneRequest(int fd, const QString& token, const QString& rangeHeader,
                         bool headOnly);
    QString lookupOriginLocked(const QString& token, VideoCacheEntry& out, QString& keyOut);

    bool m_enabled;
    qint64 m_maxBytes;
    qint64 m_ttlMs;      /* 0 = 永不过期 */
    qint64 m_usedBytes;
    qint64 m_hits;      /* 命中次数/字节, 回源次数(设置页展示) */
    qint64 m_misses;
    qint64 m_hitBytes;
    QString m_cacheDir;
    bool m_started;
    int m_listenFd;
    int m_port;
    volatile bool m_stop;

    pthread_t m_thread;
    pthread_mutex_t m_mu;

    /* 每连接一线程: 播放器(HLS http_multiple)会并行开连接. */
    pthread_mutex_t m_connMu;
    pthread_cond_t m_connCond;
    int m_activeConns;

    QMap<QString, VideoCacheEntry> m_entries; /* key=id|quality|av/ao */
    QMap<QString, QString> m_tokens;          /* token -> key */
    QMap<QString, QString> m_tokenUrls;        /* token -> current origin url */
    QMap<QString, HlsSub> m_hlsSubs;          /* <prefix>/<rel> -> 子资源(内存) */
    QString m_hlsSalt;                        /* 进程内随机盐, 防本机枚举 */
    QMap<QString, pthread_mutex_t*> m_segLocks; /* 分片路径 -> 下载互斥(去重) */
    QMap<QString, int> m_segLockRefs;           /* 分片路径 -> 引用计数 */
    int m_nextToken;
    std::function<void(const QString& key)> m_originStaleCb; /* 源地址失效通知 */
};

#endif // VIDEOCACHE_H
