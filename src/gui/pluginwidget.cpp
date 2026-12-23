#include "pluginwidget.h"

#include <QComboBox>
#include <QDesktopServices>
#include <QFont>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QTextCursor>
#include <QTextEdit>
#include <QUrl>
#include <QVBoxLayout>

namespace relayer::gui {

PluginWidget::PluginWidget(QWidget* parent)
    : QWidget(parent)
{
    buildUi();

    connect(&m_host, &PluginHost::output, this, &PluginWidget::appendOutput);
    connect(&m_host, &PluginHost::progress, this, &PluginWidget::onProgress);
    connect(&m_host, &PluginHost::message, this, &PluginWidget::appendMessage);
    connect(&m_host, &PluginHost::runningChanged,
            this, &PluginWidget::onRunningChanged);

    connect(m_pluginCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &PluginWidget::onPluginChanged);
    connect(m_refreshButton, &QPushButton::clicked, this, &PluginWidget::refreshPlugins);
    connect(m_loadButton, &QPushButton::clicked, this, &PluginWidget::loadSelectedPlugin);
    connect(m_unloadButton, &QPushButton::clicked, this, &PluginWidget::unloadSelectedPlugin);
    connect(m_openDirButton, &QPushButton::clicked, this, &PluginWidget::openPluginDirectory);
    connect(m_functionList, &QListWidget::currentRowChanged,
            this, &PluginWidget::onFunctionSelected);
    connect(m_runButton, &QPushButton::clicked, this, &PluginWidget::executeFunction);
    connect(m_inputEdit, &QLineEdit::returnPressed, this, &PluginWidget::executeFunction);
    connect(m_stopButton, &QPushButton::clicked, this, &PluginWidget::terminateFunction);
    connect(m_clearButton, &QPushButton::clicked, this, &PluginWidget::clearOutput);

    refreshPlugins();
}

void PluginWidget::buildUi()
{
    auto* root = new QVBoxLayout(this);

    // 上侧：插件下拉框 + 操作按钮
    auto* topRow = new QHBoxLayout();
    topRow->addWidget(new QLabel(QStringLiteral("插件"), this));
    m_pluginCombo = new QComboBox(this);
    m_pluginCombo->setMinimumWidth(180);
    m_pluginCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    topRow->addWidget(m_pluginCombo, 1);

    m_refreshButton = new QPushButton(QStringLiteral("刷新"), this);
    m_loadButton = new QPushButton(QStringLiteral("加载"), this);
    m_unloadButton = new QPushButton(QStringLiteral("卸载"), this);
    m_openDirButton = new QPushButton(QStringLiteral("插件目录"), this);
    m_refreshButton->setToolTip(QStringLiteral("重新扫描可执行文件同级 plugins 目录"));
    m_openDirButton->setToolTip(QStringLiteral("打开 plugins 目录，将编译好的 DLL 放在此处"));
    topRow->addWidget(m_refreshButton);
    topRow->addWidget(m_loadButton);
    topRow->addWidget(m_unloadButton);
    topRow->addWidget(m_openDirButton);
    root->addLayout(topRow);

    // 下侧：函数列表 | 函数介绍 | 输入/输出
    auto* bodyRow = new QHBoxLayout();

    m_functionList = new QListWidget(this);
    m_functionList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_functionList->setMinimumWidth(140);
    bodyRow->addWidget(m_functionList, 1);

    auto* infoColumn = new QVBoxLayout();
    m_infoTitle = new QLabel(this);
    m_infoTitle->setWordWrap(true);
    m_descriptionView = new QTextEdit(this);
    m_descriptionView->setReadOnly(true);
    m_descriptionView->setPlaceholderText(QStringLiteral("点击左侧函数名查看介绍"));
    infoColumn->addWidget(m_infoTitle);
    infoColumn->addWidget(m_descriptionView, 1);
    m_progressLabel = new QLabel(QStringLiteral("进度：待执行"), this);
    m_progressLabel->setWordWrap(true);
    m_progressBar = new QProgressBar(this);
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(0);
    infoColumn->addWidget(m_progressLabel);
    infoColumn->addWidget(m_progressBar);
    bodyRow->addLayout(infoColumn, 2);

    auto* runColumn = new QVBoxLayout();
    auto* inputRow = new QHBoxLayout();
    m_inputEdit = new QLineEdit(this);
    m_inputEdit->setPlaceholderText(QStringLiteral("输入参数（UTF-8 文本）"));
    m_runButton = new QPushButton(QStringLiteral("执行"), this);
    m_stopButton = new QPushButton(QStringLiteral("终止"), this);
    m_clearButton = new QPushButton(QStringLiteral("清除"), this);
    inputRow->addWidget(m_inputEdit, 1);
    inputRow->addWidget(m_runButton);
    inputRow->addWidget(m_stopButton);
    inputRow->addWidget(m_clearButton);
    runColumn->addLayout(inputRow);

    m_outputView = new QTextEdit(this);
    m_outputView->setReadOnly(true);
    m_outputView->document()->setMaximumBlockCount(2000);
    QFont mono(QStringLiteral("Consolas"));
    mono.setStyleHint(QFont::Monospace);
    m_outputView->setFont(mono);
    runColumn->addWidget(m_outputView, 1);
    bodyRow->addLayout(runColumn, 3);

    root->addLayout(bodyRow, 1);
    updateControls();
}

int PluginWidget::currentPluginIndex() const
{
    return m_pluginCombo->currentData().toInt();
}

void PluginWidget::populateCombo(const QString& preferredPath)
{
    const auto& entries = m_host.entries();
    m_pluginCombo->blockSignals(true);
    m_pluginCombo->clear();
    int preferredIndex = -1;
    for (size_t i = 0; i < entries.size(); ++i) {
        const PluginEntry& entry = entries[i];
        m_pluginCombo->addItem(entry.displayName, static_cast<int>(i));
        const int itemIndex = static_cast<int>(i);
        if (!entry.compatible) {
            m_pluginCombo->setItemData(itemIndex,
                                       QStringLiteral("不可用：%1").arg(entry.error),
                                       Qt::ToolTipRole);
        } else {
            QString tip = QStringLiteral("%1\n%2").arg(entry.filePath, entry.description);
            if (!entry.version.isEmpty())
                tip += QStringLiteral("\n版本：%1").arg(entry.version);
            if (!entry.author.isEmpty())
                tip += QStringLiteral("\n作者：%1").arg(entry.author);
            m_pluginCombo->setItemData(itemIndex, tip, Qt::ToolTipRole);
        }
        if (entry.filePath == preferredPath)
            preferredIndex = itemIndex;
    }
    if (preferredIndex >= 0)
        m_pluginCombo->setCurrentIndex(preferredIndex);
    m_pluginCombo->blockSignals(false);

    onPluginChanged(m_pluginCombo->currentIndex());
}

void PluginWidget::refreshPlugins()
{
    const auto& entries = m_host.entries();
    const int idx = currentPluginIndex();
    const QString preferredPath = idx >= 0 && idx < static_cast<int>(entries.size())
            ? entries[static_cast<size_t>(idx)].filePath
            : QString();
    m_host.scan();
    populateCombo(preferredPath);
    updateControls();
}

void PluginWidget::populateFunctions()
{
    m_functionList->clear();
    const int idx = currentPluginIndex();
    const auto& entries = m_host.entries();
    if (idx < 0 || idx >= static_cast<int>(entries.size()))
        return;
    const PluginEntry& entry = entries[static_cast<size_t>(idx)];
    if (!entry.loaded)
        return;
    for (const RelayerPluginFunction& fn : entry.functions)
        m_functionList->addItem(QString::fromUtf8(fn.name));
    if (m_functionList->count() > 0)
        m_functionList->setCurrentRow(0);
}

void PluginWidget::showPluginInfo()
{
    const int idx = currentPluginIndex();
    const auto& entries = m_host.entries();
    if (idx < 0 || idx >= static_cast<int>(entries.size())) {
        m_infoTitle->clear();
        m_descriptionView->clear();
        return;
    }
    const PluginEntry& entry = entries[static_cast<size_t>(idx)];
    if (!entry.compatible) {
        m_infoTitle->setText(QStringLiteral("插件不可用"));
        m_descriptionView->setPlainText(entry.error);
        return;
    }
    m_infoTitle->setText(QStringLiteral("%1 %2").arg(entry.displayName, entry.version).trimmed());
    QString info = entry.description;
    if (!entry.author.isEmpty())
        info += QStringLiteral("\n\n作者：%1").arg(entry.author);
    if (!entry.loaded)
        info += QStringLiteral("\n\n状态：未加载，点击「加载」以读取功能函数列表。");
    m_descriptionView->setPlainText(info);
}

void PluginWidget::resetProgress(const QString& hint)
{
    m_progressReported = false;
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(0);
    m_progressLabel->setText(hint);
}

void PluginWidget::onPluginChanged(int)
{
    m_functionList->clear();
    m_inputEdit->setPlaceholderText(QStringLiteral("输入参数（UTF-8 文本）"));
    resetProgress(QStringLiteral("进度：待执行"));
    showPluginInfo();
    updateControls();
}

void PluginWidget::onFunctionSelected(int row)
{
    const int pluginIdx = currentPluginIndex();
    const auto& entries = m_host.entries();
    if (pluginIdx < 0 || pluginIdx >= static_cast<int>(entries.size()))
        return;
    const PluginEntry& entry = entries[static_cast<size_t>(pluginIdx)];
    if (row < 0 || row >= entry.functions.size()) {
        showPluginInfo();
        return;
    }
    const RelayerPluginFunction& fn = entry.functions[row];
    m_infoTitle->setText(QStringLiteral("%1 · %2")
                             .arg(entry.displayName, QString::fromUtf8(fn.name)));
    QString text = QStringLiteral("函数名：%1\n\n%2")
                       .arg(QString::fromUtf8(fn.name), QString::fromUtf8(fn.description));
    if (fn.usage && *fn.usage)
        text += QStringLiteral("\n\n输入格式：%1").arg(QString::fromUtf8(fn.usage));
    m_descriptionView->setPlainText(text);
    if (fn.usage && *fn.usage)
        m_inputEdit->setPlaceholderText(QString::fromUtf8(fn.usage));
    updateControls();
}

void PluginWidget::loadSelectedPlugin()
{
    const int idx = currentPluginIndex();
    QString error;
    if (!m_host.load(idx, &error)) {
        appendMessage(QStringLiteral("加载失败：%1").arg(error));
        QMessageBox::warning(this, QStringLiteral("加载插件"), error);
        updateControls();
        return;
    }
    populateFunctions();
    showPluginInfo();
    updateControls();
}

void PluginWidget::unloadSelectedPlugin()
{
    const int idx = currentPluginIndex();
    QString error;
    if (!m_host.unload(idx, &error)) {
        appendMessage(QStringLiteral("卸载失败：%1").arg(error));
        return;
    }
    m_outputView->clear();
    m_functionList->clear();
    m_inputEdit->clear();
    resetProgress(QStringLiteral("进度：待执行"));
    showPluginInfo();
    updateControls();
}

void PluginWidget::openPluginDirectory()
{
    QDesktopServices::openUrl(QUrl::fromLocalFile(m_host.pluginDirectory()));
}

void PluginWidget::executeFunction()
{
    const int pluginIdx = currentPluginIndex();
    const int fnRow = m_functionList->currentRow();
    const auto& entries = m_host.entries();
    if (pluginIdx < 0 || pluginIdx >= static_cast<int>(entries.size()) || fnRow < 0)
        return;
    const QString fnName = m_functionList->currentItem()->text();
    const QString input = m_inputEdit->text();
    resetProgress(QStringLiteral("进度：执行中…"));
    appendOutput(QStringLiteral("[执行] %1 | 输入：%2").arg(fnName, input));
    QString error;
    if (!m_host.runFunction(pluginIdx, fnRow, input, &error))
        appendMessage(QStringLiteral("无法执行：%1").arg(error));
    updateControls();
}

void PluginWidget::terminateFunction()
{
    appendMessage(QStringLiteral("正在请求终止当前插件函数…"));
    m_host.requestCancel();
}

void PluginWidget::clearOutput()
{
    if (m_outputView->document()->isEmpty())
        return;
    const auto result = QMessageBox::question(
            this,
            QStringLiteral("清除输出"),
            QStringLiteral("确定要清除输出框中的全部内容吗？此操作不可撤销。"),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);
    if (result != QMessageBox::Yes)
        return;
    m_outputView->clear();
    emit statusMessage(QStringLiteral("[插件] 已清除输出"));
}

void PluginWidget::appendOutput(const QString& text)
{
    QTextCursor cursor = m_outputView->textCursor();
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(text + QLatin1Char('\n'));
    m_outputView->setTextCursor(cursor);
    m_outputView->ensureCursorVisible();
}

void PluginWidget::appendMessage(const QString& text)
{
    appendOutput(QStringLiteral("[状态] %1").arg(text));
    emit statusMessage(QStringLiteral("[插件] %1").arg(text));
}

void PluginWidget::onProgress(int percent, const QString& text)
{
    m_progressReported = true;
    if (percent < 0) {
        m_progressBar->setRange(0, 0);  // 不确定进度（忙碌态）
    } else {
        m_progressBar->setRange(0, 100);
        m_progressBar->setValue(percent);
    }
    const QString label = text.isEmpty()
            ? (percent < 0 ? QStringLiteral("执行中…")
                           : QStringLiteral("%1%").arg(percent))
            : text;
    m_progressLabel->setText(QStringLiteral("进度：%1").arg(label));
}

void PluginWidget::onRunningChanged(bool running)
{
    if (!running && !m_progressReported)
        m_progressLabel->setText(QStringLiteral("进度：执行结束（插件未上报进度）"));
    updateControls();
}

void PluginWidget::updateControls()
{
    const int idx = currentPluginIndex();
    const auto& entries = m_host.entries();
    const bool valid = idx >= 0 && idx < static_cast<int>(entries.size());
    const PluginEntry* entry = valid ? &entries[static_cast<size_t>(idx)] : nullptr;
    const bool loaded = entry && entry->loaded;
    const bool running = m_host.isRunning();

    m_refreshButton->setEnabled(!running);
    m_loadButton->setEnabled(!running && entry && entry->compatible && !loaded);
    m_unloadButton->setEnabled(!running && loaded);
    m_openDirButton->setEnabled(!running);
    m_pluginCombo->setEnabled(!running);
    m_functionList->setEnabled(!running && loaded);
    m_inputEdit->setEnabled(!running && loaded);
    m_runButton->setEnabled(!running && loaded && m_functionList->currentRow() >= 0);
    m_stopButton->setEnabled(running);
}

} // namespace relayer::gui
