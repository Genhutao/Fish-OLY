// OLY · replica —— 主备复制（M2 多节点·数据面）。
// 判据（docs/03-decisions.md）：节点 kill -9 接管 < 1s 且零事件丢失。这里的"零丢失"
// 必须精确到**已镜像前缀**：异步复制的 RPO = 一个复制周期，不承诺"尚未镜像的尾段"
// （那等于同步复制，代价是主节点每个提交都等一次网络 fsync）。
//
// 与归档（tier）同纪律、不同目的：
//   tier    = 历史深查询（不是真相；可丢、可重建、可换引擎）；
//   replica = 接管来源（必须与主逐字一致——不一致的副本，接管只是换一种说法的丢数据）。
// 三条硬纪律：
//   ① 只送**持久前缀**（durable 游标）：页缓存里有、盘上没有的记录不得进入副本。
//   ② 发送侧**不存本地游标**：每轮向备份要 durable 游标，只送其后记录。本地游标一旦
//      与备份漂移（回包丢失 / 备份回滚 / 主重启），两侧就各按各的游标切片——而这种
//      漂移**不会报错**，它只会让副本缺一段，同时所有观测面都显示正常。
//   ③ 收包侧**验证而不重封**（logdb::append_replicated）：链分叉必须报错，不得自愈。
//
// 目录布局 = 段存储原样（root/<sid>）：接管 = 用本节点 replica_root 作为 store_root
// 起一次恢复，不需要导出/导入，也不需要第二套读面。
//
// 线程：复制线 1 条（预算表 replica=1，启用时；与归档线同形态，不借会话 loop /
// api io / compute 池）。收包 handler 跑在 rpc 线程上，只做页缓存 append（不 fsync）；
// 收口（fsync）由复制线的 sync_all 推进——"回执 ≠ 持久"在这里是显式的两段。
#pragma once

#include "oly/core/result.hpp"
#include "oly/events/envelope.hpp"
#include "oly/logdb/store.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace oly::replica {

// ── 批量线上载荷 ────────────────────────────────────────────────────────────
// payload = u32 count | (u32 len | encode_envelope 原文)*
// 每帧自带 hash（decode_envelope 校验），截断/错位由长度与逐帧校验发现；不再叠一层
// crc——链本身就是完整性证明，多一层只是重复。
// 帧数上界挡住"用一个 4 字节 count 申请巨量内存"的坏包（分配前先看长度）。
inline constexpr std::size_t kMaxBatchFrames = 8192;
std::string encode_batch(std::span<const events::EventEnvelope> batch);
Result<std::vector<events::EventEnvelope>> decode_batch(std::string_view payload);

// rpc 端点名（payload 见 encode_batch；节点由 Channel 指定）。
inline constexpr std::string_view kAppendMethod = "replica.append";
inline constexpr std::string_view kCursorMethod = "replica.cursor";

// ── 发送面 ──────────────────────────────────────────────────────────────────
// 源读面 = 对段存储的最小耦合面（依赖函数而非类型：换存储引擎时复制零改动）。
struct StreamSource {
    std::function<std::optional<uint64_t>()> durable_seq;   // 只送已收口前缀
    std::function<Result<std::vector<events::EventEnvelope>>(uint64_t from, std::size_t limit)>
        read_range;
};

// 备份节点面（seam）：真实现 = rpc::Channel（Local/Loop/TCP 同一调用面）。
// 独立成接口而非直接依赖 rpc：复制语义（游标/幂等/追平）不该被传输层拖着测。
class Shipper {
public:
    virtual ~Shipper() = default;
    // 备份侧**持久**游标（空 = 尚无记录）。发送侧的唯一对齐源（纪律②）。
    virtual Result<std::optional<uint64_t>> durable_cursor(std::string_view stream) = 0;
    // 送一批：成功 = 备份已按序接收（页缓存可见，不保证已 fsync）。
    virtual Result<void> append(std::string_view stream, std::string_view payload) = 0;
};

// ── 收包面（备份节点）──────────────────────────────────────────────────────
struct ReceiverOptions {
    logdb::StoreOptions store{};   // 段存储参数（fsync 由复制线 sync_all 收口）
    // P1-6 fencing epoch. Higher values win; a lower append/cursor is rejected.
    // 0 = legacy unfenced mode (only valid while no epoch has ever been persisted).
    std::uint64_t epoch = 0;
};

class Receiver {
public:
    // root = 副本根（接管时直接当 store_root 用）。
    explicit Receiver(std::filesystem::path root, ReceiverOptions opt = {});
    ~Receiver() = default;
    Receiver(const Receiver&) = delete;
    Receiver& operator=(const Receiver&) = delete;

    // 收包（rpc 线程）：解码 → 取/建该流段存储 → append_replicated（只到页缓存）。
    // 幂等三态：
    //   · 整批已在本地（回包丢失后的重发）→ 直接成功，返回本地游标；
    //   · 部分重叠 → 丢掉已有前缀，只追加尾部（尾部仍须从本地 head 起连续）；
    //   · 中间缺口 / 链分叉 → 显式失败（等重发，绝不自愈）。
    // 返回追加后的**页面缓存**游标（已可见，未持久）。
    // epoch 是 P1-6 fencing token：低于已持久 epoch 的调用显式失败（replica:fenced）。
    Result<uint64_t> append(std::string_view stream, std::string_view payload,
                            std::uint64_t epoch = 0);

    // 持久化/提升 epoch。启动期调用：备份被提升为新主时必须先取更高 epoch。
    // 只增不减；0 仅在没有既有 epoch 时被接受。
    Result<void> adopt_epoch(std::uint64_t epoch);
    std::uint64_t epoch();

    // 备份侧持久游标（发送侧唯一对齐源）。未建流 = 空。
    // 本实例没收过包但盘上已有（重启形态）→ 打开既有段取游标；盘上也没有 →
    // 直接返回空（探询游标**不建目录**：那会让"问一句"变成"多一个空副本"）。
    std::optional<uint64_t> durable_cursor(std::string_view stream);
    // Epoch-aware cursor probe: a stale primary learns it is fenced here too.
    Result<std::optional<uint64_t>> durable_cursor(std::string_view stream,
                                                   std::uint64_t epoch);

    // 收口：所有脏流 fsync（推动持久游标）。返回本轮收口的流数；失败保留脏标记
    // （下轮重试），并返回错误供调用方记录。
    Result<std::size_t> sync_all();

    // 观测 / 接管：某流段存储（未建 = nullptr）、已建流清单、落盘目录。
    std::shared_ptr<logdb::SegmentStore> store(std::string_view stream);
    std::vector<std::string> streams() const;
    std::filesystem::path path_of(std::string_view stream) const;
    const std::filesystem::path& root() const noexcept { return root_; }

private:
    struct Entry {
        std::shared_ptr<logdb::SegmentStore> store;
        // 同一 FILE* 有两个入口（收包 append / 收口 sync）：必须串行化本流，
        // 而不是整个注册表——一条流慢不该让其它流的收包排队。
        std::mutex mu;
        bool dirty = false;
    };
    Result<std::shared_ptr<Entry>> entry_for(std::string_view stream);
    // 只打开**已存在**的副本（重启后的游标查询/接管前观测）；不存在返回 nullptr。
    std::shared_ptr<Entry> entry_if_exists(std::string_view stream);
    std::shared_ptr<Entry> find(std::string_view stream) const;
    Result<std::filesystem::path> dir_of(std::string_view stream) const;

    std::filesystem::path root_;
    ReceiverOptions opt_;
    Result<void> ensure_epoch_loaded();
    Result<void> persist_epoch(std::uint64_t epoch);
    mutable std::mutex fence_mu_;
    std::uint64_t epoch_ = 0;
    bool epoch_loaded_ = false;
    mutable std::mutex map_mu_;
    std::map<std::string, std::shared_ptr<Entry>, std::less<>> entries_;
};

// ── 发送服务（复制线）───────────────────────────────────────────────────────
struct StreamStatus {
    std::string stream;
    std::optional<uint64_t> source;     // 源持久游标
    std::optional<uint64_t> mirrored;   // 备份持久游标（本轮确认值）
    uint64_t lag = 0;                   // 已持久但备份尚未确认的记录数
};

class ReplicaService {
public:
    struct Options {
        std::size_t batch_rows = 512;   // 单批记录数（往返摊销）
        uint32_t interval_ms = 1000;    // 复制线周期（0 = 不轮询，仅手动 run_once）
        bool autostart = false;
        // 本节点同时承担备份角色时非空：每轮先把收到的页缓存收口成持久前缀。
        // 备份节点也必须有一条复制线——否则"回执"永远不升级成"持久"。
        Receiver* receiver = nullptr;
        std::string peer;               // 观测用节点名
    };

    // ship 可为空：只承担备份角色的节点没有发送面，但**仍需要这条线**——收包收口
    // （sync_all）必须在某条线程上推进，否则"回执"永远不升级成"持久"。
    explicit ReplicaService(Shipper* ship, Options opt = {});
    ~ReplicaService();
    ReplicaService(const ReplicaService&) = delete;
    ReplicaService& operator=(const ReplicaService&) = delete;

    // 登记一条流（键用 events::stream_key；同键重复登记 = 替换）。
    void attach(std::string stream, StreamSource src);
    bool detach(std::string_view stream);

    // 一轮：① 收包收口（本节点是备份时）② 逐流追平。返回本轮送出的记录数。
    // 与复制线同一条路径（pass 互斥）——运维"手动追平"不需要另一套实现。
    std::size_t run_once();

    void start();
    void stop() noexcept;

    std::vector<StreamStatus> status() const;
    std::string last_error() const;
    // P1-6: a replica rejected our epoch. Once set, the host must stop accepting
    // writes; this is a one-way latch for the process lifetime.
    bool fenced() const noexcept { return fenced_.load(std::memory_order_acquire); }
    std::size_t streams() const noexcept;

private:
    struct Entry {
        std::string key;
        StreamSource src;
        std::optional<uint64_t> mirrored;   // 最近一次确认的备份持久游标
        std::optional<uint64_t> source;     // 最近一次读到的源持久游标
        uint64_t lag = 0;
    };

    void run_loop();
    void refresh_status(const std::vector<std::shared_ptr<Entry>>& pass);
    void note_error(std::string text);
    // 单流追平：要游标 → 读数 → 送批。返回送出条数。
    Result<std::size_t> ship_one(Entry& e);

    Shipper* ship_ = nullptr;
    Options opt_;

    // 锁序：pass_mu_ → mu_（run_once / refresh_status）。attach/detach 只取 mu_。
    mutable std::mutex pass_mu_;   // 序列化 pass（复制线 + 手动 run_once）
    mutable std::mutex mu_;        // 注册表 + 状态缓存
    std::map<std::string, std::shared_ptr<Entry>, std::less<>> entries_;
    std::map<std::string, StreamStatus, std::less<>> status_;

    mutable std::mutex err_mu_;
    std::string last_error_;
    std::atomic<bool> fenced_{false};

    std::mutex wait_mu_;
    std::condition_variable cv_;
    bool stopping_ = false;
    std::thread worker_;
};

}   // namespace oly::replica
