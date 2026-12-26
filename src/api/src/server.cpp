#include "oly/api/server.hpp"
#include "oly/api/cell_gateway.hpp"
#include "oly/api/contract.hpp"
#include "oly/api/credential_store.hpp"
#include "oly/api/external_login.hpp"
#include "oly/domain/permissions.hpp"

#include "identity_snapshot.hpp"

#include "oly/identity/codec.hpp"
#include "oly/log/log.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/bytes.hpp"
#include "oly/core/hash.hpp"
#include "oly/core/ulid.hpp"
#include "oly/logdb/journal_domain.hpp"
#include "oly/logdb/group_segment_log.hpp"
#include "oly/logdb/store.hpp"
#include "oly/logdb/stream_log.hpp"
#include "oly/memory/memory_persist.hpp"
#include "oly/process/process.hpp"
#include "oly/replica/replica.hpp"
#include "oly/rpc/rpc.hpp"
#include "oly/rpc/tcp.hpp"
#include "oly/session/explain.hpp"
#include "oly/session/replay.hpp"
#include "oly/scene/scene.hpp"
#include "oly/scene/subscription.hpp"
#include "oly/world/codec.hpp"
#include "oly/world/world.hpp"

#include <boost/asio.hpp>
#include <boost/asio/experimental/concurrent_channel.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <future>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;

using net::awaitable;
using net::use_awaitable;
using tcp = net::ip::tcp;

namespace oly::api {
namespace {

constexpr std::size_t kReplayLimit = 10000;
constexpr std::size_t kDefaultMessageLimit = 100;
// F1：订阅重放节奏化——出站队列触及实时水位即让出 io 线程，写泵同线程完成排空；
// 重放帧走独立上限 kReplayCap（≫ 实时 256），历史深流不再被误判慢消费者断开。
constexpr std::size_t kReplayCap = 1024;
// REST 消息尾窗镜像容量（E2.2 派生缓存；深史走段存储 replay 兜底）
constexpr std::size_t kMsgTailCap = 512;
// 历史读的 SegmentStore 缓存上限。缓存的是**打开的段句柄与批次索引**，
// 不设上限时"读过一次的会话"会把句柄永久留在 API 侧（总量会话数 × 句柄）。
// 满了按 FIFO 淘汰；淘汰只释放缓存引用，在途读仍由 shared_ptr 保活。
constexpr std::size_t kReplayStoreCacheCap = 256;
// F2+：场景订阅的背压等待——上一页尚未写完或出站队列触顶时让出 io 线程；写泵每写出一帧
// 即重置停滞预算，连续 kSceneStallBudget 无任何一帧写出 = 慢消费者，订阅以终态 resync
// 收尾（不断连、不丢弃已入队帧）。按墙钟而非 1ms tick 计数：Windows 定时器粒度约 15ms，
// tick 计数会把预算拉长数倍。kSceneStallTicks 只用于有限重试次数（storage 饱和）。
constexpr auto kSceneStallBudget = std::chrono::milliseconds(500);
constexpr std::size_t kSceneStallTicks = 500;

// ── 复制 ↔ rpc 适配（唯一把传输与复制语义接起来的代码）──────────────────
// 端点：replica.append / replica.cursor，流键挂在 method 尾（"replica.append:1:<hex>"）。
// 流是路由的一部分：日志与抓包一眼能看出"哪条流在跑"，不必先解 body。
bool split_endpoint(std::string_view method, std::string_view prefix, std::string_view& stream) {
    if (method.size() <= prefix.size() + 1) return false;
    if (method.compare(0, prefix.size(), prefix) != 0) return false;
    if (method[prefix.size()] != ':') return false;
    stream = method.substr(prefix.size() + 1);
    return true;
}

// 发送适配：Channel 是唯一调用面（Local/Loop/TCP 换传输不改复制语义）。
class RpcShipperImpl final : public replica::Shipper {
public:
    RpcShipperImpl(rpc::Transport& t, std::string peer, const uint64_t epoch)
        : ch_(t), peer_(std::move(peer)), epoch_(epoch) {}

    Result<std::optional<uint64_t>> durable_cursor(const std::string_view stream) override {
        const std::string method = std::string(replica::kCursorMethod) + ":" + std::string(stream);
        codec::Encoder request;
        request.u64(epoch_);
        const auto r = ch_.call(peer_, method,
                                std::string(reinterpret_cast<const char*>(request.span().data()),
                                            request.span().size()));
        if (!r) return unexpected(r.error());
        if (r->status != 200) return unexpected(err("replica:cursor-failed", r->payload));
        if (r->payload.empty() || r->payload == "-") return std::optional<uint64_t>{};
        uint64_t v = 0;
        const auto [ptr, ec] =
            std::from_chars(r->payload.data(), r->payload.data() + r->payload.size(), v);
        if (ec != std::errc{} || ptr != r->payload.data() + r->payload.size()) {
            return unexpected(err("replica:bad-cursor", r->payload));
        }
        return v;
    }

    Result<void> append(const std::string_view stream, const std::string_view payload) override {
        const std::string method = std::string(replica::kAppendMethod) + ":" + std::string(stream);
        codec::Encoder frame;
        frame.u64(epoch_);
        frame.raw(std::span(reinterpret_cast<const std::byte*>(payload.data()), payload.size()));
        const auto r = ch_.call(
            peer_, method,
            std::string(reinterpret_cast<const char*>(frame.span().data()), frame.span().size()));
        if (!r) return unexpected(r.error());
        if (r->status != 200) {
            return unexpected(err("replica:append-failed", r->payload));
        }
        return {};
    }

    // P1-6 租约续期：应答是备份授予的窗口毫秒。它同时是"备份仍然承认我这一代"
    // 的证明——比 append 更强，因为无流可送时也要能续。
    Result<std::uint64_t> renew_lease() override {
        codec::Encoder request;
        request.u64(epoch_);
        const auto r = ch_.call(peer_, replica::kLeaseMethod,
                                std::string(reinterpret_cast<const char*>(request.span().data()),
                                            request.span().size()));
        if (!r) return unexpected(r.error());
        if (r->status == 409) return unexpected(err("replica:fenced", r->payload));
        if (r->status != 200) return unexpected(err("replica:lease-failed", r->payload));
        std::uint64_t window = 0;
        const auto [ptr, ec] =
            std::from_chars(r->payload.data(), r->payload.data() + r->payload.size(), window);
        if (ec != std::errc{} || ptr != r->payload.data() + r->payload.size()) {
            return unexpected(err("replica:bad-lease", r->payload));
        }
        return window;
    }

    // quorum 承诺：请对端持久抬升代次。成功 = 它已落盘（不是"收到了"）。
    Result<void> promise(const std::uint64_t epoch) override {
        codec::Encoder request;
        request.u64(epoch);
        const auto r = ch_.call(peer_, replica::kPromiseMethod,
                                std::string(reinterpret_cast<const char*>(request.span().data()),
                                            request.span().size()));
        if (!r) return unexpected(r.error());
        if (r->status == 409) return unexpected(err("replica:fenced", r->payload));
        if (r->status != 200) return unexpected(err("replica:promise-failed", r->payload));
        return {};
    }

private:
    rpc::Channel ch_;
    std::string peer_;
    uint64_t epoch_ = 0;
};

// 收包 handler：只做页缓存 append（不 fsync —— 不能在 io 线程上 fsync）；
// 业务失败走 status 返回，不抛（Transport 的 5xx 语义 = 传输成功、业务失败）。
rpc::Handler make_replica_handler(replica::Receiver& recv) {
    return [&recv](const rpc::Request& req) -> Result<rpc::Response> {
        std::string_view stream;
        const auto frame_bytes = std::span(
            reinterpret_cast<const std::byte*>(req.payload.data()), req.payload.size());
        codec::Decoder d(frame_bytes);
        const auto epoch = d.u64();
        if (!d.ok() || d.remaining() != (req.payload.size() > 8 ? req.payload.size() - 8 : 0)) {
            return rpc::Response{static_cast<std::uint32_t>(400),
                                 "replica:frame: missing epoch prefix"};
        }
        if (std::string_view{req.method} == replica::kPromiseMethod) {
            const auto promised = recv.promise(epoch);
            if (!promised) {
                const bool stale = promised.error().code == "replica:fenced" ||
                                    promised.error().code == "replica:bad-promise";
                return rpc::Response{static_cast<std::uint32_t>(stale ? 409 : 500),
                                     promised.error().code + ": " + promised.error().message};
            }
            return rpc::Response{static_cast<std::uint32_t>(200), "ok"};
        }
        if (std::string_view{req.method} == replica::kLeaseMethod) {
            const auto window = recv.renew_lease(epoch);
            if (!window) {
                const bool stale = window.error().code == "replica:fenced" ||
                                   window.error().code == "replica:epoch-not-owned";
                return rpc::Response{static_cast<std::uint32_t>(stale ? 409 : 500),
                                     window.error().code + ": " + window.error().message};
            }
            return rpc::Response{static_cast<std::uint32_t>(200), std::to_string(window.value())};
        }
        if (split_endpoint(req.method, replica::kCursorMethod, stream)) {
            const auto cur = recv.durable_cursor(stream, epoch);
            if (!cur) {
                return rpc::Response{
                    static_cast<std::uint32_t>(cur.error().code == "replica:fenced" ? 409 : 500),
                    cur.error().code + ": " + cur.error().message};
            }
            return rpc::Response{static_cast<std::uint32_t>(200),
                                 cur.value().has_value() ? std::to_string(*cur.value())
                                                         : std::string{"-"}};
        }
        if (split_endpoint(req.method, replica::kAppendMethod, stream)) {
            const auto body = req.payload.substr(sizeof(std::uint64_t));
            const auto r = recv.append(stream, body, epoch);
            if (!r) {
                return rpc::Response{
                    static_cast<std::uint32_t>(r.error().code == "replica:fenced" ? 409 : 500),
                    r.error().code + ": " + r.error().message};
            }
            return rpc::Response{static_cast<std::uint32_t>(200), std::to_string(r.value())};
        }
        return rpc::Response{static_cast<std::uint32_t>(404), "no such replica endpoint"};
    };
}

std::string id_str(const std::array<std::byte, 16>& b) { return encode_ulid(b); }

// 网关编译快照的归因指纹（08 §1：同 id 同行为）。
// **不用 config::Effective::content_id**：那是会话语义参数（tau/weights/budgets）
// 的归因键，与网关的资源上限不是同一组参数。用它标 Caps 会让"两份不同 lane_depth
// 得到同一个 source"——归因就成了假的，比没有归因更糟。
// 规范化编码 + SHA-256：同配置同字节 → 同 ContentId；任一字段变 → 变。
ContentId gateway_source(const gateway::CompiledConfig& c) {
    codec::Encoder e;
    e.u64(c.max_inflight);
    e.u32(c.max_switch);
    for (const auto d : c.lane_depth) e.u64(d);
    e.u64(c.breaker.window);
    e.u64(std::bit_cast<uint64_t>(c.breaker.fail_ratio));   // 位表示：避开文本格式化差异
    e.u64(c.breaker.cooldown_ms);
    return sha256(e.span());
}

std::string kind_str(const events::EventKind k) {
    switch (k) {
        case events::EventKind::CommandAccepted: return "command";
        case events::EventKind::Fact: return "fact";
        case events::EventKind::Denied: return "denied";
        case events::EventKind::Notification: return "notification";
    }
    return "fact";
}

std::string_view overlay_state_name(const memory::OverlayState s) noexcept {
    switch (s) {
        case memory::OverlayState::Deleted: return "deleted";
        case memory::OverlayState::Merged: return "merged";
        case memory::OverlayState::Active: return "active";
    }
    return "active";
}

// 召回结果只有 MemoryId；target（内容指纹）是审阅用的键，从同一份不可变 View
// 按下标取，绝不在这里重算指纹——读面与审阅面必须指向同一个 target。
std::optional<std::size_t> entry_index_of(const memory::View& view,
                                          const MemoryId& id) {
    for (std::size_t i = 0; i < view.entry_count(); ++i) {
        if (view.entry_at(i).id == id) return i;
    }
    return std::nullopt;
}

// 同一分叉家族的根：候选列表要把"祖先可见/旁支不可见"做成可观测，先得
// 圈定比较范围——只数同根家族里的旁支，不把无关会话的条目误计入。
std::optional<SessionId> lineage_root(const lineage::Lineage& lin, const SessionId id) {
    auto node = lin.node(id);
    if (!node.has_value()) return std::nullopt;
    while (node->origin.parent != node->id) {
        node = lin.node(node->origin.parent);
        if (!node.has_value()) return std::nullopt;
    }
    return node->id;
}

std::vector<std::string> split_path(const std::string_view path) {
    std::vector<std::string> seg;
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') ++i;
        const auto j = path.find('/', i);
        if (j == std::string_view::npos) {
            if (i < path.size()) seg.emplace_back(path.substr(i));
            break;
        }
        seg.emplace_back(path.substr(i, j - i));
        i = j + 1;
    }
    return seg;
}

uint64_t query_num(const std::string_view query, const std::string_view key,
                   const uint64_t fallback) {
    const std::string needle = std::string{key} + "=";
    std::size_t pos = 0;
    while ((pos = query.find(needle, pos)) != std::string_view::npos) {
        const bool clean_head = pos == 0 || query[pos - 1] == '&';
        pos += needle.size();
        if (clean_head) {
            uint64_t v = 0;
            const auto res = std::from_chars(query.data() + pos,
                                             query.data() + query.size(), v);
            if (res.ec == std::errc()) return v;
            return fallback;
        }
    }
    return fallback;
}

// query 文本值（explain 的 query 可能含中文/%xx）：仅做 x-www-form-urlencoded
// 的最小解码。没这项，读面会把 "%E6%A1%82" 原样交给召回，永远零命中。
std::string query_string(const std::string_view query, const std::string_view key,
                         std::string fallback = {}) {
    const std::string needle = std::string{key} + "=";
    std::size_t pos = 0;
    while ((pos = query.find(needle, pos)) != std::string_view::npos) {
        const bool clean_head = pos == 0 || query[pos - 1] == '&';
        const std::size_t begin = pos + needle.size();
        if (!clean_head) {
            pos = begin;
            continue;
        }
        const auto end = query.find('&', begin);
        const auto raw = query.substr(begin, end == std::string_view::npos
                                                ? std::string_view::npos
                                                : end - begin);
        std::string out;
        out.reserve(raw.size());
        const auto hex = [](const char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '%' && i + 2 < raw.size()) {
                const int hi = hex(raw[i + 1]);
                const int lo = hex(raw[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    out.push_back(static_cast<char>((hi << 4) | lo));
                    i += 2;
                    continue;
                }
            }
            out.push_back(raw[i] == '+' ? ' ' : raw[i]);
        }
        return out;
    }
    return fallback;
}

std::optional<domain::PrincipalId> parse_pid(const std::string_view s) {
    return domain::PrincipalId::from_string(s);
}

std::string hex_bytes(const std::span<const std::byte> bytes) {
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const auto b : bytes) {
        const auto v = std::to_integer<unsigned>(b);
        out.push_back("0123456789abcdef"[v >> 4]);
        out.push_back("0123456789abcdef"[v & 0x0f]);
    }
    return out;
}

std::string cell_stream_name(const cell::StreamKey& key) {
    return "cell:" + key.tenant.str() + ":" + key.stream.str();
}

bool parse_cell_stream_name(const std::string_view name, cell::StreamKey& out) {
    if (!name.starts_with("cell:")) return false;
    const auto body = name.substr(5);
    const auto sep = body.find(':');
    if (sep == std::string_view::npos || sep == 0 || sep + 1 >= body.size()) return false;
    const auto tenant = cell::TenantId::from_string(body.substr(0, sep));
    const auto stream = cell::StreamId::from_string(body.substr(sep + 1));
    if (!tenant || !stream) return false;
    out = cell::StreamKey{*tenant, *stream};
    return true;
}

// F2+ 场景订阅流名：与 cell: 同构，精确定位 tenant + world + scene（绝不用哈希）。
std::string scene_stream_name(const scene::SceneKey& key) {
    return "scene:" + key.tenant.str() + ":" + key.world.str() + ":" + key.scene.str();
}

// subscribe_scene / unsubscribe_scene 的请求体 → 场景键；任一字段缺失、非 ULID 或为 nil 均失败。
std::optional<scene::SceneKey> scene_key_fields(const bj::object& msg) {
    const auto text_of = [&](const char* name) -> std::optional<std::string> {
        const auto* value = msg.if_contains(name);
        if (value == nullptr || !value->is_string()) return std::nullopt;
        const auto& text = value->as_string();
        return std::string{text.c_str(), text.size()};
    };
    const auto tenant_text = text_of("tenant");
    const auto world_text = text_of("world");
    const auto scene_text = text_of("scene");
    if (!tenant_text || !world_text || !scene_text) return std::nullopt;
    const auto tenant = cell::TenantId::from_string(*tenant_text);
    const auto world = world::WorldId::from_string(*world_text);
    const auto scene = scene::SceneId::from_string(*scene_text);
    if (!tenant || !world || !scene || tenant->is_nil() || world->is_nil() || scene->is_nil()) {
        return std::nullopt;
    }
    return scene::SceneKey{*tenant, *world, *scene};
}

// 场景消息帧与 REST 消息对象同字段（id/seq/sender/body_hex/created_at_ms），seq 同时提到
// 顶层以便客户端推进游标（与 cell 事件帧同构）。
bj::object scene_message_frame(const std::string& stream, const scene::SceneMessageView& message) {
    return bj::object{
        {"op", "scene.message"}, {"stream", stream}, {"seq", message.seq},
        {"id", message.id.str()}, {"sender", message.sender.str()},
        {"body_hex", hex_bytes(std::span<const std::byte>{message.body.data(),
                                                          message.body.size()})},
        {"created_at_ms", message.created_at.value}};
}

// 定宽 hex → 字节（记忆审阅用）：ContentId = 64 hex（32B），MemoryId = 32 hex（16B）。
// 不用 ULID 文本形式：这两个 id 是**内容指纹**，不是时间序 id，ULID 编解码会丢掉首字符约束。
template <std::size_t N>
std::optional<std::array<std::byte, N>> parse_hex_fixed(const std::string_view s) {
    if (s.size() != N * 2) return std::nullopt;
    std::array<std::byte, N> out{};
    const auto nib = [](const char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < N; ++i) {
        const int hi = nib(s[i * 2]);
        const int lo = nib(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out[i] = static_cast<std::byte>((hi << 4) | lo);
    }
    return out;
}

http::response<http::string_body> json_res(const unsigned status, bj::object body) {
    http::response<http::string_body> res{static_cast<http::status>(status), 11};
    res.set(http::field::server, "oly");
    res.set(http::field::content_type, "application/json");
    res.body() = bj::serialize(bj::value{std::move(body)});
    res.prepare_payload();
    res.keep_alive(true);
    return res;
}

http::response<http::string_body> text_res(const unsigned status,
                                           const std::string_view content_type,
                                           std::string body) {
    http::response<http::string_body> res{static_cast<http::status>(status), 11};
    res.set(http::field::server, "oly");
    res.set(http::field::content_type, content_type);
    res.body() = std::move(body);
    res.prepare_payload();
    res.keep_alive(true);
    return res;
}

http::response<http::string_body> err_res(const unsigned status, std::string code,
                                          std::string message) {
    bj::object err;
    err["code"] = std::move(code);
    err["message"] = std::move(message);
    bj::object body;
    body["error"] = std::move(err);
    return json_res(status, std::move(body));
}

// 会话受理前置：必须真在某分片上驻留。返回空 = 可继续；有值 = 直接作为应答返回。
//
// 为什么要区分两种"不驻留"：
//   · 迁移窗口内（源已交出、目标尚未 recover）——命令**没被受理**，调用方重试即可；
//   · 其它（从未创建 / 迁移失败后停在磁盘）——重试永远不会成功，404/409 都不该
//     让客户端无限循环；后者应引导运维走 recover 入口。
// 早前统一回 404（"session not found"）把这两种混为一谈，迁移窗口内的命令会
// 被客户端当作永久失败而丢弃。
// 存在性判据 = 注册表（权威目录），不是"runtime 当前驻留"。驻留是按需激活的
// 缓存：被回收的会话仍可读（历史走段存储）和写（post 触发恢复）。只有从未创建
// 的会话才是 404；迁移窗口单独 409，客户端重试而不是永久失败。
std::optional<http::response<http::string_body>> deny_unresident(
    session::Host* host, const domain::SessionId sid,
    const domain::DomainRegistry& registry) {
    if (host == nullptr) return err_res(503, "unavailable", "session host not assembled");
    if (host->is_migrating(sid)) {
        return err_res(409, "session_migrating", "session is migrating; retry shortly");
    }
    if (registry.session(sid) == nullptr) {
        return err_res(404, "not_found", "session not found");
    }
    return std::nullopt;
}


// ── WS 连接（出站有界队列；单 io 线程序列化写）────────────────────────
struct Sub {
    std::array<std::byte, 16> sid{};
    // 游标由 publish 在会话 loop 线程推进、io 线程读（重放/重订阅回填）——
    // 原子免除每事件每订阅者的 conn->mu 争用（热路径零锁）。
    std::atomic<uint64_t> next_seq{0};
    std::atomic<bool> attached{true};   // Reject in-flight frames from a superseded subscription.
};

// Cell WS subscription: exact tenant+stream identity (never a hash), with the same
// resume semantics as session streams but a separate fan index.
struct CellSub {
    cell::StreamKey stream{};
    std::atomic<uint64_t> next_seq{0};
    std::atomic<bool> attached{true};
    // Only the connection executor touches these flags. Notifications coalesce while one
    // authorized history read is outstanding; no per-event frames accumulate here.
    std::atomic<bool> notification_queued{false};
    bool replaying = true;
    bool draining = false;
    bool pending = false;
};

// F2+ scene WS subscription: exact tenant+world+scene identity with one authorized cursor
// over the scene message log. Notifications only mark pending; every message frame comes
// from an authorized page read (same store function, ordering and bounds as the REST page),
// so access is re-checked on each delivery. The feed bounds what this subscription may
// hold (buffered plus queued-but-unwritten frames) to one REST page.
struct SceneSub {
    SceneSub(scene::SceneKey k, std::uint64_t since_seq)
        : key(k), feed(k, since_seq) {}
    scene::SceneKey key;
    scene::SceneMessageFeed feed;
    std::atomic<bool> attached{true};
    std::atomic<bool> notification_queued{false};
    // Only the connection executor touches these flags.
    bool draining = false;
    bool pending = false;
};

struct WsConn : std::enable_shared_from_this<WsConn> {
    explicit WsConn(tcp::socket s, const std::size_t cap) : ws(std::move(s)), cap_(cap) {}

    beast::websocket::stream<tcp::socket> ws;
    beast::flat_buffer buf;
    domain::PrincipalId allowed_principal{};   // 订阅即鉴权（10 §5）
    std::optional<api::Credential> credential; // WS 升级时的完整凭据（scope 门槛）
    std::mutex mu;                    // subs 增删（低频）：io 线程写、发布线程读
    // shared_ptr 容器：Sub 含原子成员不可拷贝/移动，且 publish 需在锁外
    // 稳定访问——指针稳定即可无锁推进 next_seq。
    std::vector<std::shared_ptr<Sub>> subs;
    std::vector<std::shared_ptr<CellSub>> cell_subs;
    std::vector<std::shared_ptr<SceneSub>> scene_subs;
    std::deque<std::string> out;      // io 线程独占
    bool sending = false;
    bool alive = true;
    const std::size_t cap_;
    // 出站队列的单调帧号（io 线程独占）：场景订阅据此判定自己入队的帧何时真正写出。
    std::uint64_t frames_pushed = 0;
    std::uint64_t frames_written = 0;

    // 任意线程 → io 入队（慢消费者超界断开，01 §4）
    void post_text(std::string s) {
        net::post(ws.get_executor(),
                  [self = shared_from_this(), s = std::move(s)]() mutable {
                      self->enqueue(std::move(s));
                  });
    }

    // 扇出共享帧：同一 frame 投给 N 个订阅者时不逐连接拷贝整串（减少锁竞争窗口
    // 外的分配与内存压力；帧不可变，shared_ptr 拷贝即引用计数）。
    void post_shared_frame(std::shared_ptr<const std::string> frame, std::shared_ptr<Sub> sub = {}) {
        net::post(ws.get_executor(),
                  [self = shared_from_this(), f = std::move(frame), sub = std::move(sub)]() mutable {
                      if (self->alive && (!sub || sub->attached.load(std::memory_order_acquire))) {
                          self->enqueue(std::string{*f});
                      }
                  });
    }

    void post_shared_cell_frame(std::shared_ptr<const std::string> frame,
                                std::shared_ptr<CellSub> sub = {}) {
        net::post(ws.get_executor(),
                  [self = shared_from_this(), f = std::move(frame), sub = std::move(sub)]() mutable {
                      if (self->alive && (!sub || sub->attached.load(std::memory_order_acquire))) {
                          self->enqueue(std::string{*f});
                      }
                  });
    }

    void enqueue(std::string s) {
        if (!alive) return;
        if (out.size() >= cap_) {
            drop_slow();
            return;
        }
        push(std::move(s));
    }

    // F1：重放帧独立水位——历史补齐不按实时背压判慢消费者（订阅深流不再自断连）。
    // 返回 false = 真追不上（超 kReplayCap），已断开。
    bool enqueue_replay(std::string s) {
        if (!alive) return false;
        if (out.size() >= kReplayCap) {
            drop_slow();
            return false;
        }
        push(std::move(s));
        return true;
    }

    // F2+：场景消息帧走订阅自己的有界缓冲，绝不触发 drop_slow。返回 false = 实时水位
    // 已满或连接已断；调用协程按背压等待或以终态 resync 收尾，而不是静默丢弃。
    bool try_enqueue_scene(std::string s) {
        if (!alive) return false;
        if (out.size() >= cap_) return false;
        push(std::move(s));
        return true;
    }

    void push(std::string s) {
        ++frames_pushed;
        out.push_back(std::move(s));
        if (!sending) do_write();
    }

    void drop_slow() {
        alive = false;
        boost::system::error_code ec;
        ws.next_layer().close(ec);
        // 不清 out：在途 async_write 仍持有 out.front() 的 buffer 引用，
        // 提前析构会让完成回调用到悬垂内存（且 pop_front 空队列 = UB）。
        // 队列随连接对象销毁一并释放。
        OLY_LOG_WARN_RATE(51, 2, api, "api ws slowdrop cap={} backlog={}", cap_, out.size());
    }

    void do_write() {
        sending = true;
        auto self = shared_from_this();
        ws.async_write(net::buffer(out.front()),
                       [self](boost::system::error_code, std::size_t) {
                           self->sending = false;
                           if (!self->out.empty()) {
                               self->out.pop_front();
                               ++self->frames_written;
                           }
                           if (self->alive && !self->out.empty()) self->do_write();
                       });
    }
};

// Legacy command/index updates are serialized across connection executors and on_commit.
constexpr std::size_t kCmdCap = 4096;
constexpr std::size_t kReceiptKeyMax = 128;
constexpr std::size_t kStrictReadCapacity = 32;

CommandId message_receipt_id(const SessionId sid, const PrincipalId actor,
                             const std::string_view key) {
    codec::Encoder e;
    e.text("oly.api.message-receipt-id.v1");
    e.ulid(sid.bytes());
    e.ulid(actor.bytes());
    e.text("SendMessage");
    e.text(key);
    const auto digest = sha256(e.span());
    auto bytes = sid.bytes();
    std::copy_n(digest.bytes.begin(), bytes.size(), bytes.begin());
    // Nil is a reserved internal command identity.
    bytes[0] |= std::byte{0x80};
    return CommandId::from_bytes(bytes);
}

ContentId message_receipt_digest(const std::string_view text) {
    codec::Encoder e;
    e.text("oly.api.message-receipt-payload.v1");
    e.text(text);  // Parsed UTF-8 text, not the spelling/whitespace of the JSON envelope.
    return sha256(e.span());
}

struct ReceiptStatus {
    SessionId sid;
    PrincipalId actor;
    ContentId digest;
    std::optional<uint64_t> seq;
    // 受理时刻（进程单调毫秒）。回执窗口从这里起算——不是从提交时刻：
    // 客户端重试的窗口是"我发出去多久了"，而不是"引擎多久前写盘"。
    uint64_t received_at_ms = 0;
};

bj::object receipt_json(const ReceiptStatus& receipt) {
    bj::array events;
    if (receipt.seq) {
        events.emplace_back(bj::object{{"seq", *receipt.seq}, {"type", "message.appended"}});
    }
    bj::object out{{"state", receipt.seq ? "committed" : "pending"},
                   {"result_events", std::move(events)}};
    if (receipt.seq) out["durable"] = true;
    return out;
}

struct StrictReadView {
    std::shared_ptr<const logdb::StreamReader> reader;
    uint64_t next;
};
constexpr std::size_t kCmdEventsCap = 16;
constexpr uint64_t kCmdTtlMs = 3600'000;
// P4：每次清扫的固定预算（摊还而非一次性扫全表）。
constexpr std::size_t kCmdSweepBudget = 64;
// 回执 TTL 清扫预算：同一摊还纪律，路径上只处理队首的有限条。
constexpr std::size_t kReceiptSweepBudget = 64;
struct CmdStatus {
    std::string state = "accepted";   // provisional：受理即登记，事件到达后校准
    uint64_t inserted_ms = 0;
    std::vector<std::pair<uint64_t, std::string>> events;
};

}   // namespace

// ── 事件 → 外投影唯一函数（E2.2，修 D3 双重漂移）──────────────────────
// 订阅可见策略唯一声明处：publish 与 WS 重放共用同一张表（原 publish 全发、
// 重放只发两类 = 漂移）。可见集 = 叙事面：created / appended / injected / recalled。
// docs/02-runtime.md 契约：message.recalled 必须以对外帧下发，客户端据此隐藏原消息、
// 撤回标记进入同一派生层，保证 REST 与 WS 读面一致。
bool stream_visible(const events::EventEnvelope& e) {
    return e.type == "session.created" || e.type == "message.appended" ||
           e.type == "director.injected" || e.type == "message.recalled";
}

bj::object event_to_json(const events::EventEnvelope& e, const std::string_view sid_str) {
    bj::object f;
    f["op"] = "event";
    f["stream"] = "session:" + std::string(sid_str);
    f["seq"] = e.seq;
    f["tick"] = e.tick;
    f["kind"] = kind_str(e.kind);
    f["type"] = e.type;
    f["actor"] = id_str(e.actor.bytes());
    if (e.type == "message.appended" || e.type == "director.injected" ||
        e.type == "message.recalled") {
        codec::Decoder d(e.payload_bin);
        if (e.type == "message.appended") {
            /* actor */ (void)d.ulid();
            f["text"] = d.text();
        } else if (e.type == "message.recalled") {
            // 载荷 = u64(target_seq)：没有它客户端无法隐藏原消息，帧等于白发。
            f["target_seq"] = d.u64();
        } else {
            /* kind */ (void)d.text();   // injected：载荷 = kind + text
            f["text"] = d.text();
        }
    }
    return f;
}

struct Server::Impl {
    explicit Impl(Server* s) : owner(s) {
        if (cfg().durable_message_receipts) strict_read_pool_ = std::make_unique<net::thread_pool>(1);
        if (cfg().cell.enabled()) {
            cell_io_pool_ = std::make_unique<net::thread_pool>(cfg().cell.effective_io_threads());
        }
        // OIDC back-channel token exchanges run on one fixed budgeted thread only when
        // trusted external issuers are assembled (config or ring), never on API reactors.
        if (cfg().external_issuer_ring != nullptr || !cfg().external_issuers.empty()) {
            oidc_io_pool_ = std::make_unique<net::thread_pool>(1);
        }
    }

    Server* owner;
    // 运营指标句柄：请求计数为直接递增，响应按状态类别（1xx..5xx）预绑定固定标签
    // 序列；装配期一次绑定，请求热路径无锁、无查找、无动态基数。
    obs::Counter* http_requests{nullptr};
    obs::LabeledCounter http_responses{};
    std::array<obs::Counter*, 6> http_response_class{};
    // 请求处理耗时直方图（handle_impl 入口到响应返回，微秒观察、秒渲染）。
    obs::Histogram http_request_duration{};

    void observe_http_duration(const std::uint64_t micros) noexcept {
        http_request_duration.observe_micros(micros);
    }

    void count_http_response(const unsigned status) noexcept {
        const unsigned bucket = status >= 100 && status < 600 ? status / 100 : 5;
        auto* counter = http_response_class[bucket >= 1 && bucket <= 5 ? bucket : 5];
        if (counter != nullptr) counter->increment();
    }
    // E3.3: acceptor on io0; Beast connections stay on their assigned executors.
    std::vector<std::unique_ptr<net::io_context>> io_pool;
    std::vector<net::executor_work_guard<net::io_context::executor_type>> guards_;
    std::vector<std::jthread> threads;
    std::unique_ptr<tcp::acceptor> acceptor;
    uint64_t next_conn = 0;
    std::optional<uint16_t> port;
    // Serializes credential mutations (mint/revoke/prune) with their durable
    // snapshot commit so the in-memory table always matches the persisted file.
    std::mutex credential_mu_;
    // Serializes external identity binding mutations with their durable snapshot
    // commit; the directory itself publishes lock-free RCU snapshots for reads.
    std::mutex external_mu_;
    std::atomic<std::uint64_t> external_exchange_ok_{0};
    std::atomic<std::uint64_t> external_exchange_rejected_{0};
    std::atomic<std::uint64_t> external_login_started_{0};
    std::atomic<std::uint64_t> external_login_ok_{0};
    std::atomic<std::uint64_t> external_login_rejected_{0};
    // 待完成 OIDC 授权码登录（state/nonce/PKCE verifier）内存台账：有界容量/TTL、
    // 一次性消费；只在 API 线程上短暂取锁，不落盘、不跨网络等待。
    api::ExternalLoginLedger external_logins_;

    net::io_context& io0() noexcept { return *io_pool[0]; }

    // 私有成员桥（嵌套类可访问 Server 私有面；自由函数经由这些访问器）
    Auth& auth() noexcept { return *owner->auth_; }
    ExternalIdentityDirectory& external_identities() noexcept {
        return *owner->external_identities_;
    }
    ExternalReplayCache& external_replay() noexcept { return *owner->external_replay_; }
    identity::Shard& identity() noexcept { return *owner->identity_; }
    session::Host* host() noexcept { return owner->host_.has_value() ? &*owner->host_ : nullptr; }
    const ServerConfig& cfg() const noexcept { return owner->cfg_; }
    std::optional<logdb::SharedJournal::Status> shared_journal_status() const {
        if (!owner->shared_session_journal_) return std::nullopt;
        return owner->shared_session_journal_->status();
    }
    struct GroupJournalStatus {
        std::string path;
        logdb::SharedJournal::Status status;
        std::uint64_t sync_attempts = 0;
    };
    std::vector<GroupJournalStatus> grouped_journal_status() const {
        std::vector<GroupJournalStatus> out;
        out.reserve(owner->group_session_journals_.size());
        for (const auto& journal : owner->group_session_journals_) {
            out.push_back(GroupJournalStatus{journal->path().string(), journal->status(),
                                             journal->sync_attempts()});
        }
        return out;
    }
    RateLimiter& rate_limiter() noexcept { return owner->rate_limiter(); }
    ApiAudit& api_audit() noexcept { return owner->api_audit(); }

    // E3.4/E3.5 扇出（docs/04-engineering.md）：stream → 连接集二级索引——publish/signal 只触达
    // 订阅者（O(订阅者)），不再每次事件广播全连接（原 O(全部连接) + 逐连接加锁）。
    // 值用 weak_ptr：连接生命周期由 run_ws 协程帧持有，此处只做索引不做保活。
    // RCU（与 auth/replay_stores 同模式）：publish/signal 的 fan_targets 在每事件热路径，
    // 原每次加 fan_mu；改为读侧无锁原子快照，写侧（订阅/断连，低频）CAS 换表。
    struct FanTable {
        std::unordered_map<SessionId, std::vector<std::weak_ptr<WsConn>>> m;
    };
    std::atomic<std::shared_ptr<const FanTable>> fan_{std::make_shared<const FanTable>()};

    static SessionId stream_key(const std::array<std::byte, 16>& id) {
        return SessionId::from_bytes(id);
    }

    // 登记（订阅成功）：同连接同流去重，顺手清理已失效弱引用
    void fan_attach(const SessionId key, const std::shared_ptr<WsConn>& c) {
        for (;;) {
            const auto cur = fan_.load(std::memory_order_acquire);
            auto next = std::make_shared<FanTable>(*cur);
            auto& v = next->m[key];
            std::erase_if(v, [](const std::weak_ptr<WsConn>& w) { return w.expired(); });
            const bool already = std::any_of(v.begin(), v.end(), [&](const std::weak_ptr<WsConn>& w) {
                const auto p = w.lock();
                return p != nullptr && p.get() == c.get();
            });
            if (already) return;   // 已登记且已清理失效项：可直接返回（读侧看到的是旧表，无副作用）
            v.push_back(c);
            auto expected = cur;
            if (fan_.compare_exchange_strong(expected, std::move(next),
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
                return;
            }
        }
    }

    void fan_detach(const SessionId key, const std::shared_ptr<WsConn>& c) {
        for (;;) {
            const auto cur = fan_.load(std::memory_order_acquire);
            auto it = cur->m.find(key);
            if (it == cur->m.end()) return;
            auto next = std::make_shared<FanTable>(*cur);
            auto& v = next->m[key];
            std::erase_if(v, [&](const std::weak_ptr<WsConn>& w) {
                const auto p = w.lock();
                return p == nullptr || p.get() == c.get();
            });
            if (v.empty()) next->m.erase(key);
            auto expected = cur;
            if (fan_.compare_exchange_strong(expected, std::move(next),
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
                return;
            }
        }
    }

    // 连接关闭：从所有流的索引中摘除（并清掉已失效项）
    void fan_detach_all(const std::shared_ptr<WsConn>& c) {
        for (;;) {
            const auto cur = fan_.load(std::memory_order_acquire);
            auto next = std::make_shared<FanTable>(*cur);
            for (auto it = next->m.begin(); it != next->m.end();) {
                std::erase_if(it->second, [&](const std::weak_ptr<WsConn>& w) {
                    const auto p = w.lock();
                    return p == nullptr || p.get() == c.get();
                });
                it = it->second.empty() ? next->m.erase(it) : std::next(it);
            }
            auto expected = cur;
            if (fan_.compare_exchange_strong(expected, std::move(next),
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
                return;
            }
        }
    }

    // 扇出目标快照（锁外投递，避免持锁做序列化/IO 排布）
    std::vector<std::shared_ptr<WsConn>> fan_targets(const SessionId key) {
        const auto snap = fan_.load(std::memory_order_acquire);   // 无锁读（热路径）
        const auto it = snap->m.find(key);
        if (it == snap->m.end()) return {};
        std::vector<std::shared_ptr<WsConn>> out;
        out.reserve(it->second.size());
        for (const auto& w : it->second) {
            if (auto p = w.lock()) out.push_back(std::move(p));
        }
        return out;
    }

    // ── Cell fan (exact tenant/stream identity) ─────────────────────────────
    void cell_fan_attach(const cell::StreamKey key, const std::shared_ptr<WsConn>& c) {
        const std::lock_guard lock(cell_fan_mu_);
        auto& v = cell_fan_[key];
        std::erase_if(v, [](const std::weak_ptr<WsConn>& w) { return w.expired(); });
        const bool already = std::any_of(v.begin(), v.end(), [&](const std::weak_ptr<WsConn>& w) {
            const auto p = w.lock();
            return p != nullptr && p.get() == c.get();
        });
        if (!already) v.push_back(c);
    }

    void cell_fan_detach(const cell::StreamKey key, const std::shared_ptr<WsConn>& c) {
        const std::lock_guard lock(cell_fan_mu_);
        const auto it = cell_fan_.find(key);
        if (it == cell_fan_.end()) return;
        std::erase_if(it->second, [&](const std::weak_ptr<WsConn>& w) {
            const auto p = w.lock();
            return p == nullptr || p.get() == c.get();
        });
        if (it->second.empty()) cell_fan_.erase(it);
    }

    void cell_fan_detach_all(const std::shared_ptr<WsConn>& c) {
        const std::lock_guard lock(cell_fan_mu_);
        for (auto it = cell_fan_.begin(); it != cell_fan_.end();) {
            std::erase_if(it->second, [&](const std::weak_ptr<WsConn>& w) {
                const auto p = w.lock();
                return p == nullptr || p.get() == c.get();
            });
            it = it->second.empty() ? cell_fan_.erase(it) : std::next(it);
        }
    }

    std::vector<std::shared_ptr<WsConn>> cell_fan_targets(const cell::StreamKey key) {
        const std::lock_guard lock(cell_fan_mu_);
        const auto it = cell_fan_.find(key);
        if (it == cell_fan_.end()) return {};
        std::vector<std::shared_ptr<WsConn>> out;
        out.reserve(it->second.size());
        for (const auto& w : it->second) {
            if (auto p = w.lock()) out.push_back(std::move(p));
        }
        return out;
    }

    // Appends only notify. Facts, identity and ordering come from authorized history,
    // including commits whose HTTP completions arrive out of sequence.
    void publish_cell(const cell::StreamKey key) {
        for (auto& conn : cell_fan_targets(key)) {
            std::shared_ptr<CellSub> sub;
            {
                const std::scoped_lock lock(conn->mu);
                for (const auto& candidate : conn->cell_subs) {
                    if (candidate->stream == key) { sub = candidate; break; }
                }
            }
            if (!sub || !sub->attached.load(std::memory_order_acquire) ||
                sub->notification_queued.exchange(true, std::memory_order_acq_rel)) continue;
            net::post(conn->ws.get_executor(), [this, conn, sub] {
                sub->notification_queued.store(false, std::memory_order_release);
                if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) return;
                sub->pending = true;
                if (sub->replaying || sub->draining) return;
                sub->draining = true;
                net::co_spawn(conn->ws.get_executor(), drain_cell(conn, sub, false), net::detached);
            });
        }
    }

    awaitable<void> drain_cell(std::shared_ptr<WsConn> conn,
                              std::shared_ptr<CellSub> sub, bool initial) {
        const auto since = sub->next_seq.load(std::memory_order_acquire) - 1;
        auto fail = [&](const std::string& code) {
            sub->attached.store(false, std::memory_order_release);
            {
                const std::scoped_lock lock(conn->mu);
                std::erase(conn->cell_subs, sub);
            }
            cell_fan_detach(sub->stream, conn);
            conn->enqueue_replay(bj::serialize(bj::object{
                {"op", "error"}, {"code", code}, {"stream", cell_stream_name(sub->stream)}}));
        };
        try {
            const auto gateway = cfg().cell.gateway;
            cell::HistoryPageRequest request;
            request.stream = sub->stream;
            request.reader = conn->credential->principal;
            request.max_events = 256;
            constexpr std::uint32_t normal_history_bytes = 256 * 1024;
            // A legal 4 MiB fact also needs room for its kind and history metadata.
            constexpr std::uint32_t single_fact_history_bytes = 4 * 1024 * 1024 + 1024;
            request.max_bytes = normal_history_bytes;
            sub->pending = false;
            for (int pages = 0; pages < 16; ++pages) {
                if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) co_return;
                const auto after = sub->next_seq.load(std::memory_order_acquire) - 1;
                request.after = cell::Sequence{static_cast<std::int64_t>(after)};
                auto page = co_await cell_offload<Result<cell::HistoryPage>>(
                    [gateway, request] { return gateway->history(request); });
                if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) co_return;
                if (page && !page->has_value() &&
                    page->error().code == "cell.history_item_too_large") {
                    // Retry the same cursor within this page's budget; ordinary pages
                    // retain their smaller byte limit and the 16-page cap is unchanged.
                    request.max_bytes = single_fact_history_bytes;
                    page = co_await cell_offload<Result<cell::HistoryPage>>(
                        [gateway, request] { return gateway->history(request); });
                    request.max_bytes = normal_history_bytes;
                    if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) co_return;
                }
                if (!page || !page->has_value()) {
                    fail(page ? page->error().code : page.error().code);
                    co_return;
                }
                const auto& p = **page;
                if (p.upper_bound.value < 0 || p.scanned_through.value < 0 ||
                    static_cast<uint64_t>(p.upper_bound.value) < after ||
                    p.scanned_through.value > p.upper_bound.value ||
                    static_cast<uint64_t>(p.scanned_through.value) < after) {
                    fail("bad_cursor");
                    co_return;
                }
                if (!request.through) request.through = p.upper_bound;
                for (const auto& fact : p.facts) {
                    if (fact.sequence.value <= static_cast<std::int64_t>(after)) continue;
                    if (fact.stream != sub->stream || fact.sequence.value > p.scanned_through.value) {
                        fail("history_unavailable");
                        co_return;
                    }
                    bj::object frame{{"op", "event"}, {"stream", cell_stream_name(sub->stream)},
                                     {"seq", fact.sequence.value}, {"event", fact.data.event.str()},
                                     {"kind", fact.data.kind},
                                     {"payload_hex", hex_bytes(fact.data.payload)}};
                    if (fact.data.caused_by) frame["caused_by"] = fact.data.caused_by->str();
                    const auto text = bj::serialize(frame);
                    if (initial) {
                        if (!conn->enqueue_replay(text)) co_return;
                    } else {
                        conn->enqueue(text);
                        if (!conn->alive) co_return;
                    }
                }
                sub->next_seq.store(static_cast<uint64_t>(p.scanned_through.value) + 1,
                                    std::memory_order_release);
                if (p.more) {
                    if (static_cast<uint64_t>(p.scanned_through.value) == after) {
                        fail("history_unavailable");
                        co_return;
                    }
                    continue;
                }
                if (initial) {
                    if (!conn->enqueue_replay(bj::serialize(bj::object{
                            {"op", "sync"}, {"stream", cell_stream_name(sub->stream)},
                            {"from_seq", since + 1}, {"to_seq", p.scanned_through.value}}))) co_return;
                    initial = false;
                    sub->replaying = false;
                }
                if (!sub->pending) {
                    sub->draining = false;
                    co_return;
                }
                sub->pending = false;
                request.through.reset();
            }
            fail("gap_too_large");
        } catch (...) {
            fail("cell_unavailable");
        }
    }

    // ── F2+ scene fan (exact tenant/world/scene identity) ───────────────────
    // The scene index shares the cell fan lock: both are exact-key indexes taking the
    // same short attach/detach/snapshot critical sections, with no IO or serialization
    // while held. Entries are weak: the run_ws coroutine frame owns the connection.
    template <class Key>
    using FanIndex = std::map<Key, std::vector<std::weak_ptr<WsConn>>>;

    template <class Key>
    static void fan_index_attach(FanIndex<Key>& index, const Key& key,
                                 const std::shared_ptr<WsConn>& c) {
        auto& v = index[key];
        std::erase_if(v, [](const std::weak_ptr<WsConn>& w) { return w.expired(); });
        const bool already = std::any_of(v.begin(), v.end(), [&](const std::weak_ptr<WsConn>& w) {
            const auto p = w.lock();
            return p != nullptr && p.get() == c.get();
        });
        if (!already) v.push_back(c);
    }

    template <class Key>
    static void fan_index_detach(FanIndex<Key>& index, const Key& key,
                                 const std::shared_ptr<WsConn>& c) {
        const auto it = index.find(key);
        if (it == index.end()) return;
        std::erase_if(it->second, [&](const std::weak_ptr<WsConn>& w) {
            const auto p = w.lock();
            return p == nullptr || p.get() == c.get();
        });
        if (it->second.empty()) index.erase(it);
    }

    void scene_fan_attach(const scene::SceneKey& key, const std::shared_ptr<WsConn>& c) {
        const std::lock_guard lock(cell_fan_mu_);
        fan_index_attach(scene_fan_, key, c);
    }

    void scene_fan_detach(const scene::SceneKey& key, const std::shared_ptr<WsConn>& c) {
        const std::lock_guard lock(cell_fan_mu_);
        fan_index_detach(scene_fan_, key, c);
    }

    void scene_fan_detach_all(const std::shared_ptr<WsConn>& c) {
        const std::lock_guard lock(cell_fan_mu_);
        for (auto it = scene_fan_.begin(); it != scene_fan_.end();) {
            std::erase_if(it->second, [&](const std::weak_ptr<WsConn>& w) {
                const auto p = w.lock();
                return p == nullptr || p.get() == c.get();
            });
            it = it->second.empty() ? scene_fan_.erase(it) : std::next(it);
        }
    }

    std::vector<std::shared_ptr<WsConn>> scene_fan_targets(const scene::SceneKey& key) {
        const std::lock_guard lock(cell_fan_mu_);
        const auto it = scene_fan_.find(key);
        if (it == scene_fan_.end()) return {};
        std::vector<std::shared_ptr<WsConn>> out;
        out.reserve(it->second.size());
        for (const auto& w : it->second) {
            if (auto p = w.lock()) out.push_back(std::move(p));
        }
        return out;
    }

    // Scenes of one world that currently have subscribers (an ordered range of the index).
    std::vector<scene::SceneKey> scene_fan_keys(const world::WorldKey& world) {
        const std::lock_guard lock(cell_fan_mu_);
        std::vector<scene::SceneKey> keys;
        const scene::SceneKey low{world.tenant, world.world, scene::SceneId{}};
        for (auto it = scene_fan_.lower_bound(low);
             it != scene_fan_.end() && it->first.tenant == world.tenant &&
             it->first.world == world.world;
             ++it) {
            keys.push_back(it->first);
        }
        return keys;
    }

    // A scene notification carries no payload. Commits only mark the subscription pending;
    // the drain coroutine re-reads an authorized page, so the write path never buffers
    // per-subscriber frames and messages whose HTTP completions arrive out of sequence
    // are still delivered in seq order. Like publish_cell, notifications coalesce while
    // one drain is outstanding or queued.
    void publish_scene(const scene::SceneKey& key) {
        for (auto& conn : scene_fan_targets(key)) {
            std::shared_ptr<SceneSub> sub;
            {
                const std::scoped_lock lock(conn->mu);
                for (const auto& candidate : conn->scene_subs) {
                    if (candidate->key == key) { sub = candidate; break; }
                }
            }
            if (!sub || !sub->attached.load(std::memory_order_acquire) ||
                sub->notification_queued.exchange(true, std::memory_order_acq_rel)) continue;
            net::post(conn->ws.get_executor(), [this, conn, sub] {
                sub->notification_queued.store(false, std::memory_order_release);
                if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) return;
                sub->pending = true;
                if (sub->draining) return;
                sub->draining = true;
                net::co_spawn(conn->ws.get_executor(), drain_scene(conn, sub), net::detached);
            });
        }
    }

    // World-level access changes (a revoked world grant, a removed owner) re-validate every
    // scene subscriber of that world instead of waiting for the next message.
    void publish_scene_world(const world::WorldKey& world) {
        for (const auto& key : scene_fan_keys(world)) publish_scene(key);
    }

    enum class SceneWait : std::uint8_t { ready, stalled, closed };
    enum class SceneWaitFor : std::uint8_t { written, queue_room };

    // Bounded backpressure wait on the connection executor. `written`: every frame this
    // subscription queued has left the outbound queue. `queue_room`: the queue is below the
    // connection's realtime watermark. Any frame written by the pump re-arms the stall
    // budget; a full budget without progress reports a slow consumer (stalled). The
    // budget is wall-clock rather than a count of 1 ms timer ticks: timers fire at the
    // system granularity (~15 ms on Windows), which would stretch a tick budget several
    // times beyond what the name promises.
    awaitable<SceneWait> wait_scene_progress(std::shared_ptr<WsConn> conn,
                                             std::shared_ptr<SceneSub> sub,
                                             const SceneWaitFor what) {
        const auto ready = [&] {
            sub->feed.observe_written(conn->frames_written);
            return what == SceneWaitFor::written ? sub->feed.all_written()
                                                 : conn->out.size() < conn->cap_;
        };
        if (ready()) co_return SceneWait::ready;
        net::steady_timer wait(conn->ws.get_executor());
        std::uint64_t last_written = conn->frames_written;
        auto last_progress = std::chrono::steady_clock::now();
        for (;;) {
            if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) {
                co_return SceneWait::closed;
            }
            wait.expires_after(std::chrono::milliseconds(1));
            boost::system::error_code ec;
            co_await wait.async_wait(net::redirect_error(use_awaitable, ec));
            if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) {
                co_return SceneWait::closed;
            }
            if (ready()) co_return SceneWait::ready;
            const auto now = std::chrono::steady_clock::now();
            if (conn->frames_written != last_written) {
                last_written = conn->frames_written;
                last_progress = now;
            } else if (now - last_progress >= kSceneStallBudget) {
                co_return SceneWait::stalled;
            }
        }
    }

    // One authorized page read after the subscription cursor: the REST message page
    // function with the REST page bounds. A saturated storage domain is transient, so the
    // same read at the same cursor is retried with a bounded backoff instead of ending
    // the subscription.
    awaitable<Result<scene::SceneMessagePage>> read_scene_page(
        std::shared_ptr<WsConn> conn, std::shared_ptr<SceneSub> sub) {
        const auto gateway = cfg().cell.gateway;
        CellSceneMessageReadRequest request;
        request.key = sub->key;
        request.reader = conn->credential->principal;
        request.after_seq = sub->feed.cursor();
        request.limit = scene::max_scene_message_page_rows;
        request.max_bytes = scene::max_scene_message_page_bytes;
        for (std::size_t attempt = 0;; ++attempt) {
            // Outer Result = storage-domain transport; inner Result = the gateway call.
            auto read = co_await cell_offload<Result<scene::SceneMessagePage>>(
                [gateway, request] { return gateway->list_scene_messages(request); });
            if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) {
                co_return unexpected(err("scene_unavailable", "scene subscription closed"));
            }
            if (read && read->has_value()) co_return std::move(*read);
            const Error failure = read ? read->error() : read.error();
            if (failure.code == "cell_busy" && attempt < kSceneStallTicks) {
                net::steady_timer backoff(conn->ws.get_executor());
                backoff.expires_after(std::chrono::milliseconds(1));
                boost::system::error_code ec;
                co_await backoff.async_wait(net::redirect_error(use_awaitable, ec));
                continue;
            }
            co_return unexpected(std::move(failure));
        }
    }

    // One serialized drain per scene subscription. Every message frame comes from an
    // authorized page read after the subscription cursor (the REST message page function:
    // same reader check, ordering and bounds). The next page is read only once the previous
    // page has been written, so a subscription never holds more than one page (buffered plus
    // queued frames). A page that cannot be written within the stall budget ends the
    // subscription with a terminal resync carrying the last released seq.
    awaitable<void> drain_scene(std::shared_ptr<WsConn> conn, std::shared_ptr<SceneSub> sub) {
        const auto stream = scene_stream_name(sub->key);
        const auto release_subscription = [&] {
            sub->attached.store(false, std::memory_order_release);
            {
                const std::scoped_lock lock(conn->mu);
                std::erase(conn->scene_subs, sub);
            }
            scene_fan_detach(sub->key, conn);
        };
        const auto fail = [&](const std::string& code) {
            release_subscription();
            OLY_LOG_WARN_RATE(52, 2, api, "api ws scene subscription ended code={}", code);
            conn->enqueue_replay(bj::serialize(bj::object{
                {"op", "error"}, {"code", code}, {"stream", stream}}));
        };
        const auto resync = [&](const char* reason) {
            release_subscription();
            OLY_LOG_WARN_RATE(53, 2, api, "api ws scene resync reason={} through={}", reason,
                              sub->feed.released_seq());
            conn->enqueue_replay(bj::serialize(bj::object{
                {"op", "resync"}, {"stream", stream}, {"to_seq", sub->feed.released_seq()},
                {"reason", reason}}));
        };
        try {
            for (;;) {
                if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) co_return;
                        // Backpressure: the previous page must have left the outbound queue before
                // the next authorized read.
                switch (co_await wait_scene_progress(conn, sub, SceneWaitFor::written)) {
                case SceneWait::closed: co_return;
                case SceneWait::stalled: resync("slow_consumer"); co_return;
                case SceneWait::ready: break;
                }
                auto page = co_await read_scene_page(conn, sub);
                if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) co_return;
                if (!page.has_value()) {
                    fail(page.error().code);
                    co_return;
                }
                const auto& messages = *page;
                switch (sub->feed.offer(messages)) {
                case scene::SceneFeedOffer::invalid: fail("bad_cursor"); co_return;
                case scene::SceneFeedOffer::overflow: resync("buffer_exceeded"); co_return;
                case scene::SceneFeedOffer::accepted: break;
                }
                // Hand the page to the connection in seq order. Room is awaited before the
                // message leaves the feed, so the recorded frame index is the frame's own.
                for (;;) {
                    if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) co_return;
                    if (conn->out.size() >= conn->cap_) {
                        switch (co_await wait_scene_progress(conn, sub,
                                                             SceneWaitFor::queue_room)) {
                        case SceneWait::closed: co_return;
                        case SceneWait::stalled: resync("slow_consumer"); co_return;
                        case SceneWait::ready: break;
                        }
                        if (!conn->alive || !sub->attached.load(std::memory_order_acquire)) {
                            co_return;
                        }
                    }
                    const auto frame_index = conn->frames_pushed;
                    auto message = sub->feed.release(frame_index);
                    if (!message) break;
                    if (!conn->try_enqueue_scene(
                            bj::serialize(bj::value{scene_message_frame(stream, *message)}))) {
                        co_return;   // Connection closed: nothing more can be delivered.
                    }
                }
                if (sub->feed.more()) continue;
                if (!sub->feed.synced()) {
                    sub->feed.mark_synced();
                    conn->enqueue_replay(bj::serialize(bj::object{
                        {"op", "sync"}, {"stream", stream},
                        {"from_seq", sub->feed.since_seq() + 1},
                        {"to_seq", sub->feed.cursor()}}));
                }
                if (!sub->pending) {
                    sub->draining = false;
                    co_return;
                }
                sub->pending = false;
            }
        } catch (...) {
            fail("scene_unavailable");
        }
    }

    mutable std::mutex cell_fan_mu_;
    std::map<cell::StreamKey, std::vector<std::weak_ptr<WsConn>>> cell_fan_;
    // F2+ 场景精确键扇出索引：与 cell_fan_ 同锁同纪律（短临界区、值是弱引用）。
    FanIndex<scene::SceneKey> scene_fan_;
    // 会话 ACL：绝大多数会话只有一个 owner。内联首个 key，只有多授权才分配
    // 溢出 vector；旧的每会话 unordered_set 桶数组在 100k 会话时约占 31MB。
    struct Grant {
        PrincipalId inline_key{};
        bool has_inline = false;
        std::vector<PrincipalId> more;
        bool contains(const PrincipalId key) const noexcept {
            if (has_inline && inline_key == key) return true;
            return std::find(more.begin(), more.end(), key) != more.end();
        }
        void insert(const PrincipalId key) {
            if (!has_inline) {
                inline_key = key;
                has_inline = true;
                return;
            }
            if (inline_key == key) return;
            if (std::find(more.begin(), more.end(), key) != more.end()) return;
            more.push_back(key);
        }
    };
    mutable std::mutex acl_mu;
    std::unordered_map<SessionId, Grant> acl;
    // Short critical sections only: state, a bounded try_post, or subscription cutover.
    // No disk I/O or await while holding this lock.
    mutable std::mutex cmd_mu_;
    std::unordered_map<std::string, CmdStatus> cmds;
    std::deque<std::string> cmd_order_;
    std::unordered_map<std::string, std::string> idem;   // Legacy global P18 keys.
    std::deque<std::string> idem_order_;

    struct StrictSession {
        std::shared_ptr<const logdb::StreamReader> reader;
        std::optional<uint64_t> next;
        std::size_t pending = 0;
        std::size_t committed = 0;
        // 该会话的已提交回执按受理序（FIFO）。会话窗口满时从队首回收——
        // 回收不是"停止记录"：停止记录会让重放静默重复执行，比拒绝更糟。
        std::deque<CommandId> receipt_order;
    };
    std::unordered_map<SessionId, StrictSession> strict_sessions_;
    // 被常驻预算回收的会话（读面已释放、可安全重新激活）。它与“从未装配”
    // 必须区分：后者订阅/读历史应继续 unavailable，不能被读请求造出运行时。
    // 用 list+位置索引做精确 LRU：会话会反复“激活→再回收”，若只追加 deque，
    // 陈旧条目会在超过上限后把仍在集合里的会话误删（10k 全量后核对 0/8）。
    // 上限按 1M 会话留足（100k 目标约 8 MB）；超出后最旧条目失去自动激活资格。
    std::list<SessionId> evicted_strict_lru_;
    std::unordered_map<SessionId, std::list<SessionId>::iterator> evicted_strict_pos_;
    static constexpr std::size_t kEvictedTrackCap = 1'000'000;
    std::unordered_map<CommandId, ReceiptStatus> pending_receipts_;
    std::unordered_map<CommandId, ReceiptStatus> committed_receipts_;
    // P1-4 回执窗口：全局受理序（TTL 清扫从队首开始）、墓碑环（过期识别）。
    // 三者只在命令索引互斥下变更；计数器是原子，读面不必抢那把锁。
    std::deque<CommandId> receipt_fifo_;
    std::deque<CommandId> tombstone_fifo_;
    std::unordered_set<CommandId> tombstones_;
    std::atomic<std::uint64_t> receipts_evicted_{0};
    std::atomic<std::uint64_t> tombstones_dropped_{0};
    std::atomic<std::uint64_t> expired_hits_{0};
    // 按会话的持久回执计数：激活重绑时只读本会话，不扫描全局回执表。
    // pending/committed 合并在同一节点，10 万会话少一张表的节点/桶开销。
    struct ReceiptCounts {
        std::size_t pending = 0;
        std::size_t committed = 0;
    };
    std::unordered_map<SessionId, ReceiptCounts> receipt_counts_;
    std::unique_ptr<net::thread_pool> strict_read_pool_;
    std::atomic<std::size_t> strict_reads_{0};
    // Cell storage is blocking: every gateway call runs here, never on a Beast reactor.
    // Capacity is explicit so overload is reported instead of growing an unbounded queue.
    static constexpr std::size_t kCellIoCapacity = 64;
    std::unique_ptr<net::thread_pool> cell_io_pool_;
    std::atomic<std::size_t> cell_ios_{0};
    // OIDC token-endpoint back-channel lane: synchronous outbound POSTs run only on this
    // dedicated fixed thread (budget row oidc_io), never on a Beast reactor. In-flight
    // admission is bounded so overload is reported instead of growing a queue.
    static constexpr std::size_t kOidcIoCapacity = 8;
    std::unique_ptr<net::thread_pool> oidc_io_pool_;
    std::atomic<std::size_t> oidc_ios_{0};
    // REST 消息尾窗镜像（E2.2 派生缓存：由提交事实流单源推导，N2 可删可重建；
    // 深史/审计走段存储 replay）。api 线独占，无锁。
    // D2：尾窗由 api io0 的 record_on_api_ 写、任意 api io 线程的 GET /messages 读。
    // 谱系读面拼接父会话尾窗后竞争窗口放大（实测 deque 并发 push 导致 SIGSEGV），
    // 故派生层读写统一由本锁保护（不跨 await、不持锁做磁盘 IO）。
    mutable std::mutex tail_mu_;
    std::unordered_map<SessionId, std::deque<domain::Msg>> msg_tail_;
    // 跨会话尾窗 LRU：单会话 deque 已封顶 kMsgTailCap，但会话数不能无界。
    // 淘汰只丢可重建派生缓存（尾窗/撤回标记/已重建标记），下次 GET 从日志重建。
    static constexpr std::size_t kMsgTailSessions = 4096;
    std::list<SessionId> msg_tail_lru_;
    std::unordered_map<SessionId, std::list<SessionId>::iterator> msg_tail_pos_;
    // 撤回标记（docs/03-decisions.md 决策）：与 msg_tail_ 同一派生层，由提交事件流增量维护 +
    // 首读从日志重建。REST 消息对象带 recalled=true，客户端据此隐藏；原文仍在
    // 段存储中，审计可查（永远不物理删除）。api 线独占，无锁。
    std::unordered_map<SessionId, std::unordered_set<uint64_t>> recalled_by_session_;
    // 已提交游标（**下一个** seq）：只在 on_commit 之后推进（sink → record_on_api_），
    // 供外部读取"持久化到哪"。区别于 registry.Session::head_seq（投影值，
    // emit_fact 即前进，先于落盘）——REST 暴露两者，客户端要"看到了就一定能重放"
    // 时用 committed_seq（05 §3 先持久后可见）。api 线独占，无锁。
    std::unordered_map<SessionId, uint64_t> committed_next_;
    // R9：尾窗仅由进程启动后的 on_commit 增量构建。老会话重启后第一条新消息
    // 会创建 key，此后 REST 只读 tail → 历史消息静默消失。首次读时从日志重建
    // 一次（与增量部分按 seq 合并去重），之后继续靠 on_commit 增量维护。
    std::unordered_set<SessionId> tail_rebuilt_;
    // replay 结果按 (stream, 范围) 缓存，避免重复扫目录与全链解码校验，
    // 一次 GET/messages 兜底/WS subscribe 就是 O(历史长度) 的同步读盘（在 api io 线程）。
    // 缓存只读 store 实例：read_range 是 const 且每次读自开独立 FILE*（无共享可变状态），
    // 可跨线程共享。缓存实例的 index_ 滞后于写端新批次 → read_range 走冷路径全链读，
    // 结果正确（list_segments 每读重扫目录，新段可见），只是少了 seek 快路径。
    // RCU 表（与 auth/artifact/credential_pool 同模式）：读侧无锁原子快照，
    // 未命中才 CAS 换表插入——热读路径零锁竞争。
    struct ReplayStores {
        std::unordered_map<SessionId, std::shared_ptr<logdb::StreamLog>> m;
        std::deque<SessionId> order;   // FIFO：与 m 同生共死，容量 = kReplayStoreCacheCap
    };
    mutable std::atomic<std::shared_ptr<const ReplayStores>> replay_stores_{
        std::make_shared<const ReplayStores>()};

    // 配置热调历史（运维读面）：回答"谁在何时把哪个旋钮改成了什么"。
    // 这是只读观测；生效值来自 config_state_ 的单份不可变快照。
    // 历史丢一条不影响行为，故用有界 RCU（读无锁、写 CAS），
    // 容量装配期定容，不随请求增长。revision 由 Server 分配，是内容指纹锚。
    struct ConfigChange {
        uint64_t revision = 0;
        uint64_t at_ms = 0;                 // 墙钟（运维观测，不进确定性事实流）
        domain::PrincipalId actor{};        // 平台 Owner（强类型，避免 string 往返与静默降级）
        std::string scope;                  // "runtime" / "gateway"
        std::vector<std::string> keys;      // 本补丁触及的键名（不记值，避免敏感配置外泄）
    };
    struct ConfigHistory {
        std::vector<ConfigChange> entries;   // 旧 → 新
    };
    static constexpr std::size_t kConfigHistoryCap = 64;
    mutable std::atomic<std::shared_ptr<const ConfigHistory>> config_history_{
        std::make_shared<const ConfigHistory>()};
    // 进程流：config.patched 等进程级事实的 append-only 存储（只读内存历史
    // config_history_ 之外的**持久审计面**）。装配期打开，单写者由内部 mutex 保证。
    std::unique_ptr<process::ProcessStream> process_stream_;
    void record_config_change(const ConfigChange& change) {
        auto cur = config_history_.load(std::memory_order_acquire);
        for (;;) {
            auto next = std::make_shared<ConfigHistory>(*cur);
            next->entries.push_back(change);   // 每次重试都从入参副本构造，不用 move
            if (next->entries.size() > kConfigHistoryCap) {
                next->entries.erase(next->entries.begin(),
                                    next->entries.begin() +
                                        static_cast<std::ptrdiff_t>(next->entries.size() -
                                                                    kConfigHistoryCap));
            }
            if (config_history_.compare_exchange_weak(cur, std::move(next),
                                                      std::memory_order_release,
                                                      std::memory_order_acquire)) {
                return;
            }
            // CAS 失败：cur 已被刷新为最新值，带着新快照重试；change 是 const 引用，
            // 不会被消费，故重试安全。
        }
    }
    // 进程流事实：配置热调的持久审计面（与内存 config_history_ 并存——
    // 前者可跨重启审计，后者是低开销运维读面）。append 失败只告警：
    // 配置快照已发布，不因审计写失败回滚；审计持久性不属于配置发布事务。
    void record_config_fact(const ConfigChange& change) {
        if (process_stream_ == nullptr) return;
        process::ConfigPatched v;
        v.revision = change.revision;
        v.actor = change.actor;
        v.scope = change.scope;
        v.keys = change.keys;
        if (auto r = process_stream_->append_config_patched(v); !r) {
            OLY_LOG_WARN(config, "process append config.patched failed: {}", r.error().message);
        }
    }

    bool allowed(const domain::SessionId sid, const domain::PrincipalId who) const {
        const std::scoped_lock lk(acl_mu);   // acl_mu 为 mutable：const 查询加锁
        const auto it = acl.find(sid);
        return it != acl.end() && it->second.contains(who);
    }

    // 调用方必须持有 tail_mu_。只淘汰派生缓存：被淘汰会话下次 GET 会重建。
    void touch_tail_locked(const SessionId key) {
        if (const auto it = msg_tail_pos_.find(key); it != msg_tail_pos_.end()) {
            msg_tail_lru_.splice(msg_tail_lru_.end(), msg_tail_lru_, it->second);
            return;
        }
        msg_tail_lru_.push_back(key);
        msg_tail_pos_.emplace(key, std::prev(msg_tail_lru_.end()));
        if (msg_tail_lru_.size() > kMsgTailSessions) {
            const auto victim = msg_tail_lru_.front();
            msg_tail_lru_.pop_front();
            msg_tail_pos_.erase(victim);
            msg_tail_.erase(victim);
            recalled_by_session_.erase(victim);
            tail_rebuilt_.erase(victim);
        }
    }

    // 事件外送（会话 loop 线程，05 §3 提交之后）：E2.2 统一可见策略 + 唯一 JSON 形态
    void publish(const events::EventEnvelope& e) {
        if (!stream_visible(e)) return;

        // E3.5：按 stream 二级索引扇出——只触达该流订阅者（O(订阅者)）
        // 先取目标，零订阅者直接返回，避免无谓的 event_to_json +
        // bj::serialize（会话 loop 线程上的分配 + 与 io 线程争用），
        // 而绝大多数事件没有订阅者，属纯浪费。有目标才序列化一次共享 frame。
        const auto key = stream_key(e.stream.id);
        auto targets = fan_targets(key);
        if (targets.empty()) return;
        auto frame = std::make_shared<const std::string>(
            bj::serialize(bj::value{event_to_json(e, id_str(e.stream.id))}));
        for (auto& conn : targets) {
            // 锁内只找匹配订阅并取指针（增删保护）；游标推进在锁外原子 CAS，
            // 避免持 conn->mu 做比较交换（原实现每事件每订阅者持锁）。
            std::shared_ptr<Sub> match;
            {
                const std::scoped_lock lk(conn->mu);
                for (const auto& sub : conn->subs) {
                    if (sub->sid == e.stream.id) {
                        match = sub;
                        break;
                    }
                }
            }
            if (match == nullptr) continue;
            uint64_t cur = match->next_seq.load(std::memory_order_acquire);
            while (e.seq >= cur) {
                if (match->next_seq.compare_exchange_weak(cur, e.seq + 1,
                                                          std::memory_order_acq_rel,
                                                          std::memory_order_acquire)) {
                    conn->post_shared_frame(frame, cfg().durable_message_receipts ? match : nullptr);
                    break;
                }
            }
        }
    }

    // Bind the verified prefix and receipts to one reader; a live strict session does
    // not rebind, but an evicted one has no entry and is rebuilt here.
    void receipt_bootstrap(const SessionId sid, const uint64_t next,
                           const std::vector<session::MessageReceipt>& receipts,
                           std::shared_ptr<const logdb::StreamReader> reader) {
        const std::scoped_lock lock(cmd_mu_);
        const events::StreamRef expected{events::StreamKind::Session, sid.bytes()};
        if (!reader || reader->stream_ref() != expected) return;
        if (const auto it = strict_sessions_.find(sid);
            it != strict_sessions_.end() && it->second.reader && it->second.reader != reader) {
            return;   // 活读面已绑定另一 reader：不摘可激活标记，也不建空条目
        }
        auto& stream = strict_sessions_[sid];
        // 读面已重绑，撤销“可激活”状态；同时摘掉 LRU 位置，避免陈旧条目。
        if (const auto pos = evicted_strict_pos_.find(sid); pos != evicted_strict_pos_.end()) {
            evicted_strict_lru_.erase(pos->second);
            evicted_strict_pos_.erase(pos);
        }
        if (!stream.reader) stream.reader = std::move(reader);
        if (!stream.next || next > *stream.next) stream.next = next;
        // The per-session counters die with an evicted entry; the global receipt
        // index survives. Recompute from per-session counts instead of scanning
        // every receipt of every session (that made cold activation O(total)).
        auto& counts = receipt_counts_[sid];
        for (const auto& r : receipts) {
            if (pending_receipts_.erase(r.id) != 0) {
                if (counts.pending != 0) --counts.pending;
            }
        }
        // 会话被回收时 receipt_order 随 StrictSession 一起消失，重新激活必须按
        // 回执集重建——否则该会话的窗口回收永远找不到队首（只剩全局 TTL 兜底）。
        stream.receipt_order.clear();
        const auto now = now_ms_();
        for (const auto& r : receipts) {
            const bool inserted =
                committed_receipts_
                    .try_emplace(r.id, ReceiptStatus{sid, r.actor, r.digest, r.seq, now})
                    .second;
            if (inserted) {
                ++counts.committed;
                receipt_fifo_.push_back(r.id);   // 全局 TTL 序只记首次登记
            }
            stream.receipt_order.push_back(r.id);
        }
        stream.pending = counts.pending;
        stream.committed = counts.committed;
    }

    // Eviction hook (owner loop → API state): drop the reader binding so the segment
    // handle is released. Pending/committed receipt facts stay in the global index
    // and are re-associated by receipt_bootstrap after reactivation. 批量形态让
    // 引导期一次锁内登记整块，避免 100k 会话逐条抢同一把 API 互斥。
    void forget_strict_sessions(const std::span<const SessionId> sids) {
        if (sids.empty()) return;
        const std::scoped_lock lock(cmd_mu_);
        for (const auto sid : sids) {
            strict_sessions_.erase(sid);
            if (evicted_strict_pos_.contains(sid)) continue;
            evicted_strict_lru_.push_back(sid);
            evicted_strict_pos_.emplace(sid, std::prev(evicted_strict_lru_.end()));
            if (evicted_strict_lru_.size() > kEvictedTrackCap) {
                evicted_strict_pos_.erase(evicted_strict_lru_.front());
                evicted_strict_lru_.pop_front();
            }
        }
    }

    bool strict_evicted(const SessionId sid) const {
        const std::scoped_lock lock(cmd_mu_);
        return evicted_strict_pos_.contains(sid);
    }

    // Grouped mode eviction: a cached BoundStream keeps its journal cursor alive.
    // Drop that binding (bounded cache, but eviction should not pin an inactive session).
    void forget_replay_sessions(const std::span<const SessionId> sids) {
        if (sids.empty()) return;
        std::unordered_set<SessionId> keys;
        keys.reserve(sids.size());
        for (const auto sid : sids) keys.insert(sid);
        for (;;) {
            const auto cur = replay_stores_.load(std::memory_order_acquire);
            bool present = false;
            for (const auto key : keys) {
                if (cur->m.contains(key)) {
                    present = true;
                    break;
                }
            }
            if (!present) return;
            auto next = std::make_shared<ReplayStores>(*cur);
            for (const auto key : keys) next->m.erase(key);
            std::erase_if(next->order, [&](const SessionId key) { return keys.contains(key); });
            auto expected = cur;
            if (replay_stores_.compare_exchange_strong(expected, std::move(next),
                                                       std::memory_order_acq_rel,
                                                       std::memory_order_acquire)) {
                return;
            }
        }
    }

    void receipt_retryable_drop(const SessionId sid, const CommandId id, const PrincipalId actor,
                                const ContentId digest) {
        const std::scoped_lock lock(cmd_mu_);
        const auto it = pending_receipts_.find(id);
        if (it != pending_receipts_.end() && it->second.sid == sid && it->second.actor == actor &&
            it->second.digest == digest) {
            pending_receipts_.erase(it);
            --strict_sessions_.at(sid).pending;
            if (auto p = receipt_counts_.find(sid);
                p != receipt_counts_.end() && p->second.pending != 0) {
                --p->second.pending;
            }
        }
    }

    std::optional<StrictReadView> strict_read_view(const SessionId sid) const {
        const std::scoped_lock lock(cmd_mu_);
        const auto it = strict_sessions_.find(sid);
        if (it == strict_sessions_.end() || !it->second.reader || !it->second.next) return std::nullopt;
        return StrictReadView{it->second.reader, *it->second.next};
    }

    template <class T>
    awaitable<Result<T>> strict_read(std::function<Result<T>()> fn) {
        const auto executor = co_await net::this_coro::executor;
        using Channel = net::experimental::concurrent_channel<
            void(boost::system::error_code, std::optional<Result<T>>)>;
        auto done = std::make_shared<Channel>(executor, 1);
        auto used = strict_reads_.load(std::memory_order_relaxed);
        do {
            if (used >= kStrictReadCapacity) {
                co_return unexpected(err("api:read-busy", "strict history reader is busy"));
            }
        } while (!strict_reads_.compare_exchange_weak(used, used + 1, std::memory_order_relaxed));
        try {
            net::post(*strict_read_pool_, [this, done, fn = std::move(fn)] {
                auto result = [&]() -> Result<T> {
                    try { return fn(); }
                    catch (...) { return unexpected(err("api:read-failed", "strict history read failed")); }
                }();
                strict_reads_.fetch_sub(1, std::memory_order_relaxed);
                done->try_send(boost::system::error_code{}, std::optional<Result<T>>{std::move(result)});
            });
        } catch (...) {
            strict_reads_.fetch_sub(1, std::memory_order_relaxed);
            throw;
        }
        boost::system::error_code ec;
        auto result = co_await done->async_receive(net::redirect_error(use_awaitable, ec));
        if (ec || !result) co_return unexpected(err("api:read-failed", "strict history read canceled"));
        co_return std::move(*result);
    }

    // The admission count includes queued and running gateway calls, even when their
    // waiter is cancelled. Accepted calls drain on stop; a write cannot be uncommitted
    // by cancelling its HTTP/WS coroutine.
    template <class T>
    awaitable<Result<T>> cell_offload(std::function<T()> fn) {
        if (!cell_io_pool_ || owner->stopped_.load(std::memory_order_acquire))
            co_return unexpected(err("cell_unavailable", "cell storage domain is stopped"));
        const auto executor = co_await net::this_coro::executor;
        using Channel = net::experimental::concurrent_channel<
            void(boost::system::error_code, std::optional<Result<T>>)>;
        auto done = std::make_shared<Channel>(executor, 1);
        auto used = cell_ios_.load(std::memory_order_relaxed);
        do {
            if (used >= kCellIoCapacity)
                co_return unexpected(err("cell_busy", "cell storage domain is saturated"));
        } while (!cell_ios_.compare_exchange_weak(used, used + 1, std::memory_order_relaxed));
        try {
            net::post(*cell_io_pool_, [this, done, fn = std::move(fn)] {
                auto result = [&]() -> Result<T> {
                    try { return fn(); }
                    catch (...) {
                        return unexpected(err("cell_unavailable", "cell storage call failed; write outcome may require reconciliation"));
                    }
                }();
                cell_ios_.fetch_sub(1, std::memory_order_relaxed);
                done->try_send(boost::system::error_code{}, std::optional<Result<T>>{std::move(result)});
            });
        } catch (...) {
            cell_ios_.fetch_sub(1, std::memory_order_relaxed);
            co_return unexpected(err("cell_unavailable", "cell storage submission failed"));
        }
        boost::system::error_code ec;
        auto result = co_await done->async_receive(net::redirect_error(use_awaitable, ec));
        if (ec || !result)
            co_return unexpected(err("cell_cancelled", "cell storage wait cancelled; write outcome may require reconciliation"));
        co_return std::move(*result);
    }

    // OIDC 授权码换 token 的阻塞出站调用专线：函数体在固定单线程池执行，等待方协程
    // 在 channel 上挂起（不阻塞 API reactor）；在途上限 kOidcIoCapacity，超限显式
    // external_oidc.busy，不堆积无界队列。任务一旦提交即运行到完成（结果只回投给
    // 仍存活的等待者），无提交点写副作用，取消不会丢失已提交业务状态。
    template <class T>
    awaitable<Result<T>> oidc_offload(std::function<Result<T>()> fn) {
        if (!oidc_io_pool_ || owner->stopped_.load(std::memory_order_acquire))
            co_return unexpected(err("external_oidc.unavailable",
                                     "OIDC token exchange lane is not assembled"));
        const auto executor = co_await net::this_coro::executor;
        using Channel = net::experimental::concurrent_channel<
            void(boost::system::error_code, std::optional<Result<T>>)>;
        auto done = std::make_shared<Channel>(executor, 1);
        auto used = oidc_ios_.load(std::memory_order_relaxed);
        do {
            if (used >= kOidcIoCapacity)
                co_return unexpected(err("external_oidc.busy",
                                         "OIDC token exchange lane is saturated"));
        } while (!oidc_ios_.compare_exchange_weak(used, used + 1, std::memory_order_relaxed));
        try {
            net::post(*oidc_io_pool_, [this, done, fn = std::move(fn)] {
                auto result = [&]() -> Result<T> {
                    try {
                        return fn();
                    } catch (...) {
                        return unexpected(err("external_oidc.token_request_failed",
                                              "OIDC token endpoint request failed"));
                    }
                }();
                oidc_ios_.fetch_sub(1, std::memory_order_relaxed);
                done->try_send(boost::system::error_code{},
                               std::optional<Result<T>>{std::move(result)});
            });
        } catch (...) {
            oidc_ios_.fetch_sub(1, std::memory_order_relaxed);
            co_return unexpected(err("external_oidc.unavailable",
                                     "OIDC token exchange submission failed"));
        }
        boost::system::error_code ec;
        auto result = co_await done->async_receive(net::redirect_error(use_awaitable, ec));
        if (ec || !result)
            co_return unexpected(err("external_oidc.unavailable",
                                     "OIDC token exchange wait cancelled"));
        co_return std::move(*result);
    }

    void index_legacy_event_locked(const events::EventEnvelope& e) {
        const auto cid = id_str(e.command.bytes());
        auto [it, inserted] = cmds.try_emplace(cid);
        auto& st = it->second;
        if (inserted) {
            st.inserted_ms = now_ms_();
            cmd_order_.push_back(cid);
        }
        st.events.emplace_back(e.seq, e.type);
        if (st.events.size() > kCmdEventsCap) st.events.erase(st.events.begin());
        if (e.type == "cmd.denied") st.state = "denied";
        sweep_cmds_();
    }

    void record_strict(const events::EventEnvelope& e) {
        const auto sid = SessionId::from_bytes(e.stream.id);
        const auto digest = session::decode_message_receipt(e);
        if (!digest) return;   // Invalid receipt cannot advance the accepted prefix.
        {
            const std::scoped_lock lock(cmd_mu_);
            const auto it = strict_sessions_.find(sid);
            if (it == strict_sessions_.end() || it->second.next != e.seq) return;
            auto& stream = it->second;
            const auto pending = pending_receipts_.find(e.command);
            if (*digest) {
                if (committed_receipts_.contains(e.command)) return;
                // 会话窗口满：先回收最老的一条。这条事件已经落盘，"没有回执"
                // 会让客户端重试变成第二次执行——比驱逐一条更老的记录危险得多。
                make_receipt_room_(stream);
                if (stream.committed >= cfg().max_receipts_per_session) return;
                if (pending != pending_receipts_.end() &&
                    (pending->second.sid != sid || pending->second.actor != e.actor ||
                     pending->second.digest != **digest)) return;
                committed_receipts_.emplace(
                    e.command, ReceiptStatus{sid, e.actor, **digest, e.seq, now_ms_()});
                ++stream.committed;
                stream.receipt_order.push_back(e.command);
                receipt_fifo_.push_back(e.command);
                auto& counts = receipt_counts_[sid];
                ++counts.committed;
                if (pending != pending_receipts_.end()) {
                    pending_receipts_.erase(pending);
                    --stream.pending;
                    if (counts.pending != 0) --counts.pending;
                }
            } else if (!e.command.is_nil() && pending == pending_receipts_.end() &&
                       !committed_receipts_.contains(e.command)) {
                index_legacy_event_locked(e);
            }
            stream.next = e.seq + 1;
        }
        publish(e);
    }

    // Legacy on_commit continues dispatching its cache/index work to io0.
    void record(const events::EventEnvelope& e) {
        if (e.command.is_nil()) return;
        net::post(io0(), [this, e] { record_on_api_(e); });
    }

    void record_on_api_(const events::EventEnvelope& e) {
        {
            const std::scoped_lock lock(cmd_mu_);
            index_legacy_event_locked(e);
            auto& c = committed_next_[SessionId::from_bytes(e.stream.id)];
            if (e.seq + 1 > c) c = e.seq + 1;
        }

        // 消息尾窗镜像（E2.2 派生缓存）+ 撤回标记（docs/03-decisions.md 决策）。
        // 两者同源于提交事件流：appended 建尾窗、recalled 记 target_seq；
        // REST 带 recalled=true，WS 已下发 target_seq，两条读路一致。
        if (e.type == "message.appended" || e.type == "message.recalled") {
            const std::scoped_lock lk(tail_mu_);
            const auto sid_e = domain::SessionId::from_bytes(e.stream.id);
            // D2：fork 子会话的自有 seq 从 0 起；对外读面映射到父链位点之后。
            // 只改读投影，事实流里的 seq 保持原值（单一真相源）。
            uint64_t base = 0;
            if (owner != nullptr) {
                const auto lin = owner->identity_shard().lineage_snapshot();
                if (const auto nd = lin->node(sid_e);
                    nd.has_value() && nd->origin.parent != sid_e) {
                    base = nd->origin.offset_seq;
                }
            }
            const auto tail_key = sid_e;
            if (e.type == "message.recalled") {
                codec::Decoder d(e.payload_bin);
                const auto target = d.u64();
                if (d.ok()) {
                    touch_tail_locked(tail_key);
                    recalled_by_session_[tail_key].insert(base + target);
                }
            } else {
                codec::Decoder d(e.payload_bin);
                const auto actor = d.ulid();
                const auto text = d.text();
                if (d.ok()) {
                    touch_tail_locked(tail_key);
                    auto& tail = msg_tail_[tail_key];
                    tail.push_back(domain::Msg{base + e.seq, domain::PrincipalId::from_bytes(actor),
                                               std::move(text)});
                    while (tail.size() > kMsgTailCap) tail.pop_front();
                }
            }
        }
    }

    static uint64_t now_ms_() noexcept {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }
    // 墙钟毫秒（Unix epoch）：仅用于运维读面的"何时"展示，不进确定性事实流。
    static uint64_t wall_ms() noexcept {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count());
    }

    // B11 摊还清扫（P4 细化：不再全表 erase_if）。
    // 原实现"超容量即对全表 erase_if + 全队列 erase_if"——一次请求里
    // 扫 4096 项并重建队列，是偶发尖峰（而它恰好发生在用户请求路径上）。
    // cmd_order_ 是插入序，且 inserted_ms 沿它单调不减 ⇒ 从队首弹就是
    // TTL 顺序，碰到首条未过期即可停。每次只处理 kCmdSweepBudget 条，
    // 总成本不变但被摊平到 O(1)/次；残留项在弹出时顺手回收。
    void sweep_cmds_() {
        const auto now = now_ms_();
        for (std::size_t n = 0; n < kCmdSweepBudget && !cmd_order_.empty(); ++n) {
            const auto it = cmds.find(cmd_order_.front());
            const bool expired =
                it != cmds.end() && now - it->second.inserted_ms > kCmdTtlMs;
            if (!expired && cmds.size() <= kCmdCap) break;   // 队首未过期且不超容
            if (it != cmds.end()) cmds.erase(it);
            cmd_order_.pop_front();   // 队列残项（被容量扫掉的 id）就地回收
        }
        for (std::size_t n = 0; n < kCmdSweepBudget && !idem_order_.empty() && idem.size() > kCmdCap;
             ++n) {
            const auto it = idem.find(idem_order_.front());
            idem_order_.pop_front();
            if (it != idem.end()) idem.erase(it);
        }
    }

    // ── 持久回执窗口（P1-4）─────────────────────────────────────────────────
    // 回收一条已提交回执：从全局索引与两处队列摘除，并把 CommandId 记进墓碑。
    // 墓碑是"曾存在"的唯一证据——没有它，过期重放与全新请求无法区分，只能在
    // "重复执行"与"拒绝所有未命中"之间二选一，两者都不可接受。
    void evict_receipt_(const CommandId id) {
        const auto it = committed_receipts_.find(id);
        if (it == committed_receipts_.end()) return;
        const auto sid = it->second.sid;
        committed_receipts_.erase(it);
        if (const auto c = receipt_counts_.find(sid); c != receipt_counts_.end()) {
            if (c->second.committed != 0) --c->second.committed;
        }
        if (const auto s = strict_sessions_.find(sid); s != strict_sessions_.end()) {
            if (s->second.committed != 0) --s->second.committed;
            auto& q = s->second.receipt_order;
            if (!q.empty() && q.front() == id) {
                q.pop_front();
            } else {
                std::erase(q, id);   // 会话被回收后重建的顺序里可能不在队首
            }
        }
        note_tombstone_(id);
    }

    void note_tombstone_(const CommandId id) {
        receipts_evicted_.fetch_add(1, std::memory_order_relaxed);
        if (cfg().max_tombstones == 0) return;
        if (!tombstones_.insert(id).second) return;
        tombstone_fifo_.push_back(id);
        // 墓碑也是内存：挤掉最老的一条，之后它的重放退回"按新命令执行"。
        while (tombstone_fifo_.size() > cfg().max_tombstones) {
            tombstones_.erase(tombstone_fifo_.front());
            tombstone_fifo_.pop_front();
            tombstones_dropped_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // 从全局队首按 TTL 回收。receipt_fifo_ 是受理序、received_at_ms 沿它单调不减
    // ⇒ 队首未过期即可停。与 sweep_cmds_ 同一摊还纪律：固定预算，不做全表扫描。
    void sweep_receipts_() {
        const auto ttl = cfg().receipt_ttl_ms;
        if (ttl == 0) return;
        const auto now = now_ms_();
        for (std::size_t n = 0; n < kReceiptSweepBudget && !receipt_fifo_.empty(); ++n) {
            const auto id = receipt_fifo_.front();
            const auto it = committed_receipts_.find(id);
            if (it == committed_receipts_.end()) {
                receipt_fifo_.pop_front();   // 已被会话窗口回收的残项
                continue;
            }
            if (now - it->second.received_at_ms <= ttl) break;
            receipt_fifo_.pop_front();
            evict_receipt_(id);
        }
    }

    // 会话窗口满：回收该会话最老的回执（而不是停止记录）。预算内回收，仍满则
    // 由调用方 429——拒绝新请求是可重试的，留一个"永远拿不到回执"的空洞不是。
    void make_receipt_room_(StrictSession& stream) {
        std::size_t guard = 0;
        while (stream.committed >= cfg().max_receipts_per_session &&
               !stream.receipt_order.empty() && guard++ < cfg().max_receipts_per_session) {
            evict_receipt_(stream.receipt_order.front());
        }
    }

    // 回执窗口读数的快照（持命令互斥取三张表的大小）。
    ReceiptStats receipt_stats_locked() const {
        ReceiptStats out;
        const std::scoped_lock lock(cmd_mu_);
        out.committed = committed_receipts_.size();
        out.pending = pending_receipts_.size();
        out.tombstones = tombstones_.size();
        out.evicted = receipts_evicted_.load(std::memory_order_relaxed);
        out.tombstones_dropped = tombstones_dropped_.load(std::memory_order_relaxed);
        out.expired_hits = expired_hits_.load(std::memory_order_relaxed);
        return out;
    }

    // 车道深度读面（P0..P3 顺序即优先级，与 Gateway::Caps::lane_depth 同序）
    bj::array lane_json() const {
        bj::array a;
        for (const auto v : owner->gw_lane_depth()) a.emplace_back(v);
        return a;
    }
    // 熔断阈值读面：运维要能看清"现在按什么阈值熔断"，否则调完不知道基线。
    bj::object breaker_json() const {
        const auto b = owner->gw_breaker();
        return bj::object{{"window", b.window},
                          {"fail_ratio", b.fail_ratio},
                          {"cooldown_ms", b.cooldown_ms}};
    }

    // 一次 load 序列化整份配置，响应中 revision 与值始终来自同一版本。
    bj::object config_json(const std::shared_ptr<const Server::ConfigState>& state) const {
        const auto& rt = state->runtime;
        const auto& gw = *state->gateway;
        bj::array lanes;
        for (const auto depth : gw.lane_depth) lanes.emplace_back(depth);
        return bj::object{
            {"revision", state->revision},
            {"runtime", bj::object{{"deadline_ms", rt.deadline_ms},
                                   {"max_tokens", rt.max_tokens},
                                   {"tool_cache_capacity", rt.tool_cache_capacity},
                                   {"tool_cache_ttl_ms", rt.tool_cache_ttl_ms}}},
            {"gateway", bj::object{{"max_inflight", gw.max_inflight},
                                   {"max_switch", gw.max_switch},
                                   {"lane_depth", std::move(lanes)},
                                   {"breaker", bj::object{{"window", gw.breaker.window},
                                                          {"fail_ratio", gw.breaker.fail_ratio},
                                                          {"cooldown_ms", gw.breaker.cooldown_ms}}}}},
            {"publication", bj::object{{"atomic_scope", "api_config_snapshot"},
                                       {"gateway_application", "asynchronous_per_domain"},
                                       {"tool_cache_application", "separate_cache_lock"}}}};
    }

    // 只读 store 取用（REST 历史 / WS sync；与写端共享段文件）
    // P5：复用缓存的只读 store，避免每次 open 的全链校验（api io 线程同步读盘）。
    Result<std::shared_ptr<logdb::StreamLog>> replay_store(
        const domain::SessionId sid) const {
        if (cfg().shared_session_journal) {
            return unexpected(err("api:legacy-replay-disabled", "shared session journal does not open session segments"));
        }
        const auto key = sid;
        {
            const auto snap = replay_stores_.load(std::memory_order_acquire);   // 无锁读
            const auto it = snap->m.find(key);
            if (it != snap->m.end()) return it->second;
        }
        std::shared_ptr<logdb::StreamLog> store;
        if (cfg().grouped_session_segments) {
            if (owner->group_session_journals_.empty()) {
                return unexpected(err("api:grouped-session-config",
                                      "grouped session journals are not assembled"));
            }
            const auto index = domain::id_key(sid) % owner->group_session_journals_.size();
            auto bound = owner->group_session_journals_[index]->bind_confirmed(
                events::StreamRef{events::StreamKind::Session, sid.bytes()});
            if (!bound) return unexpected(bound.error());
            store = std::move(*bound);
        } else {
            auto opened = logdb::SegmentStore::open(
                owner->cfg_.store_root / sid.str(),
                events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
            if (!opened) return unexpected(opened.error());
            store = std::make_shared<logdb::SegmentStore>(std::move(opened.value()));
        }
        // CAS 换表（并发首开只会多重 open 一次，最终同值实例；读侧始终看到完整表）
        for (;;) {
            const auto cur = replay_stores_.load(std::memory_order_acquire);
            if (const auto hit = cur->m.find(key); hit != cur->m.end()) {
                return hit->second;   // 并存首开：用先入表者（二者结果都对，只是索引新旧不同）
            }
            auto next = std::make_shared<ReplayStores>(*cur);
            // FIFO 淘汰：缓存上限固定，句柄与批次索引不随"读过的会话总数"增长。
            // 淘汰只丢弃缓存引用；仍持有该 store 的在途读由 shared_ptr 保活。
            while (next->m.size() >= kReplayStoreCacheCap && !next->order.empty()) {
                const auto oldest = next->order.front();
                next->order.pop_front();
                next->m.erase(oldest);
            }
            next->m.insert_or_assign(key, store);
            next->order.push_back(key);
            auto expected = cur;
            if (replay_stores_.compare_exchange_strong(expected, std::move(next),
                                                      std::memory_order_acq_rel,
                                                      std::memory_order_acquire)) {
                return store;
            }
        }
    }

    Result<std::vector<events::EventEnvelope>> replay(const domain::SessionId sid,
                                                      const uint64_t from,
                                                      const std::size_t limit) const {
        const auto store = replay_store(sid);
        if (!store) return unexpected(store.error());
        return store.value()->read_range(from, limit);
    }

    // P1 尾读：首读尾窗只需"最后 N 条消息"，不必从创世解码到 kReplayLimit。
    // 记录预算与旧路径对齐（≤ kReplayLimit），保证任何情况下都不会比改造前更慢。
    Result<logdb::TailRead> replay_tail(const domain::SessionId sid,
                                      const std::size_t limit) const {
        const auto store = replay_store(sid);
        if (!store) return unexpected(store.error());
        return store.value()->read_tail(~0ull, limit, "message.appended", kReplayLimit);
    }
};

// ── HTTP 路由（M0 最小面，10 §4）─────────────────────────────────────

namespace {

// 把一次请求记入独立审计面：选取"谁/怎么调用/结果"，绝不写 Authorization 原文。
void audit_request(Server::Impl& impl, const http::request<http::string_body>& req,
                   const std::optional<api::Credential>& cred, const uint64_t fp,
                   const std::string_view decision, const unsigned status) {
    api::AuditEntry e;
    e.at_ms = impl.owner->api_now_us() / 1000;
    e.token_fp = fp;
    if (cred.has_value()) e.principal = domain::ulid_key(cred->principal);
    e.method = std::string{req.method_string()};
    const std::string target{req.target()};
    const auto qpos = target.find('?');   // query 里可能带回调 URL/密钥 → 不记
    e.path = target.substr(0, qpos);
    e.decision = decision;
    e.status = status;
    impl.api_audit().record(std::move(e));
}

std::optional<api::Credential> active_auth_credential(Server::Impl& impl,
                                                      const std::string_view token) {
    const auto raw = impl.auth().credential(token);
    if (!raw.has_value()) return std::nullopt;
    if (!raw->active(impl.owner->api_epoch_ms())) return std::nullopt;
    return raw;
}

std::optional<api::Credential> auth_credential(Server::Impl& impl,
                                               const http::request<http::string_body>& req) {
    const auto bearer = bearer_of(req[http::field::authorization]);
    if (!bearer.has_value()) return std::nullopt;
    return active_auth_credential(impl, *bearer);
}

// Persist the complete snapshot before publishing it in memory. A failed write
// leaves the live table unchanged and reports `auth.credential_persist_failed`
// instead of returning a token that would disappear on restart.
bool commit_credentials(Server::Impl& impl, std::vector<api::CredentialRecord> records) {
    if (!impl.cfg().credentials_file.empty()) {
        const auto saved = api::save_credential_file(impl.cfg().credentials_file, records);
        if (!saved.has_value()) {
            OLY_LOG_ERROR(api, "credential store write failed code={}", saved.error().code);
            return false;
        }
    }
    impl.auth().replace_records(records);
    return true;
}

// Persist the external binding snapshot before publishing it in memory, mirroring
// the credential store's write-ahead ordering.
bool commit_external_identities(Server::Impl& impl,
                                std::vector<api::ExternalIdentity> entries) {
    if (!impl.cfg().external_identities_file.empty()) {
        const auto saved = api::save_external_identity_file(
            impl.cfg().external_identities_file, entries);
        if (!saved.has_value()) {
            OLY_LOG_ERROR(api, "external identity store write failed code={}",
                          saved.error().code);
            return false;
        }
    }
    const auto replaced = impl.external_identities().replace_entries(std::move(entries));
    if (!replaced.has_value()) {
        OLY_LOG_ERROR(api, "external identity store replace failed code={}",
                      replaced.error().code);
        return false;
    }
    return true;
}

std::optional<api::ExternalIdentity> find_external_identity(
    const api::ExternalIdentityDirectory& directory, const std::string_view issuer,
    const std::string_view subject) {
    return directory.find(issuer, subject);
}

bj::object external_identity_json(const api::ExternalIdentity& entry) {
    return bj::object{{"issuer", entry.issuer},
                      {"subject", entry.subject},
                      {"principal_id", entry.principal.str()},
                      {"bound_at_ms", entry.bound_at_ms}};
}

Result<void> mint_credential(Server::Impl& impl, const ContentId digest,
                             api::Credential credential) {
    const auto now_ms = credential.created_at_ms;
    std::scoped_lock lk(impl.credential_mu_);
    auto records = impl.auth().records();
    for (const auto& existing : records) {
        if (existing.digest == digest) {
            return unexpected(err("auth.credential_collision",
                                  "token digest already exists"));
        }
    }
    const auto capacity = impl.cfg().api_credential_capacity;
    if (records.size() >= capacity) {
        // Expired/revoked audit rows yield space first; active credentials never do.
        std::erase_if(records, [now_ms](const api::CredentialRecord& record) {
            return !record.credential.active(now_ms);
        });
        if (records.size() >= capacity) {
            return unexpected(err("auth.credential_capacity",
                                  "credential store capacity reached"));
        }
    }
    records.push_back(api::CredentialRecord{digest, credential});
    if (!commit_credentials(impl, std::move(records))) {
        return unexpected(err("auth.credential_persist_failed",
                              "credential store write failed"));
    }
    return {};
}

constexpr std::uint64_t kMaxApiTokenTtlMs = 30ull * 24 * 3600 * 1000;

bool parse_token_ttl(const bj::object& body, const std::uint64_t default_ttl,
                     std::uint64_t& out) {
    out = default_ttl;
    const auto it = body.find("ttl_ms");
    if (it == body.end()) return true;
    const auto& value = it->value();
    std::uint64_t ttl = 0;
    if (value.is_uint64()) {
        ttl = value.as_uint64();
    } else if (value.is_int64()) {
        if (value.as_int64() < 0) return false;
        ttl = static_cast<std::uint64_t>(value.as_int64());
    } else {
        return false;
    }
    if (ttl > kMaxApiTokenTtlMs) return false;
    out = ttl;
    return true;
}

std::optional<std::uint64_t> token_expiry_ms(const std::uint64_t now_ms,
                                             const std::uint64_t ttl_ms) {
    if (ttl_ms == 0) return std::nullopt;
    if (now_ms > std::numeric_limits<std::uint64_t>::max() - ttl_ms) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return now_ms + ttl_ms;
}

std::optional<ContentId> parse_token_digest(const std::string_view text) {
    if (text.size() != 64) return std::nullopt;
    const auto raw = from_hex(text);
    if (!raw.has_value() || raw->size() != 32) return std::nullopt;
    std::array<std::byte, 32> bytes{};
    std::copy(raw->begin(), raw->end(), bytes.begin());
    return ContentId::from_bytes(bytes);
}

struct RawQueryParam {
    bool present{};
    bool valid{};
    std::string value;
};

// Extract a raw query parameter without percent-decoding for strictly visible-ASCII
// list filters/cursors. An empty, overlong, or non-visible value is reported as
// present-but-invalid so routes fail closed instead of silently ignoring it.
RawQueryParam raw_query_param(const std::string_view query, const std::string_view key,
                              const std::size_t max_len) {
    const std::string needle = std::string{key} + "=";
    std::size_t pos = 0;
    while ((pos = query.find(needle, pos)) != std::string_view::npos) {
        const bool clean_head = pos == 0 || query[pos - 1] == '&';
        const std::size_t begin = pos + needle.size();
        pos = begin;
        if (!clean_head) continue;
        const std::size_t end = query.find('&', begin);
        const auto text = query.substr(begin, end == std::string_view::npos
                                                  ? std::string_view::npos
                                                  : end - begin);
        RawQueryParam out;
        out.present = true;
        if (text.empty() || text.size() > max_len) return out;
        for (const char raw : text) {
            const auto c = static_cast<unsigned char>(raw);
            if (c < 0x21u || c > 0x7eu) return out;
        }
        out.valid = true;
        out.value.assign(text);
        return out;
    }
    return RawQueryParam{};
}

// Extract and strictly percent-decode a query component (%HH only; raw characters must
// be visible ASCII 0x21..0x7E). Decoded NUL is rejected; callers validate text/UTF-8 shape.
RawQueryParam decoded_query_param(const std::string_view query, const std::string_view key,
                                  const std::size_t max_raw_len) {
    RawQueryParam out = raw_query_param(query, key, max_raw_len);
    if (!out.present || !out.valid) return out;
    const std::string raw = out.value;
    out.value.clear();
    out.value.reserve(raw.size());
    out.valid = false;
    const auto hex_value = [](const char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != '%') {
            out.value.push_back(raw[i]);
            continue;
        }
        if (i + 2 >= raw.size()) return out;
        const int hi = hex_value(raw[i + 1]);
        const int lo = hex_value(raw[i + 2]);
        if (hi < 0 || lo < 0) return out;
        const char decoded = static_cast<char>((hi << 4) | lo);
        if (decoded == '\0') return out;
        out.value.push_back(decoded);
        i += 2;
    }
    out.valid = !out.value.empty();
    return out;
}

std::optional<std::uint64_t> parse_u64_text(const std::string_view text) {
    std::uint64_t value = 0;
    const auto res = std::from_chars(text.data(), text.data() + text.size(), value);
    if (res.ec != std::errc{} || res.ptr != text.data() + text.size()) return std::nullopt;
    return value;
}

std::optional<cell::Lifecycle> parse_lifecycle_param_text(const std::string_view text) {
    if (text == "active") return cell::Lifecycle::active;
    if (text == "frozen") return cell::Lifecycle::frozen;
    if (text == "archived") return cell::Lifecycle::archived;
    return std::nullopt;
}

bj::array scope_names_json(const std::uint32_t scopes) {
    bj::array out;
    if ((scopes & api::kScopeRead) != 0) out.push_back("read");
    if ((scopes & api::kScopeReply) != 0) out.push_back("reply");
    if ((scopes & api::kScopeAdmin) != 0) out.push_back("admin");
    return out;
}

bj::object credential_json(const api::CredentialRecord& record, const std::uint64_t now_ms) {
    bj::object out;
    out["digest"] = record.digest.str();
    out["principal_id"] = record.credential.principal.str();
    out["kind"] = record.credential.is_service() ? "service" : "user";
    out["scopes"] = record.credential.is_service()
                        ? scope_names_json(record.credential.scopes)
                        : scope_names_json(api::kScopeAll);
    out["created_at_ms"] = record.credential.created_at_ms;
    if (record.credential.expires_at_ms.has_value()) {
        out["expires_at_ms"] = *record.credential.expires_at_ms;
    } else {
        out["expires_at_ms"] = nullptr;
    }
    if (record.credential.revoked_at_ms.has_value()) {
        out["revoked_at_ms"] = *record.credential.revoked_at_ms;
    } else {
        out["revoked_at_ms"] = nullptr;
    }
    out["state"] = record.credential.revoked()
                       ? "revoked"
                       : (record.credential.expired(now_ms) ? "expired" : "active");
    return out;
}

std::optional<domain::PrincipalId> auth_actor(Server::Impl& impl,
                                              const http::request<http::string_body>& req) {
    const auto c = auth_credential(impl, req);
    return c.has_value() ? std::optional<domain::PrincipalId>{c->principal} : std::nullopt;
}

// 平台运维动作（迁移/恢复）：服务令牌必须显式带 admin scope。
// 人类令牌不在此限——权限仍由 owner/成员裁决说了算。
bool admin_scope_denied(const api::Credential& c) {
    return c.is_service() && !c.allows(api::kScopeAdmin);
}

domain::Decision session_permission(Server::Impl& impl, const SessionId sid,
                                    const domain::Action action, const PrincipalId actor) {
    const auto snap = impl.identity().snapshot();
    const auto* acc = snap->session(sid);
    return acc != nullptr ? domain::check(*snap, *acc, action, actor)
                          : domain::check(impl.owner->registry(), action, sid, actor);
}

std::optional<bj::object> body_object(const http::request<http::string_body>& req) {
    try {
        auto v = bj::parse(req.body());
        return std::move(v).as_object();
    } catch (...) {
        return std::nullopt;
    }
}

http::response<http::string_body> handle_route(Server::Impl& impl,
                                               const http::request<http::string_body>& req) {
    const std::string target{req.target()};
    const auto qpos = target.find('?');
    const auto seg = split_path(std::string_view{target}.substr(0, qpos));
    const std::string_view query =
        std::string_view{target}.substr(qpos == std::string::npos ? target.size() : qpos + 1);

    if (seg.empty() || seg[0] != "v1") return err_res(404, "not_found", "unknown path");

    // P1-6: a newer replica epoch has fenced this node, or the lease that proves we are
    // still the only writer has run out (partitioned old primary). Reads stay available
    // so operators can inspect state, but every session mutation must stop locally.
    if (impl.owner->replica_writes_blocked() && seg.size() >= 2 && seg[1] == "sessions" &&
        (req.method() == http::verb::post || req.method() == http::verb::put ||
         req.method() == http::verb::delete_)) {
        const std::string reason{impl.owner->replica_write_block_reason()};
        return err_res(503, reason, "node cannot accept writes: " + reason);
    }

    // Strict GET messages bypass this router and use a verified reader. All other
    // session routes not listed here are denied before legacy replay or identity changes.
    const bool journal_mode = impl.cfg().shared_session_journal ||
                              impl.cfg().grouped_session_segments;
    if (journal_mode && seg.size() >= 2 && seg[1] == "sessions") {
        const bool metadata = req.method() == http::verb::get &&
                              (seg.size() == 3 || (seg.size() == 4 && seg[3] == "members"));
        // Non-durable grouped mode reads history through the legacy replay path;
        // shared mode serves it from the strict verified reader before this router.
        const bool history = req.method() == http::verb::get && seg.size() == 4 &&
                             seg[3] == "messages" && impl.cfg().grouped_session_segments;
        const bool send_or_control = req.method() == http::verb::post && seg.size() == 4 &&
                                     (seg[3] == "messages" || seg[3] == "director");
        const bool create = req.method() == http::verb::post && seg.size() == 2 && seg[1] == "sessions";
        if (!metadata && !history && !send_or_control && !create) {
            return err_res(412,
                           impl.cfg().shared_session_journal
                               ? "shared_session_route_disabled"
                               : "grouped_session_route_disabled",
                           "session route is unavailable with the session journal");
        }
    }

    // ── POST /v1/auth/tokens（10 §4.1；M0 = 主体存在即签发）──────────
    if (req.method() == http::verb::post && seg.size() == 3 && seg[1] == "auth" &&
        seg[2] == "tokens") {
        // 签发口收口：配置了 bootstrap_token 的形态必须凭引导令牌或已签发的
        // 平台 Owner 人类令牌；空配置 = M0 开发兼容（引导期无凭据可签发）。
        // 服务令牌永远不能换人类令牌（scope=read 泄露不能升级为全权）。
        const auto bearer = bearer_of(req[http::field::authorization]);
        if (!impl.cfg().bootstrap_token.empty()) {
            if (!bearer.has_value()) {
                return err_res(401, "unauthorized", "bootstrap token required");
            }
            const bool bootstrap = *bearer == impl.cfg().bootstrap_token;
            const auto issuer = active_auth_credential(impl, *bearer);
            if (!bootstrap && (!issuer.has_value() || issuer->is_service() ||
                               !impl.owner->is_platform_owner(issuer->principal))) {
                return err_res(403, "forbidden", "bootstrap token or platform owner required");
            }
        } else if (bearer.has_value()) {
            const auto issuer = active_auth_credential(impl, *bearer);
            if (issuer.has_value() && issuer->is_service()) {
                return err_res(403, "forbidden", "service tokens cannot issue tokens");
            }
        }
        auto body = body_object(req);
        if (!body || !body->contains("principal_id")) {
            return err_res(400, "validation_failed", "principal_id required");
        }
        const auto pid = parse_pid(bj::value_to<std::string>((*body)["principal_id"]));
        if (!pid || impl.identity().snapshot()->principal(*pid) == nullptr) {
            return err_res(404, "not_found", "principal not found");
        }
        std::uint64_t ttl_ms = 0;
        if (!parse_token_ttl(*body, impl.cfg().api_token_ttl_ms, ttl_ms)) {
            return err_res(400, "validation_failed", "ttl_ms is invalid");
        }
        const auto now_ms = impl.owner->api_epoch_ms();
        const auto token = "tok-" + UlidFactory{}.next().str();
        api::Credential credential;
        credential.principal = *pid;
        credential.kind = api::TokenKind::User;
        credential.scopes = api::kScopeAll;
        credential.created_at_ms = now_ms;
        credential.expires_at_ms = token_expiry_ms(now_ms, ttl_ms);
        const api::CredentialRecord record{api::Auth::digest_of(token), credential};
        auto minted = mint_credential(impl, record.digest, credential);
        if (!minted.has_value()) {
            if (minted.error().code == "auth.credential_capacity") {
                return err_res(429, "auth.credential_capacity",
                               "credential store capacity reached");
            }
            return err_res(500, "auth.credential_persist_failed",
                           "credential store write failed");
        }
        bj::object out = credential_json(record, now_ms);
        out["token"] = token;
        return json_res(200, std::move(out));
    }

    // ── POST /v1/auth/external/exchange（外部身份断言兑换 API 令牌）──────────
    // 断言为紧凑 JWS（HS256），由部署配置的受信任 issuer 共享密钥签名；不要求
    // Bearer。校验通过后按 (issuer, subject) 绑定查找本服务主体并签发普通用户
    // 令牌（与 /v1/auth/tokens 同一持久提交与容量语义），jti 一次性防重放。
    if (req.method() == http::verb::post && seg.size() == 4 && seg[1] == "auth" &&
        seg[2] == "external" && seg[3] == "exchange") {
        const auto rejected = [&impl](const unsigned status, const std::string& code,
                                      const std::string& message) {
            impl.external_exchange_rejected_.fetch_add(1, std::memory_order_relaxed);
            return err_res(status, code, message);
        };
        std::shared_ptr<const std::vector<api::ExternalIssuer>> issuer_snapshot;
        std::span<const api::ExternalIssuer> issuers;
        if (const auto& ring = impl.cfg().external_issuer_ring; ring != nullptr) {
            issuer_snapshot = ring->current();
            issuers = *issuer_snapshot;
        } else {
            issuers = impl.cfg().external_issuers;
        }
        if (issuers.empty()) {
            return rejected(503, "auth.external_unconfigured",
                            "external identity exchange is not configured");
        }
        auto body = body_object(req);
        if (!body || !body->contains("assertion") || !(*body)["assertion"].is_string()) {
            return rejected(400, "validation_failed", "assertion required");
        }
        const std::string assertion{(*body)["assertion"].as_string()};
        std::uint64_t ttl_ms = 0;
        if (!parse_token_ttl(*body, impl.cfg().api_token_ttl_ms, ttl_ms)) {
            return rejected(400, "validation_failed", "ttl_ms is invalid");
        }
        const auto now_ms = impl.owner->api_epoch_ms();
        const auto verified = api::verify_external_assertion(assertion, issuers, now_ms);
        if (!verified.has_value()) {
            // A rotated IdP key looks like an unknown key / bad signature on the first
            // request after rotation: nudge the OIDC ring to refresh promptly (rate
            // limited inside the ring). Static-secret rings ignore this as a no-op.
            const auto& code = verified.error().code;
            if (const auto& ring = impl.cfg().external_issuer_ring; ring != nullptr &&
                (code == "external_assertion.key_unknown" ||
                 code == "external_assertion.signature_invalid")) {
                ring->request_refresh();
            }
            return rejected(401, code, verified.error().message);
        }
        const auto bound =
            impl.external_identities().resolve(verified->issuer, verified->subject);
        if (!bound.has_value()) {
            return rejected(403, "auth.external_identity_unmapped",
                            "external identity is not bound to a principal");
        }
        const auto* principal = impl.identity().snapshot()->principal(*bound);
        if (principal == nullptr) {
            return rejected(409, "auth.external_identity_pending",
                            "bound principal is not provisioned yet");
        }
        if (principal->kind != domain::PrincipalKind::User) {
            return rejected(403, "auth.external_identity_invalid",
                            "bound principal is not a user");
        }
        const auto consumed = impl.external_replay().consume(
            verified->issuer, verified->jti, verified->expires_at_ms, now_ms);
        if (!consumed.has_value()) {
            const unsigned status =
                consumed.error().code == "external_assertion.replay_capacity" ? 429u : 401u;
            return rejected(status, consumed.error().code, consumed.error().message);
        }
        const auto token = "tok-" + UlidFactory{}.next().str();
        api::Credential credential;
        credential.principal = *bound;
        credential.kind = api::TokenKind::User;
        credential.scopes = api::kScopeAll;
        credential.created_at_ms = now_ms;
        credential.expires_at_ms = token_expiry_ms(now_ms, ttl_ms);
        const api::CredentialRecord record{api::Auth::digest_of(token), credential};
        auto minted = mint_credential(impl, record.digest, credential);
        if (!minted.has_value()) {
            if (minted.error().code == "auth.credential_capacity") {
                return rejected(429, "auth.credential_capacity",
                                "credential store capacity reached");
            }
            return rejected(500, "auth.credential_persist_failed",
                            "credential store write failed");
        }
        impl.external_exchange_ok_.fetch_add(1, std::memory_order_relaxed);
        bj::object out = credential_json(record, now_ms);
        out["token"] = token;
        out["issuer"] = verified->issuer;
        out["subject"] = verified->subject;
        return json_res(200, std::move(out));
    }

    // ── POST /v1/auth/revoke（当前 Bearer 自撤销；含低权限服务令牌）──────
    if (req.method() == http::verb::post && seg.size() == 3 && seg[1] == "auth" &&
        seg[2] == "revoke") {
        const auto bearer = bearer_of(req[http::field::authorization]);
        if (!bearer.has_value() || bearer->empty()) {
            return err_res(401, "unauthorized", "missing or unknown token");
        }
        const auto current = active_auth_credential(impl, *bearer);
        if (!current.has_value()) {
            return err_res(401, "unauthorized", "missing or unknown token");
        }
        const auto digest = api::Auth::digest_of(*bearer);
        const auto now_ms = impl.owner->api_epoch_ms();
        std::uint64_t revoked_at = now_ms;
        {
            std::scoped_lock lk(impl.credential_mu_);
            auto records = impl.auth().records();
            bool found = false;
            for (auto& record : records) {
                if (record.digest != digest) continue;
                found = true;
                if (record.credential.revoked_at_ms.has_value()) {
                    revoked_at = *record.credential.revoked_at_ms;
                } else {
                    record.credential.revoked_at_ms = now_ms;
                }
                break;
            }
            if (!found) return err_res(401, "unauthorized", "missing or unknown token");
            if (!commit_credentials(impl, std::move(records))) {
                return err_res(500, "auth.credential_persist_failed",
                               "credential store write failed");
            }
        }
        bj::object out{{"revoked", true}, {"digest", digest.str()},
                       {"principal_id", current->principal.str()},
                       {"revoked_at_ms", revoked_at}};
        return json_res(200, std::move(out));
    }

    // ── POST /v1/auth/service-tokens（M2 开放 API：scope 限定的第三方令牌）──
    // 发起者必须是人类且平台 Owner（签发服务凭据是平台级动作）。
    // 主体不得是平台 Owner——"可粘贴的令牌绕过运维面"不该存在。
    if (req.method() == http::verb::post && seg.size() == 3 && seg[1] == "auth" &&
        seg[2] == "service-tokens") {
        const auto issuer = auth_credential(impl, req);
        if (!issuer.has_value()) return err_res(401, "unauthorized", "missing or unknown token");
        if (issuer->is_service()) {
            return err_res(403, "forbidden", "service tokens cannot issue tokens");
        }
        if (!impl.owner->is_platform_owner(issuer->principal)) {
            return err_res(403, "forbidden", "service token issuance is owner-only");
        }
        auto body = body_object(req);
        if (!body || !body->contains("principal_id") || !body->contains("scopes")) {
            return err_res(400, "validation_failed", "principal_id and scopes required");
        }
        const auto pid = parse_pid(bj::value_to<std::string>((*body)["principal_id"]));
        if (!pid || impl.identity().snapshot()->principal(*pid) == nullptr) {
            return err_res(404, "not_found", "principal not found");
        }
        if (impl.owner->is_platform_owner(*pid)) {
            return err_res(400, "validation_failed", "service token cannot bind platform owner");
        }
        const auto& arr = (*body)["scopes"];
        if (!arr.is_array() || arr.as_array().empty()) {
            return err_res(400, "validation_failed", "scopes must be a non-empty array");
        }
        std::uint32_t scopes = 0;
        for (const auto& v : arr.as_array()) {
            if (!v.is_string()) return err_res(400, "validation_failed", "scope must be a string");
            const std::string name{v.as_string()};
            const auto bit = api::scope_from_name(name);
            if (!bit.has_value()) {
                return err_res(400, "validation_failed", "unknown scope: " + name);
            }
            scopes |= *bit;
        }
        std::uint64_t ttl_ms = 0;
        if (!parse_token_ttl(*body, impl.cfg().api_token_ttl_ms, ttl_ms)) {
            return err_res(400, "validation_failed", "ttl_ms is invalid");
        }
        const auto now_ms = impl.owner->api_epoch_ms();
        const auto token = "svc-" + UlidFactory{}.next().str();
        api::Credential credential;
        credential.principal = *pid;
        credential.kind = api::TokenKind::Service;
        credential.scopes = scopes;
        credential.created_at_ms = now_ms;
        credential.expires_at_ms = token_expiry_ms(now_ms, ttl_ms);
        const api::CredentialRecord record{api::Auth::digest_of(token), credential};
        auto minted = mint_credential(impl, record.digest, credential);
        if (!minted.has_value()) {
            if (minted.error().code == "auth.credential_capacity") {
                return err_res(429, "auth.credential_capacity",
                               "credential store capacity reached");
            }
            return err_res(500, "auth.credential_persist_failed",
                           "credential store write failed");
        }
        bj::object out = credential_json(record, now_ms);
        out["token"] = token;
        return json_res(200, std::move(out));
    }

    // GET /v1/sessions/{id}/visits/scene —— 访客读公开场景切片。
    // 访客令牌走 X-Visit-Token（不是 Authorization）——两把钥匙不混淆；
    // 该路由**不经 Auth 门槛**，因为访客凭据刻意不在 Auth 表里。
    if (req.method() == http::verb::get && seg.size() == 5 && seg[1] == "sessions" &&
        seg[3] == "visits" && seg[4] == "scene") {
        const std::string_view vt = req["X-Visit-Token"];
        if (vt.empty()) return err_res(401, "unauthorized", "visit token required");
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        const auto g = impl.owner->visit_resolve(api::token_fingerprint(vt), *sid,
                                                 impl.owner->api_now_us() / 1000);
        if (!g.has_value()) {
            return err_res(403, "visit_invalid", "unknown, expired, or cross-session visit token");
        }
        const auto* sess = impl.owner->registry().session(*sid);
        if (sess == nullptr) return err_res(404, "not_found", "session not found");
        const auto slice = visit::public_scene(*sess, g->scene_limit);
        bj::array rows;
        for (const auto& row : slice.rows) {
            rows.emplace_back(bj::object{{"seq", row.seq},
                                         {"actor", id_str(row.actor.bytes())},
                                         {"text", row.text}});
        }
        bj::object out{{"session_id", sid->str()}, {"canon", slice.canon},
                       {"rows", std::move(rows)}, {"digest", slice.digest},
                       {"visitor", g->visitor.str()}};
        return json_res(200, std::move(out));
    }

    // POST /v1/sessions/{id}/visits/return —— 访客回归：提交看到的行 seq → 回归摘要 + 审计。
    if (req.method() == http::verb::post && seg.size() == 5 && seg[1] == "sessions" &&
        seg[3] == "visits" && seg[4] == "return") {
        const std::string_view vt = req["X-Visit-Token"];
        if (vt.empty()) return err_res(401, "unauthorized", "visit token required");
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        const auto g = impl.owner->visit_resolve(api::token_fingerprint(vt), *sid,
                                                 impl.owner->api_now_us() / 1000);
        if (!g.has_value()) return err_res(403, "visit_invalid", "invalid visit token");
        auto body = body_object(req);
        if (!body || !body->contains("seen_seqs")) {
            return err_res(400, "validation_failed", "seen_seqs required");
        }
        if (!(*body)["seen_seqs"].is_array()) {
            return err_res(400, "validation_failed", "seen_seqs must be an array");
        }
        std::vector<uint64_t> seen;
        for (const auto& v : (*body)["seen_seqs"].as_array()) {
            if (!v.is_number()) return err_res(400, "validation_failed", "bad seq");
            seen.push_back(bj::value_to<uint64_t>(v));
        }
        const uint64_t digest = visit::return_digest(*sid, g->visitor, seen);
        // 审计事实由 Server 统一落（失败只告警），随后撤销令牌——回归是一次性动作。
        if (auto r = impl.owner->record_visit_returned(*sid, g->visitor, digest, seen.size()); !r) {
            return err_res(500, "visit_audit_failed", r.error().message);
        }
        (void)impl.owner->visit_revoke(api::token_fingerprint(vt));
        bj::object out{{"session_id", sid->str()}, {"digest", digest},
                       {"rows", seen.size()}, {"revoked", true}};
        return json_res(200, std::move(out));
    }

    // ── 鉴权门槛（以下端点全部需要 Bearer）─────────────────────────
    // 服务令牌的 scope 门槛在这里统一裁决：读方法要 read，其它要 reply。
    // 平台运维动作（迁移/恢复）在各自路由再查 admin——scope 逐层收紧，不互相隐含。
    const auto cred = auth_credential(impl, req);
    if (!cred.has_value()) return err_res(401, "unauthorized", "missing or unknown token");
    const bool read_method = req.method() == http::verb::get ||
                             req.method() == http::verb::head ||
                             req.method() == http::verb::options;
    if (!cred->allows(read_method ? api::kScopeRead : api::kScopeReply)) {
        return err_res(403, "insufficient_scope",
                       read_method ? "scope read required" : "scope reply required");
    }
    const std::optional<domain::PrincipalId> actor = cred->principal;

    // GET /v1/auth/tokens —— 凭据运维读面（仅平台 Owner 人类令牌）。返回摘要与
    // 生命周期状态，永不回显 token 明文；按摘要升序 keyset 分页，记录数由装配容量有界。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "auth" &&
        seg[2] == "tokens") {
        if (cred->is_service() || !impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "credential listing is owner-only");
        }
        std::uint32_t limit = api::default_credential_list_limit;
        const auto limit_q = raw_query_param(query, "limit", 20);
        if (limit_q.present) {
            const auto parsed = limit_q.valid ? parse_u64_text(limit_q.value) : std::nullopt;
            if (!parsed || *parsed == 0 || *parsed > api::max_credential_list_limit) {
                return err_res(400, "validation_failed", "limit must be 1..256");
            }
            limit = static_cast<std::uint32_t>(*parsed);
        }
        enum class CredentialListState { all, active, expired, revoked };
        CredentialListState state_filter = CredentialListState::all;
        const auto state_q = raw_query_param(query, "state", 16);
        if (state_q.present) {
            if (state_q.valid && state_q.value == "all") {
                state_filter = CredentialListState::all;
            } else if (state_q.valid && state_q.value == "active") {
                state_filter = CredentialListState::active;
            } else if (state_q.valid && state_q.value == "expired") {
                state_filter = CredentialListState::expired;
            } else if (state_q.valid && state_q.value == "revoked") {
                state_filter = CredentialListState::revoked;
            } else {
                return err_res(400, "validation_failed",
                               "state must be active|expired|revoked|all");
            }
        }
        std::optional<ContentId> after_digest;
        const auto after_q = raw_query_param(query, "after_digest", 64);
        if (after_q.present) {
            if (!after_q.valid) {
                return err_res(400, "validation_failed",
                               "after_digest must be a 64-hex digest");
            }
            after_digest = parse_token_digest(after_q.value);
            if (!after_digest || after_digest->is_nil()) {
                return err_res(400, "validation_failed",
                               "after_digest must be a 64-hex digest");
            }
        }
        const auto now_ms = impl.owner->api_epoch_ms();
        const auto state_of = [&](const api::Credential& value) {
            if (value.revoked()) return CredentialListState::revoked;
            return value.expired(now_ms) ? CredentialListState::expired
                                         : CredentialListState::active;
        };
        bj::array rows;
        bool truncated = false;
        for (const auto& record : impl.auth().records()) {
            if (state_filter != CredentialListState::all &&
                state_of(record.credential) != state_filter) {
                continue;
            }
            if (after_digest && !(*after_digest < record.digest)) continue;
            if (rows.size() == limit) {
                truncated = true;
                break;
            }
            rows.push_back(credential_json(record, now_ms));
        }
        bj::object out{{"count", static_cast<std::uint64_t>(rows.size())},
                       {"tokens", std::move(rows)},
                       {"truncated", truncated}};
        return json_res(200, std::move(out));
    }

    // POST /v1/auth/tokens/{digest}/revoke —— Owner 按 SHA-256 摘要撤销凭据。
    // 幂等：已撤销时返回原 revoked_at_ms；未知摘要 404。
    if (req.method() == http::verb::post && seg.size() == 5 && seg[1] == "auth" &&
        seg[2] == "tokens" && seg[4] == "revoke") {
        if (cred->is_service() || !impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "credential revocation is owner-only");
        }
        const auto digest = parse_token_digest(seg[3]);
        if (!digest.has_value()) {
            return err_res(400, "validation_failed", "bad token digest");
        }
        const auto now_ms = impl.owner->api_epoch_ms();
        std::uint64_t revoked_at = now_ms;
        bool already = false;
        {
            std::scoped_lock lk(impl.credential_mu_);
            auto records = impl.auth().records();
            bool found = false;
            for (auto& record : records) {
                if (record.digest != *digest) continue;
                found = true;
                if (record.credential.revoked_at_ms.has_value()) {
                    revoked_at = *record.credential.revoked_at_ms;
                    already = true;
                } else {
                    record.credential.revoked_at_ms = now_ms;
                }
                break;
            }
            if (!found) return err_res(404, "auth.token_not_found", "credential not found");
            if (!already && !commit_credentials(impl, std::move(records))) {
                return err_res(500, "auth.credential_persist_failed",
                               "credential store write failed");
            }
        }
        bj::object out{{"digest", digest->str()}, {"revoked_at_ms", revoked_at},
                       {"already_revoked", already}};
        return json_res(200, std::move(out));
    }

    // ── 外部身份绑定管理（仅平台 Owner 人类令牌；不泄露 issuer 密钥）────────
    if (seg.size() >= 4 && seg[1] == "auth" && seg[2] == "external" &&
        seg[3] == "identities") {
        if (cred->is_service() || !impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "external identity management is owner-only");
        }
        // GET /v1/auth/external/identities —— 有界绑定列表（按 issuer/subject 排序，
        // 支持 issuer 精确过滤与 (after_issuer, after_subject) 键集分页）。
        if (req.method() == http::verb::get && seg.size() == 4) {
            std::uint32_t limit = api::default_external_identity_list_limit;
            const auto limit_q = raw_query_param(query, "limit", 20);
            if (limit_q.present) {
                const auto parsed =
                    limit_q.valid ? parse_u64_text(limit_q.value) : std::nullopt;
                if (!parsed || *parsed == 0 || *parsed > api::max_external_identity_list_limit) {
                    return err_res(400, "validation_failed", "limit must be 1..256");
                }
                limit = static_cast<std::uint32_t>(*parsed);
            }
            std::optional<std::string> issuer_filter;
            const auto issuer_q =
                raw_query_param(query, "issuer", api::kMaxExternalIssuerChars);
            if (issuer_q.present) {
                if (!issuer_q.valid || !api::valid_external_issuer(issuer_q.value)) {
                    return err_res(400, "validation_failed", "issuer is invalid");
                }
                issuer_filter = issuer_q.value;
            }
            std::optional<std::pair<std::string, std::string>> after;
            const auto after_issuer_q =
                raw_query_param(query, "after_issuer", api::kMaxExternalIssuerChars);
            const auto after_subject_q =
                raw_query_param(query, "after_subject", api::kMaxExternalSubjectChars);
            if (after_issuer_q.present != after_subject_q.present) {
                return err_res(400, "validation_failed",
                               "after_issuer and after_subject are required together");
            }
            if (after_issuer_q.present) {
                if (!after_issuer_q.valid ||
                    !api::valid_external_issuer(after_issuer_q.value) ||
                    !after_subject_q.valid ||
                    !api::valid_external_subject(after_subject_q.value)) {
                    return err_res(400, "validation_failed", "invalid identity cursor");
                }
                after = std::pair{after_issuer_q.value, after_subject_q.value};
            }
            const auto entries = impl.external_identities().entries();
            bj::array rows;
            bool truncated = false;
            for (const auto& entry : entries) {
                if (issuer_filter && entry.issuer != *issuer_filter) continue;
                if (after) {
                    const bool not_after =
                        entry.issuer < after->first ||
                        (entry.issuer == after->first && entry.subject <= after->second);
                    if (not_after) continue;
                }
                if (rows.size() == limit) {
                    truncated = true;
                    break;
                }
                rows.push_back(external_identity_json(entry));
            }
            bj::object out{{"count", static_cast<std::uint64_t>(rows.size())},
                           {"identities", std::move(rows)},
                           {"truncated", truncated}};
            return json_res(200, std::move(out));
        }
        // POST /v1/auth/external/identities —— 绑定既有主体或自动发放新人类主体。
        if (req.method() == http::verb::post && seg.size() == 4) {
            auto body = body_object(req);
            if (!body || !body->contains("issuer") || !body->contains("subject") ||
                !(*body)["issuer"].is_string() || !(*body)["subject"].is_string()) {
                return err_res(400, "validation_failed",
                               "issuer and subject strings required");
            }
            const std::string issuer{(*body)["issuer"].as_string()};
            const std::string subject{(*body)["subject"].as_string()};
            if (!api::valid_external_issuer(issuer)) {
                return err_res(400, "external_identity.issuer_invalid",
                               "issuer must be 1..256 visible ASCII characters");
            }
            if (!api::valid_external_subject(subject)) {
                return err_res(400, "external_identity.subject_invalid",
                               "subject must be 1..255 visible ASCII characters");
            }
            bool explicit_principal = false;
            domain::PrincipalId pid{};
            if (body->contains("principal_id")) {
                if (!(*body)["principal_id"].is_string()) {
                    return err_res(400, "validation_failed",
                                   "principal_id must be a string");
                }
                const auto parsed =
                    parse_pid(std::string{(*body)["principal_id"].as_string()});
                if (!parsed || parsed->is_nil()) {
                    return err_res(400, "validation_failed", "bad principal id");
                }
                pid = *parsed;
                explicit_principal = true;
            }
            std::scoped_lock lk(impl.external_mu_);
            if (const auto existing =
                    find_external_identity(impl.external_identities(), issuer, subject);
                existing.has_value()) {
                if (explicit_principal && existing->principal != pid) {
                    return err_res(409, "external_identity.conflict",
                                   "external identity is bound to another principal");
                }
                bj::object out = external_identity_json(*existing);
                out["created"] = false;
                out["principal_created"] = false;
                out["state"] = "bound";
                return json_res(200, std::move(out));
            }
            bool principal_created = false;
            if (explicit_principal) {
                const auto* existing_principal = impl.identity().snapshot()->principal(pid);
                if (existing_principal == nullptr) {
                    return err_res(404, "not_found", "principal not found");
                }
                if (existing_principal->kind != domain::PrincipalKind::User) {
                    return err_res(400, "external_identity.principal_invalid",
                                   "bound principal must be a user");
                }
            } else {
                if (impl.external_identities().size() >= api::kMaxExternalIdentities) {
                    return err_res(429, "external_identity.capacity",
                                   "external identity directory is full");
                }
                pid = PrincipalId::from_bytes(UlidFactory{}.next().bytes());
                domain::Principal principal;
                principal.id = pid;
                principal.kind = domain::PrincipalKind::User;
                principal.owner = *actor;
                if (!impl.identity().post(identity::AddPrincipalCmd{principal})) {
                    return err_res(429, "rate_limited", "identity shard busy");
                }
                principal_created = true;
            }
            const auto bound_at = impl.owner->api_epoch_ms();
            auto entries = impl.external_identities().entries();
            if (entries.size() >= api::kMaxExternalIdentities) {
                return err_res(429, "external_identity.capacity",
                               "external identity directory is full");
            }
            entries.push_back(api::ExternalIdentity{issuer, subject, pid, bound_at});
            if (!commit_external_identities(impl, std::move(entries))) {
                return err_res(500, "external_identity.persist_failed",
                               "external identity store write failed");
            }
            bj::object out{{"issuer", issuer},
                           {"subject", subject},
                           {"principal_id", pid.str()},
                           {"bound_at_ms", bound_at},
                           {"created", true},
                           {"principal_created", principal_created},
                           {"state", principal_created ? "provisioning" : "bound"}};
            return json_res(principal_created ? 202 : 200, std::move(out));
        }
        // POST /v1/auth/external/identities/revoke —— 解除绑定（既有令牌按 TTL/撤销）。
        if (req.method() == http::verb::post && seg.size() == 5 && seg[4] == "revoke") {
            auto body = body_object(req);
            if (!body || !body->contains("issuer") || !body->contains("subject") ||
                !(*body)["issuer"].is_string() || !(*body)["subject"].is_string()) {
                return err_res(400, "validation_failed",
                               "issuer and subject strings required");
            }
            const std::string issuer{(*body)["issuer"].as_string()};
            const std::string subject{(*body)["subject"].as_string()};
            if (!api::valid_external_issuer(issuer)) {
                return err_res(400, "external_identity.issuer_invalid",
                               "issuer must be 1..256 visible ASCII characters");
            }
            if (!api::valid_external_subject(subject)) {
                return err_res(400, "external_identity.subject_invalid",
                               "subject must be 1..255 visible ASCII characters");
            }
            std::scoped_lock lk(impl.external_mu_);
            auto entries = impl.external_identities().entries();
            const auto it = std::find_if(entries.begin(), entries.end(),
                                         [&](const api::ExternalIdentity& entry) {
                                             return entry.issuer == issuer &&
                                                    entry.subject == subject;
                                         });
            if (it == entries.end()) {
                return err_res(404, "external_identity.not_found",
                               "external identity is not bound");
            }
            const api::ExternalIdentity removed = *it;
            entries.erase(it);
            if (!commit_external_identities(impl, std::move(entries))) {
                return err_res(500, "external_identity.persist_failed",
                               "external identity store write failed");
            }
            bj::object out{{"issuer", removed.issuer},
                           {"subject", removed.subject},
                           {"principal_id", removed.principal.str()},
                           {"revoked", true}};
            return json_res(200, std::move(out));
        }
        return err_res(404, "not_found", "unknown path");
    }

    // 独立诊断路由保持 Bearer + 平台 Owner + admin scope，不开放匿名管理面。
    if (req.method() == http::verb::get && seg.size() == 2 && seg[1] == "metrics") {
        if (!impl.owner->is_platform_owner(*actor))
            return err_res(403, "forbidden", "metrics are owner-only");
        if (admin_scope_denied(*cred))
            return err_res(403, "insufficient_scope", "scope admin required");
        return text_res(200, "text/plain; version=0.0.4; charset=utf-8",
                        impl.owner->metrics().render_prometheus());
    }
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "health" &&
        (seg[2] == "live" || seg[2] == "ready")) {
        if (!impl.owner->is_platform_owner(*actor))
            return err_res(403, "forbidden", "health status is owner-only");
        if (admin_scope_denied(*cred))
            return err_res(403, "insufficient_scope", "scope admin required");
        if (seg[2] == "live") {
            const bool ok = impl.owner->live();
            return json_res(ok ? 200 : 503,
                            bj::object{{"check", "live"}, {"ok", ok},
                                       {"scope", "local_lifecycle"}});
        }
        const auto readiness = impl.owner->readiness();
        bj::array components;
        for (const auto& component : readiness.components) {
            bj::object entry{{"name", component.name}, {"ok", component.ok}};
            if (!component.ok && !component.reason.empty()) entry["reason"] = component.reason;
            components.push_back(std::move(entry));
        }
        bj::object out{{"check", "ready"}, {"ok", readiness.ready},
                       {"scope", "local_lifecycle_and_write_lease"},
                       {"components", std::move(components)}};
        if (!readiness.write_block_reason.empty()) {
            out["write_block_reason"] = readiness.write_block_reason;
        }
        return json_res(readiness.ready ? 200 : 503, std::move(out));
    }

    // GET /v1/me
    if (req.method() == http::verb::get && seg.size() == 2 && seg[1] == "me") {
        const bool known = impl.identity().snapshot()->principal(*actor) != nullptr;
        bj::object out{{"principal_id", actor->str()}, {"identity_known", known}};
        return json_res(200, std::move(out));
    }

    // GET /v1/me/sessions —— 当前主体可见的会话（docs/02 §路由表承诺）。
    // 可见 = 拥有该会话，或是其成员；身份快照是只读投影，零副作用。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "me" &&
        seg[2] == "sessions") {
        const auto snap = impl.identity().snapshot();
        bj::array arr;
        for (const auto& [sid_key, acc] : snap->sessions) {
            (void)sid_key;
            const bool owner = acc.owner == *actor;
            const bool member = acc.member(*actor) != nullptr;
            if (!owner && !member) continue;
            bj::object so;
            so["session_id"] = acc.id.str();
            so["owner"] = acc.owner.str();
            so["relation"] = owner ? std::string{"owner"} : std::string{"member"};
            so["members"] = static_cast<uint64_t>(acc.members.size());
            arr.push_back(std::move(so));
        }
        bj::object out;
        out["principal_id"] = actor->str();
        out["count"] = static_cast<uint64_t>(arr.size());
        out["sessions"] = std::move(arr);
        return json_res(200, std::move(out));
    }

    // GET /v1/tools —— 模型可见的工具声明（P15/P17 运维读面）。
    // 工具面启用状态由读面暴露；装配错了
    // （声明为空、目录不完整）外部看不出来。这里把"模型能拿到什么"直接暴露。
    if (req.method() == http::verb::get && seg.size() == 2 && seg[1] == "tools") {
        bj::object out;
        out["ready"] = impl.owner->tool_host().tools_ready();
        bj::array arr;
        for (const auto& d : impl.owner->tool_host().decls()) {
            arr.push_back(bj::object{{"name", d.name},
                                     {"version", d.version},
                                     {"pure_readonly", d.pure_readonly},
                                     {"isolation", d.isolation == tool::Isolation::InProcess
                                                       ? "in_process"
                                                       : "external"}});
        }
        out["tools"] = std::move(arr);
        return json_res(200, std::move(out));
    }

    // GET /v1/skills —— 模型可见技能清单（P17 目录快照的 model_view）。
    // 只列模型面：user_invocable / layer 属用户面，混进来会让运维误判模型视野。
    if (req.method() == http::verb::get && seg.size() == 2 && seg[1] == "skills") {
        const auto& snap = impl.owner->skill_catalog().cached();
        bj::object out;
        out["complete"] = snap.complete;
        bj::array arr;
        for (const auto& k : skill::Catalog::model_view(snap)) {
            arr.push_back(bj::object{{"name", k.name},
                                     {"description", k.description},
                                     {"when_to_use", k.when_to_use}});
        }
        out["skills"] = std::move(arr);
        return json_res(200, std::move(out));
    }

    // GET /v1/config —— 当前运行时快照（运维先看清再改）。
    if (req.method() == http::verb::get && seg.size() == 2 && seg[1] == "config") {
        auto out = impl.config_json(impl.owner->config_snapshot());
        // 回执窗口属于装配期契约。
        out["receipts"] = bj::object{{"ttl_ms", impl.cfg().receipt_ttl_ms},
                                      {"max_entries", impl.cfg().max_receipt_entries},
                                      {"max_per_session", impl.cfg().max_receipts_per_session},
                                      {"max_tombstones", impl.cfg().max_tombstones}};
        return json_res(200, std::move(out));
    }

    // GET /v1/config/history —— 配置热调历史（运维读面）：谁在何时改了哪些键。
    // 只读 RCU 历史；运行时真相来自 config_state_，裁剪历史不影响行为。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "config" &&
        seg[2] == "history") {
        const auto hist = impl.config_history_.load(std::memory_order_acquire);
        bj::array arr;
        for (const auto& c : hist->entries) {
            bj::array keys;
            for (const auto& k : c.keys) keys.push_back(bj::string_view{k});
            bj::object e;
            e["revision"] = c.revision;
            e["at_ms"] = c.at_ms;
            e["actor"] = c.actor.str();
            e["scope"] = c.scope;
            e["keys"] = std::move(keys);
            arr.push_back(std::move(e));
        }
        bj::object out;
        out["count"] = static_cast<uint64_t>(arr.size());
        out["entries"] = std::move(arr);
        return json_res(200, std::move(out));
    }

    // GET /v1/tier/status —— 归档读面（平台 Owner）：每流（会话/进程）的
    // durable 游标、已入档游标与 lag，外加 sink 行数。运维据此判断"归档追平没有"，
    // 而不是假定 202/启动成功就等于归档在跑。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "tier" &&
        seg[2] == "status") {
        if (!impl.owner->is_platform_owner(*actor))
            return err_res(403, "forbidden", "tier status is owner-only");
        // 共享日志形态在 create 阶段已拒绝 tier；读面同样不能返回"看似可查"的 200。
        if (impl.cfg().shared_session_journal || impl.cfg().grouped_session_segments) {
            return err_res(412, "shared_session_route_disabled",
                           "tier status is unavailable with the session journal");
        }
        bj::object out;
        out["enabled"] = impl.owner->tier_enabled();
        out["rows"] = impl.owner->tier_rows();
        out["last_error"] = impl.owner->tier_last_error();
        if (impl.owner->tier_enabled()) out["sink"] = impl.owner->tier_path().string();
        bj::array streams;
        for (const auto& st : impl.owner->tier_status()) {
            bj::object e;
            e["stream"] = st.stream;
            e["lag"] = st.lag;
            if (st.committed.has_value()) e["committed"] = *st.committed;
            if (st.mirrored.has_value()) e["mirrored"] = *st.mirrored;
            streams.push_back(std::move(e));
        }
        out["streams"] = std::move(streams);
        return json_res(200, std::move(out));
    }

    // GET /v1/replica/status —— 复制读面（平台 Owner）：发送侧每流的源/备份游标与
    // lag，收包侧"我收到了哪些流、各自持久到哪"。运维据此判断"副本跟上没有"，
    // 而不是假定"配了 peer 就等于在复制"（配置存在 ≠ 行为发生）。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "replica" &&
        seg[2] == "status") {
        if (!impl.owner->is_platform_owner(*actor))
            return err_res(403, "forbidden", "replica status is owner-only");
        // 共享日志形态在 create 阶段已拒绝 replica；读面同样显式 412。
        if (impl.cfg().shared_session_journal || impl.cfg().grouped_session_segments) {
            return err_res(412, "shared_session_route_disabled",
                           "replica status is unavailable with the session journal");
        }
        bj::object out;
        out["ship_enabled"] = impl.owner->replica_ship_enabled();
        out["receive_enabled"] = impl.owner->replica_receive_enabled();
        out["epoch"] = impl.cfg().replica_epoch;
        out["fenced"] = impl.owner->replica_fenced();
        // 租约读面：remaining=0 且 blocked 非空 = 本节点已停止接受写。
        // 只报"能否写"不够——运维要知道还要等多久才会自己恢复。
        out["writes_blocked"] = impl.owner->replica_writes_blocked();
        out["block_reason"] = std::string{impl.owner->replica_write_block_reason()};
        out["lease_remaining_ms"] = impl.owner->replica_lease_remaining_ms();
        // quorum 门槛（0 = 单 peer 形态）：运维要能看出"现在几次成功才算数"。
        out["quorum_need"] = static_cast<uint64_t>(impl.owner->replica_quorum_need());
        if (impl.owner->replica_ship_enabled()) {
            out["peer"] = impl.owner->replica_peer();
            out["last_error"] = impl.owner->replica_last_error();
        }
        if (impl.owner->replica_receive_enabled()) {
            out["listen_port"] = static_cast<uint64_t>(impl.owner->replica_port());
            out["root"] = impl.owner->replica_root().string();
            bj::array got;
            for (const auto& [key, cur] : impl.owner->replica_received()) {
                bj::object e;
                e["stream"] = key;
                if (cur.has_value()) e["durable"] = *cur;
                got.push_back(std::move(e));
            }
            out["received"] = std::move(got);
        }
        bj::array streams;
        for (const auto& st : impl.owner->replica_status()) {
            bj::object e;
            e["stream"] = st.stream;
            e["lag"] = st.lag;
            if (st.source.has_value()) e["source"] = *st.source;
            if (st.mirrored.has_value()) e["mirrored"] = *st.mirrored;
            streams.push_back(std::move(e));
        }
        out["streams"] = std::move(streams);
        return json_res(200, std::move(out));
    }

    // GET /v1/receipts/status —— 持久回执窗口读面（平台 Owner）。
    // 回答三个运维问题：窗口现在多大、已回收多少、多少重放被判过期。
    // 没有这张表，429 receipt_capacity 与 409 idempotent-expired 只能靠翻日志。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "receipts" &&
        seg[2] == "status") {
        if (!impl.owner->is_platform_owner(*actor))
            return err_res(403, "forbidden", "receipt status is owner-only");
        const auto st = impl.owner->receipt_stats();
        bj::object out{{"enabled", impl.cfg().durable_message_receipts},
                       {"ttl_ms", st.ttl_ms},
                       {"committed", static_cast<uint64_t>(st.committed)},
                       {"pending", static_cast<uint64_t>(st.pending)},
                       {"tombstones", static_cast<uint64_t>(st.tombstones)},
                       {"evicted", st.evicted},
                       {"tombstones_dropped", st.tombstones_dropped},
                       {"expired_hits", st.expired_hits},
                       {"max_entries", static_cast<uint64_t>(st.max_entries)},
                       {"max_per_session", static_cast<uint64_t>(st.max_per_session)},
                       {"max_tombstones", static_cast<uint64_t>(st.max_tombstones)}};
        return json_res(200, std::move(out));
    }

    // GET /v1/shared-journal/status —— 共享 WAL 容量读面（平台 Owner）：活动段、
    // 段数、总字节与单段/单组/段数上限。运维据此判断"还有多少余量、是否该扩容/
    // 归档"，而不是等 commit 返回 logdb:limit 才发现写满；未启用时 enabled=false。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "shared-journal" &&
        seg[2] == "status") {
        if (!impl.owner->is_platform_owner(*actor))
            return err_res(403, "forbidden", "shared journal status is owner-only");
        bj::object out;
        const bool shared = impl.cfg().shared_session_journal;
        const bool grouped = impl.cfg().grouped_session_segments;
        out["enabled"] = shared || grouped;
        out["mode"] = shared ? "shared" : grouped ? "grouped" : "segment";
        const auto st = impl.shared_journal_status();
        if (st) {
            out["journal"] = (impl.cfg().store_root / "session.wal").string();
            out["active_segment"] = static_cast<uint64_t>(st->active_segment);
            out["segments"] = static_cast<uint64_t>(st->segment_count);
            out["live_segments"] = static_cast<uint64_t>(st->live_segments);
            out["archived_segments"] = static_cast<uint64_t>(st->archived_segments);
            out["total_bytes"] = st->total_bytes;
            out["live_bytes"] = st->live_bytes;
            out["archived_bytes"] = st->archived_bytes;
            out["max_file_bytes"] = st->max_file_bytes;
            out["max_group_bytes"] = static_cast<uint64_t>(st->max_group_bytes);
            out["max_segments"] = static_cast<uint64_t>(st->max_segments);
            out["retain_live_segments"] = static_cast<uint64_t>(st->retain_live_segments);
            out["capacity_bytes"] = st->capacity_bytes;
            if (!st->archive_root.empty()) out["archive_root"] = st->archive_root.string();
        } else if (grouped) {
            // Per-shard capacity, not an aggregate guess: each journal rolls and
            // rejects independently. Total capacity = session_loops × capacity.
            bj::array journals;
            const auto statuses = impl.grouped_journal_status();
            for (std::size_t i = 0; i < statuses.size(); ++i) {
                const auto& row = statuses[i].status;
                bj::object e;
                e["journal"] = statuses[i].path;
                e["shard_index"] = static_cast<uint64_t>(i);
                e["active_segment"] = static_cast<uint64_t>(row.active_segment);
                e["segments"] = static_cast<uint64_t>(row.segment_count);
                e["live_segments"] = static_cast<uint64_t>(row.live_segments);
                e["total_bytes"] = row.total_bytes;
                e["live_bytes"] = row.live_bytes;
                e["max_file_bytes"] = row.max_file_bytes;
                e["max_group_bytes"] = static_cast<uint64_t>(row.max_group_bytes);
                e["max_segments"] = static_cast<uint64_t>(row.max_segments);
                e["capacity_bytes"] = row.capacity_bytes;
                e["sync_attempts"] = statuses[i].sync_attempts;
                journals.push_back(std::move(e));
            }
            out["journals"] = std::move(journals);
            out["topology"] = static_cast<uint64_t>(impl.cfg().session_loops);
        }
        if (st || grouped) {
            // 常驻/激活读面：100k 场的运维需要看到“多少 runtime 在内存、多少
            // 命令在等恢复、多少会话可被激活”，而不是只看 journal 字节数。
            if (auto* h = impl.host()) {
                out["resident_sessions"] = static_cast<uint64_t>(h->resident_sessions());
                out["activation_backlog"] = static_cast<uint64_t>(h->activation_backlog());
                out["resident_limit_per_shard"] =
                    static_cast<uint64_t>(impl.cfg().max_resident_sessions);
                out["shards"] = static_cast<uint64_t>(h->shard_count());
            }
            if (impl.cfg().durable_message_receipts) {
                const std::scoped_lock lock(impl.cmd_mu_);
                out["activatable_sessions"] =
                    static_cast<uint64_t>(impl.evicted_strict_pos_.size());
            }
        }
        return json_res(200, std::move(out));
    }

    // GET /v1/auth/audit —— 独立审计读面（平台 Owner）：每次 HTTP 请求一条，
    // 方法/路径/status/裁决/令牌指纹/主体。与 process/events（进程级事实）不同，
    // 这里只记 API 访问面，且**不记凭据原文**（query 也剥掉，避免回调 URL 泄密）。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "auth" &&
        seg[2] == "audit") {
        if (!impl.owner->is_platform_owner(*actor))
            return err_res(403, "forbidden", "api audit is owner-only");
        if (admin_scope_denied(*cred))
            return err_res(403, "insufficient_scope", "scope admin required");
        api::ApiAuditQuery audit_query;
        const auto limit_q = raw_query_param(query, "limit", 20);
        if (limit_q.present) {
            const auto parsed = limit_q.valid ? parse_u64_text(limit_q.value) : std::nullopt;
            if (!parsed || *parsed == 0 || *parsed > api::max_api_audit_page_limit) {
                return err_res(400, "validation_failed", "limit must be 1..512");
            }
            audit_query.limit = static_cast<std::size_t>(*parsed);
        }
        const auto before_q = raw_query_param(query, "before_seq", 20);
        if (before_q.present) {
            const auto parsed =
                before_q.valid ? parse_u64_text(before_q.value) : std::nullopt;
            if (!parsed || *parsed == 0) {
                return err_res(400, "validation_failed",
                               "before_seq must be a positive integer");
            }
            audit_query.before_seq = *parsed;
        }
        const auto decision_q = raw_query_param(query, "decision", 32);
        if (decision_q.present) {
            if (!decision_q.valid || !api::valid_audit_decision_name(decision_q.value)) {
                return err_res(400, "validation_failed",
                               "decision must be admit|rate_limited|table_full|anonymous|unknown_token");
            }
            audit_query.decision = decision_q.value;
        }
        const auto status_q = raw_query_param(query, "status", 3);
        if (status_q.present) {
            const auto parsed = status_q.valid ? parse_u64_text(status_q.value) : std::nullopt;
            if (!parsed || *parsed < 100 || *parsed > 599) {
                return err_res(400, "validation_failed", "status must be 100..599");
            }
            audit_query.status = static_cast<unsigned>(*parsed);
        }
        const auto page = impl.api_audit().query(audit_query);
        bj::object out;
        out["recorded"] = impl.api_audit().recorded();
        out["capacity"] = static_cast<uint64_t>(impl.api_audit().capacity());
        const auto& rc = impl.rate_limiter().config();
        out["rate_per_s"] = rc.rate_per_s;
        out["burst"] = rc.burst;
        out["admitted"] = impl.rate_limiter().admitted();
        out["limited"] = impl.rate_limiter().limited();
        out["table_full"] = impl.rate_limiter().table_full();
        bj::array rows;
        for (const auto& e : page.entries) {
            bj::object row;
            row["seq"] = e->seq;
            row["at_ms"] = e->at_ms;
            row["token_fp"] = e->token_fp == 0 ? std::string{} : [&] {
                char buf[17];
                std::snprintf(buf, sizeof(buf), "%016llx",
                              static_cast<unsigned long long>(e->token_fp));
                return std::string{buf};
            }();
            if (e->principal != 0) row["principal"] = e->principal;
            row["method"] = e->method;
            row["path"] = e->path;
            row["decision"] = e->decision;
            row["status"] = static_cast<uint64_t>(e->status);
            rows.push_back(std::move(row));
        }
        out["entries"] = std::move(rows);
        out["truncated"] = page.truncated;
        return json_res(200, std::move(out));
    }

    // GET /v1/rpc/status —— 传输观测（平台 Owner）：calls/failures 是传输层计数，
    // connections_created / reuses 则把"连接复用"变成可证伪事实（否则只有成功数，
    // 分不清是一次连接多次往返还是每次新建）。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "rpc" &&
        seg[2] == "status") {
        if (!impl.owner->is_platform_owner(*actor))
            return err_res(403, "forbidden", "rpc status is owner-only");
        bj::object out;
        const auto st = impl.owner->rpc_stats();
        out["enabled"] = st.has_value();
        out["pool_size"] = static_cast<uint64_t>(impl.owner->rpc_pool_size());
        if (st.has_value()) {
            out["calls"] = st->calls;
            out["failures"] = st->failures;
            out["connections_created"] = st->connections_created;
            out["reuses"] = st->reuses;
            out["pool_busy"] = st->pool_busy;
            out["stale_drops"] = st->stale_drops;
        }
        return json_res(200, std::move(out));
    }

    // POST /v1/replica/sync —— 手动追平一轮（运维）：与复制线**同一条 pass**，
    // 不另写一套"同步逻辑"（两套实现必然漂移，且只有一套会被测到）。
    if (req.method() == http::verb::post && seg.size() == 3 && seg[1] == "replica" &&
        seg[2] == "sync") {
        if (!impl.owner->is_platform_owner(*actor))
            return err_res(403, "forbidden", "replica sync is owner-only");
        if (admin_scope_denied(*cred)) {
            return err_res(403, "insufficient_scope", "scope admin required");
        }
        // 共享日志形态在 create 阶段已拒绝 replica 配置；这里不能再以
        // 200 {"sent":0} 假装"追平了一轮"——不支持的能力必须显式 412。
        if (impl.cfg().shared_session_journal || impl.cfg().grouped_session_segments) {
            return err_res(412, "shared_session_route_disabled",
                           "replica sync is unavailable with the session journal");
        }
        const auto sent = impl.owner->run_replica_once();
        bj::object out;
        out["sent"] = static_cast<uint64_t>(sent);
        return json_res(200, std::move(out));
    }

    // GET /v1/process/events —— 进程流审计读面（平台 Owner）。
    // 与 config/history 的区别：后者是内存有界读面，这里是跨重启持久的
    // append-only 事实流（哈希链校验由 store 保证），可审计"谁改了配置的哪些键"。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "process" &&
        seg[2] == "events") {
        if (!impl.owner->is_platform_owner(*actor))
            return err_res(403, "forbidden", "process audit is owner-only");
        if (impl.process_stream_ == nullptr)
            return err_res(500, "process_unavailable", "process stream not open");
        const uint64_t since = query_num(query, "since", 0);
        std::size_t limit = static_cast<std::size_t>(query_num(query, "limit", 100));
        limit = limit == 0 ? 100 : std::min<std::size_t>(limit, 1000);
        auto events = impl.process_stream_->replay(since, limit);
        if (!events) return err_res(500, "replay_failed", events.error().message);
        bj::array arr;
        for (const auto& e : *events) {
            bj::object o;
            o["seq"] = e.seq;
            o["type"] = e.type;
            o["actor"] = e.actor.str();
            o["hash"] = e.hash.str();
            if (e.type == process::kConfigPatched) {
                if (auto v = process::decode_config_patched(e.payload_bin); v.has_value()) {
                    bj::array keys;
                    for (const auto& k : v->keys) keys.push_back(bj::string_view{k});
                    o["revision"] = v->revision;
                    o["scope"] = v->scope;
                    o["keys"] = std::move(keys);
                } else {
                    o["payload_corrupt"] = true;   // 校验失败如实标出，不猜
                }
            } else if (e.type == process::kEnvelopeApplied) {
                if (auto v = process::decode_envelope_applied(e.payload_bin); v.has_value()) {
                    bj::array keys;
                    for (const auto& k : v->keys) keys.push_back(bj::string_view{k});
                    o["revision"] = v->revision;
                    // digest 用十六进制：运维比对"两次承诺是否同一份"时按字符串比
                    std::array<char, 17> hex{};
                    std::snprintf(hex.data(), hex.size(), "%016llx",
                                  static_cast<unsigned long long>(v->digest));
                    o["digest"] = std::string{hex.data()};
                    o["keys"] = std::move(keys);
                } else {
                    o["payload_corrupt"] = true;
                }
            }
            arr.push_back(std::move(o));
        }
        const auto committed = impl.process_stream_->committed_seq();
        bj::object out;
        out["count"] = static_cast<uint64_t>(arr.size());
        out["committed_seq"] = committed;
        // truncated：还有更晚的事件没读进来（客户端应带 since=count+since 续读）。
        // 用 committed 判定而非"count==limit"：恰好读满但已到流尾不算 truncated。
        out["truncated"] = committed >= since + static_cast<uint64_t>(arr.size());
        out["events"] = std::move(arr);
        return json_res(200, std::move(out));
    }

    // GET /v1/configs/envelope —— 实际生效的平台包络（docs/02 §路由表承诺）。
    // 暴露出来让运营能核对"承诺边界"与"实际钳制"同源（同一份 envelope）。
    // revision / applied_revision 是下发判据：== 才表示**全部分片**都已按新边界
    // 重钳制；< 表示广播还在路上（读面如实给出，不假装同步生效）。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "configs" &&
        seg[2] == "envelope") {
        const config::Envelope env = impl.owner->envelope();
        bj::object out;
        out["tau_floor"] = static_cast<double>(env.tau_floor);
        out["k_max"] = static_cast<uint64_t>(env.k_max);
        out["cooldown_max"] = static_cast<uint64_t>(env.cooldown_max);
        out["sat_gain_max"] = static_cast<double>(env.sat_gain_max);
        out["recall_max"] = static_cast<uint64_t>(env.recall_max);
        out["budget_floor_identity"] = static_cast<double>(env.budget_floor_identity);
        out["budget_floor_output"] = static_cast<double>(env.budget_floor_output);
        out["budget_slot_max"] = static_cast<double>(env.budget_slot_max);
        const uint64_t rev = impl.owner->envelope_revision();
        const uint64_t applied = impl.owner->envelope_applied_revision();
        out["revision"] = rev;
        out["applied_revision"] = applied;
        out["applied"] = applied >= rev;   // 0/0（启动期初值）也算已生效
        out["shard_count"] = static_cast<uint64_t>(
            impl.host() != nullptr ? impl.host()->shard_count() : 0);
        return json_res(200, std::move(out));
    }

    // PUT /v1/configs/envelope —— 运行期下发平台包络（平台 Owner）。
    //
    // 语义是**部分字段补丁**：只出现的那几个字段生效，其余保持当前——与
    // PATCH /v1/config 一致（运维改一个旋钮不必回传整份配置，避免"漏传被当 0"）。
    // 未知字段一律 400，不静默忽略（拼错的键必须当场暴露）。
    //
    // 202 = 已发表 + 广播已排入，**不是**全量生效；完成判据是 GET 读面的
    // applied == true。这样做是因为广播要逐分片进 loop，不能占住 API 线程同步等。
    if (req.method() == http::verb::put && seg.size() == 3 && seg[1] == "configs" &&
        seg[2] == "envelope") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "envelope rollout is owner-only");
        }
        auto body = body_object(req);
        if (!body) return err_res(400, "validation_failed", "json body required");
        // 以当前生效值作基底：补丁只覆盖出现的字段，其余保持不变。
        config::Envelope env = impl.owner->envelope();
        std::vector<std::string> keys;
        for (const auto& [k, v] : *body) {
            const std::string key{k};
            if (key == "tau_floor") {
                if (!v.is_number()) return err_res(400, "validation_failed", "bad tau_floor");
                env.tau_floor = static_cast<float>(v.to_number<double>());
            } else if (key == "k_max") {
                if (!v.is_number()) return err_res(400, "validation_failed", "bad k_max");
                const double n = v.to_number<double>();
                if (n < 0.0 || n > 4096.0 || n != static_cast<double>(static_cast<uint64_t>(n)))
                    return err_res(400, "validation_failed", "bad k_max");
                env.k_max = static_cast<uint32_t>(n);
            } else if (key == "cooldown_max") {
                if (!v.is_number()) return err_res(400, "validation_failed", "bad cooldown_max");
                const double n = v.to_number<double>();
                if (n < 0.0 || n > 1e6 || n != static_cast<double>(static_cast<uint64_t>(n)))
                    return err_res(400, "validation_failed", "bad cooldown_max");
                env.cooldown_max = static_cast<uint32_t>(n);
            } else if (key == "sat_gain_max") {
                if (!v.is_number()) return err_res(400, "validation_failed", "bad sat_gain_max");
                env.sat_gain_max = static_cast<float>(v.to_number<double>());
            } else if (key == "recall_max") {
                if (!v.is_number()) return err_res(400, "validation_failed", "bad recall_max");
                const double n = v.to_number<double>();
                if (n < 0.0 || n > 4096.0 || n != static_cast<double>(static_cast<uint64_t>(n)))
                    return err_res(400, "validation_failed", "bad recall_max");
                env.recall_max = static_cast<std::size_t>(n);
            } else if (key == "budget_floor_identity") {
                if (!v.is_number()) return err_res(400, "validation_failed", "bad floor_identity");
                env.budget_floor_identity = static_cast<float>(v.to_number<double>());
            } else if (key == "budget_floor_output") {
                if (!v.is_number()) return err_res(400, "validation_failed", "bad floor_output");
                env.budget_floor_output = static_cast<float>(v.to_number<double>());
            } else if (key == "budget_slot_max") {
                if (!v.is_number()) return err_res(400, "validation_failed", "bad slot_max");
                env.budget_slot_max = static_cast<float>(v.to_number<double>());
            } else {
                return err_res(400, "validation_failed", "unknown envelope key: " + key);
            }
            keys.push_back(key);
        }
        if (keys.empty()) return err_res(400, "validation_failed", "empty patch");

        auto pub = impl.owner->publish_envelope(env);
        if (!pub.has_value())
            return err_res(400, "validation_failed", pub.error().message);
        const uint64_t revision = *pub;

        // 广播到各分片：先换分片包络（此后创建/恢复的会话即用新边界），再让
        // 每个已有会话按新边界重钳制。完成时记账 applied_revision。
        auto* host = impl.host();
        if (host != nullptr) {
            if (!host->apply_envelope(env, [owner = impl.owner, revision] {
                    owner->note_envelope_applied(revision);
                })) {
                // 未装配 Host：没有会话需要重钳制，直接视为已生效（读面不撒谎）。
                impl.owner->note_envelope_applied(revision);
            }
        } else {
            impl.owner->note_envelope_applied(revision);
        }

        // 审计事实：谁在何时把承诺边界改成了什么（记字段名 + 内容指纹，不记值）。
        if (impl.process_stream_ != nullptr) {
            const std::string text = config::envelope_text(env);
            const auto digest_id = sha256(std::span<const std::byte>{
                reinterpret_cast<const std::byte*>(text.data()), text.size()});
            uint64_t digest = 0;
            for (std::size_t i = 0; i < 8; ++i) {
                digest = (digest << 8) | static_cast<uint64_t>(digest_id.bytes[i]);
            }
            if (auto r = impl.process_stream_->append_envelope_applied(
                    process::EnvelopeApplied{revision, *actor, digest, keys});
                !r) {
                OLY_LOG_WARN(api, "envelope fact append failed rev={} code={} what={}", revision,
                             r.error().code, r.error().message);
            }
        }

        bj::array key_arr;
        for (const auto& k : keys) key_arr.push_back(bj::string{k});
        bj::object out;
        out["revision"] = revision;
        out["applied"] = false;   // 广播已排入，尚未全量生效（读面轮询 applied）
        out["keys"] = std::move(key_arr);
        out["note"] = "poll GET /v1/configs/envelope until applied == true";
        return json_res(202, std::move(out));
    }

    // GET /v1/quota —— 配额水位读面（C1）。
    // 为什么需要：配额能拦住请求，但拦了之后外部看不到"还剩多少、何时恢复、
    // 为什么被拦"，运营只能靠猜。levels() 只读快照（不消费、不写），故本端点
    // 可以随时被轮询而不会改变配额状态。
    if (req.method() == http::verb::get && seg.size() == 2 && seg[1] == "quota") {
        bj::object out;
        auto* ledger = impl.owner->quota_ledger();
        out["enabled"] = ledger != nullptr;
        if (ledger == nullptr) {
            out["degraded_reason"] = "quota:not-configured";
            return json_res(200, std::move(out));
        }
        // principal / world 缺省 = 该维度不查询（键 0 = 维度旁路，与 Ledger 键语义一致）。
        // 世界维必须显式给键：配额册里世界键由网关从请求的 world_ref 取，
        // 这里若硬编码 0，配置了世界预算的部署会读到"available=cap 满额"——
        // 那是撒谎（实际是"没有查询这个键"）。enabled 字段把两者分开。
        domain::PrincipalId who{};
        if (const auto pos = query.find("principal="); pos != std::string_view::npos) {
            const auto end = query.find('&', pos);
            const auto raw = query.substr(pos + 10, end == std::string_view::npos
                                                       ? std::string_view::npos
                                                       : end - pos - 10);
            if (const auto p = parse_pid(raw); p.has_value()) who = *p;
        }
        domain::PrincipalId world{};
        if (const auto pos = query.find("world="); pos != std::string_view::npos) {
            const auto end = query.find('&', pos);
            const auto raw = query.substr(pos + 6, end == std::string_view::npos
                                                      ? std::string_view::npos
                                                      : end - pos - 6);
            if (const auto p = parse_pid(raw); p.has_value()) world = *p;
        }
        const auto lv = ledger->levels(impl.owner->quota_now_ms(),
                                       who.is_nil() ? 0 : domain::ulid_key(who),
                                       world.is_nil() ? 0 : domain::ulid_key(world));
        out["principal"] = who.is_nil() ? std::string{} : who.str();
        out["burst"] = bj::object{{"available", lv.burst_available},
                                  {"capacity", lv.burst_capacity},
                                  {"limited", lv.burst_limited}};
        out["volume"] = bj::object{{"available", lv.volume_available},
                                   {"capacity", lv.volume_capacity},
                                   {"limited", lv.volume_limited}};
        out["world"] = bj::object{{"enabled", !world.is_nil()},
                                  {"available", lv.world_available},
                                  {"capacity", lv.world_capacity},
                                  {"limited", lv.world_limited}};
        out["pressure"] = lv.pressure;
        out["reset_ms"] = lv.reset_ms;
        out["degraded_reason"] = std::string(lv.degraded_reason());
        return json_res(200, std::move(out));
    }

    // GET /v1/quotas/me —— 当前主体的配额水位（docs/02 §路由表承诺）。
    // 与 GET /v1/quota?principal= 同源：固定为 token 主体，不消费、不写入。
    // 世界维缺省不查（键 0 = 旁路），如需查世界维用 GET /v1/quota?world=。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "quotas" &&
        seg[2] == "me") {
        auto* ledger = impl.owner->quota_ledger();
        if (ledger == nullptr) {
            bj::object degraded;
            degraded["enabled"] = false;
            degraded["degraded_reason"] = "quota:not-configured";
            return json_res(200, std::move(degraded));
        }
        const auto lv = ledger->levels(impl.owner->quota_now_ms(), domain::ulid_key(*actor), 0);
        bj::object out;
        out["enabled"] = true;
        out["principal"] = actor->str();
        out["burst"] = bj::object{{"available", lv.burst_available},
                                  {"capacity", lv.burst_capacity},
                                  {"limited", lv.burst_limited}};
        out["volume"] = bj::object{{"available", lv.volume_available},
                                   {"capacity", lv.volume_capacity},
                                   {"limited", lv.volume_limited}};
        out["pressure"] = lv.pressure;
        out["reset_ms"] = lv.reset_ms;
        out["degraded_reason"] = std::string(lv.degraded_reason());
        return json_res(200, std::move(out));
    }

    // ── M3 商业：订阅档位 ↔ quota.granted 计费树 ──
    // 事实先落进程流、后换手账册（billing::Service 持写锁完成两段式），
    // 所以这里不自己 append 审计——重复落两条会让启动重放 revision 断档。
    const auto billing_sink = [ps = impl.owner->impl_->process_stream_.get()](
                                  const billing::SubscriptionFact& f) -> Result<void> {
        auto r = ps->append_subscription_changed(f);
        if (!r) return unexpected(r.error());
        return {};
    };
    const auto seat_json = [](const billing::SeatView& v) {
        const uint64_t left = v.quota.limit > v.quota.consumed
                                  ? v.quota.limit - v.quota.consumed
                                  : 0;
        const uint64_t avail = left > v.quota.reserved ? left - v.quota.reserved : 0;
        bj::object q{{"limit", v.quota.limit},
                     {"consumed", v.quota.consumed},
                     {"reserved", v.quota.reserved},
                     {"available", avail}};
        return bj::object{{"payer", v.payer.str()},
                          {"member", v.member.str()},
                          {"tier_id", v.tier_id},
                          {"principal_key", v.key},
                          {"quota", std::move(q)}};
    };

    // GET /v1/billing/status —— 整册水位（owner + admin）。
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "billing" &&
        seg[2] == "status") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "billing status is owner-only");
        }
        if (admin_scope_denied(*cred)) {
            return err_res(403, "insufficient_scope", "scope admin required");
        }
        const auto st = impl.owner->billing_service()->status();
        return json_res(200, bj::object{{"revision", st.revision},
                                        {"digest", st.digest},
                                        {"seats", st.seats},
                                        {"payers", st.payers},
                                        {"capacity", st.capacity},
                                        {"granted", st.granted},
                                        {"reserved", st.reserved},
                                        {"consumed", st.consumed}});
    }

    // GET /v1/billing/quotas/me —— 自己的订阅授予水位（无订阅 = bypass）。
    if (req.method() == http::verb::get && seg.size() == 4 && seg[1] == "billing" &&
        seg[2] == "quotas" && seg[3] == "me") {
        const auto v = impl.owner->billing_service()->seat(*actor);
        if (!v.has_value()) {
            return json_res(200, bj::object{{"bypass", true},
                                            {"principal", actor->str()},
                                            {"degraded_reason", "billing:no-subscription"}});
        }
        const auto q = seat_json(*v);
        return json_res(200, bj::object{{"bypass", false},
                                        {"principal", actor->str()},
                                        {"tier_id", q.at("tier_id")},
                                        {"quota", q.at("quota")}});
    }

    // POST /v1/billing/subscriptions —— 平台 Owner 给席位授予订阅档位。
    if (req.method() == http::verb::post && seg.size() == 3 && seg[1] == "billing" &&
        seg[2] == "subscriptions") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "subscription grant is owner-only");
        }
        if (admin_scope_denied(*cred)) {
            return err_res(403, "insufficient_scope", "scope admin required");
        }
        auto body = body_object(req);
        if (!body || !body->contains("payer_principal_id") ||
            !body->contains("member_principal_id") || !body->contains("tier_id")) {
            return err_res(400, "validation_failed",
                           "payer_principal_id, member_principal_id and tier_id required");
        }
        const auto payer = parse_pid(bj::value_to<std::string>((*body)["payer_principal_id"]));
        const auto member = parse_pid(bj::value_to<std::string>((*body)["member_principal_id"]));
        if (!payer.has_value() || !member.has_value()) {
            return err_res(400, "validation_failed", "bad principal id");
        }
        const auto tier_id = bj::value_to<std::string>((*body)["tier_id"]);
        const auto now = impl.owner->api_now_us() / 1000;
        auto r = impl.owner->billing_service()->subscribe(*payer, *member, tier_id, *actor,
                                                          now, billing_sink);
        if (!r) {
            return err_res(409, "subscription_failed",
                           r.error().code + ": " + r.error().message);
        }
        return json_res(200, bj::object{{"revision", r->revision},
                                        {"digest", r->digest},
                                        {"tier_id", r->tier_id},
                                        {"member", member->str()},
                                        {"changed_ms", now}});
    }

    // POST /v1/billing/subscriptions/revoke —— 撤销席位订阅。
    if (req.method() == http::verb::post && seg.size() == 4 && seg[1] == "billing" &&
        seg[2] == "subscriptions" && seg[3] == "revoke") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "subscription revoke is owner-only");
        }
        if (admin_scope_denied(*cred)) {
            return err_res(403, "insufficient_scope", "scope admin required");
        }
        auto body = body_object(req);
        if (!body || !body->contains("member_principal_id")) {
            return err_res(400, "validation_failed", "member_principal_id required");
        }
        const auto member = parse_pid(bj::value_to<std::string>((*body)["member_principal_id"]));
        if (!member.has_value()) return err_res(400, "validation_failed", "bad principal id");
        auto r = impl.owner->billing_service()->revoke(*member, *actor,
                                                        impl.owner->api_now_us() / 1000,
                                                        billing_sink);
        if (!r) {
            return err_res(409, "revoke_failed", r.error().code + ": " + r.error().message);
        }
        return json_res(200, bj::object{{"revision", r->revision},
                                        {"digest", r->digest},
                                        {"revoked", member->str()}});
    }

    // GET /v1/billing/subscriptions/{principal} —— owner 查单个席位授予。
    if (req.method() == http::verb::get && seg.size() == 4 && seg[1] == "billing" &&
        seg[2] == "subscriptions") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "subscription read is owner-only");
        }
        if (admin_scope_denied(*cred)) {
            return err_res(403, "insufficient_scope", "scope admin required");
        }
        const auto member = parse_pid(seg[3]);
        if (!member.has_value()) return err_res(400, "validation_failed", "bad principal id");
        const auto v = impl.owner->billing_service()->seat(*member);
        if (!v.has_value()) return err_res(404, "no_subscription", "member has no subscription");
        return json_res(200, seat_json(*v));
    }

    // PATCH /v1/config —— 运行期旋钮热调（平台 Owner）。
    // 纪律：① 未知键 400（写错键名不得静默）；② 坏值整体拒绝，revision 不动；
    // ③ 成功仅换不可变快照，网关改动经 Domain 广播到各 loop（API 线程不碰状态机）。
    if (req.method() == http::verb::patch && seg.size() == 2 && seg[1] == "config") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "platform config is owner-only");
        }
        auto body = body_object(req);
        if (!body) return err_res(400, "validation_failed", "json object required");
        config::RuntimePatch rp;
        Server::GatewayCapsPatch gp;
        std::vector<std::string> rt_keys, gw_keys;   // 本补丁触及的键名（历史读面原料）
        std::optional<std::size_t> inflight;
        std::optional<uint32_t> switch_n;
        // 逐车道字段保留到写锁内，合并基线不会早于并发请求的提交。
        for (const auto& [key, val] : *body) {
            const std::string k{key};
            auto u64 = [&](uint64_t& dst) -> bool {
                // JSON 整数必须精确解析；double 转 u64 会截小数并在 2^64 越界。
                if (val.is_uint64()) { dst = val.as_uint64(); return true; }
                if (val.is_int64() && val.as_int64() >= 0) {
                    dst = static_cast<uint64_t>(val.as_int64());
                    return true;
                }
                return false;
            };
            auto dbl = [&](double& dst) -> bool {
                if (!val.is_number()) return false;
                const auto d = val.to_number<double>();
                if (!std::isfinite(d)) return false;   // NaN/Inf 不是合法阈值
                dst = d;
                return true;
            };
            uint64_t n = 0;
            if (k == "deadline_ms") {
                if (!u64(n)) return err_res(400, "validation_failed", "bad deadline_ms");
                rp.deadline_ms = n;
                rt_keys.push_back(k);
            } else if (k == "max_tokens") {
                if (!u64(n) || n > ~uint32_t{0})
                    return err_res(400, "validation_failed", "bad max_tokens");
                rp.max_tokens = static_cast<uint32_t>(n);
                rt_keys.push_back(k);
            } else if (k == "tool_cache_capacity") {
                if (!u64(n) || n > ~std::size_t{0})
                    return err_res(400, "validation_failed", "bad tool_cache_capacity");
                rp.tool_cache_capacity = static_cast<std::size_t>(n);
                rt_keys.push_back(k);
            } else if (k == "tool_cache_ttl_ms") {
                if (!u64(n)) return err_res(400, "validation_failed", "bad ttl");
                rp.tool_cache_ttl_ms = n;
                rt_keys.push_back(k);
            } else if (k == "gw_max_inflight") {
                if (!u64(n) || n > ~std::size_t{0})
                    return err_res(400, "validation_failed", "bad gw_max_inflight");
                inflight = static_cast<std::size_t>(n);
                gw_keys.push_back(k);
            } else if (k == "gw_max_switch") {
                if (!u64(n) || n > ~uint32_t{0})
                    return err_res(400, "validation_failed", "bad gw_max_switch");
                switch_n = static_cast<uint32_t>(n);
                gw_keys.push_back(k);
            } else if (k == "gw_lane_p0" || k == "gw_lane_p1" || k == "gw_lane_p2" ||
                       k == "gw_lane_p3") {
                if (!u64(n) || n > ~std::size_t{0})
                    return err_res(400, "validation_failed", "bad " + k);
                gp.lanes[static_cast<std::size_t>(k.back() - '0')] = static_cast<std::size_t>(n);
                gw_keys.push_back(k);
            } else if (k == "gw_breaker_window") {
                if (!u64(n) || n > ~std::size_t{0})
                    return err_res(400, "validation_failed", "bad breaker window");
                gp.breaker_window = static_cast<std::size_t>(n);
                gw_keys.push_back(k);
            } else if (k == "gw_breaker_cooldown_ms") {
                if (!u64(n)) return err_res(400, "validation_failed", "bad breaker cooldown");
                gp.breaker_cooldown_ms = n;
                gw_keys.push_back(k);
            } else if (k == "gw_breaker_fail_ratio") {
                double ratio = 0.0;
                if (!dbl(ratio))
                    return err_res(400, "validation_failed", "bad breaker fail_ratio");
                gp.breaker_fail_ratio = ratio;
                gw_keys.push_back(k);
            } else {
                return err_res(400, "validation_failed", "unknown config key: " + k);
            }
        }
        if (inflight.has_value()) gp.max_inflight = *inflight;
        if (switch_n.has_value()) gp.max_switch = *switch_n;
        const auto published = impl.owner->apply_config_patch(rp, gp);
        if (!published) return err_res(400, "validation_failed", published.error().message);
        // 审计仍按域记两条，但一次请求共用一个发布 revision。
        const auto revision = (*published)->revision;
        if (!rp.empty()) {
            Server::Impl::ConfigChange change{revision, impl.wall_ms(), *actor,
                                              "runtime", std::move(rt_keys)};
            impl.record_config_change(change);
            impl.record_config_fact(change);
        }
        if (!gp.empty()) {
            Server::Impl::ConfigChange change{revision, impl.wall_ms(), *actor,
                                              "gateway", std::move(gw_keys)};
            impl.record_config_change(change);
            impl.record_config_fact(change);
        }
        return json_res(200, impl.config_json(*published));
    }

    // GET /v1/sandbox —— 强制点当前状态（能力位/后端/策略版本），运维读面。
    if (req.method() == http::verb::get && seg.size() == 2 && seg[1] == "sandbox") {
        auto& gate = impl.owner->sandbox_gate();
        const auto name = gate.backend_name();
        const auto backend = impl.owner->sandbox_backends().get(name);
        bj::array reg;
        for (const auto& n : impl.owner->sandbox_backends().names()) reg.push_back(bj::string_view{n});
        bj::object out{{"backend", name},
                       {"available", backend != nullptr && backend->available()},
                       {"enforcement", backend == nullptr
                                           ? "none"
                                           : sandbox::enforcement_name(backend->enforcement())},
                       {"capabilities", backend == nullptr
                                            ? "none"
                                            : sandbox::capability_names(backend->capabilities())},
                       {"partial_action", sandbox::partial_action_name(gate.partial_action())},
                       {"policy_revision", gate.policy_revision()},
                       {"registered", std::move(reg)}};
        return json_res(200, std::move(out));
    }

    // POST /v1/sandbox/backend —— 选择宿主已注册的后端（不能凭 REST 声明能力）
    if (req.method() == http::verb::post && seg.size() == 3 && seg[1] == "sandbox" &&
        seg[2] == "backend") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "sandbox backend is owner-only");
        }
        auto body = body_object(req);
        if (!body || !body->contains("name") || !(*body)["name"].is_string()) {
            return err_res(400, "validation_failed", "name required");
        }
        const std::string name{bj::value_to<std::string>((*body)["name"])};
        auto r = impl.owner->sandbox_gate().select_backend(impl.owner->sandbox_backends(), name);
        if (!r.has_value()) return err_res(404, "not_found", r.error().message);
        return json_res(200, bj::object{{"backend", name}});
    }

    // PATCH /v1/sandbox —— 部署默认策略 / Partial 处置热调（COW 原子换手）
    if (req.method() == http::verb::patch && seg.size() == 2 && seg[1] == "sandbox") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "sandbox policy is owner-only");
        }
        auto body = body_object(req);
        if (!body) return err_res(400, "validation_failed", "json object required");
        for (const auto& [key, val] : *body) {
            const std::string k{key};
            if (k == "partial_action") {
                if (!val.is_string()) return err_res(400, "validation_failed", "bad partial_action");
                const auto s = bj::value_to<std::string>(val);
                if (s == "reject") impl.owner->sandbox_gate().set_partial_action(sandbox::PartialAction::Reject);
                else if (s == "warn") impl.owner->sandbox_gate().set_partial_action(sandbox::PartialAction::Warn);
                else return err_res(400, "validation_failed", "bad partial_action");
            } else if (k == "workspace_root" || k == "cpu_ms") {
                // 部署策略整体换手：先取一份不可变副本，改完一次性 COW 提交。
                auto p = impl.owner->sandbox_gate().deployment_default();
                if (k == "workspace_root") {
                    if (!val.is_string())
                        return err_res(400, "validation_failed", "bad workspace_root");
                    p.workspace_root = bj::value_to<std::string>(val);
                } else {
                    if (!val.is_number() || val.to_number<double>() < 0)
                        return err_res(400, "validation_failed", "bad cpu_ms");
                    p.limits.cpu_ms = static_cast<uint64_t>(val.to_number<double>());
                }
                impl.owner->sandbox_gate().set_deployment_default(p);
            } else {
                return err_res(400, "validation_failed", "unknown sandbox key: " + k);
            }
        }
        return json_res(200, bj::object{{"policy_revision", impl.owner->sandbox_gate().policy_revision()}});
    }

    // ── D2 谱系面：fork / discard / 读面 ────────────────────────────
    // fork = 新会话 + 父链只读继承；事件不复制（重放链由 lineage 段表达）。
    if (seg.size() == 4 && seg[1] == "sessions" &&
        (seg[3] == "fork" || seg[3] == "discard")) {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        // 谱系节点先判：fork 需要父会话运行时（读 canon/成员），但封存冲突
        // 比"运行时还没装配"更根本——否则刚 discard 的分支会误报 404。
        // discard 只动谱系节点，其 runtime 异步装配，不作存在性前置条件。
        const auto lin = impl.identity().lineage_snapshot();
        const auto node = lin->node(*sid);
        if (node == std::nullopt)
            return err_res(404, "not_found", "session not in lineage");
        if (seg[3] == "fork") {
            if (node->sealed) return err_res(409, "conflict", "parent sealed");
            auto* h = impl.host();
            if (h == nullptr) return err_res(503, "unavailable", "session host not assembled");
            // h->session() 只允许在 owner loop 上读；API 线程用驻留读面。
            // fork 需要父运行时：被回收的先按需恢复，客户端短重试。
            if (!h->resident(*sid)) {
                if (impl.owner->registry().session(*sid) == nullptr)
                    return err_res(404, "not_found", "session not found");
                if (!h->recover_async(*sid, [](Result<void>) {}))
                    return err_res(404, "not_found", "session not found");
                return err_res(409, "session_activating", "session is being activated; retry shortly");
            }
        }
        const auto snap = impl.identity().snapshot();
        const auto* acc = snap->session(*sid);
        const auto d = acc != nullptr
                           ? domain::check(*snap, *acc, domain::Action::DirectorControl, *actor)
                           : domain::check(impl.owner->registry(),
                                           domain::Action::DirectorControl, *sid, *actor);
        if (!d.allow) return err_res(403, "forbidden", d.reason);
        if (seg[3] == "discard") {
            if (!impl.identity().post(identity::DiscardBranchCmd{*sid}))
                return err_res(429, "rate_limited", "identity shard busy");
            return json_res(202, bj::object{{"session_id", sid->str()},
                                            {"state", "discard_accepted"}});
        }

        auto body = body_object(req);
        if (!body) return err_res(400, "validation_failed", "json body required");
        uint64_t offset = node->committed_seq;
        if (body->contains("offset_seq") && (*body)["offset_seq"].is_number())
            offset = static_cast<uint64_t>((*body)["offset_seq"].to_number<double>());
        // 封存优先于位点校验：否则从 sealed 分支用继承前缀内的 offset 分叉
        // 会先撞 400 位点错误，掩盖"分支已封存"这个更根本的冲突。
        if (node->sealed)
            return err_res(409, "conflict", "parent sealed");
        if (node->origin.parent != *sid && offset <= node->origin.offset_seq)
            return err_res(400, "validation_failed", "fork point inside inherited prefix");
        if (node->depth >= lineage::kMaxDepth)
            return err_res(400, "validation_failed", "lineage depth limit");

        const auto* parent = impl.owner->registry().session(*sid);
        if (parent == nullptr) return err_res(404, "not_found", "parent session gone");
        // "不写未来"按真实提交边界（存储已落盘位点）判，而不是 lineage 节点水位。
        uint64_t committed = parent->head_seq;
        if (const auto ci = impl.committed_next_.find(*sid);
            ci != impl.committed_next_.end()) {
            committed = ci->second;
        }
        if (offset > committed)
            return err_res(400, "validation_failed", "fork point beyond committed watermark");
        domain::Session child;
        child.id = domain::SessionId::from_bytes(UlidFactory{}.next().bytes());
        child.owner = *actor;
        child.canon = parent->canon;
        child.canon_lock = parent->canon_lock;
        if (body->contains("canon") && (*body)["canon"].is_string())
            child.canon = bj::value_to<std::string>((*body)["canon"]);
        child.members = parent->members;             // 父链只读继承角色
        for (auto& m : child.members) m.read_seq = 0;
        const bool sandbox = body->contains("sandbox") && (*body)["sandbox"].is_bool() &&
                             (*body)["sandbox"].as_bool();
        if (!impl.identity().post(identity::ForkSessionCmd{*sid, offset, child, sandbox}))
            return err_res(429, "rate_limited", "identity shard busy");
        return json_res(202, bj::object{{"session_id", child.id.str()},
                                        {"parent_id", sid->str()},
                                        {"offset_seq", offset},
                                        {"state", "accepted"}});
    }

    // GET /v1/sessions/{id}/lineage —— 谱系节点 + 重放链（只读投影）
    if (req.method() == http::verb::get && seg.size() == 4 && seg[3] == "lineage") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        const auto lin = impl.identity().lineage_snapshot();
        const auto node = lin->node(*sid);
        if (node == std::nullopt) return err_res(404, "not_found", "session not in lineage");
        bj::array chain;
        for (const auto& sg : lin->replay_chain(*sid)) {
            chain.emplace_back(bj::object{{"session_id", sg.session.str()},
                                          {"from_seq", sg.from_seq},
                                          {"to_seq", sg.to_seq}});
        }
        bj::object out{{"session_id", node->id.str()},
                       {"parent_id", node->origin.parent.str()},
                       {"offset_seq", node->origin.offset_seq},
                       {"committed_seq", node->committed_seq},
                       {"depth", node->depth},
                       {"sandbox", node->sandbox},
                       {"sealed", node->sealed},
                       {"chain", std::move(chain)}};
        return json_res(200, std::move(out));
    }

    // POST /v1/sessions —— 运行期建会话（D1：API 校验 + 身份分片单写 + 回调装配）
    // API 线程绝不直写注册表：权威表冻结后只有身份分片通路合法（D0）。
    if (req.method() == http::verb::post && seg.size() == 2 && seg[1] == "sessions") {
        auto body = body_object(req);
        if (!body || !body->contains("canon") || !(*body)["canon"].is_string() ||
            !body->contains("members") || !(*body)["members"].is_array()) {
            return err_res(400, "validation_failed", "canon and members required");
        }
        std::string canon = bj::value_to<std::string>((*body)["canon"]);
        if (canon.empty()) return err_res(400, "validation_failed", "canon required");
        const auto& arr = (*body)["members"].as_array();
        if (arr.size() < 2) return err_res(400, "validation_failed", "members >= 2 required");

        const auto snap = impl.identity().snapshot();
        domain::Session sess;
        sess.id = domain::SessionId::from_bytes(UlidFactory{}.next().bytes());
        sess.owner = *actor;
        sess.canon = std::move(canon);
        if (body->contains("canon_lock") && (*body)["canon_lock"].is_bool())
            sess.canon_lock = (*body)["canon_lock"].as_bool();

        bool actor_owner = false;
        std::vector<PrincipalId> seen;
        seen.reserve(arr.size());
        for (const auto& mv : arr) {
            if (!mv.is_object() || !mv.as_object().contains("principal_id") ||
                !mv.as_object().contains("role"))
                return err_res(400, "validation_failed", "member needs principal_id and role");
            const auto pid = parse_pid(bj::value_to<std::string>(
                mv.as_object().at("principal_id")));
            if (!pid) return err_res(400, "validation_failed", "bad member principal_id");
            if (snap->principal(*pid) == nullptr && snap->persona(*pid) == nullptr)
                return err_res(400, "validation_failed", "member principal not found");
            const auto key = *pid;
            if (std::find(seen.begin(), seen.end(), key) != seen.end())
                return err_res(400, "validation_failed", "duplicate member");
            seen.push_back(key);

            domain::SessionRole role = domain::SessionRole::Member;
            const auto& rv = mv.as_object().at("role");
            if (rv.is_string()) {
                const auto rs = rv.as_string();
                if (rs == "owner") role = domain::SessionRole::Owner;
                else if (rs == "admin") role = domain::SessionRole::Admin;
                else if (rs == "member") role = domain::SessionRole::Member;
                else return err_res(400, "validation_failed", "bad member role");
            } else if (rv.is_number()) {
                const auto n = rv.to_number<uint64_t>();
                if (n < 1 || n > 3) return err_res(400, "validation_failed", "bad member role");
                role = static_cast<domain::SessionRole>(n);
            } else {
                return err_res(400, "validation_failed", "bad member role");
            }
            if (*pid == *actor && role == domain::SessionRole::Owner) actor_owner = true;
            sess.members.push_back(domain::Member{*pid, role, 0});
        }
        if (!actor_owner)
            return err_res(403, "forbidden", "creator must be an Owner member");

        const auto created_id = sess.id;
        if (!impl.identity().post(identity::CreateSessionCmd{sess}))
            return err_res(429, "rate_limited", "identity shard busy");
        {
            const std::scoped_lock lk(impl.acl_mu);
            impl.acl[created_id].insert(*actor);
        }
        // 202：与 POST /v1/personas 同语义；runtime 装配由身份分片回调异步完成。
        return json_res(202, bj::object{{"session_id", sess.id.str()},
                                        {"state", "accepted"}});
    }

    // POST /v1/personas —— 创建（主体 + 卡片 v1，经身份分片异步受理）
    if (req.method() == http::verb::post && seg.size() == 2 && seg[1] == "personas") {
        auto body = body_object(req);
        if (!body || !body->contains("name")) {
            return err_res(400, "validation_failed", "name required");
        }
        const auto pid = PrincipalId::from_bytes(UlidFactory{}.next().bytes());
        domain::Principal p;
        p.id = pid;
        p.kind = domain::PrincipalKind::Persona;
        p.owner = *actor;
        domain::CardBody card{bj::value_to<std::string>((*body)["name"]),
                              body->contains("core_anchor")
                                  ? bj::value_to<std::string>((*body)["core_anchor"])
                                  : std::string{},
                              body->contains("description")
                                  ? bj::value_to<std::string>((*body)["description"])
                                  : std::string{}};
        if (!impl.identity().post(identity::AddPrincipalCmd{p}) ||
            !impl.identity().post(identity::AddPersonaCmd{pid, *actor, card})) {
            return err_res(429, "rate_limited", "identity shard busy");
        }
        bj::object out{{"persona_id", pid.str()}};
        return json_res(202, std::move(out));
    }

    // GET /v1/personas/{id}
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "personas") {
        const auto pid = parse_pid(seg[2]);
        if (!pid) return err_res(400, "validation_failed", "bad id");
        const auto snap = impl.identity().snapshot();
        const auto* persona = snap->persona(*pid);
        if (persona == nullptr) return err_res(404, "not_found", "persona not found");
        bj::object out{{"persona_id", pid->str()},
                       {"name", persona->head().name},
                       {"versions", persona->versions.size()},
                       {"visibility", static_cast<uint64_t>(snap->principal(*pid) != nullptr
                                                               ? snap->principal(*pid)->visibility
                                                               : domain::Visibility::Private)},
                       {"owner", id_str(persona->owner.bytes())}};
        return json_res(200, std::move(out));
    }

    // GET /v1/personas/{id}/versions[/seq] —— 卡片版本历史（docs/02 §路由表承诺）。
    // versions 只增、回滚 = 指针移动，故历史是可审计的只读投影；取单版本用
    // seq 精确定位（不存在 = 404，不退回 head —— 那会把"要历史"读成"当前"）。
    // 可见性：与 GET /v1/personas/{id} 只暴露 name 不同，这里含卡片正文
    // （core_anchor/description）——敏感度更高，必须限制在所有权链内或可交互者，
    // 否则私有角色的设定对任意登录用户可见（越权读取）。
    if (req.method() == http::verb::get && (seg.size() == 4 || seg.size() == 5) &&
        seg[1] == "personas" && seg[3] == "versions") {
        const auto pid = parse_pid(seg[2]);
        if (!pid) return err_res(400, "validation_failed", "bad id");
        const auto snap = impl.identity().snapshot();
        const auto* persona = snap->persona(*pid);
        if (persona == nullptr) return err_res(404, "not_found", "persona not found");
        if (!domain::in_ownership_chain(*snap, *actor, persona->owner) &&
            !domain::can_interact(*snap, *actor, *pid))
            return err_res(403, "forbidden", "card body not visible to caller");
        if (seg.size() == 5) {
            uint64_t seq = 0;
            const auto [ptr, ec] = std::from_chars(seg[4].data(), seg[4].data() + seg[4].size(), seq);
            if (ec != std::errc{} || seq == 0)
                return err_res(400, "validation_failed", "bad version seq");
            std::size_t idx = 0;
            bool found = false;
            for (; idx < persona->versions.size(); ++idx) {
                if (persona->versions[idx].seq == seq) { found = true; break; }
            }
            if (!found) return err_res(404, "not_found", "version not found");
            return json_res(200, bj::object{{"persona_id", pid->str()},
                                            {"seq", seq},
                                            {"content", persona->versions[idx].content.str()},
                                            {"name", persona->bodies[idx].name},
                                            {"core_anchor", persona->bodies[idx].core_anchor},
                                            {"description", persona->bodies[idx].description}});
        }
        bj::array arr;
        for (std::size_t i = 0; i < persona->versions.size(); ++i) {
            const auto& v = persona->versions[i];
            const auto& b = persona->bodies[i];
            bj::object vo;
            vo["seq"] = v.seq;
            vo["content"] = v.content.str();
            vo["name"] = b.name;
            vo["core_anchor"] = b.core_anchor;
            vo["description"] = b.description;
            arr.push_back(std::move(vo));
        }
        bj::object out;
        out["persona_id"] = pid->str();
        out["count"] = static_cast<uint64_t>(arr.size());
        out["versions"] = std::move(arr);
        return json_res(200, std::move(out));
    }

    // PUT /v1/personas/{id}/card —— 发布卡片新版本（docs/02 §路由表承诺）。
    // 卡片只增版本、回滚 = 指针移动；写路径经身份分片（D0：唯一合法入口），
    // API 线程只裁决权限 + 投递，不直写权威表。
    if (req.method() == http::verb::put && seg.size() == 4 && seg[1] == "personas" &&
        seg[3] == "card") {
        const auto pid = parse_pid(seg[2]);
        if (!pid) return err_res(400, "validation_failed", "bad id");
        const auto snap = impl.identity().snapshot();
        const auto* persona = snap->persona(*pid);
        if (persona == nullptr) return err_res(404, "not_found", "persona not found");
        // EditCard 裁决：卡片所有权链从属主起算（与 permissions.cpp 的 EditCard 分支同判据）。
        if (!domain::in_ownership_chain(*snap, *actor, persona->owner))
            return err_res(403, "forbidden", "outside card ownership chain");
        auto body = body_object(req);
        if (!body || !body->contains("name"))
            return err_res(400, "validation_failed", "name required");
        domain::CardBody card{bj::value_to<std::string>((*body)["name"]),
                              body->contains("core_anchor")
                                  ? bj::value_to<std::string>((*body)["core_anchor"])
                                  : std::string{},
                              body->contains("description")
                                  ? bj::value_to<std::string>((*body)["description"])
                                  : std::string{}};
        if (!impl.identity().post(identity::PublishCardCmd{*pid, std::move(card)}))
            return err_res(429, "rate_limited", "identity shard busy");
        return json_res(202, bj::object{{"persona_id", pid->str()},
                                        {"card_publish", "accepted"}});
    }

    // ── GET /v1/sessions/{sid}/explain —— 命令解释（C2）──────────────────
    // 为什么需要：决策失败/沉默时，外部只能看到"没说话"或"被拒"，看不到
    // "为什么"（在场模式迁移、模型选择、错误分类、拒绝原因）。这些归因**已在
    // 事件流里**（decision.recorded / presence.mode_changed / cmd.denied），
    // 读面只是按 command_id 聚合解码——不新增第二真相源。
    // since/limit 是扫描窗口：truncated=true 表示"可能还有更早事件没扫到"，
    // 宁可承认没扫全，也不让 found=false 被误读成"什么都没发生"。
    if (req.method() == http::verb::get && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "explain") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        {
            const auto snap = impl.identity().snapshot();
            const auto* acc = snap->session(*sid);
            const auto d = acc != nullptr
                               ? domain::check(*snap, *acc, domain::Action::ReadSession, *actor)
                               : domain::check(impl.owner->registry(), domain::Action::ReadSession,
                                               *sid, *actor);
            if (!d.allow) return err_res(403, "forbidden", d.reason);
        }
        // command_id 必需：解释的单位是"一条命令"。无目标的 explain 等于全流 dump，
        // 那是审计工具的职责，不该混进读面。
        CommandId cid{};
        {
            const auto pos = query.find("command_id=");
            if (pos == std::string_view::npos) {
                return err_res(400, "validation_failed", "command_id required");
            }
            const auto end = query.find('&', pos);
            const auto raw = query.substr(pos + 11, end == std::string_view::npos
                                                       ? std::string_view::npos
                                                       : end - pos - 11);
            const auto parsed = CommandId::from_string(raw);
            if (!parsed.has_value()) {
                return err_res(400, "validation_failed", "bad command id");
            }
            cid = *parsed;
        }
        const uint64_t since = query_num(query, "since", 1);
        std::size_t limit = static_cast<std::size_t>(query_num(query, "limit", 1000));
        limit = limit == 0 ? 1000 : std::min<std::size_t>(limit, 5000);

        auto events = impl.replay(*sid, since == 0 ? 1 : since, limit);
        if (!events) return err_res(500, "replay_failed", events.error().message);
        const auto exp = session::explain_command(std::span{*events}, cid);

        bj::array timeline;
        for (const auto& t : exp.timeline) {
            timeline.push_back(bj::object{{"seq", t.seq}, {"tick", t.tick}, {"type", t.type}});
        }
        bj::object out;
        out["command_id"] = cid.str();
        out["found"] = exp.found;
        out["scanned"] = bj::object{{"since", since == 0 ? 1 : since},
                                    {"count", (*events).size()},
                                    {"truncated", (*events).size() >= limit}};
        out["timeline"] = std::move(timeline);
        if (exp.has_presence) {
            out["presence"] = bj::object{{"mode", exp.presence.mode},   // 数值保留（枚举可扩展）
                                         {"mode_name", exp.presence.mode_name},
                                         {"reason", exp.presence.reason},
                                         {"virtual_tick", exp.presence.virtual_tick}};
        }
        if (exp.has_decision) {
            bj::object d{{"model", exp.decision.model},
                         {"speak", exp.decision.speak},
                         {"fallback", exp.decision.fallback},
                         {"tokens_in", exp.decision.tokens_in},
                         {"tokens_out", exp.decision.tokens_out},
                         {"attention", exp.decision.attention},
                         {"tau", exp.decision.tau},
                         {"config_id", exp.decision.config_id.str()},
                         {"error_class", exp.decision.error_class},
                         {"error_type", exp.decision.error_type},
                         {"switch_count", exp.decision.switch_count},
                         {"virtual_tick", exp.decision.virtual_tick}};
            // 追加字段是否存在必须显式标出，否则读端会把"字段缺失"当成
            // "error_class=0（成功）、换了 0 次号"——那是编造，不是解释。
            d["has_outcome_fields"] = exp.decision.has_outcome_fields;
            if (!exp.decision.artifact_set_hash.is_nil()) {
                d["artifact_set_hash"] = exp.decision.artifact_set_hash.str();
            }
            // BYOM / 网关来源归因：独立于五态标记，缺失不得编造（否则老事件
            // 会被误读成"request_ref=0 的内置路径成功"）。
            d["has_source_fields"] = exp.decision.has_source_fields;
            if (exp.decision.has_source_fields) {
                d["request_ref"] = exp.decision.request_ref;
                d["remote"] = exp.decision.remote;
                d["credential_id"] = exp.decision.credential_id;
            }
            out["decision"] = std::move(d);
        }
        if (exp.has_denial) out["denial"] = bj::object{{"reason", exp.denial.reason}};
        return json_res(200, std::move(out));
    }

    // ── GET /v1/sessions/{sid}/state?at_seq= —— 时间旅行 / 考古读面（§22）──
    // 回答"在 seq=N 时会话是什么状态"。投影来自 recover_at——与启动恢复共用
    // 同一 fold，不是第二真相源：只读、不触碰 loop、不改事实流。
    // at_seq 缺省 = 流尾（当前态）；超出流尾夹到尾部（诚实降级，不报错）。
    if (req.method() == http::verb::get && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "state") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        {
            const auto snap = impl.identity().snapshot();
            const auto* acc = snap->session(*sid);
            const auto d = acc != nullptr
                               ? domain::check(*snap, *acc, domain::Action::ReadSession, *actor)
                               : domain::check(impl.owner->registry(), domain::Action::ReadSession,
                                               *sid, *actor);
            if (!d.allow) return err_res(403, "forbidden", d.reason);
        }
        const uint64_t at_seq = query_num(query, "at_seq", ~0ull);
        std::size_t limit = static_cast<std::size_t>(query_num(query, "limit", 200));
        limit = limit == 0 ? 200 : std::min<std::size_t>(limit, 2000);
        auto store = impl.replay_store(*sid);
        if (!store) return err_res(500, "replay_failed", store.error().message);
        auto rec = session::recover_at(*store.value(), at_seq);
        if (!rec) return err_res(500, "replay_failed", rec.error().message);

        // state：三态 + 第四态 superseded（可扩展枚举，加值不破坏兼容）。
        // superseded 由回滚水位派生：回滚在 at_seq 之前发生且位点在其后。
        const char* state = "active";
        if (rec->frozen) state = "frozen";
        else if (rec->paused) state = "paused";
        else if (rec->superseded_from > 0 && rec->head_seq > rec->superseded_from) state = "superseded";

        // canon：从该位点的历史派生（不用"当前 canon"解释过去，P22 教训）。
        std::string canon = rec->canon_initial;
        for (const auto& sw : rec->canon_history) {
            if (sw.at_seq < rec->head_seq && sw.at_seq <= at_seq) canon = sw.target;
        }

        bj::array msgs;
        std::size_t emitted = 0;
        for (const auto& m : rec->messages) {
            if (emitted++ >= limit) break;
            bj::object mo;
            mo["seq"] = m.seq;
            mo["actor"] = m.actor.str();
            mo["text"] = m.text;
            msgs.push_back(std::move(mo));
        }

        // 完整主体 ID 可直接返回，时间旅行读面不再暴露有损前缀键。
        bj::array pres;
        for (const auto& [key, p] : rec->presence) {
            bj::object po;
            po["principal_id"] = key.str();
            po["mode"] = static_cast<uint64_t>(p.mode);
            po["mode_name"] = domain::presence_mode_name(p.mode);
            po["since"] = p.since_tick;
            pres.push_back(std::move(po));
        }

        bj::object out;
        out["session_id"] = sid->str();
        // 实际折到的最后 seq；空流 head_seq=0 时不得减出下溢（UINT64_MAX）。
        out["at_seq"] = rec->head_seq == 0 ? 0 : rec->head_seq - 1;
        out["head_seq"] = rec->head_seq;
        out["state"] = state;
        out["paused"] = rec->paused;
        out["frozen"] = rec->frozen;
        out["dormant"] = rec->dormant;
        out["superseded_from"] = rec->superseded_from;
        out["canon"] = canon;
        out["canon_initial"] = rec->canon_initial;
        out["virtual_tick"] = rec->virtual_tick;
        out["presence"] = std::move(pres);
        out["messages"] = std::move(msgs);
        out["truncated"] = rec->messages.size() > limit;
        return json_res(200, std::move(out));
    }

    // GET /v1/sessions/{sid}/members —— 会话成员与角色（docs/02 §路由表承诺）。
    // 数据源是身份只读快照（F3：成员/角色变更经分片发布），与权限裁决同源。
    if (req.method() == http::verb::get && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "members") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        const auto snap = impl.identity().snapshot();
        const auto* acc = snap->session(*sid);
        if (acc == nullptr) return err_res(404, "not_found", "session not found");
        const auto d = domain::check(*snap, *acc, domain::Action::ReadSession, *actor);
        if (!d.allow) return err_res(403, "forbidden", d.reason);
        bj::array arr;
        for (const auto& m : acc->members) {
            bj::object mo;
            mo["principal_id"] = m.principal.str();
            mo["role"] = static_cast<uint64_t>(m.role);   // 枚举可扩展，数值保留
            mo["read_seq"] = m.read_seq;
            const auto it = acc->presence.find(m.principal);
            if (it != acc->presence.end()) {
                mo["mode"] = domain::presence_mode_name(it->second.mode);
            }
            arr.push_back(std::move(mo));
        }
        bj::object out;
        out["session_id"] = sid->str();
        out["owner"] = acc->owner.str();
        out["count"] = static_cast<uint64_t>(arr.size());
        out["members"] = std::move(arr);
        return json_res(200, std::move(out));
    }

    // ── GET /v1/sessions/{id}/route —— 会话归属分片（01 §9 运维读面）─────
    // 迁移是异步的：本读面是**唯一**的完成判据。`bound` = 路由表指向哪儿；
    // `resident` = 该分片上是否真有运行时。窗口内 bound 已指新分片而 resident
    // 仍为 false —— 这不是不一致，而是迁移正在搬（调用方应重试而非报错）。
    if (req.method() == http::verb::get && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "route") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        const auto snap = impl.identity().snapshot();
        const auto* acc = snap->session(*sid);
        if (acc == nullptr) return err_res(404, "not_found", "session not found");
        const auto d = domain::check(*snap, *acc, domain::Action::ReadSession, *actor);
        if (!d.allow) return err_res(403, "forbidden", d.reason);
        auto* host = impl.host();
        if (host == nullptr) return err_res(503, "unavailable", "session host not assembled");
        const auto shard = host->loop_of(*sid);
        const bool resident = host->resident(*sid);
        bj::object out;
        out["session_id"] = sid->str();
        out["shard_count"] = static_cast<uint64_t>(host->shard_count());
        out["bound"] = shard.has_value();
        if (shard.has_value()) out["shard"] = static_cast<uint64_t>(*shard);
        out["resident"] = resident;
        // 迁移窗口由迁移协议自己置位/清除，不由 bound&&!resident 推导：
        // 搬迁失败后窗口已关（不驻留、也不在搬），那是"该 recover"而不是"请重试"。
        const bool migrating = host->is_migrating(*sid);
        out["migrating"] = migrating;
        return json_res(200, std::move(out));
    }

    // ── POST /v1/sessions/{id}/migrate —— 运行期跨分片迁移（平台 Owner）──
    // 只受理不等待：迁移链跨两个 loop 异步执行（源导出+落事实+冻结 → 目标恢复+导入）。
    // 202 的语义是"已排入"，完成判据只有 route 读面 —— 不在这里假装知道结果。
    if (req.method() == http::verb::post && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "migrate") {
        // 跨分片搬会话是全局运维动作（影响别人的 loop 负载），只给平台 Owner；
        // 服务令牌另需 admin scope（read/reply 的第三方集成不该能搬会话）。
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "session migration is owner-only");
        }
        if (admin_scope_denied(*cred)) {
            return err_res(403, "insufficient_scope", "scope admin required");
        }
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        auto* host = impl.host();
        if (host == nullptr) return err_res(503, "unavailable", "session host not assembled");
        auto body = body_object(req);
        if (!body || !body->contains("target_shard")) {
            return err_res(400, "validation_failed", "target_shard required");
        }
        const auto& tv = (*body)["target_shard"];
        if (!tv.is_number()) {
            return err_res(400, "validation_failed", "target_shard must be a number");
        }
        const double td = tv.to_number<double>();
        if (td < 0.0 || td >= static_cast<double>(host->shard_count()) ||
            td != static_cast<double>(static_cast<std::size_t>(td))) {
            return err_res(400, "validation_failed", "target_shard out of range");
        }
        const auto target_shard_idx = static_cast<std::size_t>(td);
        const auto from = host->loop_of(*sid);
        const std::string sid_str = sid->str();
        const bool accepted = host->migrate_session(
            *sid, target_shard_idx, *actor, [sid_str](Result<void> r) {
                if (!r) {
                    // 失败只在日志与"out 有 in 无"的事实对比里可见：不伪造成功响应。
                    OLY_LOG_WARN(api, "session migrate failed sid={} code={} what={}", sid_str,
                                 r.error().code, r.error().message);
                }
            });
        if (!accepted) {
            return err_res(409, "conflict",
                           "migration not accepted (already on target shard, or session absent)");
        }
        bj::object out;
        out["accepted"] = true;
        out["session_id"] = sid_str;
        if (from.has_value()) out["from_shard"] = static_cast<uint64_t>(*from);
        out["target_shard"] = static_cast<uint64_t>(target_shard_idx);
        out["note"] = "completion is observable via GET /v1/sessions/{id}/route";
        return json_res(202, std::move(out));
    }

    // ── 串门（M3）：访客令牌与公开场景切片 ──
    // POST /v1/sessions/{id}/visits —— Owner 授予访客令牌（owner + admin scope）。
    // 令牌只进 VisitRegistry、不进 Auth → 无法用于任何普通 API/WS 路由。
    if (req.method() == http::verb::post && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "visits") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "visit grant is owner-only");
        }
        if (admin_scope_denied(*cred)) {
            return err_res(403, "insufficient_scope", "scope admin required");
        }
        auto body = body_object(req);
        if (!body || !body->contains("visitor_principal_id")) {
            return err_res(400, "validation_failed", "visitor_principal_id required");
        }
        const auto visitor = parse_pid(bj::value_to<std::string>((*body)["visitor_principal_id"]));
        if (!visitor.has_value()) return err_res(400, "validation_failed", "bad visitor id");
        const uint64_t now = impl.owner->api_now_us() / 1000;
        uint64_t ttl = 0;
        if (body->contains("ttl_ms")) ttl = bj::value_to<uint64_t>((*body)["ttl_ms"]);
        std::uint32_t limit = 0;
        if (body->contains("scene_limit")) {
            const auto v = bj::value_to<uint64_t>((*body)["scene_limit"]);
            if (v == 0 || v > 4096) return err_res(400, "validation_failed", "scene_limit out of range");
            limit = static_cast<std::uint32_t>(v);
        }
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        auto r = impl.owner->issue_visit(*sid, *visitor, *actor, now, ttl, limit);
        if (!r) return err_res(409, "visit_grant_failed", r.error().code + ": " + r.error().message);
        bj::object out{{"token", *r}, {"session_id", sid->str()},
                       {"visitor", visitor->str()}, {"issued_ms", now}};
        if (ttl != 0) out["expires_ms"] = now + ttl;
        return json_res(200, std::move(out));
    }

    // GET /v1/visits/status —— owner-only 台账读面（容量/活跃/过期/撤销）
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "visits" &&
        seg[2] == "status") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "visit status is owner-only");
        }
        if (admin_scope_denied(*cred)) {
            return err_res(403, "insufficient_scope", "scope admin required");
        }
        const auto st = impl.owner->visit_status();
        bj::object out{{"issued", st.issued}, {"revoked", st.revoked},
                       {"capacity", st.capacity}, {"active", st.active},
                       {"expired", st.expired}};
        return json_res(200, std::move(out));
    }

    // ── POST /v1/sessions/{id}/handoff —— 跨节点会话交接（平台 Owner）──
    // 源导出 self-contained 交接单（含事件流副本）→ RPC 送目标 → 目标重建后落 in 事实。
    // 同步等待远端回执（有界 30s），因为"交接成功"必须有目标侧确认——
    // 与同进程 migrate 的 202 只受理不同，跨节点必须给出明确的双面状态。
    if (req.method() == http::verb::post && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "handoff") {
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "session handoff is owner-only");
        }
        if (admin_scope_denied(*cred)) {
            return err_res(403, "insufficient_scope", "scope admin required");
        }
        if (!impl.owner->handoff_send_enabled()) {
            return err_res(503, "unavailable", "handoff peer not configured");
        }
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        auto r = impl.owner->run_handoff(*sid, *actor);
        if (!r) return err_res(502, "handoff_failed", r.error().code + ": " + r.error().message);
        bj::object out;
        out["accepted"] = true;
        out["session_id"] = sid->str();
        out["target_node"] = impl.cfg().handoff_peer_node;
        return json_res(200, std::move(out));
    }

    // ── POST /v1/sessions/{id}/recover —— 把只在磁盘上的会话拉回运行态 ──
    // 两个真实用途：
    //   ① 迁移失败（目标 recover 失败）——out 事实已落、源已摘除，会话停在磁盘；
    //   ② 未来的懒加载——不随启动期全量 recover。
    // 只受理不等待（recover 要打开段存储 + 全量 fold，不能占住 API 线程）；
    // 完成判据同样是 route 读面（resident 转 true）。
    if (req.method() == http::verb::post && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "recover") {
        // 恢复会把会话拉进某个 loop 的内存与拍域——与迁移同级的全局运维动作。
        if (!impl.owner->is_platform_owner(*actor)) {
            return err_res(403, "forbidden", "session recovery is owner-only");
        }
        if (admin_scope_denied(*cred)) {
            return err_res(403, "insufficient_scope", "scope admin required");
        }
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        auto* host = impl.host();
        if (host == nullptr) return err_res(503, "unavailable", "session host not assembled");
        if (host->resident(*sid)) {
            return err_res(409, "conflict", "session already resident");
        }
        if (host->is_migrating(*sid)) {
            // 窗口未关就抢恢复，等于让两个 loop 同时打开同一目录的段存储。
            return err_res(409, "session_migrating", "session is migrating; retry shortly");
        }
        const auto snap = impl.identity().snapshot();
        if (snap->session(*sid) == nullptr) {
            return err_res(404, "not_found", "session not found");
        }
        const std::string sid_str = sid->str();
        const bool accepted = host->recover_async(*sid, [sid_str](Result<void> r) {
            if (!r) {
                OLY_LOG_WARN(api, "session recover failed sid={} code={} what={}", sid_str,
                             r.error().code, r.error().message);
            }
        });
        if (!accepted) return err_res(503, "unavailable", "recovery not accepted");
        bj::object out;
        out["accepted"] = true;
        out["session_id"] = sid_str;
        out["note"] = "completion is observable via GET /v1/sessions/{id}/route";
        return json_res(202, std::move(out));
    }

    // 角色字符串解析：owner/admin/member 三值，非法返回 nullopt（不静默降级为 Member）。
    auto parse_role = [](const std::string_view s) -> std::optional<domain::SessionRole> {
        if (s == "owner") return domain::SessionRole::Owner;
        if (s == "admin") return domain::SessionRole::Admin;
        if (s == "member") return domain::SessionRole::Member;
        return std::nullopt;
    };

    // POST /v1/sessions/{id}/members —— 加成员（docs/02 §路由表承诺）。
    // 权限：Admin+，且目标可交互（Visibility）；决策经 domain::check，
    // 写经身份分片（D0），API 线程不直写权威表。
    if (req.method() == http::verb::post && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "members") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        auto body = body_object(req);
        if (!body || !body->contains("principal_id") || !body->contains("role"))
            return err_res(400, "validation_failed", "principal_id and role required");
        const auto who = parse_pid(bj::value_to<std::string>((*body)["principal_id"]));
        if (!who) return err_res(400, "validation_failed", "bad principal_id");
        const auto role = parse_role(bj::value_to<std::string>((*body)["role"]));
        if (!role) return err_res(400, "validation_failed", "bad role");
        const auto snap = impl.identity().snapshot();
        const auto* acc = snap->session(*sid);
        const auto d = acc != nullptr
                           ? domain::check(*snap, *acc, domain::Action::AddMember, *actor, *who)
                           : domain::check(impl.owner->registry(), domain::Action::AddMember, *sid,
                                           *actor, *who);
        if (!d.allow) return err_res(403, "forbidden", d.reason);
        if (!impl.identity().post(identity::AddMemberCmd{*sid, *who, *role}))
            return err_res(429, "rate_limited", "identity shard busy");
        return json_res(202, bj::object{{"session_id", sid->str()},
                                        {"member_add", "accepted"}});
    }

    // PUT /v1/sessions/{id}/members/{pid}/role —— 改角色（docs/02 §路由表承诺）。
    // 权限：Owner，且不能改动 Owner 自身（permissions.cpp SetRole 裁决）。
    if (req.method() == http::verb::put && seg.size() == 6 && seg[1] == "sessions" &&
        seg[3] == "members" && seg[5] == "role") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        const auto who = parse_pid(seg[4]);
        if (!who) return err_res(400, "validation_failed", "bad principal_id");
        auto body = body_object(req);
        if (!body || !body->contains("role"))
            return err_res(400, "validation_failed", "role required");
        const auto role = parse_role(bj::value_to<std::string>((*body)["role"]));
        if (!role) return err_res(400, "validation_failed", "bad role");
        const auto snap = impl.identity().snapshot();
        const auto* acc = snap->session(*sid);
        const auto d = acc != nullptr
                           ? domain::check(*snap, *acc, domain::Action::SetRole, *actor, *who, *role)
                           : domain::check(impl.owner->registry(), domain::Action::SetRole, *sid,
                                           *actor, *who, *role);
        if (!d.allow) return err_res(403, "forbidden", d.reason);
        if (!impl.identity().post(identity::SetRoleCmd{*sid, *who, *role}))
            return err_res(429, "rate_limited", "identity shard busy");
        return json_res(202, bj::object{{"session_id", sid->str()},
                                        {"role_change", "accepted"}});
    }

    // ── GET /v1/sessions/{sid}/memory/explain —— 召回解释读面（P1）────────
    // docs/02-runtime.md 与 docs/05-memory.md 都承诺可检视召回，但此前只有
    // 候选列表 / 命令解释，没有"这条为什么被召回"。这里**只装配入参并投影结果**：
    // persona/members/query/at_seq/limit 与 proposer 完全按 DeliberationDriver::
    // run_recall 的形态交给 View::recall，不在 API 层重写打分或过滤。
    // at_seq 缺省 = 当前（~0ull）；limit 缺省 10，上限 200；truncated 只说明
    // 召回窗口是否触顶，不把"谱系过滤掉"误报成"没触顶"。
    if (req.method() == http::verb::get && seg.size() == 5 && seg[1] == "sessions" &&
        seg[3] == "memory" && seg[4] == "explain") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        const auto snap = impl.identity().snapshot();
        const auto* acc = snap->session(*sid);
        {
            const auto d = acc != nullptr
                               ? domain::check(*snap, *acc, domain::Action::ReadSession, *actor)
                               : domain::check(impl.owner->registry(), domain::Action::ReadSession,
                                               *sid, *actor);
            if (!d.allow) return err_res(403, "forbidden", d.reason);
        }
        const std::string query_text = query_string(query, "query");
        if (query_text.empty())
            return err_res(400, "validation_failed", "query required");
        std::size_t limit = static_cast<std::size_t>(query_num(query, "limit", 10));
        limit = limit == 0 ? 10 : std::min<std::size_t>(limit, 200);
        const uint64_t at_seq = query_num(query, "at_seq", ~0ull);

        // persona 与 members 与会话 loop 的 RecallInputs 同源：优先身份快照里的
        // 会话成员，persona 取第一个角色成员（可用 ?persona= 显式指定）。
        std::vector<domain::PrincipalId> members;
        std::optional<domain::PrincipalId> persona = parse_pid(query_string(query, "persona"));
        const auto collect_members = [&](const auto& ms) {
            for (const auto& m : ms) {
                members.push_back(m.principal);
                if (!persona.has_value() && snap->persona(m.principal) != nullptr)
                    persona = m.principal;
            }
        };
        if (acc != nullptr) collect_members(acc->members);
        else if (const auto* reg_sess = impl.owner->registry().session(*sid);
                 reg_sess != nullptr) {
            collect_members(reg_sess->members);
        }
        if (members.empty()) return err_res(404, "not_found", "session not found");
        if (!persona.has_value()) persona = members.front();

        std::vector<memory::Recalled> hits;
        const auto view = impl.owner->memory().view();
        if (view != nullptr) {
            // 与 DeliberationDriver::run_recall 完全相同的 proposer 装配：
            // relation 快照非空才把 proposer 传进去，否则传 nullptr（零开销路径）。
            // shared_ptr 与 std::function 都在本次 call 期间存活（proposer 捕获 this）。
            const auto rel = impl.owner->relation();
            std::optional<memory::View::CandidateProposer> proposer;
            if (rel != nullptr) proposer.emplace(rel->proposer());
            view->recall(*persona, members, query_text, at_seq, limit, hits,
                         proposer.has_value() ? &*proposer : nullptr);
        }
        const bool truncated = hits.size() >= limit;

        // 谱系硬过滤与候选列表同一谓词：viewer 的祖先链 ∪ 自身可见，旁支不可见。
        const auto lin = impl.identity().lineage_snapshot();
        const bool lineage_on = lin != nullptr && lin->size() > 0;
        bj::array items;
        for (const auto& h : hits) {
            if (lineage_on && !lin->memory_visible(*sid, h.session)) continue;
            bj::object row;
            const auto idx = view != nullptr ? entry_index_of(*view, h.id) : std::nullopt;
            row["target"] = idx.has_value() ? view->fingerprint_at(*idx).str() : std::string{};
            row["id"] = id_str(h.id.bytes());
            row["content"] = std::string{h.content};   // 覆盖后生效值
            row["observed_seq"] = h.observed_seq;
            row["state"] = std::string{idx.has_value()
                                           ? overlay_state_name(view->state_at(*idx))
                                           : std::string_view{"active"}};
            row["active"] = idx.has_value() ? view->active_at(*idx) : false;
            row["reviewed"] = h.reviewed;
            row["source_seqs"] = bj::array{};
            auto& seqs = row["source_seqs"].as_array();
            for (const auto s : h.source_seqs) seqs.push_back(s);
            items.push_back(std::move(row));
        }
        bj::object out{{"query", query_text},
                       {"at_seq", at_seq},
                       {"count", items.size()},
                       {"truncated", truncated},
                       {"items", std::move(items)}};
        return json_res(200, std::move(out));
    }

    // ── GET /v1/sessions/{sid}/memory —— 候选列表（审阅面的读半边）────────
    // 审阅要 target（内容指纹），而指纹是发布期内部量；没有这个读面，人工修正
    // 就无法落地（只能靠服务端日志猜）。只返回**当前有效**条目（被取代的属
    // 时间旅行考古层，不进人工面，避免把历史残影当现状审阅）。
    if (req.method() == http::verb::get && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "memory") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        {
            const auto snap = impl.identity().snapshot();
            const auto* acc = snap->session(*sid);
            const auto d = acc != nullptr
                               ? domain::check(*snap, *acc, domain::Action::ReadSession, *actor)
                               : domain::check(impl.owner->registry(), domain::Action::ReadSession,
                                               *sid, *actor);
            if (!d.allow) return err_res(403, "forbidden", d.reason);
        }
        // 可选过滤：persona（默认全部成员）+ limit（默认 50，上限 200）
        std::optional<domain::PrincipalId> persona;
        {
            // query 解析沿用既有 query_num 的"键=值"约定（不含 URL 解码：persona 是
            // ULID 定宽字母表，limit 是纯数字，两者都不需要转义）。
            const std::string pkey = "persona=";
            if (const auto pos = query.find(pkey); pos != std::string_view::npos) {
                const auto end = query.find('&', pos);
                persona = parse_pid(query.substr(pos + pkey.size(), end - pos - pkey.size()));
            }
        }
        std::size_t limit = static_cast<std::size_t>(query_num(query, "limit", 50));
        limit = limit == 0 ? 50 : std::min<std::size_t>(limit, 200);
        // D2 谱系硬过滤（只读）：祖先链（含自身）可见，旁支不可见。
        // 空谱系（引导期未登记任何会话）维持原样只看本会话——那是"还没有谱系"，
        // 不是"所有会话都不可见"。有谱系时读面扩到祖先链：同根家族的旁支条目
        // 被 memory_visible 剔除并计数；别家谱系/未登记来源仍不进入本读面。
        const auto lin = impl.identity().lineage_snapshot();
        const bool lineage_on = lin != nullptr && lin->size() > 0;
        const auto root = lineage_on ? lineage_root(*lin, *sid) : std::nullopt;
        std::size_t lineage_filtered = 0;
        const auto view = impl.owner->memory().view();
        bj::array items;
        std::size_t taken = 0;
        if (view != nullptr) {
            for (std::size_t i = 0; i < view->entry_count() && taken < limit; ++i) {
                if (!view->active_at(i)) continue;
                const auto& e = view->entry_at(i);
                if (persona.has_value() && !(e.persona == *persona)) continue;
                if (lineage_on && root.has_value()) {
                    const auto e_root = lineage_root(*lin, e.session);
                    if (!e_root.has_value() || !(*e_root == *root)) continue;
                    if (!lin->memory_visible(*sid, e.session)) {
                        ++lineage_filtered;
                        continue;
                    }
                } else if (!(e.session == *sid)) {
                    continue;
                }
                bj::object row;
                row["session"] = e.session.str();
                row["target"] = view->fingerprint_at(i).str();
                row["id"] = id_str(e.id.bytes());
                // 生效值（候选 × 覆盖）：审阅改了文本/重要度，读面就要看见改后的，
                // 否则运营只能靠召回猜"我的编辑到底生效没有"。
                row["content"] = std::string(view->effective_content_at(i));
                row["kind"] = static_cast<uint64_t>(e.kind);
                row["importance"] = view->effective_importance_at(i);
                row["observed_seq"] = e.observed_seq;
                row["reviewed"] = view->reviewed_at(i);
                // R21 读面三态：运营必须能看见"删了/并了"的效果，否则审阅闭环
                // 展示审阅后的真实状态（deleted / merged）。
                switch (view->state_at(i)) {
                    case memory::OverlayState::Deleted: row["state"] = "deleted"; break;
                    case memory::OverlayState::Merged: row["state"] = "merged"; break;
                    case memory::OverlayState::Active: row["state"] = "active"; break;
                }
                bj::array seqs;
                for (const auto s : e.source_seqs) seqs.push_back(s);
                row["source_seqs"] = std::move(seqs);
                items.push_back(std::move(row));
                ++taken;
            }
        }
        bj::object out{{"items", std::move(items)},
                       {"count", taken},
                       {"lineage_filtered", lineage_filtered}};
        return json_res(200, std::move(out));
    }

    // ── POST /v1/sessions/{sid}/memory/reviews —— 长期记忆人工审阅（02 §5.4）──
    // 覆盖层是**人工劳动**：不做就地改库，而是落一条 memory.reviewed 事实（可重放），
    // 效果由记忆单写者应用到 Store。重启后重放该事实，覆盖按内容指纹自动复效。
    // 权限：会话 Owner（改的是"角色记得什么"，跨会话长期生效，与压缩/回滚同级）。
    if (req.method() == http::verb::post && seg.size() == 5 && seg[1] == "sessions" &&
        seg[3] == "memory" && seg[4] == "reviews") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        auto* host = impl.host();
        if (auto deny = deny_unresident(host, *sid, impl.owner->registry())) return std::move(*deny);
        {
            // 权限源双轨（与 messages 一致）：快照优先，缺则注册表直查
            const auto snap = impl.identity().snapshot();
            const auto* acc = snap->session(*sid);
            const auto d = acc != nullptr
                               ? domain::check(*snap, *acc, domain::Action::ReviewMemory, *actor)
                               : domain::check(impl.owner->registry(),
                                               domain::Action::ReviewMemory, *sid, *actor);
            if (!d.allow) return err_res(403, "forbidden", d.reason);
        }
        auto body = body_object(req);
        if (!body || !body->contains("target")) {
            return err_res(400, "validation_failed", "target required (64-hex 内容指纹)");
        }
        const auto target_fp =
            parse_hex_fixed<32>(bj::value_to<std::string>((*body)["target"]));
        if (!target_fp) return err_res(400, "validation_failed", "bad target");
        const auto op_s =
            body->contains("op") ? bj::value_to<std::string>((*body)["op"]) : std::string{"accept"};
        std::optional<memory::ReviewOp> op;
        if (op_s == "accept") op = memory::ReviewOp::Accept;
        else if (op_s == "edit") op = memory::ReviewOp::Edit;
        else if (op_s == "merge") op = memory::ReviewOp::Merge;
        else if (op_s == "delete") op = memory::ReviewOp::Delete;
        else if (op_s == "pin") op = memory::ReviewOp::PinImportance;
        else if (op_s == "restore") op = memory::ReviewOp::Restore;
        if (!op.has_value()) return err_res(400, "validation_failed", "bad op");

        session::Command c;
        c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
        c.actor = *actor;
        c.action = session::CmdAction::ReviewMemory;
        c.memory_review.target = ContentId::from_bytes(*target_fp);
        c.memory_review.op = *op;
        if (body->contains("content")) c.text = bj::value_to<std::string>((*body)["content"]);
        if (body->contains("merge_with")) {
            const auto m = parse_hex_fixed<16>(bj::value_to<std::string>((*body)["merge_with"]));
            if (!m) return err_res(400, "validation_failed", "bad merge_with");
            c.memory_review.merge_with = MemoryId::from_bytes(*m);
        }
        if (body->contains("importance")) {
            c.memory_review.importance = bj::value_to<double>((*body)["importance"]);
        }
        const auto cid = id_str(c.id.bytes());
        if (!host->post(*sid, std::move(c))) {
            return err_res(429, "rate_limited", "session busy");
        }
        bj::object out{{"command_id", cid}};
        return json_res(202, std::move(out));
    }

    // ── P18 统一入口顺序（messages POST）──────────────────────────────
    // trace_id → 鉴权（上方已过）→ 幂等键 → schema 校验 → 资源解析 →
    // 权限 decide → 命令入队。幂等/schema 段拒绝发生在资源解析之前
    // （拒绝时不解析资源）；decide 拒绝发生在入队之前（零会话激活）。
    // 独立分支置于会话族解析块之前，保证段序不被 family 前置解析污染。
    if (req.method() == http::verb::post && seg.size() == 4 && seg[1] == "sessions" &&
        seg[3] == "messages") {
        const auto receipt_header = req.find("X-OLY-Durable-Receipt");
        const bool durable = receipt_header != req.end();
        if (!durable && impl.cfg().shared_session_journal) {
            return err_res(412, "durable_receipt_required", "shared session journal requires X-OLY-Durable-Receipt: 1");
        }
        if (durable && receipt_header->value() != "1") {
            return err_res(400, "validation_failed", "X-OLY-Durable-Receipt must be 1");
        }
        if (durable && !impl.cfg().durable_message_receipts) {
            return err_res(412, "durable_receipts_disabled", "durable message receipts are disabled");
        }
        const std::string_view key{req["Idempotency-Key"]};
        if (durable && (key.empty() || key.size() > kReceiptKeyMax)) {
            return err_res(400, "validation_failed", "durable receipt requires a 1-128 byte Idempotency-Key");
        }
        // P18's legacy replay short-circuits before schema/resource parsing. Strict requests
        // validate the key here but only look it up after resource resolution and ACL.
        const std::string idem_key = durable ? std::string{} : std::string{key};
        const auto legacy_replay = [&]() -> std::optional<http::response<http::string_body>> {
            if (idem_key.empty()) return std::nullopt;
            const auto it = impl.idem.find(idem_key);
            if (it == impl.idem.end()) return std::nullopt;
            return json_res(202, {{"command_id", it->second}, {"replayed", true}});
        };
        if (!idem_key.empty()) {
            const std::scoped_lock lock(impl.cmd_mu_);
            if (auto response = legacy_replay()) return std::move(*response);
        }
        auto body = body_object(req);
        const auto* text = body ? body->if_contains("text") : nullptr;
        if (text == nullptr || (durable && !text->is_string())) {
            return err_res(400, "validation_failed", "text required");
        }
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        auto* host = impl.host();
        if (auto deny = deny_unresident(host, *sid, impl.owner->registry())) return std::move(*deny);
        const auto decision = session_permission(impl, *sid, domain::Action::SendMessage, *actor);
        if (durable && !decision.allow) return err_res(403, "forbidden", decision.reason);

        session::Command c;
        c.id = durable ? message_receipt_id(*sid, *actor, key)
                       : CommandId::from_bytes(UlidFactory{}.next().bytes());
        c.actor = *actor;
        c.action = session::CmdAction::SendMessage;
        const auto cid = c.id;
        const auto cid_str = cid.str();
        if (decision.allow) c.text = bj::value_to<std::string>(*text);
        if (durable) c.receipt_digest = message_receipt_digest(c.text);

        if (durable) {
            // 读面可能因常驻预算被回收。先投递激活，再让客户端短重试；
            // 不在锁内做恢复，也不把“正在激活”误报成永久不可用。
            bool missing = false;
            bool evicted = false;
            {
                const std::scoped_lock lock(impl.cmd_mu_);
                const auto it = impl.strict_sessions_.find(*sid);
                missing = it == impl.strict_sessions_.end() || !it->second.next ||
                          !it->second.reader;
                evicted = impl.evicted_strict_pos_.contains(*sid);
            }
            if (missing) {
                if (evicted && host->activate_async(*sid)) {
                    return err_res(503, "session_activating",
                                   "session is being activated; retry shortly");
                }
                return err_res(503, "unavailable", "verified session prefix unavailable");
            }
        }

        const std::scoped_lock lock(impl.cmd_mu_);
        if (durable) {
            const auto stream_it = impl.strict_sessions_.find(*sid);
            if (stream_it == impl.strict_sessions_.end() || !stream_it->second.next ||
                !stream_it->second.reader) {
                return err_res(503, "unavailable", "verified session prefix unavailable");
            }
            auto& stream = stream_it->second;
            const ReceiptStatus* found = nullptr;
            if (const auto committed = impl.committed_receipts_.find(cid);
                committed != impl.committed_receipts_.end()) {
                found = &committed->second;
            } else if (const auto pending = impl.pending_receipts_.find(cid);
                       pending != impl.pending_receipts_.end()) {
                found = &pending->second;
            }
            if (found) {
                if (found->sid != *sid || found->actor != *actor || found->digest != c.receipt_digest) {
                    return err_res(409, "idempotency_conflict", "Idempotency-Key already used");
                }
                // 命中也要看窗口：清扫只是"最迟什么时候回收"，窗口本身是"重试多久
                // 还算同一次请求"。只在未命中时才判过期，会让过期键一直可重放，
                // 窗口等于没有。pending 不在此列——它还在处理，不是过期。
                const auto ttl = impl.cfg().receipt_ttl_ms;
                if (found->seq.has_value() && ttl != 0 &&
                    impl.now_ms_() - found->received_at_ms > ttl) {
                    impl.evict_receipt_(cid);
                    impl.expired_hits_.fetch_add(1, std::memory_order_relaxed);
                    return err_res(409, "idempotent-expired",
                                   "Idempotency-Key is older than the receipt window");
                }
                auto out = receipt_json(*found);
                out["command_id"] = cid_str;
                out["replayed"] = true;
                return json_res(202, std::move(out));
            }
            // 未命中分两种：全新键，或窗口已过期的旧键。墓碑是唯一区分依据——
            // 把过期键当新命令执行，就是"静默重复执行"，比拒绝更糟。
            impl.sweep_receipts_();
            if (impl.tombstones_.contains(cid)) {
                impl.expired_hits_.fetch_add(1, std::memory_order_relaxed);
                return err_res(409, "idempotent-expired",
                               "Idempotency-Key is older than the receipt window");
            }
            impl.make_receipt_room_(stream);
            if (stream.committed + stream.pending >= impl.cfg().max_receipts_per_session ||
                impl.pending_receipts_.size() >= kCmdCap ||
                impl.committed_receipts_.size() + impl.pending_receipts_.size() >=
                    impl.cfg().max_receipt_entries) {
                return err_res(429, "receipt_capacity", "durable receipt capacity reached");
            }
            const bool inserted =
                impl.pending_receipts_
                    .emplace(cid, ReceiptStatus{*sid, *actor, c.receipt_digest, {}, impl.now_ms_()})
                    .second;
            auto& counts = impl.receipt_counts_[*sid];
            if (inserted) ++counts.pending;
            if (!host->post(*sid, std::move(c))) {
                if (inserted) {
                    impl.pending_receipts_.erase(cid);
                    if (counts.pending != 0) --counts.pending;
                }
                return err_res(429, "rate_limited", "session inbox full");
            }
            ++stream.pending;
            return json_res(202, {{"command_id", cid_str}, {"state", "pending"}});
        }

        // Recheck under the same lock as try_post and provisional insertion: only one
        // connection can admit a legacy key, and a rejected post never makes a replayable 202.
        if (auto response = legacy_replay()) return std::move(*response);
        if (decision.allow && !host->post(*sid, std::move(c))) {
            return err_res(429, "rate_limited", "session inbox full");
        }
        auto [it, inserted] = impl.cmds.try_emplace(cid_str);
        if (inserted) {
            it->second.inserted_ms = impl.now_ms_();
            if (!decision.allow) it->second.state = "denied";
            impl.cmd_order_.push_back(cid_str);
        }
        if (!decision.allow) {
            impl.sweep_cmds_();
            return json_res(202, {{"command_id", cid_str}, {"denied", decision.reason}});
        }
        if (!idem_key.empty()) {
            impl.idem.emplace(idem_key, cid_str);
            impl.idem_order_.push_back(idem_key);
            // P1-7: persist the accepted key on the node Identity stream. This is
            // fire-and-forget like every other identity mutation (202 = accepted,
            // not fsynced); a full shard channel only means the restart protection
            // may be missing, not that the command was rejected.
            if (!impl.identity().post(identity::RecordIdempotencyCmd{
                    idem_key, cid, Server::Impl::wall_ms()})) {
                OLY_LOG_WARN(api, "idempotency fact not queued key_len={}", idem_key.size());
            }
        }
        impl.sweep_cmds_();
        return json_res(202, {{"command_id", cid_str}});
    }

    // ── 会话族（M0：会话经引导装配存在）────────────────────────────
    if (seg.size() >= 3 && seg[1] == "sessions") {
        const auto sid = SessionId::from_string(seg[2]);
        if (!sid.has_value()) return err_res(400, "validation_failed", "bad session id");
        auto* host = impl.host();
        if (auto deny = deny_unresident(host, *sid, impl.owner->registry())) return std::move(*deny);

        // GET /v1/sessions/{id}/messages?before_seq=&limit=（E2.2：尾窗投影 O(limit)，
        // 倒序收集；镜像缺失/深史走段存储 replay 兜底）
        if (req.method() == http::verb::get && seg.size() == 4 && seg[3] == "messages") {
            const auto before = query_num(query, "before_seq", ~0ull);
            const auto limit = query_num(query, "limit", kDefaultMessageLimit);
            bj::array msgs;
            const auto tail_key = *sid;
            // R9 修复：首次读把日志中的历史消息并入尾窗。不能清空 tail——
            // 长会话事件数超过 kReplayLimit 时 replay 覆盖不到近期消息，
            // 清空会丢掉进程启动后的增量；按 seq 合并去重才安全。
            // P1：重建只需"最后 kMsgTailCap 条消息"——用尾读（按
            // 批次索引倒着走）代替从创世读到 kReplayLimit 的全链解码。
            // 记录预算耗尽（truncated）时回退到原全链路径：宁可慢一次，
            // 不能把"截断的尾窗"当成完整历史（读端无法区分）。
            // 冷启动尾读是磁盘 IO：必须在锁外做完，只有合并派生层时才持锁，
            // 否则一次 replay 会卡住 api io0 的 record_on_api_ 写入。
            bool need_rebuild = false;
            {
                const std::scoped_lock probe(impl.tail_mu_);
                need_rebuild = !impl.tail_rebuilt_.contains(tail_key);
            }
            std::vector<events::EventEnvelope> hist_env;
            bool hist_truncated = false;
            if (need_rebuild) {
                auto hist = impl.replay_tail(*sid, kMsgTailCap);
                if (!hist) return err_res(500, "server_overloaded", hist.error().message);
                hist_truncated = hist.value().truncated;
                if (hist_truncated) {
                    auto full = impl.replay(*sid, 0, kReplayLimit);
                    if (!full) return err_res(500, "server_overloaded", full.error().message);
                    hist_env = std::move(full.value());
                } else {
                    hist_env = std::move(hist.value().events);
                }
            }
            const std::scoped_lock tail_lock(impl.tail_mu_);
            if (need_rebuild && !impl.tail_rebuilt_.contains(tail_key)) {
                impl.touch_tail_locked(tail_key);
                // 撤回标记与尾窗同批重建：老会话重启后 REST 也必须知道哪些消息被撤回。
                // 尾读按时间倒着取，可能漏掉更早的 recalled（超出 kMsgTailCap 的窗口）；
                // 这时与尾窗一样回退到全链，保证"REST 标记 == 整段事实流"。
                // 两条分支（尾读 / 全链）的 recalled 都来自同一 hist_env，合并一遍即可。
                auto& rec = impl.recalled_by_session_[tail_key];
                for (const auto& e : hist_env) {
                    if (e.type != "message.recalled") continue;
                    codec::Decoder d(e.payload_bin);
                    const auto rec_seq = d.u64();
                    if (d.ok()) rec.insert(rec_seq);
                }
                auto& tail = impl.msg_tail_[tail_key];
                std::unordered_set<uint64_t> seen;
                seen.reserve(tail.size() + hist_env.size());
                for (const auto& m : tail) seen.insert(m.seq);
                std::vector<domain::Msg> merged;
                merged.reserve(tail.size() + hist_env.size());
                for (const auto& e : hist_env) {
                    if (e.type != "message.appended" || !seen.insert(e.seq).second) continue;
                    codec::Decoder d(e.payload_bin);
                    const auto hist_actor = d.ulid();
                    const auto hist_text = d.text();
                    if (!d.ok()) continue;
                    merged.emplace_back(domain::Msg{e.seq,
                                                    domain::PrincipalId::from_bytes(hist_actor),
                                                    std::move(hist_text)});
                }
                // D2：fork 节点的父链前缀不复制事件——读面从 API 层已有的
                // 内存尾窗拼接祖先段（零 IO、零段存储并发读），位点映射到链上。
                // 兄弟支只取自己祖先链上的段，互不污染。
                const auto lin = impl.identity().lineage_snapshot();
                if (const auto nd = lin->node(*sid);
                    nd.has_value() && nd->origin.parent != *sid) {
                    for (const auto& sg : lin->replay_chain(*sid)) {
                        if (sg.session == *sid) continue;   // 自有段已由 replay_tail 覆盖
                        const auto pit = impl.msg_tail_.find(sg.session);
                        if (pit == impl.msg_tail_.end()) continue;
                        impl.touch_tail_locked(pit->first);
                        const uint64_t base = sg.from_seq - 1;
                        // 先快照：msg_tail_ 由 api io0 写、本请求可能在别的 io 线程，
                        // 直接跨线程遍历 deque 会撞上并发 push 导致迭代器悬垂。
                        const std::vector<domain::Msg> parent_msgs(
                            pit->second.begin(), pit->second.end());
                        for (const auto& pm : parent_msgs) {
                            if (pm.seq < sg.from_seq || pm.seq > sg.to_seq) continue;
                            merged.emplace_back(domain::Msg{base + pm.seq, pm.actor, pm.text});
                        }
                        const auto rit = impl.recalled_by_session_.find(
                            sg.session);
                        if (rit != impl.recalled_by_session_.end()) {
                            const std::vector<uint64_t> parent_recalled(
                                rit->second.begin(), rit->second.end());
                            auto& rec_set = impl.recalled_by_session_[tail_key];
                            for (const auto rseq : parent_recalled) {
                                if (rseq >= sg.from_seq && rseq <= sg.to_seq)
                                    rec_set.insert(base + rseq);
                            }
                        }
                    }
                }
                for (auto& m : tail) merged.push_back(std::move(m));
                std::sort(merged.begin(), merged.end(),
                          [](const domain::Msg& a, const domain::Msg& b) { return a.seq < b.seq; });
                tail.clear();
                const auto drop = merged.size() > kMsgTailCap ? merged.size() - kMsgTailCap : 0;
                for (std::size_t i = drop; i < merged.size(); ++i) tail.push_back(std::move(merged[i]));
                impl.tail_rebuilt_.insert(tail_key);
            }
            auto it = impl.msg_tail_.find(tail_key);
            if (it != impl.msg_tail_.end()) {
                impl.touch_tail_locked(tail_key);
                const auto& tail = it->second;
                for (auto rit = tail.rbegin(); rit != tail.rend(); ++rit) {
                    if (rit->seq >= before) continue;
                    bj::object m{{"seq", rit->seq},
                                 {"actor", id_str(rit->actor.bytes())},
                                 {"text", rit->text}};
                    const auto rec = impl.recalled_by_session_.find(tail_key);
                    if (rec != impl.recalled_by_session_.end() &&
                        rec->second.contains(rit->seq)) {
                        m["recalled"] = true;   // 原文保留在段存储，客户端隐藏即可
                    }
                    msgs.emplace_back(std::move(m));
                    if (msgs.size() >= limit) break;
                }
            } else {
                const auto replay = impl.replay(*sid, 0, kReplayLimit);
                if (!replay) return err_res(500, "server_overloaded", replay.error().message);
                // 与尾窗同语义：无尾窗缓存时从本次 replay 直接收撤回标记。
                const auto rec = impl.recalled_by_session_.find(tail_key);
                auto is_recalled = [&](uint64_t seq) {
                    if (rec != impl.recalled_by_session_.end() && rec->second.contains(seq))
                        return true;
                    for (const auto& e : replay.value()) {
                        if (e.type != "message.recalled") continue;
                        codec::Decoder d(e.payload_bin);
                        if (d.u64() == seq) return true;
                    }
                    return false;
                };
                for (const auto& e : replay.value()) {
                    if (e.type != "message.appended" || e.seq >= before) continue;
                    codec::Decoder d(e.payload_bin);
                    const auto actor_b = d.ulid();
                    const auto text = d.text();
                    if (!d.ok()) continue;
                    bj::object m{{"seq", e.seq},
                                 {"actor", id_str(actor_b)},
                                 {"text", text}};
                    if (is_recalled(e.seq)) m["recalled"] = true;
                    msgs.emplace_back(std::move(m));
                    if (msgs.size() > limit) msgs.erase(msgs.begin());   // 取末尾 limit 条
                }
            }
            bj::object out{{"messages", std::move(msgs)}};
            return json_res(200, std::move(out));
        }

        // GET /v1/sessions/{id}（会话元数据）
        // 会话元数据直接读权威注册表，O(1) 且反映 canon 切换后的当前态；
        // open() 的 scan_existing 全链解码一遍 + read_range 再解码一遍，一次读
        // 两次全链 O(历史长度)。registry.Session 是领域状态唯一持有者：
        // canon/members/head_seq 均实时维护（emit_fact 里 head_seq++），直接 O(1) 读。
        // 语义更优：返回当前态（canon.switched / 成员变更后的真实状态），
        // 而非创建时快照；owner 为创建者（当前无转让命令，与 created.actor 同源）。
        if (req.method() == http::verb::get && seg.size() == 3) {
            const auto* sess = impl.owner->registry().session(*sid);
            if (sess == nullptr) return err_res(404, "not_found", "session not found");
            bj::array members;
            members.reserve(sess->members.size());
            for (const auto& m : sess->members) {
                members.emplace_back(bj::object{{"principal_id", id_str(m.principal.bytes())},
                                                {"role", static_cast<uint64_t>(m.role)}});
            }
            // head_seq = 投影值（含未落盘）；committed_seq = 已持久边界。
            // 两者之差 = 在途批。客户端要"读到的历史一定能重放"时用后者。
            uint64_t committed = impl.cfg().durable_message_receipts ? 0 : sess->head_seq;
            if (impl.cfg().durable_message_receipts) {
                if (const auto proof = impl.strict_read_view(*sid)) committed = proof->next;
            } else {
                const std::scoped_lock lock(impl.cmd_mu_);
                if (const auto it = impl.committed_next_.find(*sid);
                    it != impl.committed_next_.end()) committed = it->second;
            }
            bj::object out{{"session_id", sid->str()},
                           {"owner", id_str(sess->owner.bytes())},
                           {"canon", sess->canon},
                           {"canon_lock", sess->canon_lock},
                           {"members", std::move(members)},
                           {"head_seq", sess->head_seq},
                           {"committed_seq", committed}};
            return json_res(200, std::move(out));
        }

        // PUT /v1/sessions/{id}/read {seq}（read.advance → 未读清零）
        if (req.method() == http::verb::put && seg.size() == 4 && seg[3] == "read") {
            auto body = body_object(req);
            if (!body || !body->contains("seq")) {
                return err_res(400, "validation_failed", "seq required");
            }
            const auto cid = CommandId::from_bytes(UlidFactory{}.next().bytes());
            session::Command c;
            c.id = cid;
            c.actor = *actor;
            c.action = session::CmdAction::AdvanceRead;
            c.read_seq = bj::value_to<uint64_t>((*body)["seq"]);
            {
                const std::scoped_lock lock(impl.cmd_mu_);
                if (!host->post(*sid, std::move(c), true)) {
                    return err_res(429, "rate_limited", "session inbox full");
                }
                const auto cid_str = cid.str();
                auto [it, inserted] = impl.cmds.try_emplace(cid_str);
                if (inserted) {
                    it->second.inserted_ms = impl.now_ms_();
                    impl.cmd_order_.push_back(cid_str);
                    impl.sweep_cmds_();
                }
            }
            bj::object out{{"command_id", id_str(cid.bytes())},
                           {"state", "accepted"}};
            return json_res(202, std::move(out));
        }

        // POST /v1/sessions/{id}/director —— 导演命令统一入口（docs/03-decisions.md 决策）。
        // 权限不在 API 线程裁决：命令 post 到会话 loop 后，SessionRuntime 的
        // `judge()` 按 CmdAction 走 DirectorControl/RecallMessage/Rollback 等动作，
        // 拒绝落成 cmd.denied 事实（可审计）。API 只做 schema 校验与幂等登记。
        if (req.method() == http::verb::post && seg.size() == 4 && seg[3] == "director") {
            auto body = body_object(req);
            if (!body || !body->contains("op")) {
                return err_res(400, "validation_failed", "op required");
            }
            const auto op = bj::value_to<std::string>((*body)["op"]);
            if ((impl.cfg().shared_session_journal || impl.cfg().grouped_session_segments) &&
                op != "pause" && op != "resume") {
                return err_res(412, "shared_session_route_disabled", "only pause and resume are available with the shared journal");
            }
            session::Command c;
            c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
            c.actor = *actor;
            if (op == "pause") {
                c.action = session::CmdAction::DirectorPause;
                c.text = body->contains("mode")
                             ? bj::value_to<std::string>((*body)["mode"]) : "autonomy";
                if (c.text != "autonomy" && c.text != "full")
                    return err_res(400, "validation_failed", "mode must be autonomy|full");
            } else if (op == "resume") {
                c.action = session::CmdAction::DirectorResume;
            } else if (op == "step") {
                if (!body->contains("n")) return err_res(400, "validation_failed", "n required");
                const auto n = bj::value_to<std::uint64_t>((*body)["n"]);
                if (n == 0 || n > 64) return err_res(400, "validation_failed", "n out of range");
                c.action = session::CmdAction::DirectorStep;
                c.read_seq = n;
            } else if (op == "inject") {
                if (!body->contains("text")) return err_res(400, "validation_failed", "text required");
                c.action = session::CmdAction::DirectorInject;
                c.text = bj::value_to<std::string>((*body)["text"]);
                c.director_kind = body->contains("kind")
                                      ? bj::value_to<std::string>((*body)["kind"]) : "narration";
                if (c.director_kind != "narration" && c.director_kind != "ambient")
                    return err_res(400, "validation_failed", "kind must be narration|ambient");
            } else if (op == "rollback") {
                if (!body->contains("to_seq")) return err_res(400, "validation_failed", "to_seq required");
                c.action = session::CmdAction::DirectorRollback;
                c.read_seq = bj::value_to<std::uint64_t>((*body)["to_seq"]);
            } else if (op == "recall") {
                if (!body->contains("seq")) return err_res(400, "validation_failed", "seq required");
                c.action = session::CmdAction::RecallMessage;
                c.read_seq = bj::value_to<std::uint64_t>((*body)["seq"]);
            } else {
                return err_res(400, "validation_failed", "unknown director op");
            }
            auto* dir_host = impl.host();
            if (dir_host == nullptr || !dir_host->post(*sid, std::move(c)))
                return err_res(429, "rate_limited", "session queue full");
            return json_res(202, bj::object{{"state", "accepted"}});
        }
    }

    // GET /v1/commands/{command_id}（10 §4.10）
    if (req.method() == http::verb::get && seg.size() == 3 && seg[1] == "commands") {
        std::optional<ReceiptStatus> receipt;
        std::optional<CmdStatus> legacy;
        {
            const std::scoped_lock lock(impl.cmd_mu_);
            const auto id = impl.cfg().durable_message_receipts ? CommandId::from_string(seg[2])
                                                                : std::nullopt;
            if (id) {
                if (const auto committed = impl.committed_receipts_.find(*id);
                    committed != impl.committed_receipts_.end()) {
                    receipt = committed->second;
                } else if (const auto pending = impl.pending_receipts_.find(*id);
                           pending != impl.pending_receipts_.end()) {
                    receipt = pending->second;
                }
            }
            if (!receipt) {
                if (const auto it = impl.cmds.find(seg[2]); it != impl.cmds.end()) legacy = it->second;
            }
        }
        if (receipt && receipt->actor == *actor &&
            session_permission(impl, receipt->sid, domain::Action::SendMessage, *actor).allow) {
            return json_res(200, receipt_json(*receipt));
        }
        if (!legacy) return json_res(200, {{"state", "unknown"}});
        bj::array evs;
        for (const auto& [seq, type] : legacy->events) {
            evs.emplace_back(bj::object{{"seq", seq}, {"type", type}});
        }
        return json_res(200, {{"state", legacy->state}, {"result_events", std::move(evs)}});
    }

    // ── P29 实验命名空间（skills/plugins/Visit 等未经产品验证的端点）────
    // stage 头由 handle_impl 统一标记；此处只提供机制验证端点。
    if (seg.size() >= 2 && seg[1] == "experimental") {
        if (req.method() == http::verb::get && seg.size() == 3 && seg[2] == "contract") {
            bj::object out{{"contract_stage", "experimental"},
                           {"opt_in_header", std::string{contract::kOptInHeader}},
                           {"note", "experimental endpoints may break without notice"}};
            return json_res(200, std::move(out));
        }
        return err_res(404, "not_found", "unknown experimental route");
    }

    return err_res(404, "not_found", "unknown route");
}

// ── P18/P29 统一入口壳：trace_id → 契约分层门 → 路由 → stage 头标记 ──────
awaitable<http::response<http::string_body>> strict_history(
    Server::Impl& impl, const http::request<http::string_body>& req, const std::string_view sid_text,
    const std::string_view query) {
    const auto cred = auth_credential(impl, req);
    if (!cred) co_return err_res(401, "unauthorized", "missing or unknown token");
    if (!cred->allows(kScopeRead)) co_return err_res(403, "insufficient_scope", "scope read required");
    const auto sid = SessionId::from_string(sid_text);
    if (!sid) co_return err_res(400, "validation_failed", "bad session id");
    if (auto deny = deny_unresident(impl.host(), *sid, impl.owner->registry())) co_return std::move(*deny);
    const auto decision = session_permission(impl, *sid, domain::Action::ReadSession, cred->principal);
    if (!decision.allow) co_return err_res(403, "forbidden", decision.reason);
    const auto proof = impl.strict_read_view(*sid);
    if (!proof) {
        // 被常驻预算回收：激活后重试；读面重绑发生在恢复完成时。
        // 从未装配的会话仍返回 unavailable，不能靠读请求造出运行时。
        if (auto* host = impl.host();
            host != nullptr && impl.strict_evicted(*sid) && host->activate_async(*sid)) {
            co_return err_res(503, "session_activating",
                              "session is being activated; retry shortly");
        }
        co_return err_res(503, "unavailable", "verified session prefix unavailable");
    }

    const auto before = std::min(query_num(query, "before_seq", ~0ull), proof->next);
    const auto limit = static_cast<std::size_t>(std::min<uint64_t>(
        query_num(query, "limit", kDefaultMessageLimit), kMsgTailCap));
    if (before == 0 || limit == 0) co_return json_res(200, {{"messages", bj::array{}}});
    auto messages = co_await impl.strict_read<bj::array>([view = *proof, before, limit]() -> Result<bj::array> {
        // Read through the bound reader; only the confirmed next cursor authorizes visibility.
        auto tail = view.reader->read_tail(before, limit, "message.appended", kReplayLimit);
        if (!tail) return unexpected(tail.error());
        if (tail->truncated) return unexpected(err("api:history-window", "message history scan limit reached"));
        bj::array out;
        if (tail->events.empty()) return out;

        std::unordered_set<uint64_t> recalled;
        // A recall after the requested page still affects visibility, but an unconfirmed one never does.
        const auto min_seq = tail->events.front().seq;
        if (view.next - min_seq > kReplayLimit) {
            auto markers = view.reader->read_tail(view.next, kReplayLimit, "message.recalled", kReplayLimit);
            if (!markers) return unexpected(markers.error());
            if (markers->truncated) {
                return unexpected(err("api:history-window", "recall history scan limit reached"));
            }
            for (const auto& row : markers->events) {
                codec::Decoder decoder(row.payload_bin);
                const auto seq = decoder.u64();
                if (decoder.ok()) recalled.insert(seq);
            }
        } else {
            const auto count = static_cast<std::size_t>(view.next - min_seq);
            auto rows = view.reader->read_range(min_seq, count);
            if (!rows) return unexpected(rows.error());
            if (rows->size() != count) {
                return unexpected(err("api:history-gap", "verified history could not be read"));
            }
            for (const auto& row : *rows) {
                if (row.type != "message.recalled") continue;
                codec::Decoder decoder(row.payload_bin);
                const auto seq = decoder.u64();
                if (decoder.ok()) recalled.insert(seq);
            }
        }
        for (auto it = tail->events.rbegin(); it != tail->events.rend(); ++it) {
            codec::Decoder decoder(it->payload_bin);
            const auto actor = decoder.ulid();
            const auto text = decoder.text();
            if (!decoder.ok()) return unexpected(decoder.error());
            bj::object msg{{"seq", it->seq}, {"actor", id_str(actor)}, {"text", text}};
            if (recalled.contains(it->seq)) msg["recalled"] = true;
            out.emplace_back(std::move(msg));
        }
        return out;
    });
    if (!messages) co_return err_res(503, "unavailable", messages.error().message);
    co_return json_res(200, {{"messages", std::move(*messages)}});
}

// ── Cell N1 HTTP surface (C-READ/C-AUTH) ─────────────────────────────────────
// The gateway is storage-agnostic; this layer owns JSON parsing, scope checks and
// deterministic status mapping. Binary fields are exposed as hex so no byte is lost.
namespace cell_http {

constexpr std::size_t kMaxCellBodyBytes = 4 * 1024 * 1024;

const bj::value* field(const bj::object& o, const std::string_view key) {
    const auto it = o.find(key);
    return it == o.end() ? nullptr : &(*it).value();
}

Result<std::vector<std::byte>> read_bytes(const bj::object& o, const char* text_key,
                                          const char* hex_key, const std::size_t max) {
    if (const auto* v = field(o, hex_key); v != nullptr && !v->is_null()) {
        if (!v->is_string()) return unexpected(err("cell.invalid_request", "hex field must be a string"));
        const auto& text = v->as_string();
        if (text.size() % 2 != 0 || text.size() / 2 > max) {
            return unexpected(err("cell.invalid_request", "invalid hex field length"));
        }
        std::vector<std::byte> out;
        out.reserve(text.size() / 2);
        const auto nib = [](const char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        for (std::size_t i = 0; i < text.size(); i += 2) {
            const int hi = nib(text[i]);
            const int lo = nib(text[i + 1]);
            if (hi < 0 || lo < 0) return unexpected(err("cell.invalid_request", "bad hex byte"));
            out.push_back(static_cast<std::byte>((hi << 4) | lo));
        }
        return out;
    }
    if (const auto* v = field(o, text_key); v != nullptr && !v->is_null()) {
        if (!v->is_string()) return unexpected(err("cell.invalid_request", "text field must be a string"));
        const auto& text = v->as_string();
        if (text.size() > max) return unexpected(err("cell.request_too_large", "text field exceeds limit"));
        std::vector<std::byte> out;
        out.reserve(text.size());
        for (const char c : text) out.push_back(static_cast<std::byte>(c));
        return out;
    }
    return std::vector<std::byte>{};
}

std::optional<std::string> string_field(const bj::object& o, const char* key) {
    const auto* v = field(o, key);
    if (v == nullptr || !v->is_string()) return std::nullopt;
    const auto& s = v->as_string();
    return std::string{s.c_str(), s.size()};
}

std::optional<std::int64_t> i64_field(const bj::object& o, const char* key) {
    const auto* v = field(o, key);
    if (v == nullptr) return std::nullopt;
    if (v->is_int64()) return v->as_int64();
    if (v->is_uint64() && v->as_uint64() <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return static_cast<std::int64_t>(v->as_uint64());
    }
    return std::nullopt;
}

template <class Id>
std::optional<Id> id_field(const bj::object& o, const char* key) {
    const auto text = string_field(o, key);
    if (!text) return std::nullopt;
    return Id::from_string(*text);
}

// ── F1 world / role / permission request helpers ─────────────────────────────
std::optional<cell::Lifecycle> parse_lifecycle(const std::string_view text) {
    if (text == "active") return cell::Lifecycle::active;
    if (text == "frozen") return cell::Lifecycle::frozen;
    if (text == "archived") return cell::Lifecycle::archived;
    return std::nullopt;
}

const char* lifecycle_text(const cell::Lifecycle lifecycle) noexcept {
    switch (lifecycle) {
    case cell::Lifecycle::active: return "active";
    case cell::Lifecycle::frozen: return "frozen";
    case cell::Lifecycle::archived: return "archived";
    }
    return "active";
}

Result<CommandId> require_command(const bj::object& o) {
    const auto* value = field(o, "command");
    if (value == nullptr || value->is_null()) {
        return unexpected(err("cell.invalid_request", "command must be a non-nil ULID"));
    }
    const auto parsed = id_field<CommandId>(o, "command");
    if (!parsed || parsed->is_nil()) {
        return unexpected(err("cell.invalid_request", "command must be a non-nil ULID"));
    }
    return *parsed;
}

template <class Id>
Result<Id> parse_path_id(const std::string_view text, const char* what) {
    const auto parsed = Id::from_string(text);
    if (!parsed || parsed->is_nil()) {
        return unexpected(err("cell.invalid_request",
                              std::string{what} + " must be a non-nil ULID"));
    }
    return *parsed;
}

Result<world::WorldId> world_id_field(const bj::object& o) {
    const auto parsed = id_field<world::WorldId>(o, "world");
    if (!parsed || parsed->is_nil()) {
        return unexpected(err("cell.invalid_request", "world must be a non-nil ULID"));
    }
    return *parsed;
}

Result<PrincipalId> principal_field(const bj::object& o, const char* key) {
    const auto parsed = id_field<PrincipalId>(o, key);
    if (!parsed || parsed->is_nil()) {
        return unexpected(err("cell.invalid_request",
                              std::string{key} + " must be a non-nil ULID"));
    }
    return *parsed;
}

Result<std::string> role_name_field(const bj::object& o) {
    const auto role = string_field(o, "role");
    if (!role || !world::valid_role_name(*role)) {
        return unexpected(err("cell.invalid_request",
                              "role must be a valid lowercase role name (1..64 bytes)"));
    }
    return *role;
}

Result<std::uint64_t> permission_mask_field(const bj::object& o, const char* key,
                                            const bool required) {
    const auto* value = field(o, key);
    if (value == nullptr || value->is_null()) {
        if (!required) return std::uint64_t{0};
        return unexpected(err("cell.invalid_request", std::string{key} + " is required"));
    }
    const auto parsed = i64_field(o, key);
    if (!parsed || *parsed < 0 ||
        static_cast<std::uint64_t>(*parsed) >= (1ull << 62)) {
        return unexpected(err("cell.invalid_request",
                              std::string{key} + " must be a non-negative 62-bit mask"));
    }
    return static_cast<std::uint64_t>(*parsed);
}

Result<cell::Lifecycle> lifecycle_field(const bj::object& o) {
    const auto text = string_field(o, "lifecycle");
    if (!text) {
        return unexpected(err("cell.invalid_request",
                              "lifecycle must be one of active, frozen, archived"));
    }
    const auto parsed = parse_lifecycle(*text);
    if (!parsed) {
        return unexpected(err("cell.invalid_request",
                              "lifecycle must be one of active, frozen, archived"));
    }
    return *parsed;
}

// ── F2 scene request helpers ────────────────────────────────────────────────
Result<scene::SceneId> scene_id_field(const bj::object& o) {
    const auto parsed = id_field<scene::SceneId>(o, "scene");
    if (!parsed || parsed->is_nil()) {
        return unexpected(err("cell.invalid_request", "scene must be a non-nil ULID"));
    }
    return *parsed;
}

Result<std::string> scene_title_field(const bj::object& o) {
    const auto title = string_field(o, "title");
    if (!title || !scene::valid_scene_title(*title)) {
        return unexpected(err("cell.invalid_request",
                              "title must be 1..200 UTF-8 bytes without control characters"));
    }
    return *title;
}

Result<std::uint32_t> scene_capacity_field(const bj::object& o) {
    const auto capacity = i64_field(o, "capacity");
    if (!capacity ||
        *capacity < static_cast<std::int64_t>(scene::min_scene_capacity) ||
        *capacity > static_cast<std::int64_t>(scene::max_scene_capacity)) {
        return unexpected(err("cell.invalid_request", "capacity must be an integer 1..1024"));
    }
    return static_cast<std::uint32_t>(*capacity);
}

Result<std::uint64_t> scene_positive_u64_field(const bj::object& o, const char* key,
                                               const char* message) {
    const auto value = i64_field(o, key);
    if (!value || *value <= 0) {
        return unexpected(err("cell.invalid_request", message));
    }
    return static_cast<std::uint64_t>(*value);
}

Result<scene::SceneModerationAction> scene_moderation_action_field(const bj::object& o) {
    const auto text = string_field(o, "action");
    if (!text) {
        return unexpected(err("cell.invalid_request", "action must be a string"));
    }
    auto action = scene::scene_moderation_action_from_name(*text);
    if (!action) {
        return unexpected(err("cell.invalid_request", "action must be hide or restore"));
    }
    return *action;
}

Result<std::string> scene_moderation_reason_field(const bj::object& o) {
    const auto* value = field(o, "reason");
    if (value == nullptr || value->is_null()) return std::string{};
    if (!value->is_string()) {
        return unexpected(err("cell.invalid_request", "reason must be a string"));
    }
    const auto& text = value->as_string();
    std::string reason{text.c_str(), text.size()};
    if (!scene::valid_scene_moderation_reason(reason)) {
        return unexpected(err("cell.invalid_request",
                              "reason must be <= 200 UTF-8 bytes without control characters"));
    }
    return reason;
}

Result<std::int64_t> scene_retention_field(const bj::object& o) {
    const auto value = i64_field(o, "retention_ms");
    if (!value || !scene::valid_scene_message_retention_ms(*value)) {
        return unexpected(err("cell.invalid_request",
                              "retention_ms must be 0 or an integer 100..315360000000"));
    }
    return *value;
}

Result<std::uint64_t> scene_seq_path(const std::string_view text) {
    if (text.empty()) {
        return unexpected(err("cell.invalid_request", "seq must be a positive integer"));
    }
    std::uint64_t value = 0;
    const auto [ptr, ec] =
        std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value == 0 ||
        value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("cell.invalid_request", "seq must be a positive integer"));
    }
    return value;
}

Result<std::int64_t> scene_ttl_field(const bj::object& o) {
    const auto ttl = i64_field(o, "ttl_ms");
    if (!ttl || !scene::valid_scene_lease_ttl_ms(*ttl)) {
        return unexpected(err("cell.invalid_request",
                              "ttl_ms must be an integer 50..300000"));
    }
    return *ttl;
}

Result<scene::ScenePermissionMask> scene_permissions_field(const bj::object& o) {
    const auto mask = permission_mask_field(o, "permissions", true);
    if (!mask) return unexpected(mask.error());
    if (!scene::valid_scene_permission_mask(*mask)) {
        return unexpected(err("cell.invalid_request",
                              "permissions must be a non-zero scene permission mask (bits 0..2)"));
    }
    return *mask;
}

Result<std::vector<std::byte>> scene_body_hex_field(const bj::object& o) {
    const auto* value = field(o, "body_hex");
    if (value == nullptr || value->is_null()) {
        return unexpected(err("cell.invalid_request", "body_hex is required"));
    }
    if (!value->is_string()) {
        return unexpected(err("cell.invalid_request", "body_hex must be a string"));
    }
    const auto& text = value->as_string();
    if (text.size() % 2 != 0) {
        return unexpected(err("cell.invalid_request", "body_hex must have even length"));
    }
    if (text.size() / 2 > scene::max_scene_message_body_bytes) {
        return unexpected(err("cell.invalid_request", "body_hex exceeds 16384 bytes"));
    }
    const auto nib = [](const char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<std::byte> out;
    out.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = nib(text[i]);
        const int lo = nib(text[i + 1]);
        if (hi < 0 || lo < 0) {
            return unexpected(err("cell.invalid_request", "body_hex contains non-hex characters"));
        }
        out.push_back(static_cast<std::byte>((hi << 4) | lo));
    }
    return out;
}

// ── Strict model-task body members ───────────────────────────────────────────
// boost::json objects cannot retain duplicate member names, so a strict endpoint
// scans the raw object first. Only plain (unescaped) top-level names are accepted;
// values are skipped structurally and bj::parse still validates the actual syntax.
constexpr std::size_t kMaxModelTaskPromptBytes = 64 * 1024;
constexpr std::size_t kMaxModelTaskOutputBytes = 64 * 1024;

void skip_json_ws(const std::string_view body, std::size_t& p) {
    while (p < body.size()) {
        const char c = body[p];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        ++p;
    }
}

bool skip_json_string(const std::string_view body, std::size_t& p) {
    if (p >= body.size() || body[p] != '"') return false;
    ++p;
    while (p < body.size()) {
        const char c = body[p++];
        if (c == '"') return true;
        if (c == '\\') {
            if (p >= body.size()) return false;
            ++p; // Exact escape validity is left to the authoritative bj::parse.
            continue;
        }
        if (static_cast<unsigned char>(c) < 0x20) return false;
    }
    return false;
}

bool skip_json_value(const std::string_view body, std::size_t& p, const std::size_t depth) {
    if (depth > 64) return false;
    skip_json_ws(body, p);
    if (p >= body.size()) return false;
    if (body[p] == '"') return skip_json_string(body, p);
    if (body[p] == '{' || body[p] == '[') {
        const char close = body[p] == '{' ? '}' : ']';
        const bool object = body[p] == '{';
        ++p;
        skip_json_ws(body, p);
        if (p < body.size() && body[p] == close) {
            ++p;
            return true;
        }
        for (;;) {
            skip_json_ws(body, p);
            if (object) {
                if (!skip_json_string(body, p)) return false;
                skip_json_ws(body, p);
                if (p >= body.size() || body[p] != ':') return false;
                ++p;
            }
            if (!skip_json_value(body, p, depth + 1)) return false;
            skip_json_ws(body, p);
            if (p >= body.size()) return false;
            if (body[p] == ',') {
                ++p;
                continue;
            }
            if (body[p] == close) {
                ++p;
                return true;
            }
            return false;
        }
    }
    const std::size_t begin = p;
    while (p < body.size()) {
        const char c = body[p];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',' ||
            c == '}' || c == ']' || c == ':') {
            break;
        }
        ++p;
    }
    return p > begin;
}

bool plain_json_key(const std::string_view body, std::size_t& p, std::string& name) {
    if (p >= body.size() || body[p] != '"') return false;
    ++p;
    name.clear();
    while (p < body.size()) {
        const char c = body[p];
        if (c == '"') {
            ++p;
            return true;
        }
        // Escaped spellings are rejected rather than normalized into an allowed key.
        if (c == '\\') return false;
        if (static_cast<unsigned char>(c) < 0x20) return false;
        name.push_back(c);
        ++p;
    }
    return false;
}

Result<std::vector<std::string>> top_level_member_names(const std::string_view body) {
    std::size_t p = 0;
    skip_json_ws(body, p);
    if (p >= body.size() || body[p] != '{') {
        return unexpected(err("cell.invalid_request", "body must be a JSON object"));
    }
    ++p;
    skip_json_ws(body, p);
    std::vector<std::string> names;
    if (p < body.size() && body[p] == '}') {
        ++p;
    } else {
        for (;;) {
            skip_json_ws(body, p);
            std::string name;
            if (!plain_json_key(body, p, name)) {
                return unexpected(err("cell.invalid_request",
                                      "member names must be plain JSON strings"));
            }
            names.push_back(std::move(name));
            skip_json_ws(body, p);
            if (p >= body.size() || body[p] != ':') {
                return unexpected(err("cell.invalid_request", "malformed JSON object"));
            }
            ++p;
            if (!skip_json_value(body, p, 0)) {
                return unexpected(err("cell.invalid_request", "malformed JSON object"));
            }
            skip_json_ws(body, p);
            if (p >= body.size()) {
                return unexpected(err("cell.invalid_request", "malformed JSON object"));
            }
            if (body[p] == ',') {
                ++p;
                continue;
            }
            if (body[p] == '}') {
                ++p;
                break;
            }
            return unexpected(err("cell.invalid_request", "malformed JSON object"));
        }
    }
    skip_json_ws(body, p);
    if (p != body.size()) {
        return unexpected(err("cell.invalid_request", "trailing bytes after JSON object"));
    }
    return names;
}

const char* command_state_text(const cell::CommandState state) noexcept {
    switch (state) {
    case cell::CommandState::accepted: return "accepted";
    case cell::CommandState::running: return "running";
    case cell::CommandState::committed: return "committed";
    case cell::CommandState::denied: return "denied";
    case cell::CommandState::cancelled: return "cancelled";
    case cell::CommandState::failed: return "failed";
    }
    return "failed";
}

const char* task_state_text(const cell::TaskState state) noexcept {
    switch (state) {
    case cell::TaskState::ready: return "ready";
    case cell::TaskState::claimed: return "claimed";
    case cell::TaskState::dispatching: return "dispatching";
    case cell::TaskState::result: return "result";
    case cell::TaskState::unknown: return "unknown";
    case cell::TaskState::terminal: return "terminal";
    }
    return "terminal";
}

const char* durability_text(const cell::Durability level) noexcept {
    return level == cell::Durability::approved_replica_flush ? "approved_replica_flush" : "local_flush";
}

bj::object version_json(const cell::StreamVersion v) {
    return {{"head", v.head.value}, {"state", v.state.value},
            {"policy", v.policy.value}, {"acl", v.acl.value}};
}

bj::object evidence_json(const cell::CommitEvidence& e) {
    return {{"level", durability_text(e.level)},
            {"database_instance", e.database_instance},
            {"role_generation", e.role_generation.value},
            {"commit_position", e.commit_position}};
}

std::string cell_hex(std::span<const std::byte> bytes);

bj::object receipt_json(const cell::Receipt& r, const bool include_identity) {
    bj::object out{{"state", command_state_text(r.state)},
                   {"accepted_at_ms", r.accepted_at.value},
                   {"result_code", r.result_code},
                   {"reconciliation_pending", r.reconciliation_pending}};
    if (include_identity) {
        out["format"] = r.identity.format;
        out["tenant"] = r.identity.key.resource.tenant.str();
        out["stream"] = r.identity.key.resource.stream.str();
        out["principal"] = r.identity.key.principal.str();
        out["action"] = r.identity.key.action;
        out["command"] = r.identity.key.command.str();
        out["issuer_generation"] = r.identity.issuer_generation.value;
        out["issued_at_ms"] = r.identity.issued_at.value;
        out["admission_until_ms"] = r.identity.admission_until.value;
        out["authentication_hex"] = cell_hex(r.identity.authentication.bytes);
    }
    if (r.execution_deadline) out["execution_deadline_ms"] = r.execution_deadline->value;
    if (r.terminal_at) out["terminal_at_ms"] = r.terminal_at->value;
    if (r.retain_until) out["retain_until_ms"] = r.retain_until->value;
    if (r.result_version) out["version"] = version_json(*r.result_version);
    if (!r.result.empty()) {
        std::string hex;
        hex.reserve(r.result.size() * 2);
        for (const auto b : r.result) {
            const auto v = std::to_integer<unsigned>(b);
            hex.push_back("0123456789abcdef"[v >> 4]);
            hex.push_back("0123456789abcdef"[v & 0x0f]);
        }
        out["result_hex"] = std::move(hex);
    }
    return out;
}

std::string cell_hex(std::span<const std::byte> bytes) { return hex_bytes(bytes); }

// Identity authentication is a full 32-byte content id; accept only exact-width hex.
std::optional<ContentId> authentication_field(const bj::object& o) {
    const auto text = string_field(o, "authentication_hex");
    if (!text) return std::nullopt;
    if (text->size() != 64) return std::nullopt;
    const auto nib = [](const char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    ContentId id{};
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = nib((*text)[i * 2]);
        const int lo = nib((*text)[i * 2 + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        id.bytes[i] = static_cast<std::byte>((hi << 4) | lo);
    }
    return id;
}

unsigned status_for(const Error& e) {
    if (e.code == "cell.invalid" || e.code.starts_with("cell.invalid") || e.code == "cell.request_too_large" ||
        e.code.starts_with("cell_svc.text_task_") ||
        e.code.starts_with("world.invalid") || e.code == "world.codec_invalid" ||
        e.code == "world.grant_id_nil" || e.code == "world.canon_too_large" ||
        e.code.starts_with("scene.invalid") || e.code == "scene.id_nil") return 400;
    if (e.code == "cell.permission_denied" || e.code == "world.permission_denied" ||
        e.code == "world.delegation_denied" || e.code == "world.no_delegation_authority" ||
        e.code == "world.delegation_depth_exhausted" ||
        e.code == "scene.permission_denied") return 403;
    if (e.code == "cell.stream_missing" || e.code == "cell.task_missing" ||
        e.code == "cell.receipt_missing" || e.code == "world.not_found" ||
        e.code == "world.world_not_found" || e.code == "world.role_not_found" ||
        e.code == "world.grant_not_found" || e.code == "world.owner_missing" ||
        e.code == "world.owner_not_found" ||
        e.code == "scene.not_found" || e.code == "scene.scene_not_found" ||
        e.code == "scene.visitor_not_found" || e.code == "scene.grant_not_found" ||
        e.code == "scene.message_not_found") return 404;
    if (e.code == "cell.stream_exists" || e.code == "cell.identity_conflict" ||
        e.code == "cell.version_conflict" || e.code == "cell.lifecycle_denied" ||
        e.code == "cell.stale_owner" || e.code == "cell.claim_active" ||
        e.code == "cell.command_terminal" || e.code == "cell.command_in_flight" ||
        e.code == "cell.command_hold" ||
        e.code == "cell.stale_generation" || e.code == "cell.task_not_reclaimable" ||
        e.code == "world.world_exists" || e.code == "world.identity_conflict" ||
        e.code == "world.version_conflict" || e.code == "world.lifecycle_denied" ||
        e.code == "world.lifecycle_unchanged" || e.code == "world.last_owner" ||
        e.code == "world.owner_exists" || e.code == "world.role_exists" ||
        e.code == "world.grant_conflict" || e.code == "world.grant_exists" ||
        e.code == "world.grant_already_revoked" || e.code == "world.grant_parent_invalid" ||
        e.code == "world.role_immutable" || e.code == "world.grant_immutable" ||
        e.code == "world.role_revision_conflict" || e.code == "world.exists" ||
        e.code == "world.owner_immutable" || e.code == "world.immutable" ||
        e.code == "world.grant_cascade_required" || e.code == "world.truncate_denied" ||
        e.code == "world.role_revision_exhausted" ||
        e.code == "scene.exists" || e.code == "scene.scene_exists" ||
        e.code == "scene.version_conflict" || e.code == "scene.lifecycle_denied" ||
        e.code == "scene.lifecycle_unchanged" || e.code == "scene.visitor_exists" ||
        e.code == "scene.visitor_already_revoked" || e.code == "scene.capacity_exceeded" ||
        e.code == "scene.already_present" || e.code == "scene.not_present" ||
        e.code == "scene.stale_lease" || e.code == "scene.lease_expired" ||
        e.code == "scene.identity_conflict" || e.code == "scene.presence_required" ||
        e.code == "scene.visitor_immutable" || e.code == "scene.truncate_denied" ||
        e.code == "scene.scene_immutable" || e.code == "scene.participant_immutable" ||
        e.code == "scene.presence_immutable" || e.code == "scene.message_immutable" ||
        e.code == "scene.visitor_grant_immutable" ||
        e.code == "scene.moderation_conflict" ||
        e.code == "scene.revision_exhausted" ||
        e.code == "scene.governance_immutable") {
        return 409;
    }
    if (e.code == "world.read_limit_exceeded" || e.code == "world.output_too_large" ||
        e.code == "scene.read_limit_exceeded" || e.code == "scene.page_bound_invalid") {
        return 413;
    }
    if (e.code == "cell.retry_budget_exhausted" || e.code == "cell.receipt_capacity" ||
        e.code == "cell.commit_too_large" || e.code == "cell.admission_quota_exhausted" ||
        e.code == "world.retry_budget_exhausted" ||
        e.code.starts_with("world.retry") ||
        e.code == "scene.retry_budget_exhausted") return 429;
    if (e.code == "cell.schema_upgrade_required" ||
        e.code == "world.schema_upgrade_required" ||
        e.code == "scene.schema_upgrade_required") return 503;
    if (e.code.starts_with("memory.invalid") || e.code == "memory.review_invalid" ||
        e.code == "memory.invalid_command" || e.code == "memory.invalid_query" ||
        e.code == "memory.invalid_limit" || e.code == "memory.invalid_candidate_limit" ||
        e.code == "memory.visibility_limit_exceeded" ||
        e.code == "memory.lineage_unknown") return 400;
    if (e.code == "memory.permission_denied") return 403;
    if (e.code == "memory.context_expired") return 410;
    if (e.code == "memory.context_not_found") return 404;
    if (e.code == "memory.context_immutable") return 409;
    if (e.code == "memory.not_found" || e.code == "memory.review_target_missing" ||
        e.code == "memory.legacy_fingerprint_unknown" ||
        e.code == "memory.legacy_target_missing" ||
        e.code == "memory.share_not_found" ||
        e.code == "memory.forget_not_found") return 404;
    if (e.code == "memory.identity_conflict" || e.code == "memory.revision_conflict" ||
        e.code == "memory.review_candidate_conflict" ||
        e.code == "memory.review_overlay_conflict" ||
        e.code == "memory.legacy_binding_conflict" ||
        e.code == "memory.forget_conflict" ||
        e.code == "memory.forgotten_terminal" ||
        e.code == "memory.forget_immutable" ||
        e.code == "memory.share_already_revoked" ||
        e.code == "memory.share_immutable" ||
        e.code == "memory.retention_policy_immutable") return 409;
    if (e.code == "memory.unavailable" || e.code == "memory.schema_upgrade_required" ||
        e.code == "memory.index_stale" || e.code == "memory.vector_index_stale" ||
        e.code == "memory.embedding_unavailable" ||
        e.code == "memory.embedding_provider_rejected" ||
        e.code == "memory.embedding_invalid_response" ||
        e.code == "memory.pool_exhausted" ||
        e.code == "memory.storage_unavailable" || e.code == "memory.commit_unknown" ||
        e.code == "memory.timeout" || e.code == "memory.serialization_failure" ||
        e.code == "memory.storage_error" || e.code == "memory.constraint_violation") {
        return 503;
    }
    // ── F4 tenant budget ────────────────────────────────────────────────────
    if (e.code.starts_with("budget.invalid") || e.code == "budget.unknown_permission") {
        return 400;
    }
    if (e.code == "budget.permission_denied" || e.code == "budget.delegation_denied" ||
        e.code == "budget.no_delegation_authority" || e.code == "budget.owner_required") {
        return 403;
    }
    if (e.code == "budget.not_found" || e.code == "budget.period_not_found" ||
        e.code == "budget.node_not_found" || e.code == "budget.reservation_not_found" ||
        e.code == "budget.role_not_found" || e.code == "budget.grant_not_found" ||
        e.code == "budget.owner_not_found" || e.code == "budget.principal_not_found") {
        return 404;
    }
    if (e.code == "budget.identity_conflict" || e.code == "budget.stale_revision" ||
        e.code == "budget.revision_conflict" || e.code == "budget.insufficient_available" ||
        e.code == "budget.available_insufficient" || e.code == "budget.reservations_outstanding" ||
        e.code == "budget.next_period_missing" || e.code == "budget.amount_overflow" ||
        e.code == "budget.downgrade_exceeds_available" || e.code == "budget.node_overcommitted" ||
        e.code == "budget.period_exists" || e.code == "budget.period_closed" ||
        e.code == "budget.period_state_conflict" ||
        e.code == "budget.period_state_invalid" || e.code == "budget.period_revision_invalid" ||
        e.code == "budget.period_transition_denied" || e.code == "budget.period_immutable" ||
        e.code == "budget.node_immutable" || e.code == "budget.node_revision_invalid" ||
        e.code == "budget.node_parent_missing" || e.code == "budget.node_parent_invalid" ||
        e.code == "budget.entry_immutable" || e.code == "budget.entry_totals_invalid" ||
        e.code == "budget.entry_snapshot_mismatch" || e.code == "budget.entry_node_missing" ||
        e.code == "budget.reservation_conflict" || e.code == "budget.reservation_final" ||
        e.code == "budget.reservation_immutable" ||
        e.code == "budget.reservation_transition_denied" ||
        e.code == "budget.reservation_not_expirable" ||
        e.code == "budget.reservation_not_due" ||
        e.code == "budget.command_immutable" || e.code == "budget.owner_immutable" ||
        e.code == "budget.last_owner" || e.code == "budget.owner_exists" ||
        e.code == "budget.owner_missing" || e.code == "budget.role_immutable" ||
        e.code == "budget.role_revision_invalid" || e.code == "budget.role_exists" ||
        e.code == "budget.grant_immutable" || e.code == "budget.grant_parent_invalid" ||
        e.code == "budget.grant_cascade_required" || e.code == "budget.grant_conflict" ||
        e.code == "budget.grant_exists" || e.code == "budget.grant_already_revoked" ||
        e.code == "budget.truncate_denied" || e.code == "budget.replay_unavailable" ||
        e.code == "budget.policy_rejected" || e.code == "budget.constraint_violation") {
        return 409;
    }
    if (e.code == "budget.unavailable" || e.code == "budget.unsupported" ||
        e.code == "budget.schema_upgrade_required" || e.code == "budget.storage_unavailable" ||
        e.code == "budget.storage_error" || e.code == "budget.commit_unknown" ||
        e.code == "budget.pool_exhausted" || e.code == "budget.timeout" ||
        e.code == "budget.serialization_failure") {
        return 503;
    }
    // ── F5 persistent timeline / lineage ───────────────────────────────────
    if (e.code.starts_with("timeline.invalid") || e.code == "timeline.chain_invalid") {
        return 400;
    }
    if (e.code == "timeline.permission_denied" || e.code == "timeline.delegation_denied" ||
        e.code == "timeline.reader_denied") {
        return 403;
    }
    if (e.code == "timeline.not_found" || e.code == "timeline.session_not_found" ||
        e.code == "timeline.parent_not_found" || e.code == "timeline.source_not_found" ||
        e.code == "timeline.cutpoint_not_found" || e.code == "timeline.pin_not_found") {
        return 404;
    }
    if (e.code == "timeline.identity_conflict" || e.code == "timeline.watermark_invalid" ||
        e.code == "timeline.fork_offset_invalid" || e.code == "timeline.node_deep" ||
        e.code == "timeline.session_sealed" || e.code == "timeline.root_immutable" ||
        e.code == "timeline.session_exists" || e.code == "timeline.cutpoint_exists" ||
        e.code == "timeline.cutpoint_not_committed" ||
        e.code == "timeline.cutpoint_canon_mismatch" || e.code == "timeline.pin_exists" ||
        e.code == "timeline.pin_released" || e.code == "timeline.pin_immutable" ||
        e.code == "timeline.cutpoint_immutable" || e.code == "timeline.command_immutable" ||
        e.code == "timeline.replay_unavailable" || e.code == "timeline.truncate_denied" ||
        e.code == "timeline.cutpoint_expired" || e.code == "timeline.amount_overflow" ||
        e.code.starts_with("timeline.node_")) {
        return 409;
    }
    if (e.code == "timeline.unavailable" || e.code == "timeline.unsupported" ||
        e.code == "timeline.lineage_unavailable" ||
        e.code == "timeline.schema_upgrade_required" ||
        e.code == "timeline.storage_unavailable" || e.code == "timeline.storage_error" ||
        e.code == "timeline.commit_unknown" || e.code == "timeline.pool_exhausted" ||
        e.code == "timeline.timeout" || e.code == "timeline.serialization_failure") {
        return 503;
    }
    // ── Persistent director control plane ──────────────────────────────────
    if (e.code.starts_with("director.invalid")) return 400;
    if (e.code == "director.permission_denied") return 403;
    if (e.code == "director.world_not_found" || e.code == "director.session_not_found" ||
        e.code == "director.turn_not_found" ||
        e.code == "director.injection_not_found" ||
        e.code == "director.memory_translation_not_found" ||
        e.code == "director.batch_not_found") {
        return 404;
    }
    if (e.code == "director.identity_conflict" || e.code == "director.state_conflict" ||
        e.code == "director.not_paused" || e.code == "director.session_sealed" ||
        e.code == "director.lifecycle_denied" || e.code == "director.already_recalled" ||
        e.code == "director.target_not_committed" || e.code == "director.amount_overflow" ||
        e.code == "director.revision_exhausted" ||
        e.code == "director.injection_immutable" || e.code == "director.recall_immutable" ||
        e.code == "director.command_immutable" ||
        e.code == "director.state_delete_denied" || e.code == "director.state_immutable" ||
        e.code == "director.state_transition_invalid" ||
        e.code == "director.state_revision_invalid" ||
        e.code == "director.state_timestamp_invalid" ||
        e.code == "director.state_counter_invalid" || e.code == "director.truncate_denied" ||
        e.code == "director.replay_unavailable" || e.code == "director.policy_rejected" ||
        e.code == "director.constraint_violation" ||
        // F5+++ consumption cursor and injection recalls: forward-motion, seal and
        // append-only guard codes are conflicts, like the 0023 guard codes above.
        e.code == "director.cursor_behind" ||
        e.code == "director.cursor_not_advanced" ||
        e.code == "director.cursor_beyond_ledger" ||
        e.code == "director.cursor_rewind" ||
        e.code == "director.cursor_revision_invalid" ||
        e.code == "director.cursor_timestamp_invalid" ||
        e.code == "director.cursor_immutable" ||
        e.code == "director.cursor_delete_denied" ||
        e.code == "director.cursor_command_immutable" ||
        e.code == "director.cursor_truncate_denied" ||
        e.code == "director.injection_already_recalled" ||
        e.code == "director.injection_recall_immutable" ||
        e.code == "director.memory_translation_immutable" ||
        e.code == "director.memory_translation_initial_invalid" ||
        e.code == "director.memory_translation_transition_invalid" ||
        e.code == "director.memory_translation_timestamp_invalid" ||
        e.code == "director.memory_translation_applied_terminal" ||
        e.code == "director.memory_translation_delete_denied" ||
        e.code == "director.memory_translation_truncate_denied" ||
        e.code == "director.batch_immutable" ||
        e.code == "director.batch_delete_denied" ||
        e.code == "director.batch_truncate_denied" ||
        e.code == "director.batch_item_immutable" ||
        e.code == "director.batch_item_delete_denied" ||
        e.code == "director.batch_item_truncate_denied" ||
        e.code == "director.batch_item_invalid" ||
        e.code == "director.batch_incomplete" ||
        e.code == "director.autonomy_conflict" ||
        e.code == "director.autonomy_not_failed") {
        return 409;
    }
    if (e.code == "director.unavailable" || e.code == "director.unsupported" ||
        e.code == "director.schema_upgrade_required" ||
        e.code == "director.storage_unavailable" || e.code == "director.storage_error" ||
        e.code == "director.commit_unknown" || e.code == "director.pool_exhausted" ||
        e.code == "director.timeout" || e.code == "director.serialization_failure") {
        return 503;
    }
    // ── F4+ subscription / entitlement ledger ──────────────────────────────
    if (e.code.starts_with("entitlement.invalid")) return 400;
    if (e.code == "entitlement.permission_denied") return 403;
    if (e.code == "entitlement.subscription_not_found" ||
        e.code == "entitlement.translation_not_found" ||
        e.code == "entitlement.role_translation_not_found") {
        return 404;
    }
    if (e.code == "entitlement.identity_conflict" ||
        e.code == "entitlement.subscription_exists" ||
        e.code == "entitlement.subscription_state_conflict" ||
        e.code == "entitlement.amount_not_greater" ||
        e.code == "entitlement.amount_not_smaller" ||
        e.code == "entitlement.amount_overflow" ||
        e.code == "entitlement.state_conflict" ||
        e.code == "entitlement.subscription_immutable" ||
        e.code == "entitlement.subscription_initial_invalid" ||
        e.code == "entitlement.subscription_revision_invalid" ||
        e.code == "entitlement.subscription_progress_invalid" ||
        e.code == "entitlement.subscription_transition_invalid" ||
        e.code == "entitlement.subscription_timestamp_invalid" ||
        e.code == "entitlement.subscription_delete_denied" ||
        e.code == "entitlement.translation_immutable" ||
        e.code == "entitlement.translation_initial_invalid" ||
        e.code == "entitlement.translation_transition_invalid" ||
        e.code == "entitlement.translation_order_invalid" ||
        e.code == "entitlement.translation_state_conflict" ||
        e.code == "entitlement.translation_timestamp_invalid" ||
        e.code == "entitlement.translation_delete_denied" ||
        e.code == "entitlement.role_translation_immutable" ||
        e.code == "entitlement.role_translation_initial_invalid" ||
        e.code == "entitlement.role_translation_transition_invalid" ||
        e.code == "entitlement.role_translation_order_invalid" ||
        e.code == "entitlement.role_translation_state_conflict" ||
        e.code == "entitlement.role_translation_timestamp_invalid" ||
        e.code == "entitlement.role_translation_delete_denied" ||
        e.code == "entitlement.command_immutable" ||
        e.code == "entitlement.truncate_denied" ||
        e.code == "entitlement.replay_unavailable" ||
        e.code == "entitlement.policy_rejected" ||
        e.code == "entitlement.constraint_violation") {
        return 409;
    }
    if (e.code == "entitlement.unavailable" || e.code == "entitlement.unsupported" ||
        e.code == "entitlement.schema_upgrade_required" ||
        e.code == "entitlement.storage_unavailable" ||
        e.code == "entitlement.storage_error" || e.code == "entitlement.commit_unknown" ||
        e.code == "entitlement.pool_exhausted" || e.code == "entitlement.timeout" ||
        e.code == "entitlement.serialization_failure") {
        return 503;
    }
    return 503;
}

http::response<http::string_body> committed_response(const cell::Receipt& receipt,
                                                     const cell::StreamVersion version,
                                                     const cell::CommitEvidence& evidence,
                                                     const bool replayed, const unsigned status = 200) {
    bj::object body;
    body["state"] = "committed";
    body["replayed"] = replayed;
    body["tenant"] = receipt.identity.key.resource.tenant.str();
    body["stream"] = receipt.identity.key.resource.stream.str();
    body["version"] = version_json(version);
    body["evidence"] = evidence_json(evidence);
    body["receipt"] = receipt_json(receipt, true);
    return json_res(status, std::move(body));
}

// World command responses share the committed_response envelope and carry a uniform
// effect block whose kind-specific fields describe the applied mutation.
bj::object world_effect_json(const world::WorldCommandEffect& effect,
                             const PrincipalId* visitor_principal = nullptr) {
    bj::object out;
    const char* kind = "none";
    switch (effect.kind) {
    case world::WorldEffectKind::none: kind = "none"; break;
    case world::WorldEffectKind::role_published: kind = "role_published"; break;
    case world::WorldEffectKind::grant_issued: kind = "grant_issued"; break;
    case world::WorldEffectKind::grant_revoked: kind = "grant_revoked"; break;
    case world::WorldEffectKind::owner_added: kind = "owner_added"; break;
    case world::WorldEffectKind::owner_removed: kind = "owner_removed"; break;
    case world::WorldEffectKind::lifecycle_changed: kind = "lifecycle_changed"; break;
    case world::WorldEffectKind::scene_created: kind = "scene_created"; break;
    case world::WorldEffectKind::scene_updated: kind = "scene_updated"; break;
    case world::WorldEffectKind::scene_lifecycle_changed:
        kind = "scene_lifecycle_changed";
        break;
    case world::WorldEffectKind::scene_visitor_granted:
        kind = "scene_visitor_granted";
        break;
    case world::WorldEffectKind::scene_visitor_revoked:
        kind = "scene_visitor_revoked";
        break;
    }
    out["kind"] = kind;
    switch (effect.kind) {
    case world::WorldEffectKind::role_published:
        out["role"] = effect.role_name;
        out["revision"] = effect.role_revision;
        out["role_revision"] = effect.role_revision;
        break;
    case world::WorldEffectKind::grant_issued:
        out["grant"] = effect.grant_id.str();
        out["role"] = effect.role_name;
        out["revision"] = effect.role_revision;
        out["role_revision"] = effect.role_revision;
        if (effect.parent_grant_id) out["parent_grant"] = effect.parent_grant_id->str();
        out["delegation_depth"] = static_cast<std::uint64_t>(effect.delegation_depth);
        out["remaining_delegation"] =
            static_cast<std::uint64_t>(effect.remaining_delegation);
        break;
    case world::WorldEffectKind::grant_revoked:
        out["grant"] = effect.grant_id.str();
        out["cascaded_revocations"] = effect.cascaded_revocations;
        break;
    case world::WorldEffectKind::owner_added:
    case world::WorldEffectKind::owner_removed:
        break;
    case world::WorldEffectKind::lifecycle_changed:
        out["lifecycle"] = lifecycle_text(effect.lifecycle);
        break;
    case world::WorldEffectKind::scene_created:
    case world::WorldEffectKind::scene_updated:
        out["scene"] = effect.scene_id.str();
        out["title"] = effect.scene_title;
        out["capacity"] = static_cast<std::uint64_t>(effect.scene_capacity);
        out["revision"] = effect.scene_revision;
        out["lifecycle"] = lifecycle_text(effect.lifecycle);
        break;
    case world::WorldEffectKind::scene_lifecycle_changed:
        out["scene"] = effect.scene_id.str();
        if (!effect.scene_title.empty()) out["title"] = effect.scene_title;
        if (effect.scene_capacity != 0) {
            out["capacity"] = static_cast<std::uint64_t>(effect.scene_capacity);
        }
        if (effect.scene_revision != 0) out["revision"] = effect.scene_revision;
        out["lifecycle"] = lifecycle_text(effect.lifecycle);
        break;
    case world::WorldEffectKind::scene_visitor_granted:
    case world::WorldEffectKind::scene_visitor_revoked:
        out["scene"] = effect.scene_id.str();
        out["grant"] = effect.scene_grant_id.str();
        if (visitor_principal != nullptr && !visitor_principal->is_nil()) {
            out["principal"] = visitor_principal->str();
        }
        if (effect.scene_permissions != 0) {
            out["permissions"] = static_cast<std::uint64_t>(effect.scene_permissions);
        }
        if (effect.scene_expires_at) out["expires_at_ms"] = effect.scene_expires_at->value;
        break;
    case world::WorldEffectKind::none:
        break;
    }
    return out;
}

http::response<http::string_body> world_created_response(const CellWorldCreated& created) {
    bj::object body;
    body["state"] = "committed";
    body["replayed"] = created.replayed;
    body["tenant"] = created.key.tenant.str();
    body["world"] = created.key.world.str();
    body["stream"] = world::world_stream_id(created.key.world).str();
    body["version"] = version_json(created.version);
    body["evidence"] = evidence_json(created.evidence);
    body["receipt"] = receipt_json(created.receipt, true);
    return json_res(created.replayed ? 200 : 201, std::move(body));
}

http::response<http::string_body> world_command_response(
    const CellWorldCommandResult& result, const world::WorldKey& key,
    const unsigned status = 200, const PrincipalId* visitor_principal = nullptr) {
    bj::object body;
    body["state"] = "committed";
    body["replayed"] = result.replayed;
    body["tenant"] = key.tenant.str();
    body["world"] = key.world.str();
    body["stream"] = world::world_stream_id(key.world).str();
    body["version"] = version_json(result.version);
    body["evidence"] = evidence_json(result.evidence);
    body["receipt"] = receipt_json(result.receipt, true);
    body["effect"] = world_effect_json(result.effect, visitor_principal);
    return json_res(status, std::move(body));
}

// 202 means admitted (pending/terminal replay may be 200). The task block carries only
// the durable identity needed for later receipt/history reconciliation, never input.
http::response<http::string_body> model_task_response(const CellModelTaskAccepted& accepted) {
    bj::object body;
    body["state"] = command_state_text(accepted.receipt.state);
    body["replayed"] = accepted.replayed;
    body["tenant"] = accepted.receipt.identity.key.resource.tenant.str();
    body["stream"] = accepted.receipt.identity.key.resource.stream.str();
    body["evidence"] = evidence_json(accepted.evidence);
    body["receipt"] = receipt_json(accepted.receipt, true);
    if (accepted.task) {
        bj::object task;
        task["id"] = accepted.task->id.str();
        task["state"] = task_state_text(accepted.task->state);
        task["ready_at_ms"] = accepted.task->ready_at.value;
        task["generation"] = accepted.task->generation.value;
        task["attempt"] = accepted.task->attempt.value;
        if (accepted.task->execution_deadline) {
            task["execution_deadline_ms"] = accepted.task->execution_deadline->value;
        }
        if (accepted.task->ticket) task["ticket"] = accepted.task->ticket->str();
        body["task"] = std::move(task);
    }
    const bool terminal_replay =
        accepted.replayed && cell::is_terminal(accepted.receipt.state);
    return json_res(terminal_replay ? 200 : 202, std::move(body));
}

http::response<http::string_body> cancelled_response(const CellModelTaskCancelled& cancelled) {
    bj::object body;
    body["state"] = command_state_text(cancelled.receipt.state);
    body["replayed"] = cancelled.replayed;
    body["tenant"] = cancelled.receipt.identity.key.resource.tenant.str();
    body["stream"] = cancelled.receipt.identity.key.resource.stream.str();
    body["evidence"] = evidence_json(cancelled.evidence);
    body["receipt"] = receipt_json(cancelled.receipt, true);
    return json_res(200, std::move(body));
}

http::response<http::string_body> unknown_response(const cell::CommandKey& key,
                                                   const Error& reason) {
    bj::object body;
    body["state"] = "unknown";
    body["reconciliation_required"] = true;
    body["tenant"] = key.resource.tenant.str();
    body["stream"] = key.resource.stream.str();
    body["principal"] = key.principal.str();
    body["action"] = key.action;
    body["command"] = key.command.str();
    if (!reason.code.empty()) {
        bj::object detail;
        detail["code"] = reason.code;
        detail["message"] = reason.message;
        body["reason"] = std::move(detail);
    }
    return json_res(200, std::move(body));
}

// ── F2 scene / co-presence response helpers ─────────────────────────────────
bj::object scene_json(const scene::SceneView& view) {
    bj::object out;
    out["scene"] = view.key.scene.str();
    out["world"] = view.key.world.str();
    out["tenant"] = view.key.tenant.str();
    out["title"] = view.title;
    out["capacity"] = static_cast<std::uint64_t>(view.capacity);
    out["lifecycle"] = lifecycle_text(view.lifecycle);
    out["revision"] = view.revision;
    out["next_message_seq"] = view.next_message_seq;
    out["created_at_ms"] = view.created_at.value;
    out["created_by"] = view.created_by.str();
    out["updated_at_ms"] = view.updated_at.value;
    out["updated_by"] = view.updated_by.str();
    return out;
}

// Scalar query extraction is defined below; the scoped-memory scope helper uses it, so
// keep an explicit declaration instead of relying on definition order.
std::optional<std::string> query_text(std::string_view query, std::string_view key);

// ── F3 scoped-memory response helpers ───────────────────────────────────────
bj::object memory_scope_json(const memory::MemoryScope& scope) {
    bj::object out;
    out["tenant"] = scope.tenant.str();
    out["world"] = scope.world.str();
    out["owner"] = scope.owner.str();
    out["persona"] = scope.persona.str();
    out["session"] = scope.session.str();
    return out;
}

const char* memory_object_type_text(memory::MemoryObjectType type) {
    switch (type) {
        case memory::MemoryObjectType::entity: return "entity";
        case memory::MemoryObjectType::literal: return "literal";
        case memory::MemoryObjectType::time: return "time";
    }
    return "literal";
}

bj::object memory_structure_json(const memory::MemoryStructure& structure) {
    bj::object out;
    out["lexicon_version"] = structure.lexicon_version;
    out["subject"] = structure.subject;
    out["predicate"] = structure.predicate;
    out["object"] = structure.object;
    out["object_type"] = memory_object_type_text(structure.object_type);
    return out;
}

bj::object memory_revision_json(const memory::MemoryRevisionInput& revision) {
    bj::object out;
    out["kind"] = static_cast<std::uint64_t>(revision.kind);
    out["content"] = revision.content;
    if (revision.structure) out["structure"] = memory_structure_json(*revision.structure);
    out["valid_from_ms"] = revision.valid_from_ms;
    if (revision.valid_to_ms) out["valid_to_ms"] = *revision.valid_to_ms;
    out["observed_at_ms"] = revision.observed_at_ms;
    out["confidence"] = revision.confidence;
    out["importance"] = revision.importance;
    out["decay_half_life_ms"] = revision.decay_half_life_ms;
    out["source_seq"] = revision.source_seq;
    out["inducer_version"] = revision.inducer_version;
    return out;
}

bj::object memory_overlay_json(const memory::MemoryOverlayState& overlay,
                               memory::MemoryEffectiveState state) {
    bj::object out;
    out["revision"] = overlay.revision;
    out["base_candidate_revision"] = overlay.base_candidate_revision;
    out["op"] = memory::memory_overlay_op_name(overlay.last_op);
    out["deleted"] = overlay.deleted;
    if (overlay.edited_content) out["edited_content"] = *overlay.edited_content;
    else out["edited_content"] = nullptr;
    if (overlay.merge_target) out["merge_target"] = overlay.merge_target->str();
    else out["merge_target"] = nullptr;
    if (overlay.importance) out["importance"] = *overlay.importance;
    else out["importance"] = nullptr;
    out["effective_state"] = memory::memory_effective_state_name(state);
    return out;
}

bj::object memory_record_json(const memory::MemoryRecordView& view) {
    bj::object out = memory_scope_json(view.scope);
    out["memory"] = view.memory.str();
    out["candidate_revision"] = view.candidate_revision;
    out["overlay_revision"] = view.overlay.revision;
    out["overlay_base_revision"] = view.overlay.base_candidate_revision;
    out["effective_state"] = memory::memory_effective_state_name(view.effective_state);
    out["effective_content"] = view.effective_content;
    out["effective_importance"] = view.effective_importance;
    out["reviewed"] = view.reviewed;
    out["retention_state"] = memory::memory_retention_state_name(view.retention_state);
    out["revision"] = memory_revision_json(view.revision);
    out["overlay"] = memory_overlay_json(view.overlay, view.effective_state);
    return out;
}

bj::object memory_score_json(const memory::MemoryScoreBreakdown& score) {
    bj::object out;
    out["lexical_q16"] = score.lexical_q16;
    out["importance_q16"] = score.importance_q16;
    out["decay_factor_q16"] = score.decay_factor_q16;
    out["recency_q16"] = score.recency_q16;
    out["confidence_q16"] = score.confidence_q16;
    out["structure_q16"] = score.structure_q16;
    out["total_q16"] = score.total_q16;
    bj::array matched;
    for (const auto& term : score.matched_terms) {
        matched.push_back(bj::value{term});
    }
    out["matched_terms"] = std::move(matched);
    out["base_total_q16"] = score.base_total_q16;
    out["vector_q16"] = score.vector_q16;
    out["lexical_rank"] = score.lexical_rank;
    out["vector_rank"] = score.vector_rank;
    out["rrf_q16"] = score.rrf_q16;
    return out;
}

bj::object memory_hit_json(const memory::MemoryHit& hit) {
    bj::object out;
    out["memory"] = hit.memory.str();
    out["session"] = hit.scope.session.str();
    out["candidate_revision"] = hit.candidate_revision;
    out["overlay_revision"] = hit.overlay_revision;
    out["overlay_base_revision"] = hit.overlay_base_revision;
    out["content"] = hit.content;
    out["effective_importance"] = hit.effective_importance;
    out["state"] = memory::memory_effective_state_name(hit.state);
    out["reviewed"] = hit.reviewed;
    out["score"] = memory_score_json(hit.score);
    out["kind"] = memory::memory_kind_name(hit.kind);
    return out;
}

bj::object memory_stats_json(const memory::MemoryQueryStats& stats) {
    bj::object out;
    out["index_version"] = stats.index_version;
    out["watermark"] = stats.watermark;
    out["projection_lag"] = stats.projection_lag;
    out["visible_scopes"] = stats.visible_scopes;
    out["query_terms"] = stats.query_terms;
    out["candidates_considered"] = stats.candidates_considered;
    out["rejected_scope"] = stats.rejected_scope;
    out["rejected_lineage"] = stats.rejected_lineage;
    out["rejected_hidden"] = stats.rejected_hidden;
    out["rejected_temporal"] = stats.rejected_temporal;
    out["rejected_structure"] = stats.rejected_structure;
    out["rejected_retention"] = stats.rejected_retention;
    out["truncated"] = stats.truncated;
    out["rejected_kind"] = stats.rejected_kind;
    out["vector_coverage_q16"] = stats.vector_coverage_q16;
    out["vector_uncovered_docs"] = stats.vector_uncovered_docs;
    return out;
}

bj::object memory_recall_json(const memory::MemoryScope& scope,
                              const memory::MemoryRecallResult& result) {
    bj::object out = memory_scope_json(scope);
    out["state"] = "ok";
    bj::array hits;
    for (const auto& hit : result.hits) hits.push_back(memory_hit_json(hit));
    out["hits"] = std::move(hits);
    out["stats"] = memory_stats_json(result.stats);
    return out;
}

bj::object memory_retention_policy_json(const memory::MemoryRetentionPolicyView& policy) {
    bj::object out = memory_scope_json(policy.scope);
    out["revision"] = policy.revision;
    out["retention_ms"] = policy.retention_ms;
    if (policy.updated_by.is_nil()) out["updated_by"] = nullptr;
    else out["updated_by"] = policy.updated_by.str();
    if (policy.command.is_nil()) out["command"] = nullptr;
    else out["command"] = policy.command.str();
    out["updated_at_ms"] = policy.updated_at_ms;
    return out;
}

bj::object memory_forget_json(const memory::MemoryForgetView& forget) {
    bj::object out = memory_scope_json(forget.scope);
    out["memory"] = forget.memory.str();
    out["reason"] = forget.reason;
    out["actor"] = forget.actor.str();
    out["command"] = forget.command.str();
    out["forgotten_at_ms"] = forget.forgotten_at_ms;
    return out;
}

Result<memory::MemoryScope> memory_scope_from_body(const bj::object& body,
                                                    cell::TenantId tenant,
                                                    world::WorldId world,
                                                    PrincipalId owner) {
    auto persona = id_field<PrincipalId>(body, "persona");
    if (!persona || persona->is_nil()) {
        return unexpected(err("memory.invalid_scope",
                              "persona must be a non-nil ULID"));
    }
    auto session = id_field<SessionId>(body, "session");
    if (!session || session->is_nil()) {
        return unexpected(err("memory.invalid_scope",
                              "session must be a non-nil ULID"));
    }
    return memory::MemoryScope{tenant, world, owner, *persona, *session};
}

Result<memory::MemoryScope> memory_scope_from_query(std::string_view query,
                                                     cell::TenantId tenant,
                                                     world::WorldId world,
                                                     PrincipalId owner) {
    const auto persona_q = raw_query_param(query, "persona", 32);
    if (!persona_q.present) {
        return unexpected(err("memory.invalid_scope", "persona query parameter is required"));
    }
    const auto persona = persona_q.valid ? PrincipalId::from_string(persona_q.value)
                                         : std::optional<PrincipalId>{};
    if (!persona || persona->is_nil()) {
        return unexpected(err("memory.invalid_scope", "persona must be a non-nil ULID"));
    }
    const auto session_q = raw_query_param(query, "session", 32);
    if (!session_q.present) {
        return unexpected(err("memory.invalid_scope", "session query parameter is required"));
    }
    const auto session = session_q.valid ? SessionId::from_string(session_q.value)
                                         : std::optional<SessionId>{};
    if (!session || session->is_nil()) {
        return unexpected(err("memory.invalid_scope", "session must be a non-nil ULID"));
    }
    return memory::MemoryScope{tenant, world, owner, *persona, *session};
}

struct CrossOwnerQuery {
    PrincipalId owner;
    PrincipalId requester;
    std::optional<memory::MemoryShareId> share;
};

Result<CrossOwnerQuery> cross_owner_query(std::string_view query, PrincipalId caller) {
    PrincipalId owner = caller;
    const auto owner_q = raw_query_param(query, "owner", 32);
    if (owner_q.present) {
        const auto parsed = owner_q.valid ? PrincipalId::from_string(owner_q.value)
                                          : std::optional<PrincipalId>{};
        if (!parsed || parsed->is_nil()) {
            return unexpected(err("validation_failed", "owner must be a non-nil ULID"));
        }
        owner = *parsed;
    }
    std::optional<memory::MemoryShareId> share;
    const auto share_q = raw_query_param(query, "share", 32);
    if (share_q.present) {
        const auto parsed = share_q.valid
                                ? memory::MemoryShareId::from_string(share_q.value)
                                : std::optional<memory::MemoryShareId>{};
        if (!parsed || parsed->is_nil()) {
            return unexpected(err("validation_failed", "share must be a non-nil ULID"));
        }
        share = *parsed;
    }
    return CrossOwnerQuery{owner, caller, share};
}

bj::object memory_context_json(const memory::MemoryContextView& v) {
    bj::object out;
    const auto& h = v.header;
    out["context_id"] = h.context_id.str();
    out["binding_key"] = hex_bytes(h.binding_key.bytes);
    out["policy_digest"] = hex_bytes(h.policy_digest.bytes);
    out["context_digest"] = hex_bytes(h.context_digest.bytes);
    out["session"] = h.session.str();
    out["turn_seq"] = h.turn_seq;
    out["requester"] = h.requester.str();
    out["mode"] = memory::memory_recall_mode_name(h.mode);
    out["origin"] = memory::memory_context_origin_name(h.origin);
    out["policy_label"] = h.policy_label;
    out["query"] = h.query;
    out["item_count"] = h.item_count;
    out["pinned_item_count"] = v.pinned_item_count;
    out["redacted_count"] = v.redacted_count;
    out["created_at_ms"] = h.created_at_ms;
    out["expires_at_ms"] = h.expires_at_ms;
    out["wall_ms"] = v.wall_ms;
    out["replayed"] = v.replayed;
    bj::array items;
    for (const auto& item : v.items) {
        bj::object o;
        o["ordinal"] = item.ordinal;
        o["owner"] = item.scope.owner.str();
        o["persona"] = item.scope.persona.str();
        o["session"] = item.scope.session.str();
        o["memory"] = item.memory.str();
        o["candidate_revision"] = item.candidate_revision;
        o["overlay_revision"] = item.overlay_revision;
        o["share_grant"] = item.share_grant ? bj::value(item.share_grant->str())
                                            : bj::value(nullptr);
        o["content"] = item.content;
        bj::object score;
        score["total_q16"] = item.score.total_q16;
        score["base_total_q16"] = item.score.base_total_q16;
        score["vector_q16"] = item.score.vector_q16;
        score["rrf_q16"] = item.score.rrf_q16;
        o["score"] = std::move(score);
        items.push_back(std::move(o));
    }
    out["items"] = std::move(items);
    return out;
}

bj::object memory_share_json(const memory::MemoryShareGrant& g) {
    bj::object out;
    out["grant_id"] = g.grant.str();
    out["tenant"] = g.tenant.str();
    out["world"] = g.world.str();
    out["grantor"] = g.grantor.str();
    out["grantee"] = g.grantee.str();
    out["persona"] = g.persona.str();
    out["session"] = g.session ? bj::value(g.session->str()) : bj::value(nullptr);
    out["permissions"] = g.permissions;
    out["issued_at_ms"] = g.issued_at_ms;
    if (g.expires_at_ms) out["expires_at_ms"] = *g.expires_at_ms;
    else out["expires_at_ms"] = nullptr;
    if (g.revoked_at_ms) out["revoked_at_ms"] = *g.revoked_at_ms;
    else out["revoked_at_ms"] = nullptr;
    return out;
}

Result<memory::MemoryKind> memory_kind_field(const bj::object& body) {
    const auto* value = field(body, "kind");
    if (value == nullptr || value->is_null()) return memory::MemoryKind::fact;
    if (value->is_string()) {
        const std::string text{value->as_string().c_str(), value->as_string().size()};
        if (text == "fact") return memory::MemoryKind::fact;
        if (text == "summary") return memory::MemoryKind::summary;
        if (text == "episode") return memory::MemoryKind::episode;
        return unexpected(err("memory.invalid_kind", "kind must be fact, summary or episode"));
    }
    if (value->is_int64()) {
        const auto number = value->as_int64();
        if (number == 1) return memory::MemoryKind::fact;
        if (number == 2) return memory::MemoryKind::summary;
        if (number == 3) return memory::MemoryKind::episode;
    }
    return unexpected(err("memory.invalid_kind", "kind must be fact, summary or episode"));
}

Result<std::optional<memory::MemoryStructure>> memory_structure_field(
    const bj::object& body) {
    const auto* value = field(body, "structure");
    if (value == nullptr || value->is_null()) {
        return std::optional<memory::MemoryStructure>{};
    }
    if (!value->is_object()) {
        return unexpected(err("memory.invalid_structure", "structure must be an object"));
    }
    const auto& object = value->as_object();
    const auto lexicon = string_field(object, "lexicon_version");
    const auto subject = string_field(object, "subject");
    const auto predicate = string_field(object, "predicate");
    const auto object_value = string_field(object, "object");
    const auto object_type = string_field(object, "object_type");
    if (!lexicon || !subject || !predicate || !object_value || !object_type) {
        return unexpected(err("memory.invalid_structure",
                              "structure requires lexicon_version, subject, predicate, "
                              "object and object_type"));
    }
    memory::MemoryStructure structure;
    structure.lexicon_version = *lexicon;
    structure.subject = *subject;
    structure.predicate = *predicate;
    structure.object = *object_value;
    if (*object_type == "entity") structure.object_type = memory::MemoryObjectType::entity;
    else if (*object_type == "literal") structure.object_type = memory::MemoryObjectType::literal;
    else if (*object_type == "time") structure.object_type = memory::MemoryObjectType::time;
    else return unexpected(err("memory.invalid_structure",
                               "object_type must be entity, literal or time"));
    return std::optional<memory::MemoryStructure>{std::move(structure)};
}

Result<memory::MemoryOverlayOp> memory_overlay_op_field(const bj::object& body) {
    const auto value = string_field(body, "op");
    if (!value) return unexpected(err("memory.review_invalid", "op is required"));
    if (const auto op = memory::memory_overlay_op_from_name(*value)) return *op;
    return unexpected(err("memory.review_invalid", "unsupported overlay operation"));
}

std::optional<double> memory_number_field(const bj::object& body, const char* name) {
    const auto* value = field(body, name);
    if (value == nullptr || value->is_null() || (!value->is_double() && !value->is_int64() &&
                                                !value->is_uint64())) {
        return std::nullopt;
    }
    return value->to_number<double>();
}

bj::object scene_presence_json(const scene::ScenePresenceView& presence) {
    bj::object out;
    out["principal"] = presence.principal.str();
    out["generation"] = presence.generation;
    out["last_heartbeat_ms"] = presence.last_heartbeat_at.value;
    out["expires_at_ms"] = presence.expires_at.value;
    return out;
}

http::response<http::string_body> scene_presence_response(
    const scene::ScenePresenceResult& result) {
    bj::object body;
    body["state"] = "present";
    body["replayed"] = result.replayed;
    body["scene"] = result.presence.key.scene.str();
    body["world"] = result.presence.key.world.str();
    body["tenant"] = result.presence.key.tenant.str();
    body["principal"] = result.presence.principal.str();
    body["generation"] = result.presence.generation;
    body["last_heartbeat_ms"] = result.presence.last_heartbeat_at.value;
    body["expires_at_ms"] = result.presence.expires_at.value;
    return json_res(200, std::move(body));
}

http::response<http::string_body> scene_leave_response(
    const scene::SceneLeaveResult& result, const scene::SceneKey& key,
    const PrincipalId& principal) {
    bj::object body;
    body["state"] = "left";
    body["replayed"] = result.replayed;
    body["scene"] = key.scene.str();
    body["world"] = key.world.str();
    body["tenant"] = key.tenant.str();
    body["principal"] = principal.str();
    return json_res(200, std::move(body));
}

bj::object scene_message_json(const scene::SceneMessageView& message) {
    bj::object out;
    out["id"] = message.id.str();
    out["seq"] = message.seq;
    out["sender"] = message.sender.str();
    out["body_hex"] = cell_hex(
        std::span<const std::byte>{message.body.data(), message.body.size()});
    out["created_at_ms"] = message.created_at.value;
    out["state"] = scene::scene_message_state_name(message.state);
    return out;
}

bj::object scene_moderation_json(const scene::SceneMessageModerationView& event) {
    bj::object out;
    out["seq"] = event.seq;
    out["revision"] = event.revision;
    out["action"] = scene::scene_moderation_action_name(event.action);
    out["state"] = scene::scene_message_state_name(event.state);
    out["reason"] = event.reason;
    out["actor"] = event.actor.str();
    out["command"] = event.command.str();
    out["created_at_ms"] = event.created_at.value;
    return out;
}

http::response<http::string_body> scene_message_response(
    const scene::SceneMessageResult& result) {
    bj::object body;
    body["state"] = "recorded";
    body["replayed"] = result.replayed;
    body["scene"] = result.message.key.scene.str();
    body["world"] = result.message.key.world.str();
    body["tenant"] = result.message.key.tenant.str();
    body["message"] = scene_message_json(result.message);
    return json_res(200, std::move(body));
}

std::optional<std::uint64_t> query_u64(const std::string_view query, const std::string_view key) {
    const std::string needle = std::string{key} + "=";
    std::size_t pos = 0;
    while ((pos = query.find(needle, pos)) != std::string_view::npos) {
        const bool clean_head = pos == 0 || query[pos - 1] == '&';
        pos += needle.size();
        if (!clean_head) continue;
        std::uint64_t value = 0;
        const auto res = std::from_chars(query.data() + pos,
                                         query.data() + query.size(), value);
        if (res.ec == std::errc()) return value;
        return std::nullopt;
    }
    return std::nullopt;
}

struct QueryU64 {
    bool present{};
    bool valid{};
    std::uint64_t value{};
};

QueryU64 query_u64_checked(const std::string_view query, const std::string_view key) {
    const std::string needle = std::string{key} + "=";
    std::size_t pos = 0;
    while ((pos = query.find(needle, pos)) != std::string_view::npos) {
        const bool clean_head = pos == 0 || query[pos - 1] == '&';
        const std::size_t begin = pos + needle.size();
        pos = begin;
        if (!clean_head) continue;
        const std::size_t end = query.find('&', begin);
        const auto text =
            query.substr(begin, end == std::string_view::npos ? std::string_view::npos
                                                              : end - begin);
        if (text.empty()) return QueryU64{true, false, 0};
        std::uint64_t value = 0;
        const auto res = std::from_chars(text.data(), text.data() + text.size(), value);
        if (res.ec == std::errc{} && res.ptr == text.data() + text.size()) {
            return QueryU64{true, true, value};
        }
        return QueryU64{true, false, 0};
    }
    return QueryU64{};
}

// Scalar query extraction for ULID path adjuncts (persona/session). ULID text is ASCII
// alphanumeric, so no percent-decoding is needed or accepted here.
std::optional<std::string> query_text(const std::string_view query, const std::string_view key) {
    const std::string needle = std::string{key} + "=";
    std::size_t pos = 0;
    while ((pos = query.find(needle, pos)) != std::string_view::npos) {
        const bool clean_head = pos == 0 || query[pos - 1] == '&';
        const std::size_t begin = pos + needle.size();
        if (!clean_head) {
            pos = begin;
            continue;
        }
        const std::size_t end = query.find('&', begin);
        const auto text = query.substr(begin, end == std::string_view::npos
                                                  ? std::string_view::npos
                                                  : end - begin);
        if (text.empty() || text.size() > 128) return std::nullopt;
        return std::string{text};
    }
    return std::nullopt;
}

// ── F4 tenant budget request helpers ───────────────────────────────────────
// Unit and period are path/query scalars, never JSON-encoded, so no decoding applies.
Result<std::string> budget_unit_path(const std::string_view text) {
    if (!budget::valid_budget_unit(text)) {
        return unexpected(err("budget.invalid_unit",
                              "unit must be 1..64 bytes of [a-z0-9_.-] starting alphanumeric"));
    }
    return std::string{text};
}

Result<std::uint64_t> budget_period_path(const std::string_view text) {
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || parsed.ec != std::errc{} ||
        parsed.ptr != text.data() + text.size() || value == 0 ||
        value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("budget.invalid_period_no",
                              "period must be a positive integer"));
    }
    return value;
}

Result<std::uint64_t> budget_period_field(const bj::object& body) {
    const auto value = i64_field(body, "period_no");
    if (!value || *value <= 0) {
        return unexpected(err("budget.invalid_period_no",
                              "period_no must be a positive integer"));
    }
    return static_cast<std::uint64_t>(*value);
}

Result<std::int64_t> budget_integer_field(const bj::object& body, const char* key) {
    const auto* value = field(body, key);
    if (value == nullptr || value->is_null()) {
        return unexpected(err("budget.invalid_input", std::string{key} + " is required"));
    }
    const auto parsed = i64_field(body, key);
    if (!parsed) {
        return unexpected(err("budget.invalid_input",
                              std::string{key} + " must be an integer"));
    }
    return *parsed;
}

Result<budget::BudgetNodeRef> budget_child_field(const bj::object& body) {
    const auto* value = field(body, "child");
    if (value == nullptr || !value->is_object()) {
        return unexpected(err("budget.invalid_node_ref", "child must be an object"));
    }
    const auto& child = value->as_object();
    const auto kind_text = string_field(child, "kind");
    if (!kind_text) {
        return unexpected(err("budget.invalid_node_ref", "child.kind is required"));
    }
    const auto kind = budget::budget_node_kind_from_name(*kind_text);
    if (!kind) {
        return unexpected(err("budget.invalid_node_ref",
                              "child.kind must be tenant, world, principal or partition"));
    }
    budget::BudgetNodeRef ref;
    ref.kind = *kind;
    switch (*kind) {
    case budget::BudgetNodeKind::tenant:
        return ref;
    case budget::BudgetNodeKind::world: {
        const auto world = id_field<world::WorldId>(child, "world");
        if (!world || world->is_nil()) {
            return unexpected(err("budget.invalid_node_ref",
                                  "child.world must be a non-nil ULID"));
        }
        ref.world = *world;
        return ref;
    }
    case budget::BudgetNodeKind::principal: {
        const auto principal = id_field<PrincipalId>(child, "principal");
        if (!principal || principal->is_nil()) {
            return unexpected(err("budget.invalid_node_ref",
                                  "child.principal must be a non-nil ULID"));
        }
        ref.principal = *principal;
        return ref;
    }
    case budget::BudgetNodeKind::partition: {
        const auto partition = i64_field(child, "partition");
        if (!partition || *partition < 0 ||
            *partition >= static_cast<std::int64_t>(cell::virtual_partition_count)) {
            return unexpected(err("budget.invalid_node_ref",
                                  "child.partition must be an in-range partition id"));
        }
        ref.partition_id = static_cast<std::int32_t>(*partition);
        return ref;
    }
    }
    return unexpected(err("budget.invalid_node_ref", "child.kind is unknown"));
}

Result<std::string> budget_role_name_field(const bj::object& body) {
    const auto role = string_field(body, "role_name");
    if (!role || !budget::valid_budget_role_name(*role)) {
        return unexpected(err("budget.invalid_role_name",
                              "role_name must be a valid lowercase name (1..64 bytes, not owner)"));
    }
    return *role;
}

Result<budget::BudgetCarryoverPolicy> budget_carryover_field(const bj::object& body) {
    const auto text = string_field(body, "carryover_policy");
    if (!text) return budget::BudgetCarryoverPolicy::none;
    if (const auto policy = budget::budget_carryover_policy_from_name(*text)) return *policy;
    return unexpected(err("budget.invalid_carryover_policy",
                          "carryover_policy must be none or carry"));
}

// ── F4 tenant budget response helpers ──────────────────────────────────────
bj::object budget_period_json(const budget::BudgetPeriodView& period) {
    bj::object out;
    out["unit"] = period.unit;
    out["period_no"] = period.period_no;
    out["period"] = period.period_id.str();
    out["state"] = budget::budget_period_state_name(period.state);
    out["carryover_policy"] = budget::budget_carryover_policy_name(period.carryover_policy);
    out["starts_at_ms"] = period.starts_at_ms;
    out["ends_at_ms"] = period.ends_at_ms;
    out["carry_in_amount"] = period.carry_in_amount;
    out["revision"] = period.revision;
    out["created_at_ms"] = period.created_at_ms;
    if (period.closed_at_ms) out["closed_at_ms"] = *period.closed_at_ms;
    return out;
}

bj::object budget_node_json(const budget::BudgetNodeView& node) {
    bj::object out;
    out["node_id"] = node.node_id.str();
    out["tenant"] = node.tenant.str();
    out["unit"] = node.unit;
    out["period_no"] = node.period_no;
    out["kind"] = budget::budget_node_kind_name(node.kind);
    if (node.parent_node) out["parent"] = node.parent_node->str();
    if (node.world) out["world"] = node.world->str();
    if (node.principal) out["principal"] = node.principal->str();
    if (node.partition_id) out["partition"] = *node.partition_id;
    out["limit"] = node.limit_amount;
    out["allocated"] = node.allocated_out;
    out["consumed"] = node.consumed;
    out["reserved"] = node.reserved;
    out["available"] = budget::budget_node_available(node);
    out["revision"] = node.revision;
    out["created_at_ms"] = node.created_at_ms;
    out["updated_at_ms"] = node.updated_at_ms;
    return out;
}

bj::object budget_entry_json(const budget::BudgetEntry& entry) {
    bj::object out;
    out["entry_id"] = entry.entry_id.str();
    out["node_id"] = entry.node_id.str();
    out["kind"] = budget::budget_entry_kind_name(entry.kind);
    out["amount"] = entry.amount;
    out["limit_delta"] = entry.limit_delta;
    out["allocated_delta"] = entry.allocated_out_delta;
    out["consumed_delta"] = entry.consumed_delta;
    out["reserved_delta"] = entry.reserved_delta;
    out["limit_after"] = entry.limit_after;
    out["allocated_after"] = entry.allocated_after;
    out["consumed_after"] = entry.consumed_after;
    out["reserved_after"] = entry.reserved_after;
    out["command"] = entry.command.str();
    out["actor"] = entry.actor.str();
    out["at_ms"] = entry.at_ms;
    return out;
}

bj::object budget_reservation_json(const budget::BudgetReservation& reservation) {
    bj::object out;
    out["reservation_id"] = reservation.reservation_id.str();
    out["node_id"] = reservation.node_id.str();
    out["amount"] = reservation.amount;
    if (reservation.settled_amount) out["settled_amount"] = *reservation.settled_amount;
    else out["settled_amount"] = nullptr;
    out["state"] = budget::budget_reservation_state_name(reservation.state);
    out["command"] = reservation.command.str();
    out["actor"] = reservation.actor.str();
    out["created_at_ms"] = reservation.created_at_ms;
    out["updated_at_ms"] = reservation.updated_at_ms;
    if (reservation.expires_at_ms) out["expires_at_ms"] = *reservation.expires_at_ms;
    else out["expires_at_ms"] = nullptr;
    out["expiry_policy"] = budget::budget_expiry_policy_name(reservation.expiry_policy);
    return out;
}

bj::object budget_role_json(const budget::BudgetRoleView& role) {
    bj::object out;
    out["role_name"] = role.role_name;
    out["revision"] = role.revision;
    out["permissions"] = static_cast<std::uint64_t>(role.permissions);
    out["max_delegation_depth"] = static_cast<std::uint64_t>(role.max_delegation_depth);
    out["created_at_ms"] = role.created_at_ms;
    return out;
}

bj::object budget_grant_json(const budget::BudgetGrantView& grant) {
    bj::object out;
    out["grant_id"] = grant.grant_id.str();
    out["principal"] = grant.principal.str();
    out["role_name"] = grant.role_name;
    out["role_revision"] = grant.role_revision;
    out["extra_permissions"] = static_cast<std::uint64_t>(grant.extra_permissions);
    out["effective_permissions"] = static_cast<std::uint64_t>(grant.effective_permissions);
    if (grant.parent_grant) out["parent_grant"] = grant.parent_grant->str();
    else out["parent_grant"] = nullptr;
    out["depth"] = static_cast<std::uint64_t>(grant.depth);
    out["remaining_depth"] = static_cast<std::uint64_t>(grant.remaining_depth);
    out["issuer"] = grant.issuer.str();
    out["command"] = grant.command.str();
    out["issued_at_ms"] = grant.issued_at_ms;
    if (grant.expires_at_ms) out["expires_at_ms"] = *grant.expires_at_ms;
    else out["expires_at_ms"] = nullptr;
    if (grant.revoked_at_ms) out["revoked_at_ms"] = *grant.revoked_at_ms;
    else out["revoked_at_ms"] = nullptr;
    return out;
}

bj::object budget_owner_json(const budget::BudgetOwnerView& owner) {
    bj::object out;
    out["principal"] = owner.principal.str();
    out["added_by"] = owner.added_by.str();
    out["added_at_ms"] = owner.added_at_ms;
    return out;
}

bj::object budget_usage_json(const budget::BudgetUsageView& usage) {
    bj::object out;
    out["period"] = budget_period_json(usage.period);
    out["node"] = budget_node_json(usage.node);
    bj::array totals;
    for (const auto& total : usage.entry_totals) {
        bj::object item;
        item["kind"] = budget::budget_entry_kind_name(total.kind);
        item["count"] = total.count;
        item["amount"] = total.amount;
        totals.push_back(std::move(item));
    }
    out["entry_totals"] = std::move(totals);
    out["entries_scanned"] = usage.entries_scanned;
    out["reconciled"] = usage.reconciled;
    return out;
}

bj::object budget_period_report_json(const budget::BudgetPeriodReport& report) {
    bj::object out;
    out["unit"] = report.unit;
    out["period_no"] = report.period_no;
    out["state"] = budget::budget_period_state_name(report.state);
    out["revision"] = report.revision;
    out["node_count"] = report.node_count;
    out["limit_total"] = report.limit_total;
    out["allocated_total"] = report.allocated_total;
    out["consumed_total"] = report.consumed_total;
    out["reserved_total"] = report.reserved_total;
    out["available_total"] = report.available_total;
    bj::array totals;
    for (const auto& total : report.entry_totals) {
        bj::object item;
        item["kind"] = budget::budget_entry_kind_name(total.kind);
        item["count"] = total.count;
        item["amount"] = total.amount;
        totals.push_back(std::move(item));
    }
    out["entry_totals"] = std::move(totals);
    out["entries_scanned"] = report.entries_scanned;
    out["reconciled"] = report.reconciled;
    return out;
}

bj::object budget_effect_json(const budget::BudgetPeriodView& period,
                             const budget::BudgetNodeView* root) {
    bj::object out = budget_period_json(period);
    if (root != nullptr) out["root"] = budget_node_json(*root);
    return out;
}

http::response<http::string_body> budget_command_response(const char* state,
                                                          const bool replayed,
                                                          cell::TenantId tenant,
                                                          bj::object effect,
                                                          const unsigned status = 200) {
    bj::object body;
    body["state"] = state;
    body["replayed"] = replayed;
    body["tenant"] = tenant.str();
    body["effect"] = std::move(effect);
    return json_res(status, std::move(body));
}

// ── F5 persistent timeline request helpers ─────────────────────────────────
// The world comes from the path and the tenant from the assembly; neither is ever read
// from a body/query. Session/cutpoint/pin segments are ULIDs; no percent-decoding applies.
Result<SessionId> timeline_session_path(const std::string_view text) {
    return parse_path_id<SessionId>(text, "session");
}

Result<timeline::TimelineCutId> timeline_cut_path(const std::string_view text) {
    return parse_path_id<timeline::TimelineCutId>(text, "cutpoint");
}

Result<timeline::TimelinePinId> timeline_pin_path(const std::string_view text) {
    return parse_path_id<timeline::TimelinePinId>(text, "retention pin");
}

// Explicit timestamps/watermarks are non-negative integers. Absence stays distinguishable
// from an invalid value so a malformed body is a 400, never a silent default.
Result<std::uint64_t> timeline_u64_field(const bj::object& body, const char* key) {
    const auto* value = field(body, key);
    if (value == nullptr || value->is_null()) {
        return unexpected(err("timeline.invalid_request",
                              std::string{key} + " is required"));
    }
    const auto parsed = i64_field(body, key);
    if (!parsed || *parsed < 0) {
        return unexpected(err("timeline.invalid_request",
                              std::string{key} + " must be a non-negative integer"));
    }
    return static_cast<std::uint64_t>(*parsed);
}

Result<std::optional<std::uint64_t>> timeline_optional_u64_field(const bj::object& body,
                                                                 const char* key) {
    const auto* value = field(body, key);
    if (value == nullptr || value->is_null()) return std::optional<std::uint64_t>{};
    const auto parsed = i64_field(body, key);
    if (!parsed || *parsed < 0) {
        return unexpected(err("timeline.invalid_request",
                              std::string{key} + " must be a non-negative integer"));
    }
    return std::optional<std::uint64_t>{static_cast<std::uint64_t>(*parsed)};
}

Result<std::optional<bool>> timeline_bool_field(const bj::object& body, const char* key) {
    const auto* value = field(body, key);
    if (value == nullptr || value->is_null()) return std::optional<bool>{};
    if (!value->is_bool()) {
        return unexpected(err("timeline.invalid_request",
                              std::string{key} + " must be a boolean"));
    }
    return std::optional<bool>{value->as_bool()};
}

Result<std::optional<SessionId>> timeline_session_field(const bj::object& body,
                                                        const char* key) {
    const auto* value = field(body, key);
    if (value == nullptr || value->is_null()) return std::optional<SessionId>{};
    const auto parsed = id_field<SessionId>(body, key);
    if (!parsed || parsed->is_nil()) {
        return unexpected(err("timeline.invalid_session",
                              std::string{key} + " must be a non-nil ULID"));
    }
    return std::optional<SessionId>{*parsed};
}

// ── F5 persistent timeline response helpers ────────────────────────────────
bj::object timeline_node_json(const timeline::TimelineNode& node) {
    bj::object out;
    out["session"] = node.session.str();
    if (node.parent) out["parent"] = node.parent->str();
    else out["parent"] = nullptr;
    out["fork_offset"] = node.fork_offset;
    out["canon"] = node.canon.str();
    out["committed_seq"] = node.committed_seq;
    out["depth"] = static_cast<std::uint64_t>(node.depth);
    out["sandbox"] = node.sandbox;
    out["sealed"] = node.sealed;
    out["state"] = timeline::timeline_node_state_name(timeline::timeline_node_state(node));
    out["revision"] = node.revision;
    out["created_at_ms"] = node.created_at_ms;
    out["updated_at_ms"] = node.updated_at_ms;
    return out;
}

bj::object timeline_cutpoint_json(const timeline::TimelineCutpoint& cutpoint) {
    bj::object out;
    out["cut_id"] = cutpoint.cut_id.str();
    out["session"] = cutpoint.session.str();
    out["cut_seq"] = cutpoint.cut_seq;
    out["canon"] = cutpoint.canon.str();
    out["schema_version"] = static_cast<std::uint64_t>(cutpoint.schema_version);
    out["digest"] = cell_hex(cutpoint.digest.bytes);
    out["pin_count"] = cutpoint.pin_count;
    out["retention_ms"] = cutpoint.retention_ms;
    if (cutpoint.expires_at_ms) out["expires_at_ms"] = *cutpoint.expires_at_ms;
    else out["expires_at_ms"] = nullptr;
    out["state"] = timeline::timeline_cutpoint_state_name(cutpoint.state);
    out["created_at_ms"] = cutpoint.created_at_ms;
    return out;
}

http::response<http::string_body> timeline_command_response(const char* state,
                                                            const bool replayed,
                                                            cell::TenantId tenant,
                                                            world::WorldId world,
                                                            bj::object effect,
                                                            const unsigned status = 200) {
    bj::object body;
    body["state"] = state;
    body["replayed"] = replayed;
    body["tenant"] = tenant.str();
    body["world"] = world.str();
    body["effect"] = std::move(effect);
    return json_res(status, std::move(body));
}

// GET responses share the same state/tenant/world envelope; the payload key differs by
// resource so a list is never confused with a single view.
http::response<http::string_body> timeline_state_response(cell::TenantId tenant,
                                                          world::WorldId world,
                                                          bj::object payload) {
    bj::object body = std::move(payload);
    body["state"] = "ok";
    body["tenant"] = tenant.str();
    body["world"] = world.str();
    return json_res(200, std::move(body));
}

// ── Persistent director request/response helpers ────────────────────────────
Result<director::DirectorMode> director_pause_mode_field(const bj::object& body) {
    const auto mode = string_field(body, "mode");
    if (!mode) {
        return unexpected(err("director.invalid_mode",
                              "mode must be autonomy or full"));
    }
    if (*mode == "autonomy") return director::DirectorMode::paused_autonomy;
    if (*mode == "full") return director::DirectorMode::paused_full;
    return unexpected(err("director.invalid_mode", "mode must be autonomy or full"));
}

Result<std::optional<director::DirectorInjectionKind>> director_kind_field(
    const bj::object& body) {
    const auto* value = field(body, "kind");
    if (value == nullptr || value->is_null()) {
        return std::optional<director::DirectorInjectionKind>{};
    }
    const auto text = string_field(body, "kind");
    if (!text) {
        return unexpected(err("director.invalid_kind",
                              "kind must be narration or ambient"));
    }
    const auto kind = director::director_injection_kind_from_name(*text);
    if (!kind) {
        return unexpected(err("director.invalid_kind",
                              "kind must be narration or ambient"));
    }
    return std::optional<director::DirectorInjectionKind>{*kind};
}

Result<std::uint64_t> director_u64_field(const bj::object& body, const char* key) {
    const auto* value = field(body, key);
    if (value == nullptr || value->is_null()) {
        return unexpected(err("director.invalid_request",
                              std::string{key} + " is required"));
    }
    const auto parsed = i64_field(body, key);
    if (!parsed || *parsed < 0) {
        return unexpected(err("director.invalid_request",
                              std::string{key} + " must be a non-negative integer"));
    }
    return static_cast<std::uint64_t>(*parsed);
}

// JSON `rate` is a decimal number in 0.25..16; the persisted/digested value is exact
// Q16.16. Integer JSON values are converted without going through a double first.
Result<std::uint32_t> director_rate_q16_field(const bj::object& body, const char* key) {
    const auto* value = field(body, key);
    if (value == nullptr || value->is_null()) {
        return unexpected(err("director.invalid_rate", "rate is required"));
    }
    long double scaled = 0.0L;
    if (value->is_int64()) {
        const auto raw = value->as_int64();
        if (raw < 0 || raw > 16) {
            return unexpected(err("director.invalid_rate",
                                  "rate must be within 0.25..16"));
        }
        scaled = static_cast<long double>(raw) * 65536.0L;
    } else if (value->is_uint64()) {
        const auto raw = value->as_uint64();
        if (raw > 16) {
            return unexpected(err("director.invalid_rate",
                                  "rate must be within 0.25..16"));
        }
        scaled = static_cast<long double>(raw) * 65536.0L;
    } else if (value->is_double()) {
        const double raw = value->as_double();
        if (!std::isfinite(raw) || raw < 0.25 || raw > 16.0) {
            return unexpected(err("director.invalid_rate",
                                  "rate must be within 0.25..16"));
        }
        scaled = static_cast<long double>(raw) * 65536.0L;
    } else {
        return unexpected(err("director.invalid_rate", "rate must be a number"));
    }
    const auto rounded = std::llround(scaled);
    if (rounded < static_cast<long long>(director::director_min_rate_q16) ||
        rounded > static_cast<long long>(director::director_max_rate_q16)) {
        return unexpected(err("director.invalid_rate", "rate must be within 0.25..16"));
    }
    return static_cast<std::uint32_t>(rounded);
}

bj::object director_state_json(const director::DirectorState& state) {
    bj::object out;
    out["session"] = state.session.str();
    out["mode"] = director::director_mode_name(state.mode);
    out["rate"] = static_cast<double>(state.rate_q16) / 65536.0;
    out["rate_q16"] = static_cast<std::uint64_t>(state.rate_q16);
    out["steps_issued"] = state.steps_issued;
    out["injections_total"] = state.injections_total;
    out["recalls_total"] = state.recalls_total;
    out["revision"] = state.revision;
    out["initialized"] = state.initialized;
    if (state.created_at_ms) out["created_at_ms"] = *state.created_at_ms;
    else out["created_at_ms"] = nullptr;
    if (state.updated_at_ms) out["updated_at_ms"] = *state.updated_at_ms;
    else out["updated_at_ms"] = nullptr;
    return out;
}

bj::object director_injection_json(const director::DirectorInjection& injection) {
    bj::object out;
    out["injection_id"] = injection.injection_id.str();
    out["seq"] = injection.seq;
    out["kind"] = director::director_injection_kind_name(injection.kind);
    out["text"] = injection.text;
    out["actor"] = injection.actor.str();
    out["command"] = injection.command.str();
    out["created_at_ms"] = injection.created_at_ms;
    return out;
}

bj::object director_recall_json(const director::DirectorRecall& recall) {
    bj::object out;
    out["recall_id"] = recall.recall_id.str();
    out["target_seq"] = recall.target_seq;
    out["reason"] = recall.reason;
    out["actor"] = recall.actor.str();
    out["command"] = recall.command.str();
    out["created_at_ms"] = recall.created_at_ms;
    return out;
}

// F5++ runtime ledger: `ticks` is the quantized beat count observed by the caller's beat
// pump (1..max_director_ticks), never a wall-clock delta. The store decides the bounded
// autonomous turn grant and carries the Q16.16 remainder into the next tick.
Result<std::uint32_t> director_ticks_field(const bj::object& body) {
    const auto parsed = director_u64_field(body, "ticks");
    if (!parsed) return unexpected(parsed.error());
    if (*parsed == 0 || *parsed > director::max_director_ticks) {
        return unexpected(err("director.invalid_ticks", "ticks must be an integer in 1..16"));
    }
    return static_cast<std::uint32_t>(*parsed);
}

bj::object director_turn_json(const director::DirectorTurn& turn) {
    bj::object out;
    out["turn_id"] = turn.turn_id.str();
    out["session"] = turn.ledger_scope.session.str();
    out["seq"] = turn.seq;
    out["mode"] = director::director_mode_name(turn.mode);
    out["rate"] = static_cast<double>(turn.rate_q16) / 65536.0;
    out["rate_q16"] = static_cast<std::uint64_t>(turn.rate_q16);
    out["ticks"] = static_cast<std::uint64_t>(turn.ticks);
    out["turns"] = static_cast<std::uint64_t>(turn.turns);
    out["accumulator"] = turn.accumulator;
    out["injection_watermark"] = turn.injection_watermark;
    out["recall_watermark"] = turn.recall_watermark;
    out["actor"] = turn.actor.str();
    out["command"] = turn.command.str();
    out["digest"] = cell_hex(turn.digest.hash.bytes);
    out["created_at_ms"] = turn.created_at_ms;
    return out;
}

// ── F5+++ consumption cursor request/response helpers ───────────────────────

bj::object director_cursor_json(const director::DirectorCursor& cursor) {
    bj::object out;
    out["session"] = cursor.ledger_scope.session.str();
    out["turn_seq"] = cursor.turn_seq;
    out["injection_seq"] = cursor.injection_seq;
    out["revision"] = cursor.revision;
    out["initialized"] = cursor.initialized;
    if (cursor.created_at_ms) out["created_at_ms"] = *cursor.created_at_ms;
    else out["created_at_ms"] = nullptr;
    if (cursor.updated_at_ms) out["updated_at_ms"] = *cursor.updated_at_ms;
    else out["updated_at_ms"] = nullptr;
    return out;
}

bj::object director_autonomy_run_json(const director::DirectorAutonomyRun& run) {
    bj::object out;
    out["session"] = run.ledger_scope.session.str();
    out["revision"] = run.revision;
    out["initialized"] = run.revision > 0;
    out["active"] = run.active_turn.has_value();
    if (run.active_turn) out["active_turn_id"] = run.active_turn->str();
    else out["active_turn_id"] = nullptr;
    out["active_turn_seq"] = run.active_turn_seq;
    out["active_turn_created_at_ms"] = run.active_turn_created_at_ms;
    out["active_turn_turns"] = run.active_turn_turns;
    out["active_turn_injection_watermark"] = run.active_turn_injection_watermark;
    out["active_step"] = run.active_step;
    out["step_attempts"] = run.step_attempts;
    out["step_state"] = director::autonomy_step_state_name(run.step_state);
    if (!run.step_command.is_nil()) out["step_command"] = run.step_command.str();
    else out["step_command"] = nullptr;
    out["step_error"] = run.step_error;
    if (run.created_at_ms) out["created_at_ms"] = *run.created_at_ms;
    else out["created_at_ms"] = nullptr;
    if (run.updated_at_ms) out["updated_at_ms"] = *run.updated_at_ms;
    else out["updated_at_ms"] = nullptr;
    return out;
}

// The receipted effect of one ack: what that command left behind, not the current head.
bj::object director_cursor_ack_json(const director::DirectorCursorAck& ack) {
    bj::object out;
    out["session"] = ack.ledger_scope.session.str();
    out["turn_seq"] = ack.turn_seq;
    out["injection_seq"] = ack.injection_seq;
    out["cursor_revision"] = ack.cursor_revision;
    out["actor"] = ack.actor.str();
    out["command"] = ack.command.str();
    out["created_at_ms"] = ack.created_at_ms;
    return out;
}

bj::object director_injection_recall_json(const director::DirectorInjectionRecall& recall) {
    bj::object out;
    out["recall_id"] = recall.recall_id.str();
    out["injection_seq"] = recall.injection_seq;
    out["reason"] = recall.reason;
    out["actor"] = recall.actor.str();
    out["command"] = recall.command.str();
    out["created_at_ms"] = recall.created_at_ms;
    return out;
}

// An optional exact watermark: absent or null leaves that watermark untouched; anything
// else must be a non-negative integer inside the signed 64-bit storage bound.
Result<std::optional<std::uint64_t>> director_optional_u64_field(const bj::object& body,
                                                                 const char* key) {
    const auto* value = field(body, key);
    if (value == nullptr || value->is_null()) return std::optional<std::uint64_t>{};
    const auto parsed = i64_field(body, key);
    if (!parsed || *parsed < 0) {
        return unexpected(err("director.invalid_request",
                              std::string{key} + " must be a non-negative integer"));
    }
    return std::optional<std::uint64_t>{static_cast<std::uint64_t>(*parsed)};
}

// `.../director/injections/{injection_seq}/recall`: a positive decimal sequence.
Result<std::uint64_t> director_injection_seq_path(const std::string_view text) {
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || parsed.ec != std::errc{} ||
        parsed.ptr != text.data() + text.size() || value == 0 ||
        value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("director.invalid_target",
                              "injection_seq must be a positive integer"));
    }
    return value;
}

// ── Subscription / entitlement request/response helpers ────────────────────
Result<entitlement::EntitlementSubscriptionId> entitlement_subscription_path(
    const std::string_view text) {
    return parse_path_id<entitlement::EntitlementSubscriptionId>(text, "subscription");
}

Result<std::string> entitlement_plan_field(const bj::object& body) {
    const auto plan = string_field(body, "plan");
    if (!plan || !entitlement::valid_entitlement_plan(*plan)) {
        return unexpected(err("entitlement.invalid_plan",
                              "plan must be 1..64 bytes of [a-z0-9_.-] starting lowercase"));
    }
    return *plan;
}

Result<std::int64_t> entitlement_amount_field(const bj::object& body) {
    const auto amount = i64_field(body, "grant_amount");
    if (!amount || *amount < 1) {
        return unexpected(err("entitlement.invalid_amount",
                              "grant_amount must be a positive integer"));
    }
    return *amount;
}

// Optional world-role binding: absent or null means none; otherwise an object with a
// non-nil world ULID and a valid lower-case world role name (not the reserved owner).
Result<std::optional<entitlement::EntitlementRoleBinding>> entitlement_role_binding_field(
    const bj::object& body) {
    const auto* field = cell_http::field(body, "role");
    if (field == nullptr || field->is_null()) {
        return std::optional<entitlement::EntitlementRoleBinding>{};
    }
    if (!field->is_object()) {
        return unexpected(err(
            "entitlement.invalid_role",
            "role must be an object with world and role_name, or null"));
    }
    const auto& obj = field->as_object();
    const auto world_text = string_field(obj, "world");
    if (!world_text) {
        return unexpected(err("entitlement.invalid_world", "role.world is required"));
    }
    const auto world_id = world::WorldId::from_string(*world_text);
    if (!world_id || world_id->is_nil()) {
        return unexpected(
            err("entitlement.invalid_world", "role.world must be a non-nil ULID"));
    }
    const auto role_name = string_field(obj, "role_name");
    if (!role_name) {
        return unexpected(
            err("entitlement.invalid_role", "role.role_name is required"));
    }
    entitlement::EntitlementRoleBinding binding{*world_id, *role_name};
    if (auto valid = entitlement::validate_entitlement_role_binding(binding); !valid) {
        return unexpected(valid.error());
    }
    return std::optional<entitlement::EntitlementRoleBinding>{std::move(binding)};
}

Result<entitlement::EntitlementTranslationStatus> entitlement_status_query(
    const std::string_view query) {
    const auto text = query_text(query, "status");
    if (!text) return unexpected(err("entitlement.invalid_status", "status is required"));
    const auto status = entitlement::entitlement_translation_status_from_name(*text);
    if (!status) {
        return unexpected(err("entitlement.invalid_status",
                              "status must be pending, applied or blocked"));
    }
    return *status;
}

bj::object entitlement_subscription_json(const entitlement::EntitlementSubscription& sub) {
    bj::object out;
    out["subscription_id"] = sub.subscription_id.str();
    out["tenant"] = sub.tenant.str();
    out["unit"] = sub.unit;
    out["subscriber"] = sub.subscriber.str();
    out["plan"] = sub.plan_id;
    out["grant_amount"] = sub.grant_amount;
    out["period_no"] = sub.period_no;
    out["state"] = entitlement::entitlement_state_name(sub.state);
    out["revision"] = sub.revision;
    out["applied_revision"] = sub.applied_revision;
    if (sub.role) {
        bj::object role;
        role["world"] = sub.role->world.str();
        role["role_name"] = sub.role->role_name;
        out["role"] = std::move(role);
    } else {
        out["role"] = nullptr;
    }
    out["created_at_ms"] = sub.created_at_ms;
    out["updated_at_ms"] = sub.updated_at_ms;
    return out;
}

bj::object entitlement_translation_json(const entitlement::EntitlementTranslation& tr) {
    bj::object out;
    out["translation_id"] = tr.translation_id.str();
    out["tenant"] = tr.tenant.str();
    out["unit"] = tr.unit;
    out["subscription"] = tr.subscription.str();
    out["revision"] = tr.revision;
    out["action"] = entitlement::entitlement_translation_action_name(tr.action);
    out["amount"] = tr.amount;
    out["period_no"] = tr.period_no;
    out["actor"] = tr.actor.str();
    out["command"] = tr.command.str();
    out["budget_command"] = tr.budget_command.str();
    out["status"] = entitlement::entitlement_translation_status_name(tr.status);
    if (tr.budget_entry) out["budget_entry"] = tr.budget_entry->str();
    else out["budget_entry"] = nullptr;
    out["error_code"] = tr.error_code;
    out["created_at_ms"] = tr.created_at_ms;
    out["updated_at_ms"] = tr.updated_at_ms;
    if (tr.applied_at_ms) out["applied_at_ms"] = *tr.applied_at_ms;
    else out["applied_at_ms"] = nullptr;
    return out;
}

bj::object entitlement_role_translation_json(
    const entitlement::EntitlementRoleTranslation& tr) {
    bj::object out;
    out["role_translation_id"] = tr.role_translation_id.str();
    out["tenant"] = tr.tenant.str();
    out["unit"] = tr.unit;
    out["subscription"] = tr.subscription.str();
    out["revision"] = tr.revision;
    out["action"] = entitlement::entitlement_role_translation_action_name(tr.action);
    out["world"] = tr.world.str();
    out["role_name"] = tr.role_name;
    out["principal"] = tr.principal.str();
    out["grant_id"] = tr.grant_id.str();
    out["actor"] = tr.actor.str();
    out["command"] = tr.command.str();
    out["status"] = entitlement::entitlement_translation_status_name(tr.status);
    out["error_code"] = tr.error_code;
    out["created_at_ms"] = tr.created_at_ms;
    out["updated_at_ms"] = tr.updated_at_ms;
    if (tr.applied_at_ms) out["applied_at_ms"] = *tr.applied_at_ms;
    else out["applied_at_ms"] = nullptr;
    return out;
}

http::response<http::string_body> entitlement_command_response(
    const char* state, const bool replayed, cell::TenantId tenant,
    const entitlement::EntitlementSubscription& subscription,
    const entitlement::EntitlementTranslation& translation,
    const std::optional<entitlement::EntitlementRoleTranslation>& role_translation,
    const unsigned status = 200) {
    bj::object effect;
    effect["subscription"] = entitlement_subscription_json(subscription);
    effect["translation"] = entitlement_translation_json(translation);
    if (role_translation) {
        effect["role_translation"] = entitlement_role_translation_json(*role_translation);
    }
    bj::object body;
    body["state"] = state;
    body["replayed"] = replayed;
    body["tenant"] = tenant.str();
    body["effect"] = std::move(effect);
    return json_res(status, std::move(body));
}

bj::object entitlement_apply_item_json(const CellEntitlementApplyItem& item) {
    bj::object out;
    out["kind"] = "budget";
    out["translation"] = item.translation.str();
    out["subscription"] = item.subscription.str();
    out["revision"] = item.revision;
    out["action"] = entitlement::entitlement_translation_action_name(item.action);
    out["amount"] = item.amount;
    out["unit"] = item.unit;
    out["period_no"] = item.period_no;
    out["status"] = entitlement::entitlement_translation_status_name(item.status);
    if (item.budget_entry) out["budget_entry"] = item.budget_entry->str();
    else out["budget_entry"] = nullptr;
    out["error_code"] = item.error_code;
    out["budget_replayed"] = item.budget_replayed;
    out["unknown"] = item.unknown;
    return out;
}

bj::object entitlement_role_apply_item_json(const CellEntitlementRoleApplyItem& item) {
    bj::object out;
    out["kind"] = "role";
    out["role_translation"] = item.role_translation.str();
    out["subscription"] = item.subscription.str();
    out["revision"] = item.revision;
    out["action"] = entitlement::entitlement_role_translation_action_name(item.action);
    out["world"] = item.world.str();
    out["role_name"] = item.role_name;
    out["principal"] = item.principal.str();
    out["grant_id"] = item.grant_id.str();
    out["status"] = entitlement::entitlement_translation_status_name(item.status);
    out["error_code"] = item.error_code;
    out["unknown"] = item.unknown;
    return out;
}

// ── Injection -> memory translation helpers (F5++++) ─────────────────────────
bj::object director_memory_translation_json(
    const director::DirectorMemoryTranslation& translation) {
    bj::object out;
    out["translation_id"] = translation.translation_id.str();
    out["injection_id"] = translation.injection_id.str();
    out["tenant"] = translation.scope.tenant.str();
    out["world"] = translation.scope.world.str();
    out["session"] = translation.session.str();
    out["injection_seq"] = translation.injection_seq;
    out["kind"] = director::director_injection_kind_name(translation.kind);
    out["owner"] = translation.owner.str();
    out["memory_id"] = translation.memory.str();
    out["command"] = translation.command.str();
    out["memory_command"] = translation.memory_command.str();
    out["status"] =
        director::director_memory_translation_status_name(translation.status);
    if (translation.candidate_revision) {
        out["candidate_revision"] = *translation.candidate_revision;
    } else {
        out["candidate_revision"] = nullptr;
    }
    out["error_code"] = translation.error_code;
    out["created_at_ms"] = translation.created_at_ms;
    out["updated_at_ms"] = translation.updated_at_ms;
    if (translation.applied_at_ms) {
        out["applied_at_ms"] = *translation.applied_at_ms;
    } else {
        out["applied_at_ms"] = nullptr;
    }
    return out;
}

bj::object director_memory_apply_item_json(const CellDirectorMemoryApplyItem& item) {
    bj::object out;
    out["translation"] = item.translation.str();
    out["injection"] = item.injection.str();
    out["tenant"] = item.scope.tenant.str();
    out["world"] = item.scope.world.str();
    out["session"] = item.session.str();
    out["injection_seq"] = item.injection_seq;
    out["memory_id"] = item.memory.str();
    out["status"] = director::director_memory_translation_status_name(item.status);
    out["candidate_revision"] = item.candidate_revision;
    out["error_code"] = item.error_code;
    out["memory_replayed"] = item.memory_replayed;
    out["unknown"] = item.unknown;
    return out;
}

Result<director::DirectorMemoryTranslationStatus> director_memory_status_query(
    const std::string_view query) {
    const auto text = query_text(query, "status");
    if (!text) return unexpected(err("director.invalid_status", "status is required"));
    const auto status = director::director_memory_translation_status_from_name(*text);
    if (!status) {
        return unexpected(err("director.invalid_status",
                              "status must be pending, applied or blocked"));
    }
    return *status;
}

// ── F5+++++ world-level batch director helpers ──────────────────────────────
Result<director::DirectorBatchAction> director_batch_action_field(const bj::object& body) {
    const auto text = string_field(body, "action");
    if (!text) {
        return unexpected(err("director.invalid_action",
                              "action must be pause, resume or step"));
    }
    const auto action = director::director_batch_action_from_name(*text);
    if (!action) {
        return unexpected(err("director.invalid_action",
                              "action must be pause, resume or step"));
    }
    return *action;
}

Result<std::vector<SessionId>> director_batch_sessions_field(const bj::object& body) {
    const auto* value = field(body, "sessions");
    if (value == nullptr || !value->is_array()) {
        return unexpected(err("director.invalid_batch",
                              "sessions must be an array of session ids"));
    }
    const auto& array = value->as_array();
    if (array.empty() || array.size() > director::max_director_batch_sessions) {
        return unexpected(err("director.invalid_batch",
                              "sessions must contain 1..32 session ids"));
    }
    std::vector<SessionId> sessions;
    sessions.reserve(array.size());
    for (const auto& entry : array) {
        if (!entry.is_string()) {
            return unexpected(err("director.invalid_session",
                                  "session ids must be ULID strings"));
        }
        const auto text = entry.as_string();
        const auto parsed =
            SessionId::from_string(std::string_view{text.c_str(), text.size()});
        if (!parsed || parsed->is_nil()) {
            return unexpected(err("director.invalid_session",
                                  "session ids must be non-nil ULIDs"));
        }
        sessions.push_back(*parsed);
    }
    const auto sorted = director::canonical_director_batch_sessions(sessions);
    for (std::size_t i = 1; i < sorted.size(); ++i) {
        if (sorted[i] == sorted[i - 1]) {
            return unexpected(err("director.invalid_batch",
                                  "session ids in a batch must be unique"));
        }
    }
    return sessions;
}

bj::object director_batch_json(const director::DirectorBatch& batch) {
    bj::object out;
    out["batch_id"] = batch.batch_id.str();
    out["action"] = director::director_batch_action_name(batch.action);
    if (batch.mode) out["mode"] = director::director_mode_name(*batch.mode);
    else out["mode"] = nullptr;
    if (batch.step_count) out["step_count"] = *batch.step_count;
    else out["step_count"] = nullptr;
    out["session_count"] = batch.session_count;
    out["actor"] = batch.actor.str();
    out["command"] = batch.command.str();
    out["created_at_ms"] = batch.created_at_ms;
    return out;
}

bj::object director_batch_item_json(const director::DirectorBatchItem& item) {
    bj::object out;
    out["batch_id"] = item.batch_id.str();
    out["ordinal"] = item.ordinal;
    out["session"] = item.session.str();
    out["command"] = item.command.str();
    out["state"] = director_state_json(item.state);
    return out;
}

} // namespace cell_http

awaitable<http::response<http::string_body>> handle_cell(
    Server::Impl& impl, const http::request<http::string_body>& req) {
    using cell::OwnerEpoch;
    using cell::Revision;
    using cell::Sequence;
    using cell::StreamId;
    using cell::StreamKey;

    const std::string target{req.target()};
    const auto qpos = target.find('?');
    const auto seg = split_path(std::string_view{target}.substr(0, qpos));
    const std::string_view query =
        std::string_view{target}.substr(qpos == std::string::npos ? target.size() : qpos + 1);

    const auto tenant = cell::TenantId::from_string(impl.cfg().cell.tenant);
    const auto owner_cell = cell::CellId::from_string(impl.cfg().cell.owner_cell);
    if (!tenant || !owner_cell || impl.cfg().cell.owner_epoch <= 0 ||
        impl.cfg().cell.gateway == nullptr) {
        co_return err_res(503, "cell_unavailable", "cell assembly is incomplete");
    }
    if (seg.size() < 3 || seg[0] != "v1" || seg[1] != "cell") {
        co_return err_res(404, "not_found", "unknown cell path");
    }

    const auto cred = auth_credential(impl, req);
    if (!cred) co_return err_res(401, "unauthorized", "missing or unknown token");
    const auto gateway = impl.cfg().cell.gateway;

    // ── POST /v1/cell/streams ─────────────────────────────────────────────
    if (req.method() == http::verb::post && seg.size() == 3 && seg[2] == "streams") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        CellCreateRequest request;
        request.tenant = *tenant;
        request.creator = cred->principal;
        request.owner_cell = *owner_cell;
        request.owner_epoch = OwnerEpoch{impl.cfg().cell.owner_epoch};
        if (const auto* v = cell_http::field(*body, "stream"); v != nullptr && !v->is_null()) {
            auto parsed = cell_http::id_field<StreamId>(*body, "stream");
            if (!parsed) co_return err_res(400, "validation_failed", "stream must be a ULID");
            request.stream = *parsed;
        }
        if (const auto* v = cell_http::field(*body, "command"); v != nullptr && !v->is_null()) {
            auto parsed = cell_http::id_field<CommandId>(*body, "command");
            if (!parsed) co_return err_res(400, "validation_failed", "command must be a ULID");
            request.command = *parsed;
        }
        auto state = cell_http::read_bytes(*body, "state", "state_hex",
                                           cell_http::kMaxCellBodyBytes);
        if (!state) co_return err_res(400, "validation_failed", state.error().message);
        request.current_state = std::move(state.value());
        auto payload = cell_http::read_bytes(*body, "payload", "payload_hex",
                                             cell_http::kMaxCellBodyBytes);
        if (!payload) co_return err_res(400, "validation_failed", payload.error().message);
        request.genesis_payload = std::move(payload.value());
        request.state_schema = 1;
        if (const auto schema = cell_http::i64_field(*body, "state_schema");
            schema.has_value()) {
            if (*schema <= 0 || *schema > std::numeric_limits<std::uint32_t>::max()) {
                co_return err_res(400, "validation_failed", "state_schema must be positive");
            }
            request.state_schema = static_cast<std::uint32_t>(*schema);
        }
        request.genesis_kind = cell_http::string_field(*body, "kind").value_or("world.created");
        if (const auto* v = cell_http::field(*body, "acl"); v != nullptr && !v->is_null()) {
            if (!v->is_array()) co_return err_res(400, "validation_failed", "acl must be an array");
            for (const auto& item : v->as_array()) {
                if (!item.is_object()) co_return err_res(400, "validation_failed", "acl entry must be an object");
                const auto& entry = item.as_object();
                const auto principal = cell_http::id_field<PrincipalId>(entry, "principal");
                const auto permissions = cell_http::i64_field(entry, "permissions");
                if (!principal || !permissions || *permissions < 0) {
                    co_return err_res(400, "validation_failed", "acl entry requires principal and non-negative permissions");
                }
                request.acl.push_back(cell::AclChange{*principal,
                                                      static_cast<std::uint64_t>(*permissions)});
            }
        }

        auto outcome = co_await impl.cell_offload<CellCreateOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->create_stream(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* created = std::get_if<CellCreated>(&*outcome)) {
            co_return cell_http::committed_response(
                created->receipt, created->version, created->evidence,
                created->replayed, created->replayed ? 200 : 201);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // ── POST /v1/cell/streams/{stream}/messages ──────────────────────────
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "streams" &&
        seg[4] == "messages") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto stream = StreamId::from_string(seg[3]);
        if (!stream) co_return err_res(400, "validation_failed", "stream must be a ULID");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        CellAppendRequest request;
        request.stream = StreamKey{*tenant, *stream};
        request.sender = cred->principal;
        if (const auto* v = cell_http::field(*body, "command"); v != nullptr && !v->is_null()) {
            auto parsed = cell_http::id_field<CommandId>(*body, "command");
            if (!parsed) co_return err_res(400, "validation_failed", "command must be a ULID");
            request.command = *parsed;
        }
        request.required_permissions = 1ull << 1;
        if (const auto* v = cell_http::field(*body, "required_permissions"); v != nullptr) {
            if (!v->is_int64() || v->as_int64() <= 0 ||
                static_cast<std::uint64_t>(v->as_int64()) >= (1ull << 63)) {
                co_return err_res(400, "validation_failed", "required_permissions must be a positive 62-bit mask");
            }
            request.required_permissions |= static_cast<std::uint64_t>(v->as_int64());
        }
        request.action = cell_http::string_field(*body, "action").value_or("message.send");
        request.kind = cell_http::string_field(*body, "kind").value_or("message.sent");
        auto payload = cell_http::read_bytes(*body, "text", "payload_hex",
                                             cell_http::kMaxCellBodyBytes);
        if (!payload) co_return err_res(400, "validation_failed", payload.error().message);
        request.payload = std::move(payload.value());
        request.canonical_input = request.payload;
        if (request.action.empty() || request.kind.empty()) {
            co_return err_res(400, "validation_failed", "action and kind must not be empty");
        }
        const auto reply_stream = request.stream;

        auto outcome = co_await impl.cell_offload<CellAppendOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->append_message(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* appended = std::get_if<CellAppended>(&*outcome)) {
            // History cursors deduplicate replay notifications, including recovery
            // after an unknown commit or a reused pending admission.
            impl.publish_cell(reply_stream);
            co_return cell_http::committed_response(
                appended->receipt, appended->version, appended->evidence, appended->replayed);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // ── POST /v1/cell/streams/{stream}/model-tasks ───────────────────────
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "streams" &&
        seg[4] == "model-tasks") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto stream = StreamId::from_string(seg[3]);
        if (!stream) co_return err_res(400, "validation_failed", "stream must be a ULID");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        // Exact member set: unknown, missing and duplicate fields are all refused.
        const auto members = cell_http::top_level_member_names(req.body());
        if (!members) {
            co_return err_res(400, "validation_failed", members.error().message);
        }
        bool saw_command = false;
        bool saw_prompt = false;
        bool saw_max_output = false;
        for (const auto& name : *members) {
            if (name == "command") {
                if (saw_command)
                    co_return err_res(400, "validation_failed", "duplicate field: command");
                saw_command = true;
            } else if (name == "prompt") {
                if (saw_prompt)
                    co_return err_res(400, "validation_failed", "duplicate field: prompt");
                saw_prompt = true;
            } else if (name == "max_output_bytes") {
                if (saw_max_output)
                    co_return err_res(400, "validation_failed",
                                      "duplicate field: max_output_bytes");
                saw_max_output = true;
            } else {
                co_return err_res(400, "validation_failed", "unknown field: " + name);
            }
        }
        if (!saw_command || !saw_prompt || !saw_max_output) {
            co_return err_res(400, "validation_failed",
                              "command, prompt and max_output_bytes are required");
        }

        const auto command = cell_http::id_field<CommandId>(*body, "command");
        if (!command || command->is_nil())
            co_return err_res(400, "validation_failed", "command must be a non-nil ULID");
        const auto* prompt_value = cell_http::field(*body, "prompt");
        if (prompt_value == nullptr || !prompt_value->is_string())
            co_return err_res(400, "validation_failed", "prompt must be a string");
        const auto& prompt_json = prompt_value->as_string();
        std::string prompt{prompt_json.c_str(), prompt_json.size()};
        if (prompt.empty() ||
            prompt.size() > cell_http::kMaxModelTaskPromptBytes) {
            co_return err_res(400, "validation_failed", "prompt must be 1..65536 bytes");
        }
        const auto max_output = cell_http::i64_field(*body, "max_output_bytes");
        if (!max_output || *max_output <= 0 ||
            static_cast<std::uint64_t>(*max_output) > cell_http::kMaxModelTaskOutputBytes) {
            co_return err_res(400, "validation_failed",
                              "max_output_bytes must be 1..65536");
        }

        CellModelTaskRequest request;
        request.stream = StreamKey{*tenant, *stream};
        request.principal = cred->principal;
        request.command = *command;
        request.prompt = std::move(prompt);
        request.max_output_bytes = static_cast<std::uint32_t>(*max_output);

        auto outcome = co_await impl.cell_offload<CellModelTaskOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->submit_model_task(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* accepted = std::get_if<CellModelTaskAccepted>(&*outcome)) {
            co_return cell_http::model_task_response(*accepted);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // ── POST /v1/cell/streams/{stream}/model-tasks/{command}/cancel ───────
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "streams" &&
        seg[4] == "model-tasks" && seg[6] == "cancel") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto stream = StreamId::from_string(seg[3]);
        if (!stream) co_return err_res(400, "validation_failed", "stream must be a ULID");
        const auto command = CommandId::from_string(seg[5]);
        if (!command || command->is_nil())
            co_return err_res(400, "validation_failed", "command must be a non-nil ULID");

        CellModelTaskCancelRequest request;
        request.stream = StreamKey{*tenant, *stream};
        request.principal = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellModelTaskCancelOutcome>(
            [gateway, request]() mutable {
                return gateway->cancel_model_task(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* cancelled = std::get_if<CellModelTaskCancelled>(&*outcome)) {
            co_return cell_http::cancelled_response(*cancelled);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // ── POST /v1/cell/streams/{stream}/commands/{command}/cancel ──────────
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "streams" &&
        seg[4] == "commands" && seg[6] == "cancel") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto stream = StreamId::from_string(seg[3]);
        if (!stream) co_return err_res(400, "validation_failed", "stream must be a ULID");
        const auto command = CommandId::from_string(seg[5]);
        if (!command || command->is_nil())
            co_return err_res(400, "validation_failed", "command must be a non-nil ULID");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const bool has_principal = body->if_contains("principal") != nullptr;
        if (body->if_contains("action") == nullptr || body->size() != (has_principal ? 2u : 1u))
            co_return err_res(400, "validation_failed", "body requires action and optional principal");
        const auto action = cell_http::string_field(*body, "action");
        if (!action || action->empty() || action->size() > 128)
            co_return err_res(400, "validation_failed", "action must be 1..128 bytes");
        PrincipalId origin_principal = cred->principal;
        if (has_principal) {
            const auto principal = cell_http::id_field<PrincipalId>(*body, "principal");
            if (!principal || principal->is_nil())
                co_return err_res(400, "validation_failed", "principal must be a non-nil ULID");
            origin_principal = *principal;
        }

        CellCommandCancelRequest request;
        request.stream = StreamKey{*tenant, *stream};
        request.principal = origin_principal;
        request.action = *action;
        request.command = *command;
        request.actor = cred->principal;
        auto outcome = co_await impl.cell_offload<CellCommandCancelOutcome>(
            [gateway, request]() mutable {
                return gateway->cancel_command(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* cancelled = std::get_if<CellModelTaskCancelled>(&*outcome)) {
            co_return cell_http::cancelled_response(*cancelled);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // ── POST /v1/cell/streams/{stream}/members ───────────────────────────
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "streams" &&
        seg[4] == "members") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto stream = StreamId::from_string(seg[3]);
        if (!stream) co_return err_res(400, "validation_failed", "stream must be a ULID");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        const auto member = cell_http::id_field<PrincipalId>(*body, "member");
        if (!member || member->is_nil())
            co_return err_res(400, "validation_failed", "member must be a non-nil ULID");
        const auto permissions = cell_http::i64_field(*body, "permissions");
        if (!permissions || *permissions < 0 ||
            static_cast<std::uint64_t>(*permissions) >= (1ull << 63)) {
            co_return err_res(400, "validation_failed",
                              "permissions must be a non-negative 62-bit mask");
        }
        const auto command = cell_http::id_field<CommandId>(*body, "command");
        if (!command || command->is_nil())
            co_return err_res(400, "validation_failed", "command must be a non-nil ULID");

        CellChangeMemberRequest request;
        request.stream = StreamKey{*tenant, *stream};
        request.actor = cred->principal;
        request.member = *member;
        request.permissions = static_cast<std::uint64_t>(*permissions);
        request.command = *command;
        const auto notify_stream = request.stream;

        auto outcome = co_await impl.cell_offload<CellAppendOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->change_member(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* appended = std::get_if<CellAppended>(&*outcome)) {
            impl.publish_cell(notify_stream);
            co_return cell_http::committed_response(
                appended->receipt, appended->version, appended->evidence, appended->replayed);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // ── GET /v1/cell/streams/{stream}/history ────────────────────────────
    if (req.method() == http::verb::get && seg.size() == 5 && seg[2] == "streams" &&
        seg[4] == "history") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto stream = StreamId::from_string(seg[3]);
        if (!stream) co_return err_res(400, "validation_failed", "stream must be a ULID");

        cell::HistoryPageRequest request;
        request.stream = StreamKey{*tenant, *stream};
        request.reader = cred->principal;
        request.after = Sequence{static_cast<std::int64_t>(
            cell_http::query_u64(query, "after").value_or(0))};
        if (const auto through = cell_http::query_u64(query, "through"); through.has_value()) {
            request.through = Sequence{static_cast<std::int64_t>(*through)};
        }
        request.max_events = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(cell_http::query_u64(query, "max_events").value_or(128), 4096));
        request.max_bytes = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(cell_http::query_u64(query, "max_bytes").value_or(256 * 1024),
                                    4 * 1024 * 1024));
        if (request.max_events == 0 || request.max_bytes == 0)
            co_return err_res(400, "validation_failed", "page limits must be positive");

        auto page = co_await impl.cell_offload<Result<cell::HistoryPage>>(
            [gateway, request]() { return gateway->history(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        const auto& p = **page;
        bj::array facts;
        for (const auto& f : p.facts) {
            bj::object item;
            item["seq"] = f.sequence.value;
            item["event"] = f.data.event.str();
            item["schema_version"] = f.data.schema_version;
            item["kind"] = f.data.kind;
            item["payload_hex"] = cell_http::cell_hex(
                std::span<const std::byte>{f.data.payload.data(), f.data.payload.size()});
            if (f.data.caused_by) item["caused_by"] = f.data.caused_by->str();
            facts.push_back(std::move(item));
        }
        bj::object body;
        body["facts"] = std::move(facts);
        body["scanned_through"] = p.scanned_through.value;
        body["upper_bound"] = p.upper_bound.value;
        body["more"] = p.more;
        body["evidence"] = cell_http::evidence_json(p.evidence);
        co_return json_res(200, std::move(body));
    }

    // ── GET /v1/cell/streams/{stream}/authority ──────────────────────────
    if (req.method() == http::verb::get && seg.size() == 5 && seg[2] == "streams" &&
        seg[4] == "authority") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto stream = StreamId::from_string(seg[3]);
        if (!stream) co_return err_res(400, "validation_failed", "stream must be a ULID");
        const auto permissions = cell_http::query_u64(query, "permissions");
        if (!permissions || *permissions == 0 || (*permissions & (1ull << 63)) != 0)
            co_return err_res(400, "validation_failed", "permissions must be a positive 62-bit mask");

        auto read = co_await impl.cell_offload<Result<CellAuthority>>(
            [gateway, stream_key = StreamKey{*tenant, *stream}, reader = cred->principal,
             required = *permissions]() {
                return gateway->authority(stream_key, reader, required);
            });
        if (!read) co_return err_res(503, read.error().code, read.error().message);
        if (!read->has_value()) {
            co_return err_res(cell_http::status_for(read->error()), read->error().code,
                              read->error().message);
        }
        const auto& a = **read;
        bj::object body;
        body["partition"] = a.snapshot.owner.partition.value;
        body["cell"] = a.snapshot.owner.cell.str();
        body["owner_epoch"] = a.snapshot.owner.epoch.value;
        body["lifecycle"] = a.snapshot.lifecycle == cell::Lifecycle::active ? "active"
                            : a.snapshot.lifecycle == cell::Lifecycle::frozen ? "frozen"
                                                                             : "archived";
        body["permissions"] = a.snapshot.permissions;
        body["version"] = cell_http::version_json(a.snapshot.version);
        body["evidence"] = cell_http::evidence_json(a.evidence);
        co_return json_res(200, std::move(body));
    }

    // ── POST /v1/cell/receipts (full signed identity, never a bare command id) ──
    if (req.method() == http::verb::post && seg.size() == 3 && seg[2] == "receipts") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto stream = cell_http::id_field<StreamId>(*body, "stream");
        const auto principal = cell_http::id_field<PrincipalId>(*body, "principal");
        const auto command = cell_http::id_field<CommandId>(*body, "command");
        const auto action = cell_http::string_field(*body, "action");
        const auto generation = cell_http::i64_field(*body, "issuer_generation");
        const auto issued_at = cell_http::i64_field(*body, "issued_at_ms");
        const auto admission_until = cell_http::i64_field(*body, "admission_until_ms");
        const auto authentication = cell_http::authentication_field(*body);
        if (!stream || !principal || !command || !action || action->empty() ||
            !generation || *generation <= 0 || !issued_at || *issued_at < 0 ||
            !admission_until || *admission_until <= *issued_at || !authentication) {
            co_return err_res(400, "validation_failed", "complete command identity fields are required");
        }
        if (const auto* value = cell_http::field(*body, "format"); value != nullptr) {
            const auto format = cell_http::i64_field(*body, "format");
            if (!format || *format != cell::command_identity_version)
                co_return err_res(400, "validation_failed", "unsupported command identity format");
        }
        if (const auto* value = cell_http::field(*body, "tenant"); value != nullptr) {
            const auto supplied_tenant = cell_http::id_field<cell::TenantId>(*body, "tenant");
            if (!supplied_tenant || *supplied_tenant != *tenant)
                co_return err_res(400, "validation_failed", "command identity tenant does not match");
        }
        cell::CommandIdentity identity;
        identity.format = cell::command_identity_version;
        identity.key.resource = StreamKey{*tenant, *stream};
        identity.key.principal = *principal;
        identity.key.action = *action;
        identity.key.command = *command;
        identity.issuer_generation = cell::Generation{*generation};
        identity.issued_at = cell::UnixMillis{*issued_at};
        identity.admission_until = cell::UnixMillis{*admission_until};
        identity.authentication = *authentication;

        auto lookup = co_await impl.cell_offload<Result<cell::ReceiptLookup>>(
            [gateway, identity, reader = cred->principal]() {
                return gateway->lookup(identity, reader);
            });
        if (!lookup) co_return err_res(503, lookup.error().code, lookup.error().message);
        if (!lookup->has_value()) {
            co_return err_res(cell_http::status_for(lookup->error()), lookup->error().code,
                              lookup->error().message);
        }
        const auto& found = **lookup;
        std::string observation;
        switch (found.observation) {
        case cell::ReceiptObservation::found: observation = "found"; break;
        case cell::ReceiptObservation::absent: observation = "absent"; break;
        case cell::ReceiptObservation::expired: observation = "expired"; break;
        case cell::ReceiptObservation::unknown: observation = "unknown"; break;
        }
        bj::object out{{"state", observation}};
        if (found.receipt) out["receipt"] = cell_http::receipt_json(*found.receipt, true);
        if (found.evidence) out["evidence"] = cell_http::evidence_json(*found.evidence);
        co_return json_res(200, std::move(out));
    }

    // ── F1 world / role / permission routes ───────────────────────────────
    // GET /v1/cell/worlds (bounded permission-filtered keyset list; no canon blob)
    if (req.method() == http::verb::get && seg.size() == 3 && seg[2] == "worlds") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        CellWorldListRequest request;
        request.tenant = *tenant;
        request.reader = cred->principal;
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 ||
             limit.value > world::max_world_list_limit)) {
            co_return err_res(400, "validation_failed", "limit must be 1..256");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        if (const auto after = cell_http::query_text(query, "after_world"); after) {
            const auto parsed = world::WorldId::from_string(*after);
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "after_world must be a non-nil ULID");
            }
            request.after_world = *parsed;
        }
        const auto lifecycle_q = raw_query_param(query, "lifecycle", 16);
        if (lifecycle_q.present) {
            const auto parsed = lifecycle_q.valid
                                    ? parse_lifecycle_param_text(lifecycle_q.value)
                                    : std::nullopt;
            if (!parsed) {
                co_return err_res(400, "validation_failed",
                                  "lifecycle must be active|frozen|archived");
            }
            request.lifecycle = *parsed;
        }
        const auto created_by_q = raw_query_param(query, "created_by", 26);
        if (created_by_q.present) {
            const auto parsed = created_by_q.valid
                                    ? parse_pid(created_by_q.value)
                                    : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "created_by must be a non-nil ULID");
            }
            request.created_by = *parsed;
        }
        auto page = co_await impl.cell_offload<Result<world::WorldPage>>(
            [gateway, request]() { return gateway->list_worlds(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array items;
        for (const auto& summary : (**page).worlds) {
            bj::object item;
            item["world"] = summary.key.world.str();
            item["canon_schema"] = summary.canon_schema;
            item["canon_digest"] = summary.canon_digest.str();
            item["lifecycle"] = cell_http::lifecycle_text(summary.lifecycle);
            item["created_at_ms"] = summary.created_at.value;
            item["created_by"] = summary.created_by.str();
            item["version"] = cell_http::version_json(summary.version);
            item["permissions"] = summary.reader_permissions;
            items.push_back(std::move(item));
        }
        bj::object body;
        body["tenant"] = tenant->str();
        body["worlds"] = std::move(items);
        body["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(body));
    }

    // POST /v1/cell/worlds
    if (req.method() == http::verb::post && seg.size() == 3 && seg[2] == "worlds") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        const auto world_id = cell_http::world_id_field(*body);
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);
        auto canon = cell_http::read_bytes(*body, "canon", "canon_hex",
                                           world::max_world_canon_bytes);
        if (!canon) co_return err_res(400, "validation_failed", canon.error().message);

        CellCreateWorldRequest request;
        request.key = world::WorldKey{*tenant, *world_id};
        request.creator = cred->principal;
        request.owner_cell = *owner_cell;
        request.owner_epoch = OwnerEpoch{impl.cfg().cell.owner_epoch};
        request.canon = std::move(canon.value());
        request.command = *command;
        if (const auto* v = cell_http::field(*body, "canon_schema");
            v != nullptr && !v->is_null()) {
            const auto schema = cell_http::i64_field(*body, "canon_schema");
            if (!schema || *schema <= 0 ||
                static_cast<std::uint64_t>(*schema) >
                    static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
                co_return err_res(400, "validation_failed",
                                  "canon_schema must be a positive u32");
            }
            request.canon_schema = static_cast<std::uint32_t>(*schema);
        }
        if (const auto* v = cell_http::field(*body, "lifecycle");
            v != nullptr && !v->is_null()) {
            const auto lifecycle = cell_http::lifecycle_field(*body);
            if (!lifecycle) {
                co_return err_res(400, "validation_failed", lifecycle.error().message);
            }
            request.lifecycle = *lifecycle;
        }

        auto outcome = co_await impl.cell_offload<CellCreateWorldOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->create_world(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* created = std::get_if<CellWorldCreated>(&*outcome)) {
            impl.publish_cell(StreamKey{*tenant, world::world_stream_id(created->key.world)});
            co_return cell_http::world_created_response(*created);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/worlds/{world}
    if (req.method() == http::verb::get && seg.size() == 4 && seg[2] == "worlds") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);

        CellWorldReadRequest request;
        request.world = world::WorldKey{*tenant, *world_id};
        request.reader = cred->principal;
        auto view = co_await impl.cell_offload<Result<world::WorldView>>(
            [gateway, request]() { return gateway->get_world(request); });
        if (!view) co_return err_res(503, view.error().code, view.error().message);
        if (!view->has_value()) {
            co_return err_res(cell_http::status_for(view->error()), view->error().code,
                              view->error().message);
        }
        const auto& w = **view;
        bj::array owners;
        for (const auto& owner : w.world.owners) {
            bj::object item;
            item["principal"] = owner.principal.str();
            item["granted_by"] = owner.granted_by.str();
            item["created_at_ms"] = owner.created_at.value;
            owners.push_back(std::move(item));
        }
        bj::object body;
        body["world"] = w.world.key.world.str();
        body["tenant"] = w.world.key.tenant.str();
        body["canon_hex"] = cell_http::cell_hex(
            std::span<const std::byte>{w.world.canon.data(), w.world.canon.size()});
        body["canon_schema"] = w.world.canon_schema;
        body["canon_digest"] = w.world.canon_digest.str();
        body["lifecycle"] = cell_http::lifecycle_text(w.world.lifecycle);
        body["owners"] = std::move(owners);
        body["created_at_ms"] = w.world.created_at.value;
        body["created_by"] = w.world.created_by.str();
        body["version"] = cell_http::version_json(w.version);
        body["permissions"] = w.reader_permissions;
        co_return json_res(200, std::move(body));
    }

    // GET /v1/cell/worlds/{world}/owners (bounded keyset page by principal id)
    if (req.method() == http::verb::get && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "owners") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const world::WorldKey world_key{*tenant, *world_id};

        CellWorldOwnerListRequest request;
        request.world = world_key;
        request.reader = cred->principal;
        const auto limit_q = raw_query_param(query, "limit", 20);
        if (limit_q.present) {
            const auto parsed = limit_q.valid ? parse_u64_text(limit_q.value) : std::nullopt;
            if (!parsed || *parsed == 0 || *parsed > world::max_world_owner_list_limit) {
                co_return err_res(400, "validation_failed", "limit must be 1..256");
            }
            request.limit = static_cast<std::uint32_t>(*parsed);
        }
        const auto after_q = raw_query_param(query, "after_principal", 26);
        if (after_q.present) {
            const auto parsed = after_q.valid ? PrincipalId::from_string(after_q.value)
                                              : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "after_principal must be a non-nil ULID");
            }
            request.after_principal = *parsed;
        }
        auto page = co_await impl.cell_offload<Result<world::OwnerPage>>(
            [gateway, request]() { return gateway->list_world_owners(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array items;
        for (const auto& owner : (**page).owners) {
            bj::object item;
            item["principal"] = owner.principal.str();
            item["granted_by"] = owner.granted_by.str();
            item["created_at_ms"] = owner.created_at.value;
            items.push_back(std::move(item));
        }
        bj::object body;
        body["tenant"] = tenant->str();
        body["world"] = world_key.world.str();
        body["owners"] = std::move(items);
        body["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(body));
    }

    // POST /v1/cell/worlds/{world}/roles
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "roles") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        const auto role = cell_http::role_name_field(*body);
        if (!role) co_return err_res(400, "validation_failed", role.error().message);
        const auto permissions = cell_http::permission_mask_field(*body, "permissions", true);
        if (!permissions) {
            co_return err_res(400, "validation_failed", permissions.error().message);
        }
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellPublishWorldRoleRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.role_name = std::move(*role);
        request.permissions = *permissions;
        if (const auto* v = cell_http::field(*body, "max_delegation_depth");
            v != nullptr && !v->is_null()) {
            const auto depth = cell_http::i64_field(*body, "max_delegation_depth");
            if (!depth || *depth < 0 ||
                static_cast<std::uint64_t>(*depth) >
                    static_cast<std::uint64_t>(world::max_world_delegation_depth)) {
                co_return err_res(400, "validation_failed",
                                  "max_delegation_depth must be an integer 0..8");
            }
            request.max_delegation_depth = static_cast<std::uint8_t>(*depth);
        }

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->publish_world_role(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            co_return cell_http::world_command_response(*confirmed, world_key);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/worlds/{world}/roles (bounded keyset page by role name)
    if (req.method() == http::verb::get && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "roles") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const world::WorldKey world_key{*tenant, *world_id};

        CellWorldRoleListRequest request;
        request.world = world_key;
        request.reader = cred->principal;
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 ||
             limit.value > world::max_world_role_list_limit)) {
            co_return err_res(400, "validation_failed", "limit must be 1..256");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after_q = raw_query_param(query, "after_role",
                                             world::max_role_name_length);
        if (after_q.present) {
            if (!after_q.valid || !world::valid_role_name(after_q.value)) {
                co_return err_res(400, "validation_failed",
                                  "after_role must be a valid role name");
            }
            request.after_role = after_q.value;
        }
        const auto prefix_q = raw_query_param(query, "name_prefix",
                                              world::max_role_name_length);
        if (prefix_q.present) {
            if (!prefix_q.valid || !world::valid_role_name_prefix(prefix_q.value)) {
                co_return err_res(400, "validation_failed",
                                  "name_prefix must be a valid role name prefix");
            }
            request.name_prefix = prefix_q.value;
        }
        auto page = co_await impl.cell_offload<Result<world::RolePage>>(
            [gateway, request]() { return gateway->list_world_roles(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array items;
        for (const auto& role : (**page).roles) {
            bj::object item;
            item["role"] = role.policy.name;
            item["revision"] = role.policy.revision;
            item["permissions"] = role.policy.permissions;
            item["max_delegation_depth"] =
                static_cast<std::uint64_t>(role.policy.max_delegation_depth);
            item["created_at_ms"] = role.created_at.value;
            item["created_by"] = role.created_by.str();
            items.push_back(std::move(item));
        }
        bj::object body;
        body["world"] = world_key.world.str();
        body["roles"] = std::move(items);
        body["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(body));
    }

    // GET /v1/cell/worlds/{world}/grants (bounded keyset page by grant id)
    if (req.method() == http::verb::get && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "grants") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const world::WorldKey world_key{*tenant, *world_id};

        CellWorldGrantListRequest request;
        request.world = world_key;
        request.reader = cred->principal;
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 ||
             limit.value > world::max_world_grant_list_limit)) {
            co_return err_res(400, "validation_failed", "limit must be 1..256");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after_q = raw_query_param(query, "after_grant", 26);
        if (after_q.present) {
            const auto parsed = after_q.valid
                                    ? world::GrantId::from_string(after_q.value)
                                    : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "after_grant must be a non-nil ULID");
            }
            request.after_grant = *parsed;
        }
        const auto state_q = raw_query_param(query, "state", 16);
        if (state_q.present) {
            const auto parsed = state_q.valid
                                    ? world::grant_state_from_name(state_q.value)
                                    : std::nullopt;
            if (!parsed) {
                co_return err_res(400, "validation_failed",
                                  "state must be active|expired|revoked|all");
            }
            request.state = *parsed;
        }
        const auto principal_q = raw_query_param(query, "principal", 26);
        if (principal_q.present) {
            const auto parsed =
                principal_q.valid ? parse_pid(principal_q.value) : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "principal must be a non-nil ULID");
            }
            request.principal = *parsed;
        }
        const auto role_q = raw_query_param(query, "role", world::max_role_name_length);
        if (role_q.present) {
            if (!role_q.valid || !world::valid_role_name(role_q.value)) {
                co_return err_res(400, "validation_failed",
                                  "role must be a valid role name");
            }
            request.role_name = role_q.value;
        }
        auto page = co_await impl.cell_offload<Result<world::GrantPage>>(
            [gateway, request]() { return gateway->list_world_grants(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array items;
        for (const auto& view : (**page).grants) {
            const auto& grant = view.grant;
            bj::object item;
            item["grant"] = grant.id.str();
            item["principal"] = grant.principal.str();
            item["role"] = grant.role_name;
            item["role_revision"] = grant.role_revision;
            item["role_permissions"] = view.role_permissions;
            item["extra_permissions"] = grant.extra_permissions;
            item["effective_permissions"] = view.effective_permissions;
            if (grant.parent_grant_id) item["parent_grant"] = grant.parent_grant_id->str();
            item["delegation_depth"] = static_cast<std::uint64_t>(grant.delegation_depth);
            item["remaining_delegation"] =
                static_cast<std::uint64_t>(grant.remaining_delegation);
            item["granted_by"] = grant.granted_by.str();
            item["issued_at_ms"] = grant.issued_at.value;
            if (grant.expires_at) item["expires_at_ms"] = grant.expires_at->value;
            if (grant.revoked_at) item["revoked_at_ms"] = grant.revoked_at->value;
            items.push_back(std::move(item));
        }
        bj::object body;
        body["world"] = world_key.world.str();
        body["grants"] = std::move(items);
        body["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(body));
    }

    // POST /v1/cell/worlds/{world}/grants
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "grants") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        const auto principal = cell_http::principal_field(*body, "principal");
        if (!principal) {
            co_return err_res(400, "validation_failed", principal.error().message);
        }
        const auto role = cell_http::role_name_field(*body);
        if (!role) co_return err_res(400, "validation_failed", role.error().message);
        const auto extra = cell_http::permission_mask_field(*body, "extra_permissions", false);
        if (!extra) co_return err_res(400, "validation_failed", extra.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellIssueWorldGrantRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.principal = *principal;
        request.role_name = std::move(*role);
        request.role_revision = 0;
        request.extra_permissions = *extra;
        if (const auto* v = cell_http::field(*body, "role_revision");
            v != nullptr && !v->is_null()) {
            const auto revision = cell_http::i64_field(*body, "role_revision");
            if (!revision || *revision < 0 ||
                static_cast<std::uint64_t>(*revision) >
                    static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
                co_return err_res(400, "validation_failed",
                                  "role_revision must be a non-negative u32");
            }
            request.role_revision = static_cast<std::uint32_t>(*revision);
        }
        if (const auto* v = cell_http::field(*body, "expires_at_ms");
            v != nullptr && !v->is_null()) {
            const auto expires = cell_http::i64_field(*body, "expires_at_ms");
            if (!expires || *expires < 0) {
                co_return err_res(400, "validation_failed",
                                  "expires_at_ms must be a non-negative integer");
            }
            request.expires_at = cell::UnixMillis{*expires};
        }

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->issue_world_grant(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            co_return cell_http::world_command_response(*confirmed, world_key);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/grants/{grant}/revoke
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "grants" && seg[6] == "revoke") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto grant = cell_http::parse_path_id<world::GrantId>(seg[5], "grant");
        if (!grant) co_return err_res(400, "validation_failed", grant.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellRevokeWorldGrantRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.grant = *grant;

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->revoke_world_grant(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            // A revoked world grant can remove scene read access: re-validate the world's
            // scene subscribers without waiting for the next scene message.
            impl.publish_scene_world(world_key);
            co_return cell_http::world_command_response(*confirmed, world_key);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/owners
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "owners") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto principal = cell_http::principal_field(*body, "principal");
        if (!principal) {
            co_return err_res(400, "validation_failed", principal.error().message);
        }
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellAddWorldOwnerRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.principal = *principal;

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->add_world_owner(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            co_return cell_http::world_command_response(*confirmed, world_key);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/owners/{principal}/remove
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "owners" && seg[6] == "remove") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto principal = cell_http::parse_path_id<PrincipalId>(seg[5], "principal");
        if (!principal) {
            co_return err_res(400, "validation_failed", principal.error().message);
        }
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellRemoveWorldOwnerRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.principal = *principal;

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->remove_world_owner(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            // Owner removal drops the implicit world permissions: re-validate the world's
            // scene subscribers without waiting for the next scene message.
            impl.publish_scene_world(world_key);
            co_return cell_http::world_command_response(*confirmed, world_key);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/lifecycle
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "lifecycle") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto lifecycle = cell_http::lifecycle_field(*body);
        if (!lifecycle) {
            co_return err_res(400, "validation_failed", lifecycle.error().message);
        }
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellSetWorldLifecycleRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.lifecycle = *lifecycle;

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->set_world_lifecycle(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            co_return cell_http::world_command_response(*confirmed, world_key);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // ── F2 scene / co-presence routes ─────────────────────────────────────
    // POST /v1/cell/worlds/{world}/scenes
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "scenes") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        const auto scene_id = cell_http::scene_id_field(*body);
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto title = cell_http::scene_title_field(*body);
        if (!title) co_return err_res(400, "validation_failed", title.error().message);
        const auto capacity = cell_http::scene_capacity_field(*body);
        if (!capacity) co_return err_res(400, "validation_failed", capacity.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellCreateSceneRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.scene = *scene_id;
        request.title = *title;
        request.capacity = *capacity;

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->create_scene(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            co_return cell_http::world_command_response(
                *confirmed, world_key, confirmed->replayed ? 200 : 201);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/worlds/{world}/scenes
    if (req.method() == http::verb::get && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "scenes") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellSceneListRequest request;
        request.world = world_key;
        request.reader = cred->principal;
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 ||
             limit.value > scene::max_scene_list_limit)) {
            co_return err_res(400, "validation_failed", "limit must be 1..1024");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after_q = raw_query_param(query, "after_scene", 26);
        if (after_q.present) {
            const auto parsed =
                after_q.valid ? scene::SceneId::from_string(after_q.value) : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "after_scene must be a non-nil ULID");
            }
            request.after_scene = *parsed;
        }
        const auto lifecycle_q = raw_query_param(query, "lifecycle", 16);
        if (lifecycle_q.present) {
            const auto parsed = lifecycle_q.valid
                                    ? parse_lifecycle_param_text(lifecycle_q.value)
                                    : std::nullopt;
            if (!parsed) {
                co_return err_res(400, "validation_failed",
                                  "lifecycle must be active|frozen|archived");
            }
            request.lifecycle = *parsed;
        }
        const auto title_q = decoded_query_param(query, "title_prefix", 800);
        if (title_q.present) {
            if (!title_q.valid || !scene::valid_scene_title(title_q.value)) {
                co_return err_res(400, "validation_failed",
                                  "title_prefix must be a non-empty valid title prefix of at most 200 bytes");
            }
            request.title_prefix = title_q.value;
        }
        auto scenes = co_await impl.cell_offload<Result<scene::ScenePage>>(
            [gateway, request]() { return gateway->list_scenes(request); });
        if (!scenes) co_return err_res(503, scenes.error().code, scenes.error().message);
        if (!scenes->has_value()) {
            co_return err_res(cell_http::status_for(scenes->error()), scenes->error().code,
                              scenes->error().message);
        }
        bj::array items;
        for (const auto& view : (**scenes).scenes) items.push_back(cell_http::scene_json(view));
        bj::object response;
        response["world"] = world_key.world.str();
        response["scenes"] = std::move(items);
        response["truncated"] = (**scenes).truncated;
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/worlds/{world}/scenes/{scene}
    if (req.method() == http::verb::get && seg.size() == 6 && seg[2] == "worlds" &&
        seg[4] == "scenes") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);

        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};
        CellSceneReadRequest request;
        request.key = scene_key;
        request.reader = cred->principal;
        auto view = co_await impl.cell_offload<Result<scene::SceneView>>(
            [gateway, request]() { return gateway->get_scene(request); });
        if (!view) co_return err_res(503, view.error().code, view.error().message);
        if (!view->has_value()) {
            co_return err_res(cell_http::status_for(view->error()), view->error().code,
                              view->error().message);
        }
        co_return json_res(200, cell_http::scene_json(**view));
    }

    // POST /v1/cell/worlds/{world}/scenes/{scene}/update
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "update") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        const auto title = cell_http::scene_title_field(*body);
        if (!title) co_return err_res(400, "validation_failed", title.error().message);
        const auto capacity = cell_http::scene_capacity_field(*body);
        if (!capacity) co_return err_res(400, "validation_failed", capacity.error().message);
        const auto expected_revision = cell_http::scene_positive_u64_field(
            *body, "expected_revision", "expected_revision must be a positive integer");
        if (!expected_revision) {
            co_return err_res(400, "validation_failed", expected_revision.error().message);
        }
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellUpdateSceneRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.scene = *scene_id;
        request.title = *title;
        request.capacity = *capacity;
        request.expected_revision = *expected_revision;

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->update_scene(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            co_return cell_http::world_command_response(*confirmed, world_key);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/scenes/{scene}/lifecycle
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "lifecycle") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        const auto lifecycle = cell_http::lifecycle_field(*body);
        if (!lifecycle) co_return err_res(400, "validation_failed", lifecycle.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellSetSceneLifecycleRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.scene = *scene_id;
        request.lifecycle = *lifecycle;

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->set_scene_lifecycle(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            co_return cell_http::world_command_response(*confirmed, world_key);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/scenes/{scene}/visitors
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "visitors") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");

        const auto principal = cell_http::principal_field(*body, "principal");
        if (!principal) co_return err_res(400, "validation_failed", principal.error().message);
        const auto permissions = cell_http::scene_permissions_field(*body);
        if (!permissions) {
            co_return err_res(400, "validation_failed", permissions.error().message);
        }
        std::optional<cell::UnixMillis> expires_at;
        if (const auto* value = cell_http::field(*body, "expires_at_ms");
            value != nullptr && !value->is_null()) {
            const auto expires = cell_http::i64_field(*body, "expires_at_ms");
            if (!expires || *expires < 0) {
                co_return err_res(400, "validation_failed",
                                  "expires_at_ms must be a non-negative integer");
            }
            expires_at = cell::UnixMillis{*expires};
        }
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        const PrincipalId visitor_principal = *principal;
        CellGrantSceneVisitorRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.scene = *scene_id;
        request.principal = visitor_principal;
        request.permissions = *permissions;
        request.expires_at = expires_at;

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->grant_scene_visitor(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            co_return cell_http::world_command_response(
                *confirmed, world_key, 200, &visitor_principal);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/worlds/{world}/scenes/{scene}/visitors (bounded keyset page)
    if (req.method() == http::verb::get && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "visitors") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};

        CellSceneVisitorListRequest request;
        request.key = scene_key;
        request.reader = cred->principal;
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 ||
             limit.value > scene::max_scene_member_list_limit)) {
            co_return err_res(400, "validation_failed", "limit must be 1..1024");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after_q = raw_query_param(query, "after_grant", 26);
        if (after_q.present) {
            const auto parsed =
                after_q.valid ? scene::SceneVisitorGrantId::from_string(after_q.value)
                              : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "after_grant must be a non-nil ULID");
            }
            request.after_grant = *parsed;
        }
        const auto state_q = raw_query_param(query, "state", 16);
        if (state_q.present) {
            const auto parsed = state_q.valid
                                    ? scene::scene_visitor_state_from_name(state_q.value)
                                    : std::nullopt;
            if (!parsed) {
                co_return err_res(400, "validation_failed",
                                  "state must be active|expired|revoked|all");
            }
            request.state = *parsed;
        }
        const auto principal_q = raw_query_param(query, "principal", 26);
        if (principal_q.present) {
            const auto parsed =
                principal_q.valid ? parse_pid(principal_q.value) : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "principal must be a non-nil ULID");
            }
            request.principal = *parsed;
        }
        auto page = co_await impl.cell_offload<Result<scene::SceneVisitorPage>>(
            [gateway, request]() { return gateway->list_scene_visitors(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array visitors;
        for (const auto& grant : (**page).visitors) {
            bj::object item;
            item["grant"] = grant.id.str();
            item["principal"] = grant.principal.str();
            item["permissions"] = static_cast<std::uint64_t>(grant.permissions);
            item["issued_by"] = grant.issued_by.str();
            item["issued_at_ms"] = grant.issued_at.value;
            if (grant.expires_at) item["expires_at_ms"] = grant.expires_at->value;
            if (grant.revoked_at) item["revoked_at_ms"] = grant.revoked_at->value;
            visitors.push_back(std::move(item));
        }
        bj::object response;
        response["scene"] = scene_key.scene.str();
        response["visitors"] = std::move(visitors);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // POST /v1/cell/worlds/{world}/scenes/{scene}/visitors/{grant}/revoke
    if (req.method() == http::verb::post && seg.size() == 9 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "visitors" && seg[8] == "revoke") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto grant = cell_http::parse_path_id<scene::SceneVisitorGrantId>(
            seg[7], "grant");
        if (!grant) co_return err_res(400, "validation_failed", grant.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const world::WorldKey world_key{*tenant, *world_id};
        CellRevokeSceneVisitorRequest request;
        request.world = world_key;
        request.actor = cred->principal;
        request.command = *command;
        request.scene = *scene_id;
        request.grant = *grant;

        auto outcome = co_await impl.cell_offload<CellWorldCommandOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->revoke_scene_visitor(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* confirmed = std::get_if<CellWorldCommandResult>(&*outcome)) {
            impl.publish_cell(
                StreamKey{world_key.tenant, world::world_stream_id(world_key.world)});
            // Revoking the visitor capability removes scene read access: re-validate the
            // scene's subscribers now instead of waiting for the next message.
            impl.publish_scene(scene::SceneKey{world_key.tenant, world_key.world, *scene_id});
            co_return cell_http::world_command_response(*confirmed, world_key);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/scenes/{scene}/enter
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "enter") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);
        const auto ttl = cell_http::scene_ttl_field(*body);
        if (!ttl) co_return err_res(400, "validation_failed", ttl.error().message);

        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};
        CellEnterSceneRequest request;
        request.key = scene_key;
        request.actor = cred->principal;
        request.command = *command;
        request.owner_cell = *owner_cell;
        request.owner_epoch = OwnerEpoch{impl.cfg().cell.owner_epoch};
        request.ttl_ms = *ttl;

        auto outcome = co_await impl.cell_offload<scene::ScenePresenceOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->enter_scene(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* present = std::get_if<scene::ScenePresenceResult>(&*outcome)) {
            co_return cell_http::scene_presence_response(*present);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/scenes/{scene}/leave
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "leave") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};
        CellLeaveSceneRequest request;
        request.key = scene_key;
        request.actor = cred->principal;
        request.command = *command;
        request.owner_cell = *owner_cell;
        request.owner_epoch = OwnerEpoch{impl.cfg().cell.owner_epoch};

        auto outcome = co_await impl.cell_offload<scene::SceneLeaveOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->leave_scene(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* left = std::get_if<scene::SceneLeaveResult>(&*outcome)) {
            co_return cell_http::scene_leave_response(*left, scene_key, cred->principal);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/scenes/{scene}/heartbeat
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "heartbeat") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);
        const auto generation = cell_http::scene_positive_u64_field(
            *body, "generation", "generation must be a positive integer");
        if (!generation) {
            co_return err_res(400, "validation_failed", generation.error().message);
        }
        const auto ttl = cell_http::scene_ttl_field(*body);
        if (!ttl) co_return err_res(400, "validation_failed", ttl.error().message);

        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};
        CellHeartbeatSceneRequest request;
        request.key = scene_key;
        request.actor = cred->principal;
        request.command = *command;
        request.owner_cell = *owner_cell;
        request.owner_epoch = OwnerEpoch{impl.cfg().cell.owner_epoch};
        request.expected_generation = *generation;
        request.ttl_ms = *ttl;

        auto outcome = co_await impl.cell_offload<scene::ScenePresenceOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->heartbeat_scene(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* present = std::get_if<scene::ScenePresenceResult>(&*outcome)) {
            co_return cell_http::scene_presence_response(*present);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/scenes/{scene}/messages
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "messages") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);
        auto message_body = cell_http::scene_body_hex_field(*body);
        if (!message_body) {
            co_return err_res(400, "validation_failed", message_body.error().message);
        }

        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};
        CellSendSceneMessageRequest request;
        request.key = scene_key;
        request.sender = cred->principal;
        request.command = *command;
        request.owner_cell = *owner_cell;
        request.owner_epoch = OwnerEpoch{impl.cfg().cell.owner_epoch};
        request.body = std::move(*message_body);

        auto outcome = co_await impl.cell_offload<scene::SceneMessageOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->send_scene_message(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* recorded = std::get_if<scene::SceneMessageResult>(&*outcome)) {
            // Notifications carry no payload and replayed sends are deduplicated by each
            // subscriber cursor, so a confirmed result (fresh or replayed) always notifies.
            impl.publish_scene(scene_key);
            co_return cell_http::scene_message_response(*recorded);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/worlds/{world}/scenes/{scene}/messages
    if (req.method() == http::verb::get && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "messages") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);

        const auto after_q = cell_http::query_u64_checked(query, "after");
        if (after_q.present && !after_q.valid) {
            co_return err_res(400, "validation_failed",
                              "after must be a non-negative integer");
        }
        if (after_q.present &&
            after_q.value >
                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            co_return err_res(400, "validation_failed",
                              "after must be a non-negative integer");
        }
        const auto limit_q = cell_http::query_u64_checked(query, "limit");
        if (limit_q.present && !limit_q.valid) {
            co_return err_res(400, "validation_failed",
                              "limit must be a non-negative integer");
        }
        if (limit_q.present && (limit_q.value == 0 ||
                                limit_q.value > scene::max_scene_message_page_rows)) {
            co_return err_res(413, "scene.page_bound_invalid",
                              "message page limit is out of range");
        }
        const auto max_bytes_q = cell_http::query_u64_checked(query, "max_bytes");
        if (max_bytes_q.present && !max_bytes_q.valid) {
            co_return err_res(400, "validation_failed",
                              "max_bytes must be a non-negative integer");
        }
        if (max_bytes_q.present && (max_bytes_q.value == 0 ||
                                    max_bytes_q.value > scene::max_scene_message_page_bytes)) {
            co_return err_res(413, "scene.page_bound_invalid",
                              "message page byte bound is out of range");
        }

        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};
        CellSceneMessageReadRequest request;
        request.key = scene_key;
        request.reader = cred->principal;
        request.after_seq = after_q.present ? after_q.value : 0;
        request.limit = limit_q.present ? static_cast<std::uint32_t>(limit_q.value)
                                        : static_cast<std::uint32_t>(64);
        request.max_bytes = max_bytes_q.present
                                ? static_cast<std::uint32_t>(max_bytes_q.value)
                                : static_cast<std::uint32_t>(64 * 1024);
        if (const auto include_hidden = cell_http::query_text(query, "include_hidden");
            include_hidden) {
            if (*include_hidden != "0" && *include_hidden != "1") {
                co_return err_res(400, "validation_failed",
                                  "include_hidden must be 0 or 1");
            }
            request.include_hidden = *include_hidden == "1";
        }

        auto page = co_await impl.cell_offload<Result<scene::SceneMessagePage>>(
            [gateway, request]() { return gateway->list_scene_messages(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        const auto& p = **page;
        bj::array messages;
        for (const auto& message : p.messages) {
            messages.push_back(cell_http::scene_message_json(message));
        }
        bj::object response;
        response["scene"] = scene_key.scene.str();
        response["messages"] = std::move(messages);
        response["more"] = p.more;
        response["upper_seq"] = p.upper_seq;
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/worlds/{world}/scenes/{scene}/governance
    if (req.method() == http::verb::get && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "governance") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);

        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};
        CellSceneReadRequest request;
        request.key = scene_key;
        request.reader = cred->principal;
        auto policy = co_await impl.cell_offload<Result<scene::SceneRetentionPolicyView>>(
            [gateway, request]() { return gateway->get_scene_retention(request); });
        if (!policy) co_return err_res(503, policy.error().code, policy.error().message);
        if (!policy->has_value()) {
            co_return err_res(cell_http::status_for(policy->error()), policy->error().code,
                              policy->error().message);
        }
        bj::object response;
        response["scene"] = scene_key.scene.str();
        response["world"] = scene_key.world.str();
        response["tenant"] = scene_key.tenant.str();
        response["retention_ms"] = (**policy).retention_ms;
        response["revision"] = (**policy).revision;
        if ((**policy).updated_at) {
            response["updated_at_ms"] = (**policy).updated_at->value;
        }
        if ((**policy).updated_by) {
            response["updated_by"] = (**policy).updated_by->str();
        }
        if ((**policy).command) response["command"] = (**policy).command->str();
        co_return json_res(200, std::move(response));
    }

    // POST /v1/cell/worlds/{world}/scenes/{scene}/retention
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "retention") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto retention = cell_http::scene_retention_field(*body);
        if (!retention) co_return err_res(400, "validation_failed", retention.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};
        CellSetSceneRetentionRequest request;
        request.key = scene_key;
        request.actor = cred->principal;
        request.command = *command;
        request.owner_cell = *owner_cell;
        request.owner_epoch = OwnerEpoch{impl.cfg().cell.owner_epoch};
        request.retention_ms = *retention;
        auto outcome = co_await impl.cell_offload<scene::SceneRetentionOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->set_scene_retention(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* recorded = std::get_if<scene::SceneRetentionResult>(&*outcome)) {
            bj::object response;
            response["state"] = "retention_set";
            response["replayed"] = recorded->replayed;
            response["scene"] = scene_key.scene.str();
            response["world"] = scene_key.world.str();
            response["tenant"] = scene_key.tenant.str();
            response["retention_ms"] = recorded->policy.retention_ms;
            response["revision"] = recorded->policy.revision;
            if (recorded->policy.updated_at) {
                response["updated_at_ms"] = recorded->policy.updated_at->value;
            }
            if (recorded->policy.updated_by) {
                response["updated_by"] = recorded->policy.updated_by->str();
            }
            if (recorded->policy.command) {
                response["command"] = recorded->policy.command->str();
            }
            co_return json_res(recorded->replayed ? 200 : 201, std::move(response));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/scenes/{scene}/messages/{seq}/moderation
    if (req.method() == http::verb::post && seg.size() == 9 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "messages" && seg[8] == "moderation") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto seq = cell_http::scene_seq_path(seg[7]);
        if (!seq) co_return err_res(400, "validation_failed", seq.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto action = cell_http::scene_moderation_action_field(*body);
        if (!action) co_return err_res(400, "validation_failed", action.error().message);
        const auto reason = cell_http::scene_moderation_reason_field(*body);
        if (!reason) co_return err_res(400, "validation_failed", reason.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};
        CellModerateSceneMessageRequest request;
        request.key = scene_key;
        request.actor = cred->principal;
        request.command = *command;
        request.owner_cell = *owner_cell;
        request.owner_epoch = OwnerEpoch{impl.cfg().cell.owner_epoch};
        request.seq = *seq;
        request.action = *action;
        request.reason = *reason;
        auto outcome = co_await impl.cell_offload<scene::SceneModerationOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->moderate_scene_message(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* recorded = std::get_if<scene::SceneMessageModerationResult>(&*outcome)) {
            bj::object response;
            response["state"] = "moderated";
            response["replayed"] = recorded->replayed;
            response["scene"] = scene_key.scene.str();
            response["world"] = scene_key.world.str();
            response["tenant"] = scene_key.tenant.str();
            response["seq"] = recorded->event.seq;
            response["moderation"] =
                cell_http::scene_moderation_json(recorded->event);
            co_return json_res(recorded->replayed ? 200 : 201, std::move(response));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/worlds/{world}/scenes/{scene}/messages/{seq}/moderation
    if (req.method() == http::verb::get && seg.size() == 9 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "messages" && seg[8] == "moderation") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const auto seq = cell_http::scene_seq_path(seg[7]);
        if (!seq) co_return err_res(400, "validation_failed", seq.error().message);

        const auto limit_q = cell_http::query_u64_checked(query, "limit");
        if (limit_q.present && !limit_q.valid) {
            co_return err_res(400, "validation_failed",
                              "limit must be a non-negative integer");
        }
        if (limit_q.present &&
            (limit_q.value == 0 || limit_q.value > scene::max_scene_moderation_page_rows)) {
            co_return err_res(413, "scene.page_bound_invalid",
                              "moderation page limit is out of range");
        }
        const auto after_q = cell_http::query_u64_checked(query, "after_revision");
        if (after_q.present && !after_q.valid) {
            co_return err_res(400, "validation_failed",
                              "after_revision must be a non-negative integer");
        }
        if (after_q.present &&
            after_q.value >
                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            co_return err_res(400, "validation_failed",
                              "after_revision must be a non-negative integer");
        }

        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};
        CellSceneModerationReadRequest request;
        request.key = scene_key;
        request.reader = cred->principal;
        request.seq = *seq;
        request.after_revision = after_q.present ? after_q.value : 0;
        request.limit = limit_q.present
                            ? static_cast<std::uint32_t>(limit_q.value)
                            : scene::default_scene_moderation_page_rows;
        auto page = co_await impl.cell_offload<Result<scene::SceneModerationPage>>(
            [gateway, request]() { return gateway->list_scene_message_moderation(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array events;
        for (const auto& event : (**page).events) {
            events.push_back(cell_http::scene_moderation_json(event));
        }
        bj::object response;
        response["scene"] = scene_key.scene.str();
        response["world"] = scene_key.world.str();
        response["tenant"] = scene_key.tenant.str();
        response["seq"] = *seq;
        response["moderation"] = std::move(events);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/worlds/{world}/scenes/{scene}/participants (bounded keyset page)
    if (req.method() == http::verb::get && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "participants") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};

        CellSceneParticipantListRequest request;
        request.key = scene_key;
        request.reader = cred->principal;
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 ||
             limit.value > scene::max_scene_member_list_limit)) {
            co_return err_res(400, "validation_failed", "limit must be 1..1024");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after_q = raw_query_param(query, "after_principal", 26);
        if (after_q.present) {
            const auto parsed = after_q.valid ? parse_pid(after_q.value) : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "after_principal must be a non-nil ULID");
            }
            request.after_principal = *parsed;
        }
        auto page = co_await impl.cell_offload<Result<scene::SceneParticipantPage>>(
            [gateway, request]() { return gateway->list_scene_participants(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array items;
        for (const auto& participant : (**page).participants) {
            bj::object item;
            item["principal"] = participant.principal.str();
            item["present"] = participant.present;
            item["joined_at_ms"] = participant.joined_at.value;
            if (participant.left_at) item["left_at_ms"] = participant.left_at->value;
            if (participant.presence) {
                bj::object presence;
                presence["generation"] = participant.presence->generation;
                presence["last_heartbeat_ms"] =
                    participant.presence->last_heartbeat_at.value;
                presence["expires_at_ms"] = participant.presence->expires_at.value;
                item["presence"] = std::move(presence);
            }
            items.push_back(std::move(item));
        }
        bj::object response;
        response["scene"] = scene_key.scene.str();
        response["participants"] = std::move(items);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/worlds/{world}/scenes/{scene}/presence (bounded keyset page)
    if (req.method() == http::verb::get && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "scenes" && seg[6] == "presence") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scene_id = cell_http::parse_path_id<scene::SceneId>(seg[5], "scene");
        if (!scene_id) co_return err_res(400, "validation_failed", scene_id.error().message);
        const scene::SceneKey scene_key{*tenant, *world_id, *scene_id};

        CellScenePresenceListRequest request;
        request.key = scene_key;
        request.reader = cred->principal;
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 ||
             limit.value > scene::max_scene_member_list_limit)) {
            co_return err_res(400, "validation_failed", "limit must be 1..1024");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after_q = raw_query_param(query, "after_principal", 26);
        if (after_q.present) {
            const auto parsed = after_q.valid ? parse_pid(after_q.value) : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "after_principal must be a non-nil ULID");
            }
            request.after_principal = *parsed;
        }
        auto page = co_await impl.cell_offload<Result<scene::ScenePresencePage>>(
            [gateway, request]() { return gateway->list_scene_presence(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array items;
        for (const auto& entry : (**page).presence) {
            items.push_back(cell_http::scene_presence_json(entry));
        }
        bj::object response;
        response["scene"] = scene_key.scene.str();
        response["presence"] = std::move(items);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // ══ F3 scoped memory ═══════════════════════════════════════════════════
    // GET /v1/cell/worlds/{world}/memories/governance — scope retention policy.
    if (req.method() == http::verb::get && seg.size() == 6 && seg[2] == "worlds" &&
        seg[4] == "memories" && seg[5] == "governance") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto scope = cell_http::memory_scope_from_query(query, *tenant, *world_id,
                                                              cred->principal);
        if (!scope) co_return err_res(400, "validation_failed", scope.error().message);
        auto policy = co_await impl.cell_offload<
            Result<memory::MemoryRetentionPolicyView>>(
            [gateway, scope = *scope]() { return gateway->get_memory_retention(scope); });
        if (!policy) co_return err_res(503, policy.error().code, policy.error().message);
        if (!policy->has_value()) {
            co_return err_res(cell_http::status_for(policy->error()), policy->error().code,
                              policy->error().message);
        }
        bj::object response = cell_http::memory_retention_policy_json(**policy);
        response["state"] = "ok";
        co_return json_res(200, std::move(response));
    }

    // POST /v1/cell/worlds/{world}/memories/governance/retention — record one
    // append-only scope retention policy revision (0 disables expiry).
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "memories" && seg[5] == "governance" && seg[6] == "retention") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto scope = cell_http::memory_scope_from_body(*body, *tenant, *world_id,
                                                            cred->principal);
        if (!scope) co_return err_res(400, "validation_failed", scope.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);
        if (cell_http::field(*body, "retention_ms") == nullptr) {
            co_return err_res(400, "validation_failed", "retention_ms is required");
        }
        const auto retention = cell_http::i64_field(*body, "retention_ms");
        if (!retention) {
            co_return err_res(400, "validation_failed", "retention_ms is invalid");
        }
        if (!memory::valid_memory_retention_ms(*retention)) {
            co_return err_res(400, "validation_failed",
                              "retention_ms must be 0 or 100..315360000000");
        }
        CellMemoryRetentionRequest request;
        request.scope = *scope;
        request.retention_ms = *retention;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellMemoryRetentionOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->set_memory_retention(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* recorded = std::get_if<memory::MemoryRetentionResult>(&*outcome)) {
            bj::object response =
                cell_http::memory_retention_policy_json(recorded->policy);
            response["state"] = "retention_set";
            response["replayed"] = recorded->replayed;
            co_return json_res(recorded->replayed ? 200 : 201, std::move(response));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/memories/{memory}/forget — irreversible
    // terminal forget marker; authority rows stay as non-disclosed audit evidence.
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "memories" && seg[6] == "forget") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto memory = cell_http::parse_path_id<memory::MemoryId>(seg[5], "memory");
        if (!memory) co_return err_res(400, "validation_failed", memory.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto scope = cell_http::memory_scope_from_body(*body, *tenant, *world_id,
                                                            cred->principal);
        if (!scope) co_return err_res(400, "validation_failed", scope.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);
        CellMemoryForgetRequest request;
        request.scope = *scope;
        request.memory = *memory;
        request.reason = cell_http::string_field(*body, "reason").value_or(std::string{});
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellMemoryForgetOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->forget_memory(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* recorded = std::get_if<memory::MemoryForgetResult>(&*outcome)) {
            bj::object response = cell_http::memory_forget_json(recorded->forget);
            response["state"] = "forgotten";
            response["replayed"] = recorded->replayed;
            co_return json_res(recorded->replayed ? 200 : 201, std::move(response));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/worlds/{world}/memories/{memory}/forget — immutable forget evidence.
    if (req.method() == http::verb::get && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "memories" && seg[6] == "forget") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto memory = cell_http::parse_path_id<memory::MemoryId>(seg[5], "memory");
        if (!memory) co_return err_res(400, "validation_failed", memory.error().message);
        const auto scope = cell_http::memory_scope_from_query(query, *tenant, *world_id,
                                                              cred->principal);
        if (!scope) co_return err_res(400, "validation_failed", scope.error().message);
        auto forget = co_await impl.cell_offload<Result<memory::MemoryForgetView>>(
            [gateway, scope = *scope, memory = *memory]() {
                return gateway->get_memory_forget(scope, memory);
            });
        if (!forget) co_return err_res(503, forget.error().code, forget.error().message);
        if (!forget->has_value()) {
            co_return err_res(cell_http::status_for(forget->error()), forget->error().code,
                              forget->error().message);
        }
        bj::object response = cell_http::memory_forget_json(**forget);
        response["state"] = "ok";
        co_return json_res(200, std::move(response));
    }

    // POST /v1/cell/worlds/{world}/memories — append one immutable candidate revision.
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "memories") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto scope = cell_http::memory_scope_from_body(*body, *tenant, *world_id,
                                                            cred->principal);
        if (!scope) co_return err_res(400, "validation_failed", scope.error().message);
        const auto memory = cell_http::id_field<memory::MemoryId>(*body, "memory");
        if (!memory || memory->is_nil())
            co_return err_res(400, "validation_failed", "memory must be a non-nil ULID");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellMemoryPutRequest request;
        request.scope = *scope;
        request.memory = *memory;
        request.command = *command;
        if (const auto* value = cell_http::field(*body, "expected_revision");
            value != nullptr && !value->is_null()) {
            const auto expected = cell_http::i64_field(*body, "expected_revision");
            if (!expected || *expected < 0) {
                co_return err_res(400, "validation_failed",
                                  "expected_revision must be a non-negative integer");
            }
            request.expected_revision = static_cast<std::uint64_t>(*expected);
        }
        auto kind = cell_http::memory_kind_field(*body);
        if (!kind) co_return err_res(400, "validation_failed", kind.error().message);
        request.input.kind = *kind;
        const auto content = cell_http::string_field(*body, "content");
        if (!content) co_return err_res(400, "validation_failed", "content is required");
        request.input.content = *content;
        auto structure = cell_http::memory_structure_field(*body);
        if (!structure) co_return err_res(400, "validation_failed", structure.error().message);
        request.input.structure = std::move(*structure);
        if (const auto* value = cell_http::field(*body, "valid_from_ms");
            value != nullptr && !value->is_null()) {
            const auto parsed = cell_http::i64_field(*body, "valid_from_ms");
            if (!parsed || *parsed < 0)
                co_return err_res(400, "validation_failed", "valid_from_ms is invalid");
            request.input.valid_from_ms = *parsed;
        }
        if (const auto* value = cell_http::field(*body, "valid_to_ms");
            value != nullptr && !value->is_null()) {
            const auto parsed = cell_http::i64_field(*body, "valid_to_ms");
            if (!parsed || *parsed < 0)
                co_return err_res(400, "validation_failed", "valid_to_ms is invalid");
            request.input.valid_to_ms = *parsed;
        }
        if (const auto* value = cell_http::field(*body, "observed_at_ms");
            value != nullptr && !value->is_null()) {
            const auto parsed = cell_http::i64_field(*body, "observed_at_ms");
            if (!parsed || *parsed < 0)
                co_return err_res(400, "validation_failed", "observed_at_ms is invalid");
            request.input.observed_at_ms = *parsed;
        }
        if (const auto confidence = cell_http::memory_number_field(*body, "confidence");
            confidence) request.input.confidence = *confidence;
        if (const auto importance = cell_http::memory_number_field(*body, "importance");
            importance) request.input.importance = *importance;
        if (const auto* value = cell_http::field(*body, "decay_half_life_ms");
            value != nullptr && !value->is_null()) {
            const auto parsed = cell_http::i64_field(*body, "decay_half_life_ms");
            if (!parsed || *parsed < 0)
                co_return err_res(400, "validation_failed", "decay_half_life_ms is invalid");
            request.input.decay_half_life_ms = *parsed;
        }
        if (const auto* value = cell_http::field(*body, "source_seq");
            value != nullptr && !value->is_null()) {
            const auto parsed = cell_http::i64_field(*body, "source_seq");
            if (!parsed || *parsed <= 0)
                co_return err_res(400, "validation_failed", "source_seq must be >= 1");
            request.input.source_seq = static_cast<std::uint64_t>(*parsed);
        }
        if (const auto inducer = cell_http::string_field(*body, "inducer_version");
            inducer) request.input.inducer_version = *inducer;

        auto outcome = co_await impl.cell_offload<CellMemoryPutOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->put_memory_revision(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* recorded = std::get_if<memory::MemoryRevisionResult>(&*outcome)) {
            bj::object response = cell_http::memory_scope_json(recorded->scope);
            response["state"] = "recorded";
            response["replayed"] = recorded->replayed;
            response["memory"] = recorded->memory.str();
            response["revision"] = recorded->revision;
            response["overlay_revision"] = recorded->overlay_revision;
            response["overlay_base_revision"] = recorded->overlay_base_revision;
            response["effective_state"] =
                memory::memory_effective_state_name(recorded->effective_state);
            response["overlay"] = cell_http::memory_overlay_json(recorded->overlay,
                                                                 recorded->effective_state);
            co_return json_res(recorded->replayed ? 200 : 201, std::move(response));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/worlds/{world}/memories/{memory}/reviews
    if (req.method() == http::verb::post && seg.size() == 7 && seg[2] == "worlds" &&
        seg[4] == "memories" && seg[6] == "reviews") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto memory = cell_http::parse_path_id<memory::MemoryId>(seg[5], "memory");
        if (!memory) co_return err_res(400, "validation_failed", memory.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto scope = cell_http::memory_scope_from_body(*body, *tenant, *world_id,
                                                            cred->principal);
        if (!scope) co_return err_res(400, "validation_failed", scope.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellMemoryReviewRequest request;
        request.scope = *scope;
        request.memory = *memory;
        request.command = *command;
        const auto candidate = cell_http::i64_field(*body, "expected_candidate_revision");
        if (!candidate || *candidate <= 0)
            co_return err_res(400, "validation_failed",
                              "expected_candidate_revision must be positive");
        request.expected_candidate_revision = static_cast<std::uint64_t>(*candidate);
        const auto overlay = cell_http::i64_field(*body, "expected_overlay_revision");
        if (!overlay || *overlay < 0)
            co_return err_res(400, "validation_failed",
                              "expected_overlay_revision must be non-negative");
        request.expected_overlay_revision = static_cast<std::uint64_t>(*overlay);
        auto op = cell_http::memory_overlay_op_field(*body);
        if (!op) co_return err_res(400, "validation_failed", op.error().message);
        request.op = *op;
        if (const auto content = cell_http::string_field(*body, "content"); content) {
            request.content = *content;
        }
        if (const auto importance = cell_http::memory_number_field(*body, "importance");
            importance) request.importance = *importance;
        if (const auto* value = cell_http::field(*body, "merge_target");
            value != nullptr && !value->is_null()) {
            const auto merge_target_id =
                cell_http::id_field<memory::MemoryId>(*body, "merge_target");
            if (!merge_target_id || merge_target_id->is_nil())
                co_return err_res(400, "validation_failed",
                                  "merge_target must be a non-nil ULID");
            request.merge_target = *merge_target_id;
        }

        auto outcome = co_await impl.cell_offload<CellMemoryReviewOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->review_memory(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* recorded = std::get_if<memory::MemoryReviewResult>(&*outcome)) {
            bj::object response = cell_http::memory_scope_json(recorded->scope);
            response["state"] = "recorded";
            response["replayed"] = recorded->replayed;
            response["memory"] = recorded->memory.str();
            response["candidate_revision"] = recorded->candidate_revision;
            response["overlay_revision"] = recorded->overlay_revision;
            response["overlay_base_revision"] = recorded->overlay_base_revision;
            response["effective_state"] =
                memory::memory_effective_state_name(recorded->effective_state);
            response["overlay"] = cell_http::memory_overlay_json(recorded->overlay,
                                                                 recorded->effective_state);
            co_return json_res(200, std::move(response));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // ══ RMContext pinned recall context ledger ═════════════════════════════
    // POST /v1/cell/worlds/{world}/memory-contexts — materialize (idempotent by binding).
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "memory-contexts") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto cross_q = cell_http::cross_owner_query(query, cred->principal);
        if (!cross_q) co_return err_res(400, "validation_failed", cross_q.error().message);

        memory::MemoryContextPinRequest pin;
        pin.recall.scope = memory::MemoryScope{*tenant, *world_id, cross_q->owner,
                                               cred->principal, SessionId{}};
        pin.recall.requester = cross_q->requester;
        pin.recall.share_grant = cross_q->share;
        if (const auto* pv = cell_http::field(*body, "persona"); pv && !pv->is_null()) {
            const auto persona = cell_http::id_field<PrincipalId>(*body, "persona");
            if (!persona || persona->is_nil())
                co_return err_res(400, "validation_failed", "persona must be a non-nil ULID");
            pin.recall.scope.persona = *persona;
        } else {
            pin.recall.scope.persona = cross_q->owner;
        }
        const auto session = cell_http::id_field<SessionId>(*body, "session");
        if (!session || session->is_nil())
            co_return err_res(400, "validation_failed", "session must be a non-nil ULID");
        pin.recall.scope.session = *session;
        if (const auto* qv = cell_http::field(*body, "q"); qv && !qv->is_null()) {
            if (!qv->is_string())
                co_return err_res(400, "validation_failed", "q must be a string");
            const auto& sv = qv->as_string();
            pin.recall.query.assign(sv.data(), sv.size());
            if (pin.recall.query.size() > memory::max_scoped_memory_query)
                co_return err_res(400, "validation_failed", "q exceeds maximum length");
        }
        const auto int_field = [&](const char* name, std::int64_t lo, std::int64_t hi,
                                   std::int64_t def, std::int64_t& out) -> bool {
            const auto* v = cell_http::field(*body, name);
            if (v == nullptr || v->is_null()) { out = def; return true; }
            if (!v->is_int64() || v->as_int64() < lo || v->as_int64() > hi) return false;
            out = v->as_int64();
            return true;
        };
        std::int64_t turn_seq{}, ttl_ms{}, limit{};
        if (!int_field("turn_seq", 0, std::numeric_limits<std::int64_t>::max(), 0, turn_seq) ||
            !int_field("ttl_ms", memory::min_memory_context_ttl_ms,
                       memory::max_memory_context_ttl_ms, 60000, ttl_ms) ||
            !int_field("limit", 1, static_cast<std::int64_t>(memory::max_memory_context_items),
                       10, limit)) {
            co_return err_res(400, "validation_failed", "turn_seq, ttl_ms or limit out of range");
        }
        pin.turn_seq = static_cast<std::uint64_t>(turn_seq);
        pin.ttl_ms = ttl_ms;
        pin.recall.limit = static_cast<std::uint32_t>(limit);
        if (const auto* vv = cell_http::field(*body, "mode"); vv && !vv->is_null()) {
            if (!vv->is_string()) co_return err_res(400, "validation_failed", "mode invalid");
            const auto& sv = vv->as_string();
            const auto m = memory::memory_recall_mode_from_name(
                std::string_view{sv.data(), sv.size()});
            if (!m) co_return err_res(400, "validation_failed", "mode must be lexical, hybrid or vector");
            pin.recall.mode = *m;
        }
        if (const auto* vv = cell_http::field(*body, "vector_consistency"); vv && !vv->is_null()) {
            if (!vv->is_string())
                co_return err_res(400, "validation_failed", "vector_consistency invalid");
            const auto& sv = vv->as_string();
            const auto vc = memory::memory_vector_consistency_from_name(
                std::string_view{sv.data(), sv.size()});
            if (!vc)
                co_return err_res(400, "validation_failed",
                                  "vector_consistency must be best_effort or strict");
            pin.recall.vector_consistency = *vc;
        }
        if (const auto* sv = cell_http::field(*body, "session_scope"); sv && !sv->is_null()) {
            if (!sv->is_string())
                co_return err_res(400, "validation_failed", "session_scope invalid");
            const auto& bs = sv->as_string();
            const std::string scope_name{bs.data(), bs.size()};
            if (scope_name == "exact") {}
            else if (scope_name == "lineage") pin.recall.include_ancestors = true;
            else if (scope_name == "persona") pin.recall.include_persona_sessions = true;
            else co_return err_res(400, "validation_failed",
                                   "session_scope must be exact, lineage or persona");
        }
        if (const auto* ov = cell_http::field(*body, "origin"); ov && !ov->is_null()) {
            if (!ov->is_string()) co_return err_res(400, "validation_failed", "origin invalid");
            const auto& bs = ov->as_string();
            const auto o = memory::memory_context_origin_from_name(
                std::string_view{bs.data(), bs.size()});
            if (!o) co_return err_res(400, "validation_failed", "origin must be explicit or autonomy");
            pin.origin = *o;
        }
        if (const auto* lv = cell_http::field(*body, "policy_label"); lv && !lv->is_null()) {
            if (!lv->is_string())
                co_return err_res(400, "validation_failed", "policy_label must be a string");
            const auto& bs = lv->as_string();
            pin.policy_label.assign(bs.data(), bs.size());
        }
        auto outcome = co_await impl.cell_offload<Result<memory::MemoryContextView>>(
            [gateway, pin = std::move(pin)]() mutable {
                return gateway->pin_memory_context(pin);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (!outcome->has_value())
            co_return err_res(cell_http::status_for(outcome->error()), outcome->error().code,
                              outcome->error().message);
        co_return json_res((**outcome).replayed ? 200 : 201,
                           cell_http::memory_context_json(**outcome));
    }

    // GET /v1/cell/worlds/{world}/memory-contexts?session=&turn_seq=&policy_digest=
    if (req.method() == http::verb::get && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "memory-contexts") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto sid_q = raw_query_param(query, "session", 32);
        const auto pd_q = raw_query_param(query, "policy_digest", 64);
        if (!sid_q.present || !sid_q.valid || !pd_q.present || !pd_q.valid)
            co_return err_res(400, "validation_failed",
                              "session and policy_digest query params are required");
        const auto sid = SessionId::from_string(sid_q.value);
        if (!sid || sid->is_nil())
            co_return err_res(400, "validation_failed", "session must be a non-nil ULID");
        if (pd_q.value.size() != 64)
            co_return err_res(400, "validation_failed", "policy_digest must be 64 hex chars");
        ContentId pd{};
        for (std::size_t i = 0; i < 32; ++i) {
            unsigned byte = 0;
            const auto r = std::from_chars(pd_q.value.data() + i * 2,
                                           pd_q.value.data() + i * 2 + 2, byte, 16);
            if (r.ec != std::errc{} || r.ptr != pd_q.value.data() + i * 2 + 2)
                co_return err_res(400, "validation_failed", "policy_digest must be hex");
            pd.bytes[i] = static_cast<std::byte>(byte);
        }
        const auto ts_q = cell_http::query_u64_checked(query, "turn_seq");
        if (ts_q.present && (!ts_q.valid ||
                             ts_q.value > static_cast<std::uint64_t>(
                                              std::numeric_limits<std::int64_t>::max())))
            co_return err_res(400, "validation_failed", "turn_seq invalid");
        memory::GetMemoryContextRequest request;
        request.tenant = *tenant;
        request.world = *world_id;
        request.requester = cred->principal;
        request.session = *sid;
        request.turn_seq = ts_q.present ? ts_q.value : 0;
        request.policy_digest = pd;
        auto outcome = co_await impl.cell_offload<Result<memory::MemoryContextView>>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->get_memory_context(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (!outcome->has_value())
            co_return err_res(cell_http::status_for(outcome->error()), outcome->error().code,
                              outcome->error().message);
        co_return json_res(200, cell_http::memory_context_json(**outcome));
    }

    // GET /v1/cell/worlds/{world}/memory-contexts/{context_id}
    if (req.method() == http::verb::get && seg.size() == 6 && seg[2] == "worlds" &&
        seg[4] == "memory-contexts") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto cid = memory::MemoryContextId::from_string(seg[5]);
        if (!cid || cid->is_nil())
            co_return err_res(400, "validation_failed", "context_id must be a non-nil ULID");
        memory::GetMemoryContextRequest request;
        request.tenant = *tenant;
        request.world = *world_id;
        request.requester = cred->principal;
        request.context_id = *cid;
        auto outcome = co_await impl.cell_offload<Result<memory::MemoryContextView>>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->get_memory_context(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (!outcome->has_value())
            co_return err_res(cell_http::status_for(outcome->error()), outcome->error().code,
                              outcome->error().message);
        co_return json_res(200, cell_http::memory_context_json(**outcome));
    }

    // ══ F3 cross-owner read capability shares ══════════════════════════════
    // POST /v1/cell/worlds/{world}/memory-shares (reply scope; grantor = caller)
    if (req.method() == http::verb::post && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "memory-shares") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);
        const auto grantee = cell_http::id_field<PrincipalId>(*body, "grantee");
        if (!grantee || grantee->is_nil())
            co_return err_res(400, "validation_failed", "grantee must be a non-nil ULID");
        const auto persona = cell_http::id_field<PrincipalId>(*body, "persona");
        if (!persona || persona->is_nil())
            co_return err_res(400, "validation_failed", "persona must be a non-nil ULID");

        CellIssueMemoryShareRequest request;
        request.tenant = *tenant;
        request.world = *world_id;
        request.actor = cred->principal;
        request.grantee = *grantee;
        request.persona = *persona;
        request.command = *command;
        if (const auto* v = cell_http::field(*body, "session"); v && !v->is_null()) {
            const auto sid = cell_http::id_field<SessionId>(*body, "session");
            if (!sid || sid->is_nil())
                co_return err_res(400, "validation_failed", "session must be a non-nil ULID");
            request.session = *sid;
        }
        if (const auto* v = cell_http::field(*body, "permissions"); v && !v->is_null()) {
            if (!v->is_int64() ||
                (v->as_int64() != 1 && v->as_int64() != 2 && v->as_int64() != 3)) {
                co_return err_res(400, "validation_failed",
                                  "permissions must be 1 (read), 2 (recall) or 3 (both)");
            }
            request.permissions = static_cast<std::uint64_t>(v->as_int64());
        }
        if (const auto* v = cell_http::field(*body, "expires_at_ms"); v && !v->is_null()) {
            if (!v->is_int64() || v->as_int64() <= 0)
                co_return err_res(400, "validation_failed", "expires_at_ms must be positive");
            request.expires_at_ms = v->as_int64();
        }
        auto outcome = co_await impl.cell_offload<CellMemoryShareOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->issue_memory_share(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* recorded = std::get_if<memory::MemoryShareResult>(&*outcome)) {
            bj::object response = cell_http::memory_share_json(recorded->grant);
            response["state"] = "recorded";
            response["replayed"] = recorded->replayed;
            co_return json_res(recorded->replayed ? 200 : 201, std::move(response));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/worlds/{world}/memory-shares (read scope; issued or received page)
    if (req.method() == http::verb::get && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "memory-shares") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        memory::MemoryShareListRequest request;
        request.tenant = *tenant;
        request.world = *world_id;
        request.requester = cred->principal;
        if (const auto dir_q = raw_query_param(query, "direction", 16); dir_q.present) {
            if (!dir_q.valid || (dir_q.value != "issued" && dir_q.value != "received"))
                co_return err_res(400, "validation_failed", "direction must be issued or received");
            request.direction = dir_q.value == "issued" ? memory::MemoryShareDirection::issued
                                                        : memory::MemoryShareDirection::received;
        }
        if (const auto st_q = raw_query_param(query, "state", 16); st_q.present) {
            const auto st = st_q.valid ? memory::memory_share_state_from_name(st_q.value)
                                       : std::nullopt;
            if (!st)
                co_return err_res(400, "validation_failed",
                                  "state must be active, expired, revoked or all");
            request.state = *st;
        }
        const auto limit_q = raw_query_param(query, "limit", 20);
        if (limit_q.present) {
            const auto v = limit_q.valid ? parse_u64_text(limit_q.value) : std::nullopt;
            if (!v || *v == 0 || *v > memory::max_memory_share_list_limit)
                co_return err_res(400, "validation_failed", "limit must be 1..256");
            request.limit = static_cast<std::uint32_t>(*v);
        }
        if (const auto after_q = raw_query_param(query, "after_grant", 32); after_q.present) {
            const auto gid = after_q.valid ? memory::MemoryShareId::from_string(after_q.value)
                                           : std::optional<memory::MemoryShareId>{};
            if (!gid || gid->is_nil())
                co_return err_res(400, "validation_failed", "after_grant must be a non-nil ULID");
            request.after_grant = *gid;
        }
        if (const auto cp_q = raw_query_param(query, "counterparty", 32); cp_q.present) {
            const auto cid = cp_q.valid ? PrincipalId::from_string(cp_q.value) : std::nullopt;
            if (!cid || cid->is_nil())
                co_return err_res(400, "validation_failed", "counterparty must be a non-nil ULID");
            request.counterparty = *cid;
        }
        auto page = co_await impl.cell_offload<Result<memory::MemorySharePage>>(
            [gateway, request]() { return gateway->list_memory_shares(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value())
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        bj::object response;
        response["state"] = "ok";
        response["direction"] = request.direction == memory::MemoryShareDirection::issued
                                    ? "issued" : "received";
        bj::array items;
        for (const auto& g : (**page).grants) items.push_back(cell_http::memory_share_json(g));
        response["grants"] = std::move(items);
        response["count"] = (**page).grants.size();
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/worlds/{world}/memory-shares/{grant} and POST .../{grant}/revoke
    if (seg.size() == 6 && seg[2] == "worlds" && seg[4] == "memory-shares" &&
        req.method() == http::verb::get) {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto gid = memory::MemoryShareId::from_string(seg[5]);
        if (!gid || gid->is_nil())
            co_return err_res(400, "validation_failed", "grant must be a non-nil ULID");
        auto grant = co_await impl.cell_offload<Result<memory::MemoryShareGrant>>(
            [gateway, request = memory::MemoryShareGetRequest{*tenant, *world_id, *gid,
                                                              cred->principal}]() {
                return gateway->get_memory_share(request);
            });
        if (!grant) co_return err_res(503, grant.error().code, grant.error().message);
        if (!grant->has_value())
            co_return err_res(cell_http::status_for(grant->error()), grant->error().code,
                              grant->error().message);
        bj::object response = cell_http::memory_share_json(**grant);
        response["state"] = "ok";
        co_return json_res(200, std::move(response));
    }

    if (seg.size() == 7 && seg[2] == "worlds" && seg[4] == "memory-shares" &&
        seg[6] == "revoke" && req.method() == http::verb::post) {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto gid = memory::MemoryShareId::from_string(seg[5]);
        if (!gid || gid->is_nil())
            co_return err_res(400, "validation_failed", "grant must be a non-nil ULID");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);
        CellRevokeMemoryShareRequest request;
        request.tenant = *tenant;
        request.world = *world_id;
        request.actor = cred->principal;
        request.grant = *gid;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellMemoryShareOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->revoke_memory_share(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* recorded = std::get_if<memory::MemoryShareResult>(&*outcome)) {
            bj::object response = cell_http::memory_share_json(recorded->grant);
            response["state"] = "recorded";
            response["replayed"] = recorded->replayed;
            co_return json_res(200, std::move(response));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason),
                              rejected->reason.code, rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/worlds/{world}/memories — bounded owner memory listing.
    // owner is always the authenticated caller. Optional persona/session narrow to an
    // exact or single-dimension scope; omitting either merges caller-owned scopes ordered
    // by (persona_id, session_id, memory_id). Defaults to active + retained rows.
    if (req.method() == http::verb::get && seg.size() == 5 && seg[2] == "worlds" &&
        seg[4] == "memories") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);

        const auto cross_q = cell_http::cross_owner_query(query, cred->principal);
        if (!cross_q) co_return err_res(400, "validation_failed", cross_q.error().message);
        memory::MemoryListRequest request;
        request.scope = memory::MemoryListScope{*tenant, *world_id, cross_q->owner};
        request.requester = cross_q->requester;
        request.share_grant = cross_q->share;
        const auto persona_q = raw_query_param(query, "persona", 26);
        if (persona_q.present) {
            const auto parsed = persona_q.valid ? PrincipalId::from_string(persona_q.value)
                                                : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "persona must be a non-nil ULID");
            }
            request.scope.persona = *parsed;
        }
        const auto session_q = raw_query_param(query, "session", 26);
        if (session_q.present) {
            const auto parsed = session_q.valid ? SessionId::from_string(session_q.value)
                                                : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "session must be a non-nil ULID");
            }
            request.scope.session = *parsed;
        }
        const auto kind_q = raw_query_param(query, "kind", 16);
        if (kind_q.present) {
            if (!kind_q.valid) {
                co_return err_res(400, "validation_failed",
                                  "kind must be fact, summary or episode");
            }
            if (kind_q.value == "fact") request.kind = memory::MemoryKind::fact;
            else if (kind_q.value == "summary") request.kind = memory::MemoryKind::summary;
            else if (kind_q.value == "episode") request.kind = memory::MemoryKind::episode;
            else {
                co_return err_res(400, "validation_failed",
                                  "kind must be fact, summary or episode");
            }
        }
        const auto state_q = raw_query_param(query, "state", 16);
        if (state_q.present) {
            if (!state_q.valid) {
                co_return err_res(400, "validation_failed",
                                  "state must be active, deleted, merged or all");
            }
            if (state_q.value == "active") {
                request.effective_state = memory::MemoryEffectiveState::active;
            } else if (state_q.value == "deleted") {
                request.effective_state = memory::MemoryEffectiveState::deleted;
            } else if (state_q.value == "merged") {
                request.effective_state = memory::MemoryEffectiveState::merged;
            } else if (state_q.value == "all") {
                request.effective_state.reset();
            } else {
                co_return err_res(400, "validation_failed",
                                  "state must be active, deleted, merged or all");
            }
        }
        const auto retention_q = raw_query_param(query, "retention", 16);
        if (retention_q.present) {
            if (!retention_q.valid) {
                co_return err_res(400, "validation_failed",
                                  "retention must be retained, expired, forgotten or all");
            }
            if (retention_q.value == "retained") {
                request.retention_state = memory::MemoryRetentionState::retained;
            } else if (retention_q.value == "expired") {
                request.retention_state = memory::MemoryRetentionState::expired;
            } else if (retention_q.value == "forgotten") {
                request.retention_state = memory::MemoryRetentionState::forgotten;
            } else if (retention_q.value == "all") {
                request.retention_state.reset();
            } else {
                co_return err_res(400, "validation_failed",
                                  "retention must be retained, expired, forgotten or all");
            }
        }
        const auto limit_q = raw_query_param(query, "limit", 20);
        if (limit_q.present) {
            const auto parsed = limit_q.valid ? parse_u64_text(limit_q.value) : std::nullopt;
            if (!parsed || *parsed == 0 ||
                *parsed > memory::max_scoped_memory_list_limit) {
                co_return err_res(400, "validation_failed", "limit must be 1..64");
            }
            request.limit = static_cast<std::uint32_t>(*parsed);
        }
        const auto after_memory_q = raw_query_param(query, "after_memory", 26);
        const auto after_persona_q = raw_query_param(query, "after_persona", 26);
        const auto after_session_q = raw_query_param(query, "after_session", 26);
        if (after_persona_q.present != after_session_q.present ||
            (after_persona_q.present && !after_memory_q.present) ||
            (!after_persona_q.present && after_memory_q.present &&
             !(request.scope.persona && request.scope.session))) {
            co_return err_res(400, "validation_failed",
                              "memory cursor requires matching after_persona/after_session/after_memory");
        }
        if (after_memory_q.present) {
            const auto parsed = after_memory_q.valid
                                    ? memory::MemoryId::from_string(after_memory_q.value)
                                    : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "after_memory must be a non-nil ULID");
            }
            request.after_memory = *parsed;
        }
        if (after_persona_q.present) {
            const auto parsed_p = after_persona_q.valid
                                      ? PrincipalId::from_string(after_persona_q.value)
                                      : std::nullopt;
            const auto parsed_s = after_session_q.valid
                                      ? SessionId::from_string(after_session_q.value)
                                      : std::nullopt;
            if (!parsed_p || parsed_p->is_nil() || !parsed_s || parsed_s->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "after_persona and after_session must be non-nil ULIDs");
            }
            request.after_persona = *parsed_p;
            request.after_session = *parsed_s;
        }
        auto page = co_await impl.cell_offload<Result<memory::MemoryListPage>>(
            [gateway, request]() { return gateway->list_memories(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["world"] = world_id->str();
        response["owner"] = request.scope.owner.str();
        response["persona"] = request.scope.persona
                                  ? bj::value(request.scope.persona->str())
                                  : bj::value(nullptr);
        response["session"] = request.scope.session
                                  ? bj::value(request.scope.session->str())
                                  : bj::value(nullptr);
        response["state"] = "ok";
        bj::array items;
        for (const auto& view : (**page).memories) {
            bj::object item;
            item["persona"] = view.scope.persona.str();
            item["session"] = view.scope.session.str();
            item["memory"] = view.memory.str();
            item["kind"] = memory::memory_kind_name(view.revision.kind);
            item["candidate_revision"] = view.candidate_revision;
            item["overlay_revision"] = view.overlay.revision;
            item["effective_state"] =
                memory::memory_effective_state_name(view.effective_state);
            item["retention_state"] =
                memory::memory_retention_state_name(view.retention_state);
            item["content"] = view.effective_content;
            item["effective_importance"] = view.effective_importance;
            item["reviewed"] = view.reviewed;
            item["observed_at_ms"] = view.revision.observed_at_ms;
            item["source_seq"] = view.revision.source_seq;
            item["inducer_version"] = view.revision.inducer_version;
            items.push_back(std::move(item));
        }
        response["memories"] = std::move(items);
        response["count"] = (**page).memories.size();
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/worlds/{world}/memories/{memory}
    if (req.method() == http::verb::get && seg.size() == 6 && seg[2] == "worlds" &&
        seg[4] == "memories" && seg[5] != "recall" && seg[5] != "explain") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto memory = cell_http::parse_path_id<memory::MemoryId>(seg[5], "memory");
        if (!memory) co_return err_res(400, "validation_failed", memory.error().message);
        const auto cross_q = cell_http::cross_owner_query(query, cred->principal);
        if (!cross_q) co_return err_res(400, "validation_failed", cross_q.error().message);
        const auto scope = cell_http::memory_scope_from_query(query, *tenant, *world_id,
                                                              cross_q->owner);
        if (!scope) co_return err_res(400, "validation_failed", scope.error().message);

        CellMemoryGetRequest request;
        request.scope = *scope;
        request.memory = *memory;
        request.requester = cross_q->requester;
        request.share_grant = cross_q->share;
        auto view = co_await impl.cell_offload<Result<memory::MemoryRecordView>>(
            [gateway, request]() { return gateway->get_memory(request); });
        if (!view) co_return err_res(503, view.error().code, view.error().message);
        if (!view->has_value()) {
            co_return err_res(cell_http::status_for(view->error()), view->error().code,
                              view->error().message);
        }
        bj::object response = cell_http::memory_record_json(**view);
        response["state"] = "ok";
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/worlds/{world}/memories/recall|explain
    if (req.method() == http::verb::get && seg.size() == 6 && seg[2] == "worlds" &&
        seg[4] == "memories" && (seg[5] == "recall" || seg[5] == "explain")) {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto world_id = cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!world_id) co_return err_res(400, "validation_failed", world_id.error().message);
        const auto cross_q = cell_http::cross_owner_query(query, cred->principal);
        if (!cross_q) co_return err_res(400, "validation_failed", cross_q.error().message);
        const auto scope = cell_http::memory_scope_from_query(query, *tenant, *world_id,
                                                              cross_q->owner);
        if (!scope) co_return err_res(400, "validation_failed", scope.error().message);

        memory::MemoryRecallRequest request;
        request.scope = *scope;
        request.requester = cross_q->requester;
        request.share_grant = cross_q->share;
        // q/subject/object accept RFC 3986 percent-encoded UTF-8 so long natural-language
        // queries (>128 bytes) and CJK entity filters are never silently dropped.
        const auto q = decoded_query_param(query, "q", memory::max_scoped_memory_query * 3);
        if (q.present) {
            if (!q.valid) {
                co_return err_res(400, "validation_failed",
                                  "q must be non-empty percent-encoded text");
            }
            request.query = q.value;
        }
        if (const auto subject = decoded_query_param(query, "subject",
                                                     memory::max_scoped_memory_subject * 3);
            subject.present) {
            if (!subject.valid) {
                co_return err_res(400, "validation_failed", "subject is invalid");
            }
            request.subject = subject.value;
        }
        if (const auto predicate = raw_query_param(query, "predicate",
                                                   memory::max_scoped_memory_predicate);
            predicate.present) {
            if (!predicate.valid) {
                co_return err_res(400, "validation_failed", "predicate is invalid");
            }
            request.predicate = predicate.value;
        }
        if (const auto object = decoded_query_param(query, "object",
                                                    memory::max_scoped_memory_object * 3);
            object.present) {
            if (!object.valid) {
                co_return err_res(400, "validation_failed", "object is invalid");
            }
            request.object = object.value;
        }
        if (const auto mode_q = raw_query_param(query, "mode", 16); mode_q.present) {
            const auto m = mode_q.valid ? memory::memory_recall_mode_from_name(mode_q.value)
                                        : std::nullopt;
            if (!m)
                co_return err_res(400, "validation_failed",
                                  "mode must be lexical, hybrid or vector");
            request.mode = *m;
        }
        if (const auto vc_q = raw_query_param(query, "vector_consistency", 16); vc_q.present) {
            const auto vc = vc_q.valid
                                ? memory::memory_vector_consistency_from_name(vc_q.value)
                                : std::nullopt;
            if (!vc)
                co_return err_res(400, "validation_failed",
                                  "vector_consistency must be best_effort or strict");
            request.vector_consistency = *vc;
        }
        const auto rrf_q = cell_http::query_u64_checked(query, "rrf_k");
        if (rrf_q.present && (!rrf_q.valid || rrf_q.value == 0 || rrf_q.value > 10000))
            co_return err_res(400, "validation_failed", "rrf_k must be 1..10000");
        if (rrf_q.present) request.rrf_k = static_cast<std::uint32_t>(rrf_q.value);
        const auto vcl_q = cell_http::query_u64_checked(query, "vector_candidate_limit");
        if (vcl_q.present &&
            (!vcl_q.valid || vcl_q.value == 0 ||
             vcl_q.value > memory::max_scoped_memory_candidate_limit)) {
            co_return err_res(400, "validation_failed", "vector_candidate_limit must be 1..1024");
        }
        if (vcl_q.present) {
            request.vector_candidate_limit = static_cast<std::uint32_t>(vcl_q.value);
        }
        const auto lw_q = cell_http::query_u64_checked(query, "lexical_weight_q16");
        if (lw_q.present && (!lw_q.valid || lw_q.value > 65536))
            co_return err_res(400, "validation_failed", "lexical_weight_q16 must be 0..65536");
        if (lw_q.present) {
            request.lexical_weight_q16 = static_cast<std::uint32_t>(lw_q.value);
        }
        if (const auto kind = raw_query_param(query, "kind", 16); kind.present) {
            if (!kind.valid) {
                co_return err_res(400, "validation_failed", "kind must be fact, summary or episode");
            }
            if (kind.value == "fact") request.kind = memory::MemoryKind::fact;
            else if (kind.value == "summary") request.kind = memory::MemoryKind::summary;
            else if (kind.value == "episode") request.kind = memory::MemoryKind::episode;
            else {
                co_return err_res(400, "validation_failed", "kind must be fact, summary or episode");
            }
        }
        // Visibility selector: session_scope=exact|lineage|persona is mutually exclusive
        // with the legacy include_ancestors switch so modes cannot conflict.
        const auto session_scope_q = raw_query_param(query, "session_scope", 16);
        const auto ancestors_q = raw_query_param(query, "include_ancestors", 8);
        if (session_scope_q.present && ancestors_q.present) {
            co_return err_res(400, "validation_failed",
                              "session_scope cannot be combined with include_ancestors");
        }
        if (session_scope_q.present) {
            if (!session_scope_q.valid) {
                co_return err_res(400, "validation_failed",
                                  "session_scope must be exact, lineage or persona");
            }
            if (session_scope_q.value == "exact") {
                // default exact-session visibility
            } else if (session_scope_q.value == "lineage") {
                request.include_ancestors = true;
            } else if (session_scope_q.value == "persona") {
                request.include_persona_sessions = true;
            } else {
                co_return err_res(400, "validation_failed",
                                  "session_scope must be exact, lineage or persona");
            }
        } else if (ancestors_q.present) {
            if (!ancestors_q.valid ||
                (ancestors_q.value != "1" && ancestors_q.value != "true")) {
                co_return err_res(400, "validation_failed",
                                  "include_ancestors must be 1 or true");
            }
            request.include_ancestors = true;
        }
        const auto valid_at = cell_http::query_u64_checked(query, "valid_at_ms");
        if (valid_at.present &&
            (!valid_at.valid ||
             valid_at.value > static_cast<std::uint64_t>(
                                  std::numeric_limits<std::int64_t>::max()))) {
            co_return err_res(400, "validation_failed", "valid_at_ms is invalid");
        }
        if (valid_at.present) request.valid_at_ms = static_cast<std::int64_t>(valid_at.value);
        const auto as_of = cell_http::query_u64_checked(query, "as_of_ms");
        if (as_of.present &&
            (!as_of.valid ||
             as_of.value > static_cast<std::uint64_t>(
                               std::numeric_limits<std::int64_t>::max()))) {
            co_return err_res(400, "validation_failed", "as_of_ms is invalid");
        }
        if (as_of.present) request.as_of_ms = static_cast<std::int64_t>(as_of.value);
        const auto reference = cell_http::query_u64_checked(query, "reference_time_ms");
        if (reference.present &&
            (!reference.valid ||
             reference.value > static_cast<std::uint64_t>(
                                   std::numeric_limits<std::int64_t>::max()))) {
            co_return err_res(400, "validation_failed", "reference_time_ms is invalid");
        }
        request.reference_time_ms =
            reference.present
                ? static_cast<std::int64_t>(reference.value)
                : std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch()).count();
        const auto window = cell_http::query_u64_checked(query, "recency_window_ms");
        if (window.present &&
            (!window.valid ||
             window.value > static_cast<std::uint64_t>(
                                std::numeric_limits<std::int64_t>::max()))) {
            co_return err_res(400, "validation_failed", "recency_window_ms is invalid");
        }
        if (window.present) request.recency_window_ms = static_cast<std::int64_t>(window.value);
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present && (!limit.valid || limit.value == 0 ||
                              limit.value > memory::max_scoped_memory_result_limit)) {
            co_return err_res(400, "validation_failed", "limit must be 1..64");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto candidate_limit = cell_http::query_u64_checked(query, "candidate_limit");
        if (candidate_limit.present &&
            (!candidate_limit.valid || candidate_limit.value == 0 ||
             candidate_limit.value > memory::max_scoped_memory_candidate_limit)) {
            co_return err_res(400, "validation_failed", "candidate_limit must be 1..1024");
        }
        if (candidate_limit.present) {
            request.candidate_limit = static_cast<std::uint32_t>(candidate_limit.value);
        }
        const char* session_scope_name = request.include_persona_sessions
                                             ? "persona"
                                             : (request.include_ancestors ? "lineage" : "exact");

        if (seg[5] == "recall") {
            auto result = co_await impl.cell_offload<Result<memory::MemoryRecallResult>>(
                [gateway, request]() { return gateway->recall_memory(request); });
            if (!result) co_return err_res(503, result.error().code, result.error().message);
            if (!result->has_value()) {
                co_return err_res(cell_http::status_for(result->error()),
                                  result->error().code, result->error().message);
            }
            bj::object response = cell_http::memory_recall_json(*scope, **result);
            if (request.kind) response["kind"] = memory::memory_kind_name(*request.kind);
            else response["kind"] = nullptr;
            response["session_scope"] = session_scope_name;
            response["mode"] = memory::memory_recall_mode_name(request.mode);
            co_return json_res(200, std::move(response));
        }
        auto explained = co_await impl.cell_offload<Result<memory::MemoryExplainResult>>(
            [gateway, request]() { return gateway->explain_memory(request); });
        if (!explained) co_return err_res(503, explained.error().code, explained.error().message);
        if (!explained->has_value()) {
            co_return err_res(cell_http::status_for(explained->error()),
                              explained->error().code, explained->error().message);
        }
        bj::object response = cell_http::memory_scope_json(*scope);
        response["state"] = "ok";
        if (request.kind) response["kind"] = memory::memory_kind_name(*request.kind);
        else response["kind"] = nullptr;
        response["session_scope"] = session_scope_name;
        response["mode"] = memory::memory_recall_mode_name(request.mode);
        bj::array terms;
        for (const auto& term : (**explained).query_terms) {
            terms.push_back(bj::value{term});
        }
        response["query_terms"] = std::move(terms);
        bj::array visibility;
        for (const auto& segment : (**explained).visibility) {
            bj::object item;
            item["session"] = segment.session.str();
            item["from_seq"] = segment.from_seq;
            item["to_seq"] = segment.to_seq;
            visibility.push_back(std::move(item));
        }
        response["visibility"] = std::move(visibility);
        response["candidate_limit"] = (**explained).candidate_limit;
        response["recall"] = cell_http::memory_recall_json(*scope, (**explained).recall);
        co_return json_res(200, std::move(response));
    }

    // ══ F4 tenant budget ═══════════════════════════════════════════════════
    // Governance writes need admin scope, hot-path reserve/settle/release need reply
    // scope and every read needs read scope. tenant is fixed by the assembly; actor and
    // reader are always the authenticated principal.

    // POST /v1/cell/budget/periods
    if (req.method() == http::verb::post && seg.size() == 4 && seg[3] == "periods") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto unit = cell_http::string_field(*body, "unit");
        if (!unit) co_return err_res(400, "validation_failed", "unit is required");
        if (!budget::valid_budget_unit(*unit)) {
            co_return err_res(400, "validation_failed",
                              "unit must be 1..64 bytes of [a-z0-9_.-] starting alphanumeric");
        }
        const auto period_no = cell_http::budget_period_field(*body);
        if (!period_no) co_return err_res(400, "validation_failed", period_no.error().message);
        const auto starts_at = cell_http::budget_integer_field(*body, "starts_at_ms");
        if (!starts_at) co_return err_res(400, "validation_failed", starts_at.error().message);
        const auto ends_at = cell_http::budget_integer_field(*body, "ends_at_ms");
        if (!ends_at) co_return err_res(400, "validation_failed", ends_at.error().message);
        const auto carryover = cell_http::budget_carryover_field(*body);
        if (!carryover) {
            co_return err_res(400, "validation_failed", carryover.error().message);
        }
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetOpenPeriodRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.starts_at_ms = *starts_at;
        request.ends_at_ms = *ends_at;
        request.carryover_policy = *carryover;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetPeriodOpenOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->open_budget_period(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* opened = std::get_if<budget::BudgetPeriodOpenResult>(&*outcome)) {
            bj::object effect = cell_http::budget_effect_json(opened->period, &opened->root);
            co_return cell_http::budget_command_response(
                "opened", opened->replayed, *tenant, std::move(effect),
                opened->replayed ? 200 : 201);
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/budget/periods
    if (req.method() == http::verb::get && seg.size() == 4 && seg[3] == "periods") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        CellBudgetListPeriodsRequest request;
        request.tenant = *tenant;
        request.reader = cred->principal;
        if (const auto unit = cell_http::query_text(query, "unit"); unit) {
            if (!budget::valid_budget_unit(*unit)) {
                co_return err_res(400, "validation_failed", "unit is invalid");
            }
            request.unit = *unit;
        }
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 || limit.value > budget::max_budget_period_page)) {
            co_return err_res(400, "validation_failed", "limit is out of range");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after = cell_http::query_u64_checked(query, "after_period");
        if (after.present && (!after.valid || after.value == 0)) {
            co_return err_res(400, "validation_failed", "after_period is invalid");
        }
        if (after.present) request.after_period_no = after.value;

        auto page = co_await impl.cell_offload<Result<budget::BudgetPeriodPage>>(
            [gateway, request]() { return gateway->list_budget_periods(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array periods;
        for (const auto& period : (**page).periods) {
            periods.push_back(cell_http::budget_period_json(period));
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["periods"] = std::move(periods);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/budget/periods/{unit}/{period}
    if (req.method() == http::verb::get && seg.size() == 6 && seg[3] == "periods") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        CellBudgetGetPeriodRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.reader = cred->principal;
        auto view = co_await impl.cell_offload<Result<budget::BudgetPeriodView>>(
            [gateway, request]() { return gateway->get_budget_period(request); });
        if (!view) co_return err_res(503, view.error().code, view.error().message);
        if (!view->has_value()) {
            co_return err_res(cell_http::status_for(view->error()), view->error().code,
                              view->error().message);
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["state"] = "ok";
        response["period"] = cell_http::budget_period_json(**view);
        co_return json_res(200, std::move(response));
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/begin-close
    if (req.method() == http::verb::post && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "begin-close") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetBeginClosePeriodRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetPeriodStateOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->begin_close_budget_period(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* changed = std::get_if<budget::BudgetPeriodStateResult>(&*outcome)) {
            bj::object effect = cell_http::budget_period_json(changed->period);
            co_return cell_http::budget_command_response("closing", changed->replayed, *tenant,
                                                         std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/close
    if (req.method() == http::verb::post && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "close") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetClosePeriodRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetPeriodStateOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->close_budget_period(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* changed = std::get_if<budget::BudgetPeriodStateResult>(&*outcome)) {
            bj::object effect = cell_http::budget_period_json(changed->period);
            co_return cell_http::budget_command_response("closed", changed->replayed, *tenant,
                                                         std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/grants
    if (req.method() == http::verb::post && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "grants") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto amount = cell_http::budget_integer_field(*body, "amount");
        if (!amount) co_return err_res(400, "validation_failed", amount.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetGrantRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.amount = *amount;
        request.source_ref = cell_http::string_field(*body, "source_ref").value_or("");
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetGrantOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->grant_budget(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* granted = std::get_if<budget::BudgetGrantResult>(&*outcome)) {
            bj::object effect =
                cell_http::budget_effect_json(granted->period, &granted->root);
            effect["entry"] = cell_http::budget_entry_json(granted->entry);
            co_return cell_http::budget_command_response("granted", granted->replayed, *tenant,
                                                         std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/downgrade
    if (req.method() == http::verb::post && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "downgrade") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto amount = cell_http::budget_integer_field(*body, "amount");
        if (!amount) co_return err_res(400, "validation_failed", amount.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetDowngradeRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.amount = *amount;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetGrantOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->downgrade_budget(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* downgraded = std::get_if<budget::BudgetGrantResult>(&*outcome)) {
            bj::object effect =
                cell_http::budget_effect_json(downgraded->period, &downgraded->root);
            effect["entry"] = cell_http::budget_entry_json(downgraded->entry);
            co_return cell_http::budget_command_response(
                "downgraded", downgraded->replayed, *tenant, std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/allocations
    if (req.method() == http::verb::post && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "allocations") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto parent_node = cell_http::id_field<budget::BudgetNodeId>(*body, "parent_node");
        if (!parent_node || parent_node->is_nil()) {
            co_return err_res(400, "validation_failed", "parent_node must be a non-nil ULID");
        }
        const auto child = cell_http::budget_child_field(*body);
        if (!child) co_return err_res(400, "validation_failed", child.error().message);
        const auto amount = cell_http::budget_integer_field(*body, "amount");
        if (!amount) co_return err_res(400, "validation_failed", amount.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetAllocateRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.parent_node = *parent_node;
        request.child = *child;
        request.amount = *amount;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetAllocationOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->allocate_budget(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* allocated = std::get_if<budget::BudgetAllocationResult>(&*outcome)) {
            bj::object effect;
            effect["parent"] = cell_http::budget_node_json(allocated->parent);
            effect["child"] = cell_http::budget_node_json(allocated->child);
            bj::array entries;
            for (const auto& entry : allocated->entries) {
                entries.push_back(cell_http::budget_entry_json(entry));
            }
            effect["entries"] = std::move(entries);
            co_return cell_http::budget_command_response(
                "allocated", allocated->replayed, *tenant, std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/nodes/{node}/reclaim
    if (req.method() == http::verb::post && seg.size() == 9 && seg[3] == "periods" &&
        seg[6] == "nodes" && seg[8] == "reclaim") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto node = cell_http::parse_path_id<budget::BudgetNodeId>(seg[7], "node");
        if (!node) co_return err_res(400, "validation_failed", node.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto amount = cell_http::budget_integer_field(*body, "amount");
        if (!amount) co_return err_res(400, "validation_failed", amount.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetReclaimRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.node = *node;
        request.amount = *amount;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetAllocationOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->reclaim_budget(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* reclaimed = std::get_if<budget::BudgetAllocationResult>(&*outcome)) {
            bj::object effect;
            effect["parent"] = cell_http::budget_node_json(reclaimed->parent);
            effect["child"] = cell_http::budget_node_json(reclaimed->child);
            bj::array entries;
            for (const auto& entry : reclaimed->entries) {
                entries.push_back(cell_http::budget_entry_json(entry));
            }
            effect["entries"] = std::move(entries);
            co_return cell_http::budget_command_response(
                "reclaimed", reclaimed->replayed, *tenant, std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/transfers
    if (req.method() == http::verb::post && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "transfers") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto source_node =
            cell_http::id_field<budget::BudgetNodeId>(*body, "source_node");
        if (!source_node || source_node->is_nil()) {
            co_return err_res(400, "validation_failed", "source_node must be a non-nil ULID");
        }
        const auto target_node =
            cell_http::id_field<budget::BudgetNodeId>(*body, "target_node");
        if (!target_node || target_node->is_nil()) {
            co_return err_res(400, "validation_failed", "target_node must be a non-nil ULID");
        }
        const auto amount = cell_http::budget_integer_field(*body, "amount");
        if (!amount) co_return err_res(400, "validation_failed", amount.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetTransferRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.source_node = *source_node;
        request.target_node = *target_node;
        request.amount = *amount;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetTransferOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->transfer_budget(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* transferred = std::get_if<budget::BudgetTransferResult>(&*outcome)) {
            bj::object effect;
            effect["source"] = cell_http::budget_node_json(transferred->source);
            effect["target"] = cell_http::budget_node_json(transferred->target);
            bj::array entries;
            for (const auto& entry : transferred->entries) {
                entries.push_back(cell_http::budget_entry_json(entry));
            }
            effect["entries"] = std::move(entries);
            co_return cell_http::budget_command_response(
                "transferred", transferred->replayed, *tenant, std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/reserve
    if (req.method() == http::verb::post && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "reserve") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto node = cell_http::id_field<budget::BudgetNodeId>(*body, "node");
        if (!node || node->is_nil()) {
            co_return err_res(400, "validation_failed", "node must be a non-nil ULID");
        }
        const auto amount = cell_http::budget_integer_field(*body, "amount");
        if (!amount) co_return err_res(400, "validation_failed", amount.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetReserveRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.node = *node;
        request.amount = *amount;
        if (cell_http::field(*body, "expires_at_ms") != nullptr) {
            const auto expires = cell_http::i64_field(*body, "expires_at_ms");
            if (!expires || *expires < 0) {
                co_return err_res(400, "validation_failed", "expires_at_ms is invalid");
            }
            request.expires_at_ms = *expires;
        }
        if (const auto policy_text = cell_http::field(*body, "expiry_policy");
            policy_text != nullptr) {
            if (!policy_text->is_string()) {
                co_return err_res(400, "validation_failed", "expiry_policy must be manual or lease");
            }
            const auto policy =
                budget::budget_expiry_policy_from_name(policy_text->as_string());
            if (!policy) {
                co_return err_res(400, "validation_failed", "expiry_policy must be manual or lease");
            }
            request.expiry_policy = *policy;
        }
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetReservationOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->reserve_budget(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* reserved = std::get_if<budget::BudgetReservationResult>(&*outcome)) {
            bj::object effect;
            effect["reservation"] =
                cell_http::budget_reservation_json(reserved->reservation);
            effect["node"] = cell_http::budget_node_json(reserved->node);
            effect["entry"] = cell_http::budget_entry_json(reserved->entry);
            co_return cell_http::budget_command_response(
                "reserved", reserved->replayed, *tenant, std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/reservations/{reservation}/settle
    if (req.method() == http::verb::post && seg.size() == 9 && seg[3] == "periods" &&
        seg[6] == "reservations" && seg[8] == "settle") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto reservation =
            cell_http::parse_path_id<budget::BudgetReservationId>(seg[7], "reservation");
        if (!reservation) co_return err_res(400, "validation_failed", reservation.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto actual = cell_http::budget_integer_field(*body, "actual_amount");
        if (!actual) co_return err_res(400, "validation_failed", actual.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetSettleRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.reservation = *reservation;
        request.actual_amount = *actual;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetReservationOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->settle_budget(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* settled = std::get_if<budget::BudgetReservationResult>(&*outcome)) {
            bj::object effect;
            effect["reservation"] =
                cell_http::budget_reservation_json(settled->reservation);
            effect["node"] = cell_http::budget_node_json(settled->node);
            effect["entry"] = cell_http::budget_entry_json(settled->entry);
            co_return cell_http::budget_command_response("settled", settled->replayed, *tenant,
                                                         std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/reservations/{reservation}/release
    if (req.method() == http::verb::post && seg.size() == 9 && seg[3] == "periods" &&
        seg[6] == "reservations" && seg[8] == "release") {
        if (!cred->allows(api::kScopeReply))
            co_return err_res(403, "insufficient_scope", "scope reply required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto reservation =
            cell_http::parse_path_id<budget::BudgetReservationId>(seg[7], "reservation");
        if (!reservation) co_return err_res(400, "validation_failed", reservation.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetReleaseRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.reservation = *reservation;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetReservationOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->release_budget(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* released = std::get_if<budget::BudgetReservationResult>(&*outcome)) {
            bj::object effect;
            effect["reservation"] =
                cell_http::budget_reservation_json(released->reservation);
            effect["node"] = cell_http::budget_node_json(released->node);
            effect["entry"] = cell_http::budget_entry_json(released->entry);
            co_return cell_http::budget_command_response("released", released->replayed, *tenant,
                                                         std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/periods/{unit}/{period}/reservations/{reservation}/expire
    if (req.method() == http::verb::post && seg.size() == 9 && seg[3] == "periods" &&
        seg[6] == "reservations" && seg[8] == "expire") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto reservation =
            cell_http::parse_path_id<budget::BudgetReservationId>(seg[7], "reservation");
        if (!reservation) co_return err_res(400, "validation_failed", reservation.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetExpireRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.reservation = *reservation;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetReservationOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->expire_budget_reservation(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* expired = std::get_if<budget::BudgetReservationResult>(&*outcome)) {
            bj::object effect;
            effect["reservation"] =
                cell_http::budget_reservation_json(expired->reservation);
            effect["node"] = cell_http::budget_node_json(expired->node);
            effect["entry"] = cell_http::budget_entry_json(expired->entry);
            co_return cell_http::budget_command_response("expired", expired->replayed, *tenant,
                                                         std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/budget/periods/{unit}/{period}/nodes
    if (req.method() == http::verb::get && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "nodes") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        CellBudgetListNodesRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.reader = cred->principal;
        if (const auto kind = cell_http::query_text(query, "kind"); kind) {
            request.kind = budget::budget_node_kind_from_name(*kind);
            if (!request.kind) {
                co_return err_res(400, "validation_failed", "kind is unknown");
            }
        }
        if (const auto parent = cell_http::query_text(query, "parent"); parent) {
            const auto parsed = budget::BudgetNodeId::from_string(*parent);
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "parent is invalid");
            }
            request.parent_node = *parsed;
        }
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 || limit.value > budget::max_budget_node_page)) {
            co_return err_res(400, "validation_failed", "limit is out of range");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        if (const auto after = cell_http::query_text(query, "after_node"); after) {
            const auto parsed = budget::BudgetNodeId::from_string(*after);
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "after_node is invalid");
            }
            request.after_node = *parsed;
        }
        auto page = co_await impl.cell_offload<Result<budget::BudgetNodePage>>(
            [gateway, request]() { return gateway->list_budget_nodes(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array nodes;
        for (const auto& node : (**page).nodes) {
            nodes.push_back(cell_http::budget_node_json(node));
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["unit"] = *unit;
        response["period_no"] = *period_no;
        response["nodes"] = std::move(nodes);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/budget/periods/{unit}/{period}/nodes/{node}
    if (req.method() == http::verb::get && seg.size() == 8 && seg[3] == "periods" &&
        seg[6] == "nodes") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        const auto node = cell_http::parse_path_id<budget::BudgetNodeId>(seg[7], "node");
        if (!node) co_return err_res(400, "validation_failed", node.error().message);
        CellBudgetGetNodeRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.node = *node;
        request.reader = cred->principal;
        auto view = co_await impl.cell_offload<Result<budget::BudgetNodeView>>(
            [gateway, request]() { return gateway->get_budget_node(request); });
        if (!view) co_return err_res(503, view.error().code, view.error().message);
        if (!view->has_value()) {
            co_return err_res(cell_http::status_for(view->error()), view->error().code,
                              view->error().message);
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["unit"] = *unit;
        response["period_no"] = *period_no;
        response["node"] = cell_http::budget_node_json(**view);
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/budget/periods/{unit}/{period}/entries
    if (req.method() == http::verb::get && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "entries") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        CellBudgetListEntriesRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.reader = cred->principal;
        if (const auto node = cell_http::query_text(query, "node"); node) {
            const auto parsed = budget::BudgetNodeId::from_string(*node);
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "node is invalid");
            }
            request.node = *parsed;
        }
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 || limit.value > budget::max_budget_entry_page)) {
            co_return err_res(400, "validation_failed", "limit is out of range");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after_at = cell_http::query_u64_checked(query, "after_at_ms");
        if (after_at.present &&
            (!after_at.valid ||
             after_at.value >
                 static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))) {
            co_return err_res(400, "validation_failed", "after_at_ms is invalid");
        }
        if (after_at.present) request.after_at_ms = static_cast<std::int64_t>(after_at.value);
        if (const auto after_entry = cell_http::query_text(query, "after_entry"); after_entry) {
            const auto parsed = budget::BudgetEntryId::from_string(*after_entry);
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "after_entry is invalid");
            }
            request.after_entry = *parsed;
        }
        auto page = co_await impl.cell_offload<Result<budget::BudgetEntryPage>>(
            [gateway, request]() { return gateway->list_budget_entries(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array entries;
        for (const auto& entry : (**page).entries) {
            entries.push_back(cell_http::budget_entry_json(entry));
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["unit"] = *unit;
        response["period_no"] = *period_no;
        response["entries"] = std::move(entries);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/budget/periods/{unit}/{period}/reservations
    if (req.method() == http::verb::get && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "reservations") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        CellBudgetListReservationsRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.reader = cred->principal;
        if (const auto state = cell_http::query_text(query, "state"); state) {
            request.state = budget::budget_reservation_state_from_name(*state);
            if (!request.state) {
                co_return err_res(400, "validation_failed", "state is unknown");
            }
        }
        if (const auto node = cell_http::query_text(query, "node"); node) {
            const auto parsed = budget::BudgetNodeId::from_string(*node);
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "node is invalid");
            }
            request.node = *parsed;
        }
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 ||
             limit.value > budget::max_budget_reservation_page)) {
            co_return err_res(400, "validation_failed", "limit is out of range");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        if (const auto after = cell_http::query_text(query, "after_reservation"); after) {
            const auto parsed = budget::BudgetReservationId::from_string(*after);
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "after_reservation is invalid");
            }
            request.after_reservation = *parsed;
        }
        auto page = co_await impl.cell_offload<Result<budget::BudgetReservationPage>>(
            [gateway, request]() { return gateway->list_budget_reservations(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array reservations;
        for (const auto& reservation : (**page).reservations) {
            reservations.push_back(cell_http::budget_reservation_json(reservation));
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["unit"] = *unit;
        response["period_no"] = *period_no;
        response["reservations"] = std::move(reservations);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/budget/periods/{unit}/{period}/report
    if (req.method() == http::verb::get && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "report") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        CellBudgetPeriodReportRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.reader = cred->principal;
        auto report = co_await impl.cell_offload<Result<budget::BudgetPeriodReport>>(
            [gateway, request]() { return gateway->budget_period_report(request); });
        if (!report) co_return err_res(503, report.error().code, report.error().message);
        if (!report->has_value()) {
            co_return err_res(cell_http::status_for(report->error()), report->error().code,
                              report->error().message);
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["unit"] = *unit;
        response["period_no"] = *period_no;
        response["report"] = cell_http::budget_period_report_json(**report);
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/budget/periods/{unit}/{period}/usage
    if (req.method() == http::verb::get && seg.size() == 7 && seg[3] == "periods" &&
        seg[6] == "usage") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto unit = cell_http::budget_unit_path(seg[4]);
        if (!unit) co_return err_res(400, unit.error().code, unit.error().message);
        const auto period_no = cell_http::budget_period_path(seg[5]);
        if (!period_no) co_return err_res(400, period_no.error().code, period_no.error().message);
        CellBudgetUsageRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.period_no = *period_no;
        request.reader = cred->principal;
        if (const auto node = cell_http::query_text(query, "node"); node) {
            const auto parsed = budget::BudgetNodeId::from_string(*node);
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "node is invalid");
            }
            request.node = *parsed;
        }
        if (const auto kind = cell_http::query_text(query, "kind"); kind) {
            request.kind = budget::budget_entry_kind_from_name(*kind);
            if (!request.kind) {
                co_return err_res(400, "validation_failed", "kind is unknown");
            }
        }
        auto usage = co_await impl.cell_offload<Result<budget::BudgetUsageView>>(
            [gateway, request]() { return gateway->budget_usage(request); });
        if (!usage) co_return err_res(503, usage.error().code, usage.error().message);
        if (!usage->has_value()) {
            co_return err_res(cell_http::status_for(usage->error()), usage->error().code,
                              usage->error().message);
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["unit"] = *unit;
        response["period_no"] = *period_no;
        response["usage"] = cell_http::budget_usage_json(**usage);
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/budget/roles
    if (req.method() == http::verb::get && seg.size() == 4 && seg[3] == "roles") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        CellBudgetListRolesRequest request;
        request.tenant = *tenant;
        request.reader = cred->principal;
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 || limit.value > budget::max_budget_role_page)) {
            co_return err_res(400, "validation_failed", "limit is out of range");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after_q =
            raw_query_param(query, "after_role", budget::max_budget_role_name_bytes);
        const auto after_revision = cell_http::query_u64_checked(query, "after_revision");
        if (after_q.present != after_revision.present) {
            co_return err_res(400, "validation_failed",
                              "after_role and after_revision must be provided together");
        }
        if (after_q.present) {
            if (!after_q.valid || !budget::valid_budget_role_name(after_q.value)) {
                co_return err_res(400, "validation_failed", "after_role is invalid");
            }
            request.after_role_name = after_q.value;
        }
        if (after_revision.present) {
            if (!after_revision.valid || after_revision.value == 0 ||
                after_revision.value >
                    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                co_return err_res(400, "validation_failed", "after_revision is invalid");
            }
            request.after_revision = after_revision.value;
        }
        auto page = co_await impl.cell_offload<Result<budget::BudgetRolePage>>(
            [gateway, request]() { return gateway->list_budget_roles(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array roles;
        for (const auto& role : (**page).roles) {
            roles.push_back(cell_http::budget_role_json(role));
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["roles"] = std::move(roles);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // POST /v1/cell/budget/roles
    if (req.method() == http::verb::post && seg.size() == 4 && seg[3] == "roles") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto role_name = cell_http::budget_role_name_field(*body);
        if (!role_name) co_return err_res(400, "validation_failed", role_name.error().message);
        const auto permissions = cell_http::permission_mask_field(*body, "permissions", true);
        if (!permissions) {
            co_return err_res(400, "validation_failed", permissions.error().message);
        }
        std::uint32_t max_depth = 0;
        if (const auto depth = cell_http::i64_field(*body, "max_delegation_depth"); depth) {
            if (*depth < 0 ||
                static_cast<std::uint64_t>(*depth) > budget::max_budget_delegation_depth) {
                co_return err_res(400, "validation_failed",
                                  "max_delegation_depth is out of range");
            }
            max_depth = static_cast<std::uint32_t>(*depth);
        }
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetPublishRoleRequest request;
        request.tenant = *tenant;
        request.role_name = *role_name;
        request.permissions = *permissions;
        request.max_delegation_depth = max_depth;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetRoleOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->publish_budget_role(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* published = std::get_if<budget::BudgetRoleResult>(&*outcome)) {
            bj::object effect;
            effect["role"] = cell_http::budget_role_json(published->role);
            co_return cell_http::budget_command_response(
                "role_published", published->replayed, *tenant, std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/budget/role-grants
    if (req.method() == http::verb::get && seg.size() == 4 && seg[3] == "role-grants") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        CellBudgetListGrantsRequest request;
        request.tenant = *tenant;
        request.reader = cred->principal;
        const auto principal_q = raw_query_param(query, "principal", 26);
        if (principal_q.present) {
            const auto parsed = principal_q.valid
                                    ? PrincipalId::from_string(principal_q.value)
                                    : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "principal is invalid");
            }
            request.principal = *parsed;
        }
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 || limit.value > budget::max_budget_grant_page)) {
            co_return err_res(400, "validation_failed", "limit is out of range");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after_q = raw_query_param(query, "after_grant", 26);
        if (after_q.present) {
            const auto parsed =
                after_q.valid ? budget::BudgetGrantId::from_string(after_q.value)
                              : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "after_grant is invalid");
            }
            request.after_grant = *parsed;
        }
        auto page = co_await impl.cell_offload<Result<budget::BudgetGrantPage>>(
            [gateway, request]() { return gateway->list_budget_grants(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array grants;
        for (const auto& grant : (**page).grants) {
            grants.push_back(cell_http::budget_grant_json(grant));
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["grants"] = std::move(grants);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // POST /v1/cell/budget/role-grants
    if (req.method() == http::verb::post && seg.size() == 4 && seg[3] == "role-grants") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto principal = cell_http::principal_field(*body, "principal");
        if (!principal) co_return err_res(400, "validation_failed", principal.error().message);
        const auto role_name = cell_http::budget_role_name_field(*body);
        if (!role_name) co_return err_res(400, "validation_failed", role_name.error().message);
        std::uint64_t role_revision = 0;
        if (const auto revision = cell_http::i64_field(*body, "role_revision"); revision) {
            if (*revision < 0) {
                co_return err_res(400, "validation_failed",
                                  "role_revision must be non-negative");
            }
            role_revision = static_cast<std::uint64_t>(*revision);
        }
        const auto extra = cell_http::permission_mask_field(*body, "extra_permissions", false);
        if (!extra) co_return err_res(400, "validation_failed", extra.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetIssueGrantRequest request;
        request.tenant = *tenant;
        request.principal = *principal;
        request.role_name = *role_name;
        request.role_revision = role_revision;
        request.extra_permissions = *extra;
        if (const auto* value = cell_http::field(*body, "parent_grant");
            value != nullptr && !value->is_null()) {
            const auto parsed = cell_http::id_field<budget::BudgetGrantId>(*body, "parent_grant");
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "parent_grant is invalid");
            }
            request.parent_grant = *parsed;
        }
        if (cell_http::field(*body, "expires_at_ms") != nullptr) {
            const auto expires = cell_http::i64_field(*body, "expires_at_ms");
            if (!expires || *expires < 0) {
                co_return err_res(400, "validation_failed", "expires_at_ms is invalid");
            }
            request.expires_at_ms = *expires;
        }
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetGrantIssueOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->issue_budget_grant(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* issued = std::get_if<budget::BudgetGrantIssueResult>(&*outcome)) {
            bj::object effect;
            effect["grant"] = cell_http::budget_grant_json(issued->grant);
            co_return cell_http::budget_command_response("grant_issued", issued->replayed,
                                                         *tenant, std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/role-grants/{grant}/revoke
    if (req.method() == http::verb::post && seg.size() == 6 && seg[3] == "role-grants" &&
        seg[5] == "revoke") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto grant = cell_http::parse_path_id<budget::BudgetGrantId>(seg[4], "grant");
        if (!grant) co_return err_res(400, "validation_failed", grant.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetRevokeGrantRequest request;
        request.tenant = *tenant;
        request.grant = *grant;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetGrantRevokeOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->revoke_budget_grant(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* revoked = std::get_if<budget::BudgetGrantRevokeResult>(&*outcome)) {
            bj::object effect;
            effect["grant"] = cell_http::budget_grant_json(revoked->grant);
            effect["revoked_descendants"] = revoked->revoked_descendants;
            co_return cell_http::budget_command_response(
                "grant_revoked", revoked->replayed, *tenant, std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/budget/owners
    if (req.method() == http::verb::get && seg.size() == 4 && seg[3] == "owners") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        CellBudgetListOwnersRequest request;
        request.tenant = *tenant;
        request.reader = cred->principal;
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 || limit.value > budget::max_budget_owner_page)) {
            co_return err_res(400, "validation_failed", "limit is out of range");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        const auto after_q = raw_query_param(query, "after_principal", 26);
        if (after_q.present) {
            const auto parsed = after_q.valid ? PrincipalId::from_string(after_q.value)
                                              : std::nullopt;
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "after_principal is invalid");
            }
            request.after_principal = *parsed;
        }
        auto page = co_await impl.cell_offload<Result<budget::BudgetOwnerPage>>(
            [gateway, request]() { return gateway->list_budget_owners(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array owners;
        for (const auto& owner : (**page).owners) {
            owners.push_back(cell_http::budget_owner_json(owner));
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["owners"] = std::move(owners);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // POST /v1/cell/budget/owners
    if (req.method() == http::verb::post && seg.size() == 4 && seg[3] == "owners") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto principal = cell_http::principal_field(*body, "principal");
        if (!principal) co_return err_res(400, "validation_failed", principal.error().message);
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetAddOwnerRequest request;
        request.tenant = *tenant;
        request.principal = *principal;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetOwnerOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->add_budget_owner(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* added = std::get_if<budget::BudgetOwnerResult>(&*outcome)) {
            bj::object effect;
            effect["owner"] = cell_http::budget_owner_json(added->owner);
            effect["owners_remaining"] = added->owners_remaining;
            co_return cell_http::budget_command_response("owner_added", added->replayed, *tenant,
                                                         std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // POST /v1/cell/budget/owners/{principal}/remove
    if (req.method() == http::verb::post && seg.size() == 6 && seg[3] == "owners" &&
        seg[5] == "remove") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto principal = cell_http::parse_path_id<PrincipalId>(seg[4], "principal");
        if (!principal) co_return err_res(400, "validation_failed", principal.error().message);
        const auto body = body_object(req);
        if (!body) co_return err_res(400, "validation_failed", "body must be a JSON object");
        const auto command = cell_http::require_command(*body);
        if (!command) co_return err_res(400, "validation_failed", command.error().message);

        CellBudgetRemoveOwnerRequest request;
        request.tenant = *tenant;
        request.principal = *principal;
        request.actor = cred->principal;
        request.command = *command;
        auto outcome = co_await impl.cell_offload<CellBudgetOwnerOutcome>(
            [gateway, request = std::move(request)]() mutable {
                return gateway->remove_budget_owner(request);
            });
        if (!outcome) co_return err_res(503, outcome.error().code, outcome.error().message);
        if (auto* removed = std::get_if<budget::BudgetOwnerResult>(&*outcome)) {
            bj::object effect;
            effect["owner"] = cell_http::budget_owner_json(removed->owner);
            effect["owners_remaining"] = removed->owners_remaining;
            co_return cell_http::budget_command_response(
                "owner_removed", removed->replayed, *tenant, std::move(effect));
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
            co_return err_res(cell_http::status_for(rejected->reason), rejected->reason.code,
                              rejected->reason.message);
        }
        const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
        co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
    }

    // GET /v1/cell/budget/permissions
    if (req.method() == http::verb::get && seg.size() == 4 && seg[3] == "permissions") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        CellBudgetPermissionsRequest request;
        request.tenant = *tenant;
        request.reader = cred->principal;
        request.principal = cred->principal;
        if (const auto principal = cell_http::query_text(query, "principal"); principal) {
            const auto parsed = PrincipalId::from_string(*principal);
            if (!parsed || parsed->is_nil()) {
                co_return err_res(400, "validation_failed", "principal is invalid");
            }
            request.principal = *parsed;
        }
        auto permissions = co_await impl.cell_offload<Result<budget::BudgetEffectivePermissions>>(
            [gateway, request]() { return gateway->budget_effective_permissions(request); });
        if (!permissions) {
            co_return err_res(503, permissions.error().code, permissions.error().message);
        }
        if (!permissions->has_value()) {
            co_return err_res(cell_http::status_for(permissions->error()),
                              permissions->error().code, permissions->error().message);
        }
        const auto& effective = **permissions;
        bj::array grants;
        for (const auto& grant : effective.grants) {
            grants.push_back(cell_http::budget_grant_json(grant));
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["principal"] = effective.principal.str();
        response["owner"] = effective.owner;
        response["permissions"] = static_cast<std::uint64_t>(effective.permissions);
        response["grants"] = std::move(grants);
        co_return json_res(200, std::move(response));
    }

    // GET /v1/cell/budget/due-reservations
    if (req.method() == http::verb::get && seg.size() == 4 &&
        seg[3] == "due-reservations") {
        if (!cred->allows(api::kScopeRead))
            co_return err_res(403, "insufficient_scope", "scope read required");
        const auto unit = cell_http::query_text(query, "unit");
        if (!unit) co_return err_res(400, "validation_failed", "unit is required");
        if (!budget::valid_budget_unit(*unit)) {
            co_return err_res(400, "budget.invalid_unit", "unit is invalid");
        }
        CellBudgetListDueReservationsRequest request;
        request.tenant = *tenant;
        request.unit = *unit;
        request.reader = cred->principal;
        const auto limit = cell_http::query_u64_checked(query, "limit");
        if (limit.present &&
            (!limit.valid || limit.value == 0 ||
             limit.value > budget::max_budget_due_reservation_page)) {
            co_return err_res(400, "validation_failed", "limit is out of range");
        }
        if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
        auto page = co_await impl.cell_offload<Result<budget::BudgetReservationPage>>(
            [gateway, request]() { return gateway->list_due_budget_reservations(request); });
        if (!page) co_return err_res(503, page.error().code, page.error().message);
        if (!page->has_value()) {
            co_return err_res(cell_http::status_for(page->error()), page->error().code,
                              page->error().message);
        }
        bj::array reservations;
        for (const auto& reservation : (**page).reservations) {
            reservations.push_back(cell_http::budget_reservation_json(reservation));
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["unit"] = *unit;
        response["reservations"] = std::move(reservations);
        response["truncated"] = (**page).truncated;
        co_return json_res(200, std::move(response));
    }

    // ══ F4+ subscription / entitlement ledger ══════════════════════════════
    // Writes and translation reconciliation need admin scope; reads need read scope.
    // tenant is fixed by the assembly and actor/reader is always the authenticated
    // principal. Budget governance (read / manage_periods) is checked in the service.
    if (seg[2] == "entitlement") {
        // POST /v1/cell/entitlement/subscriptions
        if (req.method() == http::verb::post && seg.size() == 4 &&
            seg[3] == "subscriptions") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto unit = cell_http::string_field(*body, "unit");
            if (!unit || !budget::valid_budget_unit(*unit)) {
                co_return err_res(400, "validation_failed",
                                  "unit must be 1..64 bytes of [a-z0-9_.-] starting alphanumeric");
            }
            const auto subscriber = cell_http::id_field<PrincipalId>(*body, "subscriber");
            if (!subscriber || subscriber->is_nil()) {
                co_return err_res(400, "validation_failed",
                                  "subscriber must be a non-nil ULID");
            }
            const auto plan = cell_http::entitlement_plan_field(*body);
            if (!plan) {
                co_return err_res(400, "validation_failed", plan.error().message);
            }
            const auto amount = cell_http::entitlement_amount_field(*body);
            if (!amount) {
                co_return err_res(400, "validation_failed", amount.error().message);
            }
            const auto period = cell_http::budget_period_field(*body);
            if (!period) {
                co_return err_res(400, "validation_failed", period.error().message);
            }
            const auto role_binding = cell_http::entitlement_role_binding_field(*body);
            if (!role_binding) {
                co_return err_res(400, "validation_failed", role_binding.error().message);
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            CellEntitlementSubscribeRequest request;
            request.tenant = *tenant;
            request.unit = *unit;
            request.subscriber = *subscriber;
            request.plan_id = *plan;
            request.grant_amount = *amount;
            request.period_no = *period;
            request.role_binding = *role_binding;
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellEntitlementSubscriptionOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->subscribe_entitlement(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* ok = std::get_if<entitlement::EntitlementSubscriptionResult>(&*outcome)) {
                co_return cell_http::entitlement_command_response(
                    "subscribed", ok->replayed, *tenant, ok->subscription, ok->translation,
                    ok->role_translation, ok->replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // GET /v1/cell/entitlement/subscriptions
        if (req.method() == http::verb::get && seg.size() == 4 &&
            seg[3] == "subscriptions") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            CellEntitlementSubscriptionsRequest request;
            request.tenant = *tenant;
            request.reader = cred->principal;
            if (const auto unit = cell_http::query_text(query, "unit"); unit) {
                if (!budget::valid_budget_unit(*unit)) {
                    co_return err_res(400, "validation_failed", "unit is invalid");
                }
                request.unit = *unit;
            }
            const auto limit = cell_http::query_u64_checked(query, "limit");
            if (limit.present &&
                (!limit.valid || limit.value == 0 ||
                 limit.value > entitlement::max_entitlement_subscription_page)) {
                co_return err_res(400, "validation_failed", "limit is out of range");
            }
            if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
            if (const auto after = cell_http::query_text(query, "after_subscription");
                after) {
                const auto parsed =
                    entitlement::EntitlementSubscriptionId::from_string(*after);
                if (!parsed || parsed->is_nil()) {
                    co_return err_res(400, "validation_failed",
                                      "after_subscription is invalid");
                }
                request.after_subscription = *parsed;
            }
            auto page = co_await impl.cell_offload<
                Result<entitlement::EntitlementSubscriptionPage>>(
                [gateway, request]() { return gateway->list_entitlement_subscriptions(request); });
            if (!page) co_return err_res(503, page.error().code, page.error().message);
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()),
                                  page->error().code, page->error().message);
            }
            bj::array subscriptions;
            for (const auto& sub : (**page).subscriptions) {
                subscriptions.push_back(cell_http::entitlement_subscription_json(sub));
            }
            bj::object response;
            response["tenant"] = tenant->str();
            response["subscriptions"] = std::move(subscriptions);
            response["truncated"] = (**page).truncated;
            co_return json_res(200, std::move(response));
        }

        // GET /v1/cell/entitlement/subscriptions/{subscription}
        if (req.method() == http::verb::get && seg.size() == 5 &&
            seg[3] == "subscriptions") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto subscription =
                cell_http::entitlement_subscription_path(seg[4]);
            if (!subscription) {
                co_return err_res(400, "validation_failed", subscription.error().message);
            }
            CellEntitlementSubscriptionReadRequest request;
            request.tenant = *tenant;
            request.subscription = *subscription;
            request.reader = cred->principal;
            auto view = co_await impl.cell_offload<Result<entitlement::EntitlementSubscription>>(
                [gateway, request]() { return gateway->get_entitlement_subscription(request); });
            if (!view) co_return err_res(503, view.error().code, view.error().message);
            if (!view->has_value()) {
                co_return err_res(cell_http::status_for(view->error()), view->error().code,
                                  view->error().message);
            }
            bj::object response;
            response["tenant"] = tenant->str();
            response["state"] = "ok";
            response["subscription"] = cell_http::entitlement_subscription_json(**view);
            co_return json_res(200, std::move(response));
        }

        // POST .../subscriptions/{subscription}/upgrade|downgrade|cancel
        if (req.method() == http::verb::post && seg.size() == 6 &&
            seg[3] == "subscriptions" &&
            (seg[5] == "upgrade" || seg[5] == "downgrade" || seg[5] == "cancel")) {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto subscription =
                cell_http::entitlement_subscription_path(seg[4]);
            if (!subscription) {
                co_return err_res(400, "validation_failed", subscription.error().message);
            }
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            if (seg[5] == "upgrade" || seg[5] == "downgrade") {
                const auto plan = cell_http::entitlement_plan_field(*body);
                if (!plan) {
                    co_return err_res(400, "validation_failed", plan.error().message);
                }
                const auto amount = cell_http::entitlement_amount_field(*body);
                if (!amount) {
                    co_return err_res(400, "validation_failed", amount.error().message);
                }
                if (seg[5] == "upgrade") {
                    CellEntitlementUpgradeRequest request;
                    request.tenant = *tenant;
                    request.subscription = *subscription;
                    request.plan_id = *plan;
                    request.new_grant_amount = *amount;
                    request.actor = cred->principal;
                    request.command = *command;
                    auto outcome = co_await impl.cell_offload<CellEntitlementSubscriptionOutcome>(
                        [gateway, request = std::move(request)]() mutable {
                            return gateway->upgrade_entitlement(request);
                        });
                    if (!outcome) {
                        co_return err_res(503, outcome.error().code, outcome.error().message);
                    }
                    if (auto* ok = std::get_if<entitlement::EntitlementSubscriptionResult>(
                            &*outcome)) {
                        co_return cell_http::entitlement_command_response(
                            "upgraded", ok->replayed, *tenant, ok->subscription,
                            ok->translation, ok->role_translation,
                            ok->replayed ? 200 : 201);
                    }
                    if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                        co_return err_res(cell_http::status_for(rejected->reason),
                                          rejected->reason.code, rejected->reason.message);
                    }
                    const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
                    co_return cell_http::unknown_response(unknown.key,
                                                          unknown.observation_error);
                }
                CellEntitlementDowngradeRequest request;
                request.tenant = *tenant;
                request.subscription = *subscription;
                request.plan_id = *plan;
                request.new_grant_amount = *amount;
                request.actor = cred->principal;
                request.command = *command;
                auto outcome = co_await impl.cell_offload<CellEntitlementSubscriptionOutcome>(
                    [gateway, request = std::move(request)]() mutable {
                        return gateway->downgrade_entitlement(request);
                    });
                if (!outcome) {
                    co_return err_res(503, outcome.error().code, outcome.error().message);
                }
                if (auto* ok = std::get_if<entitlement::EntitlementSubscriptionResult>(
                        &*outcome)) {
                    co_return cell_http::entitlement_command_response(
                        "downgraded", ok->replayed, *tenant, ok->subscription,
                        ok->translation, ok->role_translation,
                        ok->replayed ? 200 : 201);
                }
                if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                    co_return err_res(cell_http::status_for(rejected->reason),
                                      rejected->reason.code, rejected->reason.message);
                }
                const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
                co_return cell_http::unknown_response(unknown.key,
                                                      unknown.observation_error);
            }
            if (seg[5] == "cancel") {
                CellEntitlementCancelRequest request;
                request.tenant = *tenant;
                request.subscription = *subscription;
                request.actor = cred->principal;
                request.command = *command;
                auto outcome = co_await impl.cell_offload<CellEntitlementSubscriptionOutcome>(
                    [gateway, request = std::move(request)]() mutable {
                        return gateway->cancel_entitlement(request);
                    });
                if (!outcome) {
                    co_return err_res(503, outcome.error().code, outcome.error().message);
                }
                if (auto* ok = std::get_if<entitlement::EntitlementSubscriptionResult>(
                        &*outcome)) {
                    co_return cell_http::entitlement_command_response(
                        "cancelled", ok->replayed, *tenant, ok->subscription,
                        ok->translation, ok->role_translation,
                        ok->replayed ? 200 : 201);
                }
                if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                    co_return err_res(cell_http::status_for(rejected->reason),
                                      rejected->reason.code, rejected->reason.message);
                }
                const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
                co_return cell_http::unknown_response(unknown.key,
                                                      unknown.observation_error);
            }
        }

        // GET .../subscriptions/{subscription}/translations
        if (req.method() == http::verb::get && seg.size() == 6 &&
            seg[3] == "subscriptions" && seg[5] == "translations") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto subscription =
                cell_http::entitlement_subscription_path(seg[4]);
            if (!subscription) {
                co_return err_res(400, "validation_failed", subscription.error().message);
            }
            CellEntitlementSubscriptionTranslationsRequest request;
            request.tenant = *tenant;
            request.subscription = *subscription;
            request.reader = cred->principal;
            const auto limit = cell_http::query_u64_checked(query, "limit");
            if (limit.present &&
                (!limit.valid || limit.value == 0 ||
                 limit.value > entitlement::max_entitlement_translation_page)) {
                co_return err_res(400, "validation_failed", "limit is out of range");
            }
            if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
            const auto after = cell_http::query_u64_checked(query, "after_revision");
            if (after.present && (!after.valid || after.value == 0)) {
                co_return err_res(400, "validation_failed", "after_revision is invalid");
            }
            if (after.present) request.after_revision = after.value;
            auto page = co_await impl.cell_offload<
                Result<entitlement::EntitlementTranslationPage>>(
                [gateway, request]() {
                    return gateway->list_entitlement_subscription_translations(request);
                });
            if (!page) co_return err_res(503, page.error().code, page.error().message);
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()),
                                  page->error().code, page->error().message);
            }
            bj::array translations;
            for (const auto& tr : (**page).translations) {
                translations.push_back(cell_http::entitlement_translation_json(tr));
            }
            bj::object response;
            response["tenant"] = tenant->str();
            response["subscription"] = subscription->str();
            response["translations"] = std::move(translations);
            response["truncated"] = (**page).truncated;
            co_return json_res(200, std::move(response));
        }

        // GET .../subscriptions/{subscription}/role-translations
        if (req.method() == http::verb::get && seg.size() == 6 &&
            seg[3] == "subscriptions" && seg[5] == "role-translations") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto subscription =
                cell_http::entitlement_subscription_path(seg[4]);
            if (!subscription) {
                co_return err_res(400, "validation_failed", subscription.error().message);
            }
            CellEntitlementSubscriptionRoleTranslationsRequest request;
            request.tenant = *tenant;
            request.subscription = *subscription;
            request.reader = cred->principal;
            const auto limit = cell_http::query_u64_checked(query, "limit");
            if (limit.present &&
                (!limit.valid || limit.value == 0 ||
                 limit.value > entitlement::max_entitlement_translation_page)) {
                co_return err_res(400, "validation_failed", "limit is out of range");
            }
            if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
            const auto after = cell_http::query_u64_checked(query, "after_revision");
            if (after.present && (!after.valid || after.value == 0)) {
                co_return err_res(400, "validation_failed", "after_revision is invalid");
            }
            if (after.present) request.after_revision = after.value;
            auto page = co_await impl.cell_offload<
                Result<entitlement::EntitlementRoleTranslationPage>>(
                [gateway, request]() {
                    return gateway->list_entitlement_subscription_role_translations(request);
                });
            if (!page) co_return err_res(503, page.error().code, page.error().message);
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()),
                                  page->error().code, page->error().message);
            }
            bj::array role_translations;
            for (const auto& tr : (**page).translations) {
                role_translations.push_back(
                    cell_http::entitlement_role_translation_json(tr));
            }
            bj::object response;
            response["tenant"] = tenant->str();
            response["subscription"] = subscription->str();
            response["role_translations"] = std::move(role_translations);
            response["truncated"] = (**page).truncated;
            co_return json_res(200, std::move(response));
        }

        // GET /v1/cell/entitlement/translations
        if (req.method() == http::verb::get && seg.size() == 4 &&
            seg[3] == "translations") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            CellEntitlementTranslationsRequest request;
            request.tenant = *tenant;
            request.reader = cred->principal;
            if (cell_http::query_text(query, "status").has_value()) {
                const auto status = cell_http::entitlement_status_query(query);
                if (!status) {
                    co_return err_res(400, "validation_failed", status.error().message);
                }
                request.status = *status;
            }
            const auto limit = cell_http::query_u64_checked(query, "limit");
            if (limit.present &&
                (!limit.valid || limit.value == 0 ||
                 limit.value > entitlement::max_entitlement_translation_page)) {
                co_return err_res(400, "validation_failed", "limit is out of range");
            }
            if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
            if (const auto after = cell_http::query_text(query, "after_translation");
                after) {
                const auto parsed =
                    entitlement::EntitlementTranslationId::from_string(*after);
                if (!parsed || parsed->is_nil()) {
                    co_return err_res(400, "validation_failed",
                                      "after_translation is invalid");
                }
                request.after_translation = *parsed;
            }
            auto page = co_await impl.cell_offload<
                Result<entitlement::EntitlementTranslationPage>>(
                [gateway, request]() { return gateway->list_entitlement_translations(request); });
            if (!page) co_return err_res(503, page.error().code, page.error().message);
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()),
                                  page->error().code, page->error().message);
            }
            bj::array translations;
            for (const auto& tr : (**page).translations) {
                translations.push_back(cell_http::entitlement_translation_json(tr));
            }
            bj::object response;
            response["tenant"] = tenant->str();
            response["translations"] = std::move(translations);
            response["truncated"] = (**page).truncated;
            co_return json_res(200, std::move(response));
        }

        // GET /v1/cell/entitlement/role-translations
        if (req.method() == http::verb::get && seg.size() == 4 &&
            seg[3] == "role-translations") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            CellEntitlementRoleTranslationsRequest request;
            request.tenant = *tenant;
            request.reader = cred->principal;
            if (cell_http::query_text(query, "status").has_value()) {
                const auto status = cell_http::entitlement_status_query(query);
                if (!status) {
                    co_return err_res(400, "validation_failed", status.error().message);
                }
                request.status = *status;
            }
            const auto limit = cell_http::query_u64_checked(query, "limit");
            if (limit.present &&
                (!limit.valid || limit.value == 0 ||
                 limit.value > entitlement::max_entitlement_translation_page)) {
                co_return err_res(400, "validation_failed", "limit is out of range");
            }
            if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
            if (const auto after =
                    cell_http::query_text(query, "after_role_translation");
                after) {
                const auto parsed =
                    entitlement::EntitlementRoleTranslationId::from_string(*after);
                if (!parsed || parsed->is_nil()) {
                    co_return err_res(400, "validation_failed",
                                      "after_role_translation is invalid");
                }
                request.after_translation = *parsed;
            }
            auto page = co_await impl.cell_offload<
                Result<entitlement::EntitlementRoleTranslationPage>>(
                [gateway, request]() {
                    return gateway->list_entitlement_role_translations(request);
                });
            if (!page) co_return err_res(503, page.error().code, page.error().message);
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()),
                                  page->error().code, page->error().message);
            }
            bj::array role_translations;
            for (const auto& tr : (**page).translations) {
                role_translations.push_back(
                    cell_http::entitlement_role_translation_json(tr));
            }
            bj::object response;
            response["tenant"] = tenant->str();
            response["role_translations"] = std::move(role_translations);
            response["truncated"] = (**page).truncated;
            co_return json_res(200, std::move(response));
        }

        // POST /v1/cell/entitlement/translations/apply
        if (req.method() == http::verb::post && seg.size() == 5 &&
            seg[3] == "translations" && seg[4] == "apply") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            CellEntitlementApplyRequest request;
            request.tenant = *tenant;
            request.actor = cred->principal;
            if (const auto limit = cell_http::i64_field(*body, "limit"); limit) {
                if (*limit < 1 ||
                    *limit > static_cast<std::int64_t>(
                                 entitlement::max_entitlement_translation_batch)) {
                    co_return err_res(400, "validation_failed", "limit is out of range");
                }
                request.limit = static_cast<std::uint32_t>(*limit);
            }
            if (const auto* retry = cell_http::field(*body, "retry_blocked");
                retry != nullptr && !retry->is_null()) {
                if (!retry->is_bool()) {
                    co_return err_res(400, "validation_failed",
                                      "retry_blocked must be a boolean");
                }
                request.retry_blocked = retry->as_bool();
            }
            auto result = co_await impl.cell_offload<Result<CellEntitlementApplyResult>>(
                [gateway, request]() {
                    return gateway->apply_entitlement_translations(request);
                });
            if (!result) co_return err_res(503, result.error().code, result.error().message);
            if (!result->has_value()) {
                co_return err_res(cell_http::status_for(result->error()),
                                  result->error().code, result->error().message);
            }
            bj::array items;
            for (const auto& item : (**result).items) {
                items.push_back(cell_http::entitlement_apply_item_json(item));
            }
            for (const auto& item : (**result).role_items) {
                items.push_back(cell_http::entitlement_role_apply_item_json(item));
            }
            bj::object response;
            response["tenant"] = tenant->str();
            response["state"] = "reconciled";
            response["applied"] = static_cast<std::uint64_t>((**result).applied);
            response["blocked"] = static_cast<std::uint64_t>((**result).blocked);
            response["unknown"] = static_cast<std::uint64_t>((**result).unknown);
            response["truncated"] = (**result).truncated;
            response["items"] = std::move(items);
            co_return json_res(200, std::move(response));
        }
    }

    // ══ F5++++ director injection -> memory translation reconciliation ═════
    // POST /v1/cell/director/memory-translations/apply (admin scope). Each eligible
    // translation (active world where the authenticated actor holds perm_director) is
    // materialized through the existing F3 memory authority with its deterministic
    // memory command; deterministic rejections block, ambiguous COMMITs stay pending.
    if (req.method() == http::verb::post && seg.size() == 5 &&
        seg[2] == "director" && seg[3] == "memory-translations" &&
        seg[4] == "apply") {
        if (admin_scope_denied(*cred))
            co_return err_res(403, "insufficient_scope", "scope admin required");
        const auto body = body_object(req);
        if (!body)
            co_return err_res(400, "validation_failed", "body must be a JSON object");
        CellDirectorMemoryApplyRequest request;
        request.tenant = *tenant;
        request.actor = cred->principal;
        if (const auto* limit_value = cell_http::field(*body, "limit");
            limit_value != nullptr && !limit_value->is_null()) {
            const auto limit = cell_http::i64_field(*body, "limit");
            if (!limit || *limit <= 0 ||
                *limit > static_cast<std::int64_t>(
                             director::max_director_memory_translation_batch)) {
                co_return err_res(400, "validation_failed", "limit is out of range");
            }
            request.limit = static_cast<std::uint32_t>(*limit);
        }
        if (const auto* retry = cell_http::field(*body, "retry_blocked");
            retry != nullptr && !retry->is_null()) {
            if (!retry->is_bool()) {
                co_return err_res(400, "validation_failed",
                                  "retry_blocked must be a boolean");
            }
            request.retry_blocked = retry->as_bool();
        }
        auto result =
            co_await impl.cell_offload<Result<api::CellDirectorMemoryApplyResult>>(
                [gateway, request]() {
                    return gateway->apply_director_memory_translations(request);
                });
        if (!result) co_return err_res(503, result.error().code, result.error().message);
        if (!result->has_value()) {
            co_return err_res(cell_http::status_for(result->error()),
                              result->error().code, result->error().message);
        }
        bj::array items;
        for (const auto& item : (**result).items) {
            items.push_back(cell_http::director_memory_apply_item_json(item));
        }
        bj::object response;
        response["tenant"] = tenant->str();
        response["state"] = "reconciled";
        response["applied"] = static_cast<std::uint64_t>((**result).applied);
        response["blocked"] = static_cast<std::uint64_t>((**result).blocked);
        response["unknown"] = static_cast<std::uint64_t>((**result).unknown);
        response["truncated"] = (**result).truncated;
        response["items"] = std::move(items);
        co_return json_res(200, std::move(response));
    }

    // ══ F5 persistent timeline / lineage ═══════════════════════════════════
    // Prefix /v1/cell/worlds/{world}/timeline. tenant comes from the assembly, world from
    // the path and actor/reader from the authenticated principal; none of those three is
    // ever read from a body/query. Governance mutations (register root, discard, cutpoint
    // create/pin/release) need admin scope, branch writes need reply and every read needs
    // read; the timeline authority keeps no resource-level ACL of its own.
    if (seg.size() >= 6 && seg[2] == "worlds" && seg[4] == "timeline") {
        const auto timeline_world_id =
            cell_http::parse_path_id<world::WorldId>(seg[3], "world");
        if (!timeline_world_id) {
            co_return err_res(400, "validation_failed", timeline_world_id.error().message);
        }
        const world::WorldId timeline_world = *timeline_world_id;
        const timeline::TimelineScope timeline_scope{*tenant, timeline_world};

        // ══ F5+++++ world-level batch director control ══════════════════════
        {
        const director::DirectorScope director_scope{*tenant, timeline_world};
        // POST /v1/cell/worlds/{world}/timeline/director/batches (admin + perm_director)
        if (req.method() == http::verb::post && seg.size() == 7 && seg[5] == "director" &&
            seg[6] == "batches") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            const auto action = cell_http::director_batch_action_field(*body);
            if (!action) {
                co_return err_res(400, "validation_failed", action.error().message);
            }
            const auto sessions = cell_http::director_batch_sessions_field(*body);
            if (!sessions) {
                co_return err_res(400, "validation_failed", sessions.error().message);
            }
            CellDirectorBatchRequest request;
            request.scope = director_scope;
            request.action = *action;
            request.sessions = *sessions;
            request.actor = cred->principal;
            request.command = *command;
            if (*action == director::DirectorBatchAction::pause) {
                const auto mode = cell_http::director_pause_mode_field(*body);
                if (!mode) {
                    co_return err_res(400, "validation_failed", mode.error().message);
                }
                request.mode = *mode;
            } else if (*action == director::DirectorBatchAction::step) {
                const auto n = cell_http::director_u64_field(*body, "n");
                if (!n) {
                    co_return err_res(400, "validation_failed", n.error().message);
                }
                if (*n > static_cast<std::uint64_t>(
                             std::numeric_limits<std::uint32_t>::max())) {
                    co_return err_res(400, "validation_failed",
                                      "n must be an integer in 1..16");
                }
                request.step_count = static_cast<std::uint32_t>(*n);
            }
            auto outcome = co_await impl.cell_offload<CellDirectorBatchOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->batch_director(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* result = std::get_if<director::DirectorBatchResult>(&*outcome)) {
                bj::object effect;
                effect["batch"] = cell_http::director_batch_json(result->batch);
                bj::array items;
                for (const auto& item : result->items) {
                    items.push_back(cell_http::director_batch_item_json(item));
                }
                effect["items"] = std::move(items);
                co_return cell_http::timeline_command_response(
                    "batched", result->replayed, *tenant, timeline_world,
                    std::move(effect), result->replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // GET /v1/cell/worlds/{world}/timeline/director/batches (read + perm_read_world)
        if (req.method() == http::verb::get && seg.size() == 7 && seg[5] == "director" &&
            seg[6] == "batches") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            std::uint32_t limit = director::default_director_batch_page_rows;
            if (const auto parsed = cell_http::query_u64_checked(query, "limit");
                parsed.present) {
                if (!parsed.valid || parsed.value == 0 ||
                    parsed.value > director::max_director_batch_page_rows) {
                    co_return err_res(400, "validation_failed", "limit must be 1..64");
                }
                limit = static_cast<std::uint32_t>(parsed.value);
            }
            std::optional<director::DirectorBatchId> after_batch;
            if (const auto after = cell_http::query_text(query, "after_batch"); after) {
                const auto parsed = cell_http::parse_path_id<director::DirectorBatchId>(
                    *after, "after_batch");
                if (!parsed) {
                    co_return err_res(400, "validation_failed", parsed.error().message);
                }
                after_batch = *parsed;
            }
            CellDirectorBatchesRequest request;
            request.scope = director_scope;
            request.limit = limit;
            request.after_batch = after_batch;
            request.reader = cred->principal;
            auto page = co_await impl.cell_offload<
                Result<director::DirectorBatchPage>>([gateway, request]() {
                return gateway->list_director_batches(request);
            });
            if (!page) {
                co_return err_res(503, page.error().code, page.error().message);
            }
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()),
                                  page->error().code, page->error().message);
            }
            bj::array batches;
            for (const auto& batch : (**page).batches) {
                batches.push_back(cell_http::director_batch_json(batch));
            }
            bj::object payload;
            payload["batches"] = std::move(batches);
            payload["truncated"] = (**page).truncated;
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // GET /v1/cell/worlds/{world}/timeline/director/batches/{batch} (read)
        if (req.method() == http::verb::get && seg.size() == 8 && seg[5] == "director" &&
            seg[6] == "batches") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto batch =
                cell_http::parse_path_id<director::DirectorBatchId>(seg[7], "batch");
            if (!batch) {
                co_return err_res(400, "validation_failed", batch.error().message);
            }
            CellDirectorBatchReadRequest request;
            request.scope = director_scope;
            request.batch = *batch;
            request.reader = cred->principal;
            auto view = co_await impl.cell_offload<
                Result<director::DirectorBatchView>>([gateway, request]() {
                return gateway->get_director_batch(request);
            });
            if (!view) {
                co_return err_res(503, view.error().code, view.error().message);
            }
            if (!view->has_value()) {
                co_return err_res(cell_http::status_for(view->error()),
                                  view->error().code, view->error().message);
            }
            bj::array items;
            for (const auto& item : (**view).items) {
                items.push_back(cell_http::director_batch_item_json(item));
            }
            bj::object payload;
            payload["batch"] = cell_http::director_batch_json((**view).batch);
            payload["items"] = std::move(items);
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }
        }

        // POST /v1/cell/worlds/{world}/timeline/sessions (register root; admin)
        if (req.method() == http::verb::post && seg.size() == 6 && seg[5] == "sessions") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto session = cell_http::timeline_session_field(*body, "session");
            if (!session || !session->has_value()) {
                co_return err_res(400, "validation_failed",
                                  "session must be a non-nil ULID");
            }
            const auto canon = cell_http::timeline_session_field(*body, "canon");
            if (!canon || !canon->has_value()) {
                co_return err_res(400, "validation_failed", "canon must be a non-nil ULID");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            CellTimelineRegisterRootRequest request;
            request.scope = timeline_scope;
            request.session = **session;
            request.canon = **canon;
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellTimelineNodeOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->register_timeline_root(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* node = std::get_if<timeline::TimelineNodeResult>(&*outcome)) {
                bj::object effect = cell_http::timeline_node_json(node->node);
                co_return cell_http::timeline_command_response(
                    "committed", node->replayed, *tenant, timeline_world, std::move(effect),
                    node->replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // GET /v1/cell/worlds/{world}/timeline/sessions (bounded node list; read)
        if (req.method() == http::verb::get && seg.size() == 6 && seg[5] == "sessions") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            CellTimelineNodeListRequest request;
            request.scope = timeline_scope;
            request.reader = cred->principal;
            if (const auto parent = cell_http::query_text(query, "parent"); parent) {
                const auto parsed = SessionId::from_string(*parent);
                if (!parsed || parsed->is_nil()) {
                    co_return err_res(400, "validation_failed",
                                      "parent must be a non-nil ULID");
                }
                request.parent = *parsed;
            }
            if (const auto state = cell_http::query_text(query, "state"); state) {
                const auto parsed = timeline::timeline_node_state_from_name(*state);
                if (!parsed) {
                    co_return err_res(400, "validation_failed",
                                      "state must be active, sandbox or sealed");
                }
                request.state = *parsed;
            }
            const auto limit = cell_http::query_u64_checked(query, "limit");
            if (limit.present &&
                (!limit.valid || limit.value == 0 ||
                 limit.value > timeline::max_timeline_node_page)) {
                co_return err_res(400, "validation_failed", "limit must be 1..256");
            }
            if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
            if (const auto after = cell_http::query_text(query, "after_session"); after) {
                const auto parsed = SessionId::from_string(*after);
                if (!parsed || parsed->is_nil()) {
                    co_return err_res(400, "validation_failed",
                                      "after_session must be a non-nil ULID");
                }
                request.after_session = *parsed;
            }
            auto page = co_await impl.cell_offload<Result<timeline::TimelineNodePage>>(
                [gateway, request]() { return gateway->list_timeline_nodes(request); });
            if (!page) co_return err_res(503, page.error().code, page.error().message);
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()), page->error().code,
                                  page->error().message);
            }
            bj::array nodes;
            for (const auto& node : (**page).nodes) {
                nodes.push_back(cell_http::timeline_node_json(node));
            }
            bj::object payload;
            payload["nodes"] = std::move(nodes);
            payload["truncated"] = (**page).truncated;
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // GET /v1/cell/worlds/{world}/timeline/sessions/{session} (read)
        if (req.method() == http::verb::get && seg.size() == 7 && seg[5] == "sessions") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            CellTimelineNodeReadRequest request;
            request.scope = timeline_scope;
            request.session = *session;
            request.reader = cred->principal;
            auto node = co_await impl.cell_offload<Result<timeline::TimelineNode>>(
                [gateway, request]() { return gateway->get_timeline_node(request); });
            if (!node) co_return err_res(503, node.error().code, node.error().message);
            if (!node->has_value()) {
                co_return err_res(cell_http::status_for(node->error()), node->error().code,
                                  node->error().message);
            }
            bj::object payload;
            payload["node"] = cell_http::timeline_node_json(**node);
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // GET /v1/cell/worlds/{world}/timeline/sessions/{session}/chain (read)
        if (req.method() == http::verb::get && seg.size() == 8 && seg[5] == "sessions" &&
            seg[7] == "chain") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            CellTimelineChainReadRequest request;
            request.scope = timeline_scope;
            request.viewer = *session;
            request.reader = cred->principal;
            auto chain = co_await impl.cell_offload<Result<timeline::TimelineChain>>(
                [gateway, request]() { return gateway->get_timeline_chain(request); });
            if (!chain) co_return err_res(503, chain.error().code, chain.error().message);
            if (!chain->has_value()) {
                co_return err_res(cell_http::status_for(chain->error()),
                                  chain->error().code, chain->error().message);
            }
            bj::array nodes;
            for (const auto& node : (**chain).nodes) {
                nodes.push_back(cell_http::timeline_node_json(node));
            }
            bj::object payload;
            payload["viewer"] = (**chain).viewer.str();
            payload["nodes"] = std::move(nodes);
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // POST .../sessions/{session}/advance (reply)
        if (req.method() == http::verb::post && seg.size() == 8 && seg[5] == "sessions" &&
            seg[7] == "advance") {
            if (!cred->allows(api::kScopeReply))
                co_return err_res(403, "insufficient_scope", "scope reply required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto committed_seq = cell_http::timeline_u64_field(*body, "committed_seq");
            if (!committed_seq) {
                co_return err_res(400, "validation_failed",
                                  committed_seq.error().message);
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            CellTimelineAdvanceRequest request;
            request.scope = timeline_scope;
            request.session = *session;
            request.committed_seq = *committed_seq;
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellTimelineNodeOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->advance_timeline(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* node = std::get_if<timeline::TimelineNodeResult>(&*outcome)) {
                bj::object effect = cell_http::timeline_node_json(node->node);
                co_return cell_http::timeline_command_response(
                    "committed", node->replayed, *tenant, timeline_world, std::move(effect));
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // POST .../sessions/{session}/forks and .../sandbox (reply)
        if (req.method() == http::verb::post && seg.size() == 8 && seg[5] == "sessions" &&
            (seg[7] == "forks" || seg[7] == "sandbox")) {
            if (!cred->allows(api::kScopeReply))
                co_return err_res(403, "insufficient_scope", "scope reply required");
            const bool sandbox_route = seg[7] == "sandbox";
            const auto parent = cell_http::timeline_session_path(seg[6]);
            if (!parent) {
                co_return err_res(400, "validation_failed", parent.error().message);
            }
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto fork_offset = cell_http::timeline_u64_field(*body, "fork_offset");
            if (!fork_offset) {
                co_return err_res(400, "validation_failed", fork_offset.error().message);
            }
            const auto new_session =
                cell_http::timeline_session_field(*body, "new_session");
            if (!new_session || !new_session->has_value()) {
                co_return err_res(400, "validation_failed",
                                  "new_session must be an explicit non-nil ULID");
            }
            const auto canon = cell_http::timeline_session_field(*body, "canon");
            if (!canon) {
                co_return err_res(400, "validation_failed", canon.error().message);
            }
            const auto sandbox_flag = cell_http::timeline_bool_field(*body, "sandbox");
            if (!sandbox_flag) {
                co_return err_res(400, "validation_failed", sandbox_flag.error().message);
            }
            if (sandbox_route && sandbox_flag->has_value() && !**sandbox_flag) {
                co_return err_res(400, "validation_failed",
                                  "sandbox must be true on the sandbox route");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            CellTimelineForkRequest request;
            request.scope = timeline_scope;
            request.parent = *parent;
            request.fork_offset = *fork_offset;
            request.new_session = **new_session;
            request.canon = *canon;
            request.sandbox = sandbox_route || (sandbox_flag->has_value() && **sandbox_flag);
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellTimelineNodeOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->fork_timeline(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* node = std::get_if<timeline::TimelineNodeResult>(&*outcome)) {
                bj::object effect = cell_http::timeline_node_json(node->node);
                co_return cell_http::timeline_command_response(
                    sandbox_route ? "sandboxed" : "committed", node->replayed, *tenant,
                    timeline_world, std::move(effect), node->replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // POST .../sessions/{session}/rollback (reply)
        if (req.method() == http::verb::post && seg.size() == 8 && seg[5] == "sessions" &&
            seg[7] == "rollback") {
            if (!cred->allows(api::kScopeReply))
                co_return err_res(403, "insufficient_scope", "scope reply required");
            const auto source = cell_http::timeline_session_path(seg[6]);
            if (!source) {
                co_return err_res(400, "validation_failed", source.error().message);
            }
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto to_seq = cell_http::timeline_u64_field(*body, "to_seq");
            if (!to_seq) {
                co_return err_res(400, "validation_failed", to_seq.error().message);
            }
            const auto new_session =
                cell_http::timeline_session_field(*body, "new_session");
            if (!new_session || !new_session->has_value()) {
                co_return err_res(400, "validation_failed",
                                  "new_session must be an explicit non-nil ULID");
            }
            const auto canon = cell_http::timeline_session_field(*body, "canon");
            if (!canon) {
                co_return err_res(400, "validation_failed", canon.error().message);
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            CellTimelineRollbackRequest request;
            request.scope = timeline_scope;
            request.source = *source;
            request.to_seq = *to_seq;
            request.new_session = **new_session;
            request.canon = *canon;
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellTimelineNodeOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->rollback_timeline(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* node = std::get_if<timeline::TimelineNodeResult>(&*outcome)) {
                bj::object effect = cell_http::timeline_node_json(node->node);
                co_return cell_http::timeline_command_response(
                    "committed", node->replayed, *tenant, timeline_world, std::move(effect),
                    node->replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // POST .../sessions/{session}/discard (admin)
        if (req.method() == http::verb::post && seg.size() == 8 && seg[5] == "sessions" &&
            seg[7] == "discard") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto branch = cell_http::timeline_session_path(seg[6]);
            if (!branch) {
                co_return err_res(400, "validation_failed", branch.error().message);
            }
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            CellTimelineDiscardRequest request;
            request.scope = timeline_scope;
            request.branch = *branch;
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellTimelineDiscardOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->discard_timeline(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* discarded = std::get_if<timeline::TimelineDiscardResult>(&*outcome)) {
                bj::object effect;
                effect["sealed_nodes"] = discarded->sealed_nodes;
                co_return cell_http::timeline_command_response(
                    "discarded", discarded->replayed, *tenant, timeline_world,
                    std::move(effect));
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // POST /v1/cell/worlds/{world}/timeline/cutpoints (admin)
        if (req.method() == http::verb::post && seg.size() == 6 && seg[5] == "cutpoints") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto session = cell_http::timeline_session_field(*body, "session");
            if (!session || !session->has_value()) {
                co_return err_res(400, "validation_failed",
                                  "session must be a non-nil ULID");
            }
            const auto cut_seq = cell_http::timeline_u64_field(*body, "cut_seq");
            if (!cut_seq) {
                co_return err_res(400, "validation_failed", cut_seq.error().message);
            }
            const auto canon = cell_http::timeline_session_field(*body, "canon");
            if (!canon || !canon->has_value()) {
                co_return err_res(400, "validation_failed", "canon must be a non-nil ULID");
            }
            CellTimelineCutpointCreateRequest request;
            request.scope = timeline_scope;
            request.session = **session;
            request.cut_seq = *cut_seq;
            request.canon = **canon;
            request.reason = cell_http::string_field(*body, "reason").value_or("");
            if (const auto* version = cell_http::field(*body, "schema_version");
                version != nullptr && !version->is_null()) {
                const auto parsed = cell_http::i64_field(*body, "schema_version");
                if (!parsed || *parsed <= 0 ||
                    *parsed > static_cast<std::int64_t>(
                                 timeline::max_timeline_cut_schema_version)) {
                    co_return err_res(400, "validation_failed",
                                      "schema_version is outside the supported range");
                }
                request.schema_version = static_cast<std::uint32_t>(*parsed);
            }
            if (const auto retention = cell_http::timeline_optional_u64_field(*body, "retention_ms");
                retention) {
                request.retention_ms = retention->value_or(0);
            } else {
                co_return err_res(400, "validation_failed", retention.error().message);
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellTimelineCutpointOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->create_timeline_cutpoint(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* cutpoint = std::get_if<CellTimelineCutpointCommandResult>(&*outcome)) {
                bj::object effect =
                    cell_http::timeline_cutpoint_json(cutpoint->result.cutpoint);
                if (!cutpoint->pin.is_nil()) effect["pin"] = cutpoint->pin.str();
                co_return cell_http::timeline_command_response(
                    "checkpointed", cutpoint->result.replayed, *tenant, timeline_world,
                    std::move(effect), cutpoint->result.replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // POST /v1/cell/worlds/{world}/timeline/cutpoints/reap (admin)
        if (req.method() == http::verb::post && seg.size() == 7 && seg[5] == "cutpoints" &&
            seg[6] == "reap") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            CellTimelineCutpointReapRequest request;
            request.scope = timeline_scope;
            if (const auto limit = cell_http::timeline_optional_u64_field(*body, "limit");
                limit) {
                if (limit->has_value()) {
                    if (**limit == 0 ||
                        **limit > timeline::max_timeline_reap_limit) {
                        co_return err_res(400, "validation_failed",
                                          "limit must be 1..256");
                    }
                    request.limit = static_cast<std::uint32_t>(**limit);
                }
            } else {
                co_return err_res(400, "validation_failed", limit.error().message);
            }
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellTimelineReapOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->reap_timeline_cutpoints(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* reaped = std::get_if<timeline::ReapTimelineCutpointsResult>(&*outcome)) {
                bj::object effect;
                effect["released_pins"] = reaped->released_pins;
                effect["expired_cutpoints"] = reaped->expired_cutpoints;
                co_return cell_http::timeline_command_response(
                    "reaped", reaped->replayed, *tenant, timeline_world,
                    std::move(effect), reaped->replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // GET /v1/cell/worlds/{world}/timeline/cutpoints (read)
        if (req.method() == http::verb::get && seg.size() == 6 && seg[5] == "cutpoints") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            CellTimelineCutpointListRequest request;
            request.scope = timeline_scope;
            request.reader = cred->principal;
            if (const auto session = cell_http::query_text(query, "session"); session) {
                const auto parsed = SessionId::from_string(*session);
                if (!parsed || parsed->is_nil()) {
                    co_return err_res(400, "validation_failed",
                                      "session must be a non-nil ULID");
                }
                request.session = *parsed;
            }
            const auto limit = cell_http::query_u64_checked(query, "limit");
            if (limit.present &&
                (!limit.valid || limit.value == 0 ||
                 limit.value > timeline::max_timeline_cutpoint_page)) {
                co_return err_res(400, "validation_failed", "limit must be 1..128");
            }
            if (limit.present) request.limit = static_cast<std::uint32_t>(limit.value);
            if (const auto after = cell_http::query_text(query, "after_cut"); after) {
                const auto parsed = timeline::TimelineCutId::from_string(*after);
                if (!parsed || parsed->is_nil()) {
                    co_return err_res(400, "validation_failed",
                                      "after_cut must be a non-nil ULID");
                }
                request.after_cut = *parsed;
            }
            if (const auto include_expired = cell_http::query_text(query, "include_expired");
                include_expired) {
                if (*include_expired == "1") request.include_expired = true;
                else if (*include_expired != "0") {
                    co_return err_res(400, "validation_failed",
                                      "include_expired must be 0 or 1");
                }
            }
            auto page =
                co_await impl.cell_offload<Result<timeline::TimelineCutpointPage>>(
                    [gateway, request]() {
                        return gateway->list_timeline_cutpoints(request);
                    });
            if (!page) co_return err_res(503, page.error().code, page.error().message);
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()), page->error().code,
                                  page->error().message);
            }
            bj::array cutpoints;
            for (const auto& cutpoint : (**page).cutpoints) {
                cutpoints.push_back(cell_http::timeline_cutpoint_json(cutpoint));
            }
            bj::object payload;
            payload["cutpoints"] = std::move(cutpoints);
            payload["truncated"] = (**page).truncated;
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // GET /v1/cell/worlds/{world}/timeline/cutpoints/{cut} (read)
        if (req.method() == http::verb::get && seg.size() == 7 && seg[5] == "cutpoints") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto cut = cell_http::timeline_cut_path(seg[6]);
            if (!cut) co_return err_res(400, "validation_failed", cut.error().message);
            CellTimelineCutpointReadRequest request;
            request.scope = timeline_scope;
            request.cut = *cut;
            request.reader = cred->principal;
            auto cutpoint = co_await impl.cell_offload<Result<timeline::TimelineCutpoint>>(
                [gateway, request]() { return gateway->get_timeline_cutpoint(request); });
            if (!cutpoint) {
                co_return err_res(503, cutpoint.error().code, cutpoint.error().message);
            }
            if (!cutpoint->has_value()) {
                co_return err_res(cell_http::status_for(cutpoint->error()),
                                  cutpoint->error().code, cutpoint->error().message);
            }
            bj::object payload;
            payload["cutpoint"] = cell_http::timeline_cutpoint_json(**cutpoint);
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // POST .../cutpoints/{cut}/pins (admin)
        if (req.method() == http::verb::post && seg.size() == 8 && seg[5] == "cutpoints" &&
            seg[7] == "pins") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto cut = cell_http::timeline_cut_path(seg[6]);
            if (!cut) co_return err_res(400, "validation_failed", cut.error().message);
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            CellTimelineCutpointPinRequest request;
            request.scope = timeline_scope;
            request.cut = *cut;
            request.reason = cell_http::string_field(*body, "reason").value_or("");
            if (const auto retention = cell_http::timeline_optional_u64_field(*body, "retention_ms");
                retention) {
                request.retention_ms = retention->value_or(0);
            } else {
                co_return err_res(400, "validation_failed", retention.error().message);
            }
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellTimelineCutpointOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->pin_timeline_cutpoint(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* cutpoint = std::get_if<CellTimelineCutpointCommandResult>(&*outcome)) {
                bj::object effect =
                    cell_http::timeline_cutpoint_json(cutpoint->result.cutpoint);
                if (!cutpoint->pin.is_nil()) effect["pin"] = cutpoint->pin.str();
                co_return cell_http::timeline_command_response(
                    "pinned", cutpoint->result.replayed, *tenant, timeline_world,
                    std::move(effect));
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // POST .../cutpoints/{cut}/pins/{pin}/release (admin)
        if (req.method() == http::verb::post && seg.size() == 10 && seg[5] == "cutpoints" &&
            seg[7] == "pins" && seg[9] == "release") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto cut = cell_http::timeline_cut_path(seg[6]);
            if (!cut) co_return err_res(400, "validation_failed", cut.error().message);
            const auto pin = cell_http::timeline_pin_path(seg[8]);
            if (!pin) co_return err_res(400, "validation_failed", pin.error().message);
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            CellTimelineCutpointReleaseRequest request;
            request.scope = timeline_scope;
            request.cut = *cut;
            request.pin = *pin;
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellTimelineCutpointOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->release_timeline_cutpoint(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* cutpoint = std::get_if<CellTimelineCutpointCommandResult>(&*outcome)) {
                bj::object effect =
                    cell_http::timeline_cutpoint_json(cutpoint->result.cutpoint);
                if (!cutpoint->pin.is_nil()) effect["pin"] = cutpoint->pin.str();
                co_return cell_http::timeline_command_response(
                    "released", cutpoint->result.replayed, *tenant, timeline_world,
                    std::move(effect));
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // ══ Persistent director control plane ═══════════════════════════════
        // Prefix .../timeline/sessions/{session}/director. Tenant comes from the
        // assembly, world/session from the path and actor/reader from the token; none is
        // read from a body/query. Every mutation is admin-scope and re-checks the world
        // perm_director permission inside the store; reads need read scope + perm_read_world.
        const director::DirectorScope director_scope{*tenant, timeline_world};

        // GET .../sessions/{session}/director (read)
        if (req.method() == http::verb::get && seg.size() == 8 && seg[5] == "sessions" &&
            seg[7] == "director") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            CellDirectorStateReadRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.reader = cred->principal;
            auto state = co_await impl.cell_offload<Result<director::DirectorState>>(
                [gateway, request]() { return gateway->get_director_state(request); });
            if (!state) {
                co_return err_res(503, state.error().code, state.error().message);
            }
            if (!state->has_value()) {
                co_return err_res(cell_http::status_for(state->error()),
                                  state->error().code, state->error().message);
            }
            bj::object payload;
            payload["director"] = cell_http::director_state_json(**state);
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // GET .../sessions/{session}/director/injections|recalls (read, bounded keyset)
        if (req.method() == http::verb::get && seg.size() == 9 && seg[5] == "sessions" &&
            seg[7] == "director" &&
            (seg[8] == "injections" || seg[8] == "recalls")) {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            const bool injections = seg[8] == "injections";
            std::uint32_t limit = director::default_director_page_rows;
            if (const auto parsed = cell_http::query_u64_checked(query, "limit");
                parsed.present) {
                if (!parsed.valid || parsed.value == 0 ||
                    parsed.value > director::max_director_page_rows) {
                    co_return err_res(400, "validation_failed", "limit must be 1..256");
                }
                limit = static_cast<std::uint32_t>(parsed.value);
            }
            std::optional<std::uint64_t> after_seq;
            if (const auto parsed = cell_http::query_u64_checked(query, "after_seq");
                parsed.present) {
                if (!parsed.valid || parsed.value == 0) {
                    co_return err_res(400, "validation_failed",
                                      "after_seq must be a positive integer");
                }
                after_seq = parsed.value;
            }
            if (injections) {
                CellDirectorInjectionsRequest request;
                request.scope = director_scope;
                request.session = *session;
                request.limit = limit;
                request.after_seq = after_seq;
                request.reader = cred->principal;
                auto page = co_await impl.cell_offload<
                    Result<director::DirectorInjectionPage>>(
                    [gateway, request]() { return gateway->list_director_injections(request); });
                if (!page) {
                    co_return err_res(503, page.error().code, page.error().message);
                }
                if (!page->has_value()) {
                    co_return err_res(cell_http::status_for(page->error()),
                                      page->error().code, page->error().message);
                }
                bj::array items;
                for (const auto& injection : (**page).injections) {
                    items.push_back(cell_http::director_injection_json(injection));
                }
                bj::object payload;
                payload["injections"] = std::move(items);
                payload["truncated"] = (**page).truncated;
                co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                             std::move(payload));
            }
            CellDirectorRecallsRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.limit = limit;
            request.after_seq = after_seq;
            request.reader = cred->principal;
            auto page = co_await impl.cell_offload<Result<director::DirectorRecallPage>>(
                [gateway, request]() { return gateway->list_director_recalls(request); });
            if (!page) {
                co_return err_res(503, page.error().code, page.error().message);
            }
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()),
                                  page->error().code, page->error().message);
            }
            bj::array items;
            for (const auto& recall : (**page).recalls) {
                items.push_back(cell_http::director_recall_json(recall));
            }
            bj::object payload;
            payload["recalls"] = std::move(items);
            payload["truncated"] = (**page).truncated;
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // GET .../sessions/{session}/director/turn|turns (read, bounded keyset)
        if (req.method() == http::verb::get && seg.size() == 9 && seg[5] == "sessions" &&
            seg[7] == "director" && (seg[8] == "turn" || seg[8] == "turns")) {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            if (seg[8] == "turn") {
                CellDirectorTurnReadRequest request;
                request.scope = director_scope;
                request.session = *session;
                request.reader = cred->principal;
                auto turn = co_await impl.cell_offload<Result<director::DirectorTurn>>(
                    [gateway, request]() { return gateway->get_director_turn(request); });
                if (!turn) {
                    co_return err_res(503, turn.error().code, turn.error().message);
                }
                if (!turn->has_value()) {
                    co_return err_res(cell_http::status_for(turn->error()),
                                      turn->error().code, turn->error().message);
                }
                bj::object payload;
                payload["turn"] = cell_http::director_turn_json(**turn);
                co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                             std::move(payload));
            }
            std::uint32_t limit = director::default_director_page_rows;
            if (const auto parsed = cell_http::query_u64_checked(query, "limit");
                parsed.present) {
                if (!parsed.valid || parsed.value == 0 ||
                    parsed.value > director::max_director_page_rows) {
                    co_return err_res(400, "validation_failed", "limit must be 1..256");
                }
                limit = static_cast<std::uint32_t>(parsed.value);
            }
            std::optional<std::uint64_t> after_seq;
            if (const auto parsed = cell_http::query_u64_checked(query, "after_seq");
                parsed.present) {
                if (!parsed.valid || parsed.value == 0) {
                    co_return err_res(400, "validation_failed",
                                      "after_seq must be a positive integer");
                }
                after_seq = parsed.value;
            }
            CellDirectorTurnsRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.limit = limit;
            request.after_seq = after_seq;
            request.reader = cred->principal;
            auto page = co_await impl.cell_offload<Result<director::DirectorTurnPage>>(
                [gateway, request]() { return gateway->list_director_turns(request); });
            if (!page) {
                co_return err_res(503, page.error().code, page.error().message);
            }
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()),
                                  page->error().code, page->error().message);
            }
            bj::array items;
            for (const auto& turn : (**page).turns) {
                items.push_back(cell_http::director_turn_json(turn));
            }
            bj::object payload;
            payload["turns"] = std::move(items);
            payload["truncated"] = (**page).truncated;
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // POST .../sessions/{session}/director/pause|resume|step|rate|inject|recall
        // (admin + world perm_director)
        if (req.method() == http::verb::post && seg.size() == 9 && seg[5] == "sessions" &&
            seg[7] == "director" &&
            (seg[8] == "pause" || seg[8] == "resume" || seg[8] == "step" ||
             seg[8] == "rate" || seg[8] == "inject" || seg[8] == "recall")) {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            const std::string_view op = seg[8];
            if (op == "pause") {
                const auto mode = cell_http::director_pause_mode_field(*body);
                if (!mode) {
                    co_return err_res(400, "validation_failed", mode.error().message);
                }
                CellDirectorPauseRequest request;
                request.scope = director_scope;
                request.session = *session;
                request.mode = *mode;
                request.actor = cred->principal;
                request.command = *command;
                auto outcome = co_await impl.cell_offload<CellDirectorStateOutcome>(
                    [gateway, request = std::move(request)]() mutable {
                        return gateway->pause_director(request);
                    });
                if (!outcome) {
                    co_return err_res(503, outcome.error().code, outcome.error().message);
                }
                if (auto* result = std::get_if<director::DirectorStateResult>(&*outcome)) {
                    bj::object effect = cell_http::director_state_json(result->state);
                    co_return cell_http::timeline_command_response(
                        "paused", result->replayed, *tenant, timeline_world,
                        std::move(effect));
                }
                if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                    co_return err_res(cell_http::status_for(rejected->reason),
                                      rejected->reason.code, rejected->reason.message);
                }
                const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
                co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
            }
            if (op == "resume") {
                CellDirectorResumeRequest request;
                request.scope = director_scope;
                request.session = *session;
                request.actor = cred->principal;
                request.command = *command;
                auto outcome = co_await impl.cell_offload<CellDirectorStateOutcome>(
                    [gateway, request = std::move(request)]() mutable {
                        return gateway->resume_director(request);
                    });
                if (!outcome) {
                    co_return err_res(503, outcome.error().code, outcome.error().message);
                }
                if (auto* result = std::get_if<director::DirectorStateResult>(&*outcome)) {
                    bj::object effect = cell_http::director_state_json(result->state);
                    co_return cell_http::timeline_command_response(
                        "resumed", result->replayed, *tenant, timeline_world,
                        std::move(effect));
                }
                if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                    co_return err_res(cell_http::status_for(rejected->reason),
                                      rejected->reason.code, rejected->reason.message);
                }
                const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
                co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
            }
            if (op == "step") {
                const auto n = cell_http::director_u64_field(*body, "n");
                if (!n) {
                    co_return err_res(400, "validation_failed", n.error().message);
                }
                if (*n > static_cast<std::uint64_t>(
                             std::numeric_limits<std::uint32_t>::max())) {
                    co_return err_res(400, "validation_failed",
                                      "n must be an integer in 1..16");
                }
                CellDirectorStepRequest request;
                request.scope = director_scope;
                request.session = *session;
                request.count = static_cast<std::uint32_t>(*n);
                request.actor = cred->principal;
                request.command = *command;
                auto outcome = co_await impl.cell_offload<CellDirectorStateOutcome>(
                    [gateway, request = std::move(request)]() mutable {
                        return gateway->step_director(request);
                    });
                if (!outcome) {
                    co_return err_res(503, outcome.error().code, outcome.error().message);
                }
                if (auto* result = std::get_if<director::DirectorStateResult>(&*outcome)) {
                    bj::object effect = cell_http::director_state_json(result->state);
                    co_return cell_http::timeline_command_response(
                        "stepped", result->replayed, *tenant, timeline_world,
                        std::move(effect));
                }
                if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                    co_return err_res(cell_http::status_for(rejected->reason),
                                      rejected->reason.code, rejected->reason.message);
                }
                const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
                co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
            }
            if (op == "rate") {
                const auto rate = cell_http::director_rate_q16_field(*body, "rate");
                if (!rate) {
                    co_return err_res(400, "validation_failed", rate.error().message);
                }
                CellDirectorRateRequest request;
                request.scope = director_scope;
                request.session = *session;
                request.rate_q16 = *rate;
                request.actor = cred->principal;
                request.command = *command;
                auto outcome = co_await impl.cell_offload<CellDirectorStateOutcome>(
                    [gateway, request = std::move(request)]() mutable {
                        return gateway->set_director_rate(request);
                    });
                if (!outcome) {
                    co_return err_res(503, outcome.error().code, outcome.error().message);
                }
                if (auto* result = std::get_if<director::DirectorStateResult>(&*outcome)) {
                    bj::object effect = cell_http::director_state_json(result->state);
                    co_return cell_http::timeline_command_response(
                        "rate_set", result->replayed, *tenant, timeline_world,
                        std::move(effect));
                }
                if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                    co_return err_res(cell_http::status_for(rejected->reason),
                                      rejected->reason.code, rejected->reason.message);
                }
                const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
                co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
            }
            if (op == "inject") {
                const auto kind = cell_http::director_kind_field(*body);
                if (!kind) {
                    co_return err_res(400, "validation_failed", kind.error().message);
                }
                const auto text = cell_http::string_field(*body, "text");
                if (!text) {
                    co_return err_res(400, "validation_failed", "text must be a string");
                }
                CellDirectorInjectRequest request;
                request.scope = director_scope;
                request.session = *session;
                request.kind = kind->value_or(director::DirectorInjectionKind::narration);
                request.text = *text;
                request.actor = cred->principal;
                request.command = *command;
                auto outcome = co_await impl.cell_offload<CellDirectorInjectionOutcome>(
                    [gateway, request = std::move(request)]() mutable {
                        return gateway->inject_director(request);
                    });
                if (!outcome) {
                    co_return err_res(503, outcome.error().code, outcome.error().message);
                }
                if (auto* result = std::get_if<director::DirectorInjectionResult>(&*outcome)) {
                    bj::object effect;
                    effect["director"] = cell_http::director_state_json(result->state);
                    effect["injection"] =
                        cell_http::director_injection_json(result->injection);
                    co_return cell_http::timeline_command_response(
                        "injected", result->replayed, *tenant, timeline_world,
                        std::move(effect), result->replayed ? 200 : 201);
                }
                if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                    co_return err_res(cell_http::status_for(rejected->reason),
                                      rejected->reason.code, rejected->reason.message);
                }
                const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
                co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
            }
            // op == "recall"
            const auto target_seq = cell_http::director_u64_field(*body, "target_seq");
            if (!target_seq) {
                co_return err_res(400, "validation_failed", target_seq.error().message);
            }
            std::string reason;
            if (const auto* reason_value = cell_http::field(*body, "reason");
                reason_value != nullptr && !reason_value->is_null()) {
                const auto parsed = cell_http::string_field(*body, "reason");
                if (!parsed) {
                    co_return err_res(400, "validation_failed",
                                      "reason must be a string");
                }
                reason = *parsed;
            }
            CellDirectorRecallRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.target_seq = *target_seq;
            request.reason = std::move(reason);
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellDirectorRecallOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->recall_director(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* result = std::get_if<director::DirectorRecallResult>(&*outcome)) {
                bj::object effect;
                effect["director"] = cell_http::director_state_json(result->state);
                effect["recall"] = cell_http::director_recall_json(result->recall);
                co_return cell_http::timeline_command_response(
                    "recalled", result->replayed, *tenant, timeline_world,
                    std::move(effect), result->replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // POST .../sessions/{session}/director/tick (admin + world perm_director).
        // Appends one immutable turn intent; the store decides the bounded autonomous
        // grant and never advances the timeline's committed_seq.
        if (req.method() == http::verb::post && seg.size() == 9 && seg[5] == "sessions" &&
            seg[7] == "director" && seg[8] == "tick") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            const auto ticks = cell_http::director_ticks_field(*body);
            if (!ticks) {
                co_return err_res(400, "validation_failed", ticks.error().message);
            }
            CellDirectorTickRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.ticks = *ticks;
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellDirectorTurnOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->tick_director(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* result = std::get_if<director::DirectorTurnResult>(&*outcome)) {
                bj::object effect;
                effect["turn"] = cell_http::director_turn_json(result->turn);
                co_return cell_http::timeline_command_response(
                    "ticked", result->replayed, *tenant, timeline_world,
                    std::move(effect), result->replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // ══ F5+++ consumption cursor ═════════════════════════════════════════
        // Same prefix, scopes and world permissions as the director control plane: reads
        // need read scope + perm_read_world, writes admin scope + perm_director.

        // GET .../sessions/{session}/director/cursor (read; canonical default when
        // nothing was acknowledged yet, never materialized by the read)
        if (req.method() == http::verb::get && seg.size() == 9 && seg[5] == "sessions" &&
            seg[7] == "director" && seg[8] == "cursor") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            CellDirectorCursorReadRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.reader = cred->principal;
            auto cursor = co_await impl.cell_offload<Result<director::DirectorCursor>>(
                [gateway, request]() { return gateway->get_director_cursor(request); });
            if (!cursor) {
                co_return err_res(503, cursor.error().code, cursor.error().message);
            }
            if (!cursor->has_value()) {
                co_return err_res(cell_http::status_for(cursor->error()),
                                  cursor->error().code, cursor->error().message);
            }
            bj::object payload;
            payload["cursor"] = cell_http::director_cursor_json(**cursor);
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // GET .../sessions/{session}/director/pending?limit=&after_turn_seq=&after_injection_seq=
        // (read; unconsumed turns and unrecalled injections strictly after the cursor)
        if (req.method() == http::verb::get && seg.size() == 9 && seg[5] == "sessions" &&
            seg[7] == "director" && seg[8] == "pending") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            std::uint32_t limit = director::default_director_page_rows;
            if (const auto parsed = cell_http::query_u64_checked(query, "limit");
                parsed.present) {
                if (!parsed.valid || parsed.value == 0 ||
                    parsed.value > director::max_director_page_rows) {
                    co_return err_res(400, "validation_failed", "limit must be 1..256");
                }
                limit = static_cast<std::uint32_t>(parsed.value);
            }
            std::optional<std::uint64_t> after_turn_seq;
            std::optional<std::uint64_t> after_injection_seq;
            for (const auto& [key, anchor] :
                 std::array<std::pair<const char*, std::optional<std::uint64_t>*>, 2>{{
                     {"after_turn_seq", &after_turn_seq},
                     {"after_injection_seq", &after_injection_seq},
                 }}) {
                if (const auto parsed = cell_http::query_u64_checked(query, key);
                    parsed.present) {
                    if (!parsed.valid || parsed.value == 0) {
                        co_return err_res(400, "validation_failed",
                                          std::string{key} + " must be a positive integer");
                    }
                    *anchor = parsed.value;
                }
            }
            CellDirectorPendingRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.limit = limit;
            request.after_turn_seq = after_turn_seq;
            request.after_injection_seq = after_injection_seq;
            request.reader = cred->principal;
            auto pending = co_await impl.cell_offload<Result<director::DirectorPending>>(
                [gateway, request]() { return gateway->list_director_pending(request); });
            if (!pending) {
                co_return err_res(503, pending.error().code, pending.error().message);
            }
            if (!pending->has_value()) {
                co_return err_res(cell_http::status_for(pending->error()),
                                  pending->error().code, pending->error().message);
            }
            bj::array turns;
            for (const auto& turn : (**pending).turns.turns) {
                turns.push_back(cell_http::director_turn_json(turn));
            }
            bj::array injections;
            for (const auto& injection : (**pending).injections.injections) {
                injections.push_back(cell_http::director_injection_json(injection));
            }
            bj::object payload;
            payload["cursor"] = cell_http::director_cursor_json((**pending).cursor);
            payload["turns"] = std::move(turns);
            payload["turns_truncated"] = (**pending).turns.truncated;
            payload["injections"] = std::move(injections);
            payload["injections_truncated"] = (**pending).injections.truncated;
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // GET .../sessions/{session}/director/autonomy (read scope + perm_read_world;
        // canonical idle revision-0 view without materializing a row when absent).
        if (req.method() == http::verb::get && seg.size() == 9 && seg[5] == "sessions" &&
            seg[7] == "director" && seg[8] == "autonomy") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            CellDirectorAutonomyReadRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.reader = cred->principal;
            auto run = co_await impl.cell_offload<Result<director::DirectorAutonomyRun>>(
                [gateway, request]() { return gateway->get_director_autonomy_run(request); });
            if (!run) {
                co_return err_res(cell_http::status_for(run.error()),
                                  run.error().code, run.error().message);
            }
            if (!(*run)) {
                co_return err_res(cell_http::status_for((*run).error()),
                                  (*run).error().code, (*run).error().message);
            }
            bj::object payload;
            payload["autonomy"] = cell_http::director_autonomy_run_json(**run);
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // POST .../sessions/{session}/director/autonomy/retry (admin + perm_director).
        // Explicit recovery of a parked ('failed') step under optimistic CAS; resets the
        // step to 'none' with a fresh attempt budget without acking the cursor.
        if (req.method() == http::verb::post && seg.size() == 10 && seg[5] == "sessions" &&
            seg[7] == "director" && seg[8] == "autonomy" && seg[9] == "retry") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto expected_revision =
                cell_http::director_u64_field(*body, "expected_revision");
            if (!expected_revision || *expected_revision == 0) {
                co_return err_res(400, "validation_failed",
                                  "expected_revision must be a positive integer");
            }
            CellDirectorAutonomyRetryRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.expected_revision = *expected_revision;
            request.actor = cred->principal;
            auto run = co_await impl.cell_offload<Result<director::DirectorAutonomyRun>>(
                [gateway, request]() { return gateway->retry_director_autonomy_run(request); });
            if (!run) {
                co_return err_res(cell_http::status_for(run.error()),
                                  run.error().code, run.error().message);
            }
            if (!(*run)) {
                co_return err_res(cell_http::status_for((*run).error()),
                                  (*run).error().code, (*run).error().message);
            }
            bj::object payload;
            payload["autonomy"] = cell_http::director_autonomy_run_json(**run);
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        // POST .../sessions/{session}/director/ack (admin + world perm_director).
        // Body names the exact watermarks consumed; absent leaves one untouched and at
        // least one must move forward. Same command + body replays the original effect.
        if (req.method() == http::verb::post && seg.size() == 9 && seg[5] == "sessions" &&
            seg[7] == "director" && seg[8] == "ack") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            const auto turn_seq = cell_http::director_optional_u64_field(*body, "turn_seq");
            if (!turn_seq) {
                co_return err_res(400, "validation_failed", turn_seq.error().message);
            }
            const auto injection_seq =
                cell_http::director_optional_u64_field(*body, "injection_seq");
            if (!injection_seq) {
                co_return err_res(400, "validation_failed", injection_seq.error().message);
            }
            CellDirectorAckRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.turn_seq = *turn_seq;
            request.injection_seq = *injection_seq;
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellDirectorAckOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->ack_director_cursor(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* result = std::get_if<director::AckDirectorResult>(&*outcome)) {
                bj::object effect;
                effect["cursor"] = cell_http::director_cursor_json(result->cursor);
                effect["ack"] = cell_http::director_cursor_ack_json(result->ack);
                co_return cell_http::timeline_command_response(
                    "acked", result->replayed, *tenant, timeline_world, std::move(effect),
                    result->replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // POST .../sessions/{session}/director/injections/{injection_seq}/recall
        // (admin + world perm_director). Binds a recall to one injection so a pending
        // read stops returning it immediately; `.../director/recall` keeps addressing
        // committed timeline positions and is unchanged.
        if (req.method() == http::verb::post && seg.size() == 11 &&
            seg[5] == "sessions" && seg[7] == "director" && seg[8] == "injections" &&
            seg[10] == "recall") {
            if (admin_scope_denied(*cred))
                co_return err_res(403, "insufficient_scope", "scope admin required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            const auto injection_seq = cell_http::director_injection_seq_path(seg[9]);
            if (!injection_seq) {
                co_return err_res(400, "validation_failed", injection_seq.error().message);
            }
            const auto body = body_object(req);
            if (!body) {
                co_return err_res(400, "validation_failed", "body must be a JSON object");
            }
            const auto command = cell_http::require_command(*body);
            if (!command) {
                co_return err_res(400, "validation_failed", command.error().message);
            }
            std::string reason;
            if (const auto* reason_value = cell_http::field(*body, "reason");
                reason_value != nullptr && !reason_value->is_null()) {
                const auto parsed = cell_http::string_field(*body, "reason");
                if (!parsed) {
                    co_return err_res(400, "validation_failed", "reason must be a string");
                }
                reason = *parsed;
            }
            CellDirectorRecallInjectionRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.injection_seq = *injection_seq;
            request.reason = std::move(reason);
            request.actor = cred->principal;
            request.command = *command;
            auto outcome = co_await impl.cell_offload<CellDirectorInjectionRecallOutcome>(
                [gateway, request = std::move(request)]() mutable {
                    return gateway->recall_director_injection(request);
                });
            if (!outcome) {
                co_return err_res(503, outcome.error().code, outcome.error().message);
            }
            if (auto* result =
                    std::get_if<director::DirectorInjectionRecallResult>(&*outcome)) {
                bj::object effect;
                effect["recall"] = cell_http::director_injection_recall_json(result->recall);
                co_return cell_http::timeline_command_response(
                    "recalled", result->replayed, *tenant, timeline_world, std::move(effect),
                    result->replayed ? 200 : 201);
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&*outcome)) {
                co_return err_res(cell_http::status_for(rejected->reason),
                                  rejected->reason.code, rejected->reason.message);
            }
            const auto& unknown = std::get<cell::UnknownCommit>(*outcome);
            co_return cell_http::unknown_response(unknown.key, unknown.observation_error);
        }

        // ══ F5++++ injection -> memory translation evidence read ════════════
        // GET .../sessions/{session}/director/memory-translations?status=&limit=&after_translation=
        // (read scope + world perm_read_world inside the store).
        if (req.method() == http::verb::get && seg.size() == 9 && seg[5] == "sessions" &&
            seg[7] == "director" && seg[8] == "memory-translations") {
            if (!cred->allows(api::kScopeRead))
                co_return err_res(403, "insufficient_scope", "scope read required");
            const auto session = cell_http::timeline_session_path(seg[6]);
            if (!session) {
                co_return err_res(400, "validation_failed", session.error().message);
            }
            CellDirectorMemoryTranslationsRequest request;
            request.scope = director_scope;
            request.session = *session;
            request.reader = cred->principal;
            if (const auto parsed = cell_http::query_u64_checked(query, "limit");
                parsed.present) {
                if (!parsed.valid || parsed.value == 0 ||
                    parsed.value > director::max_director_page_rows) {
                    co_return err_res(400, "validation_failed", "limit must be 1..256");
                }
                request.limit = static_cast<std::uint32_t>(parsed.value);
            }
            if (cell_http::query_text(query, "status")) {
                const auto status = cell_http::director_memory_status_query(query);
                if (!status) {
                    co_return err_res(400, "validation_failed", status.error().message);
                }
                request.status = *status;
            }
            if (const auto after = cell_http::query_text(query, "after_translation")) {
                const auto parsed = cell_http::parse_path_id<
                    director::DirectorMemoryTranslationId>(*after, "after_translation");
                if (!parsed) {
                    co_return err_res(400, "validation_failed", parsed.error().message);
                }
                request.after_translation = *parsed;
            }
            auto page = co_await impl.cell_offload<
                Result<director::DirectorMemoryTranslationPage>>(
                [gateway, request]() {
                    return gateway->list_director_memory_translations(request);
                });
            if (!page) {
                co_return err_res(503, page.error().code, page.error().message);
            }
            if (!page->has_value()) {
                co_return err_res(cell_http::status_for(page->error()),
                                  page->error().code, page->error().message);
            }
            bj::array items;
            for (const auto& translation : (**page).translations) {
                items.push_back(
                    cell_http::director_memory_translation_json(translation));
            }
            bj::object payload;
            payload["translations"] = std::move(items);
            payload["truncated"] = (**page).truncated;
            co_return cell_http::timeline_state_response(*tenant, timeline_world,
                                                         std::move(payload));
        }

        co_return err_res(404, "not_found", "unknown timeline path");
    }

    co_return err_res(404, "not_found", "unknown cell path");
}

namespace {

struct IssuerSnapshotView {
    std::shared_ptr<const std::vector<api::ExternalIssuer>> owned;
    std::span<const api::ExternalIssuer> items;
};

IssuerSnapshotView current_external_issuers(const Server::Impl& impl) {
    if (const auto& ring = impl.cfg().external_issuer_ring; ring != nullptr) {
        auto snapshot = ring->current();
        if (snapshot == nullptr) return IssuerSnapshotView{nullptr, {}};
        const std::span<const api::ExternalIssuer> items(*snapshot);
        return IssuerSnapshotView{std::move(snapshot), items};
    }
    return IssuerSnapshotView{nullptr,
                              std::span<const api::ExternalIssuer>(impl.cfg().external_issuers)};
}

}  // namespace

// POST /v1/auth/external/authorize           —— 生成 PKCE/nonce/state 与授权 URL
// POST /v1/auth/external/authorize/complete  —— 授权码换 token、校验 ID Token 并签发用户令牌
// 两条路由匿名可用（登录前没有凭据），均不入持久身份状态：待完成请求只存在于进程内
// 有界台账（重启丢弃在途登录，用户重新发起即可），授权码/令牌不回显、不落盘。
awaitable<http::response<http::string_body>> handle_external_login(
    Server::Impl& impl, const http::request<http::string_body>& req) {
    const std::string target{req.target()};
    const auto qpos = target.find('?');
    const std::string_view path{target.data(),
                                qpos == std::string::npos ? target.size() : qpos};
    const bool start_route = path == "/v1/auth/external/authorize";
    auto issuers = current_external_issuers(impl);

    if (start_route) {
        std::optional<std::string> wanted_issuer;
        if (!req.body().empty()) {
            auto body = body_object(req);
            if (!body.has_value()) {
                co_return err_res(400, "validation_failed",
                                  "request body must be a JSON object");
            }
            if (const auto it = body->find("issuer"); it != body->end()) {
                if (!it->value().is_string()) {
                    co_return err_res(400, "validation_failed", "issuer must be a string");
                }
                wanted_issuer = std::string{it->value().as_string()};
            }
        }
        std::size_t login_capable = 0;
        const api::ExternalIssuer* chosen = nullptr;
        for (const auto& issuer : issuers.items) {
            if (!issuer.oidc_client.has_value()) continue;
            ++login_capable;
            if (wanted_issuer.has_value() && issuer.issuer == *wanted_issuer) chosen = &issuer;
        }
        if (login_capable == 0) {
            co_return err_res(503, "auth.external_unconfigured",
                              "OIDC authorization-code login is not configured");
        }
        if (wanted_issuer.has_value()) {
            if (chosen == nullptr) {
                co_return err_res(
                    400, "external_oidc.issuer_unknown",
                    "requested issuer has no OIDC login client configured");
            }
        } else if (login_capable > 1) {
            co_return err_res(
                400, "validation_failed",
                "issuer is required when multiple OIDC login issuers are configured");
        } else {
            for (const auto& issuer : issuers.items) {
                if (issuer.oidc_client.has_value()) {
                    chosen = &issuer;
                    break;
                }
            }
        }
        const auto now_ms = impl.owner->api_epoch_ms();
        auto started = impl.external_logins_.begin(*chosen, now_ms);
        if (!started.has_value()) {
            const auto& code = started.error().code;
            unsigned status = 500;
            if (code == "external_oidc.state_capacity") {
                status = 429;
            } else if (code == "external_oidc.client_unconfigured" ||
                       code == "external_oidc.endpoints_unavailable" ||
                       code == "external_oidc.jwks_unavailable") {
                status = 503;
            }
            co_return err_res(status, code, started.error().message);
        }
        impl.external_login_started_.fetch_add(1, std::memory_order_relaxed);
        bj::object out;
        out["issuer"] = started->issuer;
        out["authorization_url"] = started->authorization_url;
        out["state"] = started->state;
        out["expires_at_ms"] = started->expires_at_ms;
        co_return json_res(200, std::move(out));
    }

    const auto rejected = [&impl](const unsigned status, const std::string& code,
                                  const std::string& message) {
        impl.external_login_rejected_.fetch_add(1, std::memory_order_relaxed);
        return err_res(status, code, message);
    };
    if (issuers.items.empty()) {
        co_return rejected(503, "auth.external_unconfigured",
                           "external identity exchange is not configured");
    }
    auto body = body_object(req);
    if (!body.has_value()) {
        co_return rejected(400, "validation_failed", "request body must be a JSON object");
    }
    const auto code_it = body->find("code");
    const auto state_it = body->find("state");
    if (code_it == body->end() || !code_it->value().is_string() ||
        state_it == body->end() || !state_it->value().is_string()) {
        co_return rejected(400, "validation_failed", "code and state are required strings");
    }
    std::uint64_t ttl_ms = 0;
    if (!parse_token_ttl(*body, impl.cfg().api_token_ttl_ms, ttl_ms)) {
        co_return rejected(400, "validation_failed", "ttl_ms is invalid");
    }
    const auto now_ms = impl.owner->api_epoch_ms();
    auto pending = impl.external_logins_.consume(
        std::string_view{state_it->value().as_string()}, now_ms);
    if (!pending.has_value()) {
        co_return rejected(401, pending.error().code, pending.error().message);
    }
    const api::ExternalIssuer* config = nullptr;
    for (const auto& issuer : issuers.items) {
        if (issuer.issuer == pending->issuer && issuer.oidc_client.has_value()) {
            config = &issuer;
            break;
        }
    }
    if (config == nullptr) {
        co_return rejected(401, "external_oidc.state_invalid",
                           "pending OIDC login issuer is no longer configured");
    }
    api::ExternalLoginHttpOptions post_options;
    if (const auto& ring = impl.cfg().external_issuer_ring; ring != nullptr) {
        const auto ring_options = ring->options();
        post_options.timeout = ring_options.oidc_http_timeout;
        post_options.ca_file = ring_options.oidc_ca_file;
    }
    const api::ExternalIssuer issuer_copy = *config;
    const api::ExternalLoginPending pending_copy = *pending;
    const std::string code{code_it->value().as_string()};
    auto completed = co_await impl.oidc_offload<api::VerifiedOidcIdToken>(
        [issuer_copy, pending_copy, code, now_ms, post_options]() {
            return api::complete_oidc_authorization(issuer_copy, pending_copy, code, now_ms,
                                                    post_options);
        });
    if (!completed.has_value()) {
        const auto& code_error = completed.error().code;
        if (const auto& ring = impl.cfg().external_issuer_ring; ring != nullptr &&
            (code_error == "external_oidc.key_unknown" ||
             code_error == "external_oidc.signature_invalid")) {
            // Rotated IdP keys look like unknown-key/bad-signature: nudge a refresh.
            ring->request_refresh();
        }
        unsigned status = 401;
        if (code_error == "external_oidc.code_invalid") {
            status = 400;
        } else if (code_error == "external_oidc.token_request_failed" ||
                   code_error == "external_oidc.token_response_invalid" ||
                   code_error == "external_oidc.id_token_malformed") {
            status = 502;
        } else if (code_error == "external_oidc.unavailable" ||
                   code_error == "external_oidc.busy" ||
                   code_error == "external_oidc.jwks_unavailable" ||
                   code_error == "external_oidc.endpoints_unavailable" ||
                   code_error == "external_oidc.client_unconfigured") {
            status = 503;
        } else if (code_error == "external_issuer.client_auth_method_invalid") {
            status = 500;
        }
        co_return rejected(status, code_error, completed.error().message);
    }
    const auto bound = impl.external_identities().resolve(completed->issuer, completed->subject);
    if (!bound.has_value()) {
        co_return rejected(403, "auth.external_identity_unmapped",
                           "external identity is not bound to a principal");
    }
    const auto* principal = impl.identity().snapshot()->principal(*bound);
    if (principal == nullptr) {
        co_return rejected(409, "auth.external_identity_pending",
                           "bound principal is not provisioned yet");
    }
    if (principal->kind != domain::PrincipalKind::User) {
        co_return rejected(403, "auth.external_identity_invalid",
                           "bound principal is not a user");
    }
    const auto token = "tok-" + UlidFactory{}.next().str();
    api::Credential credential;
    credential.principal = *bound;
    credential.kind = api::TokenKind::User;
    credential.scopes = api::kScopeAll;
    credential.created_at_ms = now_ms;
    credential.expires_at_ms = token_expiry_ms(now_ms, ttl_ms);
    const api::CredentialRecord record{api::Auth::digest_of(token), credential};
    auto minted = mint_credential(impl, record.digest, credential);
    if (!minted.has_value()) {
        if (minted.error().code == "auth.credential_capacity") {
            co_return rejected(429, "auth.credential_capacity",
                               "credential store capacity reached");
        }
        co_return rejected(500, "auth.credential_persist_failed",
                           "credential store write failed");
    }
    impl.external_login_ok_.fetch_add(1, std::memory_order_relaxed);
    bj::object out = credential_json(record, now_ms);
    out["token"] = token;
    out["issuer"] = completed->issuer;
    out["subject"] = completed->subject;
    co_return json_res(200, std::move(out));
}

awaitable<http::response<http::string_body>> handle_impl_inner(Server::Impl& impl,
                                                              const http::request<http::string_body>& req) {
    const std::string target{req.target()};
    // P18 ① trace_id：入口贯穿（X-Request-ID 透传，缺省生成；P19 追踪面接续消费）
    std::string trace_id{req["X-Request-ID"]};
    if (trace_id.empty()) trace_id = "tr-" + UlidFactory{}.next().str();
    // P29 实验命名空间须显式 opt-in（stable 端点不受影响）
    const auto stage = contract::stage_of(target);
    if (stage == contract::Stage::Experimental &&
        !contract::opt_in(std::string_view{req["X-OLY-Experimental"]})) {
        auto res = err_res(412, "experimental_opt_in_required",
                           "experimental namespace requires opt-in");
        res.set(contract::kStageHeader, contract::header_value(contract::Stage::Experimental));
        co_return res;
    }
    // 按令牌限流（M2 开放 API）：在路由之前统一裁决。未知/缺失 bearer 不受限——
    // 没有凭据就没有"按令牌"可言；伪造 token 的滥用由 401 与审计面承接。
    const auto bearer = api::bearer_of(req[http::field::authorization]);
    const uint64_t fp = bearer.has_value() ? api::token_fingerprint(*bearer) : 0;
    std::optional<api::Credential> gate_cred;
    if (bearer.has_value()) gate_cred = active_auth_credential(impl, *bearer);
    std::string decision = "anonymous";
    if (gate_cred.has_value()) {
        const auto verdict = impl.rate_limiter().admit(fp, impl.owner->api_now_us());
        if (verdict.code == api::RateVerdict::Code::Limited) decision = "rate_limited";
        else if (verdict.code == api::RateVerdict::Code::TableFull) decision = "table_full";
        else decision = "admit";
        if (verdict.limited()) {
            auto res = err_res(429, "rate_limited", "token rate limit exceeded; retry later");
            res.set(http::field::retry_after, std::to_string(verdict.retry_after_ms));
            audit_request(impl, req, gate_cred, fp, decision, 429);
            co_return res;
        }
    } else if (bearer.has_value()) {
        decision = "unknown_token";
    }

    // 统一异常边界：handle_route 里 bj::value_to<T> 对类型不匹配的 JSON 值会抛
    // boost::system::system_error（如 {"principal_id":123}）。不捕获则异常穿到
    // co_spawn(detached) 协程外 → std::terminate 整个进程。畸形请求只能得到 500，
    // 绝不能让一次坏输入打垮服务（DoS 面）。bad_alloc 等也兜底成 500，不静默。
    http::response<http::string_body> res;
    try {
        const auto qpos = target.find('?');
        const std::string_view path{target.data(), qpos == std::string::npos ? target.size() : qpos};
        if (req.method() == http::verb::post &&
            (path == "/v1/auth/external/authorize" ||
             path == "/v1/auth/external/authorize/complete")) {
            res = co_await handle_external_login(impl, req);
        } else if (impl.cfg().cell.enabled() &&
                   (path == "/v1/cell" || path.starts_with("/v1/cell/"))) {
            res = co_await handle_cell(impl, req);
        } else if (impl.cfg().durable_message_receipts && req.method() == http::verb::get) {
            const auto parts = split_path(path);
            if (parts.size() == 4 && parts[0] == "v1" && parts[1] == "sessions" &&
                parts[3] == "messages") {
                const std::string_view query = qpos == std::string::npos ? std::string_view{}
                                                                        : std::string_view{target}.substr(qpos + 1);
                res = co_await strict_history(impl, req, parts[2], query);
            } else {
                res = handle_route(impl, req);
            }
        } else {
            res = handle_route(impl, req);
        }
    } catch (const std::exception& e) {
        OLY_LOG_WARN(api, "api handler exception target={} what={}", target, e.what());
        res = err_res(500, "internal_error", "request failed");
    } catch (...) {
        OLY_LOG_WARN(api, "api handler unknown exception target={}", target);
        res = err_res(500, "internal_error", "request failed");
    }
    res.set(contract::kStageHeader, contract::header_value(stage));
    audit_request(impl, req, gate_cred, fp, decision, res.result_int());
    co_return res;
}

// Request-counting boundary: every request that reaches HTTP routing is counted once,
// and every produced response is counted by its status class (1xx..5xx). Early exits
// (experimental opt-in gate, rate limit) flow through the inner handler and are counted
// exactly like routed requests; no per-path or per-entity labels are emitted.
awaitable<http::response<http::string_body>> handle_impl(Server::Impl& impl,
                                                        const http::request<http::string_body>& req) {
    const auto started = std::chrono::steady_clock::now();
    if (impl.http_requests != nullptr) impl.http_requests->increment();
    auto res = co_await handle_impl_inner(impl, req);
    impl.count_http_response(res.result_int());
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    impl.observe_http_duration(
        elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : std::uint64_t{0});
    co_return res;
}

// ── WS 协议（10 §5）─────────────────────────────────────────────────

awaitable<void> subscribe_strict(Server::Impl& impl, const std::shared_ptr<WsConn>& conn,
                                 const SessionId sid, const std::string& stream, const uint64_t since) {
    const auto fan_key = Server::Impl::stream_key(sid.bytes());
    const auto detach = [&] {
        {
            const std::scoped_lock lock(conn->mu);
            std::erase_if(conn->subs, [&](const std::shared_ptr<Sub>& sub) {
                if (sub->sid != sid.bytes()) return false;
                sub->attached.store(false, std::memory_order_release);
                return true;
            });
        }
        impl.fan_detach(fan_key, conn);
    };
    const auto error = [&](const char* code) {
        detach();
        conn->enqueue_replay(bj::serialize(bj::object{{"op", "error"}, {"code", code}, {"stream", stream}}));
    };
    detach();
    const auto proof = impl.strict_read_view(sid);
    if (!proof || proof->next == 0) {
        if (auto* host = impl.host(); host != nullptr && impl.strict_evicted(sid)) {
            (void)host->activate_async(sid);
            error("activating");
        } else {
            error("unavailable");
        }
        co_return;
    }
    if (since >= proof->next) {
        error("invalid_cursor");
        co_return;
    }
    auto from = since + 1;
    auto next = proof->next;
    std::size_t budget = kReplayLimit;
    const auto sub = std::make_shared<Sub>();
    sub->sid = sid.bytes();
    // Register the weak fanout target first; there is no live Sub until the cutover below.
    impl.fan_attach(fan_key, conn);
    for (;;) {
        if (next > from) {
            if (next - from > budget) {
                error("gap_too_large");
                co_return;
            }
            const auto count = static_cast<std::size_t>(next - from);
            auto replay = co_await impl.strict_read<std::vector<events::EventEnvelope>>(
                [reader = proof->reader, from, count] { return reader->read_range(from, count); });
            if (!replay || replay->size() != count || replay->front().seq != from ||
                replay->back().seq != next - 1) {
                error("unavailable");
                co_return;
            }
            for (const auto& e : *replay) {
                if (!stream_visible(e)) continue;
                if (!conn->enqueue_replay(bj::serialize(event_to_json(e, std::string_view{stream}.substr(8))))) {
                    detach();
                    co_return;
                }
                if (conn->out.size() >= conn->cap_) {
                    co_await net::post(conn->ws.get_executor(), use_awaitable);
                    if (!conn->alive) { detach(); co_return; }
                }
            }
            from = next;
            budget -= count;
        }
        net::steady_timer drain_wait(conn->ws.get_executor());
        for (std::size_t guard = 0;
             conn->alive && conn->out.size() >= conn->cap_ && guard < 500; ++guard) {
            drain_wait.expires_after(std::chrono::milliseconds(1));
            boost::system::error_code ec;
            (void)co_await drain_wait.async_wait(net::redirect_error(use_awaitable, ec));
        }
        if (!conn->alive || conn->out.size() >= conn->cap_) {
            if (conn->alive) conn->drop_slow();
            detach();
            co_return;
        }
        // Recheck the confirmed cursor and install next_seq under the commit boundary lock.
        // A racing commit either caused another bounded catch-up, or sees this live subscription.
        bool installed = false;
        {
            const std::scoped_lock lock(impl.cmd_mu_);
            const auto it = impl.strict_sessions_.find(sid);
            if (it == impl.strict_sessions_.end() || it->second.reader != proof->reader || !it->second.next) {
                next = 0;
            } else {
                next = *it->second.next;
                if (next == from) {
                    const std::scoped_lock conn_lock(conn->mu);
                    sub->next_seq.store(from, std::memory_order_release);
                    conn->subs.push_back(sub);
                    installed = true;
                }
            }
        }
        if (installed) {
            // Enqueue directly on the connection executor before any posted live frames can run.
            conn->enqueue_replay(bj::serialize(bj::object{{"op", "sync"}, {"stream", stream},
                                                        {"from_seq", since + 1}, {"to_seq", from - 1}}));
            co_return;
        }
        if (next < from) {
            error("unavailable");
            co_return;
        }
    }
}

awaitable<void> run_ws(std::shared_ptr<WsConn> conn, Server::Impl& impl) {
    for (;;) {
        boost::system::error_code ec;
        co_await conn->ws.async_read(conn->buf, net::redirect_error(use_awaitable, ec));
        if (ec) {
            OLY_LOG_DEBUG(api, "api ws close ec={}", ec.message());
            break;
        }

        bj::value v;
        const auto raw = beast::buffers_to_string(conn->buf.data());
        try {
            v = bj::parse(raw);
        } catch (const std::exception& e) {
            OLY_LOG_WARN(api, "api ws parse_fail what={}", e.what());
            conn->buf.clear();
            continue;
        }
        conn->buf.clear();
        if (!v.is_object()) continue;
        auto msg = v.as_object();
        if (!msg.contains("op") || !msg["op"].is_string()) continue;
        const auto op = bj::value_to<std::string>(msg["op"]);
        try {

        if (op == "ping") {
            conn->post_text(bj::serialize(bj::value{bj::object{{"op", "pong"}}}));
        } else if (op == "subscribe" && msg.contains("streams")) {
            const auto& streams = msg["streams"].as_array();
            for (const auto& s : streams) {
                const auto str = bj::value_to<std::string>(s);
                if (!str.starts_with("session:")) continue;
                const auto sid = SessionId::from_string(str.substr(8));
                if (!sid.has_value()) continue;
                if (!impl.allowed(*sid, conn->allowed_principal)) {
                    OLY_LOG_WARN(api, "api ws subscribe_deny sid={} principal={}", sid->str(),
                                 conn->allowed_principal.str());
                    continue;   // 订阅即鉴权（10 §5）
                }
                uint64_t since = 0;
                if (msg.contains("since")) {
                    const auto& since_map = msg["since"].as_object();
                    if (const auto it = since_map.find(str); it != since_map.end()) {
                        since = bj::value_to<uint64_t>(it->value());
                    }
                }
                if (impl.cfg().durable_message_receipts) {
                    if (session_permission(impl, *sid, domain::Action::ReadSession,
                                           conn->allowed_principal).allow) {
                        co_await subscribe_strict(impl, conn, *sid, str, since);
                    }
                    continue;
                }
                // 重放补齐 → sync → 实时（10 §5 续传规则）
                const auto replay = impl.replay(*sid, since + 1, kReplayLimit);
                uint64_t last = since;
                if (replay) {
                    // F1：分帧重放——出站队列触及实时水位即让出 io 线程（写泵同线程
                    // 完成排空）；重放帧走独立上限 kReplayCap，深史不再自断连。
                    for (const auto& e : replay.value()) {
                        if (stream_visible(e)) {   // E2.2：与 publish 同一策略 + 同一 JSON 形态
                            if (!conn->enqueue_replay(
                                    bj::serialize(bj::value{event_to_json(e, str.substr(8))}))) {
                                break;   // 真慢消费者（积压 > kReplayCap）：已断开
                            }
                            if (conn->out.size() >= conn->cap_) {
                                co_await net::post(conn->ws.get_executor(), use_awaitable);
                                if (!conn->alive) break;
                            }
                        }
                        last = e.seq;
                    }
                    if (!conn->alive) continue;   // 已断开：不登记订阅
                    // 重放收尾：出站回落到实时水位以下再转实时——否则补完深史后的
                    // 第一个实时帧仍会按 256 水位被误判慢消费者（F1 半修会踩的坑）
                    boost::system::error_code tec;
                    net::steady_timer drain_wait(conn->ws.get_executor());
                    for (std::size_t guard = 0;
                         conn->alive && conn->out.size() >= conn->cap_ && guard < 500; ++guard) {
                        drain_wait.expires_after(std::chrono::milliseconds(1));
                        (void)co_await drain_wait.async_wait(net::redirect_error(use_awaitable, tec));
                    }
                } else {
                    bj::object errf{{"op", "error"}, {"code", "gap_too_large"}, {"stream", str}};
                    conn->post_text(bj::serialize(bj::value{std::move(errf)}));
                }
                bj::object sync{{"op", "sync"},
                                {"stream", str},
                                {"from_seq", since + 1},
                                {"to_seq", last}};
                conn->post_text(bj::serialize(bj::value{std::move(sync)}));
                {
                    const std::scoped_lock lk(conn->mu);
                    // 同一连接对同一会话重复 subscribe 必须更新游标而非追加：
                    // 否则 subs 随重复订阅线性增长，publish/signal 每帧遍历放大。
                    auto it = std::find_if(conn->subs.begin(), conn->subs.end(),
                                           [&](const auto& s) { return s->sid == sid->bytes(); });
                    if (it == conn->subs.end()) {
                        auto sub = std::make_shared<Sub>();
                        sub->sid = sid->bytes();
                        sub->next_seq.store(last + 1, std::memory_order_release);
                        conn->subs.push_back(std::move(sub));
                    } else {
                        (*it)->next_seq.store(last + 1,
                                              std::memory_order_release);   // 续订：以本次 sync 的 to_seq 为准
                    }
                }
                impl.fan_attach(Server::Impl::stream_key(sid->bytes()), conn);   // E3.5
            }
        } else if (op == "subscribe_cell") {
            OLY_LOG_DEBUG(api, "api ws subscribe_cell begin");
            if (!conn->credential || !conn->credential->allows(api::kScopeRead)) {
                bj::object errf;
                errf["op"] = "error";
                errf["code"] = "insufficient_scope";
                conn->post_text(bj::serialize(bj::value{std::move(errf)}));
                continue;
            }
            const std::string tenant_text =
                msg.contains("tenant") && msg["tenant"].is_string()
                    ? bj::value_to<std::string>(msg["tenant"]) : std::string{};
            const std::string stream_text =
                msg.contains("stream") && msg["stream"].is_string()
                    ? bj::value_to<std::string>(msg["stream"]) : std::string{};
            cell::StreamKey stream_key{};
            if (!parse_cell_stream_name("cell:" + tenant_text + ":" + stream_text, stream_key)) {
                bj::object errf;
                errf["op"] = "error";
                errf["code"] = "bad_stream";
                conn->post_text(bj::serialize(bj::value{std::move(errf)}));
                continue;
            }
            uint64_t since = 0;
            if (msg.contains("since")) {
                const auto& since_value = msg["since"];
                if (since_value.is_uint64()) since = since_value.as_uint64();
                else if (since_value.is_int64() && since_value.as_int64() >= 0)
                    since = static_cast<uint64_t>(since_value.as_int64());
                else {
                    bj::object errf;
                    errf["op"] = "error";
                    errf["code"] = "bad_cursor";
                    errf["stream"] = cell_stream_name(stream_key);
                    conn->post_text(bj::serialize(bj::value{std::move(errf)}));
                    continue;
                }
            }
            const auto configured_tenant = cell::TenantId::from_string(impl.cfg().cell.tenant);
            if (!impl.cfg().cell.enabled() || !configured_tenant ||
                *configured_tenant != stream_key.tenant) {
                conn->post_text(bj::serialize(bj::object{
                    {"op", "error"}, {"code", "cell_unavailable"},
                    {"stream", cell_stream_name(stream_key)}}));
                continue;
            }
            if (since > static_cast<uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                conn->post_text(bj::serialize(bj::object{
                    {"op", "error"}, {"code", "bad_cursor"},
                    {"stream", cell_stream_name(stream_key)}}));
                continue;
            }
            auto sub = std::make_shared<CellSub>();
            sub->stream = stream_key;
            sub->next_seq.store(since + 1, std::memory_order_release);
            sub->draining = true;
            {
                const std::scoped_lock lk(conn->mu);
                std::erase_if(conn->cell_subs, [&](const auto& previous) {
                    if (previous->stream != stream_key) return false;
                    previous->attached.store(false, std::memory_order_release);
                    return true;
                });
                conn->cell_subs.push_back(sub);
            }
            // Attach before the first history snapshot. Appends during replay mark pending
            // and are read after sync, so no commit can fall between snapshot and live fan.
            impl.cell_fan_attach(stream_key, conn);
            co_await impl.drain_cell(conn, sub, true);
        } else if (op == "unsubscribe" && msg.contains("streams")) {
            {
                const std::scoped_lock lk(conn->mu);
                for (const auto& s : msg["streams"].as_array()) {
                    const auto str = bj::value_to<std::string>(s);
                    if (!str.starts_with("session:")) continue;
                    const auto sid = SessionId::from_string(str.substr(8));
                    if (!sid.has_value()) continue;
                    std::erase_if(conn->subs,
                                      [&](const std::shared_ptr<Sub>& sub) {
                                          if (sub->sid != sid->bytes()) return false;
                                          sub->attached.store(false, std::memory_order_release);
                                          return true;
                                      });
                }
            }
            for (const auto& s : msg["streams"].as_array()) {
                const auto str = bj::value_to<std::string>(s);
                if (!str.starts_with("session:")) continue;
                const auto sid = SessionId::from_string(str.substr(8));
                if (sid.has_value()) impl.fan_detach(Server::Impl::stream_key(sid->bytes()), conn);
            }
            for (const auto& s : msg["streams"].as_array()) {
                const auto str = bj::value_to<std::string>(s);
                cell::StreamKey key{};
                if (!parse_cell_stream_name(str, key)) continue;
                {
                    const std::scoped_lock lk(conn->mu);
                    std::erase_if(conn->cell_subs, [&](const std::shared_ptr<CellSub>& sub) {
                        if (sub->stream != key) return false;
                        sub->attached.store(false, std::memory_order_release);
                        return true;
                    });
                }
                impl.cell_fan_detach(key, conn);
            }
        } else if (op == "subscribe_scene") {
            // F2+ 场景消息实时订阅：与 subscribe_cell 同一套请求/响应约定（scope 门槛 →
            // 键校验 → 游标校验 → 授权补发 → sync → 实时）。
            OLY_LOG_DEBUG(api, "api ws subscribe_scene begin");
            const auto scene_error = [&](const char* code, const char* stream) {
                bj::object errf{{"op", "error"}, {"code", code}};
                if (stream != nullptr) errf["stream"] = stream;
                conn->post_text(bj::serialize(bj::value{std::move(errf)}));
            };
            if (!conn->credential || !conn->credential->allows(api::kScopeRead)) {
                scene_error("insufficient_scope", nullptr);
                continue;
            }
            const auto scene_key = scene_key_fields(msg);
            if (!scene_key) {
                scene_error("bad_stream", nullptr);
                continue;
            }
            const auto stream_name = scene_stream_name(*scene_key);
            std::uint64_t since_seq = 0;
            if (msg.contains("since_seq")) {
                const auto& since_value = msg["since_seq"];
                if (since_value.is_uint64()) since_seq = since_value.as_uint64();
                else if (since_value.is_int64() && since_value.as_int64() >= 0)
                    since_seq = static_cast<std::uint64_t>(since_value.as_int64());
                else {
                    scene_error("bad_cursor", stream_name.c_str());
                    continue;
                }
            }
            const auto configured_tenant = cell::TenantId::from_string(impl.cfg().cell.tenant);
            if (!impl.cfg().cell.enabled() || !configured_tenant ||
                *configured_tenant != scene_key->tenant) {
                scene_error("cell_unavailable", stream_name.c_str());
                continue;
            }
            if (!scene::valid_scene_since_seq(since_seq)) {
                scene_error("bad_cursor", stream_name.c_str());
                continue;
            }
            std::shared_ptr<SceneSub> scene_sub;
            bool limit_reached = false;
            {
                const std::scoped_lock lk(conn->mu);
                // Re-subscribing the same scene replaces the previous subscription; other
                // scenes on this connection are untouched (per-scene, like subscribe_cell).
                std::erase_if(conn->scene_subs, [&](const auto& previous) {
                    if (previous->key != *scene_key) return false;
                    previous->attached.store(false, std::memory_order_release);
                    return true;
                });
                if (conn->scene_subs.size() >= scene::max_scene_subscriptions_per_connection) {
                    limit_reached = true;
                } else {
                    scene_sub = std::make_shared<SceneSub>(*scene_key, since_seq);
                    scene_sub->draining = true;
                    conn->scene_subs.push_back(scene_sub);
                }
            }
            if (limit_reached) {
                scene_error("scene.subscription_limit", stream_name.c_str());
                continue;
            }
            // Attach before the first authorized snapshot. Commits during the catch-up mark
            // pending and are read after sync, so no message can fall between the two.
            impl.scene_fan_attach(*scene_key, conn);
            net::co_spawn(conn->ws.get_executor(), impl.drain_scene(conn, scene_sub),
                          net::detached);
        } else if (op == "unsubscribe_scene") {
            const auto scene_key = scene_key_fields(msg);
            if (!scene_key) continue;
            {
                const std::scoped_lock lk(conn->mu);
                std::erase_if(conn->scene_subs, [&](const auto& sub) {
                    if (sub->key != *scene_key) return false;
                    sub->attached.store(false, std::memory_order_release);
                    return true;
                });
            }
            impl.scene_fan_detach(*scene_key, conn);
        } else if (op == "signal" && msg.contains("stream")) {
            // 瞬态信令（01 §4.1）：零持久化、不占 seq、不重放
            bj::object f{{"op", "signal"},
                         {"stream", bj::value_to<std::string>(msg["stream"])},
                         {"type", msg.contains("type") ? bj::value_to<std::string>(msg["type"])
                                                       : std::string{"typing"}}};
            if (msg.contains("payload")) f["payload"] = msg["payload"];
            auto frame = std::make_shared<const std::string>(
                bj::serialize(bj::value{std::move(f)}));
            // E3.5：瞬态信令同样按 stream 索引投递（仅该流订阅者，O(订阅者)）
            const auto stream_str = bj::value_to<std::string>(msg["stream"]);
            if (!stream_str.starts_with("session:")) continue;
            const auto sig_sid = SessionId::from_string(stream_str.substr(8));
            if (!sig_sid.has_value()) continue;
            for (auto& other : impl.fan_targets(Server::Impl::stream_key(sig_sid->bytes()))) {
                if (other.get() == conn.get()) continue;
                bool hit = false;
                {
                    const std::scoped_lock lk(other->mu);
                    for (const auto& sub : other->subs) {
                        if (sub->sid == sig_sid->bytes()) {
                            hit = true;
                            break;
                        }
                    }
                }
                if (hit) other->post_shared_frame(frame);
            }
        }
        } catch (...) {
            // 坏帧：协议错误不杀连接；回显一个 error 帧，客户端可定位而不是静默等待。
            try {
                conn->post_text(bj::serialize(
                    bj::object{{"op", "error"}, {"code", "bad_frame"}}));
            } catch (...) {
                // 序列化/投递失败只影响诊断帧，连接仍可继续。
            }
            continue;
        }
    }

    impl.fan_detach_all(conn);   // E3.5：从所有流的扇出索引摘除
    impl.cell_fan_detach_all(conn);
    // F2+：连接关闭即释放全部场景订阅——在途 drain 协程在下一个 await 点看到 attached=false
    // 自行退出，不再为已关闭的连接读页或入队帧。
    {
        const std::scoped_lock lock(conn->mu);
        for (const auto& sub : conn->scene_subs) {
            sub->attached.store(false, std::memory_order_release);
        }
        conn->scene_subs.clear();
    }
    impl.scene_fan_detach_all(conn);
}
awaitable<void> run_conn(Server::Impl& impl, tcp::socket sock) {
    beast::flat_buffer buf;
    for (;;) {
        boost::system::error_code ec;
        http::request<http::string_body> req;
        co_await http::async_read(sock, buf, req, net::redirect_error(use_awaitable, ec));
        if (ec) co_return;

        const bool is_ws_upgrade =
            beast::iequals(std::string{req[http::field::upgrade]}, "websocket");
        if (is_ws_upgrade) {
            // /v1/stream（10 §5）
            auto conn = std::make_shared<WsConn>(std::move(sock), impl.cfg().ws_outbound_capacity);
            // 订阅 ACL 的 principal 在 accept 前由 Authorization 头给出：
            boost::system::error_code wec;
            co_await conn->ws.async_accept(req, net::redirect_error(use_awaitable, wec));
            if (wec) co_return;
            if (const auto c = auth_credential(impl, req); c.has_value()) {
                conn->allowed_principal = c->principal;
                conn->credential = *c;
            }
            co_await run_ws(std::move(conn), impl);
            co_return;
        }

        const auto t0 = std::chrono::steady_clock::now();
        auto res = co_await handle_impl(impl, req);
        {
            const auto us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count());
            OLY_LOG_DEBUG(api, "api req method={} target={} status={} us={}",
                          std::string{req.method_string()}, std::string{req.target()},
                          res.result_int(), us);
        }
        co_await http::async_write(sock, res, net::redirect_error(use_awaitable, ec));
        if (ec) co_return;
    }
}

awaitable<void> listener(Server::Impl& impl) {
    for (;;) {
        // E3.3 连接分片（asio server2 范式）：目标 io 的 socket 直入 async_accept——
        // 一次成型，无句柄迁移；Beast 约束（ws 执行器 = socket 执行器，握手前定）
        // 天然满足：连接分片键 = 连接序号，此后不迁移
        boost::system::error_code ec;
        auto& target = *impl.io_pool[impl.next_conn++ % impl.io_pool.size()];
        tcp::socket peer(target);
        co_await impl.acceptor->async_accept(peer, net::redirect_error(use_awaitable, ec));
        if (ec) break;
        net::co_spawn(target, run_conn(impl, std::move(peer)), net::detached);
    }
}

}   // namespace

// ── Server 装配 ─────────────────────────────────────────────────────

Result<uint64_t> Server::publish_envelope(const config::Envelope& env) {
    // 校验先于换手：坏包络必须保持原状并报错，不能钳制到"能接受"（那是让运营
    // 以为改成功了）。校验判据只有"自相矛盾"，见 config::validate_envelope。
    if (auto v = config::validate_envelope(env); !v) return unexpected(v.error());
    // CAS：并发下发时后写者基于最新快照递增，代数不会回退、内容与代数不撕裂。
    for (;;) {
        auto old = envelope_.load(std::memory_order_acquire);
        auto next = std::make_shared<const EnvelopeState>(
            EnvelopeState{old->revision + 1, env});
        if (envelope_.compare_exchange_weak(old, next, std::memory_order_release,
                                            std::memory_order_acquire)) {
            return next->revision;
        }
    }
}

Result<void> Server::apply_runtime_patch(const config::RuntimePatch& patch) {
    auto r = apply_config_patch(patch, {});
    if (!r) return unexpected(r.error());
    return {};
}

Result<void> Server::apply_gateway_caps(const GatewayCapsPatch& patch) {
    auto r = apply_config_patch({}, patch);
    if (!r) return unexpected(r.error());
    return {};
}

Result<std::shared_ptr<const Server::ConfigState>> Server::apply_config_patch(
    const config::RuntimePatch& runtime, const GatewayCapsPatch& patch) {
    const std::scoped_lock lock(config_write_mu_);
    const auto current = config_snapshot();
    if (runtime.empty() && patch.empty()) return current;
    auto next_runtime = config::apply_runtime(current->runtime, runtime);
    if (!next_runtime) return unexpected(next_runtime.error());
    // 仅构建候选；所有字段合法之前不换快照、不动缓存、不广播、不递增 revision。
    auto next = std::make_shared<gateway::CompiledConfig>(*current->gateway);
    if (patch.max_inflight) {
        if (*patch.max_inflight == 0 || *patch.max_inflight > (1u << 20))
            return unexpected(err("config:bad-runtime", "max_inflight out of range"));
        next->max_inflight = *patch.max_inflight;
    }
    if (patch.max_switch) {
        if (*patch.max_switch > 64)
            return unexpected(err("config:bad-runtime", "max_switch out of range"));
        next->max_switch = *patch.max_switch;
    }
    if (patch.lane_depth) next->lane_depth = *patch.lane_depth;
    for (std::size_t i = 0; i < patch.lanes.size(); ++i)
        if (patch.lanes[i]) next->lane_depth[i] = *patch.lanes[i];
    for (const auto depth : next->lane_depth) {
        if (depth == 0 || depth > (1u << 20))
            return unexpected(err("config:bad-runtime", "lane depth out of range"));
    }
    if (patch.breaker_window) {
        if (*patch.breaker_window == 0 || *patch.breaker_window > 4096)
            return unexpected(err("config:bad-runtime", "breaker window out of range"));
        next->breaker.window = *patch.breaker_window;
    }
    if (patch.breaker_fail_ratio) {
        const auto ratio = *patch.breaker_fail_ratio;
        if (!(ratio >= 0.0 && ratio <= 1.0))
            return unexpected(err("config:bad-runtime", "breaker fail_ratio out of range"));
        next->breaker.fail_ratio = ratio;
    }
    if (patch.breaker_cooldown_ms) {
        if (*patch.breaker_cooldown_ms > 600'000)
            return unexpected(err("config:bad-runtime", "breaker cooldown out of range"));
        next->breaker.cooldown_ms = *patch.breaker_cooldown_ms;
    }
    next->source = gateway_source(*next);
    auto published = std::make_shared<const ConfigState>(
        ConfigState{current->revision + 1, *next_runtime, std::move(next)});
    config_state_.store(published, std::memory_order_release);
    // 本进程发布完成。缓存与网关各有自己的应用边界，不能宣称跨域原子生效。
    if (!runtime.empty())
        tool_host_.cache().configure(published->runtime.tool_cache_capacity,
                                     published->runtime.tool_cache_ttl_ms);
    if (!patch.empty() && gateway_sink_) gateway_sink_(published->gateway);
    return published;
}

namespace {
namespace fs = std::filesystem;

Result<fs::file_status> storage_status(const fs::path& path) {
    std::error_code ec;
    const auto st = fs::symlink_status(path, ec);
    if ((ec && !(st.type() == fs::file_type::not_found &&
                 ec == std::errc::no_such_file_or_directory)) || !fs::status_known(st)) {
        return unexpected(err("api:session-storage", "cannot stat " + path.string() + ": " + ec.message()));
    }
    return st;
}

events::StreamRef identity_stream_ref() {
    events::StreamRef ref{events::StreamKind::Identity, {}};
    constexpr std::string_view tag = "oly.identity.v1";
    for (std::size_t i = 0; i < tag.size(); ++i) {
        ref.id[i] = std::byte{static_cast<unsigned char>(tag[i])};
    }
    return ref;
}

// Segment 0 keeps the historical base name; rollover segments are
// session.wal.NNNNNN with a non-zero six-digit ordinal. The manifest names the
// active segment so a deleted tail is detectable.
bool shared_journal_manifest_name(const std::string_view name) {
    return name == "session.wal.manifest";
}

bool shared_journal_segment_name(const std::string_view name) {
    constexpr std::string_view base = "session.wal";
    if (name == base) return true;
    if (name.size() != base.size() + 7 || !name.starts_with(base) ||
        name[base.size()] != '.') {
        return false;
    }
    uint32_t value = 0;
    for (std::size_t i = base.size() + 1; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
        value = value * 10 + static_cast<uint32_t>(name[i] - '0');
    }
    return value != 0;
}

// Return whether the WAL already exists. Inspect without opening or creating any storage.
Result<bool> verify_session_storage(const ServerConfig& cfg) {
    if (cfg.shared_session_journal) {
        if (!cfg.durable_message_receipts) {
            return unexpected(err("api:shared-session-config", "shared session journal requires durable message receipts"));
        }
        boost::system::error_code ec;
        if (const auto bind = net::ip::make_address(cfg.bind, ec); ec || !bind.is_loopback()) {
            return unexpected(err("api:shared-session-config", "shared session journal requires a loopback bind"));
        }
        if (!cfg.tier_dir.empty() || cfg.replica_listen || !cfg.replica_peer_node.empty() ||
            cfg.handoff_listen || !cfg.handoff_peer_node.empty()) {
            return unexpected(err("api:shared-session-config", "shared session journal is incompatible with tier, replica and handoff"));
        }
    }
    if (cfg.grouped_session_segments) {
        if (cfg.shared_session_journal) {
            return unexpected(err("api:grouped-session-config",
                                  "grouped session segments are incompatible with the shared session journal"));
        }
        // Phase 1 keeps the grouped profile narrow: no durable receipts, tier,
        // replica, handoff or archive. Enabling any of them needs its own
        // acceptance matrix rather than a silent half-working combination.
        if (cfg.durable_message_receipts || !cfg.tier_dir.empty() || cfg.replica_listen ||
            !cfg.replica_peer_node.empty() || cfg.handoff_listen ||
            !cfg.handoff_peer_node.empty() || !cfg.shared_journal_archive_root.empty()) {
            return unexpected(err("api:grouped-session-config",
                                  "grouped session segments require durable receipts/tier/replica/handoff/archive disabled"));
        }
    }

    const auto root = storage_status(cfg.store_root);
    if (!root) return unexpected(root.error());
    if (cfg.store_root.empty() || (fs::exists(*root) && !fs::is_directory(*root))) {
        return unexpected(err("api:session-storage", "shared session store root must be a directory"));
    }

    std::error_code ec;
    if (cfg.grouped_session_segments) {
        const auto sessions_root = cfg.store_root / "sessions";
        const auto sessions_status = storage_status(sessions_root);
        if (!sessions_status) return unexpected(sessions_status.error());
        bool has_wal = false;
        std::unordered_set<std::uint32_t> shards;
        if (fs::exists(*sessions_status)) {
            if (!fs::is_directory(*sessions_status)) {
                return unexpected(err("api:session-storage",
                                      "grouped session root must be a directory: " +
                                          sessions_root.string()));
            }
            constexpr std::string_view prefix = "shard-";
            const fs::directory_iterator end;
            for (fs::directory_iterator it(sessions_root, ec); !ec && it != end; it.increment(ec)) {
                const auto& path = it->path();
                const auto name = path.filename().string();
                const auto st = storage_status(path);
                if (!st) return unexpected(st.error());
                if (!fs::is_directory(*st) || !name.starts_with(prefix) ||
                    name.size() == prefix.size()) {
                    return unexpected(err("api:session-storage",
                                          "unexpected entry in grouped session root: " +
                                              path.string()));
                }
                std::uint32_t index = 0;
                for (std::size_t i = prefix.size(); i < name.size(); ++i) {
                    if (name[i] < '0' || name[i] > '9') {
                        return unexpected(err("api:session-storage",
                                              "bad grouped session shard name: " + path.string()));
                    }
                    index = index * 10 + static_cast<std::uint32_t>(name[i] - '0');
                }
                if (index >= cfg.session_loops) {
                    return unexpected(err("api:session-topology",
                                          "grouped session shard index exceeds session_loops"));
                }
                if (!shards.insert(index).second) {
                    return unexpected(err("api:session-topology",
                                          "duplicate grouped session shard directory"));
                }
                for (fs::directory_iterator meta(path, ec); !ec && meta != end; meta.increment(ec)) {
                    const auto meta_name = meta->path().filename().string();
                    const auto type = storage_status(meta->path());
                    if (!type) return unexpected(type.error());
                    if (!shared_journal_segment_name(meta_name) &&
                        !shared_journal_manifest_name(meta_name)) {
                        return unexpected(err("api:session-storage",
                                              "unexpected entry in grouped session shard: " +
                                                  meta->path().string()));
                    }
                    if (!fs::is_regular_file(*type)) {
                        return unexpected(err("api:session-storage",
                                              "grouped session journal must be a regular file"));
                    }
                    if (fs::hard_link_count(meta->path(), ec) != 1 || ec) {
                        return unexpected(err("api:session-storage",
                                              meta_name + " must have exactly one link"));
                    }
                    has_wal = true;
                }
                if (ec) break;
            }
            if (ec) {
                return unexpected(err("api:session-storage",
                                      "cannot list grouped session root: " + ec.message()));
            }
            if (!shards.empty() && shards.size() != cfg.session_loops) {
                return unexpected(err("api:session-topology",
                                      "grouped session shard count does not match session_loops"));
            }
            for (std::uint32_t i = 0; i < cfg.session_loops; ++i) {
                if (!shards.empty() && !shards.contains(i)) {
                    return unexpected(err("api:session-topology",
                                          "grouped session shard directories are not contiguous"));
                }
            }
        }
        // The only other entry allowed beside sessions/ is the process stream.
        if (fs::exists(*root)) {
            const fs::directory_iterator end;
            for (fs::directory_iterator it(cfg.store_root, ec); !ec && it != end; it.increment(ec)) {
                const auto& path = it->path();
                const auto name = path.filename().string();
                if (name == "sessions") continue;
                if (name != "process") {
                    return unexpected(err("api:session-storage",
                                          "legacy or unexpected entry in grouped session storage: " +
                                              path.string()));
                }
                const auto st = storage_status(path);
                if (!st) return unexpected(st.error());
                if (!fs::is_directory(*st)) {
                    return unexpected(err("api:session-storage", "process entry must be a directory"));
                }
                for (fs::directory_iterator meta(path, ec); !ec && meta != end; meta.increment(ec)) {
                    const auto meta_name = meta->path().filename().string();
                    const auto type = storage_status(meta->path());
                    if (!type) return unexpected(type.error());
                    if (!fs::is_regular_file(*type) || meta_name.size() != 16 ||
                        !meta_name.starts_with("seg-") || !meta_name.ends_with(".log") ||
                        meta_name.find_first_not_of("0123456789", 4) != 12) {
                        return unexpected(err("api:session-storage",
                                              "unexpected process entry: " + meta->path().string()));
                    }
                }
            }
            if (ec) {
                return unexpected(err("api:session-storage",
                                      "cannot list grouped session storage: " + ec.message()));
            }
        }
        const auto snapshots = storage_status(cfg.snapshot_root);
        if (!snapshots) return unexpected(snapshots.error());
        if (fs::exists(*snapshots)) {
            if (!fs::is_directory(*snapshots)) {
                return unexpected(err("api:session-storage", "snapshot root must be a directory"));
            }
            if (!has_wal && (!fs::is_empty(cfg.snapshot_root, ec) || ec)) {
                return unexpected(err("api:session-storage",
                                      "new grouped session storage requires an empty snapshot root"));
            }
        }
        return has_wal;
    }

    if (!cfg.shared_session_journal) {
        // Segment mode keeps arbitrary per-session directories in store_root. Only a
        // shared journal file is a conflict; do not validate the rest of the tree here.
        bool found = false;
        if (fs::exists(*root)) {
            const fs::directory_iterator end;
            for (fs::directory_iterator it(cfg.store_root, ec); !ec && it != end; it.increment(ec)) {
                const auto name = it->path().filename().string();
                if (shared_journal_segment_name(name) || shared_journal_manifest_name(name)) {
                    found = true;
                    break;
                }
            }
            if (ec) return unexpected(err("api:session-storage", "cannot list store root: " + ec.message()));
        }
        if (found) {
            return unexpected(err("api:shared-session-journal-present", "shared session journal exists; enable the shared session journal to reopen it"));
        }
        return false;
    }

    const auto unknown = [](const fs::path& path) {
        return unexpected(err("api:session-storage", "legacy or unexpected entry in shared session storage: " + path.string()));
    };
    bool has_wal = false;
    if (fs::exists(*root)) {
        const fs::directory_iterator end;
        for (fs::directory_iterator it(cfg.store_root, ec); !ec && it != end; it.increment(ec)) {
            const auto& path = it->path();
            const auto name = path.filename().string();
            if (shared_journal_segment_name(name) || shared_journal_manifest_name(name)) {
                const auto st = storage_status(path);
                if (!st) return unexpected(st.error());
                if (!fs::is_regular_file(*st)) return unknown(path);
                if (fs::hard_link_count(path, ec) != 1 || ec) {
                    return unexpected(err("api:session-storage", name + " must have exactly one link"));
                }
                has_wal = true;
                continue;
            }
            if (name != "process") return unknown(path);
            // The process stream is the only non-session metadata inside store_root.
            const auto st = storage_status(path);
            if (!st) return unexpected(st.error());
            if (!fs::is_directory(*st)) return unknown(path);
            for (fs::directory_iterator meta(path, ec); !ec && meta != end; meta.increment(ec)) {
                const auto meta_name = meta->path().filename().string();
                const auto type = storage_status(meta->path());
                if (!type) return unexpected(type.error());
                if (!fs::is_regular_file(*type) || meta_name.size() != 16 ||
                    !meta_name.starts_with("seg-") || !meta_name.ends_with(".log") ||
                    meta_name.find_first_not_of("0123456789", 4) != 12) {
                    return unknown(meta->path());
                }
            }
            if (ec) break;
        }
        if (ec) return unexpected(err("api:session-storage", "cannot list store root: " + ec.message()));
    }

    // Snapshots and the derived memory dump must not share (or overwrite) the WAL directory.
    const auto absolute_root = fs::absolute(cfg.store_root, ec);
    if (ec) return unexpected(err("api:session-storage", "cannot resolve store root: " + ec.message()));
    const auto normalized_root = fs::weakly_canonical(absolute_root, ec);
    if (ec) return unexpected(err("api:session-storage", "cannot resolve store root: " + ec.message()));
    const auto mem_dump = cfg.memory_dump_path.empty()
                              ? cfg.store_root.parent_path() / "memory" / "mem.bin"
                              : cfg.memory_dump_path;
    for (const auto& path : {cfg.snapshot_root, mem_dump}) {
        const auto absolute = fs::absolute(path, ec);
        if (ec) return unexpected(err("api:session-storage", "cannot resolve auxiliary store: " + ec.message()));
        const auto normalized = fs::weakly_canonical(absolute, ec);
        if (ec) return unexpected(err("api:session-storage", "cannot resolve auxiliary store: " + ec.message()));
        const auto [root_end, path_end] = std::mismatch(normalized_root.begin(), normalized_root.end(),
                                                       normalized.begin(), normalized.end());
        if (root_end == normalized_root.end() || path_end == normalized.end()) {
            return unexpected(err("api:session-storage", "session journal and auxiliary storage paths must be disjoint"));
        }
    }
    const auto snapshots = storage_status(cfg.snapshot_root);
    if (!snapshots) return unexpected(snapshots.error());
    if (fs::exists(*snapshots)) {
        if (!fs::is_directory(*snapshots)) {
            return unexpected(err("api:session-storage", "snapshot root must be a directory"));
        }
        if (!has_wal && (!fs::is_empty(cfg.snapshot_root, ec) || ec)) {
            return unexpected(err("api:session-storage", "new shared session journal requires an empty snapshot root"));
        }
    }
    return has_wal;
}
}   // namespace

namespace {

void install_server_metrics(Server& server, Server::Impl& impl) {
    auto& registry = server.metrics();
    const auto reject = [](const char* const name, const Error& error) {
        OLY_LOG_WARN(api, "metrics registration failed name={} code={}", name, error.code);
    };
    if (auto r = registry.add_counter("oly_http_requests_total",
                                      "HTTP requests that reached request dispatch");
        r) {
        impl.http_requests = *r;
    } else {
        reject("oly_http_requests_total", r.error());
    }
    const std::array<std::string_view, 1> class_label{"class"};
    auto response_family = registry.add_labeled_counter(
        "oly_http_responses_total", "HTTP responses by status class", class_label, 8);
    if (response_family) {
        impl.http_responses = *response_family;
        for (unsigned bucket = 1; bucket <= 5; ++bucket) {
            const std::string label = std::to_string(bucket) + "xx";
            const std::array<std::string_view, 1> value{label};
            impl.http_response_class[bucket] = impl.http_responses.bind(value);
        }
    } else {
        reject("oly_http_responses_total", response_family.error());
    }

    if (auto r = registry.add_histogram("oly_http_request_duration_seconds",
                                        "HTTP request handling duration in seconds",
                                        obs::kDefaultLatencyBucketsMicros);
        r) {
        impl.http_request_duration = *r;
    } else {
        reject("oly_http_request_duration_seconds", r.error());
    }

    const auto gauge = [&](const char* const name, const char* const help,
                           std::function<std::uint64_t()> observe) {
        if (auto r = registry.add_observed_gauge(name, help, std::move(observe)); !r) {
            reject(name, r.error());
        }
    };
    const auto counter = [&](const char* const name, const char* const help,
                             std::function<std::uint64_t()> observe) {
        if (auto r = registry.add_observed_counter(name, help, std::move(observe)); !r) {
            reject(name, r.error());
        }
    };

    // Lifecycle, write lease and published configuration revisions.
    gauge("oly_server_live", "1 when the HTTP server lifecycle is live",
          [&server] { return server.live() ? 1u : 0u; });
    gauge("oly_server_ready", "1 when local lifecycle and write lease allow writes",
          [&server] { return server.ready() ? 1u : 0u; });
    gauge("oly_server_write_blocked", "1 when replica fencing/lease blocks writes",
          [&server] { return server.replica_writes_blocked() ? 1u : 0u; });
    gauge("oly_replica_lease_remaining_ms", "Remaining replica write lease in milliseconds",
          [&server] { return server.replica_lease_remaining_ms(); });
    gauge("oly_replica_quorum_need", "Votes required for write lease quorum (0 when disabled)",
          [&server] { return static_cast<std::uint64_t>(server.replica_quorum_need()); });
    gauge("oly_replica_ship_enabled", "1 when this node ships durable prefixes to a peer",
          [&server] { return server.replica_ship_enabled() ? 1u : 0u; });
    gauge("oly_config_revision", "Published API/gateway configuration revision",
          [&server] { return server.config_revision(); });
    gauge("oly_envelope_revision", "Published platform envelope revision",
          [&server] { return server.envelope_revision(); });
    gauge("oly_envelope_applied_revision", "Fully applied platform envelope revision",
          [&server] { return server.envelope_applied_revision(); });

    // HTTP rate limiting and audit ring.
    counter("oly_rate_admitted_total", "Token-bucket admissions",
            [&server] { return server.rate_limiter().admitted(); });
    counter("oly_rate_limited_total", "Requests rejected by token rate limit",
            [&server] { return server.rate_limiter().limited(); });
    counter("oly_rate_table_full_total", "Token-bucket slot table exhaustions",
            [&server] { return server.rate_limiter().table_full(); });
    counter("oly_audit_recorded_total", "Requests recorded in the bounded API audit ring",
            [&server] { return server.api_audit().recorded(); });

    // Durable receipt window (P1-4).
    gauge("oly_receipt_committed", "Replayable durable receipts currently retained",
          [&server] { return server.receipt_stats().committed; });
    gauge("oly_receipt_pending", "Accepted durable receipts not yet committed",
          [&server] { return server.receipt_stats().pending; });
    gauge("oly_receipt_tombstones", "Expired receipt tombstones currently retained",
          [&server] { return server.receipt_stats().tombstones; });
    counter("oly_receipt_evicted_total", "Durable receipts evicted from the replay window",
            [&server] { return server.receipt_stats().evicted; });
    counter("oly_receipt_tombstones_dropped_total",
            "Receipt tombstones dropped after capacity eviction",
            [&server] { return server.receipt_stats().tombstones_dropped; });
    counter("oly_receipt_expired_hits_total", "Expired receipt replays rejected",
            [&server] { return server.receipt_stats().expired_hits; });

    // API credential lifecycle (durable table: SHA-256 digests only).
    gauge("oly_api_credentials", "API credentials retained in the auth table",
          [&server] { return static_cast<std::uint64_t>(server.credential_stats().total); });
    gauge("oly_api_credentials_active", "API credentials currently active",
          [&server] { return static_cast<std::uint64_t>(server.credential_stats().active); });
    gauge("oly_api_credentials_expired", "API credentials retained but expired",
          [&server] { return static_cast<std::uint64_t>(server.credential_stats().expired); });
    gauge("oly_api_credentials_revoked", "API credentials revoked",
          [&server] { return static_cast<std::uint64_t>(server.credential_stats().revoked); });
    // External identity federation (bindings and assertion exchange outcomes).
    gauge("oly_api_external_identities", "External identity bindings registered",
          [&server] { return static_cast<std::uint64_t>(server.external_identity_count()); });
    counter("oly_auth_external_exchange_succeeded_total",
            "External assertions exchanged for user tokens",
            [&server] { return server.exchange_succeeded(); });
    counter("oly_auth_external_exchange_rejected_total",
            "External assertion exchanges rejected",
            [&server] { return server.exchange_rejected(); });
    counter("oly_auth_external_issuer_reloads_total",
            "Trusted issuer configuration hot reloads applied",
            [&server] { return server.external_issuer_reload_generation(); });
    counter("oly_auth_external_issuer_reload_failures_total",
            "Trusted issuer hot reload attempts rejected (previous snapshot kept)",
            [&server] { return server.external_issuer_reload_failures(); });
    counter("oly_auth_external_oidc_refreshes_total",
            "Remote OIDC discovery/JWKS refreshes applied",
            [&server] { return server.external_oidc_refresh_successes(); });
    counter("oly_auth_external_oidc_refresh_failures_total",
            "Remote OIDC discovery/JWKS refresh attempts failed (previous keys kept)",
            [&server] { return server.external_oidc_refresh_failures(); });
    counter("oly_auth_external_login_started_total",
            "OIDC authorization-code login requests started",
            [&server] { return server.external_login_started(); });
    counter("oly_auth_external_login_succeeded_total",
            "OIDC authorization-code logins completed and user tokens issued",
            [&server] { return server.external_login_succeeded(); });
    counter("oly_auth_external_login_rejected_total",
            "OIDC authorization-code login completions rejected",
            [&server] { return server.external_login_rejected(); });

    // Archive tier progress (0 when disabled).
    gauge("oly_tier_enabled", "1 when the archive tier is assembled",
          [&server] { return server.tier_enabled() ? 1u : 0u; });
    gauge("oly_tier_rows", "Rows mirrored by the archive tier", [&server] {
        return static_cast<std::uint64_t>(server.tier_rows());
    });
}

}  // namespace

Result<std::unique_ptr<Server>> Server::create(const ServerConfig cfg) {
    // 资源硬上限必须在库边界生效，不能只靠 CLI/env：session_loops 直接决定
    // Shard 数（每个 Shard 一个 io_context、定时器与拍泵协程）。历史事故里
    // 一个误传的 1e6 分片数会瞬间创建百万定时器句柄，足以拖垮整台机器。
    constexpr std::size_t kMaxSessionLoops = 256;
    constexpr std::size_t kMaxApiIoThreads = 256;
    constexpr std::size_t kMaxResidentPerShard = 1'000'000;
    if (cfg.session_loops == 0 || cfg.session_loops > kMaxSessionLoops) {
        return unexpected(err("api:invalid-config",
                              "session_loops must be in [1,256] (got " +
                                  std::to_string(cfg.session_loops) + ")"));
    }
    if (cfg.api_io_threads == 0 || cfg.api_io_threads > kMaxApiIoThreads) {
        return unexpected(err("api:invalid-config",
                              "api_io_threads must be in [1,256] (got " +
                                  std::to_string(cfg.api_io_threads) + ")"));
    }
    if (cfg.cell.io_threads > 64) {
        return unexpected(err("api:invalid-config", "cell.io_threads must be in [0,64]"));
    }
    if (cfg.max_resident_sessions == 0 || cfg.max_resident_sessions > kMaxResidentPerShard) {
        return unexpected(err("api:invalid-config",
                              "max_resident_sessions must be in [1,1000000] per shard"));
    }
    constexpr std::size_t kMaxReceiptEntries = 100'000'000;
    if (cfg.max_receipt_entries == 0 || cfg.max_receipt_entries > kMaxReceiptEntries) {
        return unexpected(err("api:invalid-config",
                              "max_receipt_entries must be in [1,100000000]"));
    }
    if (cfg.max_receipts_per_session == 0 ||
        cfg.max_receipts_per_session > session::kDurableReceiptsPerSession) {
        return unexpected(err("api:invalid-config",
                              "max_receipts_per_session must be in [1," +
                                  std::to_string(session::kDurableReceiptsPerSession) + "]"));
    }
    // 7 天是"重试窗口"的实际上界；再长只会让墓碑与索引白占内存。
    constexpr std::uint64_t kMaxReceiptTtlMs = 7ull * 24 * 3600 * 1000;
    if (cfg.receipt_ttl_ms > kMaxReceiptTtlMs) {
        return unexpected(err("api:invalid-config",
                              "receipt_ttl_ms must be <= " + std::to_string(kMaxReceiptTtlMs)));
    }
    if (cfg.max_tombstones > kMaxReceiptEntries) {
        return unexpected(err("api:invalid-config",
                              "max_tombstones must be <= " + std::to_string(kMaxReceiptEntries)));
    }
    if (cfg.api_credential_capacity == 0 ||
        cfg.api_credential_capacity > api::kMaxCredentialRecords) {
        return unexpected(err("api:invalid-config",
                              "api_credential_capacity must be in [1," +
                                  std::to_string(api::kMaxCredentialRecords) + "]"));
    }
    if (cfg.api_token_ttl_ms > kMaxApiTokenTtlMs) {
        return unexpected(err("api:invalid-config",
                              "api_token_ttl_ms must be <= " +
                                  std::to_string(kMaxApiTokenTtlMs)));
    }
    if (cfg.tick_period_ms == 0) {
        return unexpected(err("api:invalid-config", "tick_period_ms must be >= 1"));
    }
    // 段模式每驻留会话持有一个 stdio 流（SegmentStore 的 FILE*）。MSVC 的
    // 默认上限是 512 个流，进程级可调到 8192；这里先抬高，再拒绝会把
    // loops × cap 推过安全水位的配置。共享日志形态不受此限（单文件）。
    const bool segment_mode =
        !cfg.shared_session_journal && !cfg.grouped_session_segments &&
        !cfg.durable_message_receipts;
#ifdef _WIN32
    (void)_setmaxstdio(8192);
#endif
    if (segment_mode) {
        constexpr std::size_t kMaxOpenSessionStreams = 6144;   // 8192 留出进程/日志余量
        if (cfg.session_loops > kMaxOpenSessionStreams / cfg.max_resident_sessions) {
            return unexpected(err("api:invalid-config",
                                  "session_loops * max_resident_sessions must be <= 6144 "
                                  "in segment mode (stdio stream bound)"));
        }
    }
    const auto storage = verify_session_storage(cfg);
    if (!storage) return unexpected(storage.error());
    const bool existing_storage = *storage;
    std::unique_ptr<Server> s(new Server());
    s->cfg_ = cfg;
    // 包络初值 = 启动期注入值（OLY_ENVELOPE_FILE 或默认）；此后只经运维面变更。
    // 已应用代数 = 0（初值不需要"应用"：各分片装配时用的就是它）。
    s->envelope_.store(std::make_shared<const Server::EnvelopeState>(
                           Server::EnvelopeState{0, cfg.envelope}),
                       std::memory_order_release);
    s->envelope_applied_revision_.store(0, std::memory_order_release);
    // C1：配额册外部持有，Server 只借用（不拥有）。时钟锚放在装配点，
    // 使 quota_now_ms() 与会话拍域（自启动 0 起算）同一基准。
    s->quota_ = cfg.quota_ledger;
    s->boot_ms_ = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    auto pool = exec::LoopPool::create(cfg.session_loops);
    if (!pool) return unexpected(pool.error());
    s->session_pool_ = std::make_unique<exec::LoopPool>(std::move(pool.value()));
    auto ipool = exec::LoopPool::create(1);
    if (!ipool) return unexpected(ipool.error());
    s->identity_pool_ = std::make_unique<exec::LoopPool>(std::move(ipool.value()));
    // 同 store 固定在同一车道，确认和容量分别在收口后归还。
    exec::WriterPool::Options wopt;
    wopt.lane.capacity = cfg.writer_capacity;
    wopt.lane.coalesce_ms = cfg.effective_writer_coalesce_ms();
    wopt.lane.group_max = cfg.writer_group_max;
    if (cfg.durable_message_receipts && cfg.receipt_ready_dispatch) {
        wopt.lane.credit_owners = s->session_pool_->size();
    }
    s->writer_lane_ = std::make_unique<exec::WriterPool>(wopt);

    // P1-7: non-shared modes persist identity as one node-level segment stream.
    // It is opened before the identity shard hook so every accepted mutation has a
    // durable target; replay is deferred to start() so CLI seeds exist first.
    if (!cfg.shared_session_journal) {
        const auto dir = cfg.identity_dir.empty()
                             ? cfg.store_root.parent_path() / "identity"
                             : cfg.identity_dir;
        auto store = logdb::SegmentStore::open(dir, identity_stream_ref(), 0);
        if (!store) return unexpected(store.error());
        s->identity_store_ = std::make_shared<logdb::SegmentStore>(std::move(store.value()));
    }

    // D0：分片直接持有 Server 的权威注册表——"两份表"从结构上消失。
    // 成员声明序：registry_ 在 identity_ 之前，析构逆序保证引用有效。
    identity::Shard::Deps id_deps{s->identity_pool_->at(0), 4096, &s->registry_};
    id_deps.on_identity_applied = [s = s.get()](const identity::Mutation& m) {
        return s->persist_identity_event(identity::encode_mutation(m));
    };
    auto shard = identity::Shard::create(std::move(id_deps));
    if (!shard) return unexpected(shard.error());
    s->identity_ = std::move(shard.value());
    s->auth_ = std::make_unique<Auth>();
    // Durable credential snapshot: fail closed on corrupt/unreadable files instead
    // of dropping revocations; a missing file starts empty and is pre-created so an
    // unwritable store is discovered at startup rather than on the first mint.
    if (!cfg.credentials_file.empty()) {
        auto loaded = api::load_credential_file(cfg.credentials_file);
        if (!loaded.has_value()) return unexpected(loaded.error());
        std::error_code exists_ec;
        const bool exists = std::filesystem::exists(cfg.credentials_file, exists_ec);
        if (exists_ec) {
            return unexpected(err("api.credentials_unreadable",
                                  "credential store cannot be inspected"));
        }
        if (!exists) {
            auto created = api::save_credential_file(cfg.credentials_file, {});
            if (!created.has_value()) return unexpected(created.error());
        }
        s->auth_->replace_records(*loaded);
    }
    // External identity bindings: trusted issuer config is validated at the library
    // boundary; a corrupt or unwritable binding snapshot fails closed at startup.
    {
        const auto effective_issuers = cfg.external_issuer_ring != nullptr
                                           ? cfg.external_issuer_ring->current()
                                           : nullptr;
        const auto checked = effective_issuers != nullptr
                                 ? api::validate_external_issuers(*effective_issuers)
                                 : api::validate_external_issuers(cfg.external_issuers);
        if (!checked.has_value()) return unexpected(checked.error());
        s->external_identities_ = std::make_unique<api::ExternalIdentityDirectory>();
        s->external_replay_ = std::make_unique<api::ExternalReplayCache>();
        if (!cfg.external_identities_file.empty()) {
            auto loaded = api::load_external_identity_file(cfg.external_identities_file);
            if (!loaded.has_value()) return unexpected(loaded.error());
            std::error_code exists_ec;
            const bool exists = std::filesystem::exists(cfg.external_identities_file, exists_ec);
            if (exists_ec) {
                return unexpected(err("external_identity.unreadable",
                                      "identity store cannot be inspected"));
            }
            if (!exists) {
                auto created = api::save_external_identity_file(
                    cfg.external_identities_file, {});
                if (!created.has_value()) return unexpected(created.error());
            }
            auto replaced =
                s->external_identities_->replace_entries(std::move(*loaded));
            if (!replaced.has_value()) return unexpected(replaced.error());
        }
    }
    // 运行期与网关在同一不可变快照中初始化，revision 从 0 开始。
    {
        auto gw_cfg = std::make_shared<gateway::CompiledConfig>();
        gw_cfg->max_inflight = cfg.gw_max_inflight;
        gw_cfg->max_switch = cfg.gw_max_switch;
        gw_cfg->lane_depth = cfg.gw_lane_depth;
        gw_cfg->breaker.window = cfg.gw_breaker_window;
        gw_cfg->breaker.fail_ratio = cfg.gw_breaker_fail_ratio;
        gw_cfg->breaker.cooldown_ms = cfg.gw_breaker_cooldown_ms;
        gw_cfg->source = gateway_source(*gw_cfg);
        s->config_state_.store(std::make_shared<const ConfigState>(
            ConfigState{0, cfg.runtime, std::move(gw_cfg)}), std::memory_order_release);
    }
    s->rate_limiter_ = std::make_unique<RateLimiter>(cfg.api_rate);
    s->api_audit_ = std::make_unique<ApiAudit>(cfg.api_audit_capacity);
    s->visits_ = std::make_unique<visit::VisitRegistry>(cfg.visit_capacity);
    s->platform_owner_ = cfg.platform_owner;
    // 工具面默认装配（P15/P17）：内置确定性工具注册 + 向 ToolHost 声明。
    // 三者（registry/executor/host）必须在生产装配，否则模型拿到的声明集为空，
    // 工具能力在部署形态下等于不存在。现在至少 text.echo / world.clock / tool.list
    // 可用——更重要的是把"清单 → 声明 → 闸 → 执行 → 事实回填"这条链在装配期接通。
    for (auto& decl : tool::register_builtin_tools(s->tool_registry_)) {
        s->tool_host_.declare(std::move(decl));
    }
    // 技能目录（P17）：部署清单 → StaticProvider（无发现动作 → 快照恒完整）。
    // 挂到 ToolHost 后目录门生效：快照不完整时工具面整体退避（宁缺毋假）。
    // 清单为空也走同一条路——"没配技能"是合法状态，不是目录损坏。
    {
        auto provider = std::make_shared<skill::StaticProvider>(cfg.skills);
        s->skill_catalog_.attach(skill::Layer::Builtin, 0, "deployment", std::move(provider));
        (void)s->skill_catalog_.refresh();   // StaticProvider 恒成功 → complete=true
        s->tool_host_.attach_catalog(&s->skill_catalog_);
    }
    // 记忆册容量治理：残窗每消息入册一条新指纹（旧条靠失效链隐藏），册随消息线性
    // 增长。给上界后 publish 会先丢最旧的**失效**条（活跃记忆一条不动）。
    s->memory_.set_capacity(cfg.memory_max_entries);
    // R10 记忆册落盘（启动加速）：有快照就直接采用，不再把整段历史重新折一遍。
    // 失败/缺失/损坏 → 退回重放。此处只 WARN 不报错：它是加速器，
    // 不是启动前提（拿它当硬依赖会让"文件丢了"变成"服务起不来"）。
    const std::filesystem::path mem_dump = cfg.memory_dump_path.empty()
                                                ? cfg.store_root.parent_path() / "memory" / "mem.bin"
                                                : cfg.memory_dump_path;
    s->cfg_.memory_dump_path = mem_dump;
    {
        auto dump = memory::load_memory_dump(mem_dump);
        if (!dump) {
            OLY_LOG_WARN(memory, "mem dump load failed path={} -> full replay",
                         mem_dump.string());
        } else if (dump.value().has_value()) {
            const auto n = dump.value()->items.size();
            s->memory_.adopt(std::move(dump.value()->items));
            OLY_LOG_INFO(memory, "mem dump adopted entries={}", n);
        }
    }
    // 关系路派生索引：写者线程在每次 publish 后从新 View 整册重建，原子换手。
    // 读端（召回）拿 shared_ptr 快照——索引的 proposer 捕获 this，必须活过整次召回。
    s->memory_writer_.set_on_publish(
        [holder = &s->relation_index_](const memory::View& view) {
            auto next = std::make_shared<relation::RelationIndex>();
            next->rebuild(view);
            holder->store(std::shared_ptr<const relation::RelationIndex>(std::move(next)),
                          std::memory_order_release);
        });
    s->impl_ = std::make_unique<Impl>(s.get());
    install_server_metrics(*s, *s->impl_);
    // 进程流基础设施：装配期打开（目录 <store_root>/process，流 id 由目录哈希定）。
    // 失败即 fail-fast——进程级审计事实是必备能力，不静默降级成"没有进程流"。
    auto ps = process::ProcessStream::open(cfg.store_root / "process");
    if (!ps) return unexpected(ps.error());
    s->impl_->process_stream_ =
        std::make_unique<process::ProcessStream>(std::move(ps.value()));
    if (cfg.shared_session_journal) {
        logdb::SharedJournal::Options journal_options;
        journal_options.max_file_bytes = cfg.shared_journal_max_file_bytes;
        journal_options.max_group_bytes = cfg.shared_journal_max_group_bytes;
        journal_options.max_segments = cfg.shared_journal_max_segments;
        journal_options.archive_root = cfg.shared_journal_archive_root;
        journal_options.retain_live_segments = cfg.shared_journal_retain_segments;
        auto journal = logdb::JournalDomain::open(cfg.store_root / "session.wal",
                                                  journal_options);
        if (!journal) return unexpected(journal.error());
        s->shared_session_journal_ = std::move(*journal);
        auto identity = s->shared_session_journal_->bind(identity_stream_ref());
        if (!identity) return unexpected(identity.error());
        s->identity_store_ = std::move(*identity);
        // 恢复 = 最近一次全量检查点 + 其后的逐条 mutation 事件。
        // 事件是持久真相，检查点只做压缩；顺序创建不再每步写一份全表。
        if (auto recovered = s->recover_identity_store(); !recovered) {
            return unexpected(recovered.error());
        }
    } else if (cfg.grouped_session_segments) {
        // P0-4 S3: one verified, exclusive journal per shard. Opening happens before
        // Host assembly, so no owner loop can observe a partially recovered domain.
        logdb::GroupSegmentLog::Options options;
        options.journal.max_file_bytes = cfg.shared_journal_max_file_bytes;
        options.journal.max_group_bytes = cfg.shared_journal_max_group_bytes;
        options.journal.max_segments = cfg.shared_journal_max_segments;
        options.journal.retain_live_segments = cfg.shared_journal_retain_segments;
        options.journal_count = static_cast<std::uint32_t>(cfg.session_loops);
        options.require_existing = existing_storage;
        s->group_session_journals_.reserve(cfg.session_loops);
        for (std::size_t i = 0; i < cfg.session_loops; ++i) {
            const auto shard_dir = cfg.store_root / "sessions" /
                                   ("shard-" + std::to_string(i));
            std::error_code dir_ec;
            std::filesystem::create_directories(shard_dir, dir_ec);
            if (dir_ec) {
                return unexpected(err("api:session-storage",
                                      "cannot create grouped session shard: " + dir_ec.message()));
            }
            options.shard_index = static_cast<std::uint32_t>(i);
            auto journal = logdb::GroupSegmentLog::open(shard_dir / "session.wal", options);
            if (!journal) return unexpected(journal.error());
            s->group_session_journals_.push_back(
                std::shared_ptr<logdb::GroupSegmentLog>(std::move(*journal)));
        }
    }

    // 商业面（M3）：订阅是进程流事实的确定性派生，启动按 seq 逐条重放。
    // 目录非法/事实坏载荷/revision 断档/指纹不符一律 fail-fast——静默跳过
    // 会让"重启后订阅还在不在"变成掷骰子，网关账单也随之失真。
    auto catalog = billing::TierCatalog::create(cfg.billing_tiers);
    if (!catalog) return unexpected(catalog.error());
    billing::Service::Options bopt;
    bopt.capacity = cfg.billing_capacity;
    bopt.headroom_bps = cfg.billing_headroom_bps;
    auto bs = billing::Service::create(std::move(catalog.value()), bopt);
    if (!bs) return unexpected(bs.error());
    s->billing_ = std::move(bs.value());
    {
        // 空进程流首条 seq=0（head_seq 的既有语义），重放必须从 0 起，
        // 否则第一笔订阅被跳过，后续 revision 断档。
        uint64_t since = 0;
        constexpr std::size_t kBatch = 512;
        for (;;) {
            auto evs = s->impl_->process_stream_->replay(since, kBatch);
            if (!evs) return unexpected(evs.error());
            for (const auto& e : evs.value()) {
                if (e.type == billing::kSubscriptionChanged) {
                    auto f = billing::decode_subscription(e.payload_bin);
                    if (!f.has_value()) {
                        return unexpected(err("billing:replay-payload",
                                              "bad subscription fact at seq " +
                                                  std::to_string(e.seq)));
                    }
                    if (auto r = s->billing_->replay_apply(*f); !r) return unexpected(r.error());
                }
                since = e.seq + 1;
            }
            if (evs->size() < kBatch) break;
        }
    }
    // 归档装配（M2 开放·归档层）：目录空 = 关闭；启用即 fail-fast（归档配置写错
    // 不该静默降级成"没有归档"，否则运维以为历史在，事故时才发现没有）。
    // 进程流是唯一"单写者 + 线程安全读面"的流，装配期直接登记；会话流由各分片在
    // 创建/恢复时登记（shard::attach_tier），迁移摘除时注销。
    if (!cfg.tier_dir.empty()) {
        auto sink = tier::FileSink::open(cfg.tier_dir);
        if (!sink) return unexpected(sink.error());
        s->tier_sink_ = std::move(sink.value());
        tier::TierService::Options to;
        to.tierer.batch_rows = cfg.tier_batch_rows;
        to.interval_ms = cfg.tier_interval_ms;
        s->tier_ = std::make_unique<tier::TierService>(*s->tier_sink_, to);
        auto* ps_stream = s->impl_->process_stream_.get();
        tier::EventSource src;
        src.committed_seq = [ps_stream] { return ps_stream->durable_seq(); };
        src.read_range = [ps_stream](const uint64_t from, const std::size_t limit) {
            return ps_stream->replay(from, limit);
        };
        s->tier_->attach(events::stream_key(ps_stream->stream()), std::move(src));
    }
    // 主备复制装配（M2 多节点·数据面）：两个角色独立，都没有 = 关闭。
    // 收包/发送/复制线三者都在这里定型；监听在 start()（此时才拿得到端口）。
    if (cfg.replica_listen || !cfg.replica_peer_node.empty() || !cfg.replica_voters.empty()) {
        const auto root = cfg.replica_root.empty() ? cfg.store_root.parent_path() / "replica"
                                                   : cfg.replica_root;
        replica::ReceiverOptions recv_opt;
        recv_opt.epoch = cfg.replica_epoch;
        recv_opt.lease_ms = cfg.replica_lease_ms;
        s->replica_receiver_ = std::make_unique<replica::Receiver>(root, recv_opt);
        if (auto adopted = s->replica_receiver_->adopt_epoch(cfg.replica_epoch); !adopted) {
            return unexpected(adopted.error());
        }
        if (!cfg.replica_peer_node.empty() || !cfg.replica_voters.empty()) {
            rpc::TcpOptions ropt;
            ropt.connect_timeout_ms = cfg.rpc_connect_timeout_ms;
            ropt.io_timeout_ms = cfg.rpc_io_timeout_ms;
            ropt.connection_wait_ms = cfg.rpc_connection_wait_ms;
            ropt.max_connections_per_node =
                std::max<std::size_t>(1, cfg.rpc_connections_per_node);
            s->replica_transport_ = std::make_unique<rpc::TcpTransport>(ropt);
        }
        if (!cfg.replica_peer_node.empty()) {
            s->replica_transport_->attach_node(cfg.replica_peer_node, cfg.replica_peer_host,
                                               cfg.replica_peer_port);
            s->replica_shipper_ = std::make_unique<RpcShipperImpl>(
                *s->replica_transport_, cfg.replica_peer_node, cfg.replica_epoch);
        }
        // quorum 投票成员：与数据面共用一条 transport（连接池按节点分槽）。
        for (const auto& v : cfg.replica_voters) {
            if (v.node.empty() || v.port == 0) {
                return unexpected(err("api:invalid-config", "replica voter needs node and port"));
            }
            s->replica_transport_->attach_node(v.node, v.host, v.port);
            s->replica_voters_.push_back(std::make_unique<RpcShipperImpl>(
                *s->replica_transport_, v.node, cfg.replica_epoch));
        }
        replica::ReplicaService::Options ro;
        ro.batch_rows = std::max<std::size_t>(1, cfg.replica_batch_rows);
        ro.interval_ms = cfg.replica_interval_ms;
        ro.receiver = s->replica_receiver_.get();   // 备份角色：每轮先把收到的收口
        ro.peer = cfg.replica_peer_node;
        ro.lease_ms = cfg.replica_lease_ms;
        for (const auto& v : s->replica_voters_) ro.voters.push_back(v.get());
        ro.quorum_epoch = cfg.replica_epoch;
        s->replica_ = std::make_unique<replica::ReplicaService>(s->replica_shipper_.get(), ro);
        // quorum 优先：先凑多数派承诺，再谈租约窗口。承诺失败不影响启动（多数派可能
        // 稍后可用），但本节点会停在不可写状态，由复制线每轮重试。
        if (!cfg.replica_voters.empty() && cfg.replica_epoch > 0) {
            if (auto q = s->replica_->promise_quorum(cfg.replica_epoch); !q) {
                OLY_LOG_WARN(api, "replica quorum not reached at boot: {} ({})",
                             q.error().code, q.error().message);
            } else {
                OLY_LOG_INFO(api, "replica quorum promised epoch={} need={}",
                             cfg.replica_epoch, q.value());
            }
        }
        // 装配期先取一次租约：否则前一个 interval 内所有写都会被判 pending。
        // 连不上备份不算启动失败（备份可能后起），但**对端明确不授予租约**是配置
        // 错误——那会让"租约门"变成一句空话，必须当场拒绝。
        if (s->replica_shipper_ != nullptr && cfg.replica_lease_ms > 0) {
            if (auto leased = s->replica_->renew_now(); !leased) {
                if (leased.error().code == "replica:lease-unsupported") {
                    return unexpected(leased.error());
                }
                OLY_LOG_WARN(api, "replica lease not acquired at boot: {} ({})",
                             leased.error().code, leased.error().message);
            }
        }
        OLY_LOG_INFO(api, "replica wired peer={} listen={} root={} interval_ms={} lease_ms={}",
                     cfg.replica_peer_node.empty() ? std::string{"-"} : cfg.replica_peer_node,
                     cfg.replica_listen ? static_cast<unsigned>(cfg.replica_listen_port) : 0u,
                     root.string(), cfg.replica_interval_ms, cfg.replica_lease_ms);
    }

    // api io 池（E3.3）
    const auto n = std::max<std::size_t>(1, cfg.api_io_threads);
    for (std::size_t i = 0; i < n; ++i) {
        s->impl_->io_pool.push_back(std::make_unique<net::io_context>());
    }
    return s;
}

Server::~Server() {
    // D1：先停身份 loop（stop 内部 join identity_pool_），再摘掉指向 host_ 的回调。
    // 反过来会在 loop 仍可能执行 hook 时改写 std::function，构成数据竞争。
    stop();
    if (identity_) identity_->set_session_applied_hook({});
}

uint64_t Server::quota_now_ms() const noexcept {
    const auto now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    return now >= boot_ms_ ? now - boot_ms_ : 0;
}

session::Host& Server::bootstrap_host() {
    if (!host_) {
        // F3：传「快照源」而非一次性副本——identity 分片运行期 publish 的新快照
        // 对既有会话立即可见（成员/角色变更经原子快照落权限）。
        // 生命周期：identity_（成员声明先于 host_）后于 host_ 析构，源在会话生命周期内有效。
        session::Host::Deps d{*session_pool_, registry_,
                              [shard = identity_.get()] { return shard->snapshot(); },
                              cfg_.tick_period_ms, cfg_.store_root, cfg_.snapshot_root};
        d.shared_session_journal = shared_session_journal_;
        d.group_session_journals = group_session_journals_;
        d.autonomy_factory = autonomy_factory_;
        d.max_resident_sessions = cfg_.max_resident_sessions;
        d.replica_epoch = cfg_.replica_epoch;
        if (cfg_.durable_message_receipts) {
            d.on_session_evicted = [impl = impl_.get()](
                                       const std::span<const SessionId> sids) {
                impl->forget_strict_sessions(sids);
            };
        } else if (cfg_.grouped_session_segments) {
            d.on_session_evicted = [impl = impl_.get()](
                                       const std::span<const SessionId> sids) {
                impl->forget_replay_sessions(sids);
            };
        }
        if (cfg_.durable_message_receipts) {
            d.durable_message_receipts = true;
            d.receipt_ready_dispatch = cfg_.receipt_ready_dispatch;
            d.receipt_timing = cfg_.receipt_timing;
            auto* impl = impl_.get();
            d.sink = [impl](const events::EventEnvelope& e) { impl->record_strict(e); };
            d.receipt_bootstrap = [impl](SessionId sid, uint64_t next,
                                        const std::vector<session::MessageReceipt>& receipts,
                                        std::shared_ptr<const logdb::StreamReader> reader) {
                impl->receipt_bootstrap(sid, next, receipts, std::move(reader));
            };
            d.receipt_retryable_drop = [impl](SessionId sid, CommandId id, PrincipalId actor, ContentId digest) {
                impl->receipt_retryable_drop(sid, id, actor, digest);
            };
        } else {
            d.sink = [impl = impl_.get()](const events::EventEnvelope& e) {
                impl->record(e);
                impl->publish(e);
            };
        }
        d.writer = writer_lane_.get();   // E3.1 writer 车道（store_writer=1）
        // 包络取**当前快照**而非 cfg_：若 Host 在运行期下发之后才装配（如懒加载
        // 形态），装配期值已过时——直接读快照，装配与会话钳制才不会用两套边界。
        d.envelope = envelope();
        // 工具执行面：声明集合来自 ToolHost（内置 + 未来清单）；沙箱后端暂缺 →
        // 外部工具 fail-closed（内置 InProcess 工具不受影响）。
        d.tool_executor = &tool_executor_;
        d.tool_backend = nullptr;
        d.memory = &memory_;             // 长期记忆册（跨会话共享）
        d.memory_writer = &memory_writer_;   // M2：submit+publish 走专用单写者
        // C1 准入早退：只读水位，**不 reserve**——配额册的唯一写侧是网关单写者，
        // 会话 loop 若在这里 reserve 就变成多写者（跨 loop 数据竞争）。
        // 语义上这也是对的：早退只是"挡在门口看一眼"，真实扣减归网关预留-结算。
        if (quota_ != nullptr) {
            d.quota_consume = [this](const domain::PrincipalId actor,
                                     const std::uint64_t cost) -> Result<void> {
                (void)cost;   // 早退不按量计，只看当前窗口是否已耗尽
                const auto lv =
                    quota_->levels(quota_now_ms(), domain::ulid_key(actor), 0);
                if (lv.volume_limited) {
                    return unexpected(err("quota:volume-exhausted", "admission early-exit"));
                }
                return {};
            };
        }
        // R2 周期快照：写盘走专用单写者（loop 侧只做值捕获）。
        if (cfg_.snapshot_period_ms != 0) {
            if (!snapshot_writer_) {
                session::SnapshotWriter::Options so;
                so.keep = cfg_.snapshot_keep;
                snapshot_writer_ = std::make_unique<session::SnapshotWriter>(so);
            }
            d.snapshot_writer = snapshot_writer_.get();
            d.snapshot_period_ms = cfg_.snapshot_period_ms;
        }
        d.tier = tier_.get();   // 归档登记（空 = 关闭）：创建/恢复会话时挂读面
        d.replica = replica_.get();   // 复制登记（空 = 不复制）：同样只挂持久读面
        d.rebuild_driver = cfg_.rebuild_driver;     // 跨节点交接：目标侧重建装配物
        d.rebuild_pre_step = cfg_.rebuild_pre_step;
        auto h = session::Host::create(d);
        if (!h) throw std::runtime_error("bootstrap_host failed: " + h.error().message);
        host_.emplace(std::move(h.value()));
        // D1：身份 apply→publish 之后回调本 loop 装配（跨 loop 投递，不阻塞身份分片）。
        // 生命周期：host_ 声明后于 identity_，析构逆序；Server 析构会先清 hook。
        identity_->set_session_applied_hook(
            [host = &*host_](const domain::Session& s) {
                (void)host->schedule_create_session(s.id);
            });
    }
    return *host_;
}

void Server::allow(const domain::SessionId sid, const domain::PrincipalId who) {
    const std::scoped_lock lk(impl_->acl_mu);
    impl_->acl[sid].insert(who);
}

void Server::allow_many(const std::span<const domain::SessionId> sids,
                        const domain::PrincipalId who) {
    // 一次锁覆盖整批：与逐条 allow 的结果集合相同（set 去重，重复即无操作），
    // 只是把锁往返从 O(n) 降到 O(1)。不持锁做 IO，临界区只有哈希插入。
    const std::scoped_lock lk(impl_->acl_mu);
    const auto who_key = who;
    for (const auto sid : sids) {
        impl_->acl[sid].insert(who_key);
    }
}

void Server::reserve_acl(const std::size_t n) {
    const std::scoped_lock lk(impl_->acl_mu);
    impl_->acl.reserve(n);
}

Result<void> Server::recover_identity_store() {
    if (!identity_store_) {
        return unexpected(err("identity:store", "identity stream is not assembled"));
    }
    if (identity_recovered_) return {};
    // Establish the durable-prefix proof before exposing cursors for writes. For the
    // shared journal this reuses the domain's open-time proof; for a segment stream it
    // re-scans the exclusive prefix.
    if (auto synced = identity_store_->sync_recovered_prefix(); !synced) {
        return unexpected(synced.error());
    }
    const auto replay_t0 = std::chrono::steady_clock::now();
    auto checkpoint = identity_store_->read_tail(std::numeric_limits<uint64_t>::max(), 1,
                                                 "identity.snapshot");
    if (!checkpoint) return unexpected(checkpoint.error());
    uint64_t from = 0;
    const bool from_checkpoint = !checkpoint->events.empty();
    if (!checkpoint->events.empty()) {
        const auto& base = checkpoint->events.back();
        if (auto restored = detail::restore_identity_state(
                registry_, base.payload_bin, &identity_canon_locks_);
            !restored) {
            return unexpected(restored.error());
        }
        from = base.seq + 1;
    }
    const auto head = identity_store_->head_seq();
    constexpr std::size_t kIdentityReplayBatch = 1024;
    while (from < head) {
        const auto want = static_cast<std::size_t>(
            std::min<uint64_t>(kIdentityReplayBatch, head - from));
        auto events = identity_store_->read_range(from, want);
        if (!events || events->size() != want) {
            return unexpected(err("identity:replay",
                                  "identity stream is not contiguous at seq " +
                                      std::to_string(from)));
        }
        for (const auto& e : *events) {
            if (e.type != "identity.mutation") continue;   // checkpoints are selected by tail
            if (const auto record = identity::decode_idempotency(e.payload_bin);
                record.has_value()) {
                // Replayed legacy keys keep their original command id; the command
                // result itself may be gone (202-accepted semantics), but a retry
                // must not enqueue a second command.
                if (impl_->idem.try_emplace(record->key, record->command.str()).second) {
                    impl_->idem_order_.push_back(record->key);
                }
            }
            if (auto applied = identity::apply_mutation(
                    registry_, e.payload_bin, &identity_canon_locks_);
                !applied) {
                return unexpected(applied.error());
            }
        }
        from += want;
    }
    identity_seq_ = head;
    // Keep the restart-replayed legacy idempotency table within the same bound as
    // the live path; oldest keys are dropped first (same as sweep_cmds_).
    while (impl_->idem.size() > kCmdCap && !impl_->idem_order_.empty()) {
        const auto oldest = std::move(impl_->idem_order_.front());
        impl_->idem_order_.pop_front();
        impl_->idem.erase(oldest);
    }
    identity_recovered_ = true;
    // 重启成本必须可归因：是"从头重放 100k 条"还是"检查点 + 尾部"，
    // 只有这条日志能回答（也是 P2-1 是否值得做的判断依据）。
    OLY_LOG_INFO(api, "identity recovered from_checkpoint={} from={} head={} ms={:.1f}",
                 from_checkpoint, from, head,
                 std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - replay_t0)
                     .count());
    return {};
}

bool Server::persist_identity_event(std::vector<std::byte> payload) {
    if (!identity_store_ || !writer_lane_) return false;
    if (payload.empty() || payload.size() > (4u << 20)) {
        OLY_LOG_ERROR(api, "identity mutation too large bytes={}", payload.size());
        identity_checkpoint_due_ = true;
        return false;
    }
    events::EventEnvelope event;
    event.stream = identity_store_->stream_ref();
    event.seq = identity_seq_;
    event.tick = 0;
    event.kind = events::EventKind::Fact;
    event.actor = cfg_.platform_owner.value_or(domain::PrincipalId{});
    event.on_behalf_of = event.actor;
    event.type = "identity.mutation";
    event.payload_bin = std::move(payload);
    events::seal(event);

    auto slot = std::make_shared<exec::BatchSlot>();
    slot->payload = std::make_shared<std::vector<events::EventEnvelope>>();
    slot->payload->push_back(std::move(event));
    slot->last_seq = identity_seq_;
    const auto submitted_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    exec::WriteBatch batch{identity_store_->write_target(), exec::WriteTier::Durable,
                           submitted_ms, std::move(slot)};
    if (!writer_lane_->try_submit(std::move(batch))) {
        OLY_LOG_WARN(api, "identity mutation deferred: writer lane full");
        // 下一条成功事件后强制一次全量检查点，把这条未入流的状态补进去。
        identity_checkpoint_due_ = true;
        return false;
    }
    ++identity_seq_;
    constexpr std::size_t kCheckpointEvery = 4096;
    ++identity_mutations_since_checkpoint_;
    if (shared_session_journal_ &&
        (identity_checkpoint_due_ ||
         identity_mutations_since_checkpoint_ >= kCheckpointEvery)) {
        if (persist_identity_snapshot()) {
            identity_mutations_since_checkpoint_ = 0;
            identity_checkpoint_due_ = false;
        } else {
            identity_checkpoint_due_ = true;
        }
    }
    return true;
}

bool Server::persist_identity_snapshot() {
    if (!identity_store_ || !writer_lane_) return false;
    // P1-7 phase 1: the segment-backed identity stream uses full event replay.
    // Checkpoints are only safe once they carry complete session ACL state.
    if (!shared_session_journal_) return true;
    auto payload = detail::encode_identity_state(registry_);
    // Keep one checkpoint within a bounded fraction of the journal group limit.
    if (payload.size() > (4u << 20)) {
        OLY_LOG_ERROR(api, "identity checkpoint too large bytes={}", payload.size());
        return false;
    }
    events::EventEnvelope event;
    event.stream = identity_store_->stream_ref();
    event.seq = identity_seq_;
    event.tick = 0;
    event.kind = events::EventKind::Fact;
    event.actor = cfg_.platform_owner.value_or(domain::PrincipalId{});
    event.on_behalf_of = event.actor;
    event.type = "identity.snapshot";
    event.payload_bin = std::move(payload);
    events::seal(event);

    auto slot = std::make_shared<exec::BatchSlot>();
    slot->payload = std::make_shared<std::vector<events::EventEnvelope>>();
    slot->payload->push_back(std::move(event));
    slot->last_seq = identity_seq_;
    const auto submitted_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    exec::WriteBatch batch{identity_store_->write_target(), exec::WriteTier::Durable,
                           submitted_ms, std::move(slot)};
    if (!writer_lane_->try_submit(std::move(batch))) {
        OLY_LOG_WARN(api, "identity checkpoint deferred: writer lane full");
        return false;
    }
    ++identity_seq_;
    return true;
}

namespace {
bool is_loopback_bind(const std::string& host) {
    return host == "127.0.0.1" || host == "::1" || host == "localhost";
}
}   // namespace

rpc::Handler Server::make_handoff_handler() {
    return [this](const rpc::Request& req) -> Result<rpc::Response> {
        if (req.method != "session.handoff") {
            return rpc::Response{404, "no such handoff endpoint"};
        }
        if (!host_.has_value()) {
            return rpc::Response{503, "session host not assembled"};
        }
        // 载荷是纯文本（sid 由调用方 REST 负责校验；这里只做格式底线）。
        if (req.payload.empty() || req.payload.size() > (16u << 20)) {
            return rpc::Response{400, "bad handoff payload size"};
        }
        // 目标会话 id：交接载荷内不含 sid（sid 在 REST 路由层作为 query 参数送）。
        // 这里约定 payload = "<sid-hex>\n<actor-hex>\n<handoff-text>"。
        const auto nl1 = req.payload.find('\n');
        if (nl1 == std::string::npos) return rpc::Response{400, "bad handoff frame"};
        const auto nl2 = req.payload.find('\n', nl1 + 1);
        if (nl2 == std::string::npos) return rpc::Response{400, "bad handoff frame"};
        const auto sid = domain::SessionId::from_string(req.payload.substr(0, nl1));
        const auto actor = domain::PrincipalId::from_string(req.payload.substr(nl1 + 1, nl2 - nl1 - 1));
        if (!sid.has_value() || !actor.has_value()) {
            return rpc::Response{400, "bad handoff ids"};
        }
        auto p = std::make_shared<std::promise<Result<void>>>();
        auto fut = p->get_future();
        const bool accepted = host_->import_handoff(
            *sid, req.payload.substr(nl2 + 1), *actor,
            [p](Result<void> r) mutable { p->set_value(std::move(r)); });
        if (!accepted) return rpc::Response{409, "handoff not accepted"};
        if (fut.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
            return rpc::Response{504, "handoff import timeout"};
        }
        auto r = fut.get();
        if (!r) return rpc::Response{500, r.error().code + ": " + r.error().message};
        return rpc::Response{200, "ok"};
    };
}

std::optional<visit::Grant> Server::visit_resolve(const uint64_t fingerprint,
                                                  const domain::SessionId sid,
                                                  const uint64_t now_ms) const {
    if (visits_ == nullptr) return std::nullopt;
    return visits_->resolve(fingerprint, sid, now_ms);
}

bool Server::visit_revoke(const uint64_t fingerprint) {
    if (visits_ == nullptr) return false;
    return visits_->revoke(fingerprint);
}

Result<void> Server::record_visit_returned(const domain::SessionId sid,
                                           const domain::PrincipalId visitor,
                                           const uint64_t digest, const uint64_t rows) {
    if (impl_ == nullptr || impl_->process_stream_ == nullptr) return {};   // 无审计面 = 旁路
    visit::ReturnedFact f;
    f.session = sid;
    f.visitor = visitor;
    f.digest = digest;
    f.rows = rows;
    f.returned_ms = api_now_us() / 1000;
    if (auto r = impl_->process_stream_->append_visit_returned(f); !r) return unexpected(r.error());
    return {};
}

visit::VisitRegistry::Status Server::visit_status() const {
    if (visits_ == nullptr) return {};
    return visits_->status(api_now_us() / 1000);
}

Result<std::string> Server::issue_visit(const domain::SessionId sid,
                                        const domain::PrincipalId visitor,
                                        const domain::PrincipalId host, const uint64_t now_ms,
                                        const uint64_t ttl_ms, const std::uint32_t scene_limit) {
    if (visits_ == nullptr) {
        return unexpected(err("visit:not-configured", "visit registry not assembled"));
    }
    const auto* sess = registry().session(sid);
    if (sess == nullptr) return unexpected(err("visit:no-session", "session not found"));
    // 访客必须是已知身份（避免给不存在的主体发令牌 → 审计断链）。
    if (identity_.get() != nullptr && identity_->snapshot()->principal(visitor) == nullptr) {
        return unexpected(err("visit:no-visitor", "visitor principal not found"));
    }
    const std::string token = "vis-" + UlidFactory{}.next().str();
    const uint64_t fp = api::token_fingerprint(token);
    visit::Grant g;
    g.fingerprint = fp;
    g.session = sid;
    g.visitor = visitor;
    g.host = host;
    g.issued_ms = now_ms;
    g.expires_ms = ttl_ms == 0 ? 0 : now_ms + ttl_ms;
    g.scene_limit = scene_limit == 0 ? cfg_.visit_scene_limit : std::min<uint32_t>(
                                                                 scene_limit, cfg_.visit_scene_limit);
    if (auto r = visits_->issue(g); !r) return unexpected(r.error());
    // 审计：进程流落 visit.granted（append 失败只告警，授予已生效——与 config 同纪律）。
    if (impl_ != nullptr && impl_->process_stream_ != nullptr) {
        visit::GrantedFact f;
        f.session = sid;
        f.visitor = visitor;
        f.host = host;
        f.fingerprint = fp;
        f.issued_ms = g.issued_ms;
        f.expires_ms = g.expires_ms;
        f.scene_limit = g.scene_limit;
        if (auto a = impl_->process_stream_->append_visit_granted(f); !a) {
            OLY_LOG_WARN(api, "process append visit.granted failed: {}", a.error().message);
        }
    }
    return token;
}

Result<void> Server::run_handoff(const domain::SessionId id, const domain::PrincipalId actor) {
    if (!host_.has_value() || handoff_transport_ == nullptr) {
        return unexpected(err("api:handoff-unavailable", "no host or handoff transport"));
    }
    auto p = std::make_shared<std::promise<Result<std::string>>>();
    auto fut = p->get_future();
    const bool accepted = host_->export_handoff(
        id, actor,
        [p](Result<std::string> r) mutable { p->set_value(std::move(r)); });
    if (!accepted) return unexpected(err("api:handoff-not-accepted", "not resident or no shard"));
    if (fut.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
        return unexpected(err("api:handoff-timeout", "export timed out"));
    }
    auto text = fut.get();
    if (!text) return unexpected(text.error());
    std::string payload = id.str() + "\n" + actor.str() + "\n" + std::move(text.value());
    rpc::Channel ch(*handoff_transport_);
    auto r = ch.call(cfg_.handoff_peer_node, "session.handoff", payload);
    if (!r) return unexpected(r.error());
    if (r->status != 200) {
        return unexpected(err("api:handoff-peer", "status=" + std::to_string(r->status) + ": " + r->payload));
    }
    return {};
}

Result<uint16_t> Server::start() {
    const std::scoped_lock lifecycle_lock(lifecycle_mu_);
    if (stopped_.load(std::memory_order_acquire))
        return unexpected(err("api:stopped", "a stopped server cannot be restarted"));
    if (ready_.load(std::memory_order_acquire) && impl_->port) return *impl_->port;
    // 失败只回滚本次监听装配，不调用终结 writer/loop 的 stop()。
    auto rollback = [this](Server*) noexcept {
        ready_.store(false, std::memory_order_release);
        if (replica_server_) replica_server_->stop();
        if (handoff_server_) handoff_server_->stop();
        if (impl_->acceptor) {
            boost::system::error_code ignored;
            impl_->acceptor->close(ignored);
        }
        // TcpServer::listen 已排入捕获 this 的 accept_loop。对象仍存活时先排空取消。
        impl_->io0().restart();
        while (impl_->io0().poll() != 0) {}
        impl_->io0().restart();
        replica_server_.reset();
        handoff_server_.reset();
        handoff_transport_.reset();
        impl_->acceptor.reset();
        impl_->port.reset();
        replica_port_ = 0;
        handoff_port_ = 0;
    };
    std::unique_ptr<Server, decltype(rollback)> pending(this, rollback);
    if (!cfg_.shared_session_journal) {
        // P1-7：身份事实已落节点级 Identity 段；持久消息回执/幂等仍只在共享
        // 日志形态可用，这里明示剩余边界。
        OLY_LOG_INFO(api,
                     "segment/grouped mode: identity mutations and accepted legacy "
                     "idempotency keys are durable via the node Identity segment; durable "
                     "message receipts remain shared-journal only");
    }

    if (!cfg_.shared_session_journal) {
        // P1-7：段/分组模式的身份事件在 CLI 种子之后重放，再发布权限快照。
        if (auto recovered = recover_identity_store(); !recovered) {
            return unexpected(recovered.error());
        }
        identity_->publish_now();
    }

    // 公网暴露 fail-fast：非 loopback 必须显式 plaintext_allowed（TLS 由 sidecar
    // 终结的部署契约）。没有这道闸，"生产裸奔"只能靠文档祈祷。
    if (!cfg_.plaintext_allowed && !is_loopback_bind(cfg_.bind)) {
        return unexpected(err("api:plaintext-exposed",
                              "non-loopback bind requires plaintext_allowed=true "
                              "(terminate TLS at sidecar)"));
    }
    boost::system::error_code ec;
    const tcp::endpoint ep{net::ip::make_address(cfg_.bind, ec), cfg_.port};
    if (ec) return unexpected(err("api:bind", "bad bind address"));
    impl_->acceptor = std::make_unique<tcp::acceptor>(impl_->io0());
    impl_->acceptor->open(ep.protocol(), ec);
    if (ec) return unexpected(err("api:bind", ec.message()));
#ifndef _WIN32
    // SO_REUSEADDR on Windows lets a second listener bind an occupied endpoint,
    // which would make startup contention invisible. Unix keeps it for TIME_WAIT.
    impl_->acceptor->set_option(net::socket_base::reuse_address(true), ec);
    if (ec) return unexpected(err("api:bind", ec.message()));
#endif
    impl_->acceptor->bind(ep, ec);
    if (ec) return unexpected(err("api:bind", ec.message()));
    impl_->acceptor->listen(net::socket_base::max_listen_connections, ec);
    if (ec) return unexpected(err("api:bind", ec.message()));
    // 在恢复/激活会话和冻结身份前绑定全部必需 endpoint。
    // RPC 绑定失败时仍处于可重试的装配阶段。
    if (replica_receiver_ != nullptr && cfg_.replica_listen) {
        replica_server_ = std::make_unique<rpc::TcpServer>(
            impl_->io0(), make_replica_handler(*replica_receiver_));
        auto bound = replica_server_->listen(cfg_.bind, cfg_.replica_listen_port);
        if (!bound) return unexpected(bound.error());
        replica_port_ = *bound;
    }
    if (cfg_.handoff_listen) {
        handoff_server_ = std::make_unique<rpc::TcpServer>(impl_->io0(), make_handoff_handler());
        auto bound = handoff_server_->listen(cfg_.bind, cfg_.handoff_listen_port);
        if (!bound) return unexpected(bound.error());
        handoff_port_ = *bound;
    }
    if (!cfg_.handoff_peer_node.empty() && cfg_.handoff_peer_port != 0) {
        rpc::TcpOptions hop;
        hop.connect_timeout_ms = cfg_.rpc_connect_timeout_ms;
        hop.io_timeout_ms = cfg_.rpc_io_timeout_ms;
        hop.max_connections_per_node = cfg_.rpc_connections_per_node;
        handoff_transport_ = std::make_unique<rpc::TcpTransport>(hop);
        handoff_transport_->attach_node(cfg_.handoff_peer_node, cfg_.handoff_peer_host,
                                        cfg_.handoff_peer_port);
    }

    if (cfg_.shared_session_journal || cfg_.grouped_session_segments) {
        auto recovered = bootstrap_host().recover_shared_sessions();
        if (!recovered) {
            impl_->acceptor.reset();
            return unexpected(recovered.error());
        }
        OLY_LOG_INFO(api, "discovered sessions={} mode={}", recovered.value(),
                     cfg_.shared_session_journal ? "shared" : "grouped");
        // Every recovered session belongs to its genesis actor; restore the WS/ACL edge
        // that the CLI bootstrap performs for the preinstalled world.
        // 只读 owner：直接遍历身份主表（all_sessions 是只读视图），不为此深拷贝
        // 整份身份快照——100k 会话时 identity_snapshot(0) 会额外产生数十 MB 临时峰值。
        // 此处启动单线程、身份表尚未冻结，遍历期间无并发写。
        for (const auto& [key, sess] : registry_.all_sessions()) {
            (void)key;
            allow(sess.id, sess.owner);
        }
        // Genesis predates canon_lock; the identity checkpoint carries the flag for
        // sessions whose stream actually survived discovery.
        for (const auto& [id, lock] : identity_canon_locks_) {
            if (auto* sess = registry_.session(id); sess != nullptr) sess->canon_lock = lock;
        }
        identity_canon_locks_.clear();
        identity_->publish_now();   // recovered sessions must exist in the permission snapshot
    }
    if (host_ || cfg_.shared_session_journal || cfg_.grouped_session_segments) {
        if (auto active = bootstrap_host().activate_shared_journal(); !active) {
            impl_->acceptor.reset();
            return unexpected(active.error());
        }
    }

    // Production bootstrap: an explicit platform owner must exist before the identity
    // table freezes. Fresh storage receives a durable AddPrincipal mutation; existing
    // storage that does not contain the configured owner fails closed rather than
    // handing prior identities/sessions to a new owner. Run after shared journal
    // activation so the durable identity write has a live target.
    if (cfg_.bootstrap_platform_owner) {
        if (!cfg_.platform_owner.has_value() || cfg_.platform_owner->is_nil()) {
            impl_->acceptor.reset();
            return unexpected(err("api.platform_owner_missing",
                                  "platform_owner is required when bootstrap_platform_owner is set"));
        }
        const auto owner = *cfg_.platform_owner;
        const auto* existing = registry_.principal(owner);
        if (existing == nullptr) {
            if (registry_.principal_count() != 0 || registry_.session_count() != 0) {
                impl_->acceptor.reset();
                return unexpected(err("identity.platform_owner_missing",
                                      "configured platform owner is absent from existing identity state"));
            }
            domain::Principal principal;
            principal.id = owner;
            principal.owner = owner;
            principal.kind = domain::PrincipalKind::User;
            const auto encoded =
                identity::encode_mutation(identity::AddPrincipalCmd{principal});
            if (!persist_identity_event(encoded)) {
                impl_->acceptor.reset();
                return unexpected(err("identity.platform_owner_persist_failed",
                                      "cannot persist initial platform owner"));
            }
            if (auto added = registry_.add_principal(std::move(principal)); !added) {
                impl_->acceptor.reset();
                return unexpected(added.error());
            }
        } else if (existing->kind != domain::PrincipalKind::User) {
            impl_->acceptor.reset();
            return unexpected(err("identity.platform_owner_invalid",
                                  "configured platform owner must be a human principal"));
        }
        identity_->publish_now();
    }

    const auto bound_port = impl_->acceptor->local_endpoint(ec).port();
    if (ec) return unexpected(err("api:bind", ec.message()));

    // 引导装配完成 → 冻结身份主表直写。此后运行时身份/成员/卡片变更一律
    // 经身份分片受理并以原子快照落到会话侧权限（F3），主表静默直写路径关闭。
    registry_.freeze_identity();

    // 从启动工作线程起，失败需要终结完整运行态；监听错误均已在此前处理并可重试。
    pending.release();
    try {
        net::co_spawn(impl_->io0(), listener(*impl_), net::detached);
        if (tier_ != nullptr) tier_->start();
        if (replica_ != nullptr) replica_->start();
        session_pool_->start();
        identity_pool_->start();
        for (auto& io : impl_->io_pool)
            impl_->guards_.emplace_back(net::make_work_guard(io->get_executor()));
        for (auto& io : impl_->io_pool)
            impl_->threads.emplace_back([raw = io.get()] { raw->run(); });
    } catch (const std::exception& e) {
        stop_locked();
        return unexpected(err("api:start", e.what()));
    }
    impl_->port = bound_port;
    ready_.store(true, std::memory_order_release);
    return bound_port;
}

ReadinessReport Server::readiness() const {
    ReadinessReport report;
    report.live = !stopped_.load(std::memory_order_acquire);
    const bool local_started = ready_.load(std::memory_order_acquire);
    report.ready = report.live && local_started;
    report.components.push_back(
        ReadinessComponent{"local", report.live && local_started,
                           report.live && local_started
                               ? std::string{}
                               : (report.live ? std::string{"api.not_started"}
                                              : std::string{"api.stopped"})});
    const bool writes_blocked = replica_writes_blocked();
    if (writes_blocked) {
        report.write_block_reason.assign(replica_write_block_reason());
        if (report.write_block_reason.empty()) {
            report.write_block_reason = "api.write_lease_blocked";
        }
        report.ready = false;
    }
    report.components.push_back(
        ReadinessComponent{"write_lease", !writes_blocked, report.write_block_reason});
    for (const auto& probe : cfg_.readiness_probes) {
        ReadinessComponent component;
        component.name = probe.name.empty() ? std::string{"unnamed_probe"} : probe.name;
        try {
            if (!probe.check) {
                component.ok = false;
                component.reason = "api.readiness_probe_missing";
            } else {
                auto result = probe.check();
                component.ok = result.ok;
                if (!result.ok) {
                    component.reason = result.reason.empty()
                                           ? std::string{"api.readiness_probe_failed"}
                                           : std::move(result.reason);
                }
            }
        } catch (...) {
            component.ok = false;
            component.reason = "api.readiness_probe_threw";
        }
        if (!component.ok) report.ready = false;
        report.components.push_back(std::move(component));
    }
    return report;
}

std::size_t Server::run_tier_once() {
    return tier_ != nullptr ? tier_->run_once() : 0;
}

std::vector<tier::StreamStatus> Server::tier_status() const {
    return tier_ != nullptr ? tier_->status() : std::vector<tier::StreamStatus>{};
}

std::uint64_t Server::tier_rows() const noexcept {
    return tier_sink_ != nullptr ? tier_sink_->rows() : 0;
}

std::string Server::tier_last_error() const {
    return tier_ != nullptr ? tier_->last_error() : std::string{};
}

std::filesystem::path Server::tier_path() const {
    return tier_sink_ != nullptr ? tier_sink_->path() : std::filesystem::path{};
}

uint64_t Server::api_now_us() const noexcept {
    const auto now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const auto boot = boot_ms_ * 1000;
    return now >= boot ? now - boot : 0;
}

uint64_t Server::api_epoch_ms() const noexcept {
    if (cfg_.wall_clock_ms) {
        try {
            return cfg_.wall_clock_ms();
        } catch (...) {
        }
    }
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count());
}

CredentialStats Server::credential_stats() const {
    return auth_ != nullptr ? auth_->stats(api_epoch_ms()) : CredentialStats{};
}

std::size_t Server::external_identity_count() const noexcept {
    return external_identities_ != nullptr ? external_identities_->size() : 0;
}

std::uint64_t Server::exchange_succeeded() const noexcept {
    return impl_ != nullptr ? impl_->external_exchange_ok_.load(std::memory_order_relaxed) : 0;
}

std::uint64_t Server::exchange_rejected() const noexcept {
    return impl_ != nullptr ? impl_->external_exchange_rejected_.load(std::memory_order_relaxed)
                            : 0;
}

std::uint64_t Server::external_login_started() const noexcept {
    return impl_ != nullptr ? impl_->external_login_started_.load(std::memory_order_relaxed)
                            : 0;
}

std::uint64_t Server::external_login_succeeded() const noexcept {
    return impl_ != nullptr ? impl_->external_login_ok_.load(std::memory_order_relaxed) : 0;
}

std::uint64_t Server::external_login_rejected() const noexcept {
    return impl_ != nullptr ? impl_->external_login_rejected_.load(std::memory_order_relaxed)
                            : 0;
}

std::uint64_t Server::external_issuer_reload_generation() const noexcept {
    if (impl_ == nullptr) return 0;
    const auto& ring = impl_->cfg().external_issuer_ring;
    return ring != nullptr ? ring->reload_generation() : 0;
}

std::uint64_t Server::external_issuer_reload_failures() const noexcept {
    if (impl_ == nullptr) return 0;
    const auto& ring = impl_->cfg().external_issuer_ring;
    return ring != nullptr ? ring->reload_failures() : 0;
}

std::uint64_t Server::external_oidc_refresh_successes() const noexcept {
    if (impl_ == nullptr) return 0;
    const auto& ring = impl_->cfg().external_issuer_ring;
    return ring != nullptr ? ring->oidc_refresh_successes() : 0;
}

std::uint64_t Server::external_oidc_refresh_failures() const noexcept {
    if (impl_ == nullptr) return 0;
    const auto& ring = impl_->cfg().external_issuer_ring;
    return ring != nullptr ? ring->oidc_refresh_failures() : 0;
}

std::optional<rpc::TcpStats> Server::rpc_stats() const noexcept {
    if (replica_transport_ == nullptr) return std::nullopt;
    return replica_transport_->stats();
}

std::size_t Server::run_replica_once() {
    return replica_ != nullptr ? replica_->run_once() : 0;
}

std::vector<replica::StreamStatus> Server::replica_status() const {
    return replica_ != nullptr ? replica_->status() : std::vector<replica::StreamStatus>{};
}

std::string Server::replica_last_error() const {
    return replica_ != nullptr ? replica_->last_error() : std::string{};
}

bool Server::replica_fenced() const noexcept {
    return replica_ != nullptr && replica_->fenced();
}

bool Server::replica_writes_blocked() const noexcept {
    return replica_ != nullptr && replica_->writes_blocked();
}

std::string_view Server::replica_write_block_reason() const noexcept {
    return replica_ == nullptr ? std::string_view{} : replica_->write_block_reason();
}

std::uint64_t Server::replica_lease_remaining_ms() const noexcept {
    return replica_ == nullptr ? 0 : replica_->lease_remaining_ms();
}

std::size_t Server::replica_quorum_need() const noexcept {
    if (replica_ == nullptr || !replica_->quorum_enabled()) return 0;
    return replica_->quorum_need();
}

ReceiptStats Server::receipt_stats() const {
    ReceiptStats out;
    out.ttl_ms = cfg_.receipt_ttl_ms;
    out.max_entries = cfg_.max_receipt_entries;
    out.max_per_session = cfg_.max_receipts_per_session;
    out.max_tombstones = cfg_.max_tombstones;
    if (!impl_) return out;
    const auto snap = impl_->receipt_stats_locked();
    out.committed = snap.committed;
    out.pending = snap.pending;
    out.tombstones = snap.tombstones;
    out.evicted = snap.evicted;
    out.tombstones_dropped = snap.tombstones_dropped;
    out.expired_hits = snap.expired_hits;
    return out;
}

std::vector<std::pair<std::string, std::optional<std::uint64_t>>> Server::replica_received()
    const {
    std::vector<std::pair<std::string, std::optional<std::uint64_t>>> out;
    if (replica_receiver_ == nullptr) return out;
    for (const auto& key : replica_receiver_->streams()) {
        out.emplace_back(key, replica_receiver_->durable_cursor(key));
    }
    return out;
}

std::filesystem::path Server::replica_root() const {
    return replica_receiver_ != nullptr ? replica_receiver_->root() : std::filesystem::path{};
}

void Server::stop() noexcept {
    const std::scoped_lock lifecycle_lock(lifecycle_mu_);
    stop_locked();
}

void Server::stop_locked() noexcept {
    ready_.store(false, std::memory_order_release);
    if (stopped_.exchange(true, std::memory_order_acq_rel)) return;
    if (impl_ == nullptr) return;
    // E3.1/E3.3 停机序：接入 io 逆序停 → join → 会话在途收尾（loop 存活）→
    // 会话池停 → writer 车道排空收口（stores 存活至此）→ 身份池停。
    // 收尾必须先于 pool.stop：否则在途批的完成回投与滞留事实无法落盘。
    for (auto it = impl_->io_pool.rbegin(); it != impl_->io_pool.rend(); ++it) {
        (*it)->stop();
    }
    for (auto& t : impl_->threads) {
        if (t.joinable()) t.join();
    }
    impl_->threads.clear();
    // No more read submissions. Drain the capped disk lane before the API executors are destroyed;
    // completion delivery to a stopped executor will never run inline on the disk thread.
    if (impl_->strict_read_pool_) impl_->strict_read_pool_->join();
    // No new cell submissions after API executors stop; join the bounded storage domain.
    if (impl_->cell_io_pool_) impl_->cell_io_pool_->join();
    // In-flight OIDC token exchanges finish (bounded by the outbound timeout) before the
    // dedicated lane is destroyed; no waiter is needed to complete the upstream call.
    if (impl_->oidc_io_pool_) impl_->oidc_io_pool_->join();
    impl_->guards_.clear();
    if (impl_->acceptor) {
        boost::system::error_code ignored;
        impl_->acceptor->close(ignored);
    }
    impl_->port.reset();
    replica_port_ = 0;
    handoff_port_ = 0;
    // 归档线在 host 收尾之前停：停机序里不该再起一轮可能很长的归档 pass；
    // 未镜像的尾段由 sink 游标在下次启动续接（零重发/零丢失）。
    if (tier_ != nullptr) tier_->stop();
    // 复制同理：先停接新副本（acceptor），再停线（在途 pass 跑完再 join）。
    // 备份侧未收口的页缓存由持久游标在下次启动续接（发送侧重发 = 幂等跳过）。
    if (replica_server_ != nullptr) replica_server_->stop();
    if (replica_ != nullptr) replica_->stop();
    if (handoff_server_ != nullptr) handoff_server_->stop();
    // Host owns the drain/stop decision: calling stop here clears its runtime flag so the
    // destructor safety net cannot touch a writer lane that the Server is about to destroy.
    if (host_.has_value()) host_->stop();
    // R10 记忆册落盘：停机是唯一"无写入"的时刻（不会与写者线程争夺）。
    // 失败只告警：下次启动退回重放，不能因为它卡住停机。
    if (!cfg_.memory_dump_path.empty() && memory_.candidate_count() != 0) {
        // 必须先排空记忆写者：册的末尾几批可能还在它的队列里。
        // 它本身不归 session/ writer 车道管，本处必须显式等待，
        // 否则落盘的册比实际少一截——下次启动不会错（covered 不成立就全量重折），
        // 但加速白做了。
        memory_writer_.wait_idle();
        auto items = memory_.export_entries();
        if (const auto r = memory::save_memory_dump(cfg_.memory_dump_path, items); !r) {
            OLY_LOG_WARN(memory, "mem dump save failed code={}", r.error().code);
        } else {
            OLY_LOG_INFO(memory, "mem dump saved entries={}", items.size());
        }
    }
    // R2：quiesce 拍的快照也在写者队列里——先排空再停池，确保文件已落盘。
    if (snapshot_writer_ != nullptr) snapshot_writer_->wait_idle();
    if (session_pool_ != nullptr) session_pool_->stop();
    if (writer_lane_ != nullptr) {
        writer_lane_->wait_idle();
        writer_lane_->shutdown();
    }
    if (identity_pool_ != nullptr) identity_pool_->stop();
}

}   // namespace oly::api
