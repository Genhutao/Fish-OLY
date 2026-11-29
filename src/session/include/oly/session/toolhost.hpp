// OLY · session/toolhost —— 工具宿主（P17 接线点；P15/P27 在此接，
//   docs/14 §3 M2-5/M2-7）。提案 §6 M2 行："P17 技能目录（工具宿主接线点）"。
//
// 职责（本批落地的最小闭环）：
//   · 声明面：宿主持有本轮可用工具声明（来源 = 部署清单 / P02 seam 工具注册；
//     宿主不发现、不执行——执行器是 M3 的换型点）；
//   · P17 目录门：挂了 skill::Catalog 时，目录快照必须 complete 才算就绪——
//     不完整目录绝不冒充完整目录（工具调用面宁缺毋假）；
//   · P15 闸：每 turn 一枚 ToolGate（流式喂回文、轮末裁决）——声明闸/格式闸/
//     轮末闸把"能进命令队列的调用"收窄成可判定集合，坏调用零入队；
//   · P27 缓存：只有 pure_readonly 可缓存；失效事件由调用方转发
//     （canon.switch / card_version / memory.reviewed / rollback / 工具升级）。
#pragma once

#include "oly/skill/skill.hpp"
#include "oly/tool/tool_gate.hpp"

#include <vector>

namespace oly::session {

class ToolHost {
public:
    // 宿主面声明注册（同 (name,version) 重复 = 覆盖声明——部署清单重载语义）
    void declare(tool::ToolDecl d);

    // P17 目录门（非拥有指针；生命周期由装配方保证）。非空时 tools_ready()
    // 要求缓存快照 complete。
    void attach_catalog(const skill::Catalog* c) { catalog_ = c; }

    // 就绪性：未挂目录 = 直接注册形态（声明即全部）；挂目录 = 快照必须完整。
    // 未就绪 → 闸不启用（回文不裁决、调用零入队——工具面整体退避）。
    bool tools_ready() const noexcept;
    bool has_decls() const noexcept { return !decls_.empty(); }
    const std::vector<tool::ToolDecl>& decls() const noexcept { return decls_; }

    // P15：每 turn 一枚闸（流式喂回文；finish_turn 幂等）
    tool::ToolGate begin_turn() const;

    // P27：只读结果缓存面（执行器接线点：命中免调用；写类永不缓存）。
    // cache_put 是唯一写入口——按声明裁决 cacheable，写类拒绝（宁可不中，
    // 不可脏读）；返回 false = 该工具不可缓存。
    tool::ToolCache& cache() noexcept { return cache_; }
    bool cache_put(const tool::ToolDecl& d, const tool::CacheKey& key, tool::CacheEntry entry,
                   std::uint64_t now_ms) {
        if (!tool::ToolCache::cacheable(d)) return false;
        cache_.put(key, std::move(entry), now_ms);
        return true;
    }

private:
    std::vector<tool::ToolDecl> decls_;
    const skill::Catalog* catalog_ = nullptr;
    tool::ToolCache cache_{64, 60'000};
};

}   // namespace oly::session
