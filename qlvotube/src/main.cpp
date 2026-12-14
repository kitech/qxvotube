#include "qlcompat34.h"
#include "mainwindow.h"
#include "translator.h"
#include "appsetup.h"
#include "LimeStyle.h"
#include "ThemeManager.h"
#include "globaluiutil.h"
#include "sharedstatusbar.h"
#include "config.h"
#include "version.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <curl/curl.h>
#ifdef __linux__
#include <dlfcn.h>
#endif
#include <qfile.h>
#include <qstringlist.h>
#ifdef __linux__
#include <malloc.h>
#endif

static QString loadSavedLanguage() {
    return Config::value("uilang");
}

void stbarShowStatusMessage(const QString &msg, int timeout)
{
    if (!SharedStatusBar::instanceExists()) { return; }
    SharedStatusBar::instance()->showMessage(msg, timeout);
}

void stbarShowStatusMessage(const QString &msg, SticonIcon type, int timeout)
{
    if (!SharedStatusBar::instanceExists()) { return; }
    SharedStatusBar::instance()->showMessageTyped(msg, (StatusMessageType)type, timeout);
}

/* 常开:确认实际加载的 libcurl 版本/路径,是否 impersonate fork. */
static void logCurlBuildInfo()
{
    const char* ver = curl_version();
    fprintf(stderr, "[curl] version=%s\n", ver ? ver : "?");

    const curl_version_info_data* vi = curl_version_info(CURLVERSION_NOW);
    if (vi != 0) {
        fprintf(stderr, "[curl] ssl=%s brotli=%s zstd=%s nghttp2=%s quic=%s ares=%s\n",
                vi->ssl_version ? vi->ssl_version : "-",
                vi->brotli_version ? vi->brotli_version : "-",
                vi->zstd_version ? vi->zstd_version : "-",
                vi->nghttp2_version ? vi->nghttp2_version : "-",
                vi->quic_version ? vi->quic_version : "-",
                vi->ares ? vi->ares : "-");
        fprintf(stderr, "[curl] features=0x%x", vi->features);
        if (vi->feature_names != 0) {
            fprintf(stderr, " [");
            for (int i = 0; vi->feature_names[i] != 0; ++i)
                fprintf(stderr, "%s%s", i ? "," : "", vi->feature_names[i]);
            fprintf(stderr, "]");
        }
        fprintf(stderr, "\n");
    }

    const bool isImp = (ver != 0 && strstr(ver, "IMPERSONATE") != 0);
    const char* imp = getenv("CURL_IMPERSONATE");
    const char* impHdr = getenv("CURL_IMPERSONATE_HEADERS");
    const char* libPath = "-";

#ifdef __linux__
    /* dladdr 给出 curl_version 符号实际所在的库,避免 maps 里先出现系统 libcurl. */
    Dl_info di;
    if (dladdr((void*)&curl_version, &di) != 0 && di.dli_fname != 0)
        libPath = di.dli_fname;
#endif

    fprintf(stderr,
            "[curl] lib=%s fork=%s impersonate=%s headers=%s\n",
            libPath, isImp ? "yes" : "no",
            (imp != 0 && imp[0] != 0) ? imp : "(off)",
            (impHdr != 0 && impHdr[0] != 0) ? impHdr : "(default)");
}

#include "app_icon.xpm"

int main(int argc, char* argv[]) {
    /* fork 存在时由库在 curl_easy_init() 后自动应用;
     * HEADERS=no 保留项目自己的 UA/Referer/Cookie. */
    setenv("CURL_IMPERSONATE", "chrome131", 0);
    setenv("CURL_IMPERSONATE_HEADERS", "no", 0);
    logCurlBuildInfo();
#ifdef __linux__
    mallopt(M_MMAP_THRESHOLD, 32768);
    mallopt(M_ARENA_MAX, 2);
#endif
    setenv("QT_IM_MODULE", "xim", true);
    setenv("XMODIFIERS", "@im=fcitx", true);

    bool showVersion = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            showVersion = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: qlvotube [options]\n"
                   "Options:\n"
                   "  -v, --version    Show version and exit\n"
                   "  -h, --help       Show this help\n");
            return 0;
        }
    }

    QApplication app(argc, argv);
#ifndef QT3_BUILD
    app.setApplicationVersion(APP_VERSION);
#endif

    /* 二期同步:argv 位置参数=多文件导入(跳过选项;文件须存在) */
    QStringList mediaFiles;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' || argv[i][0] == '\0')
            continue;
        if (QFile::exists(QString::fromLocal8Bit(argv[i])))
            mediaFiles << QString::fromLocal8Bit(argv[i]);
    }

    if (showVersion) {
        printf("qlvotube %s\n", APP_VERSION);
        return 0;
    }

    QtappSetup::setup(app);
    app.setStyle(new LimeStyle);
    ThemeManager::setStyle("qtFusion", true);

    QString savedLang = loadSavedLanguage();
    if (savedLang.isEmpty()) savedLang = "zh-CN";

    Translator::instance().addTranslationPath(app.applicationDirPath() + "/../lang");
    Translator::instance().addTranslationPath(app.applicationDirPath() + "/lang");
    Translator::instance().loadLanguage(savedLang);
    QtappSetup::installQtTranslations(savedLang);

    QtappSetup::setQuitOnExit(false);

    MainWindow window;
    if (!mediaFiles.isEmpty())
        window.setAutoplayFiles(mediaFiles);
    qSetAppIcon(app_icon);
    qSetWindowTitle(&window, _("app_title"));
    window.show();
    qSetAppIcon(app_icon);
    if (!mediaFiles.isEmpty())
        window.startAutoplayFiles();

    QtappSetup::setQuitOnExit(true);

    return app.exec();
}
