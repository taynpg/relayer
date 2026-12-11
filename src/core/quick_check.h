#pragma once

#include <QString>

namespace relayer::core {

// relayFile 的「粗校验」：文件大小 + 前 64 KiB 的 SHA256 指纹。
// 返回十六进制字符串；文件打不开时返回空串。size 可选地回传文件总长。
QString quickFingerprint(const QString& path, quint64* size = nullptr);

// 两个文件是否"粗判一致"：任一侧算不出指纹或大小不同时一律按不一致处理，
// 宁可多问一次，也不替用户判定"一样，覆盖也没关系"。
bool quickCheckMatches(const QString& localPath, const QString& incomingFingerprint,
                       quint64 incomingSize);

} // namespace relayer::core
