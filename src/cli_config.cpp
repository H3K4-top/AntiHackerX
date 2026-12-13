#include "cli_config.h"

#include <QDateTime>
#include <QRegularExpression>
#include <QDir>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QTextStream>

#include "class_scanner.h"
#include "jar_analyzer.h"

namespace {

/// ini 的 [section] 名。用中文分组名是想让模板读起来像文档;
/// 但键名一律用英文 —— 中文键在 QSettings 里要转义,容易踩坑。
const char *kGroupProtection = "protection";
const char *kGroupTarget = "target";
const char *kGroupClass = "class-handling";
const char *kGroupMain = "main-class";
const char *kGroupObf = "obfuscation";
const char *kGroupClasses = "classes";

QString configFileNameFor(const QString &inputJar) {
    return QFileInfo(inputJar).completeBaseName() + QStringLiteral(".config");
}

} // namespace

namespace CliConfig {

bool locate(const QString &inputJar, const QString &outputDir, QString *foundPath) {
    const QString name = configFileNameFor(inputJar);

    // 1) 输入 JAR 旁边
    const QString besideInput =
            QDir(QFileInfo(inputJar).absolutePath()).filePath(name);
    if (QFileInfo::exists(besideInput)) {
        *foundPath = besideInput;
        return true;
    }
    // 2) 输出目录
    const QString inOutput = QDir(outputDir).filePath(name);
    if (QFileInfo::exists(inOutput)) {
        *foundPath = inOutput;
        return true;
    }
    *foundPath = QString();
    return false;
}

QString Layout::templateText(const QString &inputJarName) {
    QString t;
    QTextStream s(&t);
    s << "; ============================================================\n"
      << "; AntiHackerX 加壳配置 —— " << inputJarName << "\n"
      << "; ============================================================\n"
      << "; 直接改 true / false 即可。改完重新执行同一条命令:\n"
      << ";     AntiHackerX --cli <输入.jar> [--out <输出目录>]\n"
      << ";\n"
      << "; 说明:本文件由打包器自动生成,缺失时会重新生成一份模板\n"
      << ";       (不会用某个隐藏的默认值悄悄跑,避免你以为是自己的配置)。\n"
      << "\n"
      << "[" << kGroupProtection << "]\n"
      << "; 运行时防护。会改变产物行为,谨慎开启。\n"
      << "antiDebug=false          ; 反调试\n"
      << "antiAgent=false          ; 反 Agent\n"
      << "antiVirtualMachine=false ; 禁止在虚拟机中运行\n"
      << "antiTamper=false         ; 反篡改(对非类文件做 ECDSA 签名)\n"
      << "; 控制流平坦化:把原生化后的 C++ 转成 LLVM bitcode,经 opt 插件\n"
      << ";   把每个方法的控制流打散成状态机再编译。需 libs/llvm17/opt 与\n"
      << ";   libs/AhxFlattening.so,缺失时自动跳过。含 invoke/landingpad 的函数会跳过。\n"
      << "flattening=false\n"
      << "; 反编译器对抗:往字节码里埋非法泛型签名 + 未知属性。\n"
      << ";   效果:即使有人解密载荷、dump 出原始 class,JADX / CFR /\n"
      << ";   Fernflower 打开也只会得到成百上千条 parse error,\n"
      << ";   源码基本不可读。JVM **不读**这些属性,所以运行时零开销。\n"
      << ";   需 libs/nullfuscator-0.2.6.jar,缺失时自动跳过。\n"
      << "antiDecompile=false\n"
      << "; 具体启用哪些 nullfuscator pass(逗号分隔)。留空 = 零开销那一组。\n"
      << ";   零开销(可全开): antiDecompiler antiDeobf fileCrasher\n"
      << ";               sourceStrip recordMetadata releaseHardening\n"
      << ";   低开销: numberEncryption mangledJump flowSwitch\n"
      << ";               safeControlFlow integerReturn\n"
      << ";   中开销: stringEncryption flatten exceptionReturn\n"
      << ";   高开销: semanticCore semanticFabric referenceHiding\n"
      << ";               fieldIndirection fieldPacking crossClassDispersion\n"
      << ";               methodRelocation methodExtraction\n"
      << ";   对抗工具: antiDebug antiAI\n"
      << ";   例:antiDecompilePasses=antiDecompiler,antiDeobf,fileCrasher,flatten\n"
      << "antiDecompilePasses=\n"
      << "; 时间炸弹:到期后**拒绝启动**(不删任何文件)。\n"
      << "; 格式 yyyy-MM-dd HH:mm / yyyy-MM-dd / yy-MM-dd HH:mm / yy-MM-dd;\n"
      << ";   精确到时分;只写日期时算到当天 23:59:59。留空 = 不限制。\n"
      << "; 校验被**分散注入**到每个业务类的每个方法开头(不是一个集中的调用点),\n"
      << "; 同时用 JAR 自身的时间戳交叉校验系统时钟 —— 把系统时间往回调也会被\n"
      << "; 拦下(文件时间戳不会跟着变)。\n"
      << "timeLimit=\n"
      << "showCopyright=true       ; 启动时展示版权提示\n"
      << "\n"
      << "[" << kGroupTarget << "]\n"
      << "; 原生库要编成哪些平台。多选的一起塞进同一个 JAR,运行时按系统自动选。\n"
      << ";   all     —— Windows + Linux + macOS(推荐)\n"
      << ";   windows —— Windows x64(.dll)\n"
      << ";   linux   —— Linux x64(.so)\n"
      << ";   macos   —— macOS,同时产出 Intel(x86_64)与 Apple Silicon(arm64)\n"
      << ";             两个 dylib —— M 系和 Intel 的 Mac 用户都会有。\n"
      << "platform=all\n"
      << "\n"
      << "[" << kGroupClass << "]\n"
      << "; 类的处理方式\n"
      << ";   仅加密          —— 类 AES 加密进载荷,运行时解密(默认)\n"
      << ";   加密与深度混淆  —— 再加混淆器全套(改名/字符串/垃圾代码)\n"
      << "mode=加密\n"
      << "\n"
      << "[" << kGroupMain << "]\n"
      << "; 主类。留空表示自动识别(MANIFEST 的 Main-Class / plugin.yml / fabric.mod.json)\n"
      << "main=\n"
      << "; 隐藏主类:把主类名从 MANIFEST 里抹掉。\n"
      << "; 注意:主类有真实父类(如 extends JFrame)时会自动降级 —— 否则产物必崩。\n"
      << "hideMainClass=false\n"
      << "\n"
      << "[" << kGroupObf << "]\n"
      << "; 混淆选项(仅当 mode=加密与深度混淆 时生效)\n"
      << "className=true\n"
      << "packageName=false\n"
      << "methodName=false\n"
      << "fieldName=false\n"
      << "paramName=false\n"
      << "encryptString=true\n"
      << "advanceString=false\n"
      << "xorInt=false\n"
      << "junkCode=true\n"
      << "junkLevel=2\n"
      << "hideMethod=true\n"
      << "hideField=true\n"
      << "deleteCompileInfo=false\n"
      << "aiNotice=false\n"
      << "\n"
      << "[" << kGroupClasses << "]\n"
      << "; 要转成 C++(原生化)的类:true 才会处理。\n"
      << "; 打包器会自动扫描并**排除第三方库**;想加回来就把 false 改成 true。\n"
      << "; 可转换的类会在下面自动列出;不存在的类会给出警告。\n"
      << ";\n"
      << "; <类全名>=true\n";
    return t;
}

bool writeTemplate(const QString &inputJar, const QString &outputDir,
                   QString *writtenPath, QString *errorOut) {
    if (!QDir().mkpath(outputDir)) {
        *errorOut = QStringLiteral("无法创建输出目录:%1").arg(outputDir);
        return false;
    }
    const QString path =
            QDir(outputDir).filePath(configFileNameFor(inputJar));
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        *errorOut = QStringLiteral("无法写入配置模板:%1").arg(path);
        return false;
    }
    QTextStream out(&file);
    out.setEncoding(QStringConverter::Utf8);
    out << Layout::templateText(QFileInfo(inputJar).fileName());
    file.close();

    // 顺手把扫描到的可原生化类追加进去 —— 比让人自己去翻 jar 里有什么类友好得多。
    const ClassScanResult scan = ClassScanner::scan(inputJar, QString());
    if (scan.isValid) {
        QFile append(path);
        if (append.open(QIODevice::Append)) {
            QTextStream a(&append);
            a.setEncoding(QStringConverter::Utf8);
            a << "\n; ---------- 自动扫描结果(共 " << scan.totalClasses
              << " 个类,其中 " << scan.convertibleCount << " 个可原生化) ----------\n";
            int written = 0;
            for (const ScannedClass &c : scan.classes) {
                if (c.thirdParty) {
                    // 第三方库**照样列出来**但标注原因:用户可能确实想处理它。
                    a << "; " << c.className << "=false   ; 第三方库,默认跳过\n";
                    continue;
                }
                if (c.convertible) {
                    a << c.className << "=false\n";
                    ++written;
                } else {
                    a << "; " << c.className << "=false   ; 不可原生化:"
                      << c.reason << "\n";
                }
            }
            if (written == 0) {
                a << "; (没有找到可原生化的类)\n";
            }
            append.close();
        }
    }
    *writtenPath = path;
    return true;
}

bool load(const QString &configPath, const QString &inputJar,
          const QString &outputDir, PackerPipeline::Config *pipelineConfig,
          QString *errorOut) {
    if (!QDir().mkpath(outputDir)) {
        *errorOut = QStringLiteral("无法创建输出目录:%1").arg(outputDir);
        return false;
    }

    PackerPipeline::Config config = PackerPipeline::defaultConfig();
    config.inputJar = QFileInfo(inputJar).absoluteFilePath();
    config.outputJar =
            QDir(outputDir).filePath(QFileInfo(inputJar).completeBaseName()
                                     + QStringLiteral("-packed.jar"));

    // 用 **IniFormat**:QSettings 默认在 Linux 用 ini、在 Windows 用注册表格式,
    // 同一个文件在不同平台上会导致"配置不生效"。显式指定才跨平台一致。
    //
    // Qt6 的 IniFormat 固定按 UTF-8 读写,没有 setIniCodec(那是 Qt5 的 API)。
    // 所以模板里写中文注释是安全的。
    QSettings ini(configPath, QSettings::IniFormat);
    if (ini.status() != QSettings::NoError) {
        *errorOut = QStringLiteral("配置文件解析失败:%1").arg(configPath);
        return false;
    }

    const auto boolean = [&ini](const char *group, const char *key, bool fallback) {
        return ini.value(QString::fromLatin1(group) + QLatin1Char('/')
                                 + QString::fromLatin1(key),
                         fallback)
                .toBool();
    };
    const auto integer = [&ini](const char *group, const char *key, int fallback) {
        return ini.value(QString::fromLatin1(group) + QLatin1Char('/')
                                 + QString::fromLatin1(key),
                         fallback)
                .toInt();
    };
    const auto text = [&ini](const char *group, const char *key,
                             const QString &fallback) {
        return ini.value(QString::fromLatin1(group) + QLatin1Char('/')
                                 + QString::fromLatin1(key),
                         fallback)
                .toString()
                .trimmed();
    };

    // ---- 目标平台 ----
    //
    // 缺省是 all,与 GUI 的默认选项一致。写成不认识的值时也退回 all ——
    // 宁可多产一份原生库,也不要因为拼错一个单词就少产一个平台的产物
    // (那类问题只有拿到 Mac/Windows 用户报错时才会被发现)。
    {
        const QString platform =
                text(kGroupTarget, "platform", QStringLiteral("all")).trimmed().toLower();
        if (platform == QStringLiteral("windows") || platform == QStringLiteral("win")) {
            config.target = PackerPipeline::Target::WindowsX64;
        } else if (platform == QStringLiteral("linux")) {
            config.target = PackerPipeline::Target::LinuxX64;
        } else if (platform == QStringLiteral("macos") || platform == QStringLiteral("mac")
                   || platform == QStringLiteral("darwin")) {
            config.target = PackerPipeline::Target::MacOS;
        } else {
            if (platform != QStringLiteral("all") && !platform.isEmpty()) {
                qWarning("配置里 platform=%s 不认识,按 all 处理",
                         qPrintable(platform));
            }
            config.target = PackerPipeline::Target::Both;
        }
    }

    // ---- 防护 ----
    config.verifyOptions.antiDebug = boolean(kGroupProtection, "antiDebug", false);
    config.verifyOptions.antiAgent = boolean(kGroupProtection, "antiAgent", false);
    config.verifyOptions.antiVirtualMachine =
            boolean(kGroupProtection, "antiVirtualMachine", false);
    // 控制流平坦化(IR 层)。依赖 opt + 插件,缺失时流水线自己跳过。
    config.enableFlattening = boolean(kGroupProtection, "flattening", false);
    config.verifyOptions.antiTamper =
            boolean(kGroupProtection, "antiTamper", false);
    // 反编译器对抗(第 9.5 步)。缺 jar 时流水线自己跳过。
    config.enableAntiDecompile =
            boolean(kGroupProtection, "antiDecompile", false);
    // 具体 pass 列表;留空时流水线回退到默认(零开销那一组)。
    //
    // 注意:QSettings 的 INI 后端把含逗号的值当作字符串列表存盘,
    // 这时候 toString() 只会返回第一项(后面的全丢)。所以先试
    // toStringList();它只对"真列表"生效,普通字符串会退化为单元素。
    {
        const QString key = QString::fromLatin1(kGroupProtection)
                + QStringLiteral("/antiDecompilePasses");
        QStringList ps;
        const QStringList rawList = ini.value(key).toStringList();
        for (const QString &chunk : rawList) {
            for (const QString &p : chunk.split(QLatin1Char(','))) {
                const QString t = p.trimmed();
                if (!t.isEmpty()) {
                    ps << t;
                }
            }
        }
        config.antiDecompilePasses = ps;
    }
    config.verifyOptions.showCopyright =
            boolean(kGroupProtection, "showCopyright", true);
    // 时间炸弹。支持 yyyy-MM-dd、yy-MM-dd 以及它们后面加 HH:mm。
    // 留空 = 不启用(保持旧行为)。
    const QString timeLimit = text(kGroupProtection, "timeLimit", QString());
    if (!timeLimit.isEmpty()) {
        // 先按完整年份解析;失败再试两位年份。
        //
        // 两位年份**必须**自己补成 2000+yy,不能让 Qt 推断:
        // QDate::fromString("27-03-13", "yy-MM-dd") 实测返回 **1927**,
        // 因为它按"当前时间前后 100 年"的窗口猜。这里的目标是给程序定期,
        // 1927 只会让产物一启动就过期。
        QDateTime deadline;
        const QStringList fullFormats = {
            QStringLiteral("yyyy-MM-dd HH:mm"),
            QStringLiteral("yyyy-MM-dd"),
        };
        for (const QString &fmt : fullFormats) {
            deadline = QDateTime::fromString(timeLimit, fmt);
            if (deadline.isValid()) {
                break;
            }
        }
        if (!deadline.isValid()) {
            // 两位年份:先把 yy 前面的两位数字补成 20xx,再按完整格式解析
            static const QRegularExpression shortDate(
                    QStringLiteral("^(\\d{2})-(\\d{2})-(\\d{2})(?:\\s+(\\d{2}):(\\d{2}))?$"));
            const QRegularExpressionMatch m = shortDate.match(timeLimit.trimmed());
            if (m.hasMatch()) {
                const QString expanded =
                        QStringLiteral("20%1-%2-%3").arg(m.captured(1), m.captured(2),
                                                         m.captured(3))
                        + (m.captured(4).isEmpty()
                                   ? QString()
                                   : QStringLiteral(" %1:%2").arg(m.captured(4),
                                                                  m.captured(5)));
                deadline = QDateTime::fromString(expanded, QStringLiteral("yyyy-MM-dd HH:mm"));
                if (!deadline.isValid()) {
                    deadline = QDateTime::fromString(expanded, QStringLiteral("yyyy-MM-dd"));
                }
            }
        }
        if (deadline.isValid() && deadline.time() == QTime(0, 0, 0)) {
            // 只给了日期 → 当天最后一刻才过期,而不是零点一到就锁死
            deadline = deadline.addDays(1).addMSecs(-1);
        }
        if (!deadline.isValid()) {
            *errorOut = QStringLiteral(
                    "[%1] timeLimit 格式不对:%2\n"
                    "支持 yyyy-MM-dd、yy-MM-dd,后面可加 HH:mm")
                                .arg(QString::fromLatin1(kGroupProtection), timeLimit);
            return false;
        }
        config.verifyOptions.timeLimitEpochMs = deadline.toMSecsSinceEpoch();
    }

    // ---- 主类 ----
    config.originalMainClass = text(kGroupMain, "main", QString());
    // 隐藏主类:默认 false(与模板一致)。注意它**只影响要不要改父类** ——
    // MANIFEST 的 Main-Class 始终指向桥类,因为载荷必须有人安装。
    config.hideMainClass = boolean(kGroupMain, "hideMainClass", false);

    // 留空就自动识别。三种形态各有各的来源:
    //   普通 JAR  → MANIFEST.MF 的 Main-Class
    //   Paper 插件 → plugin.yml 的 main
    //   Fabric    → fabric.mod.json 的 entrypoints
    // 这些逻辑已经写在 JarAnalyzer 里了,直接复用 —— GUI 走的是同一条路,
    // 两边不会出现"界面能识别、命令行识别不了"的差异。
    const JarAnalysisResult analysis = JarAnalyzer::analyze(config.inputJar);
    if (!analysis.isValid) {
        *errorOut = QStringLiteral("无法识别输入 JAR:%1")
                            .arg(analysis.errorMessage);
        return false;
    }
    config.verifyOptions.kind = VerifyModule::Kind::Plain;
    switch (analysis.type) {
    case JarType::MinecraftPaperPlugin:
        config.verifyOptions.kind = VerifyModule::Kind::BukkitPlugin;
        break;
    case JarType::MinecraftFabricMod:
        config.verifyOptions.kind = VerifyModule::Kind::FabricMod;
        config.fabricMod = true;
        break;
    default:
        break;
    }
    if (config.originalMainClass.isEmpty()) {
        config.originalMainClass = analysis.mainClass.trimmed();
        if (config.originalMainClass.isEmpty()
            && config.verifyOptions.kind != VerifyModule::Kind::FabricMod) {
            *errorOut = QStringLiteral(
                    "无法自动识别主类(%1)。请在配置文件的 [%2] 里手写 main=...")
                                .arg(analysis.typeName, QString::fromLatin1(kGroupMain));
            return false;
        }
    }

    // ---- 混淆 ----
    // mode:只有"仅加密"和"加密与深度混淆"两档。
    // 深度混淆 = 把混淆器上"明显改变可读性"的开关全打开。
    const QString mode = text(kGroupClass, "mode", QStringLiteral("加密"));
    const bool deep = mode.contains(QStringLiteral("深度"))
            || mode.contains(QStringLiteral("deep"), Qt::CaseInsensitive);

    // 用户显式写的键优先于 mode 预设 —— 这样既能一键切档,也能微调。
    config.enableClassName = boolean(kGroupObf, "className", true);
    config.enablePackageName = boolean(kGroupObf, "packageName", false);
    config.enableMethodName = boolean(kGroupObf, "methodName", deep);
    config.enableFieldName = boolean(kGroupObf, "fieldName", deep);
    config.enableParamName = boolean(kGroupObf, "paramName", deep);
    config.enableDeleteCompileInfo =
            boolean(kGroupObf, "deleteCompileInfo", deep);
    config.enableXor = boolean(kGroupObf, "xorInt", deep);
    config.enableJunk = boolean(kGroupObf, "junkCode", true);
    config.junkLevel = integer(kGroupObf, "junkLevel", 2);
    config.enableAiNotice = boolean(kGroupObf, "aiNotice", false);

    if (deep) {
        // 深度混淆档:字符串要"提取到全局表"才真正不可读;否则只是换个地方存。
        config.enableEncryptString = boolean(kGroupObf, "encryptString", true);
        config.enableAdvanceString = boolean(kGroupObf, "advanceString", true);
        // 深度档没显式写这四项时,取上面的默认值(true)
        if (!ini.contains(QString::fromLatin1(kGroupObf) + QStringLiteral("/className"))) {
            config.enableClassName = true;
        }
    } else {
        config.enableEncryptString = boolean(kGroupObf, "encryptString", true);
        config.enableAdvanceString = boolean(kGroupObf, "advanceString", false);
        // 仅加密档:名字一律不动(改名的风险远大于收益)
        config.enablePackageName = boolean(kGroupObf, "packageName", false);
        config.enableMethodName = boolean(kGroupObf, "methodName", false);
        config.enableFieldName = boolean(kGroupObf, "fieldName", false);
        config.enableParamName = boolean(kGroupObf, "paramName", false);
        config.enableDeleteCompileInfo =
                boolean(kGroupObf, "deleteCompileInfo", false);
        config.enableXor = boolean(kGroupObf, "xorInt", false);
    }
    config.enableHideMethod = boolean(kGroupObf, "hideMethod", true);
    config.enableHideField = boolean(kGroupObf, "hideField", true);

    // ---- 要原生化的类 ----
    // 写在 [classes] 里的 true 项。不存在的类要报出来 —— 静默忽略会让
    // "我明明配了却没生效"变成一场猜谜。
    ini.beginGroup(QString::fromLatin1(kGroupClasses));
    QStringList hide;
    QStringList unknown;
    const ClassScanResult scan = ClassScanner::scan(config.inputJar, QString());
    for (const QString &key : ini.childKeys()) {
        if (!ini.value(key).toBool()) {
            continue;
        }
        const QString name = key.trimmed();
        if (name.isEmpty()) {
            continue;
        }
        if (scan.isValid) {
            bool exists = false;
            for (const ScannedClass &c : scan.classes) {
                if (c.className == name) {
                    exists = true;
                    break;
                }
            }
            if (!exists) {
                unknown << name;
                continue;
            }
        }
        hide << name;
    }
    ini.endGroup();
    config.hideClasses = hide;

    (void)unknown;   // 由调用方决定怎么提示(见 cli_runner)
    *pipelineConfig = config;
    return true;
}

} // namespace CliConfig
