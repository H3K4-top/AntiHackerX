#ifndef ANTIDECOMPILE_DIALOG_H
#define ANTIDECOMPILE_DIALOG_H

#include <QDialog>
#include <QHash>
#include <QStringList>

class QCheckBox;

/**
 * nullfuscator 的混淆项选择对话框。
 *
 * <p>28 个 pass 平铺在一个列表里没法看,所以按运行时开销分组 ——
 * 用户关心的是"会不会拖慢我的 mod",不是"这属于控制流还是数据流"。</p>
 */
class AntiDecompileDialog : public QDialog {
    Q_OBJECT
public:
    explicit AntiDecompileDialog(const QStringList &selected, QWidget *parent = nullptr);

    /// 当前勾选的 pass key(已排序)
    QStringList selected() const;

    /// 上次保存的选择;没保存过返回空(调用方据此回退到默认值)
    static QStringList loadSaved();

    /// 记住这次的选择
    static void save(const QStringList &keys);

private:
    QHash<QString, QCheckBox *> m_checks;
};

#endif // ANTIDECOMPILE_DIALOG_H
