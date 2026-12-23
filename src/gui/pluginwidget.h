#pragma once

#include "pluginhost.h"

#include <QWidget>

class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QProgressBar;
class QPushButton;
class QTextEdit;

namespace relayer::gui {

// 固定的插件面板：上侧选择/加载/卸载插件，下侧依次为函数列表、函数介绍、
// 输入与输出区。插件只提供纯 C 计算函数，不参与界面布局。
class PluginWidget : public QWidget
{
    Q_OBJECT

public:
    explicit PluginWidget(QWidget* parent = nullptr);

signals:
    void statusMessage(const QString& message);

private slots:
    void onPluginChanged(int index);
    void onFunctionSelected(int row);
    void refreshPlugins();
    void loadSelectedPlugin();
    void unloadSelectedPlugin();
    void openPluginDirectory();
    void executeFunction();
    void terminateFunction();
    void clearOutput();
    void onProgress(int percent, const QString& text);
    void appendOutput(const QString& text);
    void appendMessage(const QString& text);
    void onRunningChanged(bool running);

private:
    void buildUi();
    void populateCombo(const QString& preferredPath = QString());
    void populateFunctions();
    void showPluginInfo();
    void updateControls();
    void resetProgress(const QString& hint);
    int currentPluginIndex() const;

    PluginHost m_host;

    QComboBox* m_pluginCombo = nullptr;
    QPushButton* m_refreshButton = nullptr;
    QPushButton* m_loadButton = nullptr;
    QPushButton* m_unloadButton = nullptr;
    QPushButton* m_openDirButton = nullptr;

    QListWidget* m_functionList = nullptr;
    QLabel* m_infoTitle = nullptr;
    QTextEdit* m_descriptionView = nullptr;
    QLabel* m_progressLabel = nullptr;
    QProgressBar* m_progressBar = nullptr;
    bool m_progressReported = false;

    QLineEdit* m_inputEdit = nullptr;
    QPushButton* m_runButton = nullptr;
    QPushButton* m_stopButton = nullptr;
    QPushButton* m_clearButton = nullptr;
    QTextEdit* m_outputView = nullptr;
};

} // namespace relayer::gui
