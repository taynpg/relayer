#include "pluginhost.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLibrary>
#include <QMetaObject>
#include <QThread>
#include <QTimer>

#include <utility>

namespace relayer::gui {

namespace {

// 用户点「终止」后给插件的协作退出宽限期；超时则强制终止线程并卸载插件。
constexpr int kForceTerminateMs = 3000;

template <typename Fn>
Fn resolveSymbol(QLibrary& lib, const char* name)
{
    return reinterpret_cast<Fn>(lib.resolve(name));
}

bool validateInfo(const RelayerPluginInfo* info, QString* error)
{
    if (!info) {
        if (error) *error = QStringLiteral("缺少 relayer_plugin_info() 返回的信息表");
        return false;
    }
    if (info->size < sizeof(RelayerPluginInfo)) {
        if (error) *error = QStringLiteral("插件信息结构体大小不匹配");
        return false;
    }
    if (info->abi_version != RELAYER_PLUGIN_ABI_VERSION) {
        if (error) *error = QStringLiteral("插件 ABI 版本 %1 与宿主 %2 不兼容")
                               .arg(info->abi_version)
                               .arg(RELAYER_PLUGIN_ABI_VERSION);
        return false;
    }
    if (!info->name || !*info->name) {
        if (error) *error = QStringLiteral("插件名为空");
        return false;
    }
    if (!info->functions || info->function_count == 0) {
        if (error) *error = QStringLiteral("插件没有导出任何功能函数");
        return false;
    }
    for (uint32_t i = 0; i < info->function_count; ++i) {
        const RelayerPluginFunction& fn = info->functions[i];
        if (!fn.name || !*fn.name || !fn.description || !fn.invoke) {
            if (error) *error = QStringLiteral("第 %1 个函数描述符不完整").arg(i + 1);
            return false;
        }
    }
    return true;
}

QString utf8OrEmpty(const char* text)
{
    return text ? QString::fromUtf8(text) : QString();
}

void copyInfoToEntry(PluginEntry& entry, const RelayerPluginInfo* info)
{
    entry.displayName = QString::fromUtf8(info->name);
    entry.version = utf8OrEmpty(info->version);
    entry.author = utf8OrEmpty(info->author);
    entry.description = utf8OrEmpty(info->description);
    entry.functions.clear();
    entry.functions.reserve(static_cast<qsizetype>(info->function_count));
    for (uint32_t i = 0; i < info->function_count; ++i)
        entry.functions.append(info->functions[i]);
}

} // namespace

PluginHost::PluginHost(QObject* parent)
    : QObject(parent)
{
    m_forceTimer = new QTimer(this);
    m_forceTimer->setSingleShot(true);
    connect(m_forceTimer, &QTimer::timeout, this, &PluginHost::forceTerminate);
}

PluginHost::~PluginHost()
{
    if (m_runningThread) {
        m_cancel.store(true, std::memory_order_release);
        m_forceTimer->stop();
        m_runningThread->terminate();
        m_runningThread->wait();
        m_runningThread = nullptr;
    }
    for (auto& entry : m_entries) {
        if (!entry.loaded)
            continue;
        if (entry.shutdown && !m_forced.load())
            entry.shutdown();
        if (entry.library)
            entry.library->unload();
    }
}

QString PluginHost::pluginDirectory() const
{
    return QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("plugins"));
}

int PluginHost::scan()
{
    if (isRunning())
        return static_cast<int>(m_entries.size());

    // 重新扫描前先释放已加载的插件，避免旧函数表悬空。
    for (size_t i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].loaded)
            unload(static_cast<int>(i));
    }
    m_entries.clear();

    QDir dir(pluginDirectory());
    if (!dir.exists() && !dir.mkpath(QStringLiteral("."))) {
        emit message(QStringLiteral("无法创建插件目录：%1").arg(dir.path()));
        return 0;
    }

    const QStringList filters = {
#ifdef _WIN32
        QStringLiteral("*.dll")
#else
        QStringLiteral("*.so")
#endif
    };
    const QStringList files = dir.entryList(filters, QDir::Files | QDir::Readable, QDir::Name);

    int compatibleCount = 0;
    for (const QString& fileName : files) {
        PluginEntry entry;
        entry.filePath = dir.filePath(fileName);

        QLibrary lib(entry.filePath);
        QString error;
        if (!lib.load()) {
            error = lib.errorString();
        } else {
            const auto abiFn = resolveSymbol<RelayerPluginAbiFn>(lib, "relayer_plugin_abi");
            const auto infoFn = resolveSymbol<RelayerPluginInfoFn>(lib, "relayer_plugin_info");
            if (!abiFn || !infoFn) {
                error = QStringLiteral("缺少必需的 C 导出符号");
            } else if (abiFn() != RELAYER_PLUGIN_ABI_VERSION) {
                error = QStringLiteral("ABI 版本 %1 与宿主 %2 不兼容")
                            .arg(abiFn()).arg(RELAYER_PLUGIN_ABI_VERSION);
            } else if (!validateInfo(infoFn(), &error)) {
                // error 已填
            } else {
                const RelayerPluginInfo* info = infoFn();
                entry.compatible = true;
                entry.displayName = QString::fromUtf8(info->name);
                entry.version = utf8OrEmpty(info->version);
                entry.author = utf8OrEmpty(info->author);
                entry.description = utf8OrEmpty(info->description);
                ++compatibleCount;
            }
            lib.unload();
        }

        if (!entry.compatible) {
            entry.error = error.isEmpty() ? QStringLiteral("未知错误") : error;
            entry.displayName = QFileInfo(fileName).completeBaseName()
                    + QStringLiteral("（不可用）");
        }
        m_entries.push_back(std::move(entry));
    }

    emit message(QStringLiteral("扫描插件目录：%1，发现 %2 个可用插件")
                     .arg(dir.path()).arg(compatibleCount));
    return compatibleCount;
}

bool PluginHost::load(int index, QString* error)
{
    if (index < 0 || index >= static_cast<int>(m_entries.size())) {
        if (error) *error = QStringLiteral("未选择插件");
        return false;
    }
    PluginEntry& entry = m_entries[static_cast<size_t>(index)];
    if (entry.loaded)
        return true;
    if (!entry.compatible) {
        if (error) *error = entry.error;
        return false;
    }

    auto lib = std::make_unique<QLibrary>(entry.filePath);
    if (!lib->load()) {
        if (error) *error = lib->errorString();
        return false;
    }

    const auto abiFn = resolveSymbol<RelayerPluginAbiFn>(*lib, "relayer_plugin_abi");
    const auto infoFn = resolveSymbol<RelayerPluginInfoFn>(*lib, "relayer_plugin_info");
    QString validationError;
    if (!abiFn || !infoFn || abiFn() != RELAYER_PLUGIN_ABI_VERSION
        || !validateInfo(infoFn(), &validationError)) {
        if (error) *error = validationError.isEmpty()
                ? QStringLiteral("插件符号校验失败") : validationError;
        lib->unload();
        return false;
    }

    const auto initFn = resolveSymbol<RelayerPluginInitFn>(*lib, "relayer_plugin_init");
    if (initFn && initFn() != 0) {
        if (error) *error = QStringLiteral("插件初始化失败（relayer_plugin_init 返回非 0）");
        lib->unload();
        return false;
    }

    entry.library = std::move(lib);
    entry.shutdown = resolveSymbol<RelayerPluginShutdownFn>(*entry.library, "relayer_plugin_shutdown");
    copyInfoToEntry(entry, infoFn());
    entry.loaded = true;
    entry.error.clear();
    emit message(QStringLiteral("已加载插件：%1").arg(entry.displayName));
    return true;
}

bool PluginHost::unload(int index, QString* error)
{
    if (index < 0 || index >= static_cast<int>(m_entries.size())) {
        if (error) *error = QStringLiteral("未选择插件");
        return false;
    }
    if (isRunning()) {
        if (error) *error = QStringLiteral("插件正在执行，请先终止后再卸载");
        return false;
    }
    PluginEntry& entry = m_entries[static_cast<size_t>(index)];
    if (!entry.loaded)
        return true;

    if (entry.shutdown)
        entry.shutdown();
    entry.shutdown = nullptr;
    const bool ok = entry.library ? entry.library->unload() : true;
    entry.library.reset();
    entry.functions.clear();
    entry.loaded = false;
    if (!ok) {
        const QString msg = QStringLiteral("卸载 %1 时系统仍持有 DLL 引用，已释放函数表")
                                .arg(entry.displayName);
        if (error) *error = msg;
        emit message(msg);
    } else {
        emit message(QStringLiteral("已卸载插件：%1").arg(entry.displayName));
    }
    return true;
}

bool PluginHost::isRunning() const
{
    return m_running.load(std::memory_order_acquire);
}

bool PluginHost::runFunction(int pluginIndex, int functionIndex, const QString& input,
                             QString* error)
{
    if (isRunning()) {
        if (error) *error = QStringLiteral("已有函数正在执行");
        return false;
    }
    if (pluginIndex < 0 || pluginIndex >= static_cast<int>(m_entries.size())) {
        if (error) *error = QStringLiteral("未选择插件");
        return false;
    }
    PluginEntry& entry = m_entries[static_cast<size_t>(pluginIndex)];
    if (!entry.loaded || functionIndex < 0
        || functionIndex >= entry.functions.size()) {
        if (error) *error = QStringLiteral("请先加载插件并选择一个功能函数");
        return false;
    }

    m_cancel.store(false, std::memory_order_release);
    m_forced.store(false, std::memory_order_release);
    m_lastReturnCode.store(RELAYER_PLUGIN_ERR_FAILED);
    m_runningPluginIndex = pluginIndex;
    m_runningFunctionIndex = functionIndex;

    const QByteArray inputBytes = input.toUtf8();
    m_runningThread = QThread::create([this, pluginIndex, functionIndex, inputBytes]() {
        const RelayerPluginFunction& fn =
                m_entries[static_cast<size_t>(pluginIndex)].functions[functionIndex];
        RelayerPluginContext ctx{};
        ctx.size = sizeof(RelayerPluginContext);
        ctx.reserved = 0;
        ctx.input = inputBytes.constData();
        ctx.input_length = static_cast<size_t>(inputBytes.size());
        ctx.user_data = this;
        ctx.emit_output = &PluginHost::emitOutputCallback;
        ctx.is_cancelled = &PluginHost::isCancelledCallback;
        ctx.report_progress = &PluginHost::reportProgressCallback;

        int rc = RELAYER_PLUGIN_ERR_FAILED;
        try {
            rc = fn.invoke(&ctx);
        } catch (...) {
            rc = RELAYER_PLUGIN_ERR_FAILED;
            const char msg[] = "插件抛出异常，已由宿主捕获";
            emitOutputCallback(this, msg, sizeof(msg) - 1);
        }
        m_lastReturnCode.store(rc, std::memory_order_release);
    });

    connect(m_runningThread, &QThread::finished, this, &PluginHost::onThreadFinished);
    connect(m_runningThread, &QThread::finished, m_runningThread, &QObject::deleteLater);
    m_running.store(true, std::memory_order_release);
    emit runningChanged(true);
    m_runningThread->start();
    return true;
}

void PluginHost::requestCancel()
{
    if (!isRunning())
        return;
    m_cancel.store(true, std::memory_order_release);
    m_forceTimer->start(kForceTerminateMs);
}

void PluginHost::forceTerminate()
{
    if (!isRunning())
        return;
    m_forced.store(true, std::memory_order_release);
    emit message(QStringLiteral("插件未在 %1 秒内响应终止请求，将强制结束线程并卸载插件")
                     .arg(kForceTerminateMs));
    m_runningThread->terminate();
}

void PluginHost::onThreadFinished()
{
    m_runningThread = nullptr;
    m_running.store(false, std::memory_order_release);
    m_forceTimer->stop();

    const int pluginIndex = m_runningPluginIndex;
    const int functionIndex = m_runningFunctionIndex;
    const bool forced = m_forced.load(std::memory_order_acquire);
    const bool cancelled = m_cancel.load(std::memory_order_acquire);
    const int rc = m_lastReturnCode.load(std::memory_order_acquire);

    QString fnName;
    if (pluginIndex >= 0 && pluginIndex < static_cast<int>(m_entries.size())) {
        const PluginEntry& entry = m_entries[static_cast<size_t>(pluginIndex)];
        if (functionIndex >= 0 && functionIndex < entry.functions.size())
            fnName = QString::fromUtf8(entry.functions[functionIndex].name);
    }

    if (forced) {
        // 线程被强杀后 DLL 内部状态不可信，跳过 shutdown 直接卸载。
        unload(pluginIndex);
        emit message(QStringLiteral("已强制终止 %1，插件已卸载，需重新加载").arg(fnName));
    } else if (rc == RELAYER_PLUGIN_OK) {
        emit message(QStringLiteral("%1 执行完成").arg(fnName));
    } else if (cancelled || rc == RELAYER_PLUGIN_ERR_CANCELLED) {
        emit message(QStringLiteral("%1 已终止").arg(fnName));
    } else {
        emit message(QStringLiteral("%1 执行失败（返回码 %2）").arg(fnName).arg(rc));
    }

    emit runningChanged(false);
}

void PluginHost::emitOutputCallback(void* userData, const char* text, size_t length)
{
    auto* self = static_cast<PluginHost*>(userData);
    if (!self || !text || length == 0)
        return;
    const QByteArray bytes(text, static_cast<qsizetype>(length));
    QMetaObject::invokeMethod(self, [self, bytes]() {
        emit self->output(QString::fromUtf8(bytes));
    }, Qt::QueuedConnection);
}

int PluginHost::isCancelledCallback(void* userData)
{
    auto* self = static_cast<PluginHost*>(userData);
    return self && self->m_cancel.load(std::memory_order_acquire) ? 1 : 0;
}

void PluginHost::reportProgressCallback(void* userData, int percent,
                                        const char* text, size_t length)
{
    auto* self = static_cast<PluginHost*>(userData);
    if (!self)
        return;
    if (percent < -1)
        percent = -1;
    else if (percent > 100)
        percent = 100;
    const QByteArray bytes = (text && length > 0)
            ? QByteArray(text, static_cast<qsizetype>(length))
            : QByteArray();
    QMetaObject::invokeMethod(self, [self, percent, bytes]() {
        emit self->progress(percent, QString::fromUtf8(bytes));
    }, Qt::QueuedConnection);
}

} // namespace relayer::gui
