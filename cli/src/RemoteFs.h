#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "relayer/filestore/IArchive.h"

// 应答对端请求时用到的**本机文件系统操作**。
//
// 为什么单独一个类：Client::Impl 里混着两件本身不相干的事——
//   1. 连接与传输调度：控制连接、数据连接、重传、重连、进度、结论；
//   2. 本机文件系统服务：按对端要求列目录、算摘要、打包目录、删树、解包。
// 第 2 件**完全不依赖任何连接状态**，只认一个 IFileStore 和一个接收目录。
// 它当初写在 Impl 里，结果是 Impl 里"读一行连接状态"和"遍历一棵目录树"
// 交替出现，谁都不敢动。
//
// 边界为什么划在这里而不是把 serve* 也搬走：serve* 每一个都要读
// peerDataIds / dataState / startSend / finished——那是真正的连接状态。
// 把它们搬走只能靠往这个类里灌一层回调接口（发文件、查数据连接、投递到
// io），耦合一点没减少，多出来的只是间接层。所以这里只放"纯文件系统"
// 那一半，serve* 留在 Impl 里当调度与文件系统之间的薄胶水。
//
// 本类的方法都是**阻塞**的，只能在 io 线程之外调用（Impl 通过 runHeavy
// 把 packDirectory / sha256Of / removeRecursive 丢到工作线程上）。
// absoluteForPeer 例外：它只做字符串处理，可以在 io 线程上同步调。

namespace relayer::filestore {
class IFileStore;
}

namespace relayer::cli {

class RemoteFs
{
public:
    // 目录打包上限（PROTOCOL.md §11.10.3）。
    //
    // 打包是同步做的，这两个数字决定了"最坏卡多久"，所以写死而不做成配置。
    // 它们必须与 kSlowAskTimeout 对得上：见 Client.cpp 里那个超时的推导。
    static constexpr std::size_t kMaxPackFiles = 20000;
    static constexpr std::uint64_t kMaxPackBytes = 256ULL * 1024 * 1024;

    // receiveDir 是**引用**，不是拷贝：全局接收目录可以在会话中途改
    // （Client::setReceiveDirOnSession），拷贝下来的一份会立刻过期。
    RemoteFs(const filestore::IFileStore& store, const std::string& receiveDir);

    // 把对端发来的路径还原成本机可用的绝对路径。
    //
    // 两件事：规范化（反斜杠 / 重复分隔符 / 点段），以及"相对路径按接收
    // 目录解析"。后者与发送落点是同一条规则（DESIGN.md §3.8）——对方说
    // "落到你的接收目录"，实际是 `<接收目录>/name`，不是本进程的工作目录。
    [[nodiscard]] std::string absoluteForPeer(std::string p) const;

    // 流式计算 SHA-256。用 IFileStore 的读流而不是 std::ifstream：路径编码
    // （Windows 宽字符）与"打开失败给 Status"都已在实现里处理过。
    //
    // 失败返回空 vector，err 里是原因。空 vector 同时表示"文件是空的"以外
    // 的失败——调用方靠 err 区分，不靠长度。
    [[nodiscard]] std::vector<char> sha256Of(const std::string& path, std::string& err) const;

    // 递归删除。IFileStore::remove 是单层的（只删空目录或单文件），而
    // "删一个目录"要连内容一起走。不用 std::filesystem::remove_all：它在
    // 遇到占用时会中途停下，且不告诉调用方**哪一项**没删掉——界面要的
    // 正是那份清单（v1 的失败清单语义）。
    [[nodiscard]] bool removeRecursive(const std::string& path, std::string& err) const;

    // 把目录打包到系统临时目录，返回包路径（失败返回空串）。
    //
    // **不能放进接收目录**：那会让对端在列举里看到这个临时包，也污染用户目录。
    [[nodiscard]] std::string packDirectory(const std::string& absDir, std::string& err) const;

private:
    // 递归收集要打包的条目。DirEntry.name 只有文件名，所以这里自己拼相对
    // 路径——store.list 的 recursive 模式不返回层级信息。
    //
    // 返回 false 表示超限（文件数或字节数），由调用方转成"拒绝"。
    [[nodiscard]] bool collectItems(const std::string& absDir, const std::string& relPrefix,
                                    std::vector<filestore::ArchiveItem>& items, std::uint64_t& bytes) const;

    const filestore::IFileStore& store_;
    const std::string& receiveDir_;
};

}   // namespace relayer::cli
