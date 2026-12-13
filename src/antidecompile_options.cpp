#include "antidecompile_options.h"

namespace AntiDecompileOptions {

QList<Group> groups() {
    QList<Group> gs;

    // ---- 零运行时开销 ----
    //
    // 这些改的都是"JVM 不读"的东西:调试信息、泛型签名、未知注解/属性。
    // 执行时 JVM 直接跳过,所以可以放心全开。
    {
        Group g;
        g.title = QStringLiteral("零开销 · 元数据");
        g.hint = QStringLiteral("改的是 JVM 不读的属性,执行时完全跳过。可全开。");
        g.passes = {
            { QStringLiteral("antiDecompiler"),
              QStringLiteral("畸形成员(反编译器崩)"),
              QStringLiteral("往类/字段/方法塞字节码合法但源码非法的构造。\n"
                             "JADX / CFR / Fernflower 解析到就抛异常。\n"
                             "运行时开销:0"),
              true },
            { QStringLiteral("antiDeobf"),
              QStringLiteral("非法泛型签名(毁 AST)"),
              QStringLiteral("塞入语法合法、语义非法的泛型签名。\n"
                             "效果:JADX 输出成百上千条\n"
                             "  Failed to parse method signature\n"
                             "  Field signature parse error\n"
                             "⚠ 会让 getGenericSuperclass() 这类泛型反射失效。\n"
                             "运行时开销:0"),
              true },
            { QStringLiteral("fileCrasher"),
              QStringLiteral("未知属性(崩老工具)"),
              QStringLiteral("追加合法的零长度未知属性。\n"
                             "JVM 忽略;简陋的 ZIP/class 解析器可能越界。\n"
                             "运行时开销:0"),
              true },
            { QStringLiteral("sourceStrip"),
              QStringLiteral("删调试信息"),
              QStringLiteral("删行号表、局部变量表、SourceFile。\n"
                             "副作用:混淆后的堆栈没有行号,自己也难排查。\n"
                             "运行时开销:0"),
              true },
            { QStringLiteral("recordMetadata"),
              QStringLiteral("擦除 record 元数据"),
              QStringLiteral("把 Java 14+ 的 record 组件元数据擦成普通类结构。\n"
                             "运行时开销:0"),
              false },
            { QStringLiteral("releaseHardening"),
              QStringLiteral("清构建元数据"),
              QStringLiteral("删 Maven 的 pom.properties、Fabric 描述等。\n"
                             "运行时开销:0"),
              true },
        };
        gs.append(g);
    }

    // ---- 低开销 ----
    {
        Group g;
        g.title = QStringLiteral("低开销 · 常量与跳转");
        g.hint = QStringLiteral("每次调用几纳秒,基本感觉不到。");
        g.passes = {
            { QStringLiteral("numberEncryption"),
              QStringLiteral("数字常量加密"),
              QStringLiteral("把整型常量换成运行时才算出来的代数恒等式。\n"
                             "layers 越大嵌套越深。\n"
                             "实测:几乎无感"),
              true },
            { QStringLiteral("mangledJump"),
              QStringLiteral("混淆跳转"),
              QStringLiteral("插入不透明谓词跳转(条件恒真/恒假)。\n"
                             "JIT 通常能直接消除,但静态分析要逐个求值。\n"
                             "实测:1 亿次循环 18ms → 425ms,有明显开销"),
              false },
            { QStringLiteral("flowSwitch"),
              QStringLiteral("switch 分发"),
              QStringLiteral("把线性代码路径改成 lookup/tableswitch 拓扑。\n"
                             "实测:几乎无感"),
              false },
            { QStringLiteral("safeControlFlow"),
              QStringLiteral("轻量控制流(level 1-3)"),
              QStringLiteral("保守的控制流混淆,不碰异常表。\n"
                             "比 flatten 轻得多。"),
              false },
            { QStringLiteral("integerReturn"),
              QStringLiteral("返回值混淆"),
              QStringLiteral("统一多个 return 到一个合成出口。\n"
                             "实测:几乎无感"),
              false },
        };
        gs.append(g);
    }

    // ---- 中开销 ----
    {
        Group g;
        g.title = QStringLiteral("中开销 · 控制流与字符串");
        g.hint = QStringLiteral("每次调用几十纳秒。热点方法上能感觉到。");
        g.passes = {
            { QStringLiteral("stringEncryption"),
              QStringLiteral("字符串加密(多态解密)"),
              QStringLiteral("每个字符串字面量换成按点滚动 XOR + 多态解密器。\n"
                             "比 jar-obfuscator 的强(StringFog 那类工具解不了)。\n"
                             "实测:1 亿次循环 18ms → 59ms"),
              false },
            { QStringLiteral("flatten"),
              QStringLiteral("控制流平坦化(Java 层)"),
              QStringLiteral("把方法体打散成 switch 状态机。\n"
                             "注意:我们自己的「控制流平坦化」是对**原生化后的\n"
                             "C++** 做的;这一项补的是**没被原生化**的类。\n"
                             "percent 控制比例。\n"
                             "实测:1 亿次循环 18ms → 88ms"),
              false },
            { QStringLiteral("exceptionReturn"),
              QStringLiteral("返回值走异常分发"),
              QStringLiteral("用捕获的控制流异常代替普通 return。\n"
                             "实测:1 亿次循环 18ms → 64ms"),
              false },
        };
        gs.append(g);
    }

    // ---- 高开销 ----
    {
        Group g;
        g.title = QStringLiteral("高开销 · 语义与引用");
        g.hint = QStringLiteral("显著影响性能。只对核心算法类开,别对热点循环开。");
        g.passes = {
            { QStringLiteral("semanticCore"),
              QStringLiteral("整数语义编码"),
              QStringLiteral("合格的方法从入口到返回都在编码域里运算。\n"
                             "⚠ 这是开销最大的一项 —— 只对真正的核心算法用。"),
              false },
            { QStringLiteral("semanticFabric"),
              QStringLiteral("Fabric 语义编码"),
              QStringLiteral("semanticCore 的 Fabric 变体,针对模组入口。"),
              false },
            { QStringLiteral("referenceHiding"),
              QStringLiteral("引用隐藏(invokedynamic)"),
              QStringLiteral("把 INVOKEVIRTUAL / INVOKESTATIC 换成加密的\n"
                             "invokedynamic。反编译器几乎无法还原调用目标。\n"
                             "实测:1 亿次循环 18ms → 56ms"),
              false },
            { QStringLiteral("fieldIndirection"),
              QStringLiteral("字段访问走 bridge"),
              QStringLiteral("所有字段读写改成生成的方法调用。"),
              false },
            { QStringLiteral("fieldPacking"),
              QStringLiteral("字段打包"),
              QStringLiteral("把实例的原始类型字段压进数组或位图。"),
              false },
            { QStringLiteral("crossClassDispersion"),
              QStringLiteral("跨类分散"),
              QStringLiteral("把业务逻辑搬到合成的辅助类里,打散调用链。\n"
                             "实测:1 亿次循环 18ms → 73ms"),
              false },
            { QStringLiteral("methodRelocation"),
              QStringLiteral("方法搬家"),
              QStringLiteral("把方法实现整体迁到别的载体类。"),
              false },
            { QStringLiteral("methodExtraction"),
              QStringLiteral("方法提取"),
              QStringLiteral("把方法体抽到合成的静态方法里。"),
              false },
        };
        gs.append(g);
    }

    // ---- 对抗分析工具 ----
    {
        Group g;
        g.title = QStringLiteral("对抗分析工具");
        g.hint = QStringLiteral("针对调试器 / AI 分析,不是给反编译器的。");
        g.passes = {
            { QStringLiteral("antiDebug"),
              QStringLiteral("反调试(运行时)"),
              QStringLiteral("注入运行期检测,对付 jdb / Java agent / instrumentation。\n"
                             "实测:1 亿次循环 18ms → 405ms —— 开销很大。"),
              false },
            { QStringLiteral("antiAI"),
              QStringLiteral("对抗 AI 分析"),
              QStringLiteral("用 Feistel 网络把常量串起来,并放假分支。\n"
                             "官方标注:实验性,可能不按预期工作。"),
              false },
        };
        gs.append(g);
    }

    return gs;
}

QStringList defaultSelection() {
    QStringList out;
    for (const Group &g : groups()) {
        for (const Pass &p : g.passes) {
            if (p.onByDefault) {
                out << p.key;
            }
        }
    }
    return out;
}

QString buildHocon(const QStringList &selected, const QString &exemptClass) {
    // 全部已知 pass —— 没选中的显式写 false。
    //
    // 为什么要显式关掉而不是省略:nullfuscator 的默认值来自它自己的
    // 内置 preset,省略一项不等于"关闭"。想要可预期的结果就只能全写。
    const QStringList allKeys = {
        QStringLiteral("antiDecompiler"), QStringLiteral("antiDeobf"),
        QStringLiteral("fileCrasher"), QStringLiteral("sourceStrip"),
        QStringLiteral("recordMetadata"), QStringLiteral("releaseHardening"),
        QStringLiteral("numberEncryption"), QStringLiteral("mangledJump"),
        QStringLiteral("flowSwitch"), QStringLiteral("safeControlFlow"),
        QStringLiteral("integerReturn"), QStringLiteral("stringEncryption"),
        QStringLiteral("flatten"), QStringLiteral("exceptionReturn"),
        QStringLiteral("semanticCore"), QStringLiteral("semanticFabric"),
        QStringLiteral("referenceHiding"), QStringLiteral("fieldIndirection"),
        QStringLiteral("fieldPacking"), QStringLiteral("crossClassDispersion"),
        QStringLiteral("methodRelocation"), QStringLiteral("methodExtraction"),
        QStringLiteral("antiDebug"), QStringLiteral("antiAI"),
    };

    QString s;

    // ---- 豁免 ----
    //
    // top/h3k4/* 是加壳器自己的运行时(桥类、时间守卫、版权提示、解密器),
    // 它们被明文注入、是进 JVM 的第一批类 —— 类文件一旦畸形就是
    // ClassFormatError。主类同理(在明文区,MANIFEST 直接指向它)。
    QStringList exempts;
    exempts << QStringLiteral("class{^top/h3k4/}");
    if (!exemptClass.trimmed().isEmpty()) {
        QString inner = exemptClass.trimmed();
        inner.replace(QLatin1Char('.'), QLatin1Char('/'));
        QString escaped;
        for (const QChar c : inner) {
            if (QStringLiteral(".^$|()[]{}*+?\\").contains(c)) {
                escaped += QLatin1Char('\\');
            }
            escaped += c;
        }
        exempts << QStringLiteral("class{^%1$}").arg(escaped);
    }
    s += QStringLiteral("defaults {\n  exempt = [\n");
    QStringList quoted;
    for (const QString &e : exempts) {
        quoted << QStringLiteral("    \"%1\"").arg(e);
    }
    s += quoted.join(QStringLiteral(",\n"));
    s += QStringLiteral("\n  ]\n}\n\n");

    // ---- 各 pass 的开关 ----
    for (const QString &k : allKeys) {
        const bool on = selected.contains(k);
        s += QStringLiteral("%1 { enabled: %2 }\n")
                     .arg(k, on ? QStringLiteral("true") : QStringLiteral("false"));
    }

    // ---- 几个关键参数 ----
    s += QStringLiteral("\n# ---- 参数 ----\n");
    s += QStringLiteral("numberEncryption { layers: 3 }\n");
    s += QStringLiteral("stringEncryption { type: POLYMORPHIC }\n");
    s += QStringLiteral("safeControlFlow { level: 3 }\n");
    s += QStringLiteral("flatten { percent: 30 }\n");
    s += QStringLiteral("referenceHiding { hidePercent: 35 }\n");
    s += QStringLiteral("semanticCore { percent: 30, maxMethods: 32 }\n");
    s += QStringLiteral("exceptionReturn { percent: 25 }\n");

    // ---- 预算 ----
    //
    // 这些 pass 会生成大量辅助方法(尤其 flatten / semanticCore /
    // crossClassDispersion)。预算给太紧会直接抛错退出,给太松又失去
    // 保护意义 —— "防的是产物失控膨胀",不是"防生成方法"。
    s += QStringLiteral("\nbudgets {\n"
                        "  jarGrowthAllowanceBytes: 524288\n"
                        "  classGrowthAllowance: 256\n"
                        "  methodGrowthAllowance: 4096\n"
                        "  instructionGrowthAllowance: 65536\n"
                        "  maxJarGrowthPercent: 400\n"
                        "  maxClassGrowthPercent: 100\n"
                        "  maxMethodGrowthPercent: 2000\n"
                        "  maxInstructionGrowthPercent: 2000\n"
                        "}\n");
    return s;
}

} // namespace AntiDecompileOptions
