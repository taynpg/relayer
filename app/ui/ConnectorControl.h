#pragma once

#include <QDialog>
#include <QString>
#include <QStringList>

#include "bridge/CoreService.h"

QT_BEGIN_NAMESPACE
namespace Ui {
class ConnectorControl;
}
QT_END_NAMESPACE

// 连接面板：服务器地址、在线对端表、本机标识地址（只读）。
//
// 「本机标识」（要声明给中继的名字）在「设定」对话框里，本面板只显示中继
// 实际分配给自己的 id。理由：面板上每多一个可编辑框就多一次"改完忘了点
// 连接"的困惑，而标识是**跨会话**稳定的配置，跟每次连接的动作不同类。
//
// 与 v1 的语义差异（这是 v2 结构性决定，不是偷懒）：
//   - v1 有一条常驻控制连接，"连接/断开"管着它的生死；v2 的 Client 是
//     一次操作一条连接（服务端无状态、可水平扩展，见 docs/DESIGN.md §3.1）。
//     GUI 的"连接"= 建立**常驻接收会话**（拿到 id 后一直挂着等文件）。
//   - 连接成功后【连接】按钮禁用（用户要求）：会话已经是常驻的，再点一次
//     只会白耗一个服务端 id 并顶掉当前会话。要换中继地址必须先【断开】。
//     【刷新】不受影响——它在现有会话上问一次列表，id 不变。
//   - 【断开】= 真的结束会话（经 disconnectRequested 交给 MainWindow 处理：
//     它持有自动接收状态机，本控件不知道"断开后该不该重连"）。
//   - 自动接收由 MainWindow 负责（收到 assignedId 后挂起等文件），本控件
//     只负责显示与选择。
//
// §3.7.2 清单落实：右键菜单用动作表注册式写法（对应清单 #5），不写
// exec 返回值平铺比较。
class ConnectorControl : public QDialog
{
    Q_OBJECT

public:
    explicit ConnectorControl(QWidget* parent = nullptr);
    ~ConnectorControl() override;

    // sizeHint 的宽度必须不超过 setMaximumWidth(350)。QSplitter 初始布局
    // 按 sizeHint 逐个累加定位子控件，而实际几何会被 maximumWidth 钳小——
    // sizeHint 超出 max 时，下一个子控件的起点仍按未钳的值算，中间就留出
    // 一段空洞（实测 137px，用户拖一下分割器才贴合）。让 hint 自己落到
    // max 以内，空洞从根上消失。
    QSize sizeHint() const override
    {
        return QSize(qMin(QDialog::sizeHint().width(), maximumWidth()), QDialog::sizeHint().height());
    }

    ConnectorControl(const ConnectorControl&) = delete;
    ConnectorControl& operator=(const ConnectorControl&) = delete;

    // 当前通信对象（对端表格右键选定）。空表示未选。
    QString currentPeerId() const
    {
        return currentPeerId_;
    }

    // 直接把某个对端设为当前通信对象。给"意图已明确指向某对端"的入口用
    // （跨面板拖拽：拖到谁的面板就是发给谁）。
    //
    // 不在这里做在线校验：调用方（MainWindow）有自己的提示口径，而且
    // 列表可能是旧的。address 可空（有些入口只知道 id）。
    void setCurrentPeer(const QString& id, const QString& address = QString());

    // 最近一次在线列表里有没有这个 id。列表为空（还没刷新过）时返回
    // false——调用方据此区分"确定不在线"与"不知道"，别把后者当错误拦下。
    bool isPeerOnline(const QString& id) const
    {
        return onlineIds_.contains(id);
    }

    // 在线列表里该 id 的地址（`主机:端口`）。不在列表里返回空。
    //
    // 给"远端面板标题"用：标题要显示"看的是哪台机器"，id 之外还得有地址
    // ——同名 id 在不同地址上是两台机器（中继本身不校验这个，见 §3.2）。
    [[nodiscard]] QString peerAddress(const QString& id) const;

signals:
    // 右键"发送文件到此对端"。MainWindow 负责弹文件选择框并调 CoreService。
    void sendToPeerRequested(const QString& peerId, const QString& peerName);

    // 右键「设为通信对象」之后自动浏览该对端（PROTOCOL.md §11.8）。窗口由
    // MainWindow 建，因为浏览要走 CoreService 的常驻会话。
    //
    // 菜单里没有独立的「浏览此对端的目录」：选中对象就顺手把远端面板切过去，
    // 少一次右键；未连接时不发（见 onTableContextMenu）。
    void browsePeerRequested(const QString& peerId, const QString& peerName);

    // 用户点了"连接"，参数校验通过。MainWindow 记住这组参数，供发送与
    // 自动接收复用（CoreService 一次一个操作，每次操作都要重新给参数）。
    void probeRequested(const relayer::app::ConnInfo& conn);

    // 用户点了"断开"：请求结束常驻会话。由 MainWindow 落手，因为只有它
    // 知道自动接收的状态机（receiveWanted_），直接在这里取消会被自动
    // 重连回来。
    void disconnectRequested();

    // 连接/探测的结论，交给日志面板显示。
    void logMessage(const QString& msg);

public:
    // 注入 CoreService 并接线。由 MainWindow 在构造完两者之后调用——
    // 构造函数里拿不到（MainWindow 先建 CoreService 再建本控件也行，
    // 但显式 attach 让依赖方向一眼可见，不依赖构造顺序约定）。
    void attachCoreService(relayer::app::CoreService* core);

private slots:
    void onConnectClicked();
    void onDisconnectClicked();
    void onRefreshClicked();
    void onTableContextMenu(const QPoint& pos);

private:
    void initTable();
    void initButtons();
    void initAuth();
    void loadIpHistory();
    void saveIpHistory(const QString& ipPort);
    bool parseHostPort(const QString& text, QString& host, quint16& port) const;

    // 只用对端表/选中对象，不动会话（断开时清显示）。
    void clearPeerView();

    // 【连接】/【断开】的可用状态唯一出口：任何影响 connected_/busy_ 的
    // 事件之后都调它，避免状态散成几处各改一个按钮。
    void updateConnectionButtons();

    // ---- CoreService 信号 ----
    void onBusyChanged(bool busy);
    void onAssignedIdChanged(const QString& id);
    void onOperationFinished(bool ok);
    void onPeerListReceived(const QList<relayer::app::PeerRow>& rows);

    Ui::ConnectorControl* ui_;
    relayer::app::CoreService* core_;
    QString currentPeerId_;

    // 常驻会话已建立（拿到非空 id）。空 id 是"认证刚过、id 还没分配"的
    // 中间态，不算连接成功。
    bool connected_ = false;

    // 最近一次 kAnswerClientList 的 id 集合（含自己）。任务入口用它做
    // "填了对端但它不在线"的提示。
    QStringList onlineIds_;
};
