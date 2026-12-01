#pragma once

#include <QHash>
#include <QWidget>

#include "bridge/CoreService.h"
#include "model/TransferTask.h"

QT_BEGIN_NAMESPACE
namespace Ui {
class MainWindow;
}
QT_END_NAMESPACE

class QGroupBox;
class QShowEvent;
class QSplitter;

class ConnectorControl;
class ComparisonControl;
class ExplorerControl;
class LogControl;

namespace relayer::app {
class RelayTaskControl;
}

// 主窗口。
//
// 布局：上半 = 连接面板 + 选项卡，下半留给文件浏览
// （ExplorerControl 属 E3 全量部分，尚未迁移；splitter 先只放上区）。
//
// E3a（最小闭环）承载的接线：
//   - 对端右键"发送文件" → QFileDialog → CoreService::sendFile
//   - 自动接收：拿到自己的 id 后挂起等文件，一次接收结束自动重新挂起
//     （v2 每操作一条连接，"常驻在线"由这个循环实现；落到
//     LogControl 右键设置的接收目录，默认系统下载目录）
//   - 进度节流后写日志（CoreService 100ms 一次，直接刷屏会淹没结论行）
class MainWindow : public QWidget
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    MainWindow(const MainWindow&) = delete;
    MainWindow& operator=(const MainWindow&) = delete;

protected:
    void closeEvent(QCloseEvent* event) override;
    void showEvent(QShowEvent* event) override;

private slots:
    void onSendToPeer(const QString& peerId, const QString& peerName);
    void onProgress(quint64 bytesDone, quint64 bytesTotal, double bytesPerSecond);
    void onOperationFinished(bool ok, const QString& summary, const QString& detail);
    // 单次发送的结论（常驻会话上进行，会话不结束、id 不变）。
    void onSendFinished(bool ok, const QString& summary, const QString& detail);
    void onAssignedIdChanged(const QString& id);
    void onProbeRequested(const relayer::app::ConnInfo& conn);
    void onDisconnectRequested();
    void onTransTaskRun(const relayer::app::RelayTaskItems& items);
    void onRemoteCheckRequested(const relayer::app::RelayTaskItems& items);
    void onDownloadRequested(const relayer::app::RelayTaskItems& items);
    void onRemotePullFinished(bool ok, const QString& summary);

    // 粗校验 / 时间戳校验（从本地面板发起）：与**远端面板当前目录下的同名
    // 文件**比。v1 的语义是跨面板比，v2 的两个面板正好是左本地、右远端。
    void onCompareRequested(const QString& name, bool wantTime);
    void onBrowsePeerRequested(const QString& peerId, const QString& peerName);
    void onRemoteBrowseFinished(bool ok, bool rootListing, const QString& summary, const QList<relayer::app::RemoteRow>& rows);

    // 远端文件操作（PROTOCOL.md §11.12）：把面板的请求转给 CoreService，
    // 再把结论写进日志、刷新面板。本类不做任何路径判断——面板已经给的是
    // 对端绝对路径。
    void onRemoteOpRequested(const QString& kind, const QString& peerId, const QString& absPath, const QString& newName,
                             const QStringList& paths);
    void onRemoteFileOpFinished(const QString& kind, bool ok, const QString& summary, const QString& detail,
                                const QString& result);

private:
    void buildLayout();
    void wireSignals();
    void startAutoReceive();

    // 恢复上次的窗口几何：
    // 优先用 saveGeometry 的原始字节；没有或恢复失败时按主屏 70% 居中，
    // 并限制在可用区域的 90% 以内。两种情况都会做"至少有一部分在屏上"
    // 的检查——上次保存位置的那块显示器可能已经拔掉了。
    void restoreWindowGeometry();

    // 把远端面板切到某个对端的某一层（空 = 根列表）。
    // 两个入口共用：对端表右键「浏览此对端的目录」、对照表右键「访问对端目录」。
    void switchRemotePeer(const QString& peerId, const QString& peerName, const QString& relPath = QString());

    // 对照表右键"检查远端"：逐项问对方"这个文件在不在、多大、内容是否一致"。
    //
    // v1 的「粗校验」用 SampleCompare 抽采样块比对内容。v2 不需要新开一路
    // 协议来做同一件事：kAskPathMeta（§11.11）一次往返就能带回 size / mtime /
    // quickFingerprint，本地算同一份指纹即可比对——批量、一次 RTT、还顺带
    // 拿到了大小与时间。这是本次重写的关键：不是"少做了内容校验"，而是
    // 用更少往返做完了 v1 三件事（存在性 + 粗校验 + 时间戳）。
    struct RemoteCheck {
        QString peer;
        QString absPath;     // 对端视角绝对路径
        QString localPath;   // 本地路径（算指纹用）
        QString name;        // 显示用
        qint64 localSize = 0;
        bool isDir = false;
    };

    // 按对端分组：一次 askPathMeta 只能问一个对端，一批可能跨多个。
    struct CheckGroup {
        QString peer;
        QStringList paths;
        QList<int> checkIndexes;   // 落回 remoteChecks_ 的下标
    };

    void issueNextCheckGroup();
    void onRemoteCheckMetaFinished(bool ok, const QString& summary, const QList<relayer::app::RemoteMetaRow>& rows);

    QList<RemoteCheck> remoteChecks_;
    QList<CheckGroup> checkGroups_;
    int checkGroupIndex_ = -1;

    // ------------------------------------------------------------------
    // 发送前检查（v1 的"基本检查 + 覆盖提示"）
    // ------------------------------------------------------------------
    //
    // 流程：把这一批要发的目标绝对路径**一次性**问对端（每个对端一次
    // kAskPathMeta），拿回结果后在一个普通模态对话框里逐项问用户要不要
    // 覆盖，最后按回答过滤掉跳过的项再真正开任务。
    //
    // 为什么不在传输中弹窗：那个决策点在 TransferPeer 的 io 线程上，应答
    // 帧压在那里，等用户点按钮会饿死心跳（空闲 20s 发 ping、10s 未答判
    // 死），只能加"用户还没点就超时"的兜底。放到传输之前就没有这个问题。
    struct SendPreCheck {
        QString peerId;
        QStringList paths;   // 对端视角的绝对路径
        QList<int> itemIndexes;
    };

    void sendBatch(const relayer::app::RelayTaskItems& items, const relayer::app::ConnInfo& conn, const QString& defaultPeerId);
    void startSendPreCheck(const relayer::app::RelayTaskItems& items, const relayer::app::ConnInfo& conn,
                           const QString& defaultPeerId);
    void issueNextPreCheck();
    void onPreCheckMetaFinished(bool ok, const QString& summary, const QList<relayer::app::RemoteMetaRow>& rows);
    void promptOverwriteThenSend();

    // pathMetaFinished 有两个消费者（发送前检查、对照表检查），而请求是
    // 串行发的——必须记住"这次应答属于谁"。靠全局标志而不是参数：
    // 信号是 CoreService 发出的，加不了用途参数。
    enum class PathMetaPurpose {
        kNone,
        kSendPreCheck,
        kRemoteCheck,
        kLocalCompare,   // 浏览面板的「粗校验 / 时间戳校验」
    };
    PathMetaPurpose pathMetaPurpose_ = PathMetaPurpose::kNone;
    void onPathMetaFinished(bool ok, const QString& summary, const QList<relayer::app::RemoteMetaRow>& rows);

    relayer::app::RelayTaskItems preCheckItems_;
    relayer::app::ConnInfo preCheckConn_;
    QString preCheckDefaultPeer_;
    QList<SendPreCheck> preCheckQueue_;
    int preCheckIndex_ = -1;
    // key = 对端 id + "|" + 绝对路径
    QHash<QString, relayer::app::RemoteMetaRow> preCheckResults_;

    // 下载队列**不在这里**：取回批次归「传输任务」窗口（RelayTaskControl）
    // 执行，界面与发送共用同一张表。这里只负责把用户动作翻译成一批条目。
    //
    // 早先这里是 MainWindow 自己的一套逐行队列（only 日志、没有窗口），
    // 结果是"左→右上传会弹传输任务窗口，右→左下载却什么都不弹"——同一个
    // 动作两种反馈。协议的串行约束（一次只允许一个取回在飞）仍然成立，
    // 只是那条约束现在写在 RelayTaskControl::pullNext 里。

    // 一次待完成的比对。对端那一侧走 kAskPathMeta（一次往返就能拿到
    // size / mtime / 内容指纹），不列举整个目录——v1 的粗校验也只关心这一个
    // 文件，为了它把对端一个几千项的目录拉回来纯属浪费。
    struct PendingCompare {
        QString name;
        QString peer;
        QString absPath;   // 对端视角的绝对路径
        QString localPath;
        bool wantTime = false;
        qint64 localSize = 0;
        qint64 localMtime = 0;
    };
    PendingCompare pendingCompare_;
    bool compareActive_ = false;
    void finishCompare(const relayer::app::RemoteMetaRow& peerMeta);
    void onLocalCompareMetaFinished(bool ok, const QString& summary, const QList<relayer::app::RemoteMetaRow>& rows);

    Ui::MainWindow* ui_;
    relayer::app::CoreService* core_;
    ConnectorControl* connector_;
    LogControl* log_;
    ExplorerControl* explorer_ = nullptr;         // 本地
    ExplorerControl* remoteExplorer_ = nullptr;   // 远端（同一个类，换数据源）
    QGroupBox* remoteBox_ = nullptr;              // 标题带对端名，切换时一眼可见

    // 下半部"本地 | 远端"的分栏。默认**等分**：两侧是同一件事的两个方向，
    // 谁大谁小没有依据；QSplitter 的初始值是各控件的 sizeHint 比例，两个
    // 面板的标题/内容宽度不同，开出来就是歪的（用户实测报的就是这个）。
    //
    // 只在第一次显示时摆一次：之后用户拖过就是用户的，不再覆盖。
    QSplitter* bottomSplitter_ = nullptr;
    bool bottomSplitEvened_ = false;

    // 把下半部摆成等分。attempt 是重试计数（布局还没算出宽度时隔一拍再来）。
    void applyEvenBottomSplit(int attempt = 0);
    ComparisonControl* comparison_ = nullptr;
    relayer::app::RelayTaskControl* taskControl_ = nullptr;

    // 自动接收状态。receiveActive_ 表达"此刻有常驻接收会话挂着"
    // （keepReceiving：收完文件不断开）；receiveWanted_ 表达"用户想要
    // 自动接收"。被抢占/失败后由 onOperationFinished 恢复。
    bool receiveWanted_ = false;
    bool receiveActive_ = false;
    QString receiveDir_;

    // 接收会话失败重试计数（成功连接/成功操作即清零）。
    int receiveRetries_ = 0;

    // 最近一次探测的连接参数（ConnectorControl::probeRequested 记录）。
    // 每个操作一条连接，之后的所有操作都复用这一组值。
    relayer::app::ConnInfo lastConn_;

    // 进度节流：上次写日志的时间点。
    std::chrono::steady_clock::time_point lastProgressLog_{};

    // 等待文件（总量为 0）的提示只打一次，避免空闲进度刷屏。
    bool idleProgressLogged_ = false;
};
