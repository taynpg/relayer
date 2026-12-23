#pragma once

#include "plugin_api.h"

#include <QObject>
#include <QString>
#include <QVector>
#include <atomic>
#include <memory>
#include <vector>

class QLibrary;
class QThread;
class QTimer;

namespace relayer::gui {

// 单个发现到的插件（宿主持有其 QLibrary 与函数表）
struct PluginEntry {
    QString filePath;
    QString displayName;
    QString version;
    QString author;
    QString description;
    QString error;                      // 非空表示加载/校验失败原因
    bool compatible = false;
    bool loaded = false;
    std::unique_ptr<QLibrary> library;
    QVector<RelayerPluginFunction> functions;   // 指向 DLL 内静态数据，仅 loaded 时有效
    RelayerPluginShutdownFn shutdown = nullptr;
};

// 纯 C 插件的宿主：扫描 plugins 目录、加载/卸载 DLL、在工作线程中执行函数。
// 与 relayer 的业务逻辑完全解耦，不引用任何 core/client 类型。
class PluginHost : public QObject
{
    Q_OBJECT

public:
    explicit PluginHost(QObject* parent = nullptr);
    ~PluginHost() override;

    // 扫描可执行文件同级 plugins/ 目录；返回发现的插件个数。
    // 会先卸载当前已加载的插件；正在执行时不会扫描。
    int scan();

    const std::vector<PluginEntry>& entries() const { return m_entries; }

    bool load(int index, QString* error = nullptr);
    bool unload(int index, QString* error = nullptr);
    bool isRunning() const;

    // 在独立工作线程中执行所选插件函数；同一时刻只允许一个任务。
    bool runFunction(int pluginIndex, int functionIndex, const QString& input,
                     QString* error = nullptr);
    // 请求协作取消；超过宽限期仍未返回则强制终止线程并卸载插件。
    void requestCancel();

    QString pluginDirectory() const;

signals:
    // 插件通过 emit_output 回调写回的文本（已切到 GUI 线程）
    void output(const QString& text);
    // 插件通过 report_progress 回调上报的进度（percent 为 0..100，-1 表示不确定进度）
    void progress(int percent, const QString& text);
    // 宿主自身的状态/错误提示
    void message(const QString& text);
    void runningChanged(bool running);

private:
    static void emitOutputCallback(void* userData, const char* text, size_t length);
    static int isCancelledCallback(void* userData);
    static void reportProgressCallback(void* userData, int percent,
                                       const char* text, size_t length);

    void onThreadFinished();
    void forceTerminate();

    std::vector<PluginEntry> m_entries;
    QThread* m_runningThread = nullptr;
    QTimer* m_forceTimer = nullptr;
    int m_runningPluginIndex = -1;
    int m_runningFunctionIndex = -1;

    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_cancel{ false };
    std::atomic<bool> m_forced{ false };
    std::atomic<int> m_lastReturnCode{ RELAYER_PLUGIN_ERR_FAILED };
};

} // namespace relayer::gui
