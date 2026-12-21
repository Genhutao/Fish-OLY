#include "oly/scene/subscription.hpp"

#include <utility>

namespace oly::scene {

SceneMessageFeed::SceneMessageFeed(SceneKey key, const std::uint64_t since_seq)
    : key_(key), since_seq_(since_seq), cursor_(since_seq), released_seq_(since_seq) {}

SceneFeedOffer SceneMessageFeed::offer(const SceneMessagePage& page) {
    if (terminal_) return SceneFeedOffer::invalid;
    // 页必须严格接续游标并属于同一场景；行约束与存储读面一致，任何偏差都按终态处理，
    // 不跳过、不补造 seq。
    std::uint64_t previous = cursor_;
    std::size_t page_bytes = 0;
    for (const auto& message : page.messages) {
        if (message.key != key_ || message.seq <= previous || message.id.is_nil() ||
            message.sender.is_nil() || message.created_at.value < 0 ||
            message.body.size() > max_scene_message_body_bytes) {
            terminal_ = true;
            return SceneFeedOffer::invalid;
        }
        previous = message.seq;
        page_bytes += message.body.size();
    }
    const std::uint64_t expected_upper =
        page.messages.empty() ? cursor_ : page.messages.back().seq;
    if (page.upper_seq != expected_upper || (page.messages.empty() && page.more)) {
        terminal_ = true;
        return SceneFeedOffer::invalid;
    }
    // 缓冲中的消息 + 在途帧 + 本页不得超过上界。越界时不收下任何一条：游标与已交付
    // 水位保持不变，客户端从 released_seq() 续订即可无损重取。
    if (buffered_.size() + queued_events_ + page.messages.size() >
            static_cast<std::size_t>(max_scene_subscription_events) ||
        buffered_bytes_ + queued_bytes_ + page_bytes > max_scene_subscription_bytes) {
        terminal_ = true;
        return SceneFeedOffer::overflow;
    }
    for (auto& message : page.messages) {
        buffered_bytes_ += message.body.size();
        buffered_.push_back(std::move(message));
    }
    cursor_ = page.upper_seq;
    more_ = page.more;
    return SceneFeedOffer::accepted;
}

std::optional<SceneMessageView> SceneMessageFeed::release(const std::uint64_t frame) {
    if (terminal_ || buffered_.empty()) return std::nullopt;
    SceneMessageView message = std::move(buffered_.front());
    buffered_.pop_front();
    buffered_bytes_ -= message.body.size();
    marks_.push_back(Mark{frame, message.body.size()});
    ++queued_events_;
    queued_bytes_ += message.body.size();
    released_seq_ = message.seq;
    return message;
}

void SceneMessageFeed::observe_written(const std::uint64_t written) {
    while (!marks_.empty() && marks_.front().frame < written) {
        --queued_events_;
        queued_bytes_ -= marks_.front().bytes;
        marks_.pop_front();
    }
}

void SceneMessageFeed::mark_synced() { synced_ = true; }

} // namespace oly::scene
