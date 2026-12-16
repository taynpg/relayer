#pragma once

#include <QString>

namespace relayer::core {

// 覆盖前内容粗判：文件大小 + 10 个均匀分布采样点（每点 4 KiB）的 SHA256 指纹。
// 采样点覆盖文件首尾，能发现"头部相同、中后段不同"的文件；输出仍只有一个
// 固定 32 字节摘要（hex 64 字符），协议字段与传输开销不变。
inline constexpr int kQuickSampleCount = 10;
inline constexpr int kQuickSampleBlockSize = 4 * 1024;

// 返回十六进制字符串；文件打不开时返回空串。size 可选地回传文件总长。
QString quickFingerprint(const QString& path, quint64* size = nullptr);

// 两个文件是否"粗判一致"：任一侧算不出指纹或大小不同时一律按不一致处理，
// 宁可多问一次，也不替用户判定"一样，覆盖也没关系"。
bool quickCheckMatches(const QString& localPath, const QString& incomingFingerprint,
                       quint64 incomingSize);

} // namespace relayer::core
