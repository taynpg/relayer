#pragma once

#include <QPoint>
#include <QTableWidget>
#include <functional>

class QMimeData;

struct InfoDrop;

// ComparisonControl 动作表的列语义。v1 里列号 0-5 以裸数字散落在拖拽、
// 补列、读写各处（清单 #2 的病灶）；v2 全部收敛到这个 enum，落点判定用
// isPathColumn()，可编辑性用 isReadOnlyColumn()，不再逐处传布尔。
//
// v2 的行语义是「把本地目录里的 name 发给 peer，落到对方接收根目录下的
// relDir」——对应用户认可的核心场景"频繁把固定文件发到对方某个目录"。
// v1 的「本地目录 ↔ 远程目录」映射需要远端目录浏览协议，属阶段 F。
enum class ComColumn {
    Id = 0,         // 行标识（保存配置用，用户不可见地维护）
    Name = 1,       // 文件/目录名
    Type = 2,       // "Dir" / "File"
    Mark = 3,       // 后缀标记（目录为 "Dir"）
    LocalDir = 4,   // 本地根目录（拖拽目标）
    Peer = 5,       // 目标对端 id（发送用）
    RelDir = 6,     // 对方接收根目录之下的相对目录（可空 = 落根）
};

template <typename E> constexpr int toInt(E e)
{
    return static_cast<int>(e);
}

// ExplorerControl 文件浏览表的列（与 initControl 的表头一一对应）。
// v1 的 `items.size() / 5` 与 `items[i * 5 + 1]` 把列数写死在算术里
// （清单 #4/#7 的同源问题）；v2 用这里的常量与 selectedRows()。
enum class ExpColumn {
    Icon = 0,
    Name = 1,
    Modified = 2,
    Type = 3,   // "Dir" / "File"
    Size = 4,
};

// ComparisonControl 的拖拽表：接受 InfoDrop 拖入，落成新行。可编辑性由
// isReadOnlyColumn 统一定义（清单 #1）。
//
// 落格**不在本类里做**：它只判定"这次拖拽该落到哪一列"并把载荷转交出去。
// 早期版本在这里直接 insertRow + setText，绕过了 ComparisonControl 的
// rows_ 模型——表格里看得见、保存时却整批丢掉（syncRowFromItem 对越界的
// 表格行直接 return）。一个写入口（appendRow）才能保证两边一致。
class ComDropTable : public QTableWidget
{
    Q_OBJECT
public:
    explicit ComDropTable(QWidget* parent = nullptr);

    // 拖拽的合法落点：只有两个路径列。
    static bool isPathColumn(int col);
    // 只读列：Id / Type / Mark（用户手填没有意义，由拖拽与程序维护）。
    static bool isReadOnlyColumn(int col);

    // 这次拖拽该落到哪一列；<0 表示这个落点不该接受。
    //
    // 本地来源只能落「本地目录」，远端来源只能落「相对目录」——两种路径
    // 分属两台机器，落错列等于写出一句谁都认不出的路径（v1 是两列都能落，
    // v2 只有一台机器的视图，必须分开）。落在非路径列（或行下方的空白）
    // 时按来源取该去的那一列：用户把文件往表上一扔，意图已经足够明确。
    static int targetColumnFor(int col, bool remote);

    // 清单 #1：v1 的 setItemData 一肩挑三件事且"建时设只读、改时不设"，
    // 拆成三个正交操作：
    QTableWidgetItem* ensureItem(int row, int col);        // 没有就建（可编辑性按列配置）
    void setText(int row, int col, const QString& text);   // 只改已有 item 的文本
    void setReadOnly(int row, int col, bool readOnly);
    // 清单 #3：一行内逐列补齐缺失 item（新行、或旧配置缺列）。
    // 补齐避免保存/读取时 item(row, n) 取到空指针闪退。
    void ensureRowComplete(int row);

    // 拖拽落定的回调：peerId 空 = 本地面板来的（落本地目录），非空 = 该
    // 对端的远端面板来的（落相对目录 + 填对端）。targetCol 见 targetColumnFor。
    void setOnInfoDrop(std::function<void(const InfoDrop& infoDrop, const QString& peerId, int targetCol)> cb);

    // 处理一次外部拖放，返回"接不接"。dropEvent 只是它 + accept 的壳。
    //
    // 单独开这个公开入口是为了窗口级用例：QDropEvent 用 sendEvent 投递时
    // 会被 Qt 的拖放管理器挡在外面（真正投递只发生在真实鼠标拖拽期间），
    // 于是"落点判定 + 落行 + 保存"这一段根本测不到——而那正是出过 bug 的
    // 地方。两个入口走同一段代码，不是给测试开后门。
    bool handleInfoDrop(const QMimeData* mime, const QPoint& viewportPos);

protected:
    void dropEvent(QDropEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;

private:
    std::function<void(const InfoDrop&, const QString&, int)> onInfoDrop_;
};

// ExplorerControl 的文件浏览表：自身可拖出（打包成 InfoDrop），拖入时
// 交给所属 ExplorerControl 发起跨端传输；自拖（同一张表内）被忽略。
class ExpDropTable : public QTableWidget
{
    Q_OBJECT
public:
    explicit ExpDropTable(QWidget* parent = nullptr);

    // 拖出的 InfoDrop::from 取值（本表浏览的是哪个根目录）。
    void setGetOwnRoot(std::function<QString()> getOwnRoot);
    // 从另一张浏览表（本地→远端或反向）放下时的回调。
    void setOnInfoDropped(std::function<void(const InfoDrop&)> onDropped);

    // 本表浏览的是哪个对端（空 = 本地面板）。只影响拖出：载荷里额外带一个
    // 标记，内容是**对端 id**，让对照表知道该落到「相对目录」列、并把
    // 「对端」列填上；本地面板拖出时不带这个标记。
    //
    // 不往 InfoDrop 里加字段：那个序列化格式是与 v1 的契约（InfoDrop.h），
    // 加字段会让旧数据读不动。标记走独立的 MIME，载荷本身一字不改。
    void setRemoteOrigin(const QString& peerId);

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;

private:
    std::function<QString()> getOwnRoot_;
    std::function<void(const InfoDrop&)> onInfoDropped_;
    QPoint dragStart_;
    QString remoteOrigin_;   // 非空 = 本表是远端面板，值是所属对端 id
};
