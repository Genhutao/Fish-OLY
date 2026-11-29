// OLY · gateway —— 凭据池与重试决策矩阵（P09）+ 五态错误观测（P19）
//   docs/14 §3 M2-5；提案 §4.3 P09 / §4.3 P19。
//
// 为什么需要池：熔断是 (tier, provider) 的状态机，但运营现实是多凭据、不同冷却、
//   亲和不串味、失败要换号而不是把整个 provider 拉黑。池把"选号"从状态机里拆出来。
//
// 分片（shards，构造期可配，默认 8）：每凭据固定属一片，选号只在**一个分片内**
//   比 in_flight。这是"p99 与 key 数无关"的结构性依据——稳态下一次 acquire 触碰
//   1 片，片内候选数 = 总数/片数；只有全池冷却（罕见失败路径）才扫全部分片，
//   last_touched_shards() 把这件事变成可断言的事实。
//   分片数应随池规模增长：小池配大分片数会让多数分片空转（白扫），
//   大池配小分片数会让片内比较退化为全表比较。故不做编译期常量。
//
// RCU：候选表整册重制 → 原子换手（std::atomic<shared_ptr<const ...>>），
//   读侧无锁；换表期间在途请求持有的下标仍指旧表——调用方须在换表后重新 acquire。
//
// 裁剪：不做跨号续写同一条回复（提案 §4.3 裁剪条款）。换号只发生在
//   decision.prepared 之前；已推流（streamed）一律不换号，交给 P12 降级阶梯。
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace oly::gateway {

class LLMProvider;   // 前向声明：池只存适配器指针，不依赖网关实现（避免循环 include）

// ── P19 五态错误（成功 + 四类失败 + 兜底）──────────────────────────────
//   success / auth / rate / quota / upstream / other
// 二级精确类型（err_type）供管理面筛选：五态是分桶，err_type 是标签。
enum class ErrorClass : uint8_t { Success = 0, Auth, Rate, Quota, Upstream, Other, Count };
constexpr std::size_t kErrorClassCount = static_cast<std::size_t>(ErrorClass::Count);

std::string_view error_class_name(ErrorClass c) noexcept;

struct ErrorInfo {
    ErrorClass cls = ErrorClass::Other;
    std::string type;   // 精确二级类型（"context_too_long" / "network" / "429" …）

    friend bool operator==(const ErrorInfo&, const ErrorInfo&) = default;
};

// 分类（确定性、无正则、大小写不敏感）：只看错误文本的前缀/关键字。
// 未识别 → Other（宁可不换号，也不把未知错误当限流处理）。
ErrorInfo classify_error(std::string_view text);

// ── P09 重试决策矩阵 ───────────────────────────────────────────────────
// 每一条都是纯函数输出，不含时间/随机——同一输入逐位同决策（可回放）。
struct RetryDecision {
    bool retry = false;          // 是否重试
    bool switch_key = false;     // 换凭据（另一号）
    bool truncate = false;       // 同号截断上下文后重试
    bool refresh_token = false;  // 同号刷新凭据后重试
    uint64_t backoff_ms = 0;     // 重试前等待（确定性常量，不做随机抖动）
    uint64_t cooldown_ms = 0;    // 失败号冷却时长（按错误类型分半衰期）

    friend bool operator==(const RetryDecision&, const RetryDecision&) = default;
};

// streamed = 已向客户端推过内容：此时换号等于换一条回复的作者（语义断裂），
// 一律不换号、不重试——由 P12 发瞬态 partial_error 并按降级阶梯收尾。
// via_proxy = 网络错误经由全局代理：换号无效（同一出口），仍可换号重试一次
// 之外没有收益 → 决策为不重试（提案矩阵"network+全局代理→换 key 无效"）。
RetryDecision decide_retry(const ErrorInfo& err, bool streamed, bool via_proxy = false);

// ── 凭据 ───────────────────────────────────────────────────────────────
struct Credential {
    uint64_t id = 0;                  // credential_id（cost.recorded 归因）
    std::string name;                 // 账号别名（**不持密钥本体**：密钥在适配器内部）
    LLMProvider* provider = nullptr;  // 该号适配器；空 = 用网关主适配器
};

// 单号状态（分片内原子计数；读侧只读快照）
struct CredentialState {
    uint32_t in_flight = 0;
    uint64_t cooldown_until = 0;   // 0 = 未冷却
    uint64_t switched = 0;         // 因失败换走的次数（附带在 cost.recorded 上）
};

class CredentialPool {
public:
    // 默认分片数（原编译期常量）。部署期可按凭据总数调整——分片数应随池规模
    // 线性增长（片内候选 = 总数/片数），小池设 8 分片等于多数分片为空转。
    static constexpr std::size_t kDefaultShards = 8;

    explicit CredentialPool(std::vector<Credential> all,
                            std::size_t shards = kDefaultShards);

    std::size_t size() const noexcept { return slots_.size(); }
    std::size_t shards() const noexcept { return shards_; }
    std::shared_ptr<const std::vector<Credential>> credentials() const noexcept {
        return creds_.load(std::memory_order_acquire);
    }

    // RCU 换表（管理面低频）：整册重制后换手；在途下标会失效，调用方须重新 acquire。
    // 冷却/在途/换号计数按 credential_id 迁移（同 id 同状态，不因换表丢冷却）。
    void replace(std::vector<Credential> all);

    // 选号：轮转起点 → 分片 → 片内最小 in_flight（平手取 id 小者，确定性）。
    // 跳过冷却中的号；当前分片无可用则试下一分片；全池无可用 → nullopt。
    std::optional<std::size_t> acquire(uint64_t now_ms);

    void release(std::size_t idx) noexcept;

    // 同号重新占位（同号重试：刷新凭据/截断上下文后重跑同一号）
    void hold(std::size_t idx) noexcept;

    // 失败冷却（按错误类型分半衰期；幂等：取较晚的截止点）
    void cool_down(std::size_t idx, uint64_t now_ms, ErrorClass cls);
    // 换号计数（cost.recorded 的 switch_count 原料）
    void note_switch(std::size_t idx) noexcept;

    CredentialState state(std::size_t idx) const noexcept;

    // 诊断：上一次 acquire 触碰的分片数（稳态恒 1；全池冷却时才 >1）
    std::size_t last_touched_shards() const noexcept { return last_touched_; }

    // 冷却时长表（07 §5 深化条"cooldown 按错误类型分半衰期"）
    static uint64_t cooldown_for(ErrorClass cls) noexcept;

private:
    std::size_t shard_of(std::size_t idx) const noexcept { return idx % shards_; }

    std::size_t shards_ = kDefaultShards;    // 分片数（构造期定容，不随换表变）
    std::vector<Credential> slots_;          // 写侧独占（网关 loop 单写者）
    std::vector<CredentialState> states_;    // 与 slots_ 对齐
    std::atomic<std::shared_ptr<const std::vector<Credential>>> creds_;
    std::size_t next_shard_ = 0;             // 轮转起点（防总从同一片选：饥饿）
    std::size_t last_touched_ = 0;
};

}   // namespace oly::gateway
