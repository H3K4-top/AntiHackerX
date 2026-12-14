#ifndef PACKER_PIPELINE_H
#define PACKER_PIPELINE_H

#include <QObject>
#include <QString>
#include <QStringList>
#include <QHash>

#include "verify_module.h"

/**
 * 加壳流水线编排器。
 *
 * <p>按固定顺序调用一串外部工具,产出最终的加壳 JAR。全部通过 QProcess 调用外部
 * 程序完成,与 GPL 组件保持进程隔离(沿用 ObfuscatorController 的思路)。</p>
 *
 * <p><b>各步骤与顺序(顺序不能乱):</b></p>
 * <pre>
 *  1. 混淆用户 JAR            jar-obfuscator → user.jar + mapping
 *  2. 解析映射 → TARGET       用户主类改名后的新名字;同时算出选中类的新名字
 *  3. 释放验证模块源码 + 生成入口(注入密钥分片与 TARGET)
 *  4. javac 编译              --release 8 -proc:none
 *  5. 打包验证模块 JAR
 *  6. 混淆验证模块 JAR        入口类进 classBlackList(保名)
 *  7. NOBF 转 C++:验证模块    → native0
 *  8. NOBF 转 C++:选中的用户类 → native1(仅当用户勾选了要隐藏的类)
 *  9. zig 交叉编译 native 库   按目标平台产出 .so / .dll
 * 10. 修补两个 Loader 并回填 JAR
 * 11. AhxPacker:加密用户 JAR + 注入验证模块 + 改写 plugin.yml → 输出 JAR
 * </pre>
 *
 * <p><b>为什么"先混淆、后转 C++"</b>:转成 C++ 后,原生字符串池里存的是类名
 * (实测 {@code native_jvm.cpp} 里能找到 {@code top.h3k4.AgentGuard} 等),
 * 运行时按名字查类。先转再改名会让 native 代码找不到类。</p>
 *
 * <p><b>为什么跑两次 NOBF</b>:两次会各自生成一个 {@code nativeN/Loader} +
 * {@code nativeN/x64-*.so},靠 {@code --custom-lib-dir} 把它们钉在 native0 与
 * native1,互不干扰。若把用户类和模块合到一个 JAR 里跑一次,就得把选中类的
 * native stub 注入到应用类路径上 —— 而它引用的其他用户类是被加密进载荷的,
 * 应用类路径看不见,一调用就 NoClassDefFoundError。所以 stub 必须留在载荷里。</p>
 */
class PackerPipeline : public QObject {
    Q_OBJECT

public:
    /** 目标平台(决定 zig 交叉编译产出哪些原生库) */
    enum class Target {
        WindowsX64,
        LinuxX64,
        /// macOS:同时产出 Intel(x86_64)与 Apple Silicon(arm64)两份 dylib。
        ///
        /// 为什么两份都要:NOBF 的加载器按 os.arch 选库
        /// (aarch64 -> arm64,mac 其余 -> x86_64)。只出一份会让另一半
        /// 架构的 Mac 用户直接加载失败 —— 而这两类机器现在都很多。
        /// dylib 本身不大(实测 1.1MB),一起带上的代价很小。
        MacOS,
        Both
    };

    struct Config {
        // 输入 / 输出
        QString inputJar;
        QString outputJar;
        QString workDir;             // 中间产物目录

        /** 用户程序的原始主类全限定名(用于在改名映射里定位它的新名字) */
        QString originalMainClass;

        /** 要额外转成原生代码的用户类(原始全限定名,点分隔)。
         *  空列表 = 只对验证模块做原生化(旧行为)。
         *  这些类会被 NOBF 转成 native stub,而 stub 仍然留在加密载荷里,
         *  由 AhxClassLoader 加载,详见类注释。 */
        QStringList hideClasses;

        /** 额外的编译期类路径:服务端 JAR / Bukkit-API / libraries 目录。
         *
         *  为什么非要它:Bukkit 插件对服务端 API 是 provided 作用域,
         *  {@code org.bukkit.*} 根本不在插件 JAR 里。而验证模块的 Paper 入口
         *  要 {@code import org.bukkit.plugin.java.JavaPlugin} ——
         *  不给这一份就编不过。NOBF 转选中类时同样需要(算栈帧要解析父类)。
         *
         *  每个条目可以是 .jar 文件,也可以是目录(目录会被递归展开)。 */
        QStringList extraClassPath;

        // 外部工具
        QString javaExe;             // java
        QString javacExe;            // javac
        QString jarExe;              // jar
        QString javaHome;            // 用于定位 JNI 头文件
        QString zigExe;              // zig(交叉编译 C++)
        QString obfuscatorJar;       // jar-obfuscator-*-jar-with-dependencies.jar
        QString nobfJar;             // native-obfuscator.jar
        QString ahxPackerSrc;        // AhxPacker.java(用 java 单文件模式执行)
        QString ahxInjectSrc;        // AhxInject.java(把时间校验注入到每个业务类)
        QString asmJar;              // ASM 9.x(AhxInject 的唯一依赖)

        // ---- 控制流平坦化(IR 层, 走独立 opt 插件) ----
        //
        // 需要三件东西同时具备才生效, 缺任何一件就**自动跳过**(只打日志),
        // 不会让打包失败 —— 因为老用户机器上通常没有这些。
        QString optExe;              // LLVM 17 的 opt(必须与 zig 内嵌的 LLVM 同版)
        QString flaPlugin;           // AhxFlattening.so
        bool enableFlattening = false;  // 「VM 保护」勾选时置 true

        // ---- 反编译器对抗(第 9.5 步) ----
        //
        // 目的:即使有人把载荷解密、dump 出原始 .class,用 JADX / CFR /
        // Fernflower / JD-GUI 打开也基本读不出东西 —— 签名解析阶段就抛异常,
        // 源码被成百上千条 JADX WARN 注释淹没。
        //
        // 原理(都是 JVM **不读**的属性,所以零运行时开销):
        //   · Signature 属性填非法泛型签名 —— JVM 只用于泛型反射,执行时不看
        //   · 未知注解 / 零长度未知属性   —— JVM 加载时直接跳过
        //
        // 位置放在「回填原生库」之后、「加密与合并」之前:
        //   · 之后 —— NOBF 已经跑完,畸形签名不会影响它的字节码翻译
        //   · 之前 —— 业务类还是明文,加密成 p.dat 就再也改不了了
        bool enableAntiDecompile = false;
        /// 具体启用哪些 nullfuscator pass(见 AntiDecompileOptions)。
        /// 为空时用默认集合(零开销那一组)。
        QStringList antiDecompilePasses;
        /// nullfuscator-*.jar
        QString antiDecompileJar;
        /// 配置文件(anti-decompile.hocon)的落地路径
        QString antiDecompileConfig;

        // ---- 混淆分两阶段 ----
        //
        // 分界点是 NOBF。绝大多数混淆都在第一阶段(NOBF 之前)做完:
        //   · 改名        —— 只动常量池,NOBF 无感
        //   · 字符串 AES  —— 必须在这里:NOBF 会把字符串**明文**搬进它的
        //                    string_pool,编译后就是 .rodata 里一串可读字节,
        //                    跑 `strings` 一看就有。先加密就没了。
        //   · 异或/垃圾   —— 纯算术 / 栈平衡指令,NOBF 能正常翻译
        //   · 隐藏方法字段 —— 只给 access 加 ACC_SYNTHETIC,一个指令都不改
        //
        // 第二阶段(NOBF 之后、只对未原生的类)只剩删调试信息 / AI 声明,
        // 且**所有改名开关强制关闭** —— 第二趟会重算一套类名映射,而
        // mapping.txt 只有第一趟的,改了名 stepPatchLoader 就找不到 native
        // stub,NOBF 的加载器也找不到自己的类。

        // 防护配置
        VerifyModule::Options verifyOptions;

        /// 是否把时间校验方法注入到每个业务类的每个方法开头。
        ///
        /// 只有在开启时间限制时才生效(没开时间限制就没什么可校验的)。
        /// 关掉后只剩入口处的一次校验 —— 那种强度对一个开源加壳器来说
        /// 基本等于没有,所以默认开。
        bool injectTimeGuard = true;
        Target target = Target::Both;

        // 混淆选项。默认只开"性价比"最好的那几项 ——
        // 之前默认全开被发现"混淆过头":包名/方法名/字段名/参数名都改,
        // 与依赖反射、序列化、第三方库的插件极易撞车。
        bool enableClassName = true;          // 类名混淆(含引用修正)
        bool enablePackageName = false;       // 包名混淆
        bool enableMethodName = false;        // 方法名混淆
        bool enableFieldName = false;         // 字段名混淆
        bool enableParamName = false;         // 方法参数名混淆
        bool enableDeleteCompileInfo = false; // 删除编译调试信息
        bool enableEncryptString = true;      // 字符串 AES 加密 + 运行时解密
        bool enableAdvanceString = false;     // 字符串改为访问全局列表
        bool enableXor = false;               // 整型常数多重异或混淆
        bool enableJunk = true;               // 垃圾代码
        int junkLevel = 2;                    // 垃圾代码级别(默认 L2)
        bool enableHideMethod = true;         // IDEA 反编译时隐藏方法
        bool enableHideField = true;          // IDEA 反编译时隐藏字段
        bool enableAiNotice = false;          // AI 提示词注入(默认关:只是抬高成本)
        /** 目标程序形态相关:Fabric MOD 需要改写 fabric.mod.json。 */
        bool fabricMod = false;

        /**
         * 隐藏主类:让 MANIFEST 的 Main-Class 指向桥类,真实主类名不对外暴露。
         *
         * <p>关掉时(默认),Main-Class 保持为用户主类,由**它自己的 main()** 启动 ——
         * 这时载荷靠什么装?靠验证模块给主类插的桥,或者(普通 JAR)主类仍走
         * 原来的 main。保留这个开关的意义:</p>
         *
         * <ul>
         *   <li>开:真实主类被加密且名字不出现在 MANIFEST 里(保护更强);</li>
         *   <li>关:主类名可见,但**不会**因父类重定向而改变继承关系 ——
         *       Swing / GUI / 有真实父类的程序建议关掉。</li>
         * </ul>
         *
         * <p>注意:无论开关如何,有真实父类的主类都会自动降级(见 AhxPacker)。</p>
         */
        bool hideMainClass = true;
    };

    explicit PackerPipeline(QObject *parent = nullptr);

    /** 在后台线程启动流水线(立即返回)。同一实例同时只能跑一次。 */
    void startAsync(const Config &config);

    /** 请求中止;当前外部进程会被杀掉。 */
    void requestStop();

    bool isRunning() const { return m_running; }

    /** 用应用目录推导默认的工具路径(找不到的填空串) */
    static Config defaultConfig();

signals:
    /** 进入第 index 步(从 1 开始) */
    void staged(int index, int total, const QString &name);
    /** 子进程输出的一行 */
    void log(const QString &line);
    /** 全部结束 */
    void finished(bool ok, const QString &message);

private:
    void run(const Config &config);

    // 各步骤(返回 false 时 errorMessage 说明原因)

    /// 把时间校验注入到每个业务类的每个方法开头(原地改写 jarPath)。
    ///
    /// 必须在混淆之前调用:注入要通过 invokestatic 指向本类内新生成的
    /// 私有校验方法,混淆器后面会连同方法名一起重映射。
    bool stepInjectTimeGuard(const Config &config, const QString &jarPath,
                             QString &errorMessage);

    bool stepObfuscateUser(const Config &config, const QString &workDir,
                           QString &userJar, QString &mappingFile, QString &errorMessage);
    bool stepResolveTarget(const QString &mappingFile, const QString &originalMain,
                           QString &targetClass, QString &errorMessage);
    bool stepPrepareModule(const Config &config, const QString &targetClass,
                           const QStringList &payloadPackages,
                           const QString &tamperPubKeyHex,
                           QString &workDir, QString &keyHex,
                           QStringList &definerClasses, QString &errorMessage);

    /** 生成反篡改签名密钥对(ECDSA P-256)。
     *
     *  <p>公钥写进 {@code <buildDir>/ahx-sign.pub} 并回填给调用方(随后被当作
     *  字符串字面量烧进入口类);私钥留在 {@code <buildDir>/ahx-sign.key},
     *  只在最终打包时递给 AhxPacker,打包成功后由流水线删除。</p>
     *
     *  <p>为什么每份产物一对新钥匙:共用一把就意味着私钥要随工具分发到用户机器上,
     *  拿到它就能伪造签名 —— 等于没有签名。</p> */
    bool stepGenerateSignKey(const Config &config, const QString &buildDir,
                             QString &pubKeyHex, QString &errorMessage);
    /** 编译验证模块。
     *  @param definerClasses 各载荷包的定义器全限定名。编译完成后它们会被
     *        从 _classes 里**摘出来**存到 moduleDir/_definers,交给 run()
     *        在最后一步直接注入明文区 —— 绝不能进混淆器。 */
    bool stepCompileModule(const Config &config, const QString &moduleDir,
                           const QString &targetClass,
                           const QStringList &definerClasses, QString &moduleJar,
                           QString &errorMessage);
    bool stepObfuscateModule(const Config &config, const QString &moduleJar,
                             const QString &entryClass,
                             const QStringList &keepNames,
                             QString &obfJar, QString &errorMessage);
    /** 跑一次 NOBF:把 inputJar 里的部分/全部类转成 C++。
     *  @param nativeDirName native 包目录名。**每份产物随机**(见
     *                       packer_pipeline.cpp 的 randomNativeName),
     *                       否则 NOBF 会自己挑 native0,两份产物就会撞。
     *  @param loaderName    加载器类的简单名(默认 Loader 会让两份产物撞车 ——
     *                       合成隐藏类是 bootstrap 加载器里的全局名字)。
     *  @param hiddenName    合成隐藏类的简单名前缀(同上)。
     *  @param whiteList     空串 = 不传白名单(全部转换);
     *                       否则是逐条规则的文件,注意**空文件等于什么都不转**。 */
    bool stepNativeConvert(const Config &config, const QString &inputJar,
                           const QString &outDir, const QString &nativeDirName,
                           const QString &loaderName, const QString &hiddenName,
                           const QString &whiteList, const QString &libsDir,
                           const QStringList &blackList,
                           QString &cppDir, QString &nativeJar, QString &errorMessage);
    bool stepBuildNative(const Config &config, const QString &cppDir,
                         QString &errorMessage);

    /** 优化 NOBF 生成的 .cpp:跨方法直调 + 去掉每调用的固定开销。
     *
     *  <p>为什么需要这一步:NOBF 是**逐方法**翻译的,方法之间不做直接调用
     *  优化。一个 native 方法调另一个同库的 native 方法时,它生成的仍然是
     *  {@code env->CallStaticIntMethod(...)} —— 绕回 Java 层再用 JNI 反射
     *  调回来。再叠加每个方法入口都要做的
     *  {@code get_classloader_from_class()} 和
     *  {@code std::unordered_set<jobject> refs} 构造,单个方法调用的成本
     *  在 390ns 量级。对一个被循环调用的方法来说,这就是"慢得要死"。</p>
     *
     *  <p>实测(1 亿次循环调用一个 static int add(int,int)):</p>
     *  <pre>
     *    未优化              38.9 s
     *    + 免构造 refs        6.2 s   ← 本步实现的就这一项
     *    + 跨方法直调        22.7 s   ← 已写好但默认关闭(判据还不够稳)
     *  </pre>
     *
     *  <p>收益最大的是<b>每调用一次 {@code std::unordered_set<jobject> refs}
     * 的构造</b> —— 那是一次堆分配。纯算术方法根本不会往里放东西,所以只
     * 要函数体里没用过 refs 就把声明删掉。</p>
     *
     *  <p>做完之后产物必须还能正常跑 —— 任何一处改写失败都只跳过那一处,
     *  保持原样。这一步**绝不能**让打包失败。</p>
     */
    bool stepOptimizeNativeCpp(const Config &config, const QString &cppDir,
                               QString &errorMessage);

    /** 反编译器对抗:往字节码里塞畸形签名/未知属性(第 9.5 步)。
     *
     *  <p>必须在「回填原生库」之后、「加密与合并」之前:</p>
     *  <ul>
     *    <li>之后是因为 NOBF 已经跑完 —— 它按标准字节码翻译,喂给它畸形
     *        签名是在给自己找麻烦;</li>
     *    <li>之前是因为业务类这时还是明文,一旦 AES 加密进 {@code p.dat}
     *        就再也改不了了。</li>
     *  </ul>
     *
     *  <p>实测效果(41MB / 167 类的真实项目):JADX 输出 ~1000 条
     *  {@code Failed to parse method signature} / {@code Field signature
     *  parse error} / {@code Failed to parse class signature},反编译结果
     *  基本不可用;而 JVM 执行结果与原版逐字节一致。</p>
     *
     *  <p>排除规则:主类必须豁免(它在明文区,MANIFEST 直接指向它,一旦
     *  类文件畸形就是启动即崩)。{@code top/h3k4/*} 也豁免,防御性写法。</p>
     *
     *  <p>这一步失败**不算致命** —— 最坏情况只是没有反编译器对抗,
     *  产物照样能跑。</p>
     */
    bool stepAntiDecompile(const Config &config, const QString &jarPath,
                           const QString &mainClass, QString &errorMessage);

    /** 结构混淆:对「未被原生化」的类做垃圾指令 / 隐藏方法字段的混淆。
     *
     *  <p><b>为什么需要单独一步</b>:这类混淆会改变字节码结构(插垃圾指令破坏
     *  栈帧推断、插反射调用实现 hideMethod),而 native-obfuscator 是逐条指令
     *  翻译的 —— 它的 LdcHandler / FrameHandler / InsnHandler 都假设输入是
     *  javac 生成的规范形态,喂垃圾指令过去轻则生成低效 C++,重则直接抛
     *  RuntimeException 退场。所以必须挪到 NOBF **之后**。</p>
     *
     *  <p><b>为什么只对未原生化类做</b>:被选中的类在 NOBF 之后只剩 native
     *  stub(全是 {@code native} 声明 + 一个 registerNativesForClass),没有
     *  方法体可混淆;真正暴露在外的是没被选中的类。</p>
     *
     *  <p><b>为什么不能再跑一遍完整混淆</b>:第二次跑会重新算一套类名映射,
     *  而 {@code mapping.txt} 只有第一次的 —— 之后的步骤(stepPatchLoader 的
     *  路径解析、native stub 的类名引用)全都会对不上。所以这一趟必须把
     *  <b>所有改名开关关掉</b>(enableClassName / enablePackageName /
     *  enableMethodName / enableFieldName / enableParamName 全 false),
     *  只开 junk / hideMethod / hideField。</p>
     *
     *  <p>实现方式:把未原生化类抽成一个子 JAR → 对子 JAR 跑混淆 →
     *  用混淆后的副本覆盖回主 JAR 里对应的条目。</p>
     *
     *  <p>这一步失败**不算致命** —— 最坏情况只是结构混淆没生效,产物照样能跑。</p>
     *
     *  @param jarPath         载荷源(已含 NOBF 的 native stub),原地改写
     *  @param nativeClasses   已被原生化的类(内部名,斜杠分隔)。
     *                         这些类保持在 JAR 里不动。
     */
    bool stepStructObfuscate(const Config &config, const QString &jarPath,
                             const QStringList &nativeClasses,
                             QString &errorMessage);

    /** 从 JAR 里抽出满足条件的 .class,做成一个新 JAR。
     *
     *  @param includeClasses 要抽出的内部名(斜杠分隔);空 = 全部
     *  @param excludeClasses 要排除的内部名;优先于 include
     */
    bool extractSubJar(const Config &config, const QString &srcJar,
                       const QString &dstJar,
                       const QStringList &includeClasses,
                       const QStringList &excludeClasses,
                       QString &errorMessage);

    /** 用 subJar 里的条目覆盖 destJar 里的同名条目(不存在则追加)。
     *
     *  <p>jar 命令没有"更新单个条目"的能力,所以走:解包 dest → 覆盖 →
     *  重新打包。目录结构(META-INF/MANIFEST.MF)必须保留。</p>
     */
    bool mergeJarEntries(const Config &config, const QString &destJar,
                         const QString &subJar, QString &errorMessage);

    /** 并行把每个 .cpp 单独编成 .o。
     *
     *  <p>为什么不直接一条 `zig c++ a.cpp b.cpp ... -o lib.so`:那样 clang 在
     *  单个进程里**串行**编几百个文件 —— 只吃一个核(风扇狂转但很慢),而且
     *  在结束前一行输出都没有,用户完全看不出是在跑还是卡死。</p>
     *
     *  @param commonArgs 不含 -c / 输入 / 输出的公共参数
     *  @param objects    产出:编好的 .o 路径(顺序不保证)
     *  @param flatten    是否先转 bitcode 再做控制流平坦化。
     *                    单个文件失败时自动退回普通编译,不影响整体。
     */
    bool compileObjects(const Config &config, const QStringList &sources,
                        const QStringList &commonArgs, const QString &objDir,
                        const QString &label, bool flatten,
                        const QString &sourceRoot,
                        QStringList &objects, QString &errorMessage);

    bool stepPatchLoader(const Config &config, const QString &nativeDir,
                         QString &errorMessage);
    /** 最后一步:加密载荷 + 注入明文 + 写 plugin.yml / MANIFEST。
     *
     *  @param mainClass   真实插件主类(plugin.yml 的 main 保持指向它)。
     *                     Paper 必须能直接加载并实例化它。
     *  @param bridgeClass 插在真实主类与 JavaPlugin 之间的“桥”(见模板注释)。
     *                     打包器会把真实主类的父类改到它上面。 */
    bool stepFinalPack(const Config &config, const QString &payloadSourceJar,
                       const QString &injectDir, const QString &keyHex,
                       const QString &mainClass, const QString &bridgeClass,
                       const QString &signKeyPath, QString &errorMessage);

    /** 把 cppDir 下编好的 .so/.dll 放进 nativeN/ —— NOBF 的 Loader 是从 JAR 里
     *  取这个资源的,而它在编译之前就生成了,必然缺库。 */
    bool placeNativeLibs(const QString &cppDir, const QString &destNativeDir,
                         QString &errorMessage);

    // 工具函数
    bool runTool(const QString &program, const QStringList &args,
                 const QString &workDir, QString &errorMessage);
    bool writeFile(const QString &path, const QString &content, QString &errorMessage);

    /** 生成 jar-obfuscator 的 YAML 配置。
     *
     *  @param phase 混淆阶段(决定哪些开关允许开):
     *         - {@code PreNobf}: NOBF **之前**。能开一切「不破坏栈帧、
     *           不引入 invokedynamic」的混淆:改名、字符串 AES、异或、
     *           垃圾指令、隐藏方法字段。**字符串加密必须在这一步** ——
     *           NOBF 会把字符串明文搬进它的 string_pool(编译后就是
     *           .rodata 里可读字节),不在这一步加密就等于白搭。
     *         - {@code PostNobf}: NOBF **之后**,只对未原生的类跑。
     *           **所有改名开关强制关掉** —— 否则会重算一套新映射,
     *           mapping.txt 对不上,stepPatchLoader 和 NOBF 的加载器全崩。
     *           只剩删调试信息 / AI 声明这类收尾项。
     *         - {@code Full}: 验证模块专用,全开。
     */
    enum class ObfPhase { PreNobf, PostNobf, Full };

    QString buildObfuscatorConfig(const Config &config,
                                  const QStringList &classBlackList,
                                  const QStringList &classBlackRegexList,
                                  const QString &decryptClassName,
                                  ObfPhase phase) const;

    /** 把额外类路径递给混淆器:它靠这些 JAR 才能算出类型的公共父类。
     *
     *  <p>没有它们,ASM 的 getCommonSuperClass 只能退回 java/lang/Object ——
     *  对栈上的操作数这会让生成的栈帧与指令不匹配,产物一加载就是
     *  {@code VerifyError: Bad type on operand stack}。</p>
     *
     *  <p>返回空串表示没有可用条目(调用方应直接跳过这个参数)。</p> */
    static QString extraClasspathArg(const Config &config);

    /** 把用户勾选的原名翻译成混淆后的类内部名。
     *  映射表里没有的(被黑名单跳过的类)按原名处理 —— 混淆器没改它。 */
    static QStringList resolveHideClassNames(const QStringList &requested,
                                             const QHash<QString, QString> &mapping);
    /** 解析 jar-obfuscator 的 mapping.txt:`原始名 -> 混淆后名`(均为点分隔) */
    /** 生成 Fabric 入口接口的编译期存根(仅供 javac 用,不进产物) */
    bool prepareFabricStubs(const Config &config, const QString &moduleDir,
                            QString &classesDir, QString &errorMessage);
    static QHash<QString, QString> parseMappingFile(const QString &path);
    /** 把 extraClassPath 里的条目展开成实际存在的 .jar(目录递归展开) */
    static QStringList expandJars(const QStringList &entries);
    /** 把若干 jar 汇总到一个目录,给 NOBF 的 -l 用(它只接受目录)。
     *  返回实际放进去的 jar 数。-l 是可选优化,失败不应当让整个任务挂掉。 */
    int stageNobfLibs(const QStringList &jars, const QString &destDir);
    /** 给选中的类生成 NOBF 白名单。
     *  ⚠ NOBF 的规则是逐条正则:类名要精确匹配 `a/b/C`,方法名要匹配
     *  `a/b/C#方法名!描述符`。只写类名会让所有方法都匹配不上,
     *  而 NOBF 要求"至少有一个方法能过",结果是整个类被跳过。
     *  所以每个类必须写两条。 */
    static QString buildNativeWhiteList(const QStringList &internalNames);

    void abort(const QString &reason);

    volatile bool m_stop = false;
    volatile bool m_running = false;
    /** 用户 JAR 那次混淆所占用的「字符串解密器类名」。
     *  验证模块那次混淆必须避开它,否则两个 JAR 会各自生成一个同名但密钥不同的
     *  解密器类;而 AhxClassLoader 是父优先,用户类的字符串解密调用会被父加载器
     *  (模块)的同名类截胡,解出 null,见 stepObfuscateModule 的注释。 */
    QString m_userDecryptClass;

    /** 字符串解密的真实 AES_KEY(16 字符)。由 AntiHackerX 生成并
     *  通过 {@code stringAesKey} 传给 jar-obfuscator —— 不这么做就是混淆器
     *  自己随机的,我们拿不到,也就没法算「载荷态」。 */
    QString m_stringAesKey;

    /** AES_KEY 的「载荷态」。存进 {@code AhxRuntime.STRING_PAYLOAD_KEY},
     *  运行期由 {@code AhxRuntime.stringKey()} 还原出真实密钥。
     *
     *  为什么绕这一道:AhxRuntime 会被 NOBF 整块搬进原生库,所以算法和
     *  payloadKey 都不在任何 .class 里 —— 而解密器只需要调它一下。 */
    QList<int> m_stringPayloadKey;

    // ===== Fabric 专用(由 stepPrepareFabricMod 填,后面的步骤消费) =====

    /** 必须保持明文的类(内部名):mixin 类。
     *  Mixin 框架自己从 JAR 里按名字读字节,不走 Class.forName —— 加密了它就看不到。 */
    QStringList m_fabricKeepPlain;
    /** 必须冻结改名的类:mixin 类({@code mixins.json} 用字符串引用它们)
     *  与桥类({@code fabric.mod.json} 用字符串引用它)。 */
    QStringList m_fabricFrozen;
    /** 资源覆盖({@code entryPath=文件路径}),目前就一项:改写后的 fabric.mod.json。 */
    QStringList m_fabricResourceOverrides;

    /**
     * Fabric MOD 的打包前准备(在混淆用户 JAR **之前**调用)。
     *
     * <p>从输入 JAR 里读 {@code fabric.mod.json} 与所有 {@code *.mixins.json}:
     * 后者决定哪些类必须明文且冻结改名(第一阶段不重写 mixins.json,所以
     * mixin 类名只能冻结);前者被改写成只留一个指向桥类的 {@code preLaunch}
     * —— 原有的 {@code entrypoints} 整段抹掉,真实入口名不留痕迹。</p>
     *
     * @param bridgeClass 桥类全限定名({@code fabric.mod.json} 要写它)
     */
    bool stepPrepareFabricMod(const Config &config,
                              const QString &inputJar,
                              const QString &bridgeClass,
                              QString &errorMessage);
};

#endif // PACKER_PIPELINE_H
