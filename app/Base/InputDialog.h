#pragma once

#include <QDialog>
#include <QInputDialog>
#include <QLineEdit>
#include <QString>
#include <QWidget>

namespace relayer::app {

// 把单行输入框撑到能看全一行文件名的宽度。
//
// 为什么需要：QInputDialog::getText 按**标签文本**算窗口宽度，"新名字"这种
// 三个字的标签只得到 200px（实测），稍长一点的文件名在输入框里就被截断，
// 用户看不到自己在改哪一段（2026-11-29 报的"重命名窗口太窄"）。
//
// 撑的是**输入框**的最小宽度，不是对话框的最小宽度：QInputDialog 给布局设了
// QLayout::SetFixedSize，窗口尺寸始终等于布局的 sizeHint，对话框自己的
// minimumWidth 会被它覆盖（实测设 560 只得 482）；而输入框的最小宽度是
// sizeHint 的来源，撑它就是撑窗口。
//
// 单独一个函数是为了让窗口级用例能只验尺寸、不弹模态框。
inline void widenTextInput(QInputDialog& dlg)
{
    if (auto* edit = dlg.findChild<QLineEdit*>(); edit != nullptr) {
        edit->setMinimumWidth(560);
    }
}

// 单行文本输入框（QInputDialog::getText 的替代）。
//
// 除了宽度，行为与静态版一致：选中全部文本（重命名时用户十有八九是直接
// 输新名字，省一次 Ctrl+A）。
//
// 头文件内联实现，省一份 .cpp：它要同时被 relayer 与 gui_widgets 两个目标
// 编进去，加源文件就得在 CMakeLists 里改两处。
inline QString askText(QWidget* parent, const QString& title, const QString& label, const QString& text, bool* ok = nullptr)
{
    QInputDialog dlg(parent);
    dlg.setInputMode(QInputDialog::TextInput);
    dlg.setWindowTitle(title);
    dlg.setLabelText(label);
    dlg.setTextValue(text);
    widenTextInput(dlg);
    if (auto* edit = dlg.findChild<QLineEdit*>(); edit != nullptr) {
        edit->selectAll();
    }

    const bool accepted = dlg.exec() == QDialog::Accepted;
    if (ok != nullptr) {
        *ok = accepted;
    }
    return accepted ? dlg.textValue() : QString();
}

}   // namespace relayer::app
