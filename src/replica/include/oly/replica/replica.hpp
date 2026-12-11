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
#include <chrono>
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
// P1-6 租约端点：无流后缀（租约属于代次而不是某条流），payload = u64 epoch，
// 应答 = 授予窗口毫秒的十进制文本；0 = 对端不授予租约。
inline constexpr std::string_view kLeaseMethod = "replica.lease";
// P1-6 承诺端点（quorum 的 RequestVote）：payload = u64 epoch。
// 语义 = "若 epoch 比我见过的都新，我持久承诺不再接受更低代次"。
// 与 lease 的区别：lease 只在代次相同时授予窗口，promise 会**抬升**代次并作废旧租约。
// 多数派都承诺之后，旧主的续租必然被其中至少一个节点拒绝——这是"至多一个写者"
// 在多节点下的证明，而不是靠等旧租约自然过期。
inline constexpr std::string_view kPromiseMethod = "replica.promise";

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
    // 租约续期（P1-6）：备份授予本方在多长窗口内仍是唯一合法写者（毫秒）。
    // 0 = 对端不支持租约——调用方不得据此宣称 fencing，只能退回旧形态。
    // 默认实现即"不支持"，避免每个 seam 假件都被迫编造时间语义。
    virtual Result<std::uint64_t> renew_lease() { return std::uint64_t{0}; }
    // 多数派承诺（quorum 的 RequestVote）：请对端在 epoch 前持久承诺不再接受更低代次。
    // 成功 = 对端已落盘（不是"收到了"）。默认不支持。
    virtual Result<void> promise(const std::uint64_t epoch) {
        (void)epoch;
        return unexpected(err("replica:no-promise", "shipper does not support quorum promises"));
    }
};

// ── 收包面（备份节点）──────────────────────────────────────────────────────
struct ReceiverOptions {
    logdb::StoreOptions store{};   // 段存储参数（fsync 由复制线 sync_all 收口）
    // P1-6 fencing epoch. Higher values win; a lower append/cursor is rejected.
    // 0 = legacy unfenced mode (only valid while no epoch has ever been persisted).
    std::uint64_t epoch = 0;
    // P1-6 租约窗口（毫秒）。0 = 不授予租约（旧形态：提升不受旧主任意写窗口约束）。
    // 授予方是备份，因为它唯一知道"某代主还能写多久"；提升必须等这个窗口耗尽，
    // 否则新主与仍可写的旧主会同时对外服务——副本干净，答案却是两份。
    std::uint64_t lease_ms = 0;
    // 墙钟注入（租约截止要跨重启持久化，只能用 system_clock）。
    // 默认 system_clock::now；测试注入固定时刻以避开真实等待。
    std::function<std::chrono::system_clock::time_point()> wall_now;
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
    // 若当前仍有一份未过期租约（旧主可能正在写），提升被拒绝（replica:lease-hold）：
    // 这条检查是"至多一个写者"的唯一强制点，不能靠运维自觉等待。
    Result<void> adopt_epoch(std::uint64_t epoch);
    std::uint64_t epoch();

    // 租约续期（P1-6）：仅当调用方 epoch == 已持久 epoch 时授予 lease_ms 窗口。
    // 低于 / 高于已持久 epoch 都显式拒绝——提高 epoch 是 adopt_epoch 的独占动作，
    // 续租不是另一种"悄悄晋升"。返回授予窗口毫秒；未启用租约时返回 0。
    Result<std::uint64_t> renew_lease(std::uint64_t epoch);
    // 多数派承诺（远端请求）：抬高代次并作废旧租约，不检查旧窗是否过期。
    // 承诺本身是单调安全的（只是"我不再接受更低代次"）；旧窗的等待由**新主**
    // 负责——只有它知道何时凑够多数派，也只有它能据此推迟对外可写。
    Result<void> promise(std::uint64_t epoch);
    // 当前租约截止（unix ms；0 = 无租约）。观测面，也用于决定提升还要等多久。
    std::int64_t lease_until_unix_ms();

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
    // 租约落盘形如 fence.epoch：原子替换 + 真实 sync，重启后仍能拒绝过早提升。
    Result<void> persist_lease(std::uint64_t epoch, std::int64_t until_unix_ms);
    std::int64_t wall_ms() const;
    mutable std::mutex fence_mu_;
    std::uint64_t epoch_ = 0;
    bool epoch_loaded_ = false;
    // 当前有效租约（epoch_lease_ == 0 表示没有）。与 epoch_ 分开存：提升要作废旧租约，
    // 但"授予过租约"这件事本身必须跨重启可见。
    std::uint64_t epoch_lease_ = 0;
    std::int64_t lease_until_unix_ms_ = 0;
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
        // P1-6 主侧租约门（毫秒）。>0 = 每轮续租并倒计时，过期即停写；
        // 0 = 不启用（无副本节点的既有形态）。窗口一律以备份授予值为准，
        // 本值只是"我愿意为一次故障容忍多久"的本地上限。
        std::uint64_t lease_ms = 0;
        // 单调时钟注入：租约倒计时必须单调（墙钟回拨会让"过期"变成"还有效"）。
        std::function<std::chrono::steady_clock::time_point()> now;
        // P1-6 quorum：投票成员（不含本节点；可含数据面对端）。非空即启用多数派：
        // 续租要凑够 (voters+1)/2+1，提升要先取得同样的多数派承诺。
        // 数据面仍是单备推送——quorum 决定"谁能写"，不决定"复制到几处"。
        std::vector<Shipper*> voters;
        // 本节点期望写权所属的代次（quorum 模式下用于重试承诺）。
        std::uint64_t quorum_epoch = 0;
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

    // ── 租约门（P1-6）──────────────────────────────────────────────────────
    // 本节点当前能否接受客户端写。三条独立理由：
    //   · fenced        —— 备份明确说"你已被更新的代次取代"（终局，锁存）；
    //   · lease-pending —— 启用租约但还没成功续过一次（重启后必须先取租约）；
    //   · lease-expired —— 最后一轮续租的窗口已耗尽（分区中旧主的唯一刹车）。
    // 未启用租约（lease_ms=0 或对端不支持）时只看 fenced，与旧形态逐字一致。
    bool writes_blocked() const;
    // 阻塞理由（"fenced" / "lease-pending" / "lease-expired" / 空 = 可写）。
    std::string_view write_block_reason() const;
    // 剩余租约毫秒（0 = 无有效租约）。观测面。
    std::uint64_t lease_remaining_ms() const;
    bool lease_supported() const noexcept {
        return lease_supported_.load(std::memory_order_acquire);
    }
    // 立即续租一次（装配期用：不能等一个 interval 才有写权）。持 pass 互斥。
    Result<std::uint64_t> renew_now();
    // 换取多数派承诺（装配期 / 每轮重试）。成功 = 已凑够 quorum；失败 = 仍不可写。
    // 成功后起算一个租约窗口的 promotion-hold：活分区的旧主可能仍在其旧窗内写。
    Result<std::size_t> promise_quorum(std::uint64_t epoch);
    bool quorum_enabled() const noexcept { return !voters_.empty(); }
    std::size_t quorum_need() const noexcept;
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
    // 一轮续租（调用方已持 pass_mu_）。成功即把截止时刻推到 now + 授予窗口。
    void renew_lease_pass();
    // 承诺轮（调用方已持 pass_mu_）：quorum 未达成时每轮重试。返回是否已达成。
    bool promise_quorum_pass(std::uint64_t epoch);
    std::int64_t now_ms() const;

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
    // 租约状态必须被 API 线程无锁读，故用 atomic；写只在复制线（单写者）。
    std::atomic<bool> lease_supported_{false};
    std::atomic<std::int64_t> lease_until_ms_{0};   // 0 = 尚未持有
    // quorum：投票成员（不拥有）。装配期定容，运行期只读。
    std::vector<Shipper*> voters_;
    std::atomic<std::uint64_t> quorum_epoch_{0};
    // 取得多数派的时刻起算的保守窗口：旧主可能仍在自己的旧窗内写。
    std::atomic<std::int64_t> promotion_hold_until_ms_{0};

    std::mutex wait_mu_;
    std::condition_variable cv_;
    bool stopping_ = false;
    std::thread worker_;
};

}   // namespace oly::replica
