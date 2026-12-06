// OLY · logdb —— 段存储（05 §2–3）：每流一个目录、段内批次组帧、CRC 校验、按大小滚动。
// committed_seq() 是可读游标，不是刷盘证明；严格发布还须校验持久游标。
// 段头 = [magic "OLYSEG1"][u16 format][u8 kind][16B stream id][u64 start_seq][u32 header crc]
// 批次 = [u32 count][u64 first_seq][records…（u32 len + envelope）][u32 crc(records)]
// 哈希链跨记录、跨段、跨批次连续；本实现为链的唯一属主（写端 seal，读端全链校验）。
#pragma once

#include "oly/logdb/stream_log.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <vector>

namespace oly::logdb {

struct StoreOptions {
    std::uintmax_t max_segment_bytes = 128ull << 20;   // 128MB/段（05 §2）
    // 默认执行文件同步；显式关闭只提供页缓存语义，不提供持久证明。
    bool fsync_on_commit = true;
};

class SegmentStore final : public StreamLog {
public:
    const events::StreamRef& stream_ref() const noexcept override { return stream_; }
    WriteTarget write_target() noexcept override { return this; }
    // 打开（当前为全新打开；断线续写经清单重建是 M0-2 事项）
    static Result<SegmentStore> open(const std::filesystem::path& dir,
                                     events::StreamRef stream,
                                     uint64_t start_seq,
                                     StoreOptions options = {});
    // 移动语义手写：游标投影是 std::atomic（不可移动/复制），默认移动会被删除；
    // 而 open() 返回值与分片搬 store 都依赖移动。索引锁是 unique_ptr（可移动）。
    SegmentStore(SegmentStore&& o) noexcept
        : dir_(std::move(o.dir_)),
          stream_(o.stream_),
          opts_(o.opts_),
          start_seq_(o.start_seq_),
          head_seq_(o.head_seq_),
          committed_(o.committed_),
          prev_hash_(o.prev_hash_),
          cur_(std::move(o.cur_)),
          cur_bytes_(o.cur_bytes_),
          cur_index_(o.cur_index_),
          head_proj_(o.head_proj_.load(std::memory_order_relaxed)),
          committed_proj_(o.committed_proj_.load(std::memory_order_relaxed)),
          durable_proj_(o.durable_proj_.load(std::memory_order_relaxed)),
          index_mu_(std::move(o.index_mu_)),
          index_(std::move(o.index_)) {}
    SegmentStore& operator=(SegmentStore&& o) noexcept {
        if (this == &o) return *this;
        dir_ = std::move(o.dir_);
        stream_ = o.stream_;
        opts_ = o.opts_;
        start_seq_ = o.start_seq_;
        head_seq_ = o.head_seq_;
        committed_ = o.committed_;
        prev_hash_ = o.prev_hash_;
        cur_ = std::move(o.cur_);
        cur_bytes_ = o.cur_bytes_;
        cur_index_ = o.cur_index_;
        head_proj_.store(o.head_proj_.load(std::memory_order_relaxed),
                         std::memory_order_relaxed);
        committed_proj_.store(o.committed_proj_.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
        durable_proj_.store(o.durable_proj_.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
        index_mu_ = std::move(o.index_mu_);
        index_ = std::move(o.index_);
        return *this;
    }
    ~SegmentStore() override = default;
    SegmentStore(const SegmentStore&) = delete;
    SegmentStore& operator=(const SegmentStore&) = delete;

    // 追加一批：分配/校验 seq → 逐条接链 seal → 组帧 + CRC → 落盘（可选 fsync）。
    // envelope.seq == 0 时由存储分配；否则必须等于预期头 seq。
    // E3.1（docs/04-engineering.md）：本入口 = 直接提交面（bootstrap/同步调用方）——返回成功
    // 即已持久。writer 车道走 write_batch + sync 两段式（组提交摊销 fsync）。
    Result<void> append(std::span<events::EventEnvelope> batch) override;

    // writer 车道两段式：write_batch 推进可读游标，sync 才推进收口游标。
    // 关闭文件同步时，收口游标也不能作为持久确认。
    Result<void> write_batch(std::span<events::EventEnvelope> batch, bool page_flush);
    Result<void> sync();

    // 仅用于独占启动恢复：重新校验打开时的前缀，并实际同步各段。不可在 reactor 调用。
    Result<void> sync_recovered_prefix() override;

    // 复制接入（M2 主备）：吸收**对端已封链**的记录。与 append 的差别是判据方向：
    //   append     = 本存储是链的**属主**：按自己的游标给 seq、按自己的链头重封；
    //   replicated = 本存储是**从属**：验证对端记录（seq 显式连续、prev_hash 接上
    //                本地链头、hash 与规范字节逐字一致），任一不符整批拒绝。
    // 为什么不能复用 append：append 会静默改写 env.seq / env.prev_hash 再重封——两侧
    // 链一旦分叉，分歧会被"自愈"成两份各自合法、内容不同的副本。那是复制里最难查的
    // 故障（两边都能重放、都对不上，且没有任何一方报错）。
    // fsync_tail = false 仅用于"回执不等于持久"的路径（复制收包：页缓存可见即应答，
    // 持久游标由复制线另行 sync 推进；发送侧只认持久游标，不会因此丢事件）。
    // 参数用 span<events::EventEnvelope>（非 const）与 append 同形：本函数不改写元素，
    // 但 MSVC 14.51 在 out-of-class 定义上无法匹配类内的 span<const T> 参数声明
    // （C2511，实测；同类成员用 span<T> 即通过）。改回 const 需要一个能匹配的编译器。
    Result<void> append_replicated(std::span<events::EventEnvelope> batch, bool fsync_tail);

    // 完成游标（05 §3：由它驱动发布与应答）。空 = 尚无已提交记录。
    // 跨线程可读（归档/读面）：返回值来自写者发布的原子投影，不是 plain 成员。
    std::optional<uint64_t> committed_seq() const noexcept override {
        return unpack(committed_proj_.load(std::memory_order_acquire));
    }

    // 仅刷新页缓存时 sync 游标也会推进；将 durable_seq() 用作 fsync 锚点前须核对此开关。
    bool sync_is_durable() const noexcept override { return opts_.fsync_on_commit; }

    // 持久游标：sync() 收口之后才推进（committed 在 write_batch 时就已推进，
    // 两者在页缓存与磁盘之间有一段窗口）。归档只允许消费已收口前缀。
    std::optional<uint64_t> durable_seq() const noexcept override {
        return unpack(durable_proj_.load(std::memory_order_acquire));
    }

    // 写端下一条待写 seq（append 用 stream 分配时的权威来源）。空流 = start_seq。
    uint64_t head_seq() const noexcept override { return head_proj_.load(std::memory_order_acquire); }

    // E2.5：从批次索引锚点起验证链，不重扫更早的历史。
    // P23：末段尾部断批可返回完整前缀，非末段链损坏仍为硬错误。
    Result<std::vector<events::EventEnvelope>> read_range(uint64_t from_seq,
                                                          std::size_t limit) const override;

    // ── 尾读（docs/04-engineering.md P1）───────────────────────────────────────
    // 取 seq < before_seq 的**最后**至多 limit 条，按 seq 升序返回；
    // type_filter 非空时只收该事件类型（空 = 不限）。
    // 与 read_range 的差别：read_range 的 limit 是"从 from 起的**前** N 条"，
    // 要"最后 N 条"就得先知道头 seq —— 那正是本函数要避免的全链扫描。
    // 做法：按批次索引**从尾部倒着**逐批解码，凑够 limit 条即停；每批一次 seek
    // （同段内复用 FILE*），批内逐条校验 seq 递增与 prev_hash 相接，批首锚点
    // 取自索引（建索引时已全链校验）。
    // 索引可能滞后于写端（只读实例 open 后不再增长）——滞后只意味着**少读到最新
    // 几批**，绝不是读到错的：调用方本就以内存尾窗并集补齐（见 R9 首读重建）。
    // record_budget = 最多解码的记录数（0 = min(limit*32, 10000)）：防"几乎没有
    // 消息事件的会话"退化成全量扫。耗尽即返回已得窗口并置 truncated。
    using TailRead = logdb::TailRead;
    Result<TailRead> read_tail(uint64_t before_seq, std::size_t limit,
                              std::string_view type_filter = {},
                              std::size_t record_budget = 0) const override;

    // 索引规模（观测/基准用；派生层，N2 可重建）
    std::size_t index_batches() const noexcept {
        const std::shared_lock lk(*index_mu_);
        return index_.size();
    }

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
    // 已封链批次的公共写段（write_batch 与 append_replicated 共用）：尺寸预估 →
    // 必要时滚动 → 组帧 → 落盘 → 游标/索引。wires 与 batch 同序等长，调用方保证
    // seq 从 first_seq 起连续；new_head 是本批末条 hash（成功后才接链——失败不推进，
    // 存储不会停在"链头已前进、盘上却没有对应记录"的半状态）。
    Result<void> write_sealed(uint64_t first_seq, const ContentId& anchor,
                              const ContentId& new_head,
                              std::span<const events::EventEnvelope> batch,
                              std::vector<std::vector<std::byte>> wires, bool page_flush);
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

    // 游标投影的哨兵：seq 是真实数据域（0..UINT64_MAX-1），留最后一位表示"尚无记录"。
    static constexpr uint64_t kNoSeq = std::numeric_limits<uint64_t>::max();
    static std::optional<uint64_t> unpack(const uint64_t v) noexcept {
        return v == kNoSeq ? std::nullopt : std::optional<uint64_t>{v};
    }
    // 发布游标：写者（唯一）改完 plain 成员后调用；release 保证此前写入可见。
    void publish_cursors() noexcept {
        head_proj_.store(head_seq_, std::memory_order_release);
        committed_proj_.store(committed_.has_value() ? *committed_ : kNoSeq,
                              std::memory_order_release);
    }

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
    // 读侧（REST 历史 / 归档镜像）可能来自其它线程：plain 成员只归写者线程所有，
    // 跨线程读面一律走下面三个原子投影（单写者发布，读侧无锁）。
    std::atomic<uint64_t> head_proj_{0};
    std::atomic<uint64_t> committed_proj_{kNoSeq};
    std::atomic<uint64_t> durable_proj_{kNoSeq};
    // 批次索引：写者 push_back（可能重分配）与读侧遍历并发 = UB。
    // 读少写多 → 读写锁（读共享/写独占），只护索引，不护文件 I/O。
    // unique_ptr 而非值成员：SegmentStore 必须保持可移动（open 返回、分片搬 store），
    // 而 shared_mutex 不可移动。索引本就是派生层，这点间接成本无意义优化。
    mutable std::unique_ptr<std::shared_mutex> index_mu_ =
        std::make_unique<std::shared_mutex>();
    std::vector<BatchIndex> index_;   // E2.5：批次边界索引（按 first_seq 升序）
};

}   // namespace oly::logdb
