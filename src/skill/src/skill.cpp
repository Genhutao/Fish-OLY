#include "oly/skill/skill.hpp"

#include <algorithm>

namespace oly::skill {

const char* layer_name(const Layer l) {
    switch (l) {
        case Layer::Builtin: return "builtin";
        case Layer::Mcp: return "mcp";
        case Layer::WorldPack: return "world-pack";
        case Layer::RolePack: return "role-pack";
        case Layer::SessionTemp: return "session-temp";
    }
    return "unknown";
}

bool Catalog::slot_precedes(const Slot& a, const Slot& b) {
    if (a.layer != b.layer) return static_cast<uint8_t>(a.layer) > static_cast<uint8_t>(b.layer);
    if (a.rank != b.rank) return a.rank > b.rank;
    return a.provider_id < b.provider_id;   // 稳定序：同层同 rank 按 id
}

void Catalog::attach(const Layer layer, const int rank, std::string provider_id,
                     std::shared_ptr<SkillProvider> provider) {
    providers_.push_back(Slot{layer, rank, std::move(provider_id), std::move(provider)});
    std::sort(providers_.begin(), providers_.end(), slot_precedes);
}

Snapshot Catalog::refresh() {
    // 按 slot 顺序（近层优先）遍历：同名先到先得（近层胜出）；同层先到者胜
    // （rank 高的 slot 在前）。任一 provider 失败 → partial 视图不缓存。
    std::map<std::string, Skill> merged;
    bool complete = true;
    for (const Slot& slot : providers_) {
        auto listed = slot.provider->list();
        if (!listed) {
            complete = false;
            continue;   // 健康层照常产出可用候选
        }
        for (Skill& s : *listed) {
            s.layer = slot.layer;
            s.provider_id = slot.provider_id;
            s.rank = slot.rank;
            merged.emplace(s.name, std::move(s));   // 先到先得 = 近层/rank 决胜
        }
    }
    Snapshot snap;
    snap.complete = complete;
    snap.visible.reserve(merged.size());
    for (auto& [_, s] : merged) snap.visible.push_back(std::move(s));
    std::sort(snap.visible.begin(), snap.visible.end(),
              [](const Skill& a, const Skill& b) { return a.name < b.name; });
    if (complete) cached_ = snap;   // 不完整目录绝不进缓存
    return snap;
}

Result<Skill> Catalog::get(const std::string_view name) const {
    if (!cached_.complete)
        return unexpected(err("skill:incomplete", "目录不完整，拒绝猜测式取用"));
    for (const Skill& s : cached_.visible) {
        if (s.name == name) return s;
    }
    return unexpected(err("skill:not-found", "技能不存在: " + std::string(name)));
}

std::vector<Skill> Catalog::model_view(const Snapshot& snap,
                                       const std::set<std::string>& restricted_tools) {
    std::vector<Skill> out;
    for (const Skill& s : snap.visible) {
        if (!s.model_invocable) continue;
        if (restricted_tools.count(s.name) != 0) continue;   // P02 联动：受限制工具的技能不进模型面
        out.push_back(Skill{s.name, s.description, s.when_to_use, true, true, Layer::Builtin, {}, 0});
    }
    return out;
}

std::vector<Skill> Catalog::user_view(const Snapshot& snap) {
    std::vector<Skill> out;
    for (const Skill& s : snap.visible) {
        if (!s.user_invocable) continue;
        out.push_back(s);   // 保留 layer/provider_id：用户面与审计需要来源
    }
    return out;
}

Result<std::vector<Skill>> StaticProvider::list() {
    return skills_;   // 无发现动作：恒成功（complete 由目录层据此判定）
}

Result<Skill> StaticProvider::get(const std::string_view name) {
    for (const auto& s : skills_) {
        if (s.name == name) return s;
    }
    return unexpected(err("skill:not-found", "skill not in static table"));
}

}   // namespace oly::skill
