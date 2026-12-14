#include "runtime_bootstrap.h"

#include "app_logger.h"
#include "archive.h"
#include "download_dialog.h"
#include "downloader.h"

#include <QApplication>
#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTimer>

namespace {

/// 便携版 JDK 主版本号(与 native-obfuscator 的运行要求一致)
constexpr int kJavaMajorVersion = 25;

const char *kReleaseApiUrl =
    "https://api.github.com/repos/xiaofanforfabric/native-obfuscator/releases/latest";
const char *kReleasePageUrl =
    "https://github.com/xiaofanforfabric/native-obfuscator/releases";
/// GitHub API 不可达(限流/断网)时的兜底版本,该标签已确认释放过资产。
///
/// ⚠️ 必须随新版一起更新:依赖包与 AntiHackerX 是分开发版的,停在旧标签
/// 会让断网用户拿到没有"加载器/隐藏类名随机化"的旧版 —— 两个加壳插件
/// 装在同一台服务器上就会 LinkageError。
const char *kFallbackReleaseTag = "v1.4.8";

/// jar-obfuscator 的资产名。
///
/// ⚠️ 这个名字必须与打包器在磁盘上查找的**逐字一致**
/// (packer_pipeline.cpp 找的是 `libs/jar-obfuscator-2.0.1-jar-with-dependencies.jar`)。
/// 上游 pom 的版本号变了就得两边一起改,否则症状是"依赖明明下好了,打包却说找不到"。
const char *kJarObfuscatorAsset = "jar-obfuscator-2.0.1-jar-with-dependencies.jar";

/// jar-obfuscator 与 AntiHackerX 在**同一个仓库**发版:每次 Release 都把 CI
/// 从源码构建的 fork fat jar 作为资产一起上传。
const char *kJarObfuscatorReleaseRoot =
    "https://github.com/H3K4-top/AntiHackerX/releases";

/// 控制流平坦化工具链的资产名。
///
/// 里面是两样东西(打包成一个 zip,避免两次下载与两次失败重试):
///   llvm17/opt        LLVM 17 的 opt(约 114MB,已 strip)
///   AhxFlattening.so  平坦化 pass 插件(约 61KB)
///
/// <h3>为什么必须与 zig 的 LLVM 版本严格对应</h3>
///
/// zig 产出的 bitcode 是**带版本号**的二进制格式,低版本 LLVM 读不了高版本
/// 写的东西。zig 0.12 内嵌 LLVM 17,所以这里必须是 LLVM 17 的 opt:
///
///   zig 0.12 (LLVM 17) → bitcode 格式 17 → opt-17 能读
///   zig 0.16 (LLVM 21) → bitcode 格式 21 → opt-17 报
///       Unknown attribute kind (102) (Producer: 'LLVM21.1.0'
///                                      Reader: 'LLVM 17.0.6')
///
/// 换 zig 版本就得同步换这个包。
const char *kFlatteningToolchainAsset = "ahx-flattening-llvm17.zip";

/// 反编译器对抗(nullfuscator)的资产名。
///
/// ⚠️ 必须与 packer_pipeline.cpp 查找的路径**逐字一致**
/// (那边找的是 `libs/nullfuscator-0.2.6.jar`)。上游版本变了就两边一起改,
/// 否则症状是"依赖下好了,但打包说找不到"。
///
/// 这个 jar 不随 AntiHackerX 仓库发版(是第三方 kotl1n/nullfuscator),
/// 所以由 CI 从上游下载后**作为本仓库 Release 资产一起上传** —— 这样
/// 用户机器上只需要访问 github.com/H3K4-top/AntiHackerX 一个地方。
const char *kNullfuscatorAsset = "nullfuscator-0.2.6.jar";

/// 平坦化工具链的下载地址:与 jar-obfuscator 一样取"最新发行版"里的资产,
/// 发新版本后这里不用改。
QString flatteningToolchainLatestUrl() {
    return QString("%1/latest/download/%2")
        .arg(QString::fromLatin1(kJarObfuscatorReleaseRoot),
             QString::fromLatin1(kFlatteningToolchainAsset));
}

/// nullfuscator 的下载地址(同一条规则)。
QString nullfuscatorLatestUrl() {
    return QString("%1/latest/download/%2")
        .arg(QString::fromLatin1(kJarObfuscatorReleaseRoot),
             QString::fromLatin1(kNullfuscatorAsset));
}

/// ⚠️ GitHub 的下载路径有**两种形状,`latest` 的位置不一样**,极容易写错:
///
///   指定标签  : `<root>/download/<标签>/<资产名>`      例 .../download/v2.0.0/x.jar
///   最新发行版: `<root>/latest/download/<资产名>`      ← latest 在 download **之前**
///
/// 写成 `<root>/download/latest/<资产名>` 是 **404**(已实测)。用"最新发行版"
/// 这种形状的好处是:**发新版本后这里一个字都不用改**,也不用查 API(没有限流)。
QString jarObfuscatorLatestUrl() {
    return QString("%1/latest/download/%2")
        .arg(QString::fromLatin1(kJarObfuscatorReleaseRoot),
             QString::fromLatin1(kJarObfuscatorAsset));
}

/// 由标签推出分发包的下载地址(资产命名规律:native-obfuscator-<tag>.zip)
QString releaseZipUrlForTag(const QString &tag) {
    return QString("%1/download/%2/native-obfuscator-%2.zip")
        .arg(QString::fromLatin1(kReleasePageUrl), tag);
}

/// 粗略但足够可靠的产物校验,专拦"下载到 404 页面 / 半截文件"这类东西。
///
/// 为什么需要:这类失败在下载环节看起来是"成功"的,要到打包阶段才炸,
/// 而那时的报错完全指不到下载环节 —— 又得从头查一遍。
bool looksLikeZipArchive(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const qint64 size = file.size();
    // fat jar 约 850 KB;GitHub 的 404 页面只有几十 KB
    if (size < 200 * 1024) {
        return false;
    }
    // ZIP 的"中央目录结束记录"签名 PK\x05\x06(带注释时不在末尾,所以扫尾部一小段)
    const qint64 window = qMin<qint64>(size, 1024);
    if (!file.seek(size - window)) {
        return false;
    }
    return file.read(window).contains(QByteArrayLiteral("PK\x05\x06"));
}

/// 标签 `v1.4.8` → `1.4.8`,先归一化才能和 jar 自己报的版本号比较
QString versionFromTag(const QString &tag) {
    QString version = tag.trimmed();
    if (version.startsWith(QLatin1Char('v'), Qt::CaseInsensitive)) {
        version.remove(0, 1);
    }
    return version;
}

/// 便携版 Java 的下载地址(Adoptium Temurin,开源且允许再分发)
///
/// 这个 API 会 307 跳 GitHub,再 302 跳到 release-assets.githubusercontent.com,
/// 所以下载器必须允许跟随重定向。
QString adoptiumDownloadUrl() {
#if defined(Q_OS_WIN)
    const QString osName = QStringLiteral("windows");
#elif defined(Q_OS_MACOS)
    const QString osName = QStringLiteral("mac");
#else
    const QString osName = QStringLiteral("linux");
#endif

    const QString arch = QSysInfo::currentCpuArchitecture();
    const QString archName =
        arch.contains(QStringLiteral("arm"), Qt::CaseInsensitive) ||
                arch.contains(QStringLiteral("aarch64"), Qt::CaseInsensitive)
            ? QStringLiteral("aarch64")
            : QStringLiteral("x64");

    return QString("https://api.adoptium.net/v3/binary/latest/%1/ga/%2/%3/jdk/hotspot/normal/eclipse?project=jdk")
        .arg(kJavaMajorVersion)
        .arg(osName, archName);
}

/// 便携版 Java 压缩包的扩展名(Windows 是 zip,其余是 tar.gz)
QString archiveSuffixForCurrentPlatform() {
#if defined(Q_OS_WIN)
    return QStringLiteral(".zip");
#else
    return QStringLiteral(".tar.gz");
#endif
}

// ─────────────────────────── 便携版 C++ 工具链(zig) ───────────────────────────

/// 受支持的 zig 版本。**必须是 0.12**。
///
/// <h3>为什么钉死而不是取最新</h3>
///
/// zig 内嵌的 LLVM 版本决定了它产出的 bitcode 格式,而控制流平坦化
/// 用的是独立的 LLVM 17 `opt`:
///
///     zig 0.12 → LLVM 17 → bitcode 格式 17 → opt-17 能读
///     zig 0.16 → LLVM 21 → bitcode 格式 21 → opt-17 报
///         Unknown attribute kind (102) (Producer: 'LLVM21.1.0'
///                                        Reader: 'LLVM 17.0.6')
///
/// 这条约束无法靠"读最新版"来满足 —— 之前就是取了 index.json 里的
/// 最新版,结果拿到的 0.16 让平坦化静默降级成普通编译,用户只看到
/// 一行"跳过",完全不知道防护没生效。
///
/// 交叉编译能力不受影响:0.12 同样自带 mingw 与 glibc 的 sysroot,
/// 照样能出 x64-windows.dll / x64-linux.so。
const char *kZigSupportedVersion = "0.12.0";

// 可用的镜像站列表(按响应速度排序)
struct ZigMirror {
    const char *name;        // 显示名称
    const char *indexUrl;    // index.json 地址
    const char *baseUrl;     // 下载基础 URL
};

static const ZigMirror kZigMirrors[] = {
    {"官方源 (ziglang.org)", "https://ziglang.org/download/index.json", "https://ziglang.org/download"},
    {"Linus 镜像 (最快)", "https://zig.linus.dev/zig/index.json", "https://zig.linus.dev/zig"},
    {"BCR 镜像", "https://zig.bcr.ist/index.json", "https://zig.bcr.ist"},
    {"Vortan 镜像", "https://zig.vortan.dev/zig/index.json", "https://zig.vortan.dev/zig"},
};

/// 当前平台在 zig 索引里的键名
QString zigPlatformKey() {
    const QString arch = QSysInfo::currentCpuArchitecture();
    const bool arm =
        arch.contains(QStringLiteral("arm"), Qt::CaseInsensitive) ||
        arch.contains(QStringLiteral("aarch64"), Qt::CaseInsensitive);
#if defined(Q_OS_WIN)
    return arm ? QStringLiteral("aarch64-windows") : QStringLiteral("x86_64-windows");
#elif defined(Q_OS_MACOS)
    return arm ? QStringLiteral("aarch64-macos") : QStringLiteral("x86_64-macos");
#else
    return arm ? QStringLiteral("aarch64-linux") : QStringLiteral("x86_64-linux");
#endif
}

/// 由版本号推出 zig 分发包的下载地址(支持镜像源)
QString zigTarballUrlForVersion(const QString &version, int mirrorIndex = 0) {
    const QString key = zigPlatformKey();
    const QString suffix =
#if defined(Q_OS_WIN)
        QStringLiteral("zip");
#else
        QStringLiteral("tar.xz");
#endif
    
    // 根据镜像索引选择下载源
    const ZigMirror &mirror = kZigMirrors[mirrorIndex];

    // ⚠ zig 分发包的命名规则**随版本变过**,不能用一种格式套所有版本:
    //
    //   ≤ 0.14.x :  zig-{os}-{arch}-{ver}.{suffix}
    //               例 zig-linux-x86_64-0.12.0.tar.xz   ← OS 在前
    //   ≥ 0.15.x :  zig-{arch}-{os}-{ver}.{suffix}
    //               例 zig-x86_64-linux-0.16.0.tar.xz   ← 架构在前
    //
    // 我们固定用 0.12.0(LLVM 17,见 kZigSupportedVersion),所以必须走
    // 旧格式。之前只按新格式拼,0.12 的 URL 全是 404 ——
    // 现象是"版本固定生效了但永远下不下来",很容易误判成镜像挂了。
    const int major = version.section(QLatin1Char('.'), 0, 0).toInt();
    const int minor = version.section(QLatin1Char('.'), 1, 1).toInt();
    const bool archFirst = (major > 0) || (minor >= 15);

    const QString fileName =
            archFirst
                    ? QStringLiteral("zig-%1-%2.%3").arg(key, version, suffix)
                    : QStringLiteral("zig-%1-%2-%3.%4")
                              .arg(key.section(QLatin1Char('-'), 1),   // os
                                   key.section(QLatin1Char('-'), 0, 0), // arch
                                   version, suffix);

    return QStringLiteral("%1/%2/%3")
            .arg(QString::fromLatin1(mirror.baseUrl), version, fileName);
}

/// 便携版 C++ 工具链压缩包的扩展名
QString zigArchiveSuffix() {
#if defined(Q_OS_WIN)
    return QStringLiteral(".zip");
#else
    return QStringLiteral(".tar.xz");
#endif
}

/// Windows 交叉编译所需的 jni_md.h。
///
/// Linux/macOS 的 JDK 只带本机平台的 jni_md.h(`include/linux/`),
/// 交叉编译 Windows 目标时必须另外提供 `include/win32/` 那一份。
/// 这里内嵌现代 OpenJDK 的 win32 版本(内容极少且 ABI 长期稳定)。
const char *kWin32JniMdContent =
    "#ifndef _JAVASOFT_JNI_MD_H_\n"
    "#define _JAVASOFT_JNI_MD_H_\n"
    "/* 由 AntiHackerX 生成:现代 OpenJDK 的 win32 版本。\n"
    " * 本机 JDK 只带所在平台的 jni_md.h,交叉编译 Windows 目标时需要这一份。 */\n"
    "#define JNIEXPORT __declspec(dllexport)\n"
    "#define JNIIMPORT __declspec(dllimport)\n"
    "#define JNICALL __stdcall\n"
    "typedef long jint;\n"
    "typedef __int64 jlong;\n"
    "typedef signed char jbyte;\n"
    "#endif\n";

/// 同步 GET 一个小体积文本/JSON 资源(GitHub API 用)。
///
/// timeoutMs 可调:单纯做更新检查时用短超时,避免离线启动干等半分钟。
bool blockingHttpGet(const QUrl &url, const QByteArray &accept, QByteArray *bodyOut,
                     QString *errorOut, int timeoutMs = 30000) {
    QNetworkAccessManager manager;
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QVariant::fromValue(QNetworkRequest::NoLessSafeRedirectPolicy));
    request.setMaximumRedirectsAllowed(20);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QString("%1/%2 (Qt)")
                          .arg(QApplication::applicationName(),
                               QApplication::applicationVersion()));
    request.setRawHeader("Accept", accept);
    request.setTransferTimeout(timeoutMs);

    QNetworkReply *reply = manager.get(request);
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();

    const QNetworkReply::NetworkError netError = reply->error();
    const QString netErrorText = reply->errorString();
    const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

    // 超时被 abort 时设备已经关闭,直接 readAll() 会刷警告
    QByteArray data;
    if (reply->isOpen()) {
        data = reply->readAll();
    }
    reply->deleteLater();

    if (netError != QNetworkReply::NoError) {
        if (errorOut) {
            *errorOut = QString("网络错误: %1").arg(netErrorText);
        }
        return false;
    }
    if (httpStatus >= 400) {
        if (errorOut) {
            *errorOut = QString("服务器返回 HTTP %1").arg(httpStatus);
        }
        return false;
    }

    *bodyOut = data;
    return true;
}

/// 目录是否可写(用于决定把便携运行时放哪)
bool isWritableDirectory(const QString &path) {
    QDir dir(path);
    if (!dir.exists()) {
        return false;
    }
    const QString probe = dir.filePath(QStringLiteral(".write-probe-%1").arg(QCoreApplication::applicationPid()));
    QFile file(probe);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    file.close();
    QFile::remove(probe);
    return true;
}

} // namespace

RuntimeBootstrap::RuntimeBootstrap(QWidget *parent)
    : QObject(parent),
      m_parent(parent) {
}

QString RuntimeBootstrap::javaExecutableName() {
#if defined(Q_OS_WIN)
    return QStringLiteral("java.exe");
#else
    return QStringLiteral("java");
#endif
}

QString RuntimeBootstrap::bundledJavaExecutable(const QString &root) {
    return QDir(root).filePath(QString("java/bin/") + javaExecutableName());
}

QString RuntimeBootstrap::jarPathForRoot(const QString &root) {
    return QDir(root).filePath(QStringLiteral("libs/native-obfuscator.jar"));
}

QString RuntimeBootstrap::jarObfuscatorPathForRoot(const QString &root) {
    return QDir(root).filePath(QStringLiteral("libs/")
                               + QString::fromLatin1(kJarObfuscatorAsset));
}

QString RuntimeBootstrap::flatteningToolchainPathForRoot(const QString &root) {
    return QDir(root).filePath(QStringLiteral("libs/llvm17/opt"));
}

QString RuntimeBootstrap::nullfuscatorPathForRoot(const QString &root) {
    return QDir(root).filePath(QStringLiteral("libs/")
                               + QString::fromLatin1(kNullfuscatorAsset));
}

QString RuntimeBootstrap::flatteningPluginPathForRoot(const QString &root) {
    return QDir(root).filePath(QStringLiteral("libs/AhxFlattening.so"));
}

QString RuntimeBootstrap::zigRootForRoot(const QString &root) {
    return QDir(root).filePath(QStringLiteral("libs/zig"));
}

QString RuntimeBootstrap::zigExecutable(const QString &root) {
#if defined(Q_OS_WIN)
    return QDir(zigRootForRoot(root)).filePath(QStringLiteral("zig.exe"));
#else
    return QDir(zigRootForRoot(root)).filePath(QStringLiteral("zig"));
#endif
}

QString RuntimeBootstrap::zigCompilerWrapper(const QString &root, bool cxx) {
#if defined(Q_OS_WIN)
    const QString name = cxx ? QStringLiteral("cxx.bat") : QStringLiteral("cc.bat");
#else
    const QString name = cxx ? QStringLiteral("cxx") : QStringLiteral("cc");
#endif
    return QDir(zigRootForRoot(root)).filePath(name);
}

QString RuntimeBootstrap::zigWin32JniMdPath(const QString &root) {
    return QDir(zigRootForRoot(root)).filePath(QStringLiteral("jni/win32/jni_md.h"));
}

/**
 * 已安装的 zig 是否就是受支持的那个版本。
 *
 * <p>为什么非要校验:就绪判定原先只看文件是否存在,于是装过一次 0.16
 * 就永远认为是"已就绪",再也不会换成 0.12 —— 而 0.16 的 LLVM 21 产出
 * 的 bitcode 交给 opt-17 会直接报 {@code Unknown attribute kind}。
 * 结果是平坦化静默降级成普通编译,防护形同虚设,用户却只看到一行"跳过"。</p>
 *
 * <p>{@code zig version} 的输出就是一行版本号(如 {@code 0.12.0}),
 * 这里只比较前两段 —— zig 对补丁号不敏感,而 0.12.x 都基于 LLVM 17,
 * 对 bitcode 格式而言是等价的,不该因为补丁号不同就重下 44MB。</p>
 */
bool RuntimeBootstrap::zigVersionMatches(const QString &zigExe,
                                         const QString &expected,
                                         QString *reasonOut) {
    QProcess proc;
    proc.setProgram(zigExe);
    proc.setArguments({ QStringLiteral("version") });
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start();
    if (!proc.waitForStarted(10000)) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("无法执行 zig 版本查询:%1").arg(proc.errorString());
        }
        return false;
    }
    if (!proc.waitForFinished(15000)) {
        proc.kill();
        proc.waitForFinished(2000);
        if (reasonOut) {
            *reasonOut = QStringLiteral("zig 版本查询超时");
        }
        return false;
    }

    const QString out = QString::fromUtf8(proc.readAll()).trimmed();
    auto majorMinor = [](const QString &v) {
        const QStringList parts = v.split(QLatin1Char('.'));
        return parts.size() >= 2 ? parts.mid(0, 2).join(QLatin1Char('.')) : v;
    };

    const bool ok = majorMinor(out) == majorMinor(expected);
    if (!ok && reasonOut) {
        *reasonOut = QStringLiteral("已装 %1,需要 %2 —— LLVM 版本必须与 opt 一致,"
                                    "否则控制流平坦化无法工作")
                             .arg(out.isEmpty() ? QStringLiteral("未知") : out,
                                  expected);
    }
    return ok;
}

bool RuntimeBootstrap::probeJava(const QString &javaExecutable, QString *versionOut, QString *errorOut) {
    if (javaExecutable.isEmpty()) {
        if (errorOut) {
            *errorOut = QStringLiteral("未指定 java 路径");
        }
        return false;
    }
    const QFileInfo info(javaExecutable);
    if (!info.exists() || !info.isFile()) {
        if (errorOut) {
            *errorOut = QString("文件不存在: %1").arg(javaExecutable);
        }
        return false;
    }

    QProcess process;
    // java -version 把版本信息写到 stderr,所以合并两个通道
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(javaExecutable, QStringList{QStringLiteral("-version")});
    if (!process.waitForStarted(10000)) {
        if (errorOut) {
            *errorOut = QString("无法启动: %1").arg(javaExecutable);
        }
        return false;
    }
    if (!process.waitForFinished(20000)) {
        process.kill();
        process.waitForFinished(3000);
        if (errorOut) {
            *errorOut = QString("执行 java -version 超时: %1").arg(javaExecutable);
        }
        return false;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        if (errorOut) {
            *errorOut = QString("java -version 返回非 0(%1)").arg(process.exitCode());
        }
        return false;
    }

    if (versionOut) {
        const QString output = QString::fromUtf8(process.readAll()).trimmed();
        *versionOut = output.section('\n', 0, 0).trimmed();
    }
    return true;
}

QString RuntimeBootstrap::probeNativeObfuscatorVersion(const QString &javaExecutable,
                                                       const QString &jarPath) {
    if (javaExecutable.isEmpty() || !QFileInfo::exists(jarPath)) {
        return QString();
    }

    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(javaExecutable, QStringList{QStringLiteral("-jar"),
                                              jarPath,
                                              QStringLiteral("--version")});
    if (!process.waitForStarted(10000)) {
        return QString();
    }
    if (!process.waitForFinished(20000)) {
        process.kill();
        process.waitForFinished(3000);
        return QString();
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        return QString();
    }

    // 输出形如 "native-obfuscator 1.4.8"。逐行找,免得 JVM 的告警行挡在前面;
    // 取该行最后一个空白分隔的字段,并顺便吃掉可能存在的 v 前缀。
    const QString output = QString::fromUtf8(process.readAll());
    const QStringList lines = output.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &raw : lines) {
        const QString line = raw.simplified();
        if (!line.contains(QStringLiteral("native-obfuscator"), Qt::CaseInsensitive)) {
            continue;
        }
        const QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (parts.isEmpty()) {
            continue;
        }
        QString version = parts.last();
        if (version.startsWith(QLatin1Char('v'), Qt::CaseInsensitive)) {
            version.remove(0, 1);
        }
        if (!version.isEmpty()) {
            return version;
        }
    }
    return QString();
}

QString RuntimeBootstrap::detectJavaExecutable(QString *versionOut, QString *homeOut) {
    QString version;
    QString dummy;

    // 1) 程序自带的便携版 —— 最优先,保证绿色版自洽
    const QString appRoot = QCoreApplication::applicationDirPath();
    const QString bundled = bundledJavaExecutable(appRoot);
    if (probeJava(bundled, &version, &dummy)) {
        if (versionOut) {
            *versionOut = version;
        }
        if (homeOut) {
            *homeOut = QDir(appRoot).filePath(QStringLiteral("java"));
        }
        return QFileInfo(bundled).absoluteFilePath();
    }

    // 2) JAVA_HOME 环境变量
    const QByteArray javaHomeRaw = qgetenv("JAVA_HOME");
    if (!javaHomeRaw.isEmpty()) {
        const QString home = QString::fromLocal8Bit(javaHomeRaw).trimmed();
        const QString candidate = QDir(home).filePath(QString("bin/") + javaExecutableName());
        if (probeJava(candidate, &version, &dummy)) {
            if (versionOut) {
                *versionOut = version;
            }
            if (homeOut) {
                *homeOut = QDir(home).absolutePath();
            }
            return QFileInfo(candidate).absoluteFilePath();
        }
    }

    // 3) PATH 上的 java
    const QString onPath = QStandardPaths::findExecutable(QStringLiteral("java"));
    if (!onPath.isEmpty()) {
        const QString candidate =
            QDir(onPath).filePath(QStringLiteral("bin/") + javaExecutableName());
        const QString resolved = QFileInfo(candidate).exists() ? candidate : onPath;
        if (probeJava(resolved, &version, &dummy)) {
            if (versionOut) {
                *versionOut = version;
            }
            if (homeOut) {
                // <home>/bin/java -> <home>
                *homeOut = QFileInfo(QFileInfo(resolved).absolutePath()).absolutePath();
            }
            return QFileInfo(resolved).absoluteFilePath();
        }
    }

    return QString();
}

QString RuntimeBootstrap::preferredInstallRoot() const {
    const QString appRoot = QCoreApplication::applicationDirPath();
    if (isWritableDirectory(appRoot)) {
        return appRoot;
    }
    // 装在 Program Files 之类只读位置时,退到用户数据目录
    const QString fallback = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(fallback);
    return fallback;
}

QString RuntimeBootstrap::stagingRoot() const {
    return QDir(m_root).filePath(QStringLiteral(".bootstrap-tmp"));
}

void RuntimeBootstrap::appendLog(const QString &message) {
    m_log << message;
    emit logMessage(message);
    // 同时写入全局日志文件
    AppLogger::instance().log(message);
}

void RuntimeBootstrap::warn(const QString &title, const QString &text) {
    if (m_headless) {
        // 无界面:没人能点掉一个模态框,写日志就好(同时写进日志文件),
        // 否则在 Docker / CI 里会直接卡死。
        appendLog(QString("[提示] %1:%2").arg(title, text));
        return;
    }
    QMessageBox::warning(m_parent, title, text);
}

bool RuntimeBootstrap::refreshJavaDetection() {
    QString version;
    QString home;
    const QString exe = detectJavaExecutable(&version, &home);
    if (exe.isEmpty()) {
        return false;
    }
    m_javaExe = exe;
    m_javaHome = home;
    qputenv("JAVA_HOME", home.toLocal8Bit());
    appendLog(QString("[环境] 使用 Java: %1(%2)").arg(m_javaExe, version));
    return true;
}

bool RuntimeBootstrap::ensureReady() {
    ensureRoot();

    if (!ensureJava()) {
        return false;
    }
    if (!ensureNativeObfuscator()) {
        return false;
    }
    // jar-obfuscator:与 native-obfuscator 不同,拿不到它**不算致命** ——
    // 开发者往往直接用仓库里自己构建的那份,离线时更应该继续启动,
    // 真正缺它会在打包第一步给出明确报错。
    ensureJarObfuscator();

    // 控制流平坦化工具链:同样是可选的。拿不到就在打包时跳过平坦化,
    // 其余步骤(混淆/原生化/加密)照常跑。
    ensureFlatteningToolchain();

    // nullfuscator(反编译器对抗):同样可选。拿不到就在第 9.5 步跳过,
    // 产物照样能用 —— 只是少了「JADX 打开就报错」那层保护。
    ensureNullfuscator();

    if (!ensureCppToolchain()) {
        return false;
    }

    // 让之后所有子进程都继承 JAVA_HOME
    qputenv("JAVA_HOME", m_javaHome.toLocal8Bit());
    appendLog(QString("[环境] JAVA_HOME = %1").arg(m_javaHome));
    return true;
}

void RuntimeBootstrap::ensureRoot() {
    if (m_root.isEmpty()) {
        m_root = preferredInstallRoot();
        appendLog(QString("[环境] 安装根目录: %1").arg(m_root));
    }
}

bool RuntimeBootstrap::ensureJava() {
    // 已经装好了(自带 / JAVA_HOME / PATH 任一处)就直接用
    if (refreshJavaDetection()) {
        return true;
    }

    appendLog(QStringLiteral("[环境] 未检测到任何可用的 Java 运行时,询问用户是否安装"));

    const QString question = QString(
        "该 APP 需要 Java 才能运行,但您的电脑上没有安装 Java。\n\n"
        "是否现在下载并安装 Java %1 便携版?\n\n"
        "· 来源:Adoptium Temurin(开源,可自由分发)\n"
        "· 位置:%2\n"
        "· 体积:约 180~200 MB,下载耗时取决于网速")
        .arg(kJavaMajorVersion)
        .arg(QDir::toNativeSeparators(QDir(m_root).filePath(QStringLiteral("java"))));

    // 同样:**不能**在无头模式下构造 QMessageBox(它需要 QApplication)。
    if (m_headless) {
        appendLog(QStringLiteral("[环境] 无界面模式:自动安装便携版 Java"));
        if (!installPortableJava()) {
            appendLog(QString("[环境] Java 便携版安装失败:%1").arg(m_error));
            return false;
        }
        return refreshJavaDetection();
    }

    QMessageBox box(m_parent);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(QStringLiteral("缺少 Java 运行环境"));
    box.setText(question);
    QPushButton *yesButton = box.addButton(QStringLiteral("是,现在安装"), QMessageBox::AcceptRole);
    box.addButton(QStringLiteral("否,退出"), QMessageBox::RejectRole);
    box.setDefaultButton(yesButton);
    box.exec();

    if (box.clickedButton() != yesButton) {
        appendLog(QStringLiteral("[环境] 用户拒绝安装 Java,程序退出"));
        QMessageBox::critical(m_parent,
                              QStringLiteral("无法继续"),
                              QStringLiteral("您必须安装 Java 才能使用该软件。\n\n程序即将退出。"));
        m_error = QStringLiteral("用户拒绝安装 Java 运行时");
        return false;
    }

    if (!installPortableJava()) {
        QMessageBox::critical(m_parent,
                              QStringLiteral("安装 Java 失败"),
                              QString("Java 便携版安装失败,程序无法继续运行。\n\n%1\n\n"
                                      "您也可以手动安装 Java %2 后重新启动本程序。")
                                  .arg(m_error)
                                  .arg(kJavaMajorVersion));
        return false;
    }

    // 安装完立刻切到新装的运行时(对应"进入设置 JAVA_HOME")
    if (!refreshJavaDetection()) {
        m_error = QStringLiteral("便携版 Java 安装后校验失败");
        return false;
    }
    appendLog(QStringLiteral("[环境] Java 便携版安装完成,已设置 JAVA_HOME"));
    return true;
}

bool RuntimeBootstrap::installPortableJava() {
    ensureRoot();
    m_error.clear();

    const QString staging = stagingRoot();
    Archive::removeDirectoryRecursively(staging);
    if (!QDir().mkpath(staging)) {
        m_error = QString("无法创建临时目录: %1").arg(staging);
        return false;
    }

    const QString archivePath = QDir(staging).filePath(QStringLiteral("java-runtime") + archiveSuffixForCurrentPlatform());
    const QUrl url(adoptiumDownloadUrl());
    appendLog(QString("[环境] 开始下载 Java %1:%2").arg(kJavaMajorVersion).arg(url.toString()));

    QString error;
    if (!runDownloadWithDialog(QStringLiteral("下载 Java 运行环境"),
                               QString("该 APP 需要 Java 才能运行,正在为您安装 Java %1 便携版。")
                                   .arg(kJavaMajorVersion),
                               QString("正在下载 Java %1 便携版:").arg(kJavaMajorVersion),
                               url,
                               archivePath,
                               &error)) {
        Archive::removeDirectoryRecursively(staging);
        m_error = error;
        return false;
    }

    const QString unpackDir = QDir(staging).filePath(QStringLiteral("unpack"));
    appendLog(QStringLiteral("[环境] 下载完成,正在解压 Java 运行时…"));
    if (!Archive::extract(archivePath, unpackDir, &error)) {
        Archive::removeDirectoryRecursively(staging);
        m_error = QString("解压 Java 压缩包失败:%1").arg(error);
        return false;
    }

    // Adoptium 的包里带一层顶层目录(Windows/Linux 是 jdk-25.x,
    // macOS 是 jdk-25.jdk 且真正的 home 在 Contents/Home)
    QString javaHomeSource = unpackDir;
    const QStringList tops = Archive::topLevelEntries(unpackDir);
    if (tops.size() == 1 && QFileInfo(QDir(unpackDir).filePath(tops.first())).isDir()) {
        javaHomeSource = QDir(unpackDir).filePath(tops.first());
        if (QDir(javaHomeSource + QStringLiteral("/Contents/Home")).exists()) {
            javaHomeSource += QStringLiteral("/Contents/Home");
        }
    }

    if (!QFileInfo(javaHomeSource).isDir()) {
        Archive::removeDirectoryRecursively(staging);
        m_error = QStringLiteral("解压结果结构异常,未找到 Java 目录");
        return false;
    }

    const QString targetHome = QDir(m_root).filePath(QStringLiteral("java"));
    Archive::removeDirectoryRecursively(targetHome);

    // staging 建在安装根目录下,所以这里通常是同一个文件系统,rename 是原子的
    if (QDir().rename(javaHomeSource, targetHome)) {
        Archive::removeDirectoryRecursively(staging);
    } else {
        appendLog(QStringLiteral("[环境] 跨设备移动,改用复制方式"));
        if (!Archive::copyDirectoryRecursively(javaHomeSource, targetHome, &error)) {
            Archive::removeDirectoryRecursively(staging);
            m_error = QString("移动 Java 运行时失败:%1").arg(error);
            return false;
        }
        Archive::removeDirectoryRecursively(staging);
    }

    const QString installed = bundledJavaExecutable(m_root);
    if (!QFileInfo(installed).exists()) {
        m_error = QString("安装后未找到 java 主程序: %1").arg(installed);
        return false;
    }

    appendLog(QString("[环境] Java 已安装到: %1").arg(targetHome));
    return true;
}

bool RuntimeBootstrap::ensureCppToolchain() {
    ensureRoot();

    const QString zigExe = zigExecutable(m_root);
    const QString ccWrapper = zigCompilerWrapper(m_root, false);
    const QString cxxWrapper = zigCompilerWrapper(m_root, true);

    if (QFileInfo::exists(zigExe) && QFileInfo::exists(ccWrapper) &&
        QFileInfo::exists(cxxWrapper)) {
        QString mismatch;
        if (zigVersionMatches(zigExe, QString::fromLatin1(kZigSupportedVersion),
                               &mismatch)) {
            m_cppCompiler = ccWrapper;
            m_cppCompilerXX = cxxWrapper;
            appendLog(QString("[工具链] C++ 工具链已就绪: %1")
                              .arg(zigRootForRoot(m_root)));
            appendLog(QString("[工具链]   CC  = %1").arg(m_cppCompiler));
            appendLog(QString("[工具链]   CXX = %1").arg(m_cppCompilerXX));
            return true;
        }
        // 版本不符:必须重装。留着旧版本会一直静默降级平坦化,
        // 而用户从日志里只看得到"已就绪",完全无从察觉。
        appendLog(QString("[工具链] 版本不符,将重新安装: %1").arg(mismatch));
    }

    appendLog(QStringLiteral("[工具链] 未检测到便携版 C++ 编译器,询问用户是否安装"));

#if defined(Q_OS_WIN)
    const QString sizeHint = QStringLiteral("约 95 MB");
#else
    const QString sizeHint = QStringLiteral("约 55 MB");
#endif

    const QString question = QString(
        "打包时需要把生成的 C++ 代码编译成原生库,但还没有可用的 C++ 工具链。\n\n"
        "是否现在下载并安装便携版 C++ 工具链(zig)?\n\n"
        "· 来源:ziglang.org(开源,可自由分发)\n"
        "· 位置:%1\n"
        "· 体积:%2,下载耗时取决于网速\n"
        "· 特点:自带 libc 与 libc++,不依赖系统里的任何编译环境;\n"
        "  同一份代码可同时产出 Windows DLL 与 Linux SO")
        .arg(QDir::toNativeSeparators(zigRootForRoot(m_root)), sizeHint);

    // ⚠️ QMessageBox 的**构造**本身就需要 QApplication(它是个 QWidget),
    // 无头模式下连创建都不能做 —— 整个确认框放进 else 分支。
    if (m_headless) {
        appendLog(QStringLiteral("[工具链] 无界面模式:自动安装便携版 C++ 工具链(zig)"));
    } else {
        QMessageBox box(m_parent);
        box.setIcon(QMessageBox::Question);
        box.setWindowTitle(QStringLiteral("缺少 C++ 工具链"));
        box.setText(question);
        QPushButton *yesButton = box.addButton(QStringLiteral("是,现在安装"), QMessageBox::AcceptRole);
        box.addButton(QStringLiteral("稍后再说"), QMessageBox::RejectRole);
        box.setDefaultButton(yesButton);
        box.exec();

        // C++ 工具链是"打包时才需要"的依赖,允许用户推迟;
        // 不阻断启动,真正开始打包时会再次提示。
        if (box.clickedButton() != yesButton) {
            appendLog(QStringLiteral("[工具链] 用户选择稍后安装(打包功能暂不可用)"));
            warn(QStringLiteral("C++ 工具链未安装"),
                 QStringLiteral("未安装 C++ 工具链,打包功能暂时不可用。\n\n"
                                "可以在菜单「工具 → 重新安装 C++ 工具链」里随时补装。"));
            return true;
        }
    }

    appendLog(QStringLiteral("[工具链] 用户确认安装,开始下载…"));
    if (!installPortableCppToolchain()) {
        appendLog(QString("[工具链] 安装失败: %1").arg(m_error));
        warn(QStringLiteral("安装 C++ 工具链失败"),
             QString("便携版 C++ 工具链安装失败,打包功能暂时不可用。\n\n%1")
                 .arg(m_error));
        return true;
    }
    appendLog(QStringLiteral("[工具链] 安装成功"));
    return true;
}

bool RuntimeBootstrap::installPortableCppToolchain() {
    ensureRoot();
    m_error.clear();

    appendLog(QStringLiteral("[工具链] ──────── 开始安装便携版 C++ 工具链 ────────"));

    const QString staging = stagingRoot();
    Archive::removeDirectoryRecursively(staging);
    if (!QDir().mkpath(staging)) {
        m_error = QString("无法创建临时目录: %1").arg(staging);
        appendLog(QString("[工具链] 错误: %1").arg(m_error));
        return false;
    }
    appendLog(QString("[工具链] 临时目录: %1").arg(staging));

    // 让用户选择下载镜像源
    // 无头模式:没人能选镜像,直接用默认(最快的)那个。
    // 注意这里同样不能构造 QMessageBox。
    int selectedMirror = -1;
    if (m_headless) {
        selectedMirror = 1;
        appendLog(QString("[工具链] 无界面模式:使用默认下载源 %1")
                          .arg(QString::fromUtf8(kZigMirrors[selectedMirror].name)));
    }

    if (!m_headless) {
        QMessageBox mirrorBox(m_parent);
        mirrorBox.setIcon(QMessageBox::Question);
        mirrorBox.setWindowTitle(QStringLiteral("选择下载源"));
        mirrorBox.setText(QStringLiteral("请选择 zig 工具链下载源(约 50-90 MB):"));

        QList<QPushButton *> mirrorButtons;
        for (size_t i = 0; i < sizeof(kZigMirrors) / sizeof(kZigMirrors[0]); ++i) {
            QPushButton *btn = mirrorBox.addButton(
                QString::fromUtf8(kZigMirrors[i].name), QMessageBox::ActionRole);
            mirrorButtons.append(btn);
        }
        QPushButton *cancelBtn =
                mirrorBox.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
        mirrorBox.setDefaultButton(mirrorButtons[1]); // 默认选最快的镜像
        mirrorBox.setInformativeText(QStringLiteral("提示:已启用系统代理设置"));
        mirrorBox.exec();

        selectedMirror = -1;
        for (int i = 0; i < mirrorButtons.size(); ++i) {
            if (mirrorBox.clickedButton() == mirrorButtons.at(i)) {
                selectedMirror = i;
                break;
            }
        }
        if (selectedMirror == -1 || mirrorBox.clickedButton() == cancelBtn) {
            m_error = QStringLiteral("用户取消下载");
            appendLog(QStringLiteral("[工具链] 用户取消下载"));
            return false;
        }
    }

    const ZigMirror &mirror = kZigMirrors[selectedMirror];
    appendLog(QString("[工具链] 选择下载源: %1").arg(QString::fromUtf8(mirror.name)));

    // 版本**固定**为受支持的那个,不再去 index.json 查"最新"。
    //
    // 查最新版曾经是合理的(总能拿到最新工具链),但控制流平坦化引入
    // 了硬性版本约束:zig 的 LLVM 版本必须与 opt 一致,否则 bitcode
    // 读不了。所以这里直接取固定版本 —— index.json 仍然用来确认
    // 该版本可下载(避免 404),但不采用它返回的 version。
    const QString version = QString::fromLatin1(kZigSupportedVersion);

    // 检查固定版本是否仍然可下载;索引不可达也继续尝试直连下载,
    // 因为镜像的 index 挂了不代表文件下不了。
    {
        QByteArray body;
        QString indexError;
        if (blockingHttpGet(QUrl(QString::fromLatin1(mirror.indexUrl)),
                            QByteArrayLiteral("application/json"),
                            &body,
                            &indexError)) {
            const QJsonObject root = QJsonDocument::fromJson(body).object();
            if (!root.contains(version)) {
                appendLog(QString("[工具链] 警告: 镜像索引中未列出 zig %1,"
                                  "仍尝试下载(镜像可能只列了部分版本)")
                                  .arg(version));
            } else {
                appendLog(QString("[工具链] 目标版本 zig %1 可下载").arg(version));
            }
        } else {
            appendLog(QString("[工具链] 读取版本索引失败(%1),直接尝试下载 %2")
                              .arg(indexError, version));
        }
    }

    const QUrl url(zigTarballUrlForVersion(version, selectedMirror));
    const QString archivePath =
        QDir(staging).filePath(QStringLiteral("zig-toolchain") + zigArchiveSuffix());
    appendLog(QString("[工具链] 下载地址: %1").arg(url.toString()));
    appendLog(QString("[工具链] 保存路径: %1").arg(archivePath));

    QString error;
    if (!runDownloadWithDialog(QStringLiteral("下载 C++ 工具链"),
                               QString("正在为您安装便携版 C++ 工具链(zig %1)。\n\n"
                                      "提示:已启用系统代理设置。").arg(version),
                               QString("正在从 %1 下载 zig %2:")
                                   .arg(QString::fromUtf8(mirror.name), version),
                               url,
                               archivePath,
                               &error)) {
        Archive::removeDirectoryRecursively(staging);
        m_error = error;
        appendLog(QString("[工具链] 下载失败: %1").arg(error));
        return false;
    }
    appendLog(QStringLiteral("[工具链] 下载完成"));

    const QString unpackDir = QDir(staging).filePath(QStringLiteral("unpack"));
    appendLog(QString("[工具链] 开始解压到: %1").arg(unpackDir));
    if (!Archive::extract(archivePath, unpackDir, &error)) {
        Archive::removeDirectoryRecursively(staging);
        m_error = QString("解压 zig 压缩包失败:%1").arg(error);
        appendLog(QString("[工具链] 解压失败: %1").arg(error));
        return false;
    }
    appendLog(QStringLiteral("[工具链] 解压完成"));

    // zig 的包带一层顶层目录(zig-<平台>-<版本>),剥掉它
    QString toolchainSource = unpackDir;
    const QStringList tops = Archive::topLevelEntries(unpackDir);
    appendLog(QString("[工具链] 顶层目录数: %1").arg(tops.size()));
    if (tops.size() == 1 && QFileInfo(QDir(unpackDir).filePath(tops.first())).isDir()) {
        toolchainSource = QDir(unpackDir).filePath(tops.first());
        appendLog(QString("[工具链] 剥离顶层目录: %1").arg(tops.first()));
    }

    // 检查解压后的 zig 可执行文件(直接在 toolchainSource 目录下)
    const QString unpackedZigExe = QDir(toolchainSource).filePath(QStringLiteral("zig"));
    if (!QFileInfo::exists(unpackedZigExe)) {
        Archive::removeDirectoryRecursively(staging);
        m_error = QString("解压结果结构异常,未找到 zig 主程序: %1").arg(unpackedZigExe);
        appendLog(QString("[工具链] 错误: %1").arg(m_error));
        appendLog(QString("[工具链] 解压目录内容: %1").arg(
            QDir(toolchainSource).entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot).join(", ")));
        return false;
    }
    appendLog(QString("[工具链] 验证通过: %1").arg(unpackedZigExe));

    const QString targetDir = zigRootForRoot(m_root);
    const QString targetParent = QFileInfo(targetDir).absolutePath();
    appendLog(QString("[工具链] 目标目录: %1").arg(targetDir));
    if (!QDir().mkpath(targetParent)) {
        Archive::removeDirectoryRecursively(staging);
        m_error = QString("无法创建目录: %1").arg(targetParent);
        appendLog(QString("[工具链] 错误: %1").arg(m_error));
        return false;
    }
    Archive::removeDirectoryRecursively(targetDir);

    // staging 建在安装根目录下,所以这里通常是同一个文件系统,rename 是原子的
    appendLog(QStringLiteral("[工具链] 开始移动文件…"));
    if (QDir().rename(toolchainSource, targetDir)) {
        Archive::removeDirectoryRecursively(staging);
        appendLog(QStringLiteral("[工具链] 移动完成(原子重命名)"));
    } else {
        appendLog(QStringLiteral("[工具链] 跨设备移动,改用复制方式"));
        if (!Archive::copyDirectoryRecursively(toolchainSource, targetDir, &error)) {
            Archive::removeDirectoryRecursively(staging);
            m_error = QString("移动工具链失败:%1").arg(error);
            appendLog(QString("[工具链] 复制失败: %1").arg(error));
            return false;
        }
        Archive::removeDirectoryRecursively(staging);
        appendLog(QStringLiteral("[工具链] 复制完成"));
    }

    const QString zigExe = zigExecutable(m_root);
    if (!QFileInfo::exists(zigExe)) {
        m_error = QString("安装后未找到 zig 主程序: %1").arg(zigExe);
        appendLog(QString("[工具链] 错误: %1").arg(m_error));
        return false;
    }
    appendLog(QString("[工具链] zig 主程序就绪: %1").arg(zigExe));

#ifdef Q_OS_UNIX
    // 部分解压程序不保留可执行位,这里补回来
    appendLog(QStringLiteral("[工具链] 设置可执行权限…"));
    QFile::setPermissions(zigExe,
                          QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner |
                              QFile::ReadGroup | QFile::ExeGroup |
                              QFile::ReadOther | QFile::ExeOther);
#endif

    // 写出把 zig 当编译器用的包装脚本(CMake / Makefile / 自写脚本都会用到)
    appendLog(QStringLiteral("[工具链] 生成编译器包装脚本…"));
    const auto writeWrapper = [this](const QString &path, const QString &content) -> bool {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            m_error = QString("无法写入编译器包装脚本: %1").arg(path);
            appendLog(QString("[工具链] 错误: %1").arg(m_error));
            return false;
        }
        file.write(content.toUtf8());
        file.close();
#ifdef Q_OS_UNIX
        QFile::setPermissions(path,
                              QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner |
                                  QFile::ReadGroup | QFile::ExeGroup |
                                  QFile::ReadOther | QFile::ExeOther);
#endif
        appendLog(QString("[工具链] 生成包装脚本: %1").arg(path));
        return true;
    };

#if defined(Q_OS_WIN)
    if (!writeWrapper(zigCompilerWrapper(m_root, false),
                      QStringLiteral("@echo off\r\n\"%~dp0zig.exe\" cc %*\r\n")) ||
        !writeWrapper(zigCompilerWrapper(m_root, true),
                      QStringLiteral("@echo off\r\n\"%~dp0zig.exe\" c++ %*\r\n"))) {
        return false;
    }
#else
    // readlink -f 解析自身真实路径,这样通过符号链接调用也能正常工作
    const QString shTemplate =
        QStringLiteral("#!/bin/sh\n"
                       "# 由 AntiHackerX 生成:把 zig 当作编译器使用\n"
                       "exec \"$(dirname \"$(readlink -f \"$0\")\")/zig\" %1 \"$@\"\n");
    if (!writeWrapper(zigCompilerWrapper(m_root, false),
                      shTemplate.arg(QStringLiteral("cc"))) ||
        !writeWrapper(zigCompilerWrapper(m_root, true),
                      shTemplate.arg(QStringLiteral("c++")))) {
        return false;
    }
#endif

    // Windows 交叉编译所需的 jni_md.h(本机 JDK 不带这一份)
    appendLog(QStringLiteral("[工具链] 生成 Windows 交叉编译头文件…"));
    const QString jniMdPath = zigWin32JniMdPath(m_root);
    if (!QDir().mkpath(QFileInfo(jniMdPath).absolutePath())) {
        m_error = QString("无法创建目录: %1").arg(QFileInfo(jniMdPath).absolutePath());
        appendLog(QString("[工具链] 错误: %1").arg(m_error));
        return false;
    }
    QFile jniMdFile(jniMdPath);
    if (!jniMdFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        m_error = QString("无法写入 %1").arg(jniMdPath);
        appendLog(QString("[工具链] 错误: %1").arg(m_error));
        return false;
    }
    jniMdFile.write(kWin32JniMdContent);
    jniMdFile.close();
    appendLog(QString("[工具链] 生成头文件: %1").arg(jniMdPath));

    m_cppCompiler = zigCompilerWrapper(m_root, false);
    m_cppCompilerXX = zigCompilerWrapper(m_root, true);
    appendLog(QString("[工具链] zig %1 已安装到: %2").arg(version, targetDir));
    appendLog(QString("[工具链] CC  = %1").arg(m_cppCompiler));
    appendLog(QString("[工具链] CXX = %1").arg(m_cppCompilerXX));
    appendLog(QStringLiteral("[工具链] ──────── 安装完成 ────────"));
    return true;
}

bool RuntimeBootstrap::ensureNativeObfuscator() {
    m_jarPath = jarPathForRoot(m_root);
    const bool haveJar = QFileInfo(m_jarPath).size() > 0;

    appendLog(QString("[依赖] 查询最新版 native-obfuscator:%1").arg(kReleaseApiUrl));

    // 查 GitHub API 拿到最新 Release 的标签与压缩包地址。
    // 本地已有依赖时这次查询只为比对版本,超时收紧到 10 秒 —— 离线启动
    // 不该为了更新检查干等半分钟。
    QString tag;
    QString zipUrl;
    QString apiError;
    QByteArray body;
    if (blockingHttpGet(QUrl(QString::fromLatin1(kReleaseApiUrl)),
                        QByteArrayLiteral("application/vnd.github+json"),
                        &body,
                        &apiError,
                        haveJar ? 10000 : 30000)) {
        const QJsonObject root = QJsonDocument::fromJson(body).object();
        tag = root.value(QStringLiteral("tag_name")).toString();
        const QJsonArray assets = root.value(QStringLiteral("assets")).toArray();
        for (const QJsonValue &value : assets) {
            const QJsonObject asset = value.toObject();
            const QString name = asset.value(QStringLiteral("name")).toString();
            // 只要分发包,排除 -src.zip 源码包
            if (name.endsWith(QStringLiteral(".zip"), Qt::CaseInsensitive) &&
                !name.contains(QStringLiteral("-src"))) {
                zipUrl = asset.value(QStringLiteral("browser_download_url")).toString();
                break;
            }
        }
        if (zipUrl.isEmpty() && !tag.isEmpty()) {
            zipUrl = releaseZipUrlForTag(tag);
        }
    }

    if (haveJar) {
        // 本地已有依赖。这里的关键是"宁可不动":只有确认远端版本确实不同
        // 才重下,否则断网时会把好好的依赖降级成 kFallbackReleaseTag 那个旧版。
        if (tag.isEmpty()) {
            appendLog(QString("[依赖] 已存在但查不到远端版本(%1),保留现状: %2")
                          .arg(apiError, m_jarPath));
            return true;
        }

        const QString localVersion = probeNativeObfuscatorVersion(m_javaExe, m_jarPath);
        const QString remoteVersion = versionFromTag(tag);
        if (localVersion.isEmpty()) {
            // 读不出本地版本(jar 损坏,或用户手动塞了别的产物)——同样保留,
            // 免得每次启动都重下一遍
            appendLog(QString("[依赖] 已存在但读不出本地版本,保留现状: %1").arg(m_jarPath));
            return true;
        }
        if (localVersion == remoteVersion) {
            appendLog(QString("[依赖] 已是最新(%1),跳过下载: %2").arg(localVersion, m_jarPath));
            return true;
        }
        appendLog(QString("[依赖] 本地 %1 → 最新 %2,开始更新")
                      .arg(localVersion, remoteVersion.isEmpty() ? tag : remoteVersion));
    } else if (zipUrl.isEmpty()) {
        appendLog(QString("[依赖] 查询 Release 失败(%1),回退到固定版本 %2")
                      .arg(apiError, QString::fromLatin1(kFallbackReleaseTag)));
        zipUrl = releaseZipUrlForTag(QString::fromLatin1(kFallbackReleaseTag));
    } else if (!tag.isEmpty()) {
        appendLog(QString("[依赖] 最新版本: %1").arg(tag));
    }

    if (zipUrl.isEmpty()) {
        m_error = QString("无法确定 native-obfuscator 下载地址:%1").arg(apiError);
        warn(QStringLiteral("获取依赖失败"),
             QString("无法确定 native-obfuscator 的下载地址。\n\n%1\n\n请检查网络后重试。").arg(apiError));
        return false;
    }

    QString error;
    if (!downloadNativeObfuscatorArchive(zipUrl, &error)) {
        m_error = error;
        warn(QStringLiteral("下载依赖失败"),
             QString("%1\n\n您可以手动下载后把 native-obfuscator.jar 放到:\n%2")
                 .arg(error, QDir::toNativeSeparators(jarPathForRoot(m_root))));
        return false;
    }

    // 把装上的是哪个版本写进日志 —— 用户排查"我到底有没有拿到新版"时
    // 第一眼就该看到它
    const QString installedVersion = probeNativeObfuscatorVersion(m_javaExe, m_jarPath);
    appendLog(installedVersion.isEmpty()
                  ? QString("[依赖] 就绪: %1").arg(m_jarPath)
                  : QString("[依赖] 就绪: %1 (版本 %2)").arg(m_jarPath, installedVersion));
    return true;
}

bool RuntimeBootstrap::downloadNativeObfuscatorArchive(const QString &zipUrl, QString *errorOut) {
    const QString staging = stagingRoot();
    Archive::removeDirectoryRecursively(staging);
    if (!QDir().mkpath(staging)) {
        *errorOut = QString("无法创建临时目录: %1").arg(staging);
        return false;
    }

    const QString archivePath = QDir(staging).filePath(QStringLiteral("native-obfuscator.zip"));
    if (!runDownloadWithDialog(QStringLiteral("下载运行依赖"),
                               QStringLiteral("正在获取 native-obfuscator 运行依赖(最新版)。"),
                               QStringLiteral("正在下载依赖:"),
                               QUrl(zipUrl),
                               archivePath,
                               errorOut)) {
        Archive::removeDirectoryRecursively(staging);
        return false;
    }

    const QString unpackDir = QDir(staging).filePath(QStringLiteral("unpack"));
    appendLog(QStringLiteral("[依赖] 下载完成,正在解压…"));
    if (!Archive::extract(archivePath, unpackDir, errorOut)) {
        Archive::removeDirectoryRecursively(staging);
        *errorOut = QString("解压依赖压缩包失败:%1").arg(*errorOut);
        return false;
    }

    // 压缩包根目录直接就是产物(native-obfuscator.jar + 许可证/文档)
    QString sourceDir = unpackDir;
    const QStringList tops = Archive::topLevelEntries(unpackDir);
    if (tops.size() == 1 && QFileInfo(QDir(unpackDir).filePath(tops.first())).isDir()) {
        sourceDir = QDir(unpackDir).filePath(tops.first());
    }

    const QString libsDir = QDir(m_root).filePath(QStringLiteral("libs"));

    // 先试改名(staging 就在安装根目录下,同盘时是瞬时完成的原子操作);
    // 目标已存在或跨设备时退回复制。
    bool installed = false;
    if (!QFileInfo::exists(libsDir)) {
        installed = QDir().rename(sourceDir, libsDir);
    }
    if (!installed) {
        if (!Archive::copyDirectoryRecursively(sourceDir, libsDir, errorOut)) {
            Archive::removeDirectoryRecursively(staging);
            *errorOut = QString("安装依赖文件失败:%1").arg(*errorOut);
            return false;
        }
    }

    Archive::removeDirectoryRecursively(staging);

    const QString jar = jarPathForRoot(m_root);
    if (QFileInfo(jar).size() <= 0) {
        *errorOut = QString("下载的依赖包里没有找到 native-obfuscator.jar(%1)").arg(jar);
        return false;
    }
    return true;
}

bool RuntimeBootstrap::refreshNativeObfuscator() {
    ensureRoot();
    m_error.clear();
    // 强制重下:先删掉旧的
    const QString jar = jarPathForRoot(m_root);
    if (QFileInfo::exists(jar)) {
        QFile::remove(jar);
    }
    return ensureNativeObfuscator();
}

bool RuntimeBootstrap::ensureJarObfuscatorReady() {
    ensureRoot();
    return ensureJarObfuscator();
}

bool RuntimeBootstrap::ensureFlatteningToolchain() {
    ensureRoot();

    const QString optPath = flatteningToolchainPathForRoot(m_root);
    const QString pluginPath = flatteningPluginPathForRoot(m_root);

    // 两个文件都在才算就绪。插件很小,但 opt 有 114MB,所以**不能**用
    // "大小 > 0" 判断 —— 下载中断会留下半截文件,那种文件存在却跑不了,
    // 而且下次启动会被当成"已就绪"直接跳过。
    if (QFileInfo(optPath).size() > 30 * 1024 * 1024
        && QFileInfo(pluginPath).size() > 0) {
        appendLog(QString("[平坦化] 工具链已就绪: %1").arg(optPath));
        return true;
    }

    const QString url = flatteningToolchainLatestUrl();
    appendLog(QString("[平坦化] 下载工具链(LLVM 17 opt + pass 插件):%1").arg(url));

    const QString staging = stagingRoot();
    Archive::removeDirectoryRecursively(staging);
    if (!QDir().mkpath(staging)) {
        appendLog(QString("[平坦化] 无法创建临时目录: %1").arg(staging));
        return true;    // 非致命:打包时会退化成"不启用平坦化"
    }

    const QString staged =
            QDir(staging).filePath(QString::fromLatin1(kFlatteningToolchainAsset));
    QString error;
    const bool downloaded =
            runDownloadWithDialog(QStringLiteral("下载平坦化工具链"),
                                  QStringLiteral("正在获取控制流平坦化所需的 LLVM "
                                                 "opt 与 pass 插件。"),
                                  QStringLiteral("正在下载平坦化工具链:"),
                                  QUrl(url),
                                  staged,
                                  &error);

    if (!downloaded) {
        Archive::removeDirectoryRecursively(staging);
        m_error = error;
        appendLog(QString("[平坦化] 下载失败: %1").arg(error));
        appendLog(QStringLiteral("[平坦化] 将退化为不启用平坦化(其余功能不受影响)"));
        return true;
    }

    const QString unpacked = QDir(staging).filePath(QStringLiteral("unpacked"));
    if (!QDir().mkpath(unpacked) || !Archive::extract(staged, unpacked, &error)) {
        Archive::removeDirectoryRecursively(staging);
        m_error = error;
        appendLog(QString("[平坦化] 解压失败: %1").arg(error));
        return true;
    }

    // 包里期望的结构:
    //   llvm17/opt
    //   AhxFlattening.so
    // 解压后按同样的相对位置搬到 libs/ 下 —— 与 packer_pipeline 查找的
    // 路径(libs/llvm17/opt、libs/AhxFlattening.so)保持一致。
    const QString srcOpt = QDir(unpacked).filePath(QStringLiteral("llvm17/opt"));
    const QString srcPlugin =
            QDir(unpacked).filePath(QStringLiteral("AhxFlattening.so"));

    if (!QFileInfo::exists(srcOpt) || !QFileInfo::exists(srcPlugin)) {
        Archive::removeDirectoryRecursively(staging);
        m_error = QStringLiteral("工具链包结构不对(缺 llvm17/opt 或 AhxFlattening.so)");
        appendLog(QString("[平坦化] %1").arg(m_error));
        return true;
    }

    QDir().mkpath(QFileInfo(optPath).absolutePath());
    QFile::remove(optPath);
    QFile::remove(pluginPath);
    const bool ok = QFile::copy(srcOpt, optPath)
                    && QFile::copy(srcPlugin, pluginPath);
    Archive::removeDirectoryRecursively(staging);
    if (!ok) {
        QFile::remove(optPath);
        QFile::remove(pluginPath);
        m_error = QStringLiteral("无法把平坦化工具链安装到 %1")
                          .arg(QFileInfo(optPath).absolutePath());
        appendLog(QString("[平坦化] %1").arg(m_error));
        return true;
    }

    // opt 必须可执行(unzip 可能丢掉执行位)
    QFile::setPermissions(optPath,
                          QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner
                          | QFile::ReadGroup | QFile::ExeGroup
                          | QFile::ReadOther | QFile::ExeOther);

    appendLog(QString("[平坦化] 工具链已就绪: %1(%2)")
                      .arg(optPath,
                           DownloadUtil::humanBytes(QFileInfo(optPath).size())));
    return true;
}

bool RuntimeBootstrap::refreshJarObfuscator() {
    ensureRoot();
    m_error.clear();
    // 强制重下:先删掉旧的(半截文件比"没有文件"更难查)
    const QString target = jarObfuscatorPathForRoot(m_root);
    if (QFileInfo::exists(target)) {
        QFile::remove(target);
    }
    return ensureJarObfuscator();
}

bool RuntimeBootstrap::ensureJarObfuscator() {
    const QString target = jarObfuscatorPathForRoot(m_root);
    if (QFileInfo(target).size() > 0) {
        appendLog(QString("[依赖] jar-obfuscator 已就绪: %1").arg(target));
        return true;
    }

    // 直接取"最新发行版"里的资产:地址是 GitHub 的固定入口,发新版本后无需改代码。
    const QString url = jarObfuscatorLatestUrl();
    appendLog(QString("[依赖] 下载最新发行版里的 jar-obfuscator:%1").arg(url));

    // 先下到临时目录、校验通过再搬到目标位置 —— 直接下到目标位置的话,
    // 中途失败会留下一个"存在但是坏的"文件,下次启动会当成已有依赖跳过。
    const QString staging = stagingRoot();
    Archive::removeDirectoryRecursively(staging);
    if (!QDir().mkpath(staging)) {
        appendLog(QString("[依赖] 无法创建临时目录: %1").arg(staging));
        return true;
    }

    const QString staged =
        QDir(staging).filePath(QString::fromLatin1(kJarObfuscatorAsset));
    QString error;
    const bool downloaded =
        runDownloadWithDialog(QStringLiteral("下载运行依赖"),
                              QStringLiteral("正在获取 jar-obfuscator"
                                             "(取最新发行版中的资产)。"),
                              QStringLiteral("正在下载依赖:"),
                              QUrl(url),
                              staged,
                              &error);

    if (!downloaded || !looksLikeZipArchive(staged)) {
        Archive::removeDirectoryRecursively(staging);
        m_error = downloaded ? QStringLiteral("下载到的文件不是有效的 jar-obfuscator 包")
                             : error;
        appendLog(QString("[依赖] jar-obfuscator 获取失败: %1").arg(m_error));
        appendLog(QStringLiteral("[依赖] 混淆功能暂不可用,"
                                 "可用菜单「重新下载依赖」重试"));
        // 不弹窗、不阻止启动:这只影响混淆,而且开发者常常直接用仓库里
        // 自己构建的那一份(打包器会退回到仓库的 target/ 产物)。
        return true;
    }

    QDir().mkpath(QFileInfo(target).absolutePath());
    QFile::remove(target);
    const bool installed = QFile::copy(staged, target)
            && QFileInfo(target).size() == QFileInfo(staged).size();
    Archive::removeDirectoryRecursively(staging);
    if (!installed) {
        QFile::remove(target);
        m_error = QString("无法把依赖安装到 %1").arg(target);
        appendLog(QString("[依赖] %1").arg(m_error));
        return true;
    }

    appendLog(QString("[依赖] jar-obfuscator 已就绪: %1(%2)")
                  .arg(target, DownloadUtil::humanBytes(QFileInfo(target).size())));
    return true;
}

bool RuntimeBootstrap::ensureNullfuscator() {
    const QString target = nullfuscatorPathForRoot(m_root);
    // 判据是"大小 > 0"就够:这个 jar 只有 912KB,而且不像 opt 那样有
    // "半截文件也能跑"的问题(下载中断会留下 0 字节或明显偏小的文件,
    // 那种情况由打包时的 nullfuscator 自己报错)。
    if (QFileInfo(target).size() > 0) {
        appendLog(QString("[依赖] nullfuscator 已就绪: %1").arg(target));
        return true;
    }

    const QString url = nullfuscatorLatestUrl();
    appendLog(QString("[依赖] 下载 nullfuscator(反编译器对抗):%1").arg(url));

    const QString staging = stagingRoot();
    Archive::removeDirectoryRecursively(staging);
    if (!QDir().mkpath(staging)) {
        appendLog(QString("[依赖] 无法创建临时目录: %1").arg(staging));
        return true;
    }

    const QString staged =
            QDir(staging).filePath(QString::fromLatin1(kNullfuscatorAsset));
    QString error;
    const bool downloaded =
            runDownloadWithDialog(QStringLiteral("下载运行依赖"),
                                  QStringLiteral("正在获取 nullfuscator"
                                                 "(反编译器对抗所需的混淆器)。"),
                                  QStringLiteral("正在下载依赖:"),
                                  QUrl(url),
                                  staged,
                                  &error);

    if (!downloaded || !looksLikeZipArchive(staged)) {
        Archive::removeDirectoryRecursively(staging);
        m_error = downloaded ? QStringLiteral("下载到的文件不是有效的 nullfuscator 包")
                             : error;
        appendLog(QString("[依赖] nullfuscator 获取失败: %1").arg(m_error));
        appendLog(QStringLiteral("[依赖] 反编译器对抗暂不可用(其余功能不受影响),"
                                 "可用菜单「重新下载依赖」重试"));
        // 与 jar-obfuscator 一致:不弹窗、不阻止启动。
        // 缺这个 jar 只会让第 9.5 步跳过,产物照样能用。
        return true;
    }

    QDir().mkpath(QFileInfo(target).absolutePath());
    QFile::remove(target);
    const bool installed = QFile::copy(staged, target)
            && QFileInfo(target).size() == QFileInfo(staged).size();
    Archive::removeDirectoryRecursively(staging);
    if (!installed) {
        QFile::remove(target);
        m_error = QString("无法把依赖安装到 %1").arg(target);
        appendLog(QString("[依赖] %1").arg(m_error));
        return true;
    }

    appendLog(QString("[依赖] nullfuscator 已就绪: %1(%2)")
                  .arg(target, DownloadUtil::humanBytes(QFileInfo(target).size())));
    return true;
}

bool RuntimeBootstrap::runDownloadWithDialog(const QString &title,
                                             const QString &intro,
                                             const QString &stage,
                                             const QUrl &url,
                                             const QString &destFile,
                                             QString *errorOut) {
    // ---- 无界面分支 ----
    //
    // 不能走下面的 DownloadDialog:那是 QWidget,而 CLI 用的是
    // QCoreApplication —— 构造窗口会直接
    //   QWidget: Cannot create a QWidget without QApplication
    // 然后 abort(实测 exit=134)。
    //
    // 这里改用无 UI 的 Downloader,把进度按"节流后的百分比"写进日志,
    // 既能自动拉依赖,又不会把 CI 日志刷爆。
    if (m_headless) {
        appendLog(QString("[下载] %1 → %2").arg(url.toString(), destFile));
        Downloader downloader;
        downloader.setMaxRetries(5);
        downloader.setStallTimeoutMs(45000);

        QEventLoop loop;
        bool succeeded = false;
        QString failure;
        int lastPercent = -1;
        QElapsedTimer started;
        started.start();

        connect(&downloader, &Downloader::progress, this,
                [this, &lastPercent, &started](qint64 received, qint64 total,
                                               double kbps, int) {
                    // 每 5% 或每 2 秒打一行,避免刷屏又让人知道还活着
                    const int percent = total > 0
                            ? static_cast<int>(received * 100 / total)
                            : -1;
                    if (percent >= 0
                        && (percent / 5 != lastPercent / 5
                            || started.elapsed() > 2000)) {
                        lastPercent = percent;
                        started.restart();
                        appendLog(QString("[下载] %1%  (%2 / %3, %4)")
                                          .arg(percent)
                                          .arg(DownloadUtil::humanBytes(received),
                                               total > 0 ? DownloadUtil::humanBytes(total)
                                                         : QStringLiteral("?"),
                                               DownloadUtil::humanSpeed(kbps)));
                    }
                });
        connect(&downloader, &Downloader::finished, &loop,
                [&succeeded, &loop](const QString &) {
                    succeeded = true;
                    loop.quit();
                });
        connect(&downloader, &Downloader::failed, &loop,
                [&failure, &loop](const QString &message) {
                    failure = message;
                    loop.quit();
                });

        downloader.start(url, destFile);
        loop.exec();

        if (succeeded) {
            appendLog(QString("[下载] 完成 → %1").arg(destFile));
            return true;
        }
        appendLog(QString("[下载] 失败: %1").arg(failure));
        if (errorOut) {
            *errorOut = failure.isEmpty() ? QStringLiteral("下载失败") : failure;
        }
        return false;
    }

    DownloadDialog dialog(title, intro, m_parent);
    dialog.setStage(stage);

    Downloader downloader;
    // 走代理时 190 MB 很容易中途断掉,多给几次机会;
    // 配上限 3 次断点续传,不用从零重下。
    downloader.setMaxRetries(5);
    downloader.setStallTimeoutMs(45000);

    QEventLoop loop;

    bool succeeded = false;
    QString failure;

    connect(&downloader, &Downloader::progress, &dialog,
            [&dialog](qint64 received, qint64 total, double kbps, int eta) {
                dialog.setProgress(received, total);
                if (total <= 0) {
                    dialog.setDetail(QString("已接收 %1 · %2")
                                         .arg(DownloadUtil::humanBytes(received),
                                              DownloadUtil::humanSpeed(kbps)));
                } else {
                    dialog.setDetail(QString("%1 / 秒 · 剩余 %2")
                                         .arg(DownloadUtil::humanSpeed(kbps),
                                              DownloadUtil::humanEta(eta)));
                }
            });
    connect(&downloader, &Downloader::retrying, &dialog,
            [&dialog](int attemptNo, int maxAttempts, const QString &reason) {
                dialog.setBusy(QString("%1\n连接不稳定,正在断点续传重试(%2/%3)…")
                                   .arg(reason)
                                   .arg(attemptNo)
                                   .arg(maxAttempts));
            });
    connect(&downloader, &Downloader::finished, &dialog,
            [&dialog](const QString &) { dialog.setProgress(1, 1); });
    connect(&downloader, &Downloader::failed, &dialog, [&dialog](const QString &message) {
        dialog.setDetail(message);
    });
    connect(&downloader, &Downloader::finished, &loop, [&loop, &succeeded](const QString &) {
        succeeded = true;
        loop.quit();
    });
    connect(&downloader, &Downloader::failed, &loop, [&loop, &failure](const QString &message) {
        failure = message;
        loop.quit();
    });
    connect(&dialog, &DownloadDialog::cancelRequested, &downloader, &Downloader::abort);

    downloader.start(url, destFile);
    dialog.show();
    loop.exec();

    if (succeeded) {
        dialog.settle(true, QString("下载完成 → %1").arg(QDir::toNativeSeparators(destFile)));
        // 让用户看到"完成"状态,但不要卡住用户:200 ms 后自动关
        QTimer::singleShot(200, &dialog, &QDialog::accept);
        dialog.exec();
        return true;
    }

    dialog.settle(false, failure.isEmpty() ? QStringLiteral("下载失败") : failure);
    dialog.exec();
    if (errorOut) {
        *errorOut = failure.isEmpty() ? QStringLiteral("下载失败") : failure;
    }
    return false;
}
