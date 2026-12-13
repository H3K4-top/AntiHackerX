#ifndef ANTIDECOMPILE_OPTIONS_H
#define ANTIDECOMPILE_OPTIONS_H

#include <QList>
#include <QString>
#include <QStringList>

/**
 * nullfuscator 的可选混淆项(31 个 pass 里去掉我们不走的那几个)。
 *
 * <p>为什么不直接暴露 hocon:用户不该为了勾一个"控制流平坦化"去手写配置文件。
 * 但也不能只给一个总开关 —— 这些 pass 的运行时开销差几个数量级,
 * {@code semanticCore} 和 {@code sourceStrip} 完全不是一回事。</p>
 *
 * <p>分组依据是**运行时开销**,不是功能类别。用户选的时候脑子里想的是
 * "会不会拖慢我的 mod",而不是"这属于控制流还是数据流"。</p>
 */
namespace AntiDecompileOptions {

/// 一项可选的混淆 pass
struct Pass {
    QString key;        ///< hocon 里的配置块名,例如 "flatten"
    QString title;      ///< 界面上显示的中文名
    QString detail;     ///< 悬停说明:做什么 + 开销
    /// 默认是否勾选。默认策略:零开销的全开,有开销的一律不勾 ——
    /// 宁可用户事后主动去开,也不要让他们在不知道的情况下踩到性能坑。
    bool onByDefault;
};

/// 一组 pass(界面上一个 QGroupBox)
struct Group {
    QString title;
    QString hint;       ///< 组说明(开销级别)
    QList<Pass> passes;
};

/**
 * 全部可选 pass,按运行时开销从低到高分组。
 *
 * <p>不含 classRenamer / methodRenamer / fieldRenamer / resourceRenamer ——
 * 改名由上游 jar-obfuscator 负责,这里再改一次会和它的 mapping 冲突,
 * 而桥类/运行时是按名字引用业务类的。</p>
 */
QList<Group> groups();

/// 默认勾选的 pass key 列表
QStringList defaultSelection();

/**
 * 生成 nullfuscator 的 hocon 配置。
 *
 * @param selected    选中的 pass key(其余一律写成 enabled: false)
 * @param exemptClass 额外豁免的类内部名(主类),可为空
 */
QString buildHocon(const QStringList &selected, const QString &exemptClass);

} // namespace AntiDecompileOptions

#endif // ANTIDECOMPILE_OPTIONS_H
