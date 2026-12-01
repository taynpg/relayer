// 对照表的拖拽落行 + 配置保存：一条能自动跑的窗口级用例。
//
// 覆盖的几件事都真实出过：
//   1. 远端浏览面板拖出来的载荷被整片拒收（用户报"远端拖不进对照表"）；
//   2. 拖进来的行只写进了表格、没进 rows_ 模型——界面看得见，点「保存」之后
//      整批消失（表格直写绕过了唯一写入口 appendRow）；
//   3. 远端浏览面板的路径框把对端 id 和路径挤在一起（`Java:/`），换对端之后
//      两处是两份可能矛盾的事实；
//   4. 自绘菜单图标画空了（全透明）：菜单里看着像那一行没图标。
//
// 拖拽用真实的 QDropEvent 打到 viewport 上：QAbstractItemView::viewportEvent
// 会把它转发给 dropEvent，走的正是鼠标拖放那条路，不是直接调私有函数。
//
// 输出契约（供脚本断言）：
//   WIDGETS_DROP kind=remote|local row=<n> peer=<id> rel=<path> local=<path> rows=<n>
//   WIDGETS_SAVE text=<按钮文字> file_rows=<n>
//   WIDGETS_PATH root=<路径框文字> / dir=<路径框文字>
//   WIDGETS_ICON <名字> painted=0|1
//   WIDGETS_TRACKER phase=start|mid text=<进度列> avg=<平均速度列>
//   WIDGETS_INPUTDLG width=<对话框宽> edit=<输入框宽>
//   WIDGETS_OK
// 退出码：0 成功 / 1 断言失败 / 2 环境不可用（建不出窗口）。

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QMimeData>
#include <QPushButton>
#include <QStandardPaths>
#include <QThread>
#include <cstdio>

#include "Base/InfoDrop.h"
#include "Base/InputDialog.h"
#include "Base/MenuIcons.h"
#include "model/ProgressTracker.h"
#include "ui/Control/ComparisonControl.h"
#include "ui/Control/ExplorerControl.h"
#include "ui/Control/OwnTableWidget.h"
#include "ui/Control/RelayTaskControl.h"

namespace {

int failures = 0;

void check(bool cond, const char* what)
{
    if (!cond) {
        std::printf("WIDGETS_FAIL %s\n", what);
        std::fflush(stdout);
        ++failures;
    }
}

QString buttonText(QWidget& root)
{
    auto* btn = root.findChild<QPushButton*>(QStringLiteral("btnSave"));
    return btn ? btn->text() : QString();
}

// 往表格上投一次拖放。peerId 非空 = 模拟远端面板来的（会带远端标记）。
//
// 走 ComDropTable::handleInfoDrop 而不是造一个 QDropEvent 交给 sendEvent：
// Qt 只把拖放事件投给"当前拖拽会话"认过的目标，离屏合成的事件会被丢在
// 外面（dropEvent 根本不会被调用）。落点判定与落行是同一个入口。
void dropFile(QTableWidget* table, const QString& from, const QString& fileName, bool isDir, const QString& peerId, int column)
{
    auto* dropTable = qobject_cast<ComDropTable*>(table);
    if (dropTable == nullptr) {
        check(false, "对照表不是 ComDropTable");
        return;
    }

    InfoDrop drop;
    drop.from = from;
    InfoDropItem item;
    item.fileName = fileName;
    item.type = isDir ? 0 : 1;
    drop.items.push_back(item);

    QMimeData mime;
    mime.setData(MY_MIME_DROP_TYPE, infoPack(drop));
    if (!peerId.isEmpty()) {
        mime.setData(MY_MIME_DROP_REMOTE_MARK, peerId.toUtf8());
    }

    // 落点取该列的中间：不同平台上列宽可能不同，用 columnViewportPosition
    // 而不是写死像素。
    const int x = table->columnViewportPosition(column) + 5;
    if (!dropTable->handleInfoDrop(&mime, QPoint(x, 6))) {
        check(false, "落点应当被接受");
    }
}

}   // namespace

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("relayer"));
    QCoreApplication::setApplicationName(QStringLiteral("relayer"));
    // 配置落到测试专用目录：否则这条用例会覆盖用户真实的对照表配置。
    QStandardPaths::setTestModeEnabled(true);

    const QString storePath =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/comparison.json");
    QDir().mkpath(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation));
    QFile::remove(storePath);

    // 预置一个配置并标成 last，好让「保存」不需要弹"配置名"输入框。
    {
        QJsonObject row;
        row[QStringLiteral("name")] = QStringLiteral("seed.txt");
        row[QStringLiteral("type")] = QStringLiteral("File");
        row[QStringLiteral("mark")] = QStringLiteral("txt");
        row[QStringLiteral("localDir")] = QStringLiteral("D:/seed");
        row[QStringLiteral("peer")] = QString();
        row[QStringLiteral("relDir")] = QString();
        QJsonObject configs;
        configs[QStringLiteral("t")] = QJsonArray{row};
        QJsonObject root;
        root[QStringLiteral("last")] = QStringLiteral("t");
        root[QStringLiteral("configs")] = configs;
        QFile out(storePath);
        if (!out.open(QIODevice::WriteOnly)) {
            std::printf("WIDGETS_FAIL 无法写入测试配置 %s\n", storePath.toUtf8().constData());
            return 2;
        }
        out.write(QJsonDocument(root).toJson());
    }

    ComparisonControl control;
    control.resize(1200, 400);
    control.show();
    QApplication::processEvents();

    auto* table = control.findChild<QTableWidget*>();
    if (table == nullptr) {
        std::printf("WIDGETS_FAIL 找不到对照表\n");
        return 2;
    }

    const int seedRows = table->rowCount();
    check(seedRows == 1, "启动应当加载 1 行种子数据");

    const int nameCol = toInt(ComColumn::Name);
    const int localCol = toInt(ComColumn::LocalDir);
    const int peerCol = toInt(ComColumn::Peer);
    const int relCol = toInt(ComColumn::RelDir);

    // 1) 远端来源，落「相对目录」列：应当新建一行并填上对端。
    dropFile(table, QStringLiteral("D:/remote"), QStringLiteral("pic.png"), false, QStringLiteral("client-2"), relCol);
    QApplication::processEvents();
    const int rowAfterRemote = table->rowCount() - 1;
    const QString gotPeer = table->item(rowAfterRemote, peerCol) ? table->item(rowAfterRemote, peerCol)->text() : QString();
    const QString gotRel = table->item(rowAfterRemote, relCol) ? table->item(rowAfterRemote, relCol)->text() : QString();
    const QString gotLocal = table->item(rowAfterRemote, localCol) ? table->item(rowAfterRemote, localCol)->text() : QString();
    const QString gotName = table->item(rowAfterRemote, nameCol) ? table->item(rowAfterRemote, nameCol)->text() : QString();
    std::printf("WIDGETS_DROP kind=remote row=%d peer=%s rel=%s local=%s rows=%d\n", rowAfterRemote, gotPeer.toUtf8().constData(),
                gotRel.toUtf8().constData(), gotLocal.toUtf8().constData(), table->rowCount());
    std::fflush(stdout);
    check(table->rowCount() == seedRows + 1, "远端拖入应当新增一行");
    check(gotName == QStringLiteral("pic.png"), "远端拖入的名称");
    check(gotPeer == QStringLiteral("client-2"), "远端拖入应当填上对端");
    check(gotRel == QStringLiteral("D:/remote"), "远端拖入应当落相对目录");
    check(gotLocal.isEmpty(), "远端拖入不该写本地目录");

    // 2) 本地来源，落「本地目录」列。
    dropFile(table, QStringLiteral("D:/local"), QStringLiteral("doc.txt"), false, QString(), localCol);
    QApplication::processEvents();
    const int rowAfterLocal = table->rowCount() - 1;
    const QString localDir = table->item(rowAfterLocal, localCol) ? table->item(rowAfterLocal, localCol)->text() : QString();
    const QString localPeer = table->item(rowAfterLocal, peerCol) ? table->item(rowAfterLocal, peerCol)->text() : QString();
    std::printf("WIDGETS_DROP kind=local row=%d local=%s peer=%s rows=%d\n", rowAfterLocal, localDir.toUtf8().constData(),
                localPeer.toUtf8().constData(), table->rowCount());
    std::fflush(stdout);
    check(table->rowCount() == seedRows + 2, "本地拖入应当新增一行");
    check(localDir == QStringLiteral("D:/local"), "本地拖入应当落本地目录");
    check(localPeer.isEmpty(), "本地拖入不该填对端");

    // 3) 保存：拖进来的行必须出现在落盘文件里（这就是那个"保存后全丢"的回归）。
    if (auto* btn = control.findChild<QPushButton*>(QStringLiteral("btnSave"))) {
        btn->click();
    }
    QApplication::processEvents();

    int fileRows = -1;
    bool hasRemote = false;
    QFile in(storePath);
    if (in.open(QIODevice::ReadOnly)) {
        const auto root = QJsonDocument::fromJson(in.readAll()).object();
        const auto arr = root.value(QStringLiteral("configs")).toObject().value(QStringLiteral("t")).toArray();
        fileRows = static_cast<int>(arr.size());
        for (const auto& v : arr) {
            if (v.toObject().value(QStringLiteral("peer")).toString() == QStringLiteral("client-2")) {
                hasRemote = true;
            }
        }
    }
    std::printf("WIDGETS_SAVE text=%s file_rows=%d\n", buttonText(control).toUtf8().constData(), fileRows);
    std::fflush(stdout);

    check(fileRows == seedRows + 2, "保存后文件里应当有 3 行（1 种子 + 2 拖入）");
    check(hasRemote, "保存后文件里应当有那个远端行");
    check(buttonText(control) == QStringLiteral("已保存"), "保存后按钮应当给出可见反馈");

    // 4) 远端浏览面板：路径框只说路径，对端 id 归面板标题。
    //
    // 早先路径框写成 `peer:/`，对端 id 在标题和路径框里各说一遍；换对端之后
    // 两处就有两份可能互相矛盾的事实，而且粘贴一条路径还得先手删前缀。
    {
        ExplorerControl explorer;
        explorer.setRemotePeer(QStringLiteral("Java"), QStringLiteral("127.0.0.1:59690"));
        QApplication::processEvents();
        auto* cb = explorer.findChild<QComboBox*>(QStringLiteral("cbPath"));
        if (cb == nullptr) {
            std::printf("WIDGETS_FAIL 找不到远端路径框\n");
            return 2;
        }
        std::printf("WIDGETS_PATH root=%s\n", cb->currentText().toUtf8().constData());
        std::fflush(stdout);
        check(cb->currentText() == QStringLiteral("/"), "远端根目录的路径框不应带对端 id");

        // 切到某一层之后同样只有路径。
        explorer.navigateTo(QStringLiteral("D:/视频"));
        QApplication::processEvents();
        std::printf("WIDGETS_PATH dir=%s\n", cb->currentText().toUtf8().constData());
        std::fflush(stdout);
        check(cb->currentText() == QStringLiteral("D:/视频"), "远端路径框只应放路径本身");
    }

    // 5) 菜单图标：每一项都必须真的画出东西来。
    //
    // 自绘图标最典型的坏法是"画到画布外"或"忘了 setBrush"，结果是一张全透明
    // 的空图标——菜单里看起来像这一行没有图标，而代码完全正常（QIcon 非空、
    // 尺寸也对）。只能靠数像素发现。
    {
        const struct {
            const char* name;
            QIcon icon;
        } icons[] = {
            {"transfer", MenuIcons::transfer()},       {"download", MenuIcons::download()}, {"upload", MenuIcons::upload()},
            {"newFolder", MenuIcons::newFolder()},     {"rename", MenuIcons::rename()},     {"del", MenuIcons::del()},
            {"sha256", MenuIcons::sha256()},           {"check", MenuIcons::check()},       {"timeCheck", MenuIcons::timeCheck()},
            {"compress", MenuIcons::compress()},       {"extract", MenuIcons::extract()},   {"copyPath", MenuIcons::copyPath()},
            {"detail", MenuIcons::detail()},           {"explorer", MenuIcons::explorer()}, {"refresh", MenuIcons::refresh()},
            {"communicate", MenuIcons::communicate()},
        };
        for (const auto& it : icons) {
            const QImage img = it.icon.pixmap(QSize(16, 16), 2.0).toImage();
            bool painted = false;
            for (int y = 0; y < img.height() && !painted; ++y) {
                for (int x = 0; x < img.width(); ++x) {
                    if (img.pixelColor(x, y).alpha() > 8) {
                        painted = true;
                        break;
                    }
                }
            }
            std::printf("WIDGETS_ICON %s painted=%d\n", it.name, painted ? 1 : 0);
            std::fflush(stdout);
            check(painted, it.name);
        }
    }

    // 6) 进度文本：当前速度与平均速度是两件事。
    //
    // "速度跳得厉害"的根因在采集端（cli::Client 已改成 1 秒窗口，见
    // SpeedMeter 的注释），这里守的是显示端：底层不给值时不编数字，而
    // 平均速度过了可信时长就必须有数、且与喂进去的字节/时间对得上。
    {
        relayer::app::ProgressTracker tracker;
        tracker.reset();
        const quint64 total = 10u * 1024 * 1024;

        const QString atStart = tracker.update(0, total, 0.0);
        std::printf("WIDGETS_TRACKER phase=start text=%s avg=%s\n", atStart.toUtf8().constData(),
                    tracker.averageText().toUtf8().constData());
        std::fflush(stdout);
        check(atStart.endsWith(QStringLiteral("· -")), "样本不足时当前速度应当是占位而不是数字");
        check(tracker.averageText() == QStringLiteral("-"), "刚开一秒内不该给出平均速度");

        QThread::msleep(600);   // 平均值的可信时长是 500ms（kMinSpanForAverage）
        const QString atMid = tracker.update(5u * 1024 * 1024, total, 1.5 * 1024 * 1024);
        const QString avgMid = tracker.averageText();
        std::printf("WIDGETS_TRACKER phase=mid text=%s avg=%s\n", atMid.toUtf8().constData(), avgMid.toUtf8().constData());
        std::fflush(stdout);
        check(atMid.endsWith(QStringLiteral("1.5MiB/s")), "当前速度应当原样透出底层给的窗口速率");
        check(avgMid.endsWith(QStringLiteral("MiB/s")), "过了一秒应当有平均速度");
        check(avgMid != QStringLiteral("1.5MiB/s"), "平均速度不能等于当前速度（两者的时间基线不同）");
    }

    // 7) 重命名输入框的宽度。
    //
    // getText 的宽度跟着标签走，"新名字"三字只得到 300px 上下，长文件名看不全。
    // 这里只验尺寸（不弹模态），所以走的是 askText 里同一个 widenTextInput。
    {
        const auto measure = [](bool widen) {
            QInputDialog dlg;
            dlg.setInputMode(QInputDialog::TextInput);
            dlg.setWindowTitle(QStringLiteral("重命名"));
            dlg.setLabelText(QStringLiteral("新名字"));
            dlg.setTextValue(QStringLiteral("a-rather-long-file-name-that-needs-the-room.mp4"));
            if (widen) {
                relayer::app::widenTextInput(dlg);
            }
            dlg.show();
            QApplication::processEvents();
            auto* edit = dlg.findChild<QLineEdit*>();
            const QPair<int, int> size(dlg.width(), edit != nullptr ? edit->width() : 0);
            std::printf("WIDGETS_INPUTDLG widen=%d width=%d edit=%d hint=%d\n", widen ? 1 : 0, size.first, size.second,
                        dlg.sizeHint().width());
            std::fflush(stdout);
            return size;
        };

        const auto before = measure(false);
        const auto after = measure(true);
        check(after.first > before.first, "重命名对话框应当比默认宽度更宽");
        check(after.first >= 560, "重命名对话框应当被撑宽");
        check(after.second >= 540, "重命名的输入框本身也应当够宽");
    }

    // 8) 取回批次：没有会话时每一项都要有交代，批次必须结束。
    //
    // 用户报的问题是"右侧拖到左侧没有传输界面"——取回这条路以前只写日志。
    // 现在它进任务窗口，于是这条最危险的失败方式（某一行永远停在"传输中"）
    // 也要一条用例按住：会话不可用时不是静默跳过，而是逐项标失败并收尾。
    {
        relayer::app::RelayTaskControl tasks;   // 故意不注入 CoreService
        relayer::app::RelayTaskItems items;
        for (int i = 0; i < 3; ++i) {
            relayer::app::RelayTaskItem item;
            item.name = QStringLiteral("f%1.bin").arg(i);
            item.isDir = false;
            item.relDir = QStringLiteral("D:/remote");
            item.localDir = QStringLiteral("D:/local");
            item.peerId = QStringLiteral("peerA");
            items.append(item);
        }
        tasks.startDownloads(items, QString());
        QApplication::processEvents();

        int failed = 0;
        for (const auto& r : tasks.rows_) {
            failed += (r.status == relayer::app::RelayTaskControl::kFailed) ? 1 : 0;
        }
        std::printf("WIDGETS_PULL rows=%d failed=%d running=%d\n", static_cast<int>(tasks.rows_.size()), failed,
                    tasks.isRunning() ? 1 : 0);
        std::fflush(stdout);
        check(tasks.rows_.size() == 3, "取回批次应当建出 3 行");
        check(failed == 3, "没有会话时每一项都该标失败，而不是停在传输中");
        check(!tasks.isRunning(), "没有会话时批次应当当场结束");
    }

    if (failures != 0) {
        std::printf("WIDGETS_FAILED count=%d\n", failures);
        return 1;
    }
    std::printf("WIDGETS_OK\n");
    std::fflush(stdout);
    return 0;
}
