// 记忆评测指标（A2/B3）：**评测与回归闸共用一份实现**。
//
// 为什么必须共用：P36 原先在 test_memory_quality.cpp 的匿名命名空间里自己写了一份
// score_queries。若新题型另写一份，两套口径必然漂移——"哪条算命中"一旦在两处不一致，
// 指标就失去可比性（memory.cpp 已为同类问题写过注释：两处各写一份必然漂移）。
//
// 口径约定（写死，不随调用方变）：
//   · recall@5：目标条是否出现在前 5；每查询计 0/1，取均值。
//   · MRR     ：目标条名次的倒数；每查询取 1/rank（未命中计 0），取均值。
//   · silence ：一组"应零召回"的查询中，实际有召回的比率（0 = 完全沉默）。
//
// 验收（docs/03-decisions.md A3）：把这里的 limit 从 5 改成 6 → P36 与新用例的断言同时变化，
// 证明真的是同一份实现，而不是两份长得像的复制。
#pragma once

#include "oly/core/id.hpp"
#include "oly/memory/memory.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace oly::test {

struct EvalQuery {
    std::string text;
    MemoryId target;
};

struct EvalScore {
    double recall5 = 0.0;
    double mrr = 0.0;
};

inline EvalScore score_queries(const memory::View& view, const PrincipalId persona,
                               std::span<const PrincipalId> room,
                               const std::vector<EvalQuery>& queries, const std::size_t at_seq) {
    if (queries.empty()) return {1.0, 1.0};
    std::size_t found = 0;
    double rr = 0.0;
    for (const auto& q : queries) {
        std::vector<memory::Recalled> hits;
        view.recall(persona, room, q.text, at_seq, 5, hits);
        for (std::size_t r = 0; r < hits.size(); ++r) {
            if (hits[r].id == q.target) {
                ++found;
                rr += 1.0 / static_cast<double>(r + 1);
                break;
            }
        }
    }
    const auto n = static_cast<double>(queries.size());
    return {static_cast<double>(found) / n, rr / n};
}

// 沉默率：查询本应零召回（问的是从未发生的事）却召回了的比例。
// 0 = 完全沉默；任何 > 0 都说明相关性闸漏了（N4：不该说的不说）。
inline double silence_rate(const memory::View& view, const PrincipalId persona,
                           std::span<const PrincipalId> room,
                           const std::vector<std::string>& queries, const std::size_t at_seq) {
    if (queries.empty()) return 0.0;
    std::size_t noisy = 0;
    for (const auto& q : queries) {
        std::vector<memory::Recalled> hits;
        view.recall(persona, room, q, at_seq, 5, hits);
        if (!hits.empty()) ++noisy;
    }
    return static_cast<double>(noisy) / static_cast<double>(queries.size());
}

}   // namespace oly::test
