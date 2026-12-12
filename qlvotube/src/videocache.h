#ifndef VIDEOCACHE_H
#define VIDEOCACHE_H

#include "qlcompat34.h"
#include <qstring.h>
#include <qmap.h>
#include <pthread.h>
#include <stdint.h>
#include <string>
#include <vector>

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
};

class VideoCache {
public:
    static VideoCache* instance();

    bool enabled() const;
    void setEnabled(bool on);
    qint64 maxBytes() const;
    void setMaxBytes(qint64 v);
    qint64 usedBytes() const;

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
    qint64 m_usedBytes;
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
    int m_nextToken;
};

#endif // VIDEOCACHE_H
