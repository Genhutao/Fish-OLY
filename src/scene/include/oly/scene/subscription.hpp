// OLY · scene —— F2+ 场景消息实时订阅的纯投递状态：游标 + 每订阅有界缓冲 + resync 决策。
// 一个订阅 = 一条授权读游标（只接收 seq > since_seq 的消息）+ 一个至多一页的缓冲。
// “缓冲”同时计入两部分：已从授权页读入、尚未交给连接的消息，以及已交给连接出站队列、
// 尚未写到 socket 的帧。两部分合计不得超过上界（与 REST 消息页一致：256 条 / 256 KiB）；
// 越界即终态 resync，由客户端按最后收到的 seq 重新订阅，绝不静默丢弃。
// 本组件不做 IO、不取时钟、不起线程：何时读、何时等待背压、何时发帧由 api 层协程决定。
#pragma once

#include "oly/scene/scene.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>

namespace oly::scene {

// 订阅缓冲上界与 REST 消息页一致（场景/参与者/访客列表另有各自的行数上界）。
inline constexpr std::uint32_t max_scene_subscription_events = max_scene_message_page_rows;
inline constexpr std::size_t max_scene_subscription_bytes = max_scene_message_page_bytes;
// 单条连接可同时持有的场景订阅数上界：每订阅有界，连接的总扇出状态也必须有界。
inline constexpr std::size_t max_scene_subscriptions_per_connection = 64;

// 续传点上界与 REST 消息页的 after 一致：seq 必须能落在 int64。
inline constexpr bool valid_scene_since_seq(std::uint64_t since_seq) noexcept {
    return since_seq <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
}

// offer() 的三态结果。overflow 与 invalid 都使订阅进入终态。
enum class SceneFeedOffer : std::uint8_t { accepted, overflow, invalid };

class SceneMessageFeed {
public:
    SceneMessageFeed(SceneKey key, std::uint64_t since_seq);

    const SceneKey& key() const noexcept { return key_; }
    // 客户端声明的续传点：只投递 seq > since_seq 的消息。
    std::uint64_t since_seq() const noexcept { return since_seq_; }
    // 最近一次被接受的页的最后一条 seq（尚未读入时等于 since_seq），只会前进。
    std::uint64_t cursor() const noexcept { return cursor_; }
    // 最近一条交给连接的消息 seq（尚未交付时等于 since_seq）。同一连接上的帧严格有序，
    // 客户端读到其后的 sync/resync 帧时必然已读到它之前的全部消息帧。
    std::uint64_t released_seq() const noexcept { return released_seq_; }
    // 终态：已判定 resync（或页非法），不再接受任何输入。
    bool terminal() const noexcept { return terminal_; }
    // catch-up 是否已完整交付过一页 more=false 的消息。
    bool synced() const noexcept { return synced_; }
    // 最近一页是否报告仍有未读消息。
    bool more() const noexcept { return more_; }

    std::size_t buffered_events() const noexcept { return buffered_.size(); }
    std::size_t buffered_bytes() const noexcept { return buffered_bytes_; }
    // 已交给连接、尚未写到 socket 的帧。
    std::size_t queued_events() const noexcept { return queued_events_; }
    std::size_t queued_bytes() const noexcept { return queued_bytes_; }
    bool all_written() const noexcept { return queued_events_ == 0; }

    // 接受一次按 cursor() 之后读取的授权页。页必须严格接续游标、属于同一场景并满足
    // 存储行约束；缓冲中的消息加在途帧再加本页一旦越过上界即返回 overflow（终态）。
    SceneFeedOffer offer(const SceneMessagePage& page);

    // 把缓冲队头交给连接。frame 是该帧在连接出站队列中的单调帧号（入队前的值），
    // 用于 observe_written() 判定它何时真正写出。缓冲为空或已终态时返回空。
    std::optional<SceneMessageView> release(std::uint64_t frame);

    // 连接写泵进度：帧号小于 written 的帧都已写出（含其他订阅的帧，FIFO 保证正确）。
    void observe_written(std::uint64_t written);

    // catch-up 收尾：调用方在 more=false 的页全部交给连接并发出 sync 后调用，只生效一次。
    void mark_synced();

private:
    struct Mark {
        std::uint64_t frame;
        std::size_t bytes;
    };

    SceneKey key_;
    std::uint64_t since_seq_;
    std::uint64_t cursor_;
    std::uint64_t released_seq_;
    bool terminal_{false};
    bool synced_{false};
    bool more_{false};
    std::deque<SceneMessageView> buffered_;
    std::size_t buffered_bytes_{0};
    std::deque<Mark> marks_;
    std::size_t queued_events_{0};
    std::size_t queued_bytes_{0};
};

} // namespace oly::scene
