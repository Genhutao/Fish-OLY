#include "oly/memory/fact_shape.hpp"

namespace oly::memory {
namespace {

// 词表（代码常量，顺序无关——查询走线性扫，规模十级）。A3：改这张表 = 全册重解析，
// 不回写历史条目。新增谓词必须同时想清楚三件事：基数、时态、宾语类。
constexpr PredicateSpec kPredicates[] = {
    //  A 在某条消息里提过 B —— 历史提及，多条并存（当前唯一在产的谓词）。
    {"mentions", Cardinality::Multi, Temporality::Instant, ObjType::Entity},
    //  角色当前所在 —— 状态单值，新位置取代旧位置。
    {"located_at", Cardinality::Single, Temporality::State, ObjType::Entity},
    //  会面成立 / 未见到 —— 事件，可多次发生。
    {"met", Cardinality::Multi, Temporality::Instant, ObjType::Entity},
    {"not_met", Cardinality::Multi, Temporality::Instant, ObjType::Entity},
    //  认识 / 持有 —— 持续关系，可多值。
    {"knows", Cardinality::Multi, Temporality::State, ObjType::Entity},
    {"owns", Cardinality::Multi, Temporality::State, ObjType::Entity},
    //  偏好 —— 属性单值，宾语是字面量。
    {"prefers", Cardinality::Single, Temporality::State, ObjType::Literal},
    //  承诺 / 冲突 —— 跨时段事由。
    {"promised", Cardinality::Multi, Temporality::Interval, ObjType::Literal},
    {"conflict_with", Cardinality::Multi, Temporality::Interval, ObjType::Entity},
};

}   // namespace

const PredicateSpec* predicate_spec(const std::string_view name) noexcept {
    for (const auto& p : kPredicates) {
        if (p.name == name) return &p;
    }
    return nullptr;
}

bool supersedes_by_cardinality(const std::string_view predicate) noexcept {
    const auto* spec = predicate_spec(predicate);
    if (spec == nullptr) return true;   // 未登记 = 保守沿用旧语义（取代）
    return spec->cardinality == Cardinality::Single;
}

FactShape parse_fact_shape(const std::string_view content) noexcept {
    FactShape out;
    const auto p1 = content.find('|');
    if (p1 == std::string_view::npos) return out;
    const auto p2 = content.find('|', p1 + 1);
    if (p2 == std::string_view::npos) return out;
    if (content.find('|', p2 + 1) != std::string_view::npos) return out;   // 三段以上不猜

    const auto s = content.substr(0, p1);
    const auto p = content.substr(p1 + 1, p2 - p1 - 1);
    const auto o = content.substr(p2 + 1);
    if (s.empty() || p.empty() || o.empty()) return out;   // 空段不成文

    out.subject = s;
    out.predicate = p;
    out.object = o;
    out.otype = predicate_spec(p) != nullptr ? predicate_spec(p)->object_type : ObjType::Literal;
    out.parsed = true;
    return out;
}

}   // namespace oly::memory
