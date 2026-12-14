#include "packer_pipeline.h"

#include "antidecompile_options.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTextStream>
#include <QThread>

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

#include "archive.h"
#include <QRandomGenerator>

#include <unzip.h>

namespace {

/** 总步数(用于进度) */
constexpr int kTotalSteps = 12;

/** Windows 版 jni_md.h 内容。
 *  交叉编译到 Windows 时需要它:Linux JDK 只自带 include/linux/jni_md.h。 */
const char *const kWin32JniMd =
        "#ifndef _JAVASOFT_JNI_MD_H_\n"
        "#define _JAVASOFT_JNI_MD_H_\n"
        "\n"
        "#define JNIEXPORT __declspec(dllexport)\n"
        "#define JNIIMPORT __declspec(dllimport)\n"
        "#define JNICALL __stdcall\n"
        "\n"
        "/* long 在 Windows 上是 32 位 */\n"
        "typedef long jint;\n"
        "typedef long long jlong;\n"
        "typedef signed char jbyte;\n"
        "\n"
        "#endif\n";

/** macOS 版 jni_md.h 内容。
 *
 *  交叉编译到 macOS 时需要它:Linux JDK 只自带 include/linux/jni_md.h,
 *  而 macOS JDK 的对应文件叫 include/darwin/jni_md.h。
 *
 *  注意几处与 Linux 版的差异:
 *   · JNIEXPORT 是 visibility("default") 而不是空 —— macOS 上默认可见性
 *     受 -fvisibility 影响,不显式标 default 的话 JNI_OnLoad 可能被藏掉;
 *   · JNICALL 必须展开成**空**(x86_64 与 arm64 macOS 都不用 stdcall);
 *   · long 在 64 位 macOS 上是 64 位,所以 jlong 用 long(与 Linux 一致,
 *     与 Windows 的 long long 不同)。
 */
const char *const kDarwinJniMd =
        "#ifndef _JAVASOFT_JNI_MD_H_\n"
        "#define _JAVASOFT_JNI_MD_H_\n"
        "\n"
        "#define JNIEXPORT __attribute__((visibility(\"default\")))\n"
        "#define JNIIMPORT __attribute__((visibility(\"default\")))\n"
        "#define JNICALL\n"
        "\n"
        "typedef int jint;\n"
        "#ifdef _LP64\n"
        "typedef long jlong;\n"
        "#else\n"
        "typedef long long jlong;\n"
        "#endif\n"
        "typedef signed char jbyte;\n"
        "\n"
        "#endif\n";

/** 把内嵌资源释放成磁盘上的文件 */
bool releaseResource(const QString &resourcePath, const QString &targetPath,
                     QString &errorMessage) {
    QFile in(resourcePath);
    if (!in.exists()) {
        errorMessage = QStringLiteral("资源不存在: %1").arg(resourcePath);
        return false;
    }
    if (!in.open(QIODevice::ReadOnly)) {
        errorMessage = QStringLiteral("无法读取资源 %1:%2").arg(resourcePath, in.errorString());
        return false;
    }
    const QByteArray data = in.readAll();
    in.close();

    QDir().mkpath(QFileInfo(targetPath).absolutePath());
    QFile out(targetPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        errorMessage = QStringLiteral("无法写入 %1:%2").arg(targetPath, out.errorString());
        return false;
    }
    if (out.write(data) != data.size()) {
        errorMessage = QStringLiteral("写入 %1 不完整").arg(targetPath);
        return false;
    }
    out.close();
    return true;
}

/** 列出 JAR 里以 suffix 结尾的条目名(默认全部) */
QStringList listJarEntries(const QString &jarPath, const QString &suffix = QString()) {
    QStringList out;
    unzFile zip = unzOpen(jarPath.toUtf8().constData());
    if (!zip) {
        return out;
    }
    if (unzGoToFirstFile(zip) == UNZ_OK) {
        do {
            char nameBuffer[2048] = {0};
            unz_file_info info;
            if (unzGetCurrentFileInfo(zip, &info, nameBuffer, sizeof(nameBuffer) - 1,
                                      nullptr, 0, nullptr, 0) != UNZ_OK) {
                continue;
            }
            const QString entry = QString::fromUtf8(nameBuffer);
            if (entry.endsWith(QLatin1Char('/'))) {
                continue;
            }
            if (suffix.isEmpty() || entry.endsWith(suffix)) {
                out << entry;
            }
        } while (unzGoToNextFile(zip) == UNZ_OK);
    }
    unzClose(zip);
    return out;
}

constexpr quint16 kAccInterface  = 0x0200;
constexpr quint16 kAccAnnotation = 0x2000;
constexpr quint16 kAccEnum       = 0x4000;
constexpr quint16 kAccModule     = 0x8000;

/**
 * 从 class 字节里取 access_flags。
 *
 * <p><b>必须是「跳过常量池之后再读 2 字节」。</b>ClassFile 的结构是</p>
 *
 * <pre>
 *   magic(4) minor(2) major(2) constant_pool_count(2) constant_pool[...] access_flags(2)
 * </pre>
 *
 * <p>access_flags <b>不在固定偏移上</b> —— 在 magic 后第 8 字节处拿到的是
 * constant_pool_count(比如 0x0a27),跳过它当 flags 用会得出完全荒唐的值。</p>
 *
 * <p>解析失败(畸形/未知 tag)返回 0。</p>
 */
quint16 classAccessFlagsOf(const QByteArray &data) {
    const int len = data.size();
    if (len < 10) {
        return 0;
    }
    const unsigned char *b = reinterpret_cast<const unsigned char *>(data.constData());
    if (b[0] != 0xCA || b[1] != 0xFE || b[2] != 0xBA || b[3] != 0xBE) {
        return 0;
    }
    const auto u2 = [b](int p) -> int { return (b[p] << 8) | b[p + 1]; };
    int p = 8;                                  // 跳过 magic/minor/major
    const int cpCount = u2(p);
    p += 2;
    for (int i = 1; i < cpCount; i++) {
        if (p >= len) {
            return 0;
        }
        const int tag = b[p++];
        switch (tag) {
        case 1:                                 // Utf8
            if (p + 2 > len) { return 0; }
            p += 2 + u2(p);
            break;
        case 7: case 8: case 16: case 19: case 20:   // Class/String/MethodType/Module/Package
            p += 2;
            break;
        case 15:                                // MethodHandle
            p += 3;
            break;
        case 3: case 4: case 9: case 10: case 11: case 12:
        case 17: case 18:                       // Integer/Float/Fieldref/Methodref/.../Dynamic
            p += 4;
            break;
        case 5: case 6:                         // Long/Double 各占两个常量槽
            p += 8;
            i++;
            break;
        default:
            return 0;                           // 不认识的 tag:不猜
        }
        if (p > len) {
            return 0;
        }
    }
    if (p + 2 > len) {
        return 0;
    }
    return quint16(u2(p));
}

/**
 * 读出指定类的 access_flags。
 *
 * <p>只读每个 class 的前 8 字节,而且<b>只遍历一次</b> JAR —— 逐个 unzOpen
 * 会慢得离谱(几千个类)。名字用内部名(斜杠分隔);JAR 里没有的不会出现在结果里。</p>
 */
QHash<QString, quint16> readClassAccessFlags(const QString &jarPath,
                                            const QStringList &internalNames) {
    QHash<QString, quint16> out;
    if (internalNames.isEmpty()) {
        return out;
    }
    QHash<QString, bool> wanted;
    for (const QString &name : internalNames) {
        wanted.insert(name, true);
    }
    unzFile zip = unzOpen(jarPath.toUtf8().constData());
    if (!zip) {
        return out;
    }
    if (unzGoToFirstFile(zip) == UNZ_OK) {
        do {
            char nameBuffer[2048] = {0};
            unz_file_info info;
            if (unzGetCurrentFileInfo(zip, &info, nameBuffer, sizeof(nameBuffer) - 1,
                                      nullptr, 0, nullptr, 0) != UNZ_OK) {
                continue;
            }
            const QString entry = QString::fromUtf8(nameBuffer);
            if (!entry.endsWith(QStringLiteral(".class"))) {
                continue;
            }
            const QString internal = entry.left(entry.size() - 6);
            if (!wanted.contains(internal)) {
                continue;
            }
            if (unzOpenCurrentFile(zip) != UNZ_OK) {
                continue;
            }
            // 常量池的长度不固定,只能把整个 class 读出来再跳过去。
            QByteArray data;
            data.resize(int(info.uncompressed_size));
            const int n = unzReadCurrentFile(zip, data.data(), unsigned(info.uncompressed_size));
            unzCloseCurrentFile(zip);
            if (n > 0) {
                data.truncate(n);
                out.insert(internal, classAccessFlagsOf(data));
            }
        } while (unzGoToNextFile(zip) == UNZ_OK);
    }
    unzClose(zip);
    return out;
}

/** 递归复制整棵目录树 */
bool copyTree(const QString &srcDir, const QString &dstDir, QString &errorMessage) {
    QDir src(srcDir);
    if (!src.exists()) {
        errorMessage = QStringLiteral("源目录不存在: %1").arg(srcDir);
        return false;
    }
    if (!QDir().mkpath(dstDir)) {
        errorMessage = QStringLiteral("无法创建目标目录: %1").arg(dstDir);
        return false;
    }
    const QFileInfoList entries = src.entryInfoList(
            QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const QFileInfo &entry : entries) {
        const QString dst = QDir(dstDir).filePath(entry.fileName());
        if (entry.isDir()) {
            if (!copyTree(entry.absoluteFilePath(), dst, errorMessage)) {
                return false;
            }
        } else {
            QFile::remove(dst);
            if (!QFile::copy(entry.absoluteFilePath(), dst)) {
                errorMessage = QStringLiteral("复制失败: %1 -> %2")
                                       .arg(entry.absoluteFilePath(), dst);
                return false;
            }
        }
    }
    return true;
}

/** 在若干候选路径里找第一个存在的文件 */
QString firstExisting(const QStringList &candidates) {
    for (const QString &candidate : candidates) {
        if (QFileInfo::exists(candidate)) {
            return QFileInfo(candidate).absoluteFilePath();
        }
    }
    return QString();
}

/**
 * 多份都存在时取**修改时间较新**的那一份。
 *
 * 为什么不是简单地"按列表顺序取第一个":同一依赖确实会同时存在两份 ——
 * 引导流程把便携版下到 `bin/libs/`,而开发机仓库里还有一份自己构建的
 * `jar-obfuscator/target/*.jar`。固定优先便携版的话,开发机改了 fork 却
 * 会静默跑旧的发布版,排查"改了没生效"要花掉一整轮。
 *
 * 实际用哪一份会写进打包日志(见 stepObfuscateUser),不用猜。
 */
QString newestExisting(const QStringList &candidates) {
    QString best;
    QDateTime bestTime;
    for (const QString &candidate : candidates) {
        const QFileInfo info(candidate);
        if (!info.exists() || info.size() <= 0) {
            continue;
        }
        const QDateTime modified = info.lastModified();
        if (best.isEmpty() || modified > bestTime) {
            best = info.absoluteFilePath();
            bestTime = modified;
        }
    }
    return best;
}

/** 递归收集指定后缀的文件 */
QStringList collectBySuffix(const QString &dir, const QStringList &suffixes) {
    QStringList out;
    QDirIterator it(dir, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        for (const QString &suffix : suffixes) {
            if (path.endsWith(suffix)) {
                out << path;
                break;
            }
        }
    }
    out.sort();
    return out;
}

/** jar-obfuscator 的字符串加密会把字面量换成
 *  `<decryptClassName>.<decryptMethodName>("密文")`。这个"解密器类"的默认名字是
 *  org.apache.commons.collections.list.AbstractHashMap —— 每次混淆都会生成一份、
 *  且内嵌的 AES 密钥是随机的新密钥。
 *
 *  于是同一趟流水线里混淆两个 JAR 就会撞名:用户 JAR 里一份、验证模块里一份,
 *  同名不同密钥。运行时 AhxClassLoader 是**父优先**,用户类发起的解密调用会被
 *  应用类路径上的模块版解密器接走,拿错密钥解出 null —— 表现为
 *  `System.getProperty(null) -> NullPointerException`,而且字符串越用得多炸得越晚,
 *  极难排查。
 *
 *  所以这里给每次混淆随机分配一个候选名,并保证两次不重复。
 *  候选都取自真实存在的第三方类名,反编译时不会显得突兀。 */
const char *const kDecryptNamePool[] = {
    "org.apache.commons.collections.list.AbstractHashMap",
    "org.apache.commons.collections.map.AbstractHashedMap",
    "org.apache.commons.collections.keyvalue.AbstractMapEntry",
    "org.apache.commons.collections.map.AbstractReferenceMap",
    "org.apache.commons.collections.buffer.AbstractBuffer",
    "org.apache.commons.collections.set.AbstractSetDecorator",
    "org.apache.commons.collections.bag.AbstractMapBag",
    "org.apache.commons.collections.map.AbstractInputCheckedMapDecorator",
};

QString pickDecryptClassName(const QStringList &avoid) {
    QStringList pool;
    for (const char *const candidate : kDecryptNamePool) {
        const QString name = QString::fromLatin1(candidate);
        if (!avoid.contains(name)) {
            pool << name;
        }
    }
    if (pool.isEmpty()) {
        return QStringLiteral("org.apache.commons.collections.list.AbstractHashMap");
    }
    return pool.at(QRandomGenerator::global()->bounded(pool.size()));
}

/** 另一个必须避开的解密器符号名(方法名/密钥字段名)。
 *  这两个名字是固定的,本身不会互相冲突,但同一 JVM 里同名类的同名成员会让人
 *  误以为是同一个类,故一并随机化。 */
QString pickDecryptMethodName() {
    static const char *const pool[] = { "newMap", "map", "lookup", "resolve" };
    return QString::fromLatin1(pool[QRandomGenerator::global()->bounded(4)]);
}

QString pickDecryptKeyName() {
    static const char *const pool[] = { "LiLiLLLiiiLLiiLLi", "llILiLliiLiiLiL", "iLiLliLILiLLiii" };
    return QString::fromLatin1(pool[QRandomGenerator::global()->bounded(3)]);
}

/** 由真实 AES 密钥反推 {@code AhxRuntime.STRING_PAYLOAD_KEY}。
 *
 *  与 {@code AhxRuntime.stringKey()} 严格互为逆运算:
 *  <pre>
 *    Java 侧(运行期):
 *      state    = ((i+1) * 0x9E3779B97F4A7C15) >>> 40
 *      v        = payloadKey[i] ^ state
 *      aesKey[i] = 0x21 + ((v & 0x7FFFFFFF) % 94)
 *
 *    这里(打包期)反过来解 payloadKey[i]:
 *      want = aesKey[i] - 0x21                       // 0..93
 *      payloadKey[i] = want ^ state
 *  </pre>
 *
 *  注意 {@code payloadKey[i] ^ state} 一定是非负的(两者都不超过 2^40 的
 *  低 24 位,异或后 & 0x7FFFFFFF 等于原值),所以反推不需要额外处理符号。
 *
 *  ⚠ 改这里必须同步改 {@code AhxRuntime.stringKey()} —— 两边不一致的
 *  后果是产物能启动但所有字符串都是乱码,极难排查。
 */
QList<int> deriveStringPayloadKey(const QString &aesKey) {
    QList<int> out;
    const QByteArray bytes = aesKey.toUtf8();
    const int n = qMin(16, bytes.size());
    for (int i = 0; i < n; ++i) {
        const quint64 state = ((static_cast<quint64>(i) + 1) * 0x9E3779B97F4A7C15ULL) >> 40;
        const int want = (static_cast<quint8>(bytes.at(i)) - 0x21) % 94;
        out << (want ^ static_cast<int>(state));
    }
    return out;
}

/** 公钥指纹(SHA-256 前 8 字节,X.509 DER 的 hex 字符串作为输入)。
 *
 *  与 {@code AhxSign keygen} 打印的那个算法一致 —— 出错时两边能对得上号,
 *  能直接确认“产物里烧的是哪把钥匙”。 */
QString pubKeyFingerprint(const QString &spkiHex) {
    const QByteArray spki = QByteArray::fromHex(spkiHex.toLatin1());
    const QByteArray digest =
            QCryptographicHash::hash(spki, QCryptographicHash::Sha256);
    QStringList parts;
    for (int i = 0; i < 8 && i < digest.size(); ++i) {
        parts << QStringLiteral("%1").arg(static_cast<quint8>(digest.at(i)), 2, 16,
                                           QLatin1Char('0'));
    }
    return parts.join(QLatin1Char(':'));
}

/** 生成一段纯小写字母的随机标识符。
 *
 *  用作 native 包的目录名 / 加载器类名 / 合成隐藏类名前缀。**必须每份产物都不同**,
 *  因为 NOBF 的加载器与合成隐藏类是被原生库用
 *  {@code DefineClass(..., nullptr, ...)} 定义到 <b>bootstrap</b> 加载器里的 ——
 *  那是整个 JVM 全局的名字空间。两份都用加壳的插件装在一起时,若名字相同
 *  (上游默认是 {@code native0} / {@code Loader} / {@code Hidden0}),第二个就会:
 *
 *  <pre>
 *  LinkageError: loader 'bootstrap' attempted duplicate class definition
 *      for native0.hidden.Hidden0
 *  </pre>
 *
 *  而直接加载失败 —— 这是实测踩过的坑,不是理论担忧。 */
QString randomNativeName() {
    static const char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz";
    QString s;
    for (int i = 0; i < 8; ++i) {
        s.append(QLatin1Char(kAlphabet[QRandomGenerator::global()->bounded(26)]));
    }
    return s;
}

/**
 * 平坦化工具链自检。
 *
 * <p>用 zig 编一个极小文件成 bitcode,再让 opt 读一次。目的**只有一个**:
 * 尽早发现 zig 与 opt 的 LLVM 版本不匹配。</p>
 *
 * <p>为什么必须有这一步:LLVM 的 bitcode 是"向下不兼容"的。zig 0.16 内嵌
 * LLVM 21,它产出的 bitcode 里会带 18+ 才有的属性;LLVM 17 的 opt 读到
 * 就直接报</p>
 *
 * <pre>
 *   error: Unknown attribute kind (102)
 *   (Producer: 'LLVM21.1.0' Reader: 'LLVM 17.0.6')
 * </pre>
 *
 * <p>实测踩过:如果不在开工前检查,这个错误会在几百个源文件里各刷一遍,
 * 用户看到满屏报错却不知道根因是"zig 版本太高"。</p>
 *
 * @return true 表示链路可用
 */
bool probeFlatteningToolchain(const PackerPipeline::Config &config,
                              const QString &workDir, QString &errorMessage,
                              const QString &commonArgsProbe = QString()) {
    QDir().mkpath(workDir);
    const QString src = QDir(workDir).filePath(QStringLiteral("probe.cpp"));
    const QString bc = QDir(workDir).filePath(QStringLiteral("probe.bc"));
    const QString out = QDir(workDir).filePath(QStringLiteral("probe.out.bc"));

    {
        QFile f(src);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            errorMessage = QStringLiteral("无法写自检文件");
            return false;
        }
        // 故意写一点"有结构"的代码:单纯的算术函数在 LLVM 21 下产出的
        // bitcode 里不会有新增属性,自检会假通过(实测踩过)。
        // 用 C++ 标准库容器能逼出异常处理、模板实例化和较新的属性记录,
        // 与 NOBF 生成代码的特征更接近。
        f.write("#include <vector>\n"
                "#include <string>\n"
                "#include <map>\n"
                "extern \"C\" int ahx_probe(int x) {\n"
                "  std::vector<int> v; v.push_back(x);\n"
                "  std::map<std::string,int> m; m[\"k\"] = x;\n"
                "  int s = 0; for (int i : v) s += i;\n"
                "  for (auto &kv : m) s += kv.second;\n"
                "  return s;\n"
                "}\n");
    }

    auto run = [&](const QString &program, const QStringList &args, QString &err) {
        QProcess p;
        p.setWorkingDirectory(workDir);
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start(program, args);
        if (!p.waitForStarted(15000) || !p.waitForFinished(120000)) {
            err = QStringLiteral("启动/执行失败:%1").arg(program);
            return false;
        }
        if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) {
            err = QString::fromLocal8Bit(p.readAll()).trimmed();
            return false;
        }
        return true;
    };

    QString err;
    if (!run(config.zigExe,
             { QStringLiteral("c++"), QStringLiteral("-c"), src,
               QStringLiteral("-o"), bc, QStringLiteral("-emit-llvm"),
               QStringLiteral("-O0"), QStringLiteral("-g0"),
               QStringLiteral("-Xclang"), QStringLiteral("-disable-O0-optnone") },
             err)) {
        errorMessage = QStringLiteral("zig 生成 bitcode 失败:%1").arg(err);
        return false;
    }

    if (!run(config.optExe,
             { QStringLiteral("-passes=function(reg2mem)"), bc,
               QStringLiteral("-o"), out },
             err)) {
        // 这里最典型的就是 "Unknown attribute kind (N) (Producer: 'LLVMxx')"
        errorMessage = err;
        return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// 构造 / 默认配置
// ---------------------------------------------------------------------------

PackerPipeline::PackerPipeline(QObject *parent) : QObject(parent) {
}

PackerPipeline::Config PackerPipeline::defaultConfig() {
    Config config;
    const QString appDir = QCoreApplication::applicationDirPath();
    const QString projectRoot = QFileInfo(appDir + "/../..").absoluteFilePath();

    config.javaExe = QStringLiteral("java");
    config.javacExe = QStringLiteral("javac");
    config.jarExe = QStringLiteral("jar");
    // zig 交叉编译需要 JNI 头文件(jni.h / jni_md.h),它们位于 $JAVA_HOME/include
    config.javaHome = qEnvironmentVariable("JAVA_HOME");

    config.obfuscatorJar = newestExisting({
        appDir + "/libs/jar-obfuscator-2.0.1-jar-with-dependencies.jar",
        projectRoot + "/jar-obfuscator/target/jar-obfuscator-2.0.1-jar-with-dependencies.jar",
    });
    config.nobfJar = firstExisting({
        appDir + "/libs/native-obfuscator.jar",
    });
    // 反编译器对抗用的 nullfuscator。找不到就自动跳过这一步(只告警),
    // 不影响出包 —— 老用户机器上可能还没有这个 jar。
    config.antiDecompileJar = firstExisting({
        appDir + "/libs/nullfuscator-0.2.6.jar",
    });
    config.antiDecompileConfig = firstExisting({
        projectRoot + "/AntiHackerXVerify/tools/anti-decompile.hocon",
    });
    // ⚠ 优先用 appDir(libs/zig)而不是 projectRoot:
    //
    // 磁盘上可能同时存在两份 zig —— 源码树的 libs/zig 和打包器旁边的
    // <bin>/libs/zig。运行时 bootstrap 维护的是后者(它就在可执行文件
    // 旁边),前者只可能是开发机上手工放的。若优先取 projectRoot,
    // 实际执行的编译器与它自带的 libc++ 目录会对不上,导致 -isystem
    // 算出的相对路径错层、所有源文件编译失败。
    config.zigExe = firstExisting({
        appDir + "/libs/zig/zig",
        projectRoot + "/libs/zig/zig",
    });
    config.ahxPackerSrc = firstExisting({
        projectRoot + "/AntiHackerXVerify/tools/AhxPacker.java",
    });
    config.ahxInjectSrc = firstExisting({
        projectRoot + "/AntiHackerXVerify/tools/AhxInject.java",
    });
    // ASM:AhxInject 唯一的依赖。优先用随程序分发的副本(导到 bin/libs/),
    // 开发机上退回本地 Maven 仓库,最后再退回仓库里的 libs/。
    config.asmJar = newestExisting({
        appDir + "/libs/asm-9.6.jar",
        appDir + "/libs/asm.jar",
        projectRoot + "/libs/asm-9.6.jar",
        QDir::homePath() + "/.m2/repository/org/ow2/asm/asm/9.6/asm-9.6.jar",
        QDir::homePath() + "/.m2/repository/org/ow2/asm/asm/9.8/asm-9.8.jar",
    });

    // 控制流平坦化用的两件东西。两者都是可选的:找不到就跳过这一步。
    //
    // 为什么是独立的 opt 而不是直接给 zig 挂插件:zig 是静态链接 + stripped,
    // 导出的 LLVM 动态符号是 0 个,任何 pass plugin 都加载不了
    // (error: 'Dynamic loading not supported')。官方 opt 导出了 2.6 万个
    // llvm:: 符号, -load-pass-plugin 才正常工作。
    //
    // 版本约束(硬):opt 内嵌的 LLVM 必须和 zig 能读的 bitcode 版本一致。
    // zig 0.12 内嵌 LLVM 17,所以这里找 17。
    config.optExe = firstExisting({
        appDir + "/libs/llvm17/opt",
        appDir + "/libs/opt",
        projectRoot + "/libs/llvm17/opt",
    });
    config.flaPlugin = firstExisting({
        appDir + "/libs/AhxFlattening.so",
        projectRoot + "/libs/AhxFlattening.so",
    });

    return config;
}

void PackerPipeline::startAsync(const Config &config) {
    if (m_running) {
        emit finished(false, QStringLiteral("流水线已在运行"));
        return;
    }
    m_stop = false;
    m_running = true;

    QThread *thread = QThread::create([this, config]() { run(config); });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void PackerPipeline::requestStop() {
    m_stop = true;
}

void PackerPipeline::abort(const QString &reason) {
    m_stop = true;
    emit log(QStringLiteral("[中止] %1").arg(reason));
}

// ---------------------------------------------------------------------------
// 主流程
// ---------------------------------------------------------------------------

void PackerPipeline::run(const Config &config) {
    QElapsedTimer timer;
    timer.start();

    QString error;

    const QString appDir = QCoreApplication::applicationDirPath();
    const QFileInfo inputInfo(config.inputJar);
    const QString buildDir = QDir(appDir).filePath(inputInfo.completeBaseName() + QStringLiteral("+Verify-build"));

    auto fail = [&](const QString &what) {
        m_running = false;
        emit finished(false, QStringLiteral("%1 失败:%2").arg(what, error));
    };

    // 工作目录:纯中间产物,每次重建
    {
        if (QDir(buildDir).exists() && !QDir(buildDir).removeRecursively()) {
            error = QStringLiteral("无法清理构建目录 %1").arg(buildDir);
            fail(QStringLiteral("准备"));
            return;
        }
        if (!QDir().mkpath(buildDir)) {
            error = QStringLiteral("无法创建构建目录 %1").arg(buildDir);
            fail(QStringLiteral("准备"));
            return;
        }
        emit log(QStringLiteral("构建目录: %1").arg(buildDir));
    }

    int step = 0;

    // ---- 0. Fabric:读元数据 + 改写 fabric.mod.json ----
    // 必须在混淆**之前**:混淆要用到“哪些类冻结改名”,而那份名单是从
    // mixins.json 里读出来的。
    QString fabricBridge;
    if (config.fabricMod) {
        fabricBridge = VerifyModule::bootstrapClassNameFor(config.originalMainClass);
        emit log(QStringLiteral("检测到 Fabric MOD,桥类: %1").arg(fabricBridge));
        if (!stepPrepareFabricMod(config, config.inputJar, fabricBridge, error)) {
            fail(QStringLiteral("读取 Fabric 元数据"));
            return;
        }
        emit log(QStringLiteral("mixin 类(明文 + 冻结改名): %1 个")
                         .arg(m_fabricKeepPlain.size()));
    }

    // ---- 1. 混淆用户 JAR ----
    emit staged(++step, kTotalSteps, QStringLiteral("混淆用户 JAR"));
    QString userJar;
    QString mappingFile;
    if (!stepObfuscateUser(config, buildDir, userJar, mappingFile, error)) {
        fail(QStringLiteral("混淆用户 JAR"));
        return;
    }

    // ---- 2. 解析映射,得到用户主类的新名字 ----
    emit staged(++step, kTotalSteps, QStringLiteral("解析改名映射"));
    QString targetClass;
    if (!stepResolveTarget(mappingFile, config.originalMainClass, targetClass, error)) {
        fail(QStringLiteral("解析改名映射"));
        return;
    }
    emit log(QStringLiteral("目标主类(改名后): %1").arg(targetClass));

    // 用户在界面上勾选「要隐藏的类」→ 翻译成混淆后的内部名,供白名单使用。
    const QHash<QString, QString> classMapping = parseMappingFile(mappingFile);
    const QStringList hideInternalNames =
            resolveHideClassNames(config.hideClasses, classMapping);
    if (!config.hideClasses.isEmpty()) {
        emit log(QStringLiteral("选中 %1 个用户类要转原生")
                         .arg(hideInternalNames.size()));
    }

    // ---- 从「要转原生的类」里剔除 NOBF 处理不了的 ----
    // 枚举 / 接口 / 注解 / module-info 一律不转。
    //
    // 枚举是实测踩到的坑:CollisionData 这个枚举被转成 76 个 native 方法后,
    // 它的 <clinit>(javac 生成:创建常量实例、填 $VALUES、调用受保护的
    // Enum.<init>)被搬进原生库;而 native 侧解析类型引用时用的并不是插件自己的
    // PluginClassLoader,于是形如 [L.../StateType; 的数组类型直接
    // NoClassDefFoundError。接口/注解没有可执行方法体,转了只有风险。
    QStringList nativeCandidates = hideInternalNames;
    if (!nativeCandidates.isEmpty()) {
        const QHash<QString, quint16> accessFlags =
                readClassAccessFlags(userJar, nativeCandidates);
        // mixin 类同样不能转原生:Mixin 要解析它们的注解,并把 handler 方法的
        // **字节码**搬进目标类;方法体被搬进原生库后 handler 只剩 native stub,
        // Mixin 要么搬不过去、要么搬出一堆 native 方法 —— 注入静默失效或直接崩。
        // 这些类本来就是「明文 + 冻结改名」的(见 stepPrepareFabricMod),不该出现
        // 在原生化名单里。用户勾到了就在这里剔除,并明确告诉他。
        QSet<QString> mixinInternal;
        for (const QString &name : m_fabricKeepPlain) {
            mixinInternal.insert(QString(name).replace(QLatin1Char('.'), QLatin1Char('/')));
        }
        QStringList keep;
        QStringList skipped;
        QStringList mixinSkipped;
        for (const QString &name : nativeCandidates) {
            const quint16 flags = accessFlags.value(name, 0);
            if (flags & (kAccInterface | kAccAnnotation | kAccEnum | kAccModule)) {
                skipped << name;
            } else if (mixinInternal.contains(name)) {
                mixinSkipped << name;
            } else {
                keep << name;
            }
        }
        if (!skipped.isEmpty()) {
            emit log(QStringLiteral("剔除 %1 个不适合原生的类(枚举/接口/注解)")
                             .arg(skipped.size()));
            emit log(QStringLiteral("  例如: %1")
                             .arg(skipped.mid(0, 5).join(QStringLiteral(", "))));
        }
        if (!mixinSkipped.isEmpty()) {
            emit log(QStringLiteral("剔除 %1 个 mixin 类(必须保持可读字节码,"
                                    "否则 Mixin 注入会失效)")
                             .arg(mixinSkipped.size()));
            emit log(QStringLiteral("  例如: %1")
                             .arg(mixinSkipped.mid(0, 5).join(QStringLiteral(", "))));
        }
        nativeCandidates = keep;
        emit log(QStringLiteral("实际送进 NOBF: %1 个类")
                         .arg(nativeCandidates.size()));
    }

    // 用户给的服务端 / API 依赖。Paper 插件编验证模块时**必须**有它,
    // 否则 import org.bukkit.plugin.java.JavaPlugin 直接编不过。
    const QStringList extraJars = expandJars(config.extraClassPath);
    if (!extraJars.isEmpty()) {
        qint64 total = 0;
        for (const QString &jar : extraJars) {
            total += QFileInfo(jar).size();
        }
        emit log(QStringLiteral("额外类路径: %1 个 jar,共 %2 MB")
                         .arg(extraJars.size())
                         .arg(total / 1024.0 / 1024.0, 0, 'f', 1));
    }

    // 缺省入口类名:由 VerifyModule 依据目标包决定
    const QString entryClass = VerifyModule::bootstrapClassNameFor(targetClass);

    // 载荷里出现过的包。解密出来的类必须由宿主类加载器定义,而
    // Lookup#defineClass 要求同包 —— 所以每个包得先放一个「定义器」进去。
    QStringList payloadPackages;
    {
        const QStringList entries = listJarEntries(userJar, QStringLiteral(".class"));
        for (const QString &entry : entries) {
            // 多版本 JAR 的 META-INF/versions/9/... 不是合法的 Java 包名,
            // 拿它去生成定义器会编不过。这类条目要么被丢掉要么按资源保留,
            // 绝不能按包名处理。
            if (entry.startsWith(QStringLiteral("META-INF/"), Qt::CaseInsensitive)) {
                continue;
            }
            const int slash = entry.lastIndexOf(QLatin1Char('/'));
            const QString pkg = slash < 0 ? QString()
                                          : entry.left(slash).replace(QLatin1Char('/'), QLatin1Char('.'));
            if (!payloadPackages.contains(pkg)) {
                payloadPackages << pkg;
            }
        }
        emit log(QStringLiteral("载荷包: %1 个").arg(payloadPackages.size()));
    }

    // ---- 3. 释放验证模块源码 + 生成入口 ----
    emit staged(++step, kTotalSteps, QStringLiteral("生成加壳入口"));
    //
    // 反篡改是个“先烧公钥、后签名”的闭环:入口类里必须已经带着公钥,而签名要等
    // 产物内容全部确定之后才能算。所以密钥对必须在装配入口**之前**生成。
    // 私钥只留在构建目录,打包成功后即删。
    QString tamperPubKeyHex;
    QString signKeyPath;
    if (config.verifyOptions.antiTamper) {
        if (!stepGenerateSignKey(config, buildDir, tamperPubKeyHex, error)) {
            fail(QStringLiteral("生成签名密钥"));
            return;
        }
        signKeyPath = QDir(buildDir).filePath(QStringLiteral("ahx-sign.key"));
        emit log(QStringLiteral("反篡改:已生成 ECDSA P-256 密钥对,公钥指纹 %1")
                         .arg(pubKeyFingerprint(tamperPubKeyHex)));
    }
    QString moduleWorkDir;
    QString keyHex;
    QStringList definerClasses;
    if (!stepPrepareModule(config, targetClass, payloadPackages, tamperPubKeyHex,
                           moduleWorkDir, keyHex, definerClasses, error)) {
        fail(QStringLiteral("生成加壳入口"));
        return;
    }
    emit log(QStringLiteral("载荷密钥(仅打包器持有): %1...").arg(keyHex.left(16)));

    // ---- 4. 编译验证模块 ----
    emit staged(++step, kTotalSteps, QStringLiteral("编译验证模块"));
    QString moduleJar;
    if (!stepCompileModule(config, moduleWorkDir, targetClass, definerClasses,
                           moduleJar, error)) {
        fail(QStringLiteral("编译验证模块"));
        return;
    }

    // ---- 5. 混淆验证模块(入口类保名) ----
    // 不用再给定义器传黑名单:编译时它们就被摘出了模块 JAR,
    // 混淆器根本看不到它们。
    emit staged(++step, kTotalSteps, QStringLiteral("混淆验证模块"));
    QString moduleObfJar;
    if (!stepObfuscateModule(config, moduleJar, entryClass, QStringList(),
                             moduleObfJar, error)) {
        fail(QStringLiteral("混淆验证模块"));
        return;
    }

    // ---- 6. 转换验证模块为 C++ ----
    //
    // 两份 NOBF 产物的包名 / 加载器类名 / 隐藏类名前缀全都每份随机。
    // 它们会被原生库定义进 bootstrap 加载器(全局名字空间),
    // 名字撞了就 LinkageError —— 见 randomNativeName() 的注释。
    const QString moduleNativePkg = randomNativeName();
    const QString moduleLoaderName = randomNativeName();
    const QString moduleHiddenName = randomNativeName();
    const QString userNativePkg = randomNativeName();
    const QString userLoaderName = randomNativeName();
    const QString userHiddenName = randomNativeName();
    emit staged(++step, kTotalSteps, QStringLiteral("转换验证模块"));
    QString moduleCppDir;
    QString moduleNativeJar;
    if (!stepNativeConvert(config, moduleObfJar,
                           QDir(buildDir).filePath(QStringLiteral("module-native")),
                           moduleNativePkg, moduleLoaderName, moduleHiddenName,
                           QString(), QString(), QStringList(),
                           moduleCppDir, moduleNativeJar, error)) {
        fail(QStringLiteral("转换验证模块"));
        return;
    }

    // NOBF 的 -l 只收目录,把额外的 jar 汇总一份给它。
    // 这是可选的精度优化,失败就算了(算不准栈帧会退化成 Object,不会报错)。
    const QString nobfLibsDir = QDir(buildDir).filePath(QStringLiteral("nobf-libs"));
    if (!extraJars.isEmpty()) {
        const int n = stageNobfLibs(extraJars, nobfLibsDir);
        emit log(QStringLiteral("NOBF 类路径: 已备好 %1 个 jar").arg(n));
    }

    // ---- 7. 把选中的用户类也转成 C++ ----
    //     载荷源随之换成 NOBF 的产物:选中类在那里已经变成 native stub,
    //     未选中的类字节不动。没有勾选就整步跳过,保持旧行为。
    QString userNativeJar = userJar;   // 载荷源(默认就是混淆后的用户 JAR)
    QString userCppDir;
    QString userNativeDir;             // NOBF 工作目录,注入时要从这里取 <pkg>/**
    bool haveUserNative = false;

    emit staged(++step, kTotalSteps, QStringLiteral("转换选中类"));
    if (nativeCandidates.isEmpty()) {
        emit log(QStringLiteral("没有可转换的用户类,跳过(只原生化验证模块)"));
    } else {
        const QString whiteList = buildNativeWhiteList(nativeCandidates);
        if (!writeFile(QDir(buildDir).filePath(QStringLiteral("user-native-whitelist.txt")),
                       whiteList, error)) {
            fail(QStringLiteral("转换选中类"));
            return;
        }
        userNativeDir = QDir(buildDir).filePath(QStringLiteral("user-native"));
        QString convertedJar;
        if (!stepNativeConvert(config, userJar, userNativeDir,
                               userNativePkg, userLoaderName, userHiddenName,
                               QDir(buildDir).filePath(QStringLiteral("user-native-whitelist.txt")),
                               extraJars.isEmpty() ? QString() : nobfLibsDir,
                               QStringList(),
                               userCppDir, convertedJar, error)) {
            fail(QStringLiteral("转换选中类"));
            return;
        }
        userNativeJar = convertedJar;
        haveUserNative = true;
    }

    // ---- 8. 交叉编译原生库 ----
    emit staged(++step, kTotalSteps, QStringLiteral("交叉编译原生库"));

    // 先优化 NOBF 生成的 C++,再编译。
    //
    // 顺序不能反:这一步是**改源码**。放在编译之后就没有意义了。
    // 也必须在 stepNativeConvert 之后 —— 那时 cppDir 里才有生成好的文件。
    //
    // 为什么要有这一步:NOBF 是逐方法翻译的,方法之间不做直接调用优化。
    // 一个 native 方法调另一个同库 native 方法时,生成的仍是
    // env->CallStaticXxxMethod(...) —— 绕回 Java 层再用 JNI 反射调回来。
    // 实测一个被循环调用的 static int add(int,int) 能慢到 39 秒/1 亿次。
    // 详见 stepOptimizeNativeCpp 的注释。
    //
    // 这一步失败**不算致命**:最坏情况只是产物性能没优化,照样能用。
    {
        QString optError;
        if (!stepOptimizeNativeCpp(config, moduleCppDir, optError)) {
            emit log(QStringLiteral("[警告] 原生代码优化失败(产物仍可用):%1").arg(optError));
        }
        if (haveUserNative) {
            if (!stepOptimizeNativeCpp(config, userCppDir, optError)) {
                emit log(QStringLiteral("[警告] 原生代码优化失败(产物仍可用):%1")
                                 .arg(optError));
            }
        }
    }

    if (!stepBuildNative(config, moduleCppDir, error)) {
        fail(QStringLiteral("交叉编译原生库"));
        return;
    }
    if (haveUserNative && !stepBuildNative(config, userCppDir, error)) {
        fail(QStringLiteral("交叉编译原生库"));
        return;
    }

    // ---- 9. 修补 Loader ----
    emit staged(++step, kTotalSteps, QStringLiteral("回填原生库"));
    if (!stepPatchLoader(config, QFileInfo(moduleNativeJar).absolutePath(), error)) {
        fail(QStringLiteral("回填原生库"));
        return;
    }
    if (haveUserNative
        && !stepPatchLoader(config, QFileInfo(userNativeJar).absolutePath(), error)) {
        fail(QStringLiteral("回填原生库"));
        return;
    }

    // ---- 9.2 结构混淆 ----
    //
    // 把「会改变字节码结构」的混淆(垃圾指令 / 隐藏方法字段 / 字符串 AES 加密 / 异或)
    // 从第一阶段(第 1 步)**挑到**这里,只对未被原生的类做。
    //
    // 为什么要拆开:
    //   · NOBF 是逐条指令翻译的(InsnHandler 按 opcode 分派、FrameHandler
    //     依赖 StackMapTable 自洽),它面对的必须是 javac 生成的规范形态。
    //     花指令会让方法体膨胀、栈帧推断压力暴增 —— 轻则生成低效 C++
    //     (每个方法一个 C++ 函数),重则 RuntimeException 退场。
    //   · 而未被原生的类不会进 NOBF,混淆它们对 NOBF 零影响,却能把
    //     「剩下的明文类」也保護起来。
    //
    // 位置:必须在 NOBF(第 7 步)之后、反编译对抗(9.5)之前 ——
    // 拆完结构的字节码如果再去喂 nullfuscator,它会因为认不出畸形签名而崩。
    if (config.enableDeleteCompileInfo || config.enableAiNotice) {
        emit staged(++step, kTotalSteps, QStringLiteral("结构混淆"));
        // nativeCandidates 是**原始全限定名(点分隔)**,而 jar 里的条目是
        // **改名后的内部名(斜杠分隔)** —— 必须先用映射表翻译,否则一个都
        // 匹配不上,已原生的类会被当成「未原生」再混淆一遍(改坏 stub)。
        const QStringList nativeInternal = resolveHideClassNames(nativeCandidates, classMapping);
        QString structError;
        if (!stepStructObfuscate(config, userNativeJar, nativeInternal, structError)) {
            // 只告警不中断:这一步失败最坏就是没结构混淆,产物照样能跑。
            emit log(QStringLiteral("[警告] 结构混淆失败(产物仍可用):%1").arg(structError));
        }
    }

    // ---- 9.5 反编译器对抗 ----
    //
    // 放在这里而不是更早,有两个硬理由:
    //   · 必须晚于 NOBF —— 它按标准字节码逐条翻译,喂畸形签名进去
    //     会让它报错退场(而且那种错很难看懂);
    //   · 必须早于「加密与合并」—— 业务类一旦 AES 加密进 p.dat,
    //     就再也没有机会改它的字节码了。
    //
    // 改的是 userNativeJar(载荷源),不是原始 userJar —— 前者已经包含
    // NOBF 生成的原生 stub,后者不会进最终载荷。
    if (config.enableAntiDecompile) {
        const QString mainClass = config.originalMainClass.trimmed();
        if (!stepAntiDecompile(config, userNativeJar, mainClass, error)) {
            // 只告警不中断:这一步失败最坏就是没有反编译器对抗,
            // 产物照样能跑。不能因为它把整个打包废掉。
            emit log(QStringLiteral("[警告] 反编译器对抗失败(产物仍可用):%1").arg(error));
            error.clear();
        }
    }

    // ---- 10. 组装注入目录并合并 ----
    emit staged(++step, kTotalSteps, QStringLiteral("加密与合并"));
    const QString injectDir = QDir(buildDir).filePath(QStringLiteral("inject"));
    QDir().mkpath(injectDir);

    // 验证模块那一半:<moduleNativePkg>/** 与模块的 native stub 一起明文注入。
    if (!runTool(config.jarExe,
                 QStringList() << QStringLiteral("xf") << moduleNativeJar,
                 injectDir, error)) {
        fail(QStringLiteral("解包验证模块"));
        return;
    }
    // 选中用户类那一半:**只**注入 <userNativePkg>/**,那些类的 stub 本身要留在载荷里。
    // 若把 NOBF 产出整个解出来,未选中的用户类会明文落到应用类路径上 ——
    // 既破坏了加密,也会让「载荷里的同名类」和「类路径上的明文类」打架。
    if (haveUserNative) {
        const QString tmpDir = QDir(buildDir).filePath(QStringLiteral("user-native-extract"));
        QDir().mkpath(tmpDir);
        if (!runTool(config.jarExe,
                     QStringList() << QStringLiteral("xf") << userNativeJar,
                     tmpDir, error)) {
            fail(QStringLiteral("解包用户原生类"));
            return;
        }
        const QString src = QDir(tmpDir).filePath(userNativePkg);
        const QString dst = QDir(injectDir).filePath(userNativePkg);
        if (!QDir(src).exists() || !copyTree(src, dst, error)) {
            error = error.isEmpty()
                    ? QStringLiteral("NOBF 产物里没有 %1 目录:%2").arg(userNativePkg, src)
                    : error;
            fail(QStringLiteral("加密与合并"));
            return;
        }
        emit log(QStringLiteral("已注入 %1/(用户原生类的加载器)").arg(userNativePkg));

        // ---- NOBF 自带的运行时辅助类必须一起注入明文区 ----
        //
        // NOBF 在生成 C++ 时会往产物里塞一些它自己需要的辅助类(实测是
        // org/apache/commons/collections/list/AbstractHashMap 这类)。
        // 它们**不在用户的原始 JAR 里**,所以:
        //   · [2] 算 payloadPackages 时算不到它们 → 没有对应的定义器;
        //   · 要是把它们留在载荷里,运行时 AhxRuntime 会抛
        //     IllegalStateException: 找不到包「org.apache.commons.collections.list」的定义器
        //
        // 正确做法:凡是「NOBF 产物里有、但第一阶段产物里没有」的类,
        // 都是 NOBF 自己的东西,和 <nativePkg>/ 一样放明文区。
        // 明文区的类由宿主加载器直接定义,不需要定义器。
        {
            QSet<QString> originalClasses;
            for (const QString &e : listJarEntries(userJar, QStringLiteral(".class"))) {
                originalClasses.insert(e);
            }
            int injectedAux = 0;
            for (const QString &e : listJarEntries(userNativeJar, QStringLiteral(".class"))) {
                if (originalClasses.contains(e)) {
                    continue;      // 用户自己的类,留在载荷里
                }
                if (e.startsWith(userNativePkg + QLatin1Char('/'))) {
                    continue;      // 加载器,前面已注入
                }
                const QString from = QDir(tmpDir).filePath(e);
                const QString to = QDir(injectDir).filePath(e);
                if (!QFileInfo::exists(from)) {
                    continue;
                }
                QDir().mkpath(QFileInfo(to).absolutePath());
                if (!QFile::copy(from, to)) {
                    error = QStringLiteral("复制 NOBF 辅助类失败:%1").arg(e);
                    fail(QStringLiteral("加密与合并"));
                    return;
                }
                ++injectedAux;
            }
            if (injectedAux > 0) {
                emit log(QStringLiteral("已注入 %1 个 NOBF 运行时辅助类(明文区,无需定义器)")
                                 .arg(injectedAux));
            }
        }
    }

    // 补原生库:NOBF 的 Loader 用 getResourceAsStream("/nativeN/x64-*.so") 从 JAR 里取,
    // 而那个 JAR 是在编译**之前**由 NOBF 生成的,不可能含刚编出来的库。
    if (!placeNativeLibs(moduleCppDir, QDir(injectDir).filePath(moduleNativePkg), error)) {
        fail(QStringLiteral("加密与合并"));
        return;
    }
    if (haveUserNative
        && !placeNativeLibs(userCppDir, QDir(injectDir).filePath(userNativePkg), error)) {
        fail(QStringLiteral("加密与合并"));
        return;
    }

    // 定义器补回明文区。它们在编译后就被摘出了模块 JAR(见 stepCompileModule),
    // 所以既没被 jar-obfuscator 改包名,也没被 NOBF 转走 —— 这里原样注入。
    // 入口类的 LINK 数组 + 宿主加载器就是靠这批类把载荷定义进宿主加载器的。
    const QString definerDir = QDir(moduleWorkDir).filePath(QStringLiteral("_definers"));
    if (QDir(definerDir).exists()) {
        if (!copyTree(definerDir, injectDir, error)) {
            error = error.isEmpty()
                    ? QStringLiteral("注入定义器目录失败:%1").arg(definerDir)
                    : error;
            fail(QStringLiteral("加密与合并"));
            return;
        }
        emit log(QStringLiteral("已注入定义器(明文区): %1 个")
                         .arg(definerClasses.size()));
    } else if (!definerClasses.isEmpty()) {
        error = QStringLiteral("定义器目录不见了:%1").arg(definerDir);
        fail(QStringLiteral("加密与合并"));
        return;
    }

    if (!stepFinalPack(config, userNativeJar, injectDir, keyHex,
                         // 第 5 参 = **用户主类**(AhxPacker 拿它去输入 JAR 里找类)。
                         config.fabricMod ? fabricBridge : targetClass,
                         // 第 6 参 = 桥类。**始终传**:
                         //   AhxPacker 需要靠它把 MANIFEST 的 Main-Class 指向桥类
                         //   (载荷只能由桥类的 <clinit> 安装)。
                         //   「要不要重定向父类」由 --no-retarget 单独控制 ——
                         //   之前在本参数里传空来表示"不重定向",导致 AhxPacker
                         //   整段逻辑被 bridgeInternal.isEmpty() 跳过,
                         //   主类被加密却仍出现在 MANIFEST 里 →
                         //   ClassNotFoundException: <主类>。
                         config.fabricMod ? fabricBridge : entryClass,
                         signKeyPath, error)) {
        return;
    }

    // ---- 11. 收尾 ----
    emit staged(++step, kTotalSteps, QStringLiteral("完成"));
    // 私钥用完即删:留在构建目录里就等于把“伪造签名”的能力一起留下了。
    if (!signKeyPath.isEmpty() && QFile::exists(signKeyPath)) {
        QFile::remove(signKeyPath);
        emit log(QStringLiteral("反篡改:签名私钥已销毁(想重新签名就只能重新打包)"));
    }
    m_running = false;
    emit log(QStringLiteral("总耗时 %1 ms").arg(timer.elapsed()));
    emit finished(true, QStringLiteral("加壳完成:%1").arg(config.outputJar));
}

// ---------------------------------------------------------------------------
// 步骤实现
// ---------------------------------------------------------------------------

bool PackerPipeline::stepPrepareFabricMod(const Config &config,
                                          const QString &inputJar,
                                          const QString &bridgeClass,
                                          QString &errorMessage) {
    m_fabricKeepPlain.clear();
    m_fabricFrozen.clear();
    m_fabricResourceOverrides.clear();

    // 元数据落地目录。放输出 JAR 旁边,解压完就留着 —— 改写后的
    // fabric.mod.json 要到 stepFinalPack 才被用上。
    const QString metaDir = QDir(QFileInfo(config.outputJar).absolutePath())
                                    .filePath(QStringLiteral("ahx-fabric-meta"));
    Archive::removeDirectoryRecursively(metaDir);
    if (!Archive::extract(inputJar, metaDir, &errorMessage)) {
        errorMessage = QStringLiteral("解开 JAR 读 Fabric 元数据失败:%1").arg(errorMessage);
        return false;
    }

    // ---- 1. mixins:哪些类必须明文 + 冻结改名 ----
    //
    // 第一阶段不重写 *.mixins.json(那要动 jar-obfuscator 的 ResourceTransformer),
    // 所以 mixin 类名只能冻结不改。但**明文**是硬性的:Mixin 框架自己从 JAR 里
    // 按名字读字节,不走 Class.forName,加密了它就看不到这个类。
    QDirIterator it(metaDir, { QStringLiteral("*.mixins.json") },
                    QDir::Files, QDirIterator::Subdirectories);
    int mixinConfigs = 0;
    while (it.hasNext()) {
        const QString path = it.next();
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
        const QString pkg = root.value(QStringLiteral("package")).toString();
        const QString prefix = pkg.isEmpty() ? QString() : pkg + QLatin1Char('.');
        ++mixinConfigs;

        const QStringList keys = { QStringLiteral("mixins"), QStringLiteral("client"),
                                   QStringLiteral("server") };
        for (const QString &key : keys) {
            const QJsonArray list = root.value(key).toArray();
            for (const QJsonValue &value : list) {
                // 两种写法都要认:字符串,或者带 class 字段的对象
                QString name = value.isString()
                        ? value.toString()
                        : (value.isObject()
                           ? value.toObject().value(QStringLiteral("class")).toString()
                           : QString());
                name = name.trimmed();
                if (name.isEmpty()) {
                    continue;
                }
                // ⚠️ mixins.json 的条目**一律相对 package**:子包用点号写。例如
                // package=nl.enjarai.doabarrelroll.mixin 时,
                // "roll.EntityTrackerEntryMixin" 指的是
                // nl.enjarai.doabarrelroll.mixin.roll.EntityTrackerEntryMixin。
                //
                // 这里曾经写成"含点号 ⇒ 已经是全名",于是**所有带子包的条目全被
                // 漏掉**(实测 do_a_barrel_roll:21 个只认出 3 个)。漏掉的那些类
                // 既没被钉成明文、也没进冻结改名名单 → 被改名+加密进 p.dat;
                // 而该 mod 恰好声明了 preLaunch 入口,Fabric 在预启动阶段就要加载
                // 桥类、Mixin 随即 PREPARE 全部 config 并按名字从 JAR 读字节
                // (不走 Class.forName)→ 那一刻载荷还没装(<clinit> 在类加载之后)
                // → ClassNotFoundException,整个游戏起不来。
                //
                // 只有作者写了全名这种非规范写法才需要原样使用,所以用"是否已经
                // 以包名开头"判断,而不是"有没有点号"。
                const QString full =
                        (!prefix.isEmpty() && !name.startsWith(prefix))
                        ? prefix + name
                        : name;
                m_fabricKeepPlain << full;
                m_fabricFrozen << full;
            }
        }
    }
    m_fabricKeepPlain.removeDuplicates();
    m_fabricFrozen.removeDuplicates();

    // ---- 1b. 守卫:扫出来的 mixin 类必须在 JAR 里真的存在 ----
    //
    // 这条守卫本可以省掉一整轮排查:名字算错时(见上面那段注释)打包会**正常
    // 完成**,产物却在启动时崩 —— 因为漏钉的类被改名+加密,Mixin 在 preLaunch
    // 阶段按名字读不到字节。这里当场核对,写错名字立刻失败并列出全部可疑项。
    {
        QStringList absent;
        for (const QString &name : m_fabricKeepPlain) {
            const QString rel = QString(name).replace(QLatin1Char('.'), QLatin1Char('/'));
            if (!QFileInfo::exists(QDir(metaDir).filePath(rel + QStringLiteral(".class")))) {
                absent << name;
            }
        }
        if (!absent.isEmpty()) {
            errorMessage = QStringLiteral(
                    "mixins.json 里有 %1 个 mixin 类在 JAR 中找不到,打包会产出"
                    "启动即崩的产物,已中止:\n  %2\n"
                    "(常见原因:读 mixins.json 时把相对名当成了全名)")
                                   .arg(absent.size())
                                   .arg(absent.join(QStringLiteral("\n  ")));
            return false;
        }
    }

    // ---- 2. fabric.mod.json:抹掉 entrypoints,只留指向桥类的 preLaunch ----
    const QString modJsonPath = QDir(metaDir).filePath(QStringLiteral("fabric.mod.json"));
    QFile modJsonFile(modJsonPath);
    if (!modJsonFile.exists() || !modJsonFile.open(QIODevice::ReadOnly)) {
        errorMessage = QStringLiteral("输入 JAR 里没有 fabric.mod.json,不是 Fabric MOD");
        return false;
    }
    QJsonObject mod = QJsonDocument::fromJson(modJsonFile.readAll()).object();
    modJsonFile.close();

    const QJsonObject original = mod.value(QStringLiteral("entrypoints")).toObject();
    int erased = 0;
    for (auto entry = original.begin(); entry != original.end(); ++entry) {
        erased += entry.value().toArray().size();
    }

    // 四个阶段都指向桥类:载荷由 preLaunch 装好,真实入口由 Fabric 在各自阶段
    // 回调时再拉起 —— **不能**在 preLaunch 就把 client 入口拉起来,那时游戏
    // 还没初始化(实测:voicechat 会去注册按键绑定,MinecraftClient 还是 null)。
    QJsonObject entrypoints;
    entrypoints.insert(QStringLiteral("preLaunch"), QJsonArray{ bridgeClass });
    entrypoints.insert(QStringLiteral("main"), QJsonArray{ bridgeClass });
    entrypoints.insert(QStringLiteral("client"), QJsonArray{ bridgeClass });
    entrypoints.insert(QStringLiteral("server"), QJsonArray{ bridgeClass });
    mod.insert(QStringLiteral("entrypoints"), entrypoints);

    const QString rewritten = metaDir + QStringLiteral("/fabric.mod.json.ahx");
    if (!writeFile(rewritten,
                   QString::fromUtf8(QJsonDocument(mod).toJson(QJsonDocument::Indented)),
                   errorMessage)) {
        return false;
    }
    m_fabricResourceOverrides << QStringLiteral("fabric.mod.json=") + rewritten;
    m_fabricFrozen << bridgeClass;
    m_fabricFrozen.removeDuplicates();

    emit log(QStringLiteral("Fabric 元数据: %1 个 mixins 配置,抹除 %2 项 entrypoint,"
                            "改为 preLaunch → %3")
                     .arg(mixinConfigs)
                     .arg(erased)
                     .arg(bridgeClass));
    return true;
}

bool PackerPipeline::stepInjectTimeGuard(const Config &config,
                                         const QString &jarPath,
                                         QString &errorMessage) {
    // AhxInject 依赖 ASM。两条获取路径,优先级与 AhxPacker 的做法一致:
    //   1. 磁盘上有源码 → 直接用(开发时改完立刻生效)
    //   2. 没有 → 从内嵌资源释放一份(发布版用户机器上没有 tools/ 目录)
    QString injectSrc = config.ahxInjectSrc;
    const QString workDir = QFileInfo(jarPath).absolutePath();
    if (injectSrc.isEmpty() || !QFileInfo::exists(injectSrc)) {
        const QString staged =
                QDir(workDir).filePath(QStringLiteral("AhxInject.java"));
        if (!releaseResource(QStringLiteral(":/verify/tools/AhxInject.java"),
                             staged, errorMessage)) {
            errorMessage = QStringLiteral(
                    "未找到 AhxInject.java(磁盘上没有 %1,内嵌资源也读不到:%2)")
                                   .arg(config.ahxInjectSrc, errorMessage);
            return false;
        }
        injectSrc = staged;
        emit log(QStringLiteral("AhxInject.java 从内嵌资源释放: %1").arg(staged));
    }

    if (config.asmJar.isEmpty() || !QFileInfo::exists(config.asmJar)) {
        errorMessage = QStringLiteral(
                "未找到 ASM(时间校验注入需要 asm-9.x.jar)。"
                "请把它放到程序目录下的 libs/asm-9.6.jar");
        return false;
    }

    // 输出到临时文件,成功后再替换 —— 注入失败时绝不能留下半成品的 JAR。
    const QString outTmp = jarPath + QStringLiteral(".injected");

    // 白名单前缀来自 AhxPacker 那边的判定会晚于这一步,所以这里不设 --prefix,
    // 由 AhxInject 自己的排除表挡掉 JDK / 注解 / 本项目的运行时类。
    // 用户勾选了「要隐藏的类」时**不能**据此缩小范围:那些类恰恰最该被注入。
    //
    // 注意启动方式:AhxInject 是**单文件源码**,必须把 .java 路径本身作为
    // 主参数传给 java(JDK 11+ 的单文件源码模式),不能写成 `-cp ... AhxInject`
    // —— 那样 java 会去 classpath 里找一个并不存在的 .class。
    QStringList args;
    args << QStringLiteral("-cp") << config.asmJar
         << injectSrc
         << QStringLiteral("--in") << jarPath
         << QStringLiteral("--out") << outTmp
         << QStringLiteral("--guard") << QStringLiteral("top/h3k4/TimeLimitGuard")
         << QStringLiteral("--deadline")
         << QString::number(config.verifyOptions.timeLimitEpochMs);

    // ---- 告诉注入器哪些类会被原生化 ----
    //
    // 原生化会把方法体搬进 C++ 编成机器码,我们插在方法开头的校验也跟着
    // 搬过去。于是每次调用变成"跳 JNI + 在 native 里跑校验",JIT 完全
    // 帮不上忙,节流计数器也不再是廉价的静态字段读取。
    //
    // 实测(1 亿次循环调用一个转发方法):
    //     仅原生化          : 39 s
    //     原生化 + 每方法校验: 89 s     ← 校验又吃掉 50 秒
    //
    // 而这些方法本来就已经是 native 了(逆向要先看 .so),再给每个方法塞
    // 一道校验收益很低。所以对这一批类改成"整类只插一次"。
    if (!config.hideClasses.isEmpty()) {
        args << QStringLiteral("--native-classes")
             << config.hideClasses.join(QLatin1Char(','));
    }

    QString toolError;
    if (!runTool(config.javaExe, args, workDir, toolError)) {
        errorMessage = QStringLiteral("时间校验注入失败:%1").arg(toolError);
        QFile::remove(outTmp);
        return false;
    }
    if (!QFileInfo::exists(outTmp) || QFileInfo(outTmp).size() <= 0) {
        errorMessage = QStringLiteral("时间校验注入未产出文件:%1").arg(outTmp);
        QFile::remove(outTmp);
        return false;
    }
    if (!QFile::remove(jarPath) || !QFile::rename(outTmp, jarPath)) {
        errorMessage = QStringLiteral("无法用注入结果替换原 JAR:%1").arg(jarPath);
        QFile::remove(outTmp);
        return false;
    }
    emit log(QStringLiteral("时间校验已注入每个业务类(到期/回拨检查分散到各方法开头)"));
    return true;
}

bool PackerPipeline::stepObfuscateUser(const Config &config, const QString &workDir,
                                       QString &userJar, QString &mappingFile,
                                       QString &errorMessage) {
    // jar-obfuscator 没有输出路径选项 —— 它一定把产物写在**输入 jar 旁边**
    // (`<输入名>_obf.jar` 和 `<输入名>_obf.jar.mapping.txt`)。
    // 而 mapping.txt 含原始类名,留在用户工程里会被提交、被误分发。
    // 所以先把输入复制到构建目录,再对副本动手。
    const QString stagedInput = QDir(workDir).filePath(QStringLiteral("input.jar"));
    QFile::remove(stagedInput);
    if (!QFile::copy(config.inputJar, stagedInput)) {
        errorMessage = QStringLiteral("无法复制输入 JAR 到 %1").arg(stagedInput);
        return false;
    }

    // ---- 注入时间校验(必须在混淆之前) ----
    //
    // 为什么必须在混淆前:注入要给每个方法插一条 invokestatic,指向本类里
    // 新生成的私有校验方法。混淆器后面会重映射方法名,跟着一起改就对了;
    // 反过来(先混淆再注入)的话,我们手里的类名已经和 mapping 对不上,
    // 而且混淆器可能已经删掉了未引用的合成方法 —— 插进去的调用会失效。
    if (config.injectTimeGuard && config.verifyOptions.timeLimitEpochMs > 0) {
        if (!stepInjectTimeGuard(config, stagedInput, errorMessage)) {
            return false;
        }
    }
    const QString outJar = QDir(workDir).filePath(QStringLiteral("input_obf.jar"));

    // 用户 JAR:主类**不允许任何改名**(类名、包名都不动) ——
    // Paper 的 plugin.yml.main 必须保持原始名字,用户也要求 main 不能是乱码。
    // 黑名单类在混淆器里走 identity 映射,但方法体/字段里的引用照常重映射。
    QStringList blackClass;
    if (!config.originalMainClass.trimmed().isEmpty()) {
        blackClass << config.originalMainClass.trimmed();
    }
    // Fabric:桥类与 mixin 类必须冻结改名。
    // 前者被 fabric.mod.json 用字符串引用,后者被 *.mixins.json 用字符串引用
    // —— 第一阶段不重写那两个 JSON,所以名字一动 mod 就崩。
    for (const QString &frozen : m_fabricFrozen) {
        const QString trimmed = frozen.trimmed();
        if (!trimmed.isEmpty() && !blackClass.contains(trimmed)) {
            blackClass << trimmed;
        }
    }
    // 第三方库用正则整体拉黑(否则会破坏反射/序列化等).
    //
    // com/sun/jna 是实测踩到的:JNA 的 Native 静态初始化会反射查找
    // com.sun.jna.Pointer / Native 等类。若这些类被加密进载荷,而 JNA 的
    // 静态块在载荷安装之前就跑(它注册在 bootstrap 加载器路径上),就会报
    //   UnsatisfiedLinkError: Can't obtain class com.sun.jna.Pointer
    // 对这类"自举型"库,连改名都得避免 —— 它们靠字符串/反射找自己。
    const QStringList blackRegex = {
        QStringLiteral("java/.*"),  QStringLiteral("javax/.*"),
        QStringLiteral("org/bukkit/.*"), QStringLiteral("io/papermc/.*"),
        QStringLiteral("org/apache/.*"), QStringLiteral("com/google/.*"),
        QStringLiteral("com/sun/jna/.*"),
        QStringLiteral("kotlin/.*"), QStringLiteral(".*/shaded/.*"),
    };

    const QString cfgPath = QDir(workDir).filePath(QStringLiteral("user-obf.yaml"));
    // 占住一个解密器类名,留给下面 stepObfuscateModule 避开
    m_userDecryptClass = pickDecryptClassName(QStringList());

    // ---- 字符串解密密钥 ----
    //
    // 生成真实 AES_KEY(16 字符),由**我们**通过 stringAesKey 传给混淆器 ——
    // 混淆器自己随机的话我们拿不到,就没法把「载荷态」算出来塞进验证模块。
    m_stringAesKey.clear();
    m_stringPayloadKey.clear();
    if (config.enableEncryptString) {
        static const char kKeyAlphabet[] =
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
        constexpr int kAlphabetSize = sizeof(kKeyAlphabet) - 1;
        for (int i = 0; i < 16; ++i) {
            m_stringAesKey += QLatin1Char(
                    kKeyAlphabet[QRandomGenerator::global()->bounded(kAlphabetSize)]);
        }
        // 反推「载荷态」:验证模块拿到它之后用 AhxRuntime.stringKey() 还原出
        // 真实密钥。Java 侧(解密器)只会调 stringKey(),看不到算法也看不到密钥。
        m_stringPayloadKey = deriveStringPayloadKey(m_stringAesKey);
        emit log(QStringLiteral("字符串解密密钥已生成,载荷态 %1 项将随验证模块进原生库")
                         .arg(m_stringPayloadKey.size()));
    }

    if (!writeFile(cfgPath,
                   buildObfuscatorConfig(config, blackClass, blackRegex, m_userDecryptClass,
                                         ObfPhase::PreNobf /* 第一阶段:NOBF 之前,字符串必须在这里就加密 */),
                   errorMessage)) {
        return false;
    }
    emit log(QStringLiteral("主类已拉黑不改名: %1").arg(config.originalMainClass));
    emit log(QStringLiteral("字符串解密器类: %1").arg(m_userDecryptClass));
    // 把实际使用的混淆器路径写出来:磁盘上可能同时存在多份(便携下载到
    // libs/ 的那份、开发机上仓库 target/ 里那份),混淆行为不一致时
    // 第一件事就是确认"到底跑了哪个",没有这行日志只能猜。
    emit log(QStringLiteral("混淆器: %1").arg(config.obfuscatorJar));

    {
        QStringList args;
        const QString extraCp = extraClasspathArg(config);
        if (!extraCp.isEmpty()) {
            args << extraCp;
        }
        args << QStringLiteral("-jar") << config.obfuscatorJar
             << QStringLiteral("--jar") << stagedInput
             << QStringLiteral("--config") << cfgPath;
        if (!runTool(config.javaExe, args, workDir, errorMessage)) {
            return false;
        }
    }

    if (!QFileInfo::exists(outJar)) {
        errorMessage = QStringLiteral("混淆器未产出 %1").arg(outJar);
        return false;
    }
    userJar = outJar;
    mappingFile = outJar + QStringLiteral(".mapping.txt");
    if (!QFileInfo::exists(mappingFile)) {
        errorMessage = QStringLiteral("未找到改名映射表 %1").arg(mappingFile);
        return false;
    }
    emit log(QStringLiteral("用户 JAR 已混淆: %1").arg(userJar));
    emit log(QStringLiteral("改名映射表: %1").arg(mappingFile));
    return true;
}

bool PackerPipeline::stepResolveTarget(const QString &mappingFile,
                                       const QString &originalMain,
                                       QString &targetClass,
                                       QString &errorMessage) {
    Q_UNUSED(originalMain);

    QFile file(mappingFile);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        errorMessage = QStringLiteral("无法读取映射表 %1").arg(mappingFile);
        return false;
    }
    const QString text = QString::fromUtf8(file.readAll());
    file.close();

    // 映射表里类名形如:  top.h3k4.unpassMain -> iillillLLL.llliiilLll.liiLillLiili
    // 主类是唯一同时出现在 MANIFEST.Main-Class / plugin.yml.main 里的那个,
    // 这里改用更可靠的判据:取「被 plugin.yml 或 MANIFEST 指向」的原始主类,
    // 由调用方通过 originalMain 传入;若为空则退化为取映射里第一个类。
    static const QRegularExpression re(QStringLiteral("^([\\w.$]+)\\s*->\\s*([\\w.$]+)\\s*$"));

    QStringList pairs;
    for (const QString &rawLine : text.split(QLatin1Char('\n'))) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
            continue;
        }
        const QRegularExpressionMatch match = re.match(line);
        if (!match.hasMatch()) {
            continue;
        }
        const QString from = match.captured(1);
        const QString to = match.captured(2);
        if (!originalMain.isEmpty() && from == originalMain) {
            targetClass = to;
            return true;
        }
        pairs << from + QStringLiteral("=") + to;
    }

    if (!originalMain.isEmpty()) {
        // 主类被拉黑不改名(或整个类名混淆被关掉)时,identity 映射不会被写进
        // mapping.txt(MappingWriter 跳过 from==to 的条目)。
        // 这两种情况下主类在产物里都仍是原名。
        emit log(QStringLiteral("主类 %1 未在映射表里,按原名继续").arg(originalMain));
        targetClass = originalMain;
        return true;
    }
    if (pairs.isEmpty()) {
        errorMessage = QStringLiteral("映射表里没有类名映射");
        return false;
    }
    errorMessage = QStringLiteral("原始主类 %1 不在映射表里(可能被拉黑改名了)")
                           .arg(originalMain);
    return false;
}

bool PackerPipeline::stepGenerateSignKey(const Config &config, const QString &buildDir,
                                        QString &pubKeyHex, QString &errorMessage) {
    // AhxSign 与 AhxPacker 一样是“单文件源码启动”,发布版从内嵌资源释放一份 ——
    // 用户机器上没有 AntiHackerXVerify/tools/ 这个目录。
    const QString signerSrc = QDir(buildDir).filePath(QStringLiteral("AhxSign.java"));
    if (!releaseResource(QStringLiteral(":/verify/tools/AhxSign.java"), signerSrc,
                         errorMessage)) {
        return false;
    }
    QStringList args;
    args << signerSrc << QStringLiteral("keygen") << buildDir;
    if (!runTool(config.javaExe, args, buildDir, errorMessage)) {
        errorMessage = QStringLiteral("生成签名密钥失败:%1").arg(errorMessage);
        return false;
    }
    const QString pubPath = QDir(buildDir).filePath(QStringLiteral("ahx-sign.pub"));
    QFile pub(pubPath);
    if (!pub.open(QIODevice::ReadOnly | QIODevice::Text)) {
        errorMessage = QStringLiteral("找不到签名公钥 %1").arg(pubPath);
        return false;
    }
    pubKeyHex = QString::fromLatin1(pub.readAll()).trimmed();
    pub.close();
    if (pubKeyHex.isEmpty()) {
        errorMessage = QStringLiteral("签名公钥为空:%1").arg(pubPath);
        return false;
    }
    return true;
}

bool PackerPipeline::stepPrepareModule(const Config &config,
                                       const QString &targetClass,
                                       const QStringList &payloadPackages,
                                       const QString &tamperPubKeyHex,
                                       QString &workDir,
                                       QString &keyHex,
                                       QStringList &definerClasses,
                                       QString &errorMessage) {
    VerifyModule::Options options = config.verifyOptions;
    options.tamperPubKeyHex = tamperPubKeyHex;
    // 字符串解密密钥的载荷态:存进 AhxRuntime.STRING_PAYLOAD_KEY。
    // 空表示不做下沉(老行为,密钥以 ldc 形式留在解密器里)。
    options.stringPayloadKey = m_stringPayloadKey;
    const VerifyModule::Result result =
            VerifyModule::prepare(config.inputJar, targetClass, options, payloadPackages);
    if (!result.ok) {
        errorMessage = result.errorMessage;
        return false;
    }
    workDir = result.workDir;
    keyHex = result.keyHex;
    definerClasses = result.definerClasses;
    emit log(QStringLiteral("验证模块工作目录: %1").arg(workDir));
    emit log(QStringLiteral("入口类: %1").arg(result.bootstrapClassName));
    emit log(QStringLiteral("定义器: %1 × %2 个包")
                     .arg(result.linkName).arg(definerClasses.size()));
    return true;
}

/**
 * 生成 Fabric 入口接口的**编译期存根**,只用于编译桥类,**绝不进产物**。
 *
 * 桥类要实现 PreLaunchEntrypoint / ModInitializer / ClientModInitializer /
 * DedicatedServerModInitializer 四个接口,而它们来自 fabric-loader 与 fabric-api
 * —— **都不在 mod 自己的 JAR 里**(运行时由别的 mod 提供)。只给 mod JAR 的话
 * javac 直接报「程序包 net.fabricmc.api 不存在」,实测踩到。
 *
 * 为什么存根够用:编译只需要「名字 + 方法签名」对得上。桥类的字节码里只**记录**
 * 接口的名字,不拷贝任何实现;运行期 Fabric 拿它自己的真实接口做 instanceof,
 * 名字一致就成立。这四个接口都是**单方法空接口**(已用 fabric-loader 0.19.5
 * javap 核对),所以十几行就够 —— 用户不必再为 Fabric 单独准备「平台 API」依赖。
 *
 * ⚠️ Paper 那条路不能用同样办法:JavaPlugin 的方法多、且涉及泛型与继承,
 * 存根维护成本高,依旧要求用户给真实的 paper-api。
 *
 * ⚠️ 调用者必须在**收集模块源文件之后**再调本函数:存根源码写在 moduleDir 里,
 * 若先写就会被 collectBySuffix 当成模块源码编进 `_classes` → 产物里出现
 * net/fabricmc/api/ModInitializer,那会让 Fabric 直接崩。
 */
bool PackerPipeline::prepareFabricStubs(const Config &config,
                                        const QString &moduleDir,
                                        QString &classesDir,
                                        QString &errorMessage) {
    const QString srcDir = QDir(moduleDir).filePath(QStringLiteral("fabric-stubs-src"));
    classesDir = QDir(moduleDir).filePath(QStringLiteral("fabric-stubs"));

    struct Stub {
        const char *rel;
        const char *code;
    };
    static const Stub kStubs[] = {
        {"net/fabricmc/api/ModInitializer.java",
         "package net.fabricmc.api;\n"
         "// AntiHackerX 打包期存根 —— 仅供编译桥类,不进产物。\n"
         "public interface ModInitializer {\n"
         "    void onInitialize();\n"
         "}\n"},
        {"net/fabricmc/api/ClientModInitializer.java",
         "package net.fabricmc.api;\n"
         "// AntiHackerX 打包期存根 —— 仅供编译桥类,不进产物。\n"
         "public interface ClientModInitializer {\n"
         "    void onInitializeClient();\n"
         "}\n"},
        {"net/fabricmc/api/DedicatedServerModInitializer.java",
         "package net.fabricmc.api;\n"
         "// AntiHackerX 打包期存根 —— 仅供编译桥类,不进产物。\n"
         "public interface DedicatedServerModInitializer {\n"
         "    void onInitializeServer();\n"
         "}\n"},
        {"net/fabricmc/loader/api/entrypoint/PreLaunchEntrypoint.java",
         "package net.fabricmc.loader.api.entrypoint;\n"
         "// AntiHackerX 打包期存根 —— 仅供编译桥类,不进产物。\n"
         "public interface PreLaunchEntrypoint {\n"
         "    void onPreLaunch();\n"
         "}\n"},
    };

    Archive::removeDirectoryRecursively(srcDir);
    Archive::removeDirectoryRecursively(classesDir);
    if (!QDir().mkpath(srcDir) || !QDir().mkpath(classesDir)) {
        errorMessage = QStringLiteral("无法创建 Fabric 存根目录:%1").arg(srcDir);
        return false;
    }

    QStringList sources;
    for (const Stub &stub : kStubs) {
        const QString path = QDir(srcDir).filePath(QString::fromLatin1(stub.rel));
        // writeFile **不会**建父目录,而存根路径是嵌套的
        // (net/fabricmc/api/...):不建就直接报"无法写入"。踩过一次。
        if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
            errorMessage = QStringLiteral("无法创建 Fabric 存根子目录:%1")
                                   .arg(QFileInfo(path).absolutePath());
            return false;
        }
        if (!writeFile(path, QString::fromLatin1(stub.code), errorMessage)) {
            return false;
        }
        sources << path;
    }

    QStringList args;
    args << QStringLiteral("--release") << QStringLiteral("8")
         << QStringLiteral("-proc:none")
         << QStringLiteral("-encoding") << QStringLiteral("UTF-8")
         << QStringLiteral("-d") << classesDir
         << sources;
    if (!runTool(config.javacExe, args, srcDir, errorMessage)) {
        errorMessage = QStringLiteral("编译 Fabric 入口存根失败:%1").arg(errorMessage);
        return false;
    }
    return true;
}

bool PackerPipeline::stepCompileModule(const Config &config,
                                       const QString &moduleDir,
                                       const QString &targetClass,
                                       const QStringList &definerClasses,
                                       QString &moduleJar,
                                       QString &errorMessage) {
    Q_UNUSED(targetClass);

    const QString classesDir = QDir(moduleDir).filePath(QStringLiteral("_classes"));
    if (!QDir().mkpath(classesDir)) {
        errorMessage = QStringLiteral("无法创建 %1").arg(classesDir);
        return false;
    }

    // 一次递归就够:moduleDir/java/**/*.java 和 moduleDir/*.java
    // (默认包路由下入口就落在 moduleDir 根上)都在里面。
    // 之前分两次收集再相加,而第二次本来就包含第一次的结果 —— 每个源文件都传了两遍。
    QStringList sources = collectBySuffix(moduleDir, { QStringLiteral(".java") });
    sources.removeDuplicates();
    if (sources.isEmpty()) {
        errorMessage = QStringLiteral("%1 下没有找到任何 .java 源文件").arg(moduleDir);
        return false;
    }

    QStringList args;
    args << QStringLiteral("--release") << QStringLiteral("8")
         << QStringLiteral("-proc:none")     // 关键:否则会读到插件自带的注解处理器并报错
         << QStringLiteral("-encoding") << QStringLiteral("UTF-8")
         << QStringLiteral("-d") << classesDir;

    // 类路径 = 插件 JAR + 用户给的服务端/API 依赖。
    // Paper 入口要 import org.bukkit.plugin.java.JavaPlugin,而它是 provided 依赖,
    // 插件 JAR 里没有 —— 只给插件 JAR 的话这一步必然编不过。
    QStringList cp;
    cp << QFileInfo(config.inputJar).absoluteFilePath();
    cp << expandJars(config.extraClassPath);
    // Fabric 的四个入口接口也不在 mod JAR 里(fabric-loader / fabric-api 提供),
    // 所以这里补一份**编译期存根**。放在最后:用户若给了真实的 fabric-api,
    // 优先用真货。
    //
    // ⚠️ 存根必须在上面 collectBySuffix **之后**生成 —— 否则会被当模块源码编进
    // `_classes`,产物里就会出现 net/fabricmc/api/ModInitializer,直接崩。
    QString fabricStubClasses;
    if (config.fabricMod
        && !prepareFabricStubs(config, moduleDir, fabricStubClasses, errorMessage)) {
        return false;
    }
    if (!fabricStubClasses.isEmpty()) {
        cp << fabricStubClasses;
    }
    args << QStringLiteral("-cp") << cp.join(QDir::listSeparator());
    args << sources;

    if (!runTool(config.javacExe, args, moduleDir, errorMessage)) {
        return false;
    }

    // 定义器必须彻底绕开混淆器与 NOBF:jar-obfuscator 会重命名**包名**
    // (类名黑名单挡得住类名,挡不住包路径),而入口类里的 LINK 数组记的是
    // 打包时的原名 —— 一旦包名被改,运行时 Class.forName 就找不到定义器,
    // 进而每个载荷包都「没有定义器」,解密出来的类一个都定义不进去。
    // 所以在这里把它们从 _classes 里摘出来单独存(run() 最后注入明文区)。
    if (!definerClasses.isEmpty()) {
        const QString definerDir = QDir(moduleDir).filePath(QStringLiteral("_definers"));
        if (!QDir().mkpath(definerDir)) {
            errorMessage = QStringLiteral("无法创建定义器目录:%1").arg(definerDir);
            return false;
        }
        int moved = 0;
        for (const QString &fqn : definerClasses) {
            if (fqn.trimmed().isEmpty()) {
                continue;
            }
            const QString internal = QString(fqn).replace(QLatin1Char('.'),
                                                          QLatin1Char('/'));
            const QString src = QDir(classesDir).filePath(internal + QStringLiteral(".class"));
            if (!QFileInfo::exists(src)) {
                continue;
            }
            const QString dst = QDir(definerDir).filePath(internal + QStringLiteral(".class"));
            QDir().mkpath(QFileInfo(dst).absolutePath());
            // rename 优先(同盘瞬时);跨盘时退化成 copy+remove ——
            // 必须确保 _classes 里不再留下副本,否则混淆器照样能看到它。
            if (QFile::rename(src, dst)) {
                ++moved;
            } else if (QFile::copy(src, dst) && QFile::remove(src)) {
                ++moved;
            } else {
                errorMessage = QStringLiteral("无法隔离定义器 %1(源 %2)").arg(fqn, src);
                return false;
            }
        }
        emit log(QStringLiteral("定义器已隔离出混淆流程: %1 / %2")
                         .arg(moved).arg(definerClasses.size()));
    }

    moduleJar = QDir(moduleDir).filePath(QStringLiteral("module.jar"));
    if (!runTool(config.jarExe,
                 QStringList() << QStringLiteral("cf") << moduleJar
                               << QStringLiteral("-C") << classesDir << QStringLiteral("."),
                 moduleDir, errorMessage)) {
        return false;
    }
    emit log(QStringLiteral("验证模块已编译: %1").arg(moduleJar));
    return true;
}

bool PackerPipeline::stepObfuscateModule(const Config &config,
                                         const QString &moduleJar,
                                         const QString &entryClass,
                                         const QStringList &keepNames,
                                         QString &obfJar,
                                         QString &errorMessage) {
    const QString dir = QFileInfo(moduleJar).absolutePath();
    const QString cfgPath = QDir(dir).filePath(QStringLiteral("module-obf.yaml"));

    // 入口类必须保名 —— plugin.yml / MANIFEST 要按这个名字引用它。
    // 其余类名、方法名拉到最满。
    QStringList blackList;
    QString entryInternal = entryClass;
    entryInternal.replace(QLatin1Char('.'), QLatin1Char('/'));
    blackList << entryInternal;

    // 定义器也必须保名 —— 运行时是按「包名 + 固定简单名」去 Class.forName 找它的,
    // 被改名后就找不到了。
    for (const QString &name : keepNames) {
        QString internal = name;
        internal.replace(QLatin1Char('.'), QLatin1Char('/'));
        if (!blackList.contains(internal)) {
            blackList << internal;
        }
    }
    // 必须避开用户 JAR 已占用的解密器名:两个 JAR 各生成一份同名类的话,
    // 父优先加载会让用户类的解密调用落在模块那份上,密钥不同 -> 解出 null。
    const QString moduleDecryptClass = pickDecryptClassName({ m_userDecryptClass });
    emit log(QStringLiteral("字符串解密器类: %1").arg(moduleDecryptClass));
    if (!writeFile(cfgPath,
                   buildObfuscatorConfig(config, blackList, QStringList(), moduleDecryptClass,
                                         ObfPhase::Full /* 验证模块:全开 */),
                   errorMessage)) {
        return false;
    }

    {
        QStringList args;
        const QString extraCp = extraClasspathArg(config);
        if (!extraCp.isEmpty()) {
            args << extraCp;
        }
        args << QStringLiteral("-jar") << config.obfuscatorJar
             << QStringLiteral("--jar") << moduleJar
             << QStringLiteral("--config") << cfgPath;
        if (!runTool(config.javaExe, args, dir, errorMessage)) {
            return false;
        }
    }

    obfJar = dir + QStringLiteral("/") + QFileInfo(moduleJar).completeBaseName() + QStringLiteral("_obf.jar");
    if (!QFileInfo::exists(obfJar)) {
        errorMessage = QStringLiteral("验证模块混淆未产出 %1").arg(obfJar);
        return false;
    }
    emit log(QStringLiteral("验证模块已混淆: %1").arg(obfJar));
    return true;
}

bool PackerPipeline::stepNativeConvert(const Config &config,
                                       const QString &inputJar,
                                       const QString &outDir,
                                       const QString &nativeDirName,
                                       const QString &loaderName,
                                       const QString &hiddenName,
                                       const QString &whiteList,
                                       const QString &libsDir,
                                       const QStringList &blackList,
                                       QString &cppDir,
                                       QString &nativeJar,
                                       QString &errorMessage) {
    QDir().mkpath(outDir);

    QStringList args;
    args << QStringLiteral("-jar") << config.nobfJar
         << inputJar << outDir;
    // native 目录名 / 加载器类名 / 隐藏类名前缀统统随机,不许 NOBF 自己挑。
    // 理由:加载器与合成隐藏类会被原生库 DefineClass 进 bootstrap 加载器
    // (JVM 全局名字空间),两份加壳插件用同一套名字就是
    //   LinkageError: loader 'bootstrap' attempted duplicate class definition
    // 而 NOBF 默认取「输入 JAR 里第一个没用过的 nativeN」—— 两次转换的输入各自
    // 都不含 nativeN,于是都会挑 native0,必撞。
    args << QStringLiteral("--custom-lib-dir") << nativeDirName;
    args << QStringLiteral("--loader-name") << loaderName;
    args << QStringLiteral("--hidden-name") << hiddenName;
    args << QStringLiteral("-p") << QStringLiteral("hotspot");
    if (!whiteList.isEmpty()) {
        args << QStringLiteral("-w") << whiteList;
    }
    // -l 只接受目录。它决定 NOBF 算栈帧时能不能解析类层次 ——
    // 转 Bukkit 插件类(继承 JavaPlugin 之类)时需要服务端 API。
    if (!libsDir.isEmpty() && QDir(libsDir).exists()
        && !QDir(libsDir).entryList(QDir::Files).isEmpty()) {
        args << QStringLiteral("-l") << libsDir;
    }
    // 黑名单。定义器只有一行静态初始化,没有任何值得原生化的东西,
    // 转过去只会白增体积还多一层出错机会。
    if (!blackList.isEmpty()) {
        const QString blPath = QDir(outDir).filePath(QStringLiteral("nobf-blacklist.txt"));
        if (!writeFile(blPath, blackList.join(QLatin1Char('\n')) + QLatin1Char('\n'),
                       errorMessage)) {
            return false;
        }
        args << QStringLiteral("-b") << blPath;
    }

    if (!runTool(config.javaExe, args, QFileInfo(inputJar).absolutePath(), errorMessage)) {
        return false;
    }

    cppDir = QDir(outDir).filePath(QStringLiteral("cpp"));
    if (!QDir(cppDir).exists()) {
        errorMessage = QStringLiteral("未生成 C++ 目录 %1").arg(cppDir);
        return false;
    }
    nativeJar = QDir(outDir).filePath(QFileInfo(inputJar).fileName());
    if (!QFileInfo::exists(nativeJar)) {
        errorMessage = QStringLiteral("未找到 NOBF 输出的 JAR %1").arg(nativeJar);
        return false;
    }
    emit log(QStringLiteral("C++ 源码(%1): %2").arg(nativeDirName, cppDir));
    return true;
}

// ---------------------------------------------------------------------------
// NOBF 生成的 C++ 优化
// ---------------------------------------------------------------------------

namespace {

/** 从 {@code __ngen_native_<name>_<idx>} 里取出方法名部分 —— 只做粗略校验,不追求完备。 */
bool isNativeFuncName(const QString &s) {
    return s.startsWith(QStringLiteral("__ngen_native_"));
}

/**
 * 统计一段文本里某个标识符出现了几次(按单词边界算)。
 *
 * <p>用来判断 {@code refs} 到底有没有被真正使用 —— 只有"声明了但一次都
 * 没用"时才可以安全删掉它的声明。</p>
 */
int countWord(const QString &haystack, const QString &word) {
    int n = 0;
    int pos = 0;
    while (true) {
        pos = haystack.indexOf(word, pos);
        if (pos < 0) {
            return n;
        }
        const bool leftOk = pos == 0 || (!haystack.at(pos - 1).isLetterOrNumber()
                && haystack.at(pos - 1) != QLatin1Char('_'));
        const int after = pos + word.size();
        const bool rightOk = after >= haystack.size()
                || (!haystack.at(after).isLetterOrNumber()
                    && haystack.at(after) != QLatin1Char('_'));
        if (leftOk && rightOk) {
            ++n;
        }
        pos = after;
    }
}

/**
 * 给直调构造实参表,必要时加显式类型转换。
 *
 * <p>为什么需要:NOBF 的栈槽是 {@code jvalue} 联合体,引用类型取出来是
 * {@code cstack0.l}(静态类型 {@code jobject})。而目标方法的形参可能是
 * {@code jarray} / {@code jstring} / {@code jclass} 等 —— C++ 不会隐式
 * 转换 {@code jobject} 到这些,直接传会报 no matching function。</p>
 *
 * <p>这里只处理"引用类型形参 + 实参是 jvalue 的 .l 成员"这一种情况;
 * 其它组合原样透传(整数类型本来就兼容)。</p>
 */
QString castArgs(const QString &args, const QStringList &types) {
    if (args.isEmpty()) {
        return QString();
    }
    const QStringList actuals = args.split(QLatin1Char(','));
    QStringList out;
    for (int i = 0; i < actuals.size(); ++i) {
        const QString a = actuals.at(i).trimmed();
        if (i < types.size()) {
            const QString t = types.at(i);
            // 形参是"某种 jobject 子类型"(jarray/jstring/jclass/jthrowable…)
            // 而实参是 cstackN.l / clocalN.l —— 加一次 C 风格转换。
            const bool refType = t.startsWith(QStringLiteral("j"))
                    && t != QStringLiteral("jint") && t != QStringLiteral("jlong")
                    && t != QStringLiteral("jboolean") && t != QStringLiteral("jbyte")
                    && t != QStringLiteral("jchar") && t != QStringLiteral("jshort")
                    && t != QStringLiteral("jfloat") && t != QStringLiteral("jdouble");
            const bool refActual = a.endsWith(QStringLiteral(".l"));
            if (refType && refActual && t != QStringLiteral("jobject")) {
                out << QStringLiteral("(") + t + QStringLiteral(") ") + a;
                continue;
            }
        }
        out << a;
    }
    return QStringLiteral(", ") + out.join(QStringLiteral(", "));
}

} // namespace

bool PackerPipeline::stepOptimizeNativeCpp(const Config &config,
                                           const QString &cppDir,
                                           QString &errorMessage) {
    // 每一步都是"能改就改,改不了就跳过" —— 绝不能让打包失败。
    // 理由:这些改写依赖 NOBF 生成代码的具体形态,上游一改版就可能失配。
    // 失配时最坏的情况是"性能没优化",而不是"打不出包"。
    Q_UNUSED(config)
    errorMessage.clear();

    const QDir root(cppDir);
    const QStringList files = collectBySuffix(cppDir, { QStringLiteral(".cpp") });
    if (files.isEmpty()) {
        return true;
    }

    int patchedFiles = 0;
    int directCalls = 0;
    int droppedRefs = 0;

    for (const QString &path : files) {
        // 只处理 NOBF 生成的那批(output/ 下的),跳过它自带的运行时
        // (native_jvm.cpp / string_pool.cpp 等),那些是手写的框架代码。
        const QString rel = root.relativeFilePath(path);
        if (!rel.startsWith(QStringLiteral("output/"))) {
            continue;
        }

        QFile file(path);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            continue;
        }
        QString src = QString::fromUtf8(file.readAll());
        file.close();
        const QString original = src;
        const int directCallsBefore = directCalls;   // 本文件是否产生了直调

        // ---- 1. 收集本文件里所有原生方法的名字 ----
        //
        // 形如 `jint JNICALL __ngen_native_add_1(JNIEnv *env, jclass clazz, ...)`
        // 我们需要"方法名 -> 函数名"的映射,才能把 JNI 反射调用换成直接调用。
        //
        // 同时记下每个函数的**完整签名**,用于在文件头补一份前置声明 ——
        // 同类的私有方法经常"调用在定义之前",直接调会报
        // "use of undeclared identifier"(实测踩过)。
        QHash<QString, QString> byPlainName;   // "add" -> "__ngen_native_add_1"
        QStringList fwdDecls;
                // 每个函数的形参类型表: 用于给实参加显式 cast。
                // 原因: jvalue 的 .l 成员静态类型是 jobject,而形参可能是
                // jarray / jstring 等 —— 直接用会 "no matching function"。
                QHash<QString, QStringList> paramTypes;
                {
                    // 返回类型必须"从行首开始、可以带命名空间/指针",不能跨行贪婪匹配
                    // —— 之前用 (\w[\w:*&\s]*) 会吞掉上一行末尾的字符,生成出
                    // `V` / `J` 这种残缺声明(实测踩过)。
                    const QRegularExpression re(
                            QStringLiteral("^[ \\t]*([\\w:]+(?:\\s*[*&])?)\\s+JNICALL\\s+"
                                           "(__ngen_native_\\w+?)_(\\d+)\\s*\\(([^)]*)\\)"),
                            QRegularExpression::MultilineOption);
                    auto it = re.globalMatch(src);
                    while (it.hasNext()) {
                        const auto m = it.next();
                        QString plain = m.captured(2);
                        plain.remove(QStringLiteral("__ngen_native_"));
                        const QString func = m.captured(2) + QLatin1Char('_') + m.captured(3);
                        byPlainName.insert(plain, func);
                        // 前置声明:返回类型 + JNICALL + 函数名 + 参数表
                        QString retType = m.captured(1).trimmed();
                        fwdDecls << QStringLiteral("%1 JNICALL %2(%3);")
                                        .arg(retType, func, m.captured(4));

                        // 形参类型:跳过前两个(JNIEnv*, jclass*),只留业务参数。
                        QStringList types;
                        const QStringList parts = m.captured(4).split(QLatin1Char(','));
                        for (int i = 2; i < parts.size(); ++i) {
                            QString p = parts.at(i).trimmed();
                            // 去掉参数名,只留类型
                            const int sp = p.lastIndexOf(QLatin1Char(' '));
                            if (sp > 0) {
                                p = p.left(sp).trimmed();
                            }
                            types << p;
                        }
                        paramTypes.insert(func, types);
                    }
                }
                if (byPlainName.isEmpty()) {
                    continue;
                }

        // ---- 2. 跨方法直调 ----
        //
        // ⚠ 当前版本**先不启用**。原因:NOBF 生成的赋值形态比预想的复杂
        // 得多,已实测踩到的坑:
        //   · cstack0.i = (jint) cstack0.i = env->CallStatic...(连续赋值)
        //   · cstack0.i = clazz = env->CallStaticObjectMethod(...)(链式 + 类型不同)
        //   · 调用在定义之前(需要补前置声明)
        //   · jvalue.l 是 jobject,而形参可能是 jarray(需要 cast)
        // 逐条补丁能过,但组合起来仍有把产物改崩的风险,而收益(约 40%)
        // 远不如下面那条 refs 优化(约 70%)。
        //
        // 保留这段代码是为了后续继续做 —— 结构是对的,只是判据还不够稳。
        // 打开方式:把下面的常量改成 true。
        const bool kEnableDirectCall = false;
        if (kEnableDirectCall) {
            const QRegularExpression callRe(
                    QStringLiteral(
                            "// INVOKESTATIC [\\w/$]+\\.(\\w+)[^;]*; Stack: \\d+\\n"
                            "(.*?)"
                            "env->CallStatic(\\w+?)\\(\\s*\\(cclasses\\[(\\d+)\\]\\)"
                            ",\\s*\\(cmethods\\[(\\d+)\\]\\)"
                            "(?:,\\s*([^;]*?))?;"));
            auto it = callRe.globalMatch(src);
            while (it.hasNext()) {
                const auto m = it.next();
                const QString methodName = m.captured(1);
                if (!byPlainName.contains(methodName)) {
                    continue;   // 目标不在本文件 —— 保持原样
                }
                const QString funcName = byPlainName.value(methodName);
                const QString ret = m.captured(3);      // IntMethod / VoidMethod / ObjectMethod ...
                QString args = m.captured(6).trimmed();
                // 正则里 `(?:,\s*([^;]*?))?;` 会把右括号一起吃进捕获组,
                // 这里把尾部多余的 ')' 去掉 —— 否则拼出来的直调会多一个括号。
                while (args.endsWith(QLatin1Char(')'))) {
                    args.chop(1);
                    args = args.trimmed();
                }
                const int stackIdx = m.captured(4).toInt();

                // 只处理"静态调用 + 简单值类型"。Object/Void 也能做,但需要
                // 额外处理局部引用(refs.insert),风险大收益小 —— 跳过。
                //
                // 注意 JNI 函数名是 CallStatic<Type>Method,所以捕获到的是
                // "IntMethod" 这种,不是 "Int"。这里统一去掉结尾的 Method。
                QString retType = ret;
                if (retType.endsWith(QStringLiteral("Method"))) {
                    retType.chop(6);
                }
                if (retType != QStringLiteral("Int") && retType != QStringLiteral("Long")
                        && retType != QStringLiteral("Boolean")
                        && retType != QStringLiteral("Byte")
                        && retType != QStringLiteral("Char")
                        && retType != QStringLiteral("Short")
                        && retType != QStringLiteral("Float")
                        && retType != QStringLiteral("Double")) {
                    continue;
                }
                // 有参数时它的形态是 cstackA.x, cstackB.y —— 直接透传即可。
                //
                // 返回值的落点:整段匹配文本的**最后**是
                //     <target> = env->CallStaticIntMethod(...);
                // 所以从匹配文本末尾往前取 `xxx = ` 最可靠 —— 不依赖任何
                // 位置偏移,也不会被中间的其它 `=` 干扰。
                QString target;
                {
                    const QString whole = m.captured(0);
                    const int callPos = whole.lastIndexOf(QStringLiteral("env->CallStatic"));
                    if (callPos > 0) {
                        const QString headRaw = whole.left(callPos);
                        // 只看**最后一行** —— 前面整段 JNI 类查找里也有 `=`,
                        // 混进来会把目标认错。
                        const int nl = headRaw.lastIndexOf(QLatin1Char('\n'));
                        const QString head = nl >= 0 ? headRaw.mid(nl + 1) : headRaw;
                        // 取这一行里第**一个** `=`(连续赋值时目标在最左边)。
                        const int eq = head.indexOf(QLatin1Char('='));
                        if (eq > 0) {
                            // ⚠ 先确认这个 `=` 不是 `==`(比较)的一部分,
                            // 也不是 `<=` / `>=` / `!=`。
                            const QChar prev = eq > 0 ? head.at(eq - 1) : QChar();
                            const QChar next = eq + 1 < head.size() ? head.at(eq + 1)
                                                                   : QChar();
                            if (prev != QLatin1Char('<') && prev != QLatin1Char('>')
                                    && prev != QLatin1Char('!') && prev != QLatin1Char('=')
                                    && next != QLatin1Char('=')) {
                                // 取 `=` 左边那个 token(允许 a.b 形式)
                                QString left = head.left(eq).trimmed();
                                const int sp = left.lastIndexOf(QRegularExpression(
                                        QStringLiteral("[^\\w.$]")));
                                if (sp >= 0) {
                                    left = left.mid(sp + 1);
                                }
                                // ⚠ 必须挡住 `(jint) cstack0.i = ...` 这种形态:
                                // 切分后 left 会是 "cstack0.i",看着合法,但原位置
                                // 带强制转换 —— 直接赋给它会生成非法的
                                // "(jint) cstack0.i = ..."(实测踩过)。
                                //
                                // 判据:left 之后必须**紧跟**等号(只允许中间有空格)。
                                // 这一步天然排除了 `(jint) cstack0.i` —— 那里的
                                // left 后面是 ")" 而不是 "="。
                                const int leftStart = head.left(eq).lastIndexOf(left);
                                const int leftEnd = leftStart + left.size();
                                bool tight = leftStart >= 0;
                                if (tight) {
                                    int p = leftEnd;
                                    while (p < eq && head.at(p).isSpace()) {
                                        ++p;
                                    }
                                    tight = (p == eq);
                                }
                                const QRegularExpression ok(
                                        QStringLiteral("^[A-Za-z_]\\w*(?:\\.\\w+)*$"));
                                if (tight && ok.match(left).hasMatch()) {
                                    // ⚠ 链式赋值必须整条跳过。
                                    // NOBF 会生成
                                    //     cstack0.i = clazz = env->CallStaticObjectMethod(...)
                                    // 即"一个返回值同时赋给两个类型不同的变量"。
                                    // 我们的直调只能替换其中一个落点,另一处会被丢掉
                                    // (或者生成非法代码)。这种位置直接不改 —— 走原
                                    // 的 JNI 路径,安全第一。
                                    const QString afterEq = head.mid(eq + 1).trimmed();
                                    const bool chained =
                                            !afterEq.isEmpty()
                                            && afterEq.indexOf(QLatin1Char('=')) >= 0;
                                    if (!chained) {
                                        target = left;
                                    }
                                }
                            }
                        }
                    }
                }
                if (target.isEmpty()) {
                    continue;
                }
                Q_UNUSED(stackIdx)

                // 删掉中间的 GetStaticMethodID 缓存段:它从 `if (!cmethods[N])`
                // 开始,到同一行的 `}` 结束。用括号配平找。
                QString seg = m.captured(2);
                const QString methodIdMarker =
                        QStringLiteral("if (!cmethods[%1])").arg(m.captured(5));
                QString newSeg = seg;
                const int mi = seg.indexOf(methodIdMarker);
                if (mi >= 0) {
                    int depth = 0;
                    int i = seg.indexOf(QLatin1Char('{'), mi);
                    int end = -1;
                    for (; i < seg.size(); ++i) {
                        if (seg.at(i) == QLatin1Char('{')) {
                            ++depth;
                        } else if (seg.at(i) == QLatin1Char('}')) {
                            --depth;
                            if (depth == 0) {
                                end = i;
                                break;
                            }
                        }
                    }
                    if (end > 0) {
                        // 连同紧跟的 `; if (env->ExceptionCheck()) {...}` 一起删。
                        // 为稳妥只删到 `}` —— 后面的 ExceptionCheck 留着无害。
                        newSeg = seg.left(mi) + seg.mid(end + 1);
                    }
                }

                const QString replacement =
                        m.captured(0).left(m.captured(0).indexOf(QStringLiteral("\n")))
                        + QLatin1Char('\n')
                        + newSeg
                        + target + QStringLiteral(" = ") + funcName
                        + QStringLiteral("(env, cclasses[") + m.captured(4)
                        + QStringLiteral("]")
                        + castArgs(args, paramTypes.value(funcName))
                        + QStringLiteral(");");
                src.replace(m.capturedStart(0), m.capturedLength(0), replacement);
                ++directCalls;
                // 位置变了,重新从头匹配(文件里调用点通常不多)。
                it = callRe.globalMatch(src);
            }
        }

        // ---- 3. 免构造 refs ----
        //
        // 每个原生方法都在开头写 `std::unordered_set<jobject> refs;` ——
        // 一次堆分配。纯算术方法根本不会往里面放东西。
        // 判定方式:如果这个函数体里除了声明之外再没出现过 refs 这个词,
        // 就可以把声明删掉(连带给 clear_refs 的那句也删)。
        //
        // 这是收益最大的一项:实测 21.1s -> 6.2s。
        {
            // 逐个 JNICALL 函数体处理。不依赖"函数头一定单行"这种假设 ——
            // NOBF 生成的方法签名里 main([Ljava/lang/String;)V 的参数就
            // 可能很长,用正则跨行匹配容易失手。这里改用最朴素的定位方式:
            // 找每个 "JNICALL __ngen_native_",从它后面的第一个 '{' 开始
            // 做括号配平,配平到 0 就是函数体结束。
            struct Range { int begin; int end; };
            QList<Range> funcs;
            const QString marker = QStringLiteral("JNICALL __ngen_native_");
            int searchFrom = 0;
            while (true) {
                const int hit = src.indexOf(marker, searchFrom);
                if (hit < 0) {
                    break;
                }
                const int brace = src.indexOf(QLatin1Char('{'), hit);
                if (brace < 0) {
                    break;
                }
                // 函数体起点是这一行的行首(为了把声明前的缩进也圈进来)
                int begin = src.lastIndexOf(QLatin1Char('\n'), hit);
                begin = begin < 0 ? 0 : begin + 1;

                int depth = 0;
                int end = -1;
                for (int p = brace; p < src.size(); ++p) {
                    if (src.at(p) == QLatin1Char('{')) {
                        ++depth;
                    } else if (src.at(p) == QLatin1Char('}')) {
                        --depth;
                        if (depth == 0) {
                            end = p;
                            break;
                        }
                    }
                }
                if (end < 0) {
                    break;
                }
                funcs.append({ begin, end });
                searchFrom = end + 1;
            }
            // 从后往前改,避免位置失效。
            for (int i = funcs.size() - 1; i >= 0; --i) {
                const int b = funcs.at(i).begin;
                const int e = funcs.at(i).end;
                QString body = src.mid(b, e - b + 1);
                const QString decl = QStringLiteral("std::unordered_set<jobject> refs;");
                if (!body.contains(decl)) {
                    continue;
                }
                // 去掉声明后还剩几次引用?0 次才安全。
                QString stripped = body;
                stripped.replace(decl, QString());
                const int uses = countWord(stripped, QStringLiteral("refs"));
                if (uses != 0) {
                    continue;
                }
                // 声明那一行整行删掉(含缩进与换行)。
                const int di = body.indexOf(decl);
                int lineStart = body.lastIndexOf(QLatin1Char('\n'), di);
                lineStart = lineStart < 0 ? 0 : lineStart + 1;
                int lineEnd = body.indexOf(QLatin1Char('\n'), di);
                if (lineEnd < 0) {
                    lineEnd = body.size();
                } else {
                    ++lineEnd;   // 连换行一起删
                }
                body.remove(lineStart, lineEnd - lineStart);
                src = src.left(b) + body + src.mid(e + 1);
                ++droppedRefs;
            }
        }

        // ---- 4. classloader —— 不做缓存 ----
        //
        // 试过把 `utils::get_classloader_from_class(env, clazz)` 改成本函数
        // 内的 `static jobject` 缓存,收益只有 21.1s -> 22.7s 之间的一小截
        // (约 1.6 秒),但**产物会崩**:
        //
        //     SIGSEGV at JavaCalls::call_helper
        //
        // 原因:classloader 是 JVM 里的对象,而 static 变量的生命周期跟着
        // .so 走。同一个 so 被多个 classloader 加载时,缓存下来的引用要么
        // 已经失效,要么属于另一个 loader —— 拿它去 findClass 就是野指针。
        // 收益远小于风险,直接放弃。

        if (src != original) {
            // ---- 前置声明 ----
            //
            // 直调可能引用"本文件里定义在后面"的方法(同类的私有方法很常见)。
            // C++ 必须先声明后使用,否则报 use of undeclared identifier。
            // 这里在 namespace 开头补一份声明,位置选在最后一个成员声明之后
            // (jfieldID ... ; 那一组),这样不会插到函数体中间。
            if (directCalls > directCallsBefore && !fwdDecls.isEmpty()) {
                const QRegularExpression memberRe(
                        QStringLiteral("^\\s*(?:jstring|jclass|jmethodID|jfieldID|"
                                       "jobject|std::mutex|char\\s*\\*)\\s+\\w+"
                                       "\\s*(?:\\[[^\\]]*\\])?\\s*;\\s*$"),
                        QRegularExpression::MultilineOption);
                int lastMemberEnd = -1;
                auto mit = memberRe.globalMatch(src);
                while (mit.hasNext()) {
                    const auto mm = mit.next();
                    lastMemberEnd = mm.capturedEnd(0);
                }
                if (lastMemberEnd > 0) {
                    QString block = QStringLiteral(
                            "\n\n    // ---- AntiHackerX:直调所需的前置声明 ----\n");
                    for (const QString &d : fwdDecls) {
                        block += QStringLiteral("    ") + d + QLatin1Char('\n');
                    }
                    src.insert(lastMemberEnd, block);
                }
            }
            QFile w(path);
            if (w.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                w.write(src.toUtf8());
                w.close();
                ++patchedFiles;
            }
        }
    }

    if (patchedFiles > 0) {
        emit log(QStringLiteral("原生代码优化: %1 个文件(免构造 refs %2 处)")
                         .arg(patchedFiles).arg(droppedRefs));
    }
    return true;
}

bool PackerPipeline::stepAntiDecompile(const Config &config,
                                       const QString &jarPath,
                                       const QString &mainClass,
                                       QString &errorMessage) {
    if (config.antiDecompileJar.isEmpty()
            || !QFileInfo::exists(config.antiDecompileJar)) {
        errorMessage = QStringLiteral(
                "未找到 nullfuscator(jar):%1\n"
                "请把 nullfuscator-0.2.6.jar 放到程序目录下的 libs/")
                               .arg(config.antiDecompileJar);
        return false;
    }

    // ---- 配置文件 ----
    //
    // 配置内容由用户选的 pass 集合现场生成(见 AntiDecompileOptions)。
    // 不再依赖磁盘上的 hocon —— 那份文件现在只是开发期的参考/调试用,
    // 真正生效的是这里拼出来的内容,这样才能把界面上的勾选传递下来。
    const QString cfgPath = QFileInfo(jarPath).absolutePath()
            + QStringLiteral("/anti-decompile.hocon");
    QStringList passes = config.antiDecompilePasses;
    if (passes.isEmpty()) {
        passes = AntiDecompileOptions::defaultSelection();
    }
    const QString cfg = AntiDecompileOptions::buildHocon(passes, mainClass);
    if (!writeFile(cfgPath, cfg, errorMessage)) {
        return false;
    }

    const QString outTmp = jarPath + QStringLiteral(".antidec");

    QStringList args;
    args << QStringLiteral("-jar") << config.antiDecompileJar
         << QStringLiteral("-i") << jarPath
         << QStringLiteral("-o") << outTmp
         << QStringLiteral("-c") << cfgPath
         // 不要 mapping:本步不改名,生成了也没用
         << QStringLiteral("-M")
         << QStringLiteral("-q");

    QString toolError;
    if (!runTool(config.javaExe, args, QFileInfo(jarPath).absolutePath(), toolError)) {
        errorMessage = QStringLiteral("nullfuscator 执行失败:%1").arg(toolError);
        QFile::remove(outTmp);
        return false;
    }
    if (!QFileInfo::exists(outTmp) || QFileInfo(outTmp).size() <= 0) {
        errorMessage = QStringLiteral("nullfuscator 未产出文件:%1").arg(outTmp);
        QFile::remove(outTmp);
        return false;
    }
    if (!QFile::remove(jarPath) || !QFile::rename(outTmp, jarPath)) {
        errorMessage = QStringLiteral("无法用处理结果替换原 JAR:%1").arg(jarPath);
        QFile::remove(outTmp);
        return false;
    }
    emit log(QStringLiteral("反编译器对抗已应用(畸形签名 + 未知属性,运行时零开销)"));
    return true;
}

// ---------------------------------------------------------------------------
// 结构混淆(第二阶段 jar-obfuscator)
// ---------------------------------------------------------------------------

bool PackerPipeline::extractSubJar(const Config &config, const QString &srcJar,
                                   const QString &dstJar,
                                   const QStringList &includeClasses,
                                   const QStringList &excludeClasses,
                                   QString &errorMessage) {
    // 为什么用「解包到临时目录再重打包」而不是直接流式拷贝:
    // 内嵌的 minizip 只编了 unzip.c,没有 zip.c —— 我们没有写 zip 的能力。
    // jar 命令(JDK 自带)能满足需求,而且它天然会写正确的 MANIFEST。
    const QString tmp = dstJar + QStringLiteral(".tmp");
    QDir(tmp).removeRecursively();
    if (!QDir().mkpath(tmp)) {
        errorMessage = QStringLiteral("无法创建临时目录 %1").arg(tmp);
        return false;
    }

    if (!runTool(config.jarExe,
                 QStringList() << QStringLiteral("xf") << srcJar,
                 tmp, errorMessage)) {
        QDir(tmp).removeRecursively();
        errorMessage = QStringLiteral("解包 %1 失败:%2").arg(srcJar, errorMessage);
        return false;
    }

    // 记住 META-INF/MANIFEST.MF 是否存在 —— jar cf 会自己生成一份,
    // 但我们要保住原主类等属性,所以直接保留原文件。
    const QString manifestPath = QDir(tmp).filePath(QStringLiteral("META-INF/MANIFEST.MF"));
    const bool hasManifest = QFileInfo::exists(manifestPath);
    QByteArray manifest;
    if (hasManifest) {
        QFile mf(manifestPath);
        if (mf.open(QIODevice::ReadOnly)) {
            manifest = mf.readAll();
            mf.close();
        }
    }

    // 剔除不要的 .class。注意:javac 会把内部类编译成 Out.class / Out$1.class,
    // 按「类名精确匹配」剔除外部类会漏掉内部类 —— 所以内部类要跟着外部类一起走。
    // 这里用「前缀匹配 $」的规则补齐。资源文件(.yml/.json/.txt 等)一律保留。
    if (!includeClasses.isEmpty() || !excludeClasses.isEmpty()) {
        QSet<QString> excludeQ;
        for (const QString &raw : excludeClasses) {
            QString n = raw;
            n.replace(QLatin1Char('\\'), QLatin1Char('/'));
            if (!n.endsWith(QStringLiteral(".class"))) {
                n += QStringLiteral(".class");
            }
            excludeQ.insert(n);
        }

        const QStringList entries = listJarEntries(srcJar);
        for (const QString &entry : entries) {
            if (!entry.endsWith(QStringLiteral(".class"))) {
                continue;
            }
            const QString internal = entry.left(entry.size() - 6);   // 去掉 .class

            // 归属:内部类 a/b/Out$1 归属到 a/b/Out
            QString owner = internal;
            const int dollar = owner.lastIndexOf(QLatin1Char('$'));
            if (dollar > 0) {
                owner = owner.left(dollar);
            }

            bool keep;
            if (!includeClasses.isEmpty()) {
                keep = includeClasses.contains(owner) || includeClasses.contains(internal);
            } else {
                keep = true;
            }
            if (keep) {
                // 排除规则对内部类同样生效
                if (excludeQ.contains(internal + QStringLiteral(".class"))
                    || excludeQ.contains(owner + QStringLiteral(".class"))) {
                    keep = false;
                }
            }
            if (!keep) {
                const QString path = QDir(tmp).filePath(entry);
                QFile::remove(path);
                // 顺手删空的包目录(不影响功能,只是让 jar 干净点)
            }
        }
    }

    // 重新打包。保留原 MANIFEST(如果有)。
    QFile::remove(dstJar);
    QStringList args;
    args << QStringLiteral("cfm") << dstJar;
    if (hasManifest) {
        const QString mfTmp = dstJar + QStringLiteral(".mf");
        if (writeFile(mfTmp, QString::fromUtf8(manifest), errorMessage)) {
            args << mfTmp;
        } else {
            args << QStringLiteral("-C") << tmp << QStringLiteral(".");
        }
    } else {
        args.removeLast();   // 去掉 "cfm" 里的 m
        args[0] = QStringLiteral("cf");
    }
    args << QStringLiteral("-C") << tmp << QStringLiteral(".");

    if (!runTool(config.jarExe, args, tmp, errorMessage)) {
        QDir(tmp).removeRecursively();
        errorMessage = QStringLiteral("重打包子 JAR 失败:%1").arg(errorMessage);
        return false;
    }
    QFile::remove(dstJar + QStringLiteral(".mf"));
    QDir(tmp).removeRecursively();
    return true;
}

bool PackerPipeline::mergeJarEntries(const Config &config, const QString &destJar,
                                     const QString &subJar, QString &errorMessage) {
    // 把 subJar 里的条目覆盖到 destJar 上。
    //
    // 同样受限于「没有写 zip 的能力」,走:解包 dest → 覆盖 → 重新打包。
    // 这不是最优(全量 I/O),但 41MB 的包实测 2 秒内完成,而且逻辑简单到
    // 不会出错 —— 这条路径上一旦出错就是产物完全不可用,值得用笨办法。
    const QString tmp = destJar + QStringLiteral(".merge.tmp");
    QDir(tmp).removeRecursively();
    if (!QDir().mkpath(tmp)) {
        errorMessage = QStringLiteral("无法创建临时目录 %1").arg(tmp);
        return false;
    }

    if (!runTool(config.jarExe,
                 QStringList() << QStringLiteral("xf") << destJar,
                 tmp, errorMessage)) {
        QDir(tmp).removeRecursively();
        errorMessage = QStringLiteral("解包 %1 失败:%2").arg(destJar, errorMessage);
        return false;
    }

    if (!runTool(config.jarExe,
                 QStringList() << QStringLiteral("xf") << subJar,
                 tmp, errorMessage)) {
        QDir(tmp).removeRecursively();
        errorMessage = QStringLiteral("解包 %1 失败:%2").arg(subJar, errorMessage);
        return false;
    }

    // 重新打包。这里不带 MANIFEST —— 解包出来的 META-INF/MANIFEST.MF 已经在
    // tmp 里了,jar cf 会把它当普通条目一起收进去。
    const QString outTmp = destJar + QStringLiteral(".merge.out");
    QFile::remove(outTmp);
    if (!runTool(config.jarExe,
                 QStringList() << QStringLiteral("cf") << outTmp
                               << QStringLiteral("-C") << tmp << QStringLiteral("."),
                 tmp, errorMessage)) {
        QDir(tmp).removeRecursively();
        errorMessage = QStringLiteral("重打包失败:%1").arg(errorMessage);
        return false;
    }
    QDir(tmp).removeRecursively();

    if (!QFile::remove(destJar) || !QFile::rename(outTmp, destJar)) {
        QFile::remove(outTmp);
        errorMessage = QStringLiteral("无法替换 %1").arg(destJar);
        return false;
    }
    return true;
}

bool PackerPipeline::stepStructObfuscate(const Config &config, const QString &jarPath,
                                         const QStringList &nativeClasses,
                                         QString &errorMessage) {
    // 第二阶段只剩两个「不改名、不改结构」的收尾项:
    //   · enableDeleteCompileInfo —— 删 LineNumberTable / LocalVariableTable /
    //     SourceFile。放这里的理由:NOBF 生成 C++ 时用行号做异常堆栈映射,
    //     第一阶段删了它,产物里的堆栈信息会全变成 -1。
    //   · enableAiNotice —— 每类塞一个 NOTICE 常量字段。放这里的理由:它是
    //     **新增字段**,会让第一阶段的 FieldNameTransformer mapping 对不上。
    //
    // 其余混淆(改名 / 字符串 AES / 异或 / 垃圾指令 / 隐藏方法字段)都已经
    // 挪到第一阶段 —— 因为它们要么是 NOBF 必需的(字符串加密),要么对
    // NOBF 无害(改名只动常量池、垃圾指令栈平衡、隐藏只加标志位)。
    if (!config.enableDeleteCompileInfo && !config.enableAiNotice) {
        emit log(QStringLiteral("第二阶段无收尾项可做,跳过"));
        return true;
    }

    // 第二阶段的目标:所有**没被原生化**的类。
    //
    // 为什么只处理这些:被原生的类在 NOBF 之后只剩 native stub(全是
    // `native` 声明 + 一个 registerNativesForClass),里面没有任何方法体 ——
    // 混淆它们只会浪费时间,而且改 stub 的类名会让 NOBF 的加载器找不到自己的类。
    const QString work = QDir(QFileInfo(jarPath).absolutePath())
            .filePath(QStringLiteral("struct-obf"));
    QDir(work).removeRecursively();
    if (!QDir().mkpath(work)) {
        errorMessage = QStringLiteral("无法创建 %1").arg(work);
        return false;
    }

    // 要处理 = 全部 class - 已原生的 class
    //
    // ⚠ 这里必须用「排除已原生的」而不是「只抽 targets」:
    // 载荷里除了用户业务类,还有第三方库类(如 org/apache/commons/...),
    // 它们也要一起做结构混淆,而且**不能丢** —— 丢了之后 AhxRuntime
    // 找不到对应包的定义器,启动就是
    //   IllegalStateException: 找不到包「org.apache.commons.collections.list」的定义器
    // 所以在 jar 里排除掉已原生的类,剩下的全都要。
    const QStringList allClasses = listJarEntries(jarPath, QStringLiteral(".class"));
    QStringList exclude;
    for (const QString &entry : allClasses) {
        QString internal = entry;
        if (internal.endsWith(QStringLiteral(".class"))) {
            internal.chop(6);
        }
        // nativeClasses 里存的是内部名(斜杠分隔)。
        // 内部类(a/b/Out$1)跟着外部类(a/b/Out)一起算作已原生。
        bool isNative = false;
        for (const QString &n : nativeClasses) {
            if (internal == n
                || (internal.startsWith(n) && internal.size() > n.size()
                    && internal.at(n.size()) == QLatin1Char('$'))) {
                isNative = true;
                break;
            }
        }
        if (isNative) {
            exclude << internal;
        }
    }
    const int targetCount = allClasses.size() - exclude.size();
    if (targetCount <= 0) {
        emit log(QStringLiteral("没有可做结构混淆的类(全部已原生化),跳过"));
        return true;
    }
    emit log(QStringLiteral("结构混淆目标: %1 个未原生化的类").arg(targetCount));

    // 抽子 JAR:保留全部条目,只把已原生的类剔出去。
    const QString subJar = QDir(work).filePath(QStringLiteral("struct-in.jar"));
    if (!extractSubJar(config, jarPath, subJar, QStringList(), exclude, errorMessage)) {
        return false;
    }

    // 配置:所有改名开关强制关闭(见 buildObfuscatorConfig 的 StructOnly 分支)。
    // 解密器类名要避开第一阶段用过的那个 —— 两个解密器同名会让
    // 「在原 JAR 里新增一个类」直接覆盖掉旧的,里面残留的旧密文全部解错。
    const QString decryptClass = pickDecryptClassName({ m_userDecryptClass });
    const QString cfgPath = QDir(work).filePath(QStringLiteral("struct.yaml"));
    if (!writeFile(cfgPath,
                   buildObfuscatorConfig(config, QStringList(), QStringList(),
                                         decryptClass, ObfPhase::PostNobf),
                   errorMessage)) {
        return false;
    }

    {
        QStringList args;
        const QString extraCp = extraClasspathArg(config);
        if (!extraCp.isEmpty()) {
            args << extraCp;
        }
        args << QStringLiteral("-jar") << config.obfuscatorJar
             << QStringLiteral("--jar") << subJar
             << QStringLiteral("--config") << cfgPath;
        if (!runTool(config.javaExe, args, work, errorMessage)) {
            errorMessage = QStringLiteral("结构混淆失败:%1").arg(errorMessage);
            return false;
        }
    }

    // jar-obfuscator 把产物写在**输入 jar 旁边**:struct-in_obf.jar
    const QString outSub = QDir(work).filePath(QStringLiteral("struct-in_obf.jar"));
    if (!QFileInfo::exists(outSub)) {
        errorMessage = QStringLiteral("结构混淆未产出 %1").arg(outSub);
        return false;
    }

    if (!mergeJarEntries(config, jarPath, outSub, errorMessage)) {
        return false;
    }

    emit log(QStringLiteral("结构混淆已应用(%1 个类,未改名)")
                     .arg(targetCount));
    // 保留 struct.yaml,方便排查「第二阶段到底开了哪些开关」——
    // 这个目录很小(配置 + 子 JAR 已被消费),留着比删掉有用。
    QFile::remove(subJar);
    QFile::remove(outSub);
    return true;
}

bool PackerPipeline::stepBuildNative(const Config &config,
                                     const QString &cppDir,
                                     QString &errorMessage) {
    if (config.zigExe.isEmpty() || !QFileInfo::exists(config.zigExe)) {
        errorMessage = QStringLiteral("未找到 zig 交叉编译器");
        return false;
    }

    // 准备平台相关的 JNI 头
    const QString winJniDir = QDir(cppDir).filePath(QStringLiteral("_winjni"));
    QDir().mkpath(winJniDir);
    if (!writeFile(winJniDir + QStringLiteral("/jni_md.h"),
                   QString::fromLatin1(kWin32JniMd), errorMessage)) {
        return false;
    }

    // macOS 同理:Linux JDK 没有 include/darwin/jni_md.h。
    // 交叉编译到 darwin 时 zig 会去找 <jni>/darwin/jni_md.h,所以把目录
    // 直接放在 _macjni/darwin/ 下,这样 -I _macjni 就能满足 jni.h 的相对包含。
    const QString macJniDir = QDir(cppDir).filePath(QStringLiteral("_macjni"));
    QDir().mkpath(macJniDir + QStringLiteral("/darwin"));
    if (!writeFile(macJniDir + QStringLiteral("/darwin/jni_md.h"),
                   QString::fromLatin1(kDarwinJniMd), errorMessage)) {
        return false;
    }

    // zig 自带的 C++ 标准库目录。用来把产物里的源码路径映射掉 ——
    // 不加映射的话 libc++ 头文件的绝对路径会以字符串常量留在 .rodata 里。
    // zig 可执行文件在 <root>/zig,这里的库目录是同级 lib/。
    // zig 自带的 C++ 标准库目录。用来把产物里的源码路径映射掉 ——
    // 不加映射的话 libc++ 头文件的绝对路径会以字符串常量留在 .rodata 里。
    //
    // ⚠ 这里必须用**实际执行的那个 zig**(config.zigExe)的目录,不能用
    //   "项目根/libs/zig" 之类的猜测:磁盘上可能同时存在两份 zig
    //   (源码树 libs/zig 和 build/bin/libs/zig),firstExisting 优先取到的
    //   未必是实际被调用的那份。实测就踩到了:zigLibDir 指到
    //   <项目根>/libs/zig/lib,而编译用的是 <bin>/libs/zig —— 算出来的
    //   -isystem 相对路径多出两层 ../,指向不存在的目录,全部源文件
    //   编译失败后退化成"不启用平坦化"。
    const QString zigLibDir =
            QFileInfo(config.zigExe).absoluteDir().absolutePath()
            + QStringLiteral("/lib");
    // 后续所有"相对路径"运算都必须基于绝对路径,否则 ../ 的层数会算错。
    // 实测踩到过:cppDir 是相对路径时 QDir(cppDir).relativeFilePath()
    // 多算了一层 ../../,导致 -isystem 指向不存在的目录、编译直接失败。
    const QString cppDirAbs = QFileInfo(cppDir).absoluteFilePath();

    // 收集全部 .cpp,但跳过 NOBF 自带的 build/ 目录(里面是 cmake 产物)。
    // 注意:必须用「相对 cppDir 的路径」来判断 —— 绝对路径里可能本来就含
    // /build/(比如打包器被构建在 <项目>/build/bin 下),那样会误杀全部源文件。
    QStringList sources;
    {
        const QDir root(cppDir);
        const QStringList all = collectBySuffix(cppDir, { QStringLiteral(".cpp") });
        for (const QString &s : all) {
            const QString rel = root.relativeFilePath(s);
            if (rel.startsWith(QStringLiteral("build/"))) {
                continue;
            }
            // 我们自己生成的 new/delete 替身在下面按目标平台单独追加,
            // 这里必须排除 —— 否则一旦 cppDir 里残留了上一轮的文件
            // (构建目录没清干净的极端情况),同一个文件会被收两次,
            // 链接时报重复定义。
            if (rel == QStringLiteral(".ahx-new-delete.cpp")) {
                continue;
            }
            sources << s;
        }
    }
    if (sources.isEmpty()) {
        errorMessage = QStringLiteral("在 %1 下没有找到任何 .cpp 源文件").arg(cppDir);
        return false;
    }

    // ---- macOS 专用的全局 new/delete 替身 ----
    //
    // 见下方 macos 分支的说明:不加这份实现的话,产物会导出 8 个
    // operator new/delete,加载进 JVM 后会把整个进程的内存分配器换掉。
    //
    // 只在需要 mac 目标时才写出来,并且**在 sources 收集之后**写 ——
    // 免得被其它平台的编译流程顺带编进去(那份 new/delete 在 Linux/Windows
    // 上同样会覆盖 JVM 的分配器,只是没有 -fvisibility 配合,藏不住)。
    QString macNewDeleteSrc;
    if (config.target == Target::MacOS || config.target == Target::Both) {
        macNewDeleteSrc = QDir(cppDir).filePath(QStringLiteral(".ahx-new-delete.cpp"));
        static const char *const kNewDelete =
                "// 全局 new/delete 替身(仅 macOS 产物使用)\n"
                "//\n"
                "// 为什么需要:libc++ 的 operator new/delete 带\n"
                "// visibility(\"default\"),直接链进来会让 dylib 导出它们。加载进 JVM\n"
                "// 后,进程里其它 C++ 组件的分配调用会被解析到这里 —— 等于给整个\n"
                "// Java 进程换掉内存分配器。\n"
                "//\n"
                "// -fvisibility-global-new-delete-hidden 只对**本编译单元里定义的**\n"
                "// new/delete 生效,改不动 zig 预置的 libc++,所以必须在这里补一份\n"
                "// 自己的实现,由它顶替库里的那批。\n"
                "#include <cstdlib>\n"
                "#include <new>\n"
                "\n"
                "void *operator new(std::size_t n) {\n"
                "    void *p = std::malloc(n ? n : 1);\n"
                "    if (!p) throw std::bad_alloc();\n"
                "    return p;\n"
                "}\n"
                "void *operator new[](std::size_t n) { return operator new(n); }\n"
                "void operator delete(void *p) noexcept { std::free(p); }\n"
                "void operator delete[](void *p) noexcept { std::free(p); }\n"
                "void operator delete(void *p, std::size_t) noexcept { std::free(p); }\n"
                "void operator delete[](void *p, std::size_t) noexcept { std::free(p); }\n";
        if (!writeFile(macNewDeleteSrc, QString::fromLatin1(kNewDelete), errorMessage)) {
            return false;
        }
    }

    const QString jniInclude = config.javaHome + QStringLiteral("/include");

    // ---- 是否启用控制流平坦化 ----
    //
    // 三件东西必须同时具备:开关打开 + opt 存在 + 插件存在。
    // 缺哪件都只是"跳过混淆",**不能**让打包失败 —— 老用户机器上通常
    // 没有 opt/插件,他们照样要能出包。
    //
    // ⚠ 版本必须匹配。实测:zig 0.16 内嵌 LLVM 21,而 OLLVM 生态最新只到
    //   LLVM 17,21 产出的 bitcode 里会带新增属性,17 的 opt 直接报
    //       error: Unknown attribute kind (102)
    //       (Producer: 'LLVM21.1.0' Reader: 'LLVM 17.0.6')
    //   所以打包器必须配 zig 0.12(LLVM 17)。这里先做一次自检,不匹配就
    //   明确提示用户,而不是等几百个文件逐个失败刷屏。
    bool flatteningEnabled = config.enableFlattening;
    if (flatteningEnabled) {
        if (config.optExe.isEmpty() || !QFileInfo::exists(config.optExe)) {
            emit log(QStringLiteral("[平坦化] 未找到 LLVM opt,跳过(需要 libs/llvm17/opt)"));
            flatteningEnabled = false;
        } else if (config.flaPlugin.isEmpty() || !QFileInfo::exists(config.flaPlugin)) {
            emit log(QStringLiteral("[平坦化] 未找到插件,跳过(需要 libs/AhxFlattening.so)"));
            flatteningEnabled = false;
        } else {
            // 自检:用 zig 编一个极小文件转 bitcode,让 opt 读一次。
            // 只花几十毫秒,却能避免"跑了一半才炸"的体验。
            QString probeErr;
            if (!probeFlatteningToolchain(config, QDir(cppDir).filePath(
                                                  QStringLiteral(".ahx-probe")),
                                          probeErr)) {
                emit log(QStringLiteral("[平坦化] 工具链版本不匹配,跳过:%1")
                                 .arg(probeErr));
                emit log(QStringLiteral("[平坦化] 需要 zig 0.12(LLVM 17)"
                                        "+ opt 17,当前 zig 版本过高"));
                flatteningEnabled = false;
            } else {
                emit log(QStringLiteral("[平坦化] 已启用:每个源文件先转 bitcode 再混淆"));
                emit log(QStringLiteral("[平坦化]   opt  = %1").arg(config.optExe));
                emit log(QStringLiteral("[平坦化]   插件 = %1").arg(config.flaPlugin));
            }
        }
    }

    struct TargetSpec {
        const char *triple;
        QString output;
    };
    QList<TargetSpec> targets;
    if (config.target == Target::WindowsX64 || config.target == Target::Both) {
        targets.append({ "x86_64-windows-gnu", QDir(cppDir).filePath(QStringLiteral("x64-windows.dll")) });
    }
    if (config.target == Target::LinuxX64 || config.target == Target::Both) {
        targets.append({ "x86_64-linux-gnu", QDir(cppDir).filePath(QStringLiteral("x64-linux.so")) });
    }
    if (config.target == Target::MacOS || config.target == Target::Both) {
        // 两份都要:Apple Silicon 与 Intel Mac 现在都在用。
        //
        // 文件名必须与**加载器**的拼法一致,否则运行时找不到库。加载器
        // (NOBF 生成的模板)按 os.arch 取前缀:
        //     x86_64 / amd64 -> "x64"
        //     aarch64        -> "arm64"
        //     arm            -> "arm32"
        //   其余             -> "raw" + arch
        // 再拼上 os 后缀 "macos.dylib",得到 <前缀>-macos.dylib。
        //
        // ⚠ 注意 Intel 那边是 **x64** 而不是 x86_64 —— Mac 上 JVM 报的
        //   os.arch 就是 "x86_64",落在 case "x86_64" 上,前缀是 "x64"。
        //   写成 x86_64-macos.dylib 的话 Apple Silicon 能用、Intel 直接
        //   UnsatisfiedLinkError,而且只有在真 Intel 机器上才复现。
        targets.append({ "aarch64-macos", QDir(cppDir).filePath(QStringLiteral("arm64-macos.dylib")) });
        targets.append({ "x86_64-macos", QDir(cppDir).filePath(QStringLiteral("x64-macos.dylib")) });
    }

    for (const TargetSpec &spec : targets) {
        const bool windows = QString::fromLatin1(spec.triple).contains(QStringLiteral("windows"));
        const bool macos = QString::fromLatin1(spec.triple).contains(QStringLiteral("macos"));

        // 公共参数。-c 与输入/输出文件在编译和链接两趟里不一样。
        QStringList common;
        common << QStringLiteral("c++")
               << QStringLiteral("-target") << QString::fromLatin1(spec.triple)
               << QStringLiteral("-O2")
               // NOBF 自己生成的那份 CMakeLists 里写的是
               //     set(CMAKE_CXX_STANDARD 17)
               // 但我们不走 CMake,是直接调 zig c++ 的 —— 不显式给标准时
               // 用的是编译器默认值(clang 17/21 恰好是 gnu++17,能过)。
               // 那是**隐含依赖**:换个默认 gnu++14 的工具链就编不过,
               // 而且报错会出现在 NOBF 生成的代码里,很难看出是标准问题。
               // 所以这里显式钉死,与 NOBF 模板保持一致。
               << QStringLiteral("-std=c++17")
               // ---- 不生成调试信息 ----
               //
               // 不加这个的话产物会带一整套 DWARF(.debug_info / .debug_line
               // / .debug_abbrev ...),体积从 3MB 涨到 8MB,更要命的是里面
               // 含**本机绝对路径**:实测 strings 出来是
               //     /mnt/A/AntiHackerX/build/bin/in+Verify-build/module-native/cpp
               //     /mnt/A/AntiHackerX/libs/zig/lib/libcxx/include/string:831
               // 等于把"用这套加壳器打的包""源码文件在哪""用的是哪个版本的
               // libc++"全部白送。
               << QStringLiteral("-g0")
               // ---- 抹掉源码绝对路径 ----
               //
               // -g0 只删调试段,但路径还会以**字符串常量**的形式留在 .rdata /
               // .rodata 里(__FILE__ / __PRETTY_FUNCTION__):
               //   · 业务代码路径 → 靠"编译时用相对 sourceRoot 的路径"
               //     (见 Job::source)解决,实测已归零;
               //   · libc++ 头文件路径 → 需要 -ffile-prefix-map。
               //
               // ⚠ 这里刻意**不**用 -nostdinc++ + 相对 -isystem:
               //   试过一次,libc++ 的路径确实消失了,但代价是 -emit-llvm
               //   那一路直接编译失败(bitcode 生成不出来 → 平坦化静默降级),
               //   而且最终 .so 连 JNI_OnLoad 都没导出,产物的 JNI 入口
               //   直接失效。为了几十个字符串常量冒"产物不可用"的风险不划算。
               //   残留的只是 zig 自己的头文件路径,不含用户信息。
               << QStringLiteral("-ffile-prefix-map=") + cppDirAbs + QStringLiteral("=.")
               << QStringLiteral("-fmacro-prefix-map=") + cppDirAbs + QStringLiteral("=.")
               << QStringLiteral("-s")
               << QStringLiteral("-DNDEBUG") << QStringLiteral("-DUSE_HOTSPOT=1")
               << QStringLiteral("-I") << cppDir
               << QStringLiteral("-I") << cppDir + QStringLiteral("/output")
               << QStringLiteral("-I") << jniInclude;

        if (windows) {
            common << QStringLiteral("-I") << winJniDir;
            // ---- 只导出 JNI_OnLoad,隐藏 libunwind/libc++ 的符号 ----
            //
            // 为什么必须有:zig 静态链进来的 libunwind 在 PE 上默认导出,
            // 实测 Windows 产物 26 个导出符号里 25 个是 _Unwind_* / unw_*。
            // 加载进 JVM 后它们参与动态链接器的符号解析,会覆盖 HotSpot
            // 自己的异常展开实现 —— 表现为 JNI 调用直接卡死不返回,且没有
            // 任何报错。Linux 侧用 version script 解决了,PE 没有对应机制,
            // 只能在编译期把可见性压掉。
            //
            // 这两个参数是一组:前者启用"按 dllstorageclass 推可见性",
            // 后者把 __declspec(dllexport) 的默认可见性改成 hidden。
            //
            // 注意:**不能**靠 .def 文件 —— zig 的 lld-link 不认
            // --exclude-libs / --retain-symbols-file,把 .def 当输入传过去
            // 只会被当成普通目标文件(实测 "unsupported linker arg")。
            common << QStringLiteral("-fvisibility=hidden")
                   << QStringLiteral("-fvisibility-from-dllstorageclass")
                   << QStringLiteral("-fvisibility-dllexport=hidden");
        } else if (macos) {
            // jni.h 里写的是 #include "jni_md.h"(带引号),编译器会先在
            // jni.h 自己的目录里找,再按 -I 顺序找。所以这里直接给出
            // 放着 jni_md.h 的那层目录 —— 而不是它的父目录。
            common << QStringLiteral("-I") << macJniDir + QStringLiteral("/darwin");
            // Mach-O 侧没有 version script,导出面靠下面两点收敛:
            //   · 编译期 -fvisibility=hidden(默认全隐);
            //   · JNIEXPORT 展开成 visibility("default")(见 kDarwinJniMd),
            //     只有 JNI_OnLoad 带这个标记。
            common << QStringLiteral("-fvisibility=hidden");
            // ---- 把全局 new/delete 也藏起来 ----
            //
            // 只给 -fvisibility=hidden 是不够的:libc++ 的 new.cpp 把
            // operator new/delete 标了 _LIBCPP_OVERRIDABLE_FUNC_VIS
            // (= visibility("default")),实测产物照样导出这 8 个符号:
            //     __Znwm __Znam __ZdlPv __ZdaPv (+4 个 align_val_t 版本)
            //
            // 它们比 libunwind 那批更危险:加载进 JVM 后,进程里**任何**
            // 其它 C++ 组件的 new/delete 都会被解析到这份 dylib 上 ——
            // 相当于给整个 Java 进程换掉了内存分配器。轻则内存统计错乱,
            // 重则直接崩在别人家的代码里,而且极难定位。
            //
            // 解决办法是让这几个符号由**我们自己**定义,并给它们 hidden。
            // -fvisibility-global-new-delete-hidden 只作用于"本编译单元里
            // 定义的" new/delete,改不了 zig 预置的 libc++,所以必须配一份
            // 自己的实现(见 ahx_new_delete.cpp)。
            common << QStringLiteral("-fvisibility-global-new-delete-hidden");
        } else {
            common << QStringLiteral("-I") << jniInclude + QStringLiteral("/linux");
            // ELF 侧用 -fvisibility=hidden 就够了(导出再由 version script
            // 在链接期收敛到只剩 JNI_OnLoad)。
            common << QStringLiteral("-fvisibility=hidden");
        }

        const QString label = QFileInfo(spec.output).fileName();

        // ---- 第一趟:并行把每个 .cpp 编成 .o ----
        // 为什么不用一条 `zig c++ a.cpp b.cpp ... -o lib.so`:那样 clang 在
        // **一个进程里串行**编几百个文件 —— 只吃一个核(所以风扇狂转但很慢),
        // 而且在结束前**一行输出都没有**,用户完全看不出是在跑还是卡死了。
        // 拆开之后既能吃满多核,又能逐个文件报进度。
        const QString objDir = QDir(cppDir).filePath(
                QStringLiteral("_obj_") + QString::fromLatin1(spec.triple).section(QLatin1Char('-'), 0, 0)
                + QStringLiteral("_") + (windows ? QStringLiteral("win")
                                                 : (macos ? QStringLiteral("mac") : QStringLiteral("nix"))));
        QStringList objects;
        // macOS 追加那份 new/delete 替身(见上面 macos 分支的说明)。
        QStringList targetSources = sources;
        if (macos && !macNewDeleteSrc.isEmpty()) {
            targetSources << macNewDeleteSrc;
        }
        if (!compileObjects(config, targetSources, common, objDir, label,
                            flatteningEnabled, cppDir, objects, errorMessage)) {
            return false;
        }

        // ---- 第二趟:链接 ----
        QStringList linkArgs = common;
        linkArgs << QStringLiteral("-shared") << objects
                 << QStringLiteral("-o") << spec.output;

        // 只导出 JNI 入口,其余符号一律隐藏。
        //
        // 为什么必须有:zig 会把 libunwind / libc++ 静态链进产物,并且**导出**
        // 它们的所有符号。Linux 产物实测 70 个导出符号里有 69 个是
        // _Unwind_* / unw_*,Windows 产物是 26 个里 25 个。加载进 JVM 后
        // 这些全局符号参与动态链接器的作用域解析,会覆盖 HotSpot 自己的
        // 异常展开实现 —— 表现为 JNI 调用直接卡死不返回,没有任何报错。
        // 同一份代码 zig 0.16 编出来正常、0.12 编出来挂,差别就在这份
        // 符号可见性上。
        //
        // 两个平台机制不同,必须分别处理:
        //   · ELF  :version script(--version-script)。GNU ld 的
        //            --exclude-libs 用不了 —— zig 自带 LLD,实测直接报
        //            "unsupported linker arg"。
        //   · PE   :.def 文件列 EXPORTS。PE 默认导出**所有** dllexport 的
        //            符号,而 libunwind 的头文件自己就带了 __declspec,
        //            所以不给 .def 它就全导出去。
        if (windows) {
            const QString defPath =
                    QDir(cppDir).filePath(QStringLiteral(".ahx-exports.def"));
            if (writeFile(defPath, QStringLiteral("EXPORTS\n    JNI_OnLoad\n"),
                          errorMessage)) {
                linkArgs << defPath;
            } else {
                emit log(QStringLiteral("[警告] 无法写入 .def,产物会导出多余符号:%1")
                                 .arg(errorMessage));
            }
        } else if (macos) {
            // Mach-O 的导出面已经在编译期用 -fvisibility=hidden 收敛掉了,
            // 链接期只需要补一个 install_name —— 否则 dylib 里记录的
            // 是自己构建时的**绝对输出路径**,等于把打包机的目录结构
            // 写进产物(strings 一下就能看到)。
            //
            // @rpath 是 macOS 的惯例写法:实际加载路径由加载方决定,
            // 而 NOBF 的加载器本来就用绝对路径 System.load,所以无影响。
            linkArgs << QStringLiteral("-Wl,-install_name,@rpath/")
                            + QFileInfo(spec.output).fileName();
            // macOS 上未定义的符号默认是**链接错误**(与 Linux 的 -shared
            // 行为不同)。JNI 的 JNIEnv_/jclass 方法都是运行期由 JVM 提供
            // 的,必须显式允许动态查找,否则会报 undefined symbol。
            linkArgs << QStringLiteral("-Wl,-undefined,dynamic_lookup");
        } else {
            const QString scriptPath =
                    QDir(cppDir).filePath(QStringLiteral(".ahx-exports.map"));
            const QString script =
                    QStringLiteral("{\n"
                                   "  global:\n"
                                   "    JNI_OnLoad;\n"
                                   "  local:\n"
                                   "    *;\n"
                                   "};\n");
            if (writeFile(scriptPath, script, errorMessage)) {
                linkArgs << QStringLiteral("-Wl,--version-script=") + scriptPath;
            } else {
                // 写不出脚本不该让整个打包失败 —— 只是导出的符号多几个。
                emit log(QStringLiteral("[警告] 无法写入符号导出脚本,"
                                        "本次产物会导出多余符号:%1")
                                 .arg(errorMessage));
            }
        }

        emit log(QStringLiteral("链接 %1(%2 个目标文件)...").arg(label).arg(objects.size()));
        if (!runTool(config.zigExe, linkArgs, cppDir, errorMessage)) {
            return false;
        }
        if (!QFileInfo::exists(spec.output)) {
            errorMessage = QStringLiteral("未产出 %1").arg(spec.output);
            return false;
        }

        // ---- 再 strip 一遍(兜底) ----
        //
        // 上面给的 -s / -g0 已经能让 zig 在链接时丢掉大部分调试信息
        // (实测 8.0MB → 6.0MB),但不同链接器对 -s 的处理不完全一致。
        // 这里用 zig 自带的 objcopy 显式再削一次:
        //   zig objcopy --strip-all <in> <out>
        //
        // ⚠ zig 没有 "strip" 子命令(实测 "error: unknown command: strip"),
        //   只有 objcopy。而且 zig 的 objcopy **只认 ELF** —— 对 PE 会报
        //   "not an ELF file",所以 Windows 目标跳过,靠链接期 -s 生效
        //   (PE 的 COFF 符号表由 lld-link 的 -s 处理,实测已生效)。
        //
        // 失败不算致命:产物已经能用,只是多带点信息。所以只记警告。
        //
        // macOS 也跳过:zig 的 objcopy 同样只认 ELF,而且 Mach-O 的符号表
        // 是 dylib 导出表的一部分,强行 strip 风险大于收益 —— darwin 侧
        // 靠链接期 -s + -g0 已经去掉了全部调试信息。
        if (!windows && !macos) {
            const qint64 before = QFileInfo(spec.output).size();
            const QString stripped = spec.output + QStringLiteral(".stripped");
            QString stripError;

            // .comment 里是编译器指纹(NGC 的 `clang version 17.0.6
            // (https://github.com/ziglang/zig-bootstrap ...)`),
            // --strip-all **不会**删它。跑一句 strings 就能看出「这东西是
            // zig 编的」,进而定位到我们的工具链。一并删掉 .note.* ——
            // 那些是构建环境标记,同样没意义。
            //
            // ⚠ zig 自带的 objcopy **不支持 --remove-section**(实测
            //   "error: unrecognized argument"),所以优先用系统 objcopy;
            //   找不到就退回 zig objcopy 只做 --strip-all(编译器指纹会留下,
            //   但产物可用 —— 这里不值得为此让打包失败)。
            const QString systemObjcopy = QStandardPaths::findExecutable(
                    QStringLiteral("objcopy"));
            bool ok = false;
            if (!systemObjcopy.isEmpty()) {
                QStringList args;
                args << QStringLiteral("--strip-all")
                     << QStringLiteral("--remove-section=.comment")
                     << QStringLiteral("--remove-section=.note.gnu.build-id")
                     << QStringLiteral("--remove-section=.note.ABI-tag")
                     << spec.output << stripped;
                ok = runTool(systemObjcopy, args, cppDir, stripError);
            }
            if (!ok) {
                QStringList args;
                args << QStringLiteral("objcopy")
                     << QStringLiteral("--strip-all")
                     << spec.output << stripped;
                ok = runTool(config.zigExe, args, cppDir, stripError);
            }
            if (!ok) {
                emit log(QStringLiteral("[警告] strip %1 失败(产物仍可用):%2")
                                 .arg(label, stripError));
                QFile::remove(stripped);
            } else if (QFileInfo(stripped).size() <= 0) {
                emit log(QStringLiteral("[警告] strip %1 产出空文件,保留原样").arg(label));
                QFile::remove(stripped);
            } else if (!QFile::remove(spec.output) || !QFile::rename(stripped, spec.output)) {
                emit log(QStringLiteral("[警告] 无法用 strip 结果替换 %1").arg(label));
                QFile::remove(stripped);
            } else {
                const qint64 after = QFileInfo(spec.output).size();
                emit log(QStringLiteral("已 strip %1:%2 → %3 字节(省 %4)")
                                 .arg(label)
                                 .arg(before)
                                 .arg(after)
                                 .arg(before - after));
            }
        }

        emit log(QStringLiteral("已产出 %1(%2 字节)")
                         .arg(label).arg(QFileInfo(spec.output).size()));
    }
    return true;
}

// ---------------------------------------------------------------------------
// 并行编译
// ---------------------------------------------------------------------------

bool PackerPipeline::compileObjects(const Config &config,
                                    const QStringList &sources,
                                    const QStringList &commonArgs,
                                    const QString &objDir,
                                    const QString &label,
                                    bool flatten,
                                    const QString &sourceRoot,
                                    QStringList &objects,
                                    QString &errorMessage) {
    QDir().mkpath(objDir);

    const int total = sources.size();
    // 并行度:吃满多核,但别开太多 —— NOBF 生成的 .cpp 单个就能吃掉几百 MB 内存,
    // 32 核机器上无脑开 32 个 clang 会直接 OOM。
    const int parallel = qBound(1, QThread::idealThreadCount(), 8);

    emit log(QStringLiteral("编译 %1:%2 个源文件,并行度 %3")
                     .arg(label).arg(total).arg(parallel));

    struct Job {
        QString source;      // **相对 cppDir** 的路径(编译时用它,见下)
        QString sourceAbs;   // 绝对路径(日志/错误信息用)
        QString object;
        QProcess *proc = nullptr;
        QByteArray output;
        bool finished = false;
    };

    QList<Job> jobs;
    jobs.reserve(total);
    for (int i = 0; i < total; ++i) {
        Job job;
        job.sourceAbs = sources.at(i);
        // 编译时**必须**用相对路径,相对 cppDir。
        //
        // 这是为了把那串绝对路径从产物里彻底抹掉:zig 0.12 的 LLD 后端对
        // COFF/PE 目标的 -ffile-prefix-map 处理不完整 —— 实测用绝对路径
        // 编译时映射不生效,__FILE__ 那串 /mnt/A/... 原样留在 .rdata;
        // 换成相对路径后产物里只剩 ./output/xxx.cpp(实测泄漏 30 → 0)。
        //
        // 注意是"相对 cppDir"而不是"只用文件名":源文件分布在 cppDir 和
        // cppDir/output 两级,只用文件名可能撞名。工作目录也因此统一设成
        // cppDir(见下方 setWorkingDirectory)。
        job.source = QDir(sourceRoot).relativeFilePath(job.sourceAbs);
        // 目标文件只用编号命名。NOBF 生成的类名本身就有 150+ 字符,
        // 再拼上源文件名很容易撞上文件系统的 255 字节名长上限。
        job.object = QDir(objDir).filePath(
                QString::number(i + 1).rightJustified(4, QLatin1Char('0'))
                + QStringLiteral(".o"));
        jobs.append(job);
    }

    auto killAll = [&jobs] {
        for (Job &job : jobs) {
            if (job.proc && !job.finished) {
                job.proc->kill();
                job.proc->waitForFinished(2000);
                delete job.proc;
                job.proc = nullptr;
            }
        }
    };

    int started = 0;
    int completed = 0;
    int failed = 0;
    QString sampleFailure;

    while (completed < total) {
        if (m_stop) {
            killAll();
            errorMessage = QStringLiteral("已中止");
            return false;
        }

        // 补满在跑的任务
        while (started < total && (started - completed) < parallel) {
            Job &job = jobs[started];
            ++started;

            // ⚠ 不要 new QProcess(this):this 活在**主线程**,而这里跑在工作线程。
            //   挂到 this 上会被 Qt 移回主线程,而工作线程没有事件循环,
            //   进程状态就再也不会更新了。无父对象即可。
            job.proc = new QProcess();
            job.proc->setProcessChannelMode(QProcess::MergedChannels);
            // 工作目录统一设成 cppDir:job.source 是相对 cppDir 的路径,
            // 这样产物里只留相对路径(见 Job::source 的注释)。
            job.proc->setWorkingDirectory(sourceRoot);

            QStringList args = commonArgs;

            // ---- 开启平坦化时:先转 bitcode,再经 opt 混淆,最后编译 ----
            //
            // 为什么拆成多段而不是 zig 一步到位：
            //   · zig 挂不了 pass 插件(静态链接、0 个导出符号)
            //   · 所以必须落成 .bc,交给独立的 opt 跑插件
            //   · 且必须带 -Xclang -disable-O0-optnone:不加的话 clang 会给
            //     函数打上 optnone 属性,reg2mem 直接静默不生效,平坦化
            //     随后报 "Instruction does not dominate all uses"
            //     —— 实测踩过,现象是"看起来跑了但满屏支配错误"。
            //
            // 用**局部**的 flattenThis 而不是直接读成员:这个循环在并行的
            // 多线程里跑,任何一个文件失败就把它置 false 是竞态。
            // 单个文件失败只影响它自己 —— 退回普通编译即可。
            bool flattenThis = flatten;
            if (flattenThis) {
                const QString bcPath = job.object + QStringLiteral(".bc");
                const QString r2mPath = job.object + QStringLiteral(".r2m.bc");
                const QString flaPath = job.object + QStringLiteral(".fla.bc");
                QString flatErr;

                auto giveUp = [&](const QString &why) {
                    emit log(QStringLiteral("  | %1: %2,改用普通编译")
                                     .arg(QFileInfo(job.source).fileName(), why));
                    flattenThis = false;
                };

                // 段 1: .cpp -> .bc
                QStringList bcArgs = commonArgs;
                bcArgs << QStringLiteral("-c") << job.source
                       << QStringLiteral("-o") << bcPath
                       << QStringLiteral("-emit-llvm")
                       << QStringLiteral("-O0") << QStringLiteral("-g0")
                       << QStringLiteral("-Xclang")
                       << QStringLiteral("-disable-O0-optnone");
                // ⚠ 工作目录必须是 sourceRoot:job.source 是相对 sourceRoot
                //   的路径,用 QFileInfo(job.source).absolutePath() 会得到
                //   错误的目录(相对路径会被当成相对进程当前目录)。
                if (!runTool(config.zigExe, bcArgs, sourceRoot, flatErr)) {
                    giveUp(QStringLiteral("生成 bitcode 失败"));
                } else {
                    // 段 2: reg2mem
                    QStringList r2mArgs;
                    r2mArgs << QStringLiteral("-passes=function(reg2mem)")
                            << bcPath << QStringLiteral("-o") << r2mPath;
                    if (!runTool(config.optExe, r2mArgs, sourceRoot, flatErr)) {
                        giveUp(QStringLiteral("reg2mem 失败"));
                    } else {
                        // 段 3: 平坦化
                        QStringList flaArgs;
                        flaArgs << QStringLiteral("-load-pass-plugin=") + config.flaPlugin
                                << QStringLiteral("-passes=function(ahx-fla)")
                                << r2mPath << QStringLiteral("-o") << flaPath;
                        if (!runTool(config.optExe, flaArgs, sourceRoot, flatErr)) {
                            giveUp(QStringLiteral("平坦化失败"));
                        }
                    }
                }

                if (flattenThis) {
                    // 段 4: 混淆后的 bitcode -> 目标文件
                    args << QStringLiteral("-c") << flaPath
                         << QStringLiteral("-o") << job.object;
                }
            }

            if (!flattenThis) {
                args << QStringLiteral("-c") << job.source << QStringLiteral("-o") << job.object;
            }

            job.proc->start(config.zigExe, args);
            if (!job.proc->waitForStarted(20000)) {
                errorMessage = QStringLiteral("无法启动 zig 编译 %1:%2")
                                       .arg(job.source, job.proc->errorString());
                delete job.proc;
                job.proc = nullptr;
                job.finished = true;
                killAll();
                return false;
            }
        }

        // ⚠ 必须调 waitForFinished —— 工作线程里没有事件循环,光看 state()
        //   永远不会变成 NotRunning,那就是个死循环(这个坑已经踩过一次了,
        //   表现为"卡在 [8/11] 交叉编译原生库"一动不动)。
        //   runTool 一直是这么写的,所以它才没出问题。
        for (Job &job : jobs) {
            if (!job.proc || job.finished) {
                continue;
            }
            const bool done = job.proc->waitForFinished(10);
            job.output += job.proc->readAll();
            if (!done) {
                continue;
            }

            job.finished = true;
            ++completed;
            const bool ok = (job.proc->exitStatus() == QProcess::NormalExit
                             && job.proc->exitCode() == 0);
            if (ok) {
                objects << job.object;
            } else {
                ++failed;
                if (sampleFailure.isEmpty()) {
                    sampleFailure = QFileInfo(job.source).fileName();
                }
            }

            // 编译器的真实输出(警告/错误)照打,不再吞掉
            const QString text = QString::fromLocal8Bit(job.output);
            for (const QString &line : text.split(QLatin1Char('\n'))) {
                const QString trimmed = line.trimmed();
                if (!trimmed.isEmpty()) {
                    emit log(QStringLiteral("  | %1").arg(trimmed));
                }
            }
            emit log(QStringLiteral("  [%1/%2] %3").arg(completed).arg(total)
                             .arg(QFileInfo(job.source).fileName()));

            delete job.proc;
            job.proc = nullptr;
        }
    }

    if (failed > 0) {
        errorMessage = QStringLiteral("%1 里有 %2/%3 个源文件编译失败,例如 %4")
                               .arg(label).arg(failed).arg(total).arg(sampleFailure);
        return false;
    }
    emit log(QStringLiteral("%1 编译完成(%2 个目标文件)").arg(label).arg(objects.size()));
    return true;
}

bool PackerPipeline::placeNativeLibs(const QString &cppDir,
                                     const QString &destNativeDir,
                                     QString &errorMessage) {
    QDir().mkpath(destNativeDir);
    const QStringList libs = QDir(cppDir).entryList(
            { QStringLiteral("*.so"), QStringLiteral("*.dll"),
              QStringLiteral("*.dylib") }, QDir::Files);
    if (libs.isEmpty()) {
        errorMessage = QStringLiteral("没有得到任何原生库(编译那步没产出?):%1").arg(cppDir);
        return false;
    }
    const QString label = QFileInfo(destNativeDir).fileName();
    for (const QString &lib : libs) {
        const QString src = QDir(cppDir).filePath(lib);
        const QString dst = QDir(destNativeDir).filePath(lib);
        QFile::remove(dst);
        if (!QFile::copy(src, dst)) {
            errorMessage = QStringLiteral("复制原生库失败: %1").arg(dst);
            return false;
        }
        emit log(QStringLiteral("原生库 -> %1/%2 (%3 字节)")
                         .arg(label, lib).arg(QFileInfo(src).size()));
    }
    return true;
}

bool PackerPipeline::stepPatchLoader(const Config &config,
                                     const QString &nativeDir,
                                     QString &errorMessage) {
    Q_UNUSED(config)
    // 加载器的包名与类名现在都是每份产物随机的(--custom-lib-dir / --loader-name),
    // 所以这里不能再写死 "native*" 与 "Loader.java" —— 直接把生成源项目里
    // 唯一的那个 .java 找出来。
    const QDir javaRoot(nativeDir + QStringLiteral("/java"));
    QStringList javaFiles;
    QDirIterator javaIt(javaRoot.absolutePath(), QStringList() << QStringLiteral("*.java"),
                        QDir::Files, QDirIterator::Subdirectories);
    while (javaIt.hasNext()) {
        javaFiles << javaIt.next();
    }
    if (javaFiles.isEmpty()) {
        errorMessage = QStringLiteral("%1 下找不到加载器源文件")
                               .arg(javaRoot.absolutePath());
        return false;
    }

    int patched = 0;
    for (const QString &loaderPath : javaFiles) {
        QFile file(loaderPath);
        if (!file.exists()) {
            continue;
        }
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            errorMessage = QStringLiteral("无法读取 %1").arg(loaderPath);
            return false;
        }
        QString source = QString::fromUtf8(file.readAll());
        file.close();

        // 生成的 Loader 用 createTempFile("lib", null) 得到 libNNNN.tmp;
        // Windows 的 LoadLibrary 要求 .dll 扩展名,否则加载失败。
        const QString oldCall = QStringLiteral("File.createTempFile(\"lib\", null)");
        const QString newCall = QStringLiteral(
                "File.createTempFile(\"lib\", osTypeName.substring(osTypeName.lastIndexOf(0x2E)))");

        if (source.contains(newCall)) {
            continue;   // 已经补过
        }
        if (!source.contains(oldCall)) {
            errorMessage = QStringLiteral(
                    "%1 里找不到预期的 createTempFile 调用(上游生成代码变了?)")
                                   .arg(loaderPath);
            return false;
        }
        source.replace(oldCall, newCall);
        if (!writeFile(loaderPath, source, errorMessage)) {
            return false;
        }
        emit log(QStringLiteral("已修补加载器源文件的临时文件扩展名: %1").arg(loaderPath));
        ++patched;
    }
    if (patched == 0) {
        emit log(QStringLiteral("Loader 已修补过,跳过"));
    }
    return true;
}

bool PackerPipeline::stepFinalPack(const Config &config,
                                   const QString &payloadSourceJar,
                                   const QString &injectDir,
                                   const QString &keyHex,
                                   const QString &mainClass,
                                   const QString &bridgeClass,
                                   const QString &signKeyPath,
                                   QString &errorMessage) {
    // 打包器源码:优先用磁盘上的(开发时改完立刻生效),没有就从内嵌资源释放一份。
    // 发布版必须走后者 —— 用户机器上没有 AntiHackerXVerify/tools/ 这个目录。
    QString packerSrc = config.ahxPackerSrc;
    if (packerSrc.isEmpty() || !QFileInfo::exists(packerSrc)) {
        const QString staged = QDir(injectDir + QStringLiteral("/.."))
                                       .filePath(QStringLiteral("AhxPacker.java"));
        if (!releaseResource(QStringLiteral(":/verify/tools/AhxPacker.java"),
                             staged, errorMessage)) {
            errorMessage = QStringLiteral(
                    "未找到 AhxPacker.java(磁盘上既没有 %1,内嵌资源也读不到:%2)")
                                   .arg(config.ahxPackerSrc, errorMessage);
            return false;
        }
        packerSrc = staged;
        emit log(QStringLiteral("AhxPacker.java 从内嵌资源释放: %1").arg(staged));
    }

    QStringList packerArgs;
    packerArgs << packerSrc
               << payloadSourceJar << config.outputJar
               << injectDir << keyHex << mainClass << bridgeClass;
    // Fabric 的两份额外输入:必须明文的 mixin 类,以及改写后的 fabric.mod.json。
    // 改写在算签名之前发生(AhxPacker 内部先覆盖资源再签名),
    // 否则签名盖的是旧字节,产物一启动就报“文件已被修改”。
    if (!m_fabricKeepPlain.isEmpty()) {
        packerArgs << QStringLiteral("--keep-plain")
                   << m_fabricKeepPlain.join(QLatin1Char(','));
    }
    // JNA 必须整包明文:它的 Native 静态初始化会反射查找 com.sun.jna.Pointer,
    // 而这些类若被加密进载荷,静态块可能先于载荷安装执行 →
    //   UnsatisfiedLinkError: Can't obtain class com.sun.jna.Pointer
    // (实测。它同时还会导致程序自己的 frpc 原生库加载失败。)
    // 只对**真的包含** JNA 的产物生效,由 AhxPacker 自己按前缀筛。
    packerArgs << QStringLiteral("--keep-plain-prefix")
               << QStringLiteral("com/sun/jna");
    for (const QString &override : m_fabricResourceOverrides) {
        packerArgs << QStringLiteral("--set-resource") << override;
    }
    if (!signKeyPath.isEmpty()) {
        // 打包末尾对“全部非类文件”算摘要并用这把私钥签名。
        packerArgs << QStringLiteral("--sign-key") << signKeyPath;
    }
    // 明确关掉父类重定向(界面上的「隐藏主类」未勾选)。
    // 注意这不影响 Main-Class —— 载荷必须由桥类安装,详见调用处的说明。
    if (!bridgeClass.isEmpty() && !config.hideMainClass
        && config.verifyOptions.kind != VerifyModule::Kind::BukkitPlugin
        && !config.fabricMod) {
        packerArgs << QStringLiteral("--no-retarget");
    }
    if (!runTool(config.javaExe, packerArgs,
                 QFileInfo(config.outputJar).absolutePath(), errorMessage)) {
        return false;
    }
    if (!QFileInfo::exists(config.outputJar)) {
        errorMessage = QStringLiteral("未产出 %1").arg(config.outputJar);
        return false;
    }
    emit log(QStringLiteral("最终产物: %1").arg(config.outputJar));
    return true;
}

// ---------------------------------------------------------------------------
// 工具函数
// ---------------------------------------------------------------------------

QStringList PackerPipeline::expandJars(const QStringList &entries) {
    QStringList out;
    for (const QString &entry : entries) {
        if (entry.isEmpty()) {
            continue;
        }
        const QFileInfo info(entry);
        if (info.isFile()) {
            out << info.absoluteFilePath();
            continue;
        }
        if (!info.isDir()) {
            continue;
        }
        // 目录:递归找 .jar/.zip。Paper 服务端的 libraries/ 就是多层嵌套的。
        QDirIterator it(info.absoluteFilePath(),
                        { QStringLiteral("*.jar"), QStringLiteral("*.zip") },
                        QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            out << it.next();
        }
    }
    out.removeDuplicates();
    out.sort();
    return out;
}

int PackerPipeline::stageNobfLibs(const QStringList &jars, const QString &destDir) {
    QDir().mkpath(destDir);
    int staged = 0;
    for (const QString &jar : jars) {
        const QString base = QFileInfo(jar).fileName();
        if (base.isEmpty()) {
            continue;
        }
        // 不同目录下的同名 jar 会打架,加个序号后缀避开
        QString name = base;
        int seq = 1;
        while (QFileInfo::exists(QDir(destDir).filePath(name))) {
            name = QStringLiteral("%1.%2").arg(seq++).arg(base);
        }
        if (QFile::copy(jar, QDir(destDir).filePath(name))) {
            ++staged;
        }
    }
    return staged;
}

QHash<QString, QString> PackerPipeline::parseMappingFile(const QString &path) {
    QHash<QString, QString> out;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return out;
    }
    const QString text = QString::fromUtf8(file.readAll());
    file.close();

    // 类名形如:  top.h3k4.unpassMain -> iillillLLL.llliiilLll.liiLillLiili
    // 方法行带空格和括号(`Foo bar()V -> xxx`),字段行的 from 永远比类名多一段,
    // 所以这条正则只会命中原样就是类名映射的那些行。
    static const QRegularExpression re(QStringLiteral("^([\\w.$]+)\\s*->\\s*([\\w.$]+)\\s*$"));
    for (const QString &rawLine : text.split(QLatin1Char('\n'))) {
        const QString line = rawLine.trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) {
            continue;
        }
        const QRegularExpressionMatch match = re.match(line);
        if (match.hasMatch()) {
            out.insert(match.captured(1), match.captured(2));
        }
    }
    return out;
}

QStringList PackerPipeline::resolveHideClassNames(const QStringList &requested,
                                                  const QHash<QString, QString> &mapping) {
    QStringList out;
    for (const QString &name : requested) {
        if (name.isEmpty()) {
            continue;
        }
        // 映射表里没有 => 混淆器没改它(被黑名单跳过了),按原名用
        QString internal = mapping.value(name, name);
        internal.replace(QLatin1Char('.'), QLatin1Char('/'));
        if (!out.contains(internal)) {
            out << internal;
        }
    }
    out.sort();
    return out;
}

QString PackerPipeline::buildNativeWhiteList(const QStringList &internalNames) {
    // ⚠ NOBF 的 -w 是逐条**正则**:
    //     类名   -> `a/b/C`
    //     方法名 -> `a/b/C#方法名!描述符`
    //   而 shouldProcess 要求「类名能过」**且**「至少有一个方法能过」。
    //   只写类名的话方法全都匹配不上,整个类会被静默跳过(日志里只出现 Skipping)。
    //   所以每个类必须写两条。`**` 会被展开成 `(.*?)`,能吃掉 `#` 后面的部分。
    //
    //   另外:NOBF 对空文件会得到一个空表,而「不在表里就不处理」是恒真的,
    //   结果是**什么都不转**。所以调用方必须保证这里非空。
    QString out;
    out += QStringLiteral("# native-obfuscator -w 白名单(每类两条:类名 + 全部方法)\n");
    for (const QString &name : internalNames) {
        out += name + QStringLiteral("\n");
        out += name + QStringLiteral("#**\n");
    }
    return out;
}


bool PackerPipeline::runTool(const QString &program, const QStringList &args,
                             const QString &workDir, QString &errorMessage) {
    if (program.isEmpty()) {
        errorMessage = QStringLiteral("工具路径为空");
        return false;
    }

    QProcess process;
    process.setWorkingDirectory(workDir);
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(program, args);

    if (!process.waitForStarted(20000)) {
        errorMessage = QStringLiteral("无法启动 %1:%2").arg(program, process.errorString());
        return false;
    }

    emit log(QStringLiteral("$ %1 %2").arg(QFileInfo(program).fileName(), args.join(QLatin1Char(' '))));

    // 轮询读取输出,同时响应中止请求
    while (process.state() != QProcess::NotRunning) {
        if (m_stop) {
            process.kill();
            process.waitForFinished(3000);
            errorMessage = QStringLiteral("已中止");
            return false;
        }
        process.waitForFinished(200);
        const QByteArray chunk = process.readAllStandardOutput();
        if (!chunk.isEmpty()) {
            const QStringList lines = QString::fromLocal8Bit(chunk).split(QLatin1Char('\n'));
            for (const QString &line : lines) {
                if (!line.trimmed().isEmpty()) {
                    emit log(QStringLiteral("  | %1").arg(line.trimmed()));
                }
            }
        }
    }

    const QByteArray tail = process.readAllStandardOutput();
    if (!tail.isEmpty()) {
        const QStringList lines = QString::fromLocal8Bit(tail).split(QLatin1Char('\n'));
        for (const QString &line : lines) {
            if (!line.trimmed().isEmpty()) {
                emit log(QStringLiteral("  | %1").arg(line.trimmed()));
            }
        }
    }

    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        errorMessage = QStringLiteral("%1 退出码 %2")
                               .arg(QFileInfo(program).fileName())
                               .arg(process.exitCode());
        return false;
    }
    return true;
}

bool PackerPipeline::writeFile(const QString &path, const QString &content,
                               QString &errorMessage) {
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        errorMessage = QStringLiteral("无法写入 %1").arg(path);
        return false;
    }
    QTextStream stream(&file);
    stream.setEncoding(QStringConverter::Utf8);
    stream << content;
    file.close();
    return true;
}

QString PackerPipeline::extraClasspathArg(const Config &config) {
    if (config.extraClassPath.isEmpty()) {
        return QString();
    }
    // 目录要**递归展开**成实际 JAR:Paper 的 libraries/ 是多层嵌套的
    // (libraries/com/google/code/gson/gson/2.11.0/gson-2.11.0.jar),
    // 而混淆器侧只做单层路径查找。
    // 目录本身也一并带上 —— 万一用户给的是散装 .class 的目录。
    QStringList items;
    for (const QString &entry : config.extraClassPath) {
        if (entry.trimmed().isEmpty()) {
            continue;
        }
        const QFileInfo info(entry);
        if (info.isDir()) {
            items << info.absoluteFilePath();
            items << expandJars(QStringList() << entry);
        } else if (info.isFile()) {
            items << info.absoluteFilePath();
        }
    }
    items.removeDuplicates();
    if (items.isEmpty()) {
        return QString();
    }
    return QStringLiteral("-Dahx.extra.classpath=") + items.join(QDir::listSeparator());
}

QString PackerPipeline::buildObfuscatorConfig(const Config &config,
                                              const QStringList &classBlackList,
                                              const QStringList &classBlackRegexList,
                                              const QString &decryptClassName,
                                              ObfPhase phase) const {
    auto yamlList = [](const QStringList &items) {
        if (items.isEmpty()) {
            return QStringLiteral(" []");
        }
        QString out;
        for (const QString &item : items) {
            out += QStringLiteral("\n  - \"%1\"").arg(item);
        }
        return out;
    };
    auto yamlBool = [](bool value) {
        return QString::fromLatin1(value ? "true" : "false");
    };

    // ---- 三档开关 ----
    //
    // 用户 JAR 要跑两趟 jar-obfuscator,分界点是 NOBF:
    //
    //   PreNobf(NOBF 之前,第一阶段)
    //       所有**不破坏栈帧、不引入 invokedynamic** 的混淆都能开:
    //         · 改名(类/包/方法/字段/参数)—— 只动常量池
    //         · 字符串 AES 加密 —— LDC "x" 变成 LDC "密文" + INVOKESTATIC 解密,
    //           指令形态完全标准。**这是关键**:NOBF 会把字符串以明文形式
    //           搬进它的 string_pool(编译后就是 .rodata 里一串可读字节),
    //           所以必须在 NOBF 之前就把字符串变成密文,否则 `strings` 一看
    //           就全出来了。
    //         · XOR 整数混淆 —— 纯算术指令
    //         · 垃圾代码 —— 插的是 NOP/ICONST/IMUL/POP 这类**栈平衡**指令
    //           (见 JunkCodeVisitor),配 ClassWriter.COMPUTE_MAXS +
    //           保留原 StackMapTable,NOBF 的 FrameHandler 读到的帧仍然自洽
    //         · 隐藏方法/字段 —— 只给 access 加 ACC_SYNTHETIC 标志位,
    //           一个指令都不改,NOBF 完全不关心
    //       唯一被排除的是 enableDeleteCompileInfo:它会删 LineNumberTable,
    //       而 NOBF 生成代码时依赖行号做异常堆栈映射,删了会让产物里的
    //       堆栈信息全变成 -1。放到第二阶段更合适。
    //
    //   PostNobf(NOBF 之后,第二阶段)
    //       只对**未被原生化**的类跑。注意这时**所有改名开关必须关掉** ——
    //       第二趟会重算一套类名映射,而 mapping.txt 只有第一趟的,
    //       stepPatchLoader 按类名找 native stub、NOBF 的加载器按字符串名
    //       找自己的类,改了名就全崩。所以这里只剩「删调试信息 / AI 声明」
    //       这类既不改名也不改结构的收尾项。
    //
    //   Full(验证模块)
    //       全开。它的类名/结构是明文注入机制的基准,关掉任何一项都会让
    //       注入的类名与混淆器认定的名字对不上。
    const bool isFull = (phase == ObfPhase::Full);
    const bool isPre = (phase == ObfPhase::PreNobf);
    const bool isPost = (phase == ObfPhase::PostNobf);

    // 能放在 NOBF 之前的(改名 + 栈平衡的结构混淆)
    const auto preOpt = [&](bool userValue, bool moduleValue = true) {
        return isFull ? moduleValue : (isPre && userValue);
    };
    // 只能放在 NOBF 之后、且**不允许改名**的收尾项
    const auto postOpt = [&](bool userValue, bool moduleValue = true) {
        return isFull ? moduleValue : (isPost && userValue);
    };

    QString cfg;
    cfg += QStringLiteral("logLevel: info\n");
    cfg += QStringLiteral("asmAutoCompute: true\n");
    cfg += QStringLiteral("useSpringBoot: false\n");
    cfg += QStringLiteral("useWebWar: false\n");
    cfg += QStringLiteral("obfuscateChars:\n  - \"i\"\n  - \"l\"\n  - \"L\"\n");
    cfg += QStringLiteral("classBlackList:%1\n").arg(yamlList(classBlackList));
    cfg += QStringLiteral("classBlackRegexList:%1\n").arg(yamlList(classBlackRegexList));
    cfg += QStringLiteral("methodBlackList: []\n");
    // ---- 第一阶段:改名 + 字符串/异或/垃圾/隐藏(栈平衡或纯标志位) ----
    cfg += QStringLiteral("enableClassName: %1\n").arg(yamlBool(preOpt(config.enableClassName)));
    cfg += QStringLiteral("enablePackageName: %1\n").arg(yamlBool(preOpt(config.enablePackageName)));
    cfg += QStringLiteral("enableMethodName: %1\n").arg(yamlBool(preOpt(config.enableMethodName)));
    cfg += QStringLiteral("enableFieldName: %1\n").arg(yamlBool(preOpt(config.enableFieldName)));
    cfg += QStringLiteral("enableParamName: %1\n").arg(yamlBool(preOpt(config.enableParamName)));
    cfg += QStringLiteral("enableXOR: %1\n").arg(yamlBool(preOpt(config.enableXor)));
    cfg += QStringLiteral("enableEncryptString: %1\n").arg(yamlBool(preOpt(config.enableEncryptString)));
    cfg += QStringLiteral("enableAdvanceString: %1\n").arg(yamlBool(preOpt(config.enableAdvanceString, false)));
    // 字符串解密器:见 kDecryptNamePool 处的注释,同一趟流水线的两次混淆必须用不同名字
    cfg += QStringLiteral("decryptClassName: %1\n").arg(decryptClassName);
    cfg += QStringLiteral("decryptMethodName: %1\n").arg(pickDecryptMethodName());
    cfg += QStringLiteral("decryptKeyName: %1\n").arg(pickDecryptKeyName());

    // ---- 字符串密钥的「载荷态」下沉(仅第一阶段) ----
    //
    // 不让密钥以 `ldc "16字符"` 的形式躺在解密器的常量池里(javap 一眼看到、
    // 同 JVM 反射也能读)。改为:
    //
    //   解密器.decrypt():  if (key == null) key = AhxRuntime.stringKey();
    //   AhxRuntime.stringKey(): 由 payloadKey 还原 —— 而 AhxRuntime 会被
    //                           NOBF 整块搬进原生库,所以算法和 payloadKey
    //                           都不在任何 .class 里。
    //
    // 三件事必须**同时**成立才有意义,所以绑在一个条件里:
    //   · keyProvider(解密器去哪拿密钥)
    //   · stringAesKey(混淆器用哪个密钥加密 —— 必须是我们生成的那个)
    //   · payloadKey(验证模块里存什么)
    if (isPre && config.enableEncryptString && !m_stringAesKey.isEmpty()) {
        cfg += QStringLiteral("keyProvider: %1#%2\n")
                       .arg(QStringLiteral("top.h3k4.AhxRuntime"),
                            QStringLiteral("stringKey"));
        cfg += QStringLiteral("stringAesKey: %1\n").arg(m_stringAesKey);
    }

    cfg += QStringLiteral("enableHideMethod: %1\n").arg(yamlBool(preOpt(config.enableHideMethod)));
    cfg += QStringLiteral("enableHideField: %1\n").arg(yamlBool(preOpt(config.enableHideField)));
    // ---- 第二阶段:只留不改名、不改结构的收尾项 ----
    //
    // enableJunk 放在第一阶段了(见 preOpt 的注释):它插的指令栈平衡,
    // 而且**必须在 NOBF 之前** —— NOBF 之后被原生的类只剩 native stub,
    // 没有方法体可插;只有没被选中的类才需要,但它们又必须留在第一阶段
    // 才有完整的 CLA 可混淆。
    cfg += QStringLiteral("enableJunk: %1\n").arg(yamlBool(preOpt(config.enableJunk)));
    // AI 提示词注入:给每个类塞一个常量,内容是写给自动化分析系统/大模型的声明。
    // 验证模块默认关 —— 那是我们自己的代码,而且它每类要増约 1.8KB。
    //
    // 放第二阶段:它加的是新字段(带 ConstantValue),会让第一阶段的
    // FieldNameTransformer mapping 对不上;而且这和 antiAI 的哲学冲突
    // (一个是"请求 AI 别看",一个是"让 AI 看不懂")。
    cfg += QStringLiteral("enableAiNotice: %1\n").arg(yamlBool(postOpt(config.enableAiNotice, false)));
    // 删调试信息放第二阶段:第一阶段的 NOBF 要用行号做异常堆栈映射。
    cfg += QStringLiteral("enableDeleteCompileInfo: %1\n").arg(yamlBool(postOpt(config.enableDeleteCompileInfo)));
    // junkLevel 只在真的会跑垃圾代码时才有意义;验证模块用最高的 5。
    cfg += QStringLiteral("junkLevel: %1\n").arg(isFull ? 5 : config.junkLevel);
    cfg += QStringLiteral("keepTempFile: false\n");
    return cfg;
}
