#include "RemoteFs.h"

#include <chrono>
#include <filesystem>
#include <utility>

#include "relayer/common/crypto/Sha256.h"
#include "relayer/core/session/PathText.h"
#include "relayer/filestore/IFileStore.h"
#include "relayer/filestore/TarXzArchiver.h"

namespace relayer::cli {

RemoteFs::RemoteFs(const filestore::IFileStore& store, const std::string& receiveDir) : store_(store), receiveDir_(receiveDir)
{
}

std::string RemoteFs::absoluteForPeer(std::string p) const
{
    p = core::session::normalizePathText(p);
    if (!p.empty() && !core::session::isAbsolutePathText(p) && !receiveDir_.empty()) {
        p = core::session::joinPathText(receiveDir_, p);
    }
    return p;
}

std::vector<char> RemoteFs::sha256Of(const std::string& path, std::string& err) const
{
    Status st;
    auto stream = store_.openRead(path, st);
    if (!stream) {
        err = st.message;
        return {};
    }
    crypto::Sha256 hash;
    std::vector<char> buf(1U << 20);
    while (true) {
        const auto n = stream->read(buf.data(), buf.size(), st);
        if (!st.ok()) {
            err = st.message;
            return {};
        }
        if (n == 0) {
            break;   // 正常 EOF
        }
        hash.update(buf.data(), n);
    }
    const auto digest = hash.digest();
    return std::vector<char>(digest.begin(), digest.end());
}

bool RemoteFs::removeRecursive(const std::string& path, std::string& err) const
{
    const auto st = store_.stat(path);
    if (!st.exists) {
        err = "路径不存在";
        return false;
    }
    if (!st.isDir) {
        const auto r = store_.remove(path);
        if (!r.ok()) {
            err = r.message;
            return false;
        }
        return true;
    }
    std::vector<filestore::DirEntry> entries;
    if (const auto r = store_.list(path, false, entries); !r.ok()) {
        err = r.message;
        return false;
    }
    for (const auto& e : entries) {
        if (!removeRecursive(store_.join(path, e.name), err)) {
            return false;
        }
    }
    const auto r = store_.remove(path);   // 现在空了，能删掉
    if (!r.ok()) {
        err = r.message;
        return false;
    }
    return true;
}

bool RemoteFs::collectItems(const std::string& absDir, const std::string& relPrefix, std::vector<filestore::ArchiveItem>& items,
                            std::uint64_t& bytes) const
{
    std::vector<filestore::DirEntry> entries;
    if (!store_.list(absDir, false, entries).ok()) {
        return true;   // 某一层读不了就跳过它，不因此让整次打包失败
    }
    for (const auto& e : entries) {
        if (e.isDir) {
            // 空目录也要进包：只收文件会让"解出来少了几个空目录"，
            // 而空目录有时是有意义的（占位、目录结构约定）。
            const std::string rel = relPrefix.empty() ? e.name : relPrefix + "/" + e.name;
            filestore::ArchiveItem dirItem;
            dirItem.sourcePath = absDir + "/" + e.name;
            dirItem.entryName = rel + "/";
            items.push_back(std::move(dirItem));

            if (!collectItems(absDir + "/" + e.name, rel, items, bytes)) {
                return false;
            }
            continue;
        }
        bytes += e.size;
        if (items.size() >= kMaxPackFiles || bytes > kMaxPackBytes) {
            return false;
        }
        filestore::ArchiveItem item;
        item.sourcePath = absDir + "/" + e.name;
        item.entryName = relPrefix.empty() ? e.name : relPrefix + "/" + e.name;
        items.push_back(std::move(item));
    }
    return true;
}

std::string RemoteFs::packDirectory(const std::string& absDir, std::string& err) const
{
    std::vector<filestore::ArchiveItem> items;
    std::uint64_t bytes = 0;
    if (!collectItems(absDir, std::string(), items, bytes)) {
        err = "目录过大（超过 " + std::to_string(kMaxPackFiles) + " 个文件或 256 MiB），请分批取回";
        return std::string();
    }
    if (items.empty()) {
        err = "目录是空的";
        return std::string();
    }

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = std::filesystem::temp_directory_path() / ("relayer-pack-" + std::to_string(stamp) + ".tar.xz");

    filestore::TarXzArchiver archiver(store_);
    filestore::ArchiveOptions options;
    // 级别 1：传输场景里网络是瓶颈，压缩比多省的那点字节不值"多等 30 秒"
    // （PROTOCOL.md §11.10.3）。
    options.compressionLevel = 1;
    std::vector<std::string> skipped;
    const auto st = archiver.create(path.string(), items, options, skipped);
    if (!st.ok()) {
        std::error_code ec;
        std::filesystem::remove(path, ec);   // 半成品不能留下
        err = "打包失败：" + st.message;
        return std::string();
    }
    return path.string();
}

}   // namespace relayer::cli
