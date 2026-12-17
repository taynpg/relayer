#pragma once

#include <QString>

namespace relayer::core {

// How a file's rough-check fingerprint is computed. The initiator decides the
// mode per file and sends it over the wire so both sides hash the same way --
// sending only a size threshold would let the two ends pick different modes
// for a file whose size sits near the boundary.
enum class FingerprintMode : quint8 {
    Samples = 1,  // evenly spread sample points (large files)
    FullHash = 2, // whole-file SHA256 (small files)
};

inline constexpr int kQuickSampleCount = 10;
inline constexpr int kQuickSampleBlockSize = 4 * 1024;
// Default upper size (inclusive) for whole-file hashing. 512 KiB matches the
// small-file-heavy case; 0 disables full hashing and always samples.
inline constexpr quint64 kDefaultFingerprintThreshold = 512 * 1024;

// Small files get an exact whole-file hash; larger ones use distributed
// sampling. `threshold` is the inclusive upper size for FullHash; a threshold
// of 0 disables full hashing. Kept as a pure function so the boundary is testable.
FingerprintMode fingerprintModeForSize(quint64 size, quint64 threshold);

// 覆盖前内容粗判：文件大小 + 指纹摘要（按 mode 决定全文件精检或分布式采样）。
// 分布式采样在文件内均匀取 10 点、每点 4 KiB，覆盖首尾；全文件精检对整个
// 文件做 SHA256。两种模式输出都是一个固定 32 字节摘要（hex 64 字符），
// 协议字段与传输开销不变。返回十六进制字符串；文件打不开时返回空串。
// size 可选地回传文件总长。
QString quickFingerprint(const QString& path, quint64* size = nullptr,
                         FingerprintMode mode = FingerprintMode::Samples);

// 两个指纹是否"粗判一致"。指纹摘要内部已经把文件真实大小（le64(total)）
// 一起做了哈希，所以指纹相等即表示大小和采样/全量内容都相等。判定必须只以
// 指纹为准：不要额外比较从目录快照带来的 size，那个值可能陈旧（文件在列目录
// 后被改动），会让内容相同的文件被误判成不一致。
inline bool fingerprintsMatch(const QString& incomingFingerprint,
                              const QString& localFingerprint)
{
    return !incomingFingerprint.isEmpty() && !localFingerprint.isEmpty()
            && incomingFingerprint == localFingerprint;
}

// 本地文件是否与"给定指纹 + 给定大小"匹配。调用方要保证 incomingSize 是
// 准确的期望值（测试/校验用途）；生产传输判定请用 fingerprintsMatch()。
bool quickCheckMatches(const QString& localPath, const QString& incomingFingerprint,
                       quint64 incomingSize,
                       FingerprintMode mode = FingerprintMode::Samples);

} // namespace relayer::core
