#include "oly/session/explain.hpp"

#include "oly/codec/codec.hpp"
#include "oly/domain/domain.hpp"

#include <optional>

namespace oly::session {
namespace {

constexpr float kQ4Scale = 10000.0f;   // 写端 q4：v×10000 取整

std::optional<DecisionAttribution> decode_decision(const std::vector<std::byte>& payload) {
    codec::Decoder d(payload);
    DecisionAttribution out;

    // 前 9 个字段是 decision.recorded 的**首版**形态，任何一条决策都必有。
    (void)d.ulid();   // persona（解释面不需要，persona 由命令侧给出）
    out.model = d.text();
    out.speak = d.u8() != 0;
    out.fallback = d.u8() != 0;
    out.tokens_in = d.u32();
    out.tokens_out = d.u32();
    out.attention = static_cast<float>(d.u32()) / kQ4Scale;
    out.tau = static_cast<float>(d.u32()) / kQ4Scale;
    out.config_id.bytes = d.content();
    if (!d.ok()) return std::nullopt;   // 首版字段都读不全 = 载荷损坏，宁缺不猜

    // 追加字段（P19 五态 / P32 虚拟拍 / P22 制品哈希）：旧事件到这里就结束，
    // 读失败是**正常情况**，不算错误——但必须用 has_outcome_fields 标出来，
    // 否则读端会把"字段缺失"误报成"成功且 error_class=0"。
    out.error_class = d.u8();
    out.error_type = d.text();
    out.switch_count = d.u32();
    out.virtual_tick = d.u64();
    out.artifact_set_hash.bytes = d.content();
    out.has_outcome_fields = d.ok();

    // 第四批追加字段（BYOM / 网关来源）：与五态**独立**标记。旧事件到这里就结束，
    // 读失败只意味着"没有来源归因"，绝不回写 has_outcome_fields——否则会把
    // 一条有完整五态、只是较老的决策误标成"字段缺失"。
    out.request_ref = d.u64();
    out.remote = d.u8() != 0;
    out.credential_id = d.u64();
    out.has_source_fields = d.ok();
    return out;
}

std::optional<PresenceAttribution> decode_presence(const std::vector<std::byte>& payload) {
    codec::Decoder d(payload);
    PresenceAttribution out;
    out.mode = d.u8();
    out.reason = d.text();
    out.virtual_tick = d.u64();
    if (!d.ok()) return std::nullopt;
    out.mode_name = domain::presence_mode_name(static_cast<domain::PresenceMode>(out.mode));
    return out;
}

std::optional<DenialAttribution> decode_denial(const std::vector<std::byte>& payload) {
    codec::Decoder d(payload);
    DenialAttribution out;
    out.reason = d.text();
    if (!d.ok()) return std::nullopt;
    return out;
}

}   // namespace

CommandExplanation explain_command(const std::span<const events::EventEnvelope> events,
                                   const CommandId& command) {
    CommandExplanation out;
    out.command = command;

    for (const auto& e : events) {
        // UlidId 的 == 是 defaulted（按 16 字节比较），语义即"同一条命令"。
        if (!(e.command == command)) continue;
        out.found = true;
        out.timeline.push_back(ExplainTimelineEntry{e.seq, e.tick, e.type});

        // 同类型多次出现时取最后一条（同一命令重试/重决策，末次才是有效归因）。
        if (e.type == "decision.recorded") {
            if (auto d = decode_decision(e.payload_bin); d.has_value()) {
                out.decision = std::move(*d);
                out.has_decision = true;
            }
        } else if (e.type == "presence.mode_changed") {
            if (auto p = decode_presence(e.payload_bin); p.has_value()) {
                out.presence = std::move(*p);
                out.has_presence = true;
            }
        } else if (e.type == "cmd.denied") {
            if (auto n = decode_denial(e.payload_bin); n.has_value()) {
                out.denial = std::move(*n);
                out.has_denial = true;
            }
        }
    }
    return out;
}

}   // namespace oly::session
