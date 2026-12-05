// OLY · tier —— 文件归档 sink（PG sink 的换型实现 / 装配验证形态）。
// 为什么需要它：`src/tier` 的 PG 接口在无 libpq 的构建里没有实例，归档层就一直
// "实现了但没装配"——没有实例 = 没有装配 = 没有可证伪的游标行为。文件 sink 用
// 零外部依赖把同一条契约跑起来：批次原子收口、按流游标、重启续接。
//
// 格式（append-only 行式，UTF-8/ASCII 安全）：
//   seq \t stream \t type \t ts_ms \t payload_hex \n
//   · type 做反斜杠转义（\t \n \r \\），保证一行一条记录；
//   · payload 是 canonical 字节的十六进制（不做 schema 投影，原样保存）。
//
// 崩溃语义：游标**从文件内容派生**（打开时扫描），不是另存的元数据——两份状态
// 就有"谁先谁后"的问题。尾部半行（断电/ENOSPC）在打开时截断到最后一条完整记录，
// 未收口的批会整批重投（源记录不可变，重投幂等）。commit 成功 = 本批已 fflush。
#pragma once

#include "oly/tier/tier.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace oly::tier {

class FileSink final : public PgSink {
public:
    // 打开（或初始化）目录：<dir>/events.jsonl 为归档正文，<dir>/cold/ 为冷段副本。
    // 索引（每流游标）在打开时从正文重建；坏行 = 打开失败（不静默跳过）。
    static Result<std::unique_ptr<FileSink>> open(const std::filesystem::path& dir);
    ~FileSink() override;
    FileSink(const FileSink&) = delete;
    FileSink& operator=(const FileSink&) = delete;

    Result<void> begin_copy() override;
    Result<void> copy(std::span<const MirrorRow> rows) override;
    Result<void> commit() override;
    std::optional<uint64_t> last_mirrored_seq(std::string_view stream) const override;
    Result<void> attach_cold_segment(std::string_view stream, std::string_view name,
                                     std::span<const std::byte> bytes) override;

    // 运维读面：已入档行数 / 归档正文路径。
    std::uint64_t rows() const noexcept;
    const std::filesystem::path& path() const noexcept { return path_; }

private:
    struct Closer {
        void operator()(std::FILE* f) const noexcept;
    };
    FileSink(std::FILE* f, std::filesystem::path path) : f_(f), path_(std::move(path)) {}

    bool reopen_append();
    Result<void> recover_cursors();

    mutable std::mutex mu_;   // 单写者（归档线）+ 读面（REST status）并发
    std::unique_ptr<std::FILE, Closer> f_;
    std::filesystem::path path_;
    std::map<std::string, uint64_t, std::less<>> cursors_;   // stream → 已入档最大 seq
    std::uint64_t rows_ = 0;
    std::vector<MirrorRow> staged_;
    bool in_copy_ = false;
};

}   // namespace oly::tier
