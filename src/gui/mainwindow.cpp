#include "mainwindow.h"

#include "MenuIcons.h"
#include "client_id.h"
#include "config_path.h"
#include "protocol.h"
#include "quick_check.h"

#include <algorithm>

#include <QAbstractItemView>
#include <QApplication>
#include <QBrush>
#include <QCheckBox>
#include <QComboBox>
#include <QColor>
#include <QGuiApplication>
#include <QScreen>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QSplitter>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QTextEdit>
#include <QVBoxLayout>

using namespace relayer::core;
using namespace relayer::client;

namespace relayer::gui {

namespace {

// Per-item verdict table for a batch rough comparison, so the user can tell
// exactly which entries matched and which ones did not.
class RoughCompareResultDialog : public QDialog
{
public:
    RoughCompareResultDialog(const QString& summary,
                             const QList<RoughCompareResult>& results,
                             QWidget* parent = nullptr)
        : QDialog(parent)
    {
        setWindowTitle(QStringLiteral("粗校验比对结果"));
        auto* layout = new QVBoxLayout(this);
        layout->addWidget(new QLabel(summary, this));

        auto* table = new QTableWidget(results.size(), 3, this);
        table->setHorizontalHeaderLabels({ QStringLiteral("项目"),
                                           QStringLiteral("结果"),
                                           QStringLiteral("说明") });
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setAlternatingRowColors(true);
        table->verticalHeader()->setVisible(false);
        table->setShowGrid(true);
        table->setGridStyle(Qt::SolidLine);
        // Make the row/column separators clearly visible in both light and
        // dark themes by following the palette's Mid role.
        table->setStyleSheet(QStringLiteral(
            "QTableView::item { border-right: 1px solid palette(mid); "
            "border-bottom: 1px solid palette(mid); }"
            "QHeaderView::section { border-right: 1px solid palette(mid); "
            "border-bottom: 1px solid palette(mid); }"));
        for (int row = 0; row < results.size(); ++row) {
            const RoughCompareResult& r = results.at(row);
            auto* label = new QTableWidgetItem(r.label.isEmpty() ? QStringLiteral("-") : r.label);
            auto* status = new QTableWidgetItem(r.status);
            auto* detail = new QTableWidgetItem(r.detail);
            for (QTableWidgetItem* item : { label, status, detail })
                item->setToolTip(r.detail);
            QColor color;
            if (r.status == QStringLiteral("一致"))
                color = QColor(0x1B, 0x8A, 0x4B);
            else if (r.status == QStringLiteral("不一致")
                     || r.status == QStringLiteral("校验失败"))
                color = QColor(0xC0, 0x39, 0x2B);
            else
                color = QColor(0xB7, 0x79, 0x1F);
            status->setForeground(QBrush(color));
            QFont bold = status->font();
            bold.setBold(true);
            status->setFont(bold);
            table->setItem(row, 0, label);
            table->setItem(row, 1, status);
            table->setItem(row, 2, detail);
            table->setRowHeight(row, 28);
        }
        table->setColumnWidth(0, 180);
        table->setColumnWidth(1, 90);
        table->horizontalHeader()->setStretchLastSection(true);
        layout->addWidget(table, 1);

        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::accept);
        layout->addWidget(buttons);

        resize(900, 260 + static_cast<int>(std::min<qsizetype>(results.size(), 12)) * 28);
    }
};

} // namespace

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent)
    , m_service(&m_client)
    , m_taskService(&m_client)
{
    setWindowTitle(QStringLiteral("relayer %1").arg(versionWithRevision()));
    buildUi();
    loadSettings();
    restoreWindowGeometry();

    connect(m_connectButton, &QPushButton::clicked, this, &MainWindow::connectToServer);
    connect(m_disconnectButton, &QPushButton::clicked, this, &MainWindow::disconnectFromServer);
    connect(m_refreshButton, &QPushButton::clicked, this, &MainWindow::refreshPeers);
    // A plain click only highlights the row; choosing a communication peer is
    // an explicit action via the context menu ("与它通信").
    connect(m_peerTable, &QTableWidget::customContextMenuRequested,
            this, &MainWindow::showPeerContextMenu);

    connect(&m_client, &RelayClient::connected, this, &MainWindow::onConnected);
    connect(&m_client, &RelayClient::disconnected, this, &MainWindow::onDisconnected);
    connect(&m_client, &RelayClient::peerListChanged, this, &MainWindow::onPeerListChanged);
    connect(&m_client, &RelayClient::envelopeReceived, this, &MainWindow::onEnvelopeReceived);
    connect(&m_client, &RelayClient::errorOccurred, this, &MainWindow::onError);
    connect(&m_client, &RelayClient::log, this, &MainWindow::onLog);

    connect(&m_client, &RelayClient::envelopeReceived,
            &m_service, &FileService::onEnvelopeReceived);
    connect(&m_client, &RelayClient::envelopeReceived,
            &m_taskService, &TaskService::onEnvelopeReceived);
    connect(&m_service, &FileService::log, this, &MainWindow::onLog);
    connect(&m_taskService, &TaskService::log, this, &MainWindow::onLog);
    // Queued so both quick-check task ids are registered before their results
    // arrive (a failed send emits taskUpdated synchronously inside submit()).
    connect(&m_taskService, &TaskService::taskUpdated,
            this, &MainWindow::onRoughCheckTaskFinished, Qt::QueuedConnection);
    connect(&m_service, &FileService::transferCreated,
            this, &MainWindow::onTransferCreated);
    connect(&m_service, &FileService::transferAccepted,
            this, &MainWindow::onTransferAccepted);
    connect(&m_service, &FileService::transferProgress,
            this, &MainWindow::onTransferProgress);
    connect(&m_service, &FileService::transferFileState,
            this, [this](const QUuid& id, const QString& path, int status,
                         quint64 done, quint64 total) {
                if (TransferDialog* dialog = m_dialogs.value(id))
                    dialog->updateFileState(path, status, done, total);
            });
    connect(&m_service, &FileService::transferFinished,
            this, &MainWindow::onTransferFinished);
    connect(&m_service, &FileService::conflictPrompt,
            this, &MainWindow::onConflictPrompt);
    // Batch path: one dialog with one row per same-name file. When this is
    // connected, FileService routes Ask conflicts here instead of the legacy
    // per-file prompt above (which stays for CLI/tests without a GUI).
    connect(&m_service, &FileService::conflictPromptBatch,
            this, &MainWindow::onConflictPromptBatch);
    // Cancellable wait dialog for the frame-sliced rough-check phase.
    connect(&m_service, &FileService::checkStarted,
            this, &MainWindow::onCheckStarted);
    connect(&m_service, &FileService::checkProgress,
            this, &MainWindow::onCheckProgress);
    connect(&m_service, &FileService::checkFinished,
            this, &MainWindow::onCheckFinished);
    connect(&m_service, &FileService::transferRejected, this, [this](const QString& reason) {
        QMessageBox::warning(this, QStringLiteral("无法开始传输"), reason);
    });

    updateControls();
}

void MainWindow::buildUi()
{
    auto* central = new QWidget(this);
    setCentralWidget(central);
    auto* rootLayout = new QVBoxLayout(central);
    rootLayout->setContentsMargins(0, 0, 0, 0);

    // Nested splitters with hidden handles, sized 2:3 (top:bottom) as in the
    // reference GUI. The window geometry itself is restored in loadSettings().
    m_rootSplit = new QSplitter(Qt::Vertical, central);
    m_rootSplit->setHandleWidth(0);
    rootLayout->addWidget(m_rootSplit);

    auto* topSplit = new QSplitter(Qt::Horizontal, m_rootSplit);
    topSplit->setHandleWidth(0);
    m_topSplit = topSplit;

    // --- connection panel -------------------------------------------------
    // Plain QWidget (no "连接" frame); kept at its minimum width by a zero
    // stretch factor on the left pane of topSplit.
    auto* connectionPanel = new QWidget(topSplit);
    auto* connectionLayout = new QVBoxLayout(connectionPanel);

    // Plain HBox rows, flush left. QFormLayout's label gutter was the blank
    // space to the left of ID; removing it keeps the panel narrow.
    auto* serverRow = new QHBoxLayout();
    serverRow->addWidget(new QLabel(QStringLiteral("服务器"), connectionPanel));
    m_serverCombo = new QComboBox(connectionPanel);
    m_serverCombo->setEditable(true);
    m_serverCombo->setMinimumWidth(88);
    m_serverCombo->setToolTip(
        QStringLiteral("可填 IP 或主机名（如 192.168.1.10、NAS、server.local）。\n"
                       "主机名由系统解析：.local（mDNS）需要系统安装相应解析器。"));
    if (auto* lineEdit = m_serverCombo->lineEdit())
        lineEdit->setPlaceholderText(QStringLiteral("IP 或主机名"));
    m_portSpin = new QSpinBox(connectionPanel);
    m_portSpin->setRange(1, 65535);
    m_portSpin->setValue(kDefaultPort);
    serverRow->addWidget(m_serverCombo, 3);
    serverRow->addWidget(m_portSpin, 1);
    connectionLayout->addLayout(serverRow);

    // ID lives in the settings dialog now; the connection panel only keeps
    // the optional token. It expands to fill the row, with 关于 Qt pinned right.
    m_tokenEdit = new QLineEdit(connectionPanel);
    m_tokenEdit->setEchoMode(QLineEdit::Password);
    m_tokenEdit->setPlaceholderText(QStringLiteral("口令（服务器启用认证时填写）"));
    auto* aboutButton = new QPushButton(QStringLiteral("关于 Qt"), connectionPanel);
    auto* credRow = new QHBoxLayout();
    credRow->addWidget(new QLabel(QStringLiteral("口令"), connectionPanel));
    credRow->addWidget(m_tokenEdit, 1);
    credRow->addWidget(aboutButton);
    connectionLayout->addLayout(credRow);
    connect(aboutButton, &QPushButton::clicked, this, &MainWindow::showAboutQt);

    // Peer list occupies the flexible middle area. ID is a fixed-width column
    // so the address column always keeps the remaining space (relayFile policy).
    m_peerTable = new QTableWidget(0, 2, connectionPanel);
    m_peerTable->setHorizontalHeaderLabels({ QStringLiteral("ID"), QStringLiteral("地址") });
    m_peerTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_peerTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_peerTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_peerTable->verticalHeader()->setVisible(false);
    m_peerTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Fixed);
    m_peerTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_peerTable->setColumnWidth(0, 104);
    m_peerTable->setContextMenuPolicy(Qt::CustomContextMenu);
    connectionLayout->addWidget(m_peerTable, 1);

    // The button row sits below the peer list (relayFile order).
    auto* buttons = new QHBoxLayout();
    m_connectButton = new QPushButton(QStringLiteral("连接"), connectionPanel);
    m_disconnectButton = new QPushButton(QStringLiteral("断开"), connectionPanel);
    m_refreshButton = new QPushButton(QStringLiteral("刷新"), connectionPanel);
    m_refreshButton->setToolTip(QStringLiteral("重新获取服务器的在线客户端列表（连接后可用）"));
    auto* settingsButton = new QPushButton(QStringLiteral("设置"), connectionPanel);
    buttons->addWidget(m_connectButton);
    buttons->addWidget(m_disconnectButton);
    buttons->addWidget(m_refreshButton);
    buttons->addStretch(1);
    buttons->addWidget(settingsButton);
    connectionLayout->addLayout(buttons);
    connect(settingsButton, &QPushButton::clicked, this, &MainWindow::showSettings);

    m_targetLabel = new QLabel(QStringLiteral("当前通信对象：未选择"), connectionPanel);
    connectionLayout->addWidget(m_targetLabel);

    // --- log + feature tabs -----------------------------------------------
    auto* tabs = new QTabWidget(topSplit);
    m_logView = new QTextEdit(tabs);
    m_logView->setReadOnly(true);
    tabs->addTab(m_logView, QStringLiteral("日志"));
    m_mappingWidget = new MappingWidget(&m_service, tabs);
    m_taskWidget = new TaskWidget(&m_taskService, tabs);
    m_pluginWidget = new PluginWidget(tabs);
    tabs->addTab(m_mappingWidget, QStringLiteral("对照"));
    tabs->addTab(m_taskWidget, QStringLiteral("后台任务"));
    tabs->addTab(m_pluginWidget, QStringLiteral("插件"));
    connect(m_mappingWidget, &MappingWidget::statusMessage,
            this, &MainWindow::onStatusMessage);
    connect(m_taskWidget, &TaskWidget::statusMessage,
            this, &MainWindow::onStatusMessage);
    connect(m_pluginWidget, &PluginWidget::statusMessage,
            this, &MainWindow::onStatusMessage);

    topSplit->addWidget(connectionPanel);
    topSplit->addWidget(tabs);
    // Connection panel takes only its minimum width; tabs get the rest.
    topSplit->setStretchFactor(0, 0);
    topSplit->setStretchFactor(1, 1);

    // Two instances of the same widget class; only the data source differs.
    auto* bottomSplit = new QSplitter(Qt::Horizontal, m_rootSplit);
    // Visible, grabbable handle so the two browsers can be resized by dragging.
    // setSizes below still starts them at an exact 1:1 split.
    bottomSplit->setHandleWidth(5);
    m_bottomSplit = bottomSplit;
    m_localBrowser = new FileBrowserWidget(FileBrowserWidget::Mode::Local, &m_service, bottomSplit);
    m_remoteBrowser = new FileBrowserWidget(FileBrowserWidget::Mode::Remote, &m_service, bottomSplit);
    bottomSplit->addWidget(m_localBrowser);
    bottomSplit->addWidget(m_remoteBrowser);
    // Drop minimum-size hints so the split is not skewed by each browser's
    // own content. Large equal sizes are then scaled by Qt to exact halves.
    m_localBrowser->setMinimumWidth(0);
    m_remoteBrowser->setMinimumWidth(0);
    bottomSplit->setCollapsible(0, false);
    bottomSplit->setCollapsible(1, false);
    bottomSplit->setStretchFactor(0, 1);
    bottomSplit->setStretchFactor(1, 1);
    bottomSplit->setSizes({ 100000, 100000 });

    // "访问目录" actions in the mapping table drive the sibling browsers.
    connect(m_mappingWidget, &MappingWidget::exploreLocal,
            m_localBrowser, &FileBrowserWidget::navigateTo);
    connect(m_mappingWidget, &MappingWidget::exploreRemote, this,
            [this](const QString& path, const QString& peerId) {
                if (!peerId.isEmpty() && peerId != m_remoteBrowser->peerId())
                    m_remoteBrowser->setPeerId(peerId);
                m_remoteBrowser->navigateTo(path);
            });
    connect(m_mappingWidget, &MappingWidget::roughCompareRequested, this,
            &MainWindow::launchRoughCompareBatch);

    m_rootSplit->addWidget(topSplit);
    m_rootSplit->addWidget(bottomSplit);
    // Bottom file browsers take 2/3 of the height; top takes 1/3.
    m_rootSplit->setStretchFactor(0, 1);
    m_rootSplit->setStretchFactor(1, 2);

    connect(m_localBrowser, &FileBrowserWidget::statusMessage,
            this, &MainWindow::onStatusMessage);
    connect(m_remoteBrowser, &FileBrowserWidget::statusMessage,
            this, &MainWindow::onStatusMessage);
    connect(m_localBrowser, &FileBrowserWidget::uploadRequested,
            this, &MainWindow::onUploadRequested);
    connect(m_remoteBrowser, &FileBrowserWidget::downloadRequested,
            this, &MainWindow::onDownloadRequested);
    connect(m_localBrowser, &FileBrowserWidget::roughCompareRequested, this,
            [this](const QString& path, quint64) {
                startRoughCheck(path, true);
            });
    connect(m_remoteBrowser, &FileBrowserWidget::roughCompareRequested, this,
            [this](const QString& path, quint64) {
                startRoughCheck(path, false);
            });

    // Both browsers feed the same task panel; an empty peer id means local.
    auto startTask = [this](core::TaskKind kind, const QString& path,
                            const QString& options, const QString& peerId) {
        switch (kind) {
        case core::TaskKind::Sha256:
            m_taskService.requestSha256(path, peerId);
            break;
        case core::TaskKind::CompressDir:
            m_taskService.requestCompress(path, options, peerId);
            break;
        case core::TaskKind::ExtractLayer:
            m_taskService.requestExtract(path, options, peerId);
            break;
        case core::TaskKind::QuickCheck:
            // Rough-check comparison is initiated by MainWindow::startRoughCheck
            // because it needs an explicit mode and a second path.
            break;
        }
    };
    connect(m_localBrowser, &FileBrowserWidget::taskRequested, this, startTask);
    connect(m_remoteBrowser, &FileBrowserWidget::taskRequested, this, startTask);
}

void MainWindow::loadSettings()
{
    QSettings settings(core::configFilePath(), QSettings::IniFormat);
    const QStringList history = settings.value(QStringLiteral("connections")).toStringList();
    m_serverCombo->addItems(history);
    m_portSpin->setValue(settings.value(QStringLiteral("port"), kDefaultPort).toInt());
    const int policy = settings.value(QStringLiteral("conflictPolicy"),
                                      static_cast<int>(ConflictPolicy::Ask)).toInt();
    const auto validPolicy = policy >= static_cast<int>(ConflictPolicy::Ask)
            && policy <= static_cast<int>(ConflictPolicy::Rename);
    m_service.setConflictPolicy(validPolicy ? static_cast<ConflictPolicy>(policy)
                                            : ConflictPolicy::Ask);
    // Rough-check full-hash threshold stored in KiB; 0 disables it.
    const quint64 thresholdKb = static_cast<quint64>(settings
            .value(QStringLiteral("fingerprintThresholdKb"),
                   static_cast<quint64>(core::kDefaultFingerprintThreshold / 1024))
            .toULongLong());
    m_service.setFingerprintThreshold(qMin(thresholdKb, static_cast<quint64>(1024 * 1024))
                                      * 1024);

    // Auto-reconnect policy: intervals are stored in seconds for readability.
    const bool autoReconnect = settings.value(QStringLiteral("autoReconnect"),
                                              core::kDefaultAutoReconnect).toBool();
    const int intervalSec = settings.value(QStringLiteral("reconnectIntervalSec"),
                                           core::kDefaultReconnectIntervalMs / 1000).toInt();
    const int attempts = settings.value(QStringLiteral("reconnectAttempts"),
                                        core::kDefaultReconnectAttempts).toInt();
    m_client.setReconnectPolicy(autoReconnect, intervalSec * 1000, attempts);

    // First run: generate a readable identity and persist it immediately so
    // the same id is reused on later launches (same pattern as relayFile's
    // BaseConfig::getCurrentName()).
    m_clientId = settings.value(QStringLiteral("id")).toString().trimmed();
    if (m_clientId.isEmpty()) {
        m_clientId = generateRandomClientId();
        settings.setValue(QStringLiteral("id"), m_clientId);
        settings.sync();
    }
}

void MainWindow::restoreWindowGeometry()
{
    QSettings settings(core::configFilePath(), QSettings::IniFormat);
    const QByteArray saved = settings.value(QStringLiteral("windowGeometry")).toByteArray();
    if (!saved.isEmpty() && restoreGeometry(saved))
        return;

    // First run: 70% of the primary screen's available area, centred (same
    // policy as the reference GUI), clamped to 90% to avoid off-screen edges.
    const QRect avail = QGuiApplication::primaryScreen()->availableGeometry();
    int w = qMin(static_cast<int>(avail.width() * 0.7),
                 static_cast<int>(avail.width() * 0.9));
    int h = qMin(static_cast<int>(avail.height() * 0.7),
                 static_cast<int>(avail.height() * 0.9));
    resize(w, h);
    move(avail.x() + (avail.width() - w) / 2, avail.y() + (avail.height() - h) / 2);

    // Explicit 1:2 split (bottom takes 2/3), independent of stretch factors.
    m_rootSplit->setSizes({ static_cast<int>(height() / 3.0),
                            static_cast<int>(height() * 2.0 / 3) });
}

void MainWindow::saveConnection()
{
    QSettings settings(core::configFilePath(), QSettings::IniFormat);
    const QString entry = m_serverCombo->currentText().trimmed();
    QStringList history = settings.value(QStringLiteral("connections")).toStringList();
    history.removeAll(entry);
    history.prepend(entry);
    while (history.size() > 10)
        history.removeLast();
    settings.setValue(QStringLiteral("connections"), history);
    settings.setValue(QStringLiteral("port"), m_portSpin->value());
    if (m_serverCombo->findText(entry) < 0)
        m_serverCombo->insertItem(0, entry);
}

void MainWindow::connectToServer()
{
    const QString host = m_serverCombo->currentText().trimmed();
    if (host.isEmpty()) {
        appendLog(QStringLiteral("请先填写服务器地址"));
        return;
    }
    if (m_clientId.isEmpty()) {
        appendLog(QStringLiteral("请先在设置中填写 ID"));
        return;
    }
    m_client.connectToServer(host, static_cast<quint16>(m_portSpin->value()),
                             m_clientId, m_tokenEdit->text());
    saveConnection();
}

void MainWindow::disconnectFromServer()
{
    m_client.disconnectFromServer();
}

void MainWindow::refreshPeers()
{
    m_client.requestPeerList();
}

void MainWindow::showAboutQt()
{
    QMessageBox::aboutQt(this);
}

void MainWindow::showSettings()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("设置"));
    auto* layout = new QVBoxLayout(&dialog);

    auto* info = new QLabel(QStringLiteral("relayer %1 · 协议版本 %2")
                                .arg(versionWithRevision()).arg(kProtocolVersion), &dialog);
    layout->addWidget(info);

    auto* idRow = new QHBoxLayout();
    auto* idEdit = new QLineEdit(m_clientId, &dialog);
    idEdit->setPlaceholderText(QStringLiteral("本机 ID（必填）"));
    idEdit->setToolTip(m_client.isConnected()
                           ? QStringLiteral("当前连接中使用旧 ID；修改后断开重连生效")
                           : QStringLiteral("其他客户端在在线列表中看到的名字"));
    auto* regenerateButton = new QPushButton(QStringLiteral("重新生成"), &dialog);
    connect(regenerateButton, &QPushButton::clicked, idEdit,
            [idEdit]() { idEdit->setText(generateRandomClientId()); });
    idRow->addWidget(idEdit, 1);
    idRow->addWidget(regenerateButton);

    auto* policyCombo = new QComboBox(&dialog);
    policyCombo->addItem(QStringLiteral("询问（逐项确认）"),
                         static_cast<int>(ConflictPolicy::Ask));
    policyCombo->addItem(QStringLiteral("覆盖同名"),
                         static_cast<int>(ConflictPolicy::Overwrite));
    policyCombo->addItem(QStringLiteral("跳过同名"),
                         static_cast<int>(ConflictPolicy::Skip));
    policyCombo->addItem(QStringLiteral("自动重命名"),
                         static_cast<int>(ConflictPolicy::Rename));
    policyCombo->setCurrentIndex(policyCombo->findData(
        static_cast<int>(m_service.conflictPolicy())));

    auto* thresholdSpin = new QSpinBox(&dialog);
    thresholdSpin->setRange(0, 1024 * 1024); // KiB; 0 = always sample
    thresholdSpin->setSingleStep(64);
    thresholdSpin->setSuffix(QStringLiteral(" KB"));
    thresholdSpin->setToolTip(QStringLiteral(
        "不超过该大小的文件用全文件 SHA256 精检，更大的用 10 点采样；0 表示全部采样。\n"
        "以发起方设置为准，随任务发给对方，两端校验方式始终一致。"));
    thresholdSpin->setValue(static_cast<int>(m_service.fingerprintThreshold() / 1024));

    auto* reconnectCheck = new QCheckBox(QStringLiteral("断线后自动重连"), &dialog);
    reconnectCheck->setChecked(m_client.reconnectEnabled());
    reconnectCheck->setToolTip(QStringLiteral(
        "服务器重启或链路中断后自动重连；无人值守时建议开启。\n"
        "关闭后需手动点「连接」。"));

    auto* intervalSpin = new QSpinBox(&dialog);
    intervalSpin->setRange(1, 600);
    intervalSpin->setSuffix(QStringLiteral(" 秒"));
    intervalSpin->setValue(qBound(1, m_client.reconnectIntervalMs() / 1000, 600));
    intervalSpin->setToolTip(QStringLiteral("每次重连尝试之间的等待时间"));

    auto* attemptsSpin = new QSpinBox(&dialog);
    attemptsSpin->setRange(0, 999);
    attemptsSpin->setSpecialValueText(QStringLiteral("无限"));
    attemptsSpin->setValue(m_client.reconnectMaxAttempts());
    attemptsSpin->setToolTip(QStringLiteral(
        "连续失败多少次后停止重连；0 表示一直重试。成功连接后计数清零。"));

    auto* reconnectRow = new QHBoxLayout();
    reconnectRow->addWidget(reconnectCheck);
    reconnectRow->addWidget(new QLabel(QStringLiteral("间隔"), &dialog));
    reconnectRow->addWidget(intervalSpin);
    reconnectRow->addWidget(new QLabel(QStringLiteral("次数"), &dialog));
    reconnectRow->addWidget(attemptsSpin);

    auto* form = new QFormLayout();
    form->addRow(QStringLiteral("本机 ID"), idRow);
    form->addRow(QStringLiteral("同名策略"), policyCombo);
    form->addRow(QStringLiteral("精检大小上限"), thresholdSpin);
    form->addRow(QStringLiteral("自动重连"), reconnectRow);
    form->addRow(QStringLiteral("说明"), new QLabel(
        QStringLiteral("首次启动自动生成 ID；询问时逐项弹窗，可用粗校验结果判断是否覆盖。"),
        &dialog));
    layout->addLayout(form);

    // Link test lives here rather than cluttering the connection panel.
    auto* testButton = new QPushButton(QStringLiteral("链路测试"), &dialog);
    testButton->setEnabled(m_client.isConnected() && !m_targetId.isEmpty());
    testButton->setToolTip(QStringLiteral("向当前通信对象发送控制/数据双通道探测"));
    connect(testButton, &QPushButton::clicked, this, &MainWindow::runLinkTest);
    layout->addWidget(testButton);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel,
                                         &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&]() {
        const QString id = idEdit->text().trimmed();
        if (id.isEmpty()) {
            QMessageBox::warning(&dialog, QStringLiteral("设置"),
                                 QStringLiteral("ID 不能为空"));
            return;
        }
        m_clientId = id;
        const auto policy = static_cast<ConflictPolicy>(policyCombo->currentData().toInt());
        m_service.setConflictPolicy(policy);
        const quint64 thresholdKb = static_cast<quint64>(thresholdSpin->value());
        m_service.setFingerprintThreshold(thresholdKb * 1024);
        const bool autoReconnect = reconnectCheck->isChecked();
        const int intervalSec = intervalSpin->value();
        const int attempts = attemptsSpin->value();
        m_client.setReconnectPolicy(autoReconnect, intervalSec * 1000, attempts);
        QSettings settings(core::configFilePath(), QSettings::IniFormat);
        settings.setValue(QStringLiteral("id"), m_clientId);
        settings.setValue(QStringLiteral("conflictPolicy"), static_cast<int>(policy));
        settings.setValue(QStringLiteral("fingerprintThresholdKb"), thresholdKb);
        settings.setValue(QStringLiteral("autoReconnect"), autoReconnect);
        settings.setValue(QStringLiteral("reconnectIntervalSec"), intervalSec);
        settings.setValue(QStringLiteral("reconnectAttempts"), attempts);
        settings.sync();
        dialog.accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}

void MainWindow::selectPeer(int row, int)
{
    auto* item = m_peerTable->item(row, 0);
    if (!item)
        return;
    m_targetId = item->text();
    m_targetLabel->setText(QStringLiteral("当前通信对象：%1").arg(m_targetId));
    m_remoteBrowser->setPeerId(m_targetId);
    m_mappingWidget->setFallbackPeerId(m_targetId);
    updateControls();
}

void MainWindow::showPeerContextMenu(const QPoint& point)
{
    QTableWidgetItem* item = m_peerTable->itemAt(point);
    if (!item)
        return;
    m_peerTable->selectRow(item->row());

    QMenu menu(m_peerTable);
    QAction* communicate = menu.addAction(MenuIcons::communicate(),
                                          QStringLiteral("与它通信"));
    if (menu.exec(m_peerTable->viewport()->mapToGlobal(point)) == communicate)
        communicateWithCurrentPeer();
}

void MainWindow::communicateWithCurrentPeer()
{
    const int row = m_peerTable->currentRow();
    auto* item = row >= 0 ? m_peerTable->item(row, 0) : nullptr;
    if (!item) {
        appendLog(QStringLiteral("请先在在线列表中选择一个客户端"));
        return;
    }
    selectPeer(row, 0);
    // Choosing a peer opens that peer's home directory by default.
    m_remoteBrowser->goHome();
    appendLog(QStringLiteral("开始与 %1 通信，已打开对方家目录").arg(m_targetId));
}

void MainWindow::onConnected()
{
    appendLog(QStringLiteral("已连接 %1").arg(m_client.serverAddress()));
    updateControls();
}

void MainWindow::onDisconnected(const QString& reason)
{
    appendLog(QStringLiteral("连接断开：%1").arg(reason));

    // Server is gone: drop every piece of state that only made sense while
    // connected, so the UI cannot keep showing stale peers or remote files.
    m_peerTable->setRowCount(0);
    m_targetId.clear();
    m_targetLabel->setText(QStringLiteral("当前通信对象：未选择"));
    m_remoteBrowser->clear();
    m_mappingWidget->setFallbackPeerId({});

    updateControls();
}

void MainWindow::onPeerListChanged(const QList<PeerInfo>& peers)
{
    m_peerTable->setRowCount(peers.size());
    const QString selfId = m_client.clientId();
    for (int row = 0; row < peers.size(); ++row) {
        const PeerInfo& peer = peers.at(row);
        auto* idItem = new QTableWidgetItem(peer.id);
        if (!selfId.isEmpty() && peer.id == selfId) {
            // Highlight this client's own entry so self-communication is obvious.
            idItem->setForeground(QBrush(QColor(QStringLiteral("#d32f2f"))));
            QFont font = idItem->font();
            font.setBold(true);
            idItem->setFont(font);
            idItem->setToolTip(QStringLiteral("本机（自己）"));
        }
        m_peerTable->setItem(row, 0, idItem);
        m_peerTable->setItem(row, 1, new QTableWidgetItem(peer.address));
    }
    if (!m_targetId.isEmpty()) {
        bool stillOnline = false;
        for (const PeerInfo& peer : peers) {
            if (peer.id == m_targetId) {
                stillOnline = true;
                break;
            }
        }
        if (!stillOnline) {
            m_targetId.clear();
            m_targetLabel->setText(QStringLiteral("当前通信对象：未选择"));
            m_remoteBrowser->setPeerId({});
            m_mappingWidget->setFallbackPeerId({});
        }
    }
    appendLog(QStringLiteral("在线客户端 %1 个").arg(peers.size()));
    updateControls();
}

void MainWindow::onEnvelopeReceived(const Envelope& envelope, Channel channel)
{
    if (envelope.type == PeerMessageType::EchoRequest) {
        EchoPayload payload;
        if (msg::decode(envelope.body, &payload)) {
            m_client.sendTo(envelope.fromId, PeerMessageType::EchoResponse,
                            msg::encode(payload), channel);
            appendLog(QStringLiteral("收到 %1 链路探测，已应答").arg(envelope.fromId));
        }
        return;
    }
    if (envelope.type == PeerMessageType::EchoResponse) {
        EchoPayload payload;
        if (msg::decode(envelope.body, &payload)) {
            const auto now = QDateTime::currentMSecsSinceEpoch();
            appendLog(QStringLiteral("%1 回包：%2 ms，%3 字节")
                          .arg(typeName(channel)).arg(now - payload.timestamp)
                          .arg(payload.data.size()));
        }
        return;
    }
    // FileData and FileAck are one frame per ~256 KB chunk. Logging every
    // frame floods the log view and slows large transfers; per-file progress
    // lives in the dialog and ACKs are only flow-control noise.
    if (envelope.type == PeerMessageType::FileData
        || envelope.type == PeerMessageType::FileAck)
        return;
    appendLog(QStringLiteral("收到 %1 的 %2（%3 字节，%4）")
                  .arg(envelope.fromId, typeName(envelope.type),
                       QString::number(envelope.body.size()), typeName(channel)));
}

void MainWindow::onError(const QString& message)
{
    appendLog(QStringLiteral("错误：%1").arg(message));
}

void MainWindow::onLog(const QString& message)
{
    appendLog(message);
}

void MainWindow::runLinkTest()
{
    if (m_targetId.isEmpty() || !m_client.isConnected()) {
        appendLog(QStringLiteral("请先连接并选择通信对象"));
        return;
    }
    for (Channel channel : { Channel::Control, Channel::Data }) {
        EchoPayload payload;
        payload.timestamp = static_cast<quint64>(QDateTime::currentMSecsSinceEpoch());
        payload.data = QByteArray(4096, char('R'));
        if (!m_client.sendTo(m_targetId, PeerMessageType::EchoRequest, msg::encode(payload), channel))
            appendLog(QStringLiteral("%1 通道发送失败").arg(typeName(channel)));
    }
    appendLog(QStringLiteral("已向 %1 发送控制/数据双通道探测").arg(m_targetId));
}

void MainWindow::updateControls()
{
    const bool online = m_client.isConnected();
    m_connectButton->setEnabled(!online);
    m_disconnectButton->setEnabled(online);
    m_refreshButton->setEnabled(online);
}

void MainWindow::onUploadRequested(const QStringList& sourcePaths)
{
    if (m_targetId.isEmpty()) {
        appendLog(QStringLiteral("请先选择通信对象"));
        return;
    }
    m_service.pushFiles(m_targetId, sourcePaths, m_remoteBrowser->currentPath(),
                        m_service.conflictPolicy());
}

void MainWindow::onDownloadRequested(const QList<TransferEntry>& entries)
{
    if (m_targetId.isEmpty()) {
        appendLog(QStringLiteral("请先选择通信对象"));
        return;
    }
    m_service.pullFiles(m_targetId, entries, m_localBrowser->currentPath(),
                        m_service.conflictPolicy());
}

void MainWindow::onStatusMessage(const QString& message)
{
    appendLog(message);
}

void MainWindow::onTransferCreated(const QUuid& id, const TransferOffer& offer, bool outgoing)
{
    // Only the peer that initiated the transfer shows a progress dialog.
    // A passive responder serves files unattended: no progress dialog and no
    // same-name prompt. The initiator owns every interaction, including the
    // overwrite decision; the passive side only logs.
    if (!outgoing)
        return;

    auto* dialog = new TransferDialog(id, m_targetId.isEmpty() ? offer.targetDir : m_targetId,
                                      !outgoing, this);
    dialog->setSummary(offer);
    connect(dialog, &TransferDialog::cancelled, this,
            [this](const QUuid& id) { m_service.cancelTransfer(id); });
    connect(dialog, &QDialog::finished, this, [this, id]() { m_dialogs.remove(id); });
    m_dialogs.insert(id, dialog);
    dialog->show();
}

void MainWindow::onTransferAccepted(const QUuid& id, bool accepted, const QString& reason)
{
    if (TransferDialog* dialog = m_dialogs.value(id))
        dialog->setAccepted(accepted, reason);
}

void MainWindow::onTransferProgress(const QUuid& id, const QString& file, quint64 done,
                                    quint64 total, double speed)
{
    if (TransferDialog* dialog = m_dialogs.value(id))
        dialog->updateProgress(file, done, total, speed);
}

void MainWindow::onTransferFinished(const QUuid& id, bool ok, const QString& error)
{
    if (TransferDialog* dialog = m_dialogs.value(id))
        dialog->finish(ok, error);
    // The sender finishes as soon as FileEnd is emitted, while the receiver
    // writes the last chunks slightly later. Refresh the local view now and
    // the remote view once the peer has had time to close the file.
    if (m_localBrowser)
        m_localBrowser->refresh();
    if (m_remoteBrowser && !m_targetId.isEmpty()) {
        const QString peerId = m_targetId;
        QTimer::singleShot(300, this, [this, peerId]() {
            if (m_remoteBrowser && m_targetId == peerId)
                m_remoteBrowser->refresh();
        });
    }
}

void MainWindow::onConflictPromptBatch(const QUuid& id,
                                       const QList<client::ConflictItem>& conflicts)
{
    ConflictDialog dialog(conflicts, this);
    if (dialog.exec() != QDialog::Accepted) {
        appendLog(QStringLiteral("同名冲突：%1 个文件，用户取消整批")
                      .arg(conflicts.size()));
        m_service.resolveConflictBatch(
                id, QList<client::ConflictDecision>(conflicts.size(),
                                                    client::ConflictDecision::Cancel));
        return;
    }
    const QList<client::ConflictDecision> decisions = dialog.decisions();
    int overwritten = 0;
    int skipped = 0;
    for (const client::ConflictDecision decision : decisions) {
        if (decision == client::ConflictDecision::Overwrite
                || decision == client::ConflictDecision::OverwriteAll)
            ++overwritten;
        else
            ++skipped;
    }
    appendLog(QStringLiteral("同名冲突：%1 个文件，覆盖 %2 / 跳过 %3")
                  .arg(conflicts.size()).arg(overwritten).arg(skipped));
    m_service.resolveConflictBatch(id, decisions);
}

void MainWindow::onCheckStarted(const QUuid& id, const QString& description)
{
    CheckWaitDialog* dialog = m_checkDialogs.value(id);
    if (!dialog) {
        dialog = new CheckWaitDialog(id, this);
        // Both the abandon button and closing the window mean "give up".
        connect(dialog, &CheckWaitDialog::abandoned, this, [this](const QUuid& who) {
            appendLog(QStringLiteral("用户放弃当前批任务"));
            m_service.abandonTransfer(who);
        });
        connect(dialog, &QDialog::finished, this, [this, id]() {
            m_checkDialogs.remove(id);
        });
        m_checkDialogs.insert(id, dialog);
    }
    dialog->setDescription(description);
    dialog->show();
    dialog->raise();
}

void MainWindow::onCheckProgress(const QUuid& id, int done, int total)
{
    if (CheckWaitDialog* dialog = m_checkDialogs.value(id))
        dialog->setProgress(done, total);
}

void MainWindow::onCheckFinished(const QUuid& id)
{
    if (CheckWaitDialog* dialog = m_checkDialogs.take(id))
        dialog->dismiss();
}

void MainWindow::onConflictPrompt(const QUuid& id, const QString& relativePath,
                                  const QString& incomingFingerprint, quint64 incomingSize,
                                  const QString& localFingerprint, quint64 localSize)
{
    // Rough check only: the fingerprint already folds in the real file size.
    // Compare fingerprints alone -- incomingSize is a stale selection snapshot
    // while localSize is a live stat, so equality here would mislabel identical
    // files. A mismatch may be a false alarm; a match never silently overwrites.
    const bool same = fingerprintsMatch(incomingFingerprint, localFingerprint);
    QMessageBox box(this);
    box.setIcon(QMessageBox::Question);
    box.setWindowTitle(QStringLiteral("目标已存在"));
    box.setText(same ? QStringLiteral("粗校验一致，是否覆盖？\n%1").arg(relativePath)
                     : QStringLiteral("粗校验不一致，是否覆盖？\n%1").arg(relativePath));
    box.setInformativeText(QStringLiteral("传入 %1 字节 / 本地 %2 字节；覆盖后原文件不可恢复。")
                               .arg(incomingSize).arg(localSize));
    auto* overwrite = box.addButton(QStringLiteral("覆盖"), QMessageBox::AcceptRole);
    auto* overwriteAll = box.addButton(QStringLiteral("全部覆盖"), QMessageBox::YesRole);
    auto* skip = box.addButton(QStringLiteral("跳过"), QMessageBox::RejectRole);
    auto* skipAll = box.addButton(QStringLiteral("全部跳过"), QMessageBox::NoRole);
    box.setDefaultButton(skip); // Enter never overwrites an existing file
    box.exec();

    client::ConflictDecision decision = client::ConflictDecision::Cancel;
    if (box.clickedButton() == overwrite)
        decision = client::ConflictDecision::Overwrite;
    else if (box.clickedButton() == overwriteAll)
        decision = client::ConflictDecision::OverwriteAll;
    else if (box.clickedButton() == skip)
        decision = client::ConflictDecision::Skip;
    else if (box.clickedButton() == skipAll)
        decision = client::ConflictDecision::SkipAll;
    const char* choice = "取消";
    switch (decision) {
    case client::ConflictDecision::Overwrite: choice = "覆盖"; break;
    case client::ConflictDecision::OverwriteAll: choice = "全部覆盖"; break;
    case client::ConflictDecision::Skip: choice = "跳过"; break;
    case client::ConflictDecision::SkipAll: choice = "全部跳过"; break;
    case client::ConflictDecision::Cancel: break;
    }
    appendLog(QStringLiteral("同名冲突：%1（粗校验%2），选择：%3")
                  .arg(relativePath, same ? QStringLiteral("一致") : QStringLiteral("不一致"))
                  .arg(QString::fromUtf8(choice)));
    m_service.resolveConflict(id, decision);
}

void MainWindow::startRoughCheck(const QString& selectedPath, bool fromLocalBrowser)
{
    const QString remotePeerId = m_remoteBrowser->peerId();
    if (remotePeerId.isEmpty()) {
        appendLog(QStringLiteral("粗校验比对需要先选择通信对象"));
        return;
    }

    FileBrowserWidget* counterpart = fromLocalBrowser ? m_remoteBrowser : m_localBrowser;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("粗校验比对"));
    dialog.setMinimumWidth(520);
    auto* form = new QFormLayout(&dialog);
    auto* selectedLabel = new QLabel(selectedPath, &dialog);
    selectedLabel->setWordWrap(true);
    auto* dirEdit = new QLineEdit(counterpart->currentPath(), &dialog);
    dirEdit->setPlaceholderText(QStringLiteral("对方文件所在目录，留空表示对方当前目录"));
    auto* nameEdit = new QLineEdit(QFileInfo(selectedPath).fileName(), &dialog);
    nameEdit->setPlaceholderText(QStringLiteral("对方需要比对的文件名"));
    form->addRow(QStringLiteral("选中文件："), selectedLabel);
    form->addRow(QStringLiteral("对方目录："), dirEdit);
    form->addRow(QStringLiteral("对方文件名："), nameEdit);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel,
                                         &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);
    if (dialog.exec() != QDialog::Accepted)
        return;

    const QString name = nameEdit->text().trimmed();
    if (name.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("粗校验比对"),
                             QStringLiteral("请填写对方文件名"));
        return;
    }
    const QString dir = dirEdit->text().trimmed();
    const QString counterpartPath = dir.isEmpty()
            ? name
            : (dir.endsWith(QLatin1Char('/')) || dir.endsWith(QLatin1Char('\\')))
                    ? dir + name
                    : dir + QStringLiteral("/") + name;

    RoughCompareItem item;
    item.label = core::fileNamePart(fromLocalBrowser ? selectedPath : counterpartPath);
    item.localPath = fromLocalBrowser ? selectedPath : counterpartPath;
    item.peerPath = fromLocalBrowser ? counterpartPath : selectedPath;
    item.peerId = remotePeerId;
    launchRoughCompareBatch({ item }, {});
}

void MainWindow::launchRoughCompareBatch(const QList<RoughCompareItem>& items,
                                         const QList<RoughCompareSkip>& skipped)
{
    const QUuid batchId = QUuid::createUuid();
    RoughCompareBatch batch;
    batch.total = items.size();
    for (const RoughCompareSkip& s : skipped)
        batch.results.append({ s.label, QStringLiteral("已跳过"), s.reason });
    m_roughCompareBatches.insert(batchId, batch);

    if (items.isEmpty()) {
        showRoughCheckResult(batchId);
        m_roughCompareBatches.remove(batchId);
        return;
    }
    for (const RoughCompareItem& item : items) {
        const core::FingerprintMode mode = fingerprintModeForSize(
            QFileInfo(item.localPath).size(), m_service.fingerprintThreshold());
        launchRoughCompare(item.localPath, item.peerPath, item.peerId, mode,
                           item.label, batchId);
    }
}

void MainWindow::launchRoughCompare(const QString& localPath, const QString& peerPath,
                                    const QString& peerId, core::FingerprintMode mode,
                                    const QString& label, const QUuid& batchId)
{
    RoughCompare compare;
    compare.batchId = batchId;
    compare.label = label.isEmpty() ? core::fileNamePart(localPath) : label;
    compare.localPath = localPath;
    compare.peerPath = peerPath;
    compare.peerId = peerId;
    compare.mode = mode;

    // A synchronous send failure emits taskUpdated inside requestQuickCheck(),
    // but our connection is queued, so both ids are registered below before
    // the result slot runs.
    const QUuid compareId = QUuid::createUuid();
    compare.localTask = m_taskService.requestQuickCheck(compare.localPath, mode);
    compare.peerTask = m_taskService.requestQuickCheck(compare.peerPath, mode, peerId);
    m_roughCompares.insert(compareId, compare);
    m_roughCompareTasks.insert(compare.localTask, compareId);
    m_roughCompareTasks.insert(compare.peerTask, compareId);
    if (compare.localTask.isNull() || compare.peerTask.isNull()) {
        if (compare.localTask.isNull())
            m_roughCompares[compareId].localError = QStringLiteral("本机检验任务未创建");
        if (compare.peerTask.isNull())
            m_roughCompares[compareId].peerError = QStringLiteral("对方检验任务未创建");
        m_roughCompares[compareId].localDone = true;
        m_roughCompares[compareId].peerDone = true;
        finishRoughCompare(compareId);
        return;
    }
    appendLog(QStringLiteral("粗校验比对已发起：%1（%2 ↔ %3，%4）")
                  .arg(compare.label, compare.localPath, compare.peerPath,
                       mode == core::FingerprintMode::FullHash
                           ? QStringLiteral("全文件 SHA256")
                           : QStringLiteral("10 点采样")));
}

void MainWindow::onRoughCheckTaskFinished(const QUuid& id, bool ok,
                                          const QString& resultOrError, quint64 elapsedMs)
{
    Q_UNUSED(elapsedMs)
    const QUuid compareId = m_roughCompareTasks.value(id);
    if (compareId.isNull())
        return;
    auto it = m_roughCompares.find(compareId);
    if (it == m_roughCompares.end())
        return;
    RoughCompare& compare = *it;

    bool isLocal = true;
    if (id == compare.peerTask)
        isLocal = false;
    else if (id != compare.localTask)
        return;

    QString fingerprint;
    quint64 size = 0;
    if (ok && TaskService::parseQuickCheckResult(resultOrError, &fingerprint, &size)) {
        if (isLocal) {
            compare.localDone = true;
            compare.localFingerprint = fingerprint;
            compare.localSize = size;
        } else {
            compare.peerDone = true;
            compare.peerFingerprint = fingerprint;
            compare.peerSize = size;
        }
    } else {
        if (isLocal) {
            compare.localDone = true;
            compare.localError = resultOrError;
        } else {
            compare.peerDone = true;
            compare.peerError = resultOrError;
        }
    }

    if (compare.localDone && compare.peerDone)
        finishRoughCompare(compareId);
}

void MainWindow::finishRoughCompare(const QUuid& compareId)
{
    const RoughCompare compare = m_roughCompares.value(compareId);
    m_roughCompareTasks.remove(compare.localTask);
    m_roughCompareTasks.remove(compare.peerTask);
    m_roughCompares.remove(compareId);

    auto batchIt = m_roughCompareBatches.find(compare.batchId);
    if (batchIt == m_roughCompareBatches.end())
        return;
    RoughCompareBatch& batch = *batchIt;

    const bool failed = !compare.localError.isEmpty() || !compare.peerError.isEmpty();
    // The fingerprint digest already includes the real file size. Comparing
    // sizes again is redundant and caused false "不一致" for identical files.
    const bool same = !failed
            && fingerprintsMatch(compare.localFingerprint, compare.peerFingerprint);
    const QString modeText = compare.mode == core::FingerprintMode::FullHash
            ? QStringLiteral("全文件 SHA256")
            : QStringLiteral("10 点采样");
    const QString localShort = compare.localFingerprint.left(12);
    const QString peerShort = compare.peerFingerprint.left(12);

    RoughCompareResult row;
    row.label = compare.label;
    if (failed) {
        row.status = QStringLiteral("校验失败");
        QStringList reasons;
        if (!compare.localError.isEmpty())
            reasons << QStringLiteral("本机：%1").arg(compare.localError);
        if (!compare.peerError.isEmpty())
            reasons << QStringLiteral("对方：%1").arg(compare.peerError);
        row.detail = QStringLiteral("本地 %1 ↔ 远端 %2；%3")
                         .arg(compare.localPath, compare.peerPath,
                              reasons.join(QStringLiteral("；")));
    } else if (same) {
        row.status = QStringLiteral("一致");
        row.detail = QStringLiteral("本地 %1 ↔ 远端 %2（%3，指纹 %4，%5 字节）")
                         .arg(compare.localPath, compare.peerPath, modeText,
                              localShort, QString::number(compare.localSize));
    } else {
        row.status = QStringLiteral("不一致");
        row.detail = QStringLiteral("本地 %1（%2，%3 字节）↔ 远端 %4（%5，%6 字节）；指纹不同")
                         .arg(compare.localPath, localShort,
                              QString::number(compare.localSize),
                              compare.peerPath, peerShort,
                              QString::number(compare.peerSize));
    }
    batch.results.append(row);
    ++batch.finished;
    appendLog(QStringLiteral("粗校验比对完成：%1 | %2 | %3")
                  .arg(row.status, row.label, row.detail));

    if (batch.finished >= batch.total) {
        showRoughCheckResult(compare.batchId);
        m_roughCompareBatches.remove(compare.batchId);
    }
}

void MainWindow::showRoughCheckResult(const QUuid& batchId)
{
    const RoughCompareBatch batch = m_roughCompareBatches.value(batchId);
    int same = 0;
    int diff = 0;
    int failed = 0;
    int skipped = 0;
    for (const RoughCompareResult& row : batch.results) {
        if (row.status == QStringLiteral("一致"))
            ++same;
        else if (row.status == QStringLiteral("不一致"))
            ++diff;
        else if (row.status == QStringLiteral("校验失败"))
            ++failed;
        else
            ++skipped;
    }
    const QString summary = QStringLiteral("共 %1 项：一致 %2，不一致 %3，校验失败 %4，跳过 %5")
                                .arg(batch.total)
                                .arg(same).arg(diff).arg(failed).arg(skipped);
    appendLog(QStringLiteral("粗校验比对汇总：%1").arg(summary));
    RoughCompareResultDialog dialog(summary, batch.results, this);
    dialog.exec();
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    m_mappingWidget->persist();
    QSettings settings(core::configFilePath(), QSettings::IniFormat);
    settings.setValue(QStringLiteral("windowGeometry"), saveGeometry());
    QMainWindow::closeEvent(event);
}

void MainWindow::appendLog(const QString& message)
{
    m_logView->append(QStringLiteral("[%1] %2")
                          .arg(QDateTime::currentDateTime().toString(QStringLiteral("hh:mm:ss")),
                               message));
}

} // namespace relayer::gui
