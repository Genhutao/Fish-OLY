// OLY · logdb —— 段存储（05 §2–3）：每流一个目录、段内批次组帧、CRC 校验、按大小滚动。
// 纪律：先持久后可见——append() 返回成功即该批已持久，committed_seq() 为完成游标。
// 段头 = [magic "OLYSEG1"][u16 format][u8 kind][16B stream id][u64 start_seq][u32 header crc]
// 批次 = [u32 count][u64 first_seq][records…（u32 len + envelope）][u32 crc(records)]
// 哈希链跨记录、跨段、跨批次连续；本实现为链的唯一属主（写端 seal，读端全链校验）。
#pragma once

#include "oly/core/result.hpp"
#include "oly/events/envelope.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace oly::logdb {

struct StoreOptions {
    std::uintmax_t max_segment_bytes = 128ull << 20;   // 128MB/段（05 §2）
    // P6：默认持久化。此前默认 false 且全仓无处置真——「先持久后可见」的声明
    // 与实现不符（崩溃即丢已应答事件）。压测/易失场景可显式关闭。
    bool fsync_on_commit = true;
};

class SegmentStore {
public:
    // 打开（当前为全新打开；断线续写经清单重建是 M0-2 事项）
    static Result<SegmentStore> open(const std::filesystem::path& dir,
                                     events::StreamRef stream,
                                     uint64_t start_seq,
                                     StoreOptions options = {});
    SegmentStore(SegmentStore&&) noexcept = default;
    SegmentStore& operator=(SegmentStore&&) noexcept = default;
    ~SegmentStore() = default;
    SegmentStore(const SegmentStore&) = delete;
    SegmentStore& operator=(const SegmentStore&) = delete;

    // 追加一批：分配/校验 seq → 逐条接链 seal → 组帧 + CRC → 落盘（可选 fsync）。
    // envelope.seq == 0 时由存储分配；否则必须等于预期头 seq。
    // E3.1（docs/14 §2）：本入口 = 直接提交面（bootstrap/同步调用方）——返回成功
    // 即已持久。writer 车道走 write_batch + sync 两段式（组提交摊销 fsync）。
    Result<void> append(std::span<events::EventEnvelope> batch);

    // writer 车道两段式：write_batch 落盘不收口（page_flush = fflush 到页缓存），
    // sync 收口（fflush + fsync；组提交一 store 一次）。committed_seq() 在收口后
    // 推进——两段之间读端不得消费半提交态。
    Result<void> write_batch(std::span<events::EventEnvelope> batch, bool page_flush);
    Result<void> sync();

    // 完成游标（05 §3：由它驱动发布与应答）。空 = 尚无已提交记录。
    std::optional<uint64_t> committed_seq() const noexcept { return committed_; }

    // 从 from_seq（含）读取至多 limit 条。**E2.5 段索引快路径**：索引命中的
    // from_seq 直接 seek 到所属批次，跳过前置全链解码（链校验从索引锚点起算——
    // 锚点在建立索引时已全链校验）；未命中/从头读才走全链路径。
    // P23 容忍面：末段尾部断批（shadow 半写/断电）→ 截断读取 + WARN（完好前缀
    // 照常返回）；非末段链损坏仍为硬错误。
    Result<std::vector<events::EventEnvelope>> read_range(uint64_t from_seq, std::size_t limit) const;

    // 索引规模（观测/基准用；派生层，N2 可重建）
    std::size_t index_batches() const noexcept { return index_.size(); }

private:
    SegmentStore() = default;

    // 段索引条目（E2.5）：批次边界 →（段序号，段内偏移，批次首 seq，批次前链锚点）。
    // 派生层：open() 全册重建，write_batch 增量追加；容量 = 批次数（非记录数）。
    struct BatchIndex {
        uint64_t first_seq = 0;
        std::uint32_t seg = 0;       // 段文件序号（seg-XXXXXXXX.log 的 X）
        std::uintmax_t offset = 0;   // 批次头（count 字段）在段文件内的偏移
        ContentId prev_hash{};       // 本批首条记录的 prev_hash（链校验锚点）
    };

    Result<void> roll_segment(uint64_t seg_start_seq);
    Result<void> build_index();
    // 从段文件序号 seg_file_index 的 offset 起读（from_first_seg = 从首段起；
    // offset == kNoSeek 表示文件位置已在段头之后）
    Result<std::vector<events::EventEnvelope>> read_segments(bool from_first_seg,
                                                             std::uint32_t seg_file_index,
                                                             std::uintmax_t offset,
                                                             uint64_t expect_seq, ContentId prev,
                                                             uint64_t from_seq,
                                                             std::size_t limit) const;

    struct FileCloser {
        void operator()(std::FILE* f) const noexcept;
    };

    std::filesystem::path dir_;
    events::StreamRef stream_{};
    StoreOptions opts_{};
    uint64_t start_seq_ = 0;
    uint64_t head_seq_ = 0;                  // 下一条待写 seq
    std::optional<uint64_t> committed_;
    ContentId prev_hash_;                    // 链续接（初始 = genesis）
    std::unique_ptr<std::FILE, FileCloser> cur_;   // 当前写段
    std::uintmax_t cur_bytes_ = 0;
    uint32_t cur_index_ = 0;
    std::vector<BatchIndex> index_;   // E2.5：批次边界索引（按 first_seq 升序）
};

}   // namespace oly::logdb
