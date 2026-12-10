#include "cli_runner.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QTextStream>
#include <QTimer>

#include <cstdio>

#include "cli_config.h"
#include "packer_pipeline.h"
#include "runtime_bootstrap.h"

namespace {

QTextStream &out() {
    static QTextStream s(stdout);
    s.setEncoding(QStringConverter::Utf8);
    return s;
}

QTextStream &err() {
    static QTextStream s(stderr);
    s.setEncoding(QStringConverter::Utf8);
    return s;
}

void usage(const QString &prog) {
    out() << "AntiHackerX 命令行加壳模式\n\n"
          << "用法:\n"
          << "  " << prog << " --cli <输入.jar> [--out <输出目录>]\n\n"
          << "选项:\n"
          << "  --cli              启用命令行模式(必需)\n"
          << "  --out <目录>       输出目录;默认是当前目录\n"
          << "  --force-template   即使已有配置文件也重新生成模板(会覆盖)\n"
          << "  --help             显示本帮助\n\n"
          << "配置文件:\n"
          << "  打包器会在 <输入.jar> 旁边或 <输出目录> 里找 <输入文件名>.config。\n"
          << "  找不到时会生成一份带注释的模板然后**中止**,请先编辑再重跑。\n\n"
          << "退出码: 0 成功 / 1 参数错 / 2 配置缺失 / 3 环境不完整 / 4 加壳失败\n";
}

QStringList valueOf(const QStringList &args, const QString &flag) {
    const int i = args.indexOf(flag);
    if (i >= 0 && i + 1 < args.size()) {
        return { args.at(i + 1) };
    }
    return {};
}

} // namespace

namespace CliRunner {

bool isCliInvocation(const QStringList &args) {
    return args.contains(QStringLiteral("--cli"));
}

int run(const QStringList &args) {
    const QString prog = args.isEmpty()
            ? QStringLiteral("AntiHackerX")
            : QFileInfo(args.first()).fileName();

    if (args.contains(QStringLiteral("--help")) || args.contains(QStringLiteral("-h"))) {
        usage(prog);
        return 0;
    }

    // --cli 后面那个"不带 - 开头的参数"就是输入 JAR。
    //
    // ⚠️ 必须从 i = 1 开始:args[0] 是**程序自身的路径**
    // (/path/to/AntiHackerX)。从 0 开始会把程序名当成输入 JAR,
    // 于是配置文件被命名成 AntiHackerX.config —— 实测踩到。
    QString inputJar;
    for (int i = 1; i < args.size(); ++i) {
        const QString a = args.at(i);
        if (a == QStringLiteral("--cli") || a == QStringLiteral("--out")
            || a == QStringLiteral("--force-template")) {
            continue;
        }
        if (a.startsWith(QLatin1Char('-'))) {
            continue;
        }
        // 跳过 --out 的值
        if (i > 0
            && (args.at(i - 1) == QStringLiteral("--out"))) {
            continue;
        }
        if (inputJar.isEmpty()) {
            inputJar = a;
        }
    }

    if (inputJar.isEmpty()) {
        err() << "错误: --cli 需要一个输入 JAR\n\n";
        usage(prog);
        return 1;
    }
    const QFileInfo inputInfo(inputJar);
    if (!inputInfo.exists() || !inputInfo.isFile()) {
        err() << "错误: 找不到输入 JAR:" << inputJar << "\n";
        return 1;
    }

    QStringList outValue = valueOf(args, QStringLiteral("--out"));
    const QString outputDir = outValue.isEmpty()
            ? QDir::currentPath()
            : QFileInfo(outValue.first()).absoluteFilePath();

    // ---- 1. 定位 / 生成配置 ----
    QString configPath;
    const bool forceTemplate = args.contains(QStringLiteral("--force-template"));
    if (forceTemplate || !CliConfig::locate(inputInfo.absoluteFilePath(), outputDir,
                                            &configPath)) {
        QString written;
        QString error;
        if (!CliConfig::writeTemplate(inputInfo.absoluteFilePath(), outputDir,
                                      &written, &error)) {
            err() << "错误: " << error << "\n";
            return 2;
        }
        out() << "已生成配置模板: " << written << "\n\n"
              << "请先按需修改(把要原生化的类改成 true),然后重新执行同一条命令。\n"
              << "模板里已自动列出可原生化的类,并标注了被跳过的第三方库。\n";
        return 2;
    }
    out() << "配置文件: " << configPath << "\n";

    // ---- 2. 运行环境(无界面:依赖自动拉齐,不弹窗) ----
    //
    // CLI 与 GUI 走**同一套**引导逻辑(RuntimeBootstrap),区别只在
    // headless 开关:所有"是否安装"的确认框自动按"是"处理,
    // 提示类弹窗改写进日志。这样在 Docker / CI 里也能一条命令跑通。
    const bool installDeps = !args.contains(QStringLiteral("--no-install-deps"));
    RuntimeBootstrap bootstrap(nullptr);
    QObject::connect(&bootstrap, &RuntimeBootstrap::logMessage,
                     [](const QString &line) {
                         out() << line << "\n";
                         out().flush();
                     });
    if (!installDeps) {
        // 用户明确要求不下载:只做检测(缺什么由下面的显式检查报错)。
        QString javaVersion;
        QString javaHome;
        const QString javaExe =
                RuntimeBootstrap::detectJavaExecutable(&javaVersion, &javaHome);
        if (javaExe.isEmpty()) {
            err() << "错误: 未检测到 Java 运行环境(--no-install-deps 已禁用自动安装)。\n";
            return 3;
        }
        out() << "Java    : " << javaExe << " (" << javaVersion << ")\n";
    } else {
        bootstrap.setHeadless(true);
        if (!bootstrap.ensureReady()) {
            err() << "错误: 运行环境准备失败:" << bootstrap.errorMessage() << "\n";
            return 3;
        }
    }

    PackerPipeline::Config config;
    QString configError;
    if (!CliConfig::load(configPath, inputInfo.absoluteFilePath(), outputDir,
                         &config, &configError)) {
        err() << "错误: " << configError << "\n";
        return 2;
    }
    if (installDeps) {
        // 引导阶段已经确认过可用路径,以它为准(NVBF 的 jar 路径由引导决定)。
        config.javaExe = bootstrap.javaExecutable();
        config.javaHome = bootstrap.javaHome();
        if (installDeps) {
            bootstrap.ensureJarObfuscatorReady();   // 已存在时会直接跳过
        }
        // 依赖路径以引导结果为优先,但 config 里的查找逻辑仍要能兜住开发机
        // 直接跑仓库 target/ 的情况 —— 这里只在引导确实装到东西时才覆盖。
        const QString installedObf =
                RuntimeBootstrap::jarObfuscatorPathForRoot(bootstrap.installRoot());
        if (QFileInfo(installedObf).size() > 0) {
            config.obfuscatorJar = installedObf;
        }
        const QString installedNobf =
                RuntimeBootstrap::jarPathForRoot(bootstrap.installRoot());
        if (QFileInfo(installedNobf).size() > 0) {
            config.nobfJar = installedNobf;
        }
    }

    // 依赖:和 GUI 一样用同一套查找逻辑;缺失时不下载(CI 应预置 libs/)。
    if (config.obfuscatorJar.isEmpty()) {
        err() << "错误: 找不到 jar-obfuscator。\n"
              << "      请把 jar-obfuscator-2.0.1-jar-with-dependencies.jar 放到程序的 libs/ 目录。\n";
        return 3;
    }
    if (config.nobfJar.isEmpty()) {
        err() << "错误: 找不到 native-obfuscator.jar(应位于程序的 libs/ 目录)。\n";
        return 3;
    }
    out() << "混淆器  : " << config.obfuscatorJar << "\n"
          << "输入    : " << config.inputJar << "\n"
          << "输出    : " << config.outputJar << "\n\n";

    // ---- 3. 跑流水线 ----
    // PackerPipeline 本身不弹窗,只发信号 —— 非常适合无头运行。
    // 注意:它的各个 step 是**同步**跑的,run() 返回时已完成;
    // 但内部用 QProcess::waitForFinished,所以需要事件循环处理
    // 定时器/子进程通知,因此下面开一个 QEventLoop 等 finished 信号。
    PackerPipeline pipeline;
    int exitCode = 4;

    QObject::connect(&pipeline, &PackerPipeline::log,
                     [](const QString &line) {
                         out() << line << "\n";
                         out().flush();
                     });
    QObject::connect(&pipeline, &PackerPipeline::staged,
                     [](int index, int total, const QString &name) {
                         out() << "===== [" << index << "/" << total << "] "
                               << name << " =====\n";
                         out().flush();
                     });
    QObject::connect(&pipeline, &PackerPipeline::finished,
                     [&exitCode](bool ok, const QString &message) {
                         if (ok) {
                             out() << "\n完成: " << message << "\n";
                             exitCode = 0;
                         } else {
                             err() << "\n失败: " << message << "\n";
                             exitCode = 4;
                         }
                         out().flush();
                         err().flush();
                         QCoreApplication::quit();
                     });

    out() << "===== 开始加壳 =====\n";
    out().flush();
    pipeline.startAsync(config);

    QCoreApplication::exec();
    return exitCode;
}

} // namespace CliRunner
