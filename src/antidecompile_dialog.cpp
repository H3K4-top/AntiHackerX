#include "antidecompile_dialog.h"
#include "antidecompile_options.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QVBoxLayout>

AntiDecompileDialog::AntiDecompileDialog(const QStringList &selected, QWidget *parent)
    : QDialog(parent) {
    setWindowTitle(QStringLiteral("反编译器对抗 —— 选择要启用的混淆项"));
    resize(760, 640);

    auto *root = new QVBoxLayout(this);

    auto *intro = new QLabel(
            QStringLiteral(
                    "由 <b>nullfuscator</b> 提供。按 <b>运行时开销</b> 分组 —— "
                    "「零开销」那组改的是 JVM 不读的属性,执行时完全跳过,可以全开;<br>"
                    "下面的组会影响性能,只对真正核心的类开,别对热点循环开。"),
            this);
    intro->setWordWrap(true);
    intro->setTextFormat(Qt::RichText);
    root->addWidget(intro);

    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *host = new QWidget();
    auto *hostLayout = new QVBoxLayout(host);

    const QStringList defaults = AntiDecompileOptions::defaultSelection();

    for (const AntiDecompileOptions::Group &g : AntiDecompileOptions::groups()) {
        auto *box = new QGroupBox(g.title, host);
        auto *inner = new QVBoxLayout(box);

        auto *hint = new QLabel(g.hint, box);
        hint->setStyleSheet(QStringLiteral("QLabel { color: #666; }"));
        hint->setWordWrap(true);
        inner->addWidget(hint);

        for (const AntiDecompileOptions::Pass &p : g.passes) {
            auto *cb = new QCheckBox(p.title, box);
            cb->setToolTip(p.detail);
            // 勾选状态优先用调用方传进来的(用户上次的选择),
            // 没传过就用默认值。
            cb->setChecked(selected.contains(p.key)
                                   || (selected.isEmpty() && defaults.contains(p.key)));
            inner->addWidget(cb);
            m_checks.insert(p.key, cb);
        }
        hostLayout->addWidget(box);
    }
    hostLayout->addStretch();

    scroll->setWidget(host);
    root->addWidget(scroll, 1);

    // ---- 快捷按钮 ----
    auto *quick = new QHBoxLayout();
    auto *btnZero = new QPushButton(QStringLiteral("只选零开销"), this);
    auto *btnAll = new QPushButton(QStringLiteral("全选"), this);
    auto *btnNone = new QPushButton(QStringLiteral("全不选"), this);
    quick->addWidget(btnZero);
    quick->addWidget(btnAll);
    quick->addWidget(btnNone);
    quick->addStretch();
    root->addLayout(quick);

    connect(btnZero, &QPushButton::clicked, this, [this] {
        const QStringList d = AntiDecompileOptions::defaultSelection();
        for (auto it = m_checks.constBegin(); it != m_checks.constEnd(); ++it) {
            it.value()->setChecked(d.contains(it.key()));
        }
    });
    connect(btnAll, &QPushButton::clicked, this, [this] {
        for (auto *cb : m_checks) {
            cb->setChecked(true);
        }
    });
    connect(btnNone, &QPushButton::clicked, this, [this] {
        for (auto *cb : m_checks) {
            cb->setChecked(false);
        }
    });

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel,
                                         this);
    root->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
}

QStringList AntiDecompileDialog::selected() const {
    QStringList out;
    for (auto it = m_checks.constBegin(); it != m_checks.constEnd(); ++it) {
        if (it.value()->isChecked()) {
            out << it.key();
        }
    }
    out.sort();
    return out;
}

QStringList AntiDecompileDialog::loadSaved() {
    QSettings settings;
    return settings.value(QStringLiteral("ui/antiDecompilePasses")).toStringList();
}

void AntiDecompileDialog::save(const QStringList &keys) {
    QSettings settings;
    settings.setValue(QStringLiteral("ui/antiDecompilePasses"), keys);
}
