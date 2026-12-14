#ifndef RUNTIME_BOOTSTRAP_H
#define RUNTIME_BOOTSTRAP_H

#include <QObject>
#include <QString>
#include <QStringList>

class QWidget;

/**
 * 启动期运行环境引导。
 *
 * 程序启动时(主窗口显示之前)依次保证:
 *   1. 有可用的 Java 运行时 —— 优先用程序自带便携版(<EXE 同级>/java),
 *      其次 $JAVA_HOME,再次 PATH 上的 java。
 *      一个都没有时弹窗询问是否下载 JDK 25 便携版(带进度条),
 *      下载并解压完成后把 JAVA_HOME 指向它,继续第 2 步;
 *      用户拒绝则提示"必须安装 Java"并让程序退出。
 *   2. 有可用的 native-obfuscator 依赖 —— 从 GitHub Release 取最新版,
 *      解开后把 jar 放到 <EXE 同级>/libs/。
 *      本地已有时会比对版本(远端 tag ↔ 本地 jar 的 `--version`),只有不一致
 *      才重下;断网 / API 限流时保留现有 jar,不回退到旧版本。
 *
 * 目录布局(都以可执行文件所在目录为基准,便于做成绿色版):
 *   <root>/AntiHackerX(.exe)
 *   <root>/java/...            便携版 JDK
 *   <root>/libs/native-obfuscator.jar
 */
class RuntimeBootstrap : public QObject {
    Q_OBJECT

public:
    explicit RuntimeBootstrap(QWidget *parent = nullptr);

    /**
     * 无界面模式(CLI 用)。
     *
     * <p>打开后:所有"是否安装/是否继续"的确认框自动按**是**处理,
     * 纯提示类的弹窗改为写日志。这样在 Docker / CI / 纯 SSH 下也能把
     * 依赖自动拉齐,不会卡死在一个没人能点的对话框上。</p>
     *
     * <p>注意:必须**在调用 ensureReady() 之前**设置。</p>
     */
    void setHeadless(bool headless) { m_headless = headless; }
    bool isHeadless() const { return m_headless; }

    /// 阻塞式执行完整引导。返回 false 表示无法继续,调用方应直接退出。
    bool ensureReady();

    /// 强制重新下载 native-obfuscator 依赖(供主窗口"重新下载依赖"菜单调用)
    bool refreshNativeObfuscator();

    /// 强制重新下载 jar-obfuscator 依赖(同上,取最新发行版里的那份)
    bool refreshJarObfuscator();

    /// 确保 jar-obfuscator 就绪:已有就跳过,没有才下载。
    /// (区别 refreshJarObfuscator:那个会先删掉重下)
    bool ensureJarObfuscatorReady();

    /// 确保控制流平坦化工具链就绪(LLVM 17 的 opt + AhxFlattening.so)。
    ///
    /// <p>非致命:拿不到时打包会退化成“不启用平坦化”,其余功能不受影响。
    /// 之所以不阻断,是因为平坦化是可选的防护选项 —— 让整个打包流程
    /// 因为一个可选依赖下不下来而不可用,代价太大。</p>
    bool ensureFlatteningToolchain();

    /// 确保 nullfuscator 就绪(反编译器对抗用)。
    ///
    /// <p>非致命:拿不到时第 9.5 步自动跳过,产物照样能用 —— 与平坦化
    /// 工具链同样的理由,不因一个可选依赖阻断整个打包。</p>
    bool ensureNullfuscator();

    /// opt 路径(<root>/libs/llvm17/opt)
    static QString flatteningToolchainPathForRoot(const QString &root);

    /// 插件路径(<root>/libs/AhxFlattening.so)
    static QString flatteningPluginPathForRoot(const QString &root);

    /// 强制重新安装便携版 Java(供主窗口"重新安装 Java"菜单调用)
    bool installPortableJava();

    /// 强制重新安装便携版 C++ 工具链(zig;供主窗口"重新安装工具链"菜单调用)
    bool installPortableCppToolchain();

    bool refreshJavaDetection();

    QString javaExecutable() const { return m_javaExe; }
    QString javaHome() const { return m_javaHome; }
    QString obfuscatorJarPath() const { return m_jarPath; }
    /// 便携版 C++ 编译器(CC 包装脚本);未就绪时为空串
    QString cppCompilerPath() const { return m_cppCompiler; }
    /// 便携版 C++ 编译器(CXX 包装脚本);未就绪时为空串
    QString cppCompilerXXPath() const { return m_cppCompilerXX; }
    QString installRoot() const { return m_root; }
    QString errorMessage() const { return m_error; }
    /// 引导过程中产生的日志,主窗口可直接回放到日志面板
    QStringList collectedLog() const { return m_log; }

    /// 依赖 jar 相对于安装根目录的固定位置
    static QString jarPathForRoot(const QString &root);
    /// jar-obfuscator 相对于安装根目录的固定位置
    /// (文件名必须与打包器查找的一致,见 .cpp 里的说明)
    static QString jarObfuscatorPathForRoot(const QString &root);
    /// nullfuscator 相对于安装根目录的固定位置
    /// (文件名必须与打包器查找的 `libs/nullfuscator-0.2.6.jar` 一致)
    static QString nullfuscatorPathForRoot(const QString &root);
    /// 便携版 Java 主程序路径
    static QString bundledJavaExecutable(const QString &root);
    /// 便携版 C++ 工具链(zig)的根目录
    static QString zigRootForRoot(const QString &root);
    /// 便携版 C++ 工具链的 zig 主程序
    static QString zigExecutable(const QString &root);
    /// 供 CMake/Makefile 当作编译器使用的包装脚本(cxx=false → CC,true → CXX)
    static QString zigCompilerWrapper(const QString &root, bool cxx);
    /// Windows 交叉编译所需的 jni_md.h 在工具链内的相对路径
    static QString zigWin32JniMdPath(const QString &root);

    /// 已安装的 zig 版本是否与受支持版本一致(只比主.次版本号)。
    ///
    /// <p>必须校验:就绪判定原先只看文件存在性,装了 0.16 就永远不换,
    /// 而 0.16 的 LLVM 21 bitcode 给 opt-17 会直接报错,平坦化静默降级。</p>
    ///
    /// @param reasonOut 不一致时写入原因(调用方负责记日志)
    static bool zigVersionMatches(const QString &zigExe, const QString &expected,
                                  QString *reasonOut = nullptr);
    /// 供其它模块复用的 Java 可执行文件名
    static QString javaExecutableName();

    /// 探测可用的 Java 主程序(不弹窗、不下载)。找不到返回空串。
    static QString detectJavaExecutable(QString *versionOut = nullptr, QString *homeOut = nullptr);
    /// 判断给定 java 主程序能否正常执行
    static bool probeJava(const QString &javaExecutable, QString *versionOut, QString *errorOut);
    /// 读取本地 native-obfuscator jar 自报的版本号(跑 `java -jar <jar> --version`)。
    /// 拿不到返回空串 —— 调用方应把它当作"无法判断",而不是"过期"。
    static QString probeNativeObfuscatorVersion(const QString &javaExecutable,
                                                const QString &jarPath);

signals:
    void logMessage(const QString &message);

private:
    bool m_headless = false;

    bool ensureJava();
    bool ensureNativeObfuscator();
    /// 确保 jar-obfuscator 就绪(缺失时从最新发行版下载)。
    /// 失败不算致命,所以恒返回 true —— 见 .cpp 里的说明。
    bool ensureJarObfuscator();
    bool ensureCppToolchain();
    bool downloadNativeObfuscatorArchive(const QString &zipUrl, QString *errorOut);

    /// 弹出带进度条的窗口完成一次下载(内部跑事件循环,调用期间界面不卡死)
    bool runDownloadWithDialog(const QString &title,
                               const QString &intro,
                               const QString &stage,
                               const QUrl &url,
                               const QString &destFile,
                               QString *errorOut);

    /// 确保 m_root 已确定
    void ensureRoot();
    QString preferredInstallRoot() const;
    QString stagingRoot() const;
    void appendLog(const QString &message);
    void warn(const QString &title, const QString &text);

    QWidget *m_parent = nullptr;
    QString m_root;
    QString m_javaExe;
    QString m_javaHome;
    QString m_jarPath;
    QString m_cppCompiler;
    QString m_cppCompilerXX;
    QString m_error;
    QStringList m_log;
};

#endif // RUNTIME_BOOTSTRAP_H
