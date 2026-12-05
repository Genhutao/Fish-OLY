// OLY · relation —— 关系路派生索引（docs/05-memory.md）。
// 不引入重型图库进热路径（膨胀、小时级异步、撞 p99）——
//   关系路是 **可选派生索引**：SPO 三元组倒排，实体命中 → 候选条目。
// N2 纪律（派生索引可删可重建）：索引内容完全派生自候选册的 Fact 条目
//   （canonical "S|P|O" 文本，由 reflection 模块成文），rebuild() 对同一册
//   逐位重建同一索引（entries_ 指纹序遍历 + 实体字典 map 序）。
// 召回接入 = View::recall 的 CandidateProposer：命中只豁免相关性闸（与标签
//   同构的保底通道）+ base/1000 微调，不改五信号融合——黄金路径零影响
//   （不传 proposer 即关闭）。
// 查询侧实体抽取 = 字典最长匹配扫描（确定性）：查询文本逐位置尝试匹配
//   实体字典中的最长词条——不做分词（分词器是换型点，字典法零依赖且确定）。
#pragma once

#include "oly/memory/memory.hpp"

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace oly::relation {

// 事实条目的 canonical 成文（reflection 与本模块共享的格式契约）：
//   content = subject "|" predicate "|" object —— 三段均不得含 '|'。
// 返回空串 = 输入不合法（空段），调用方应跳过该事实（不成文不入册）。
std::string fact_text(std::string_view subject, std::string_view predicate,
                      std::string_view object);

// U3 显式别名表（同实体异名的确定性收敛）：
// 别名必须由常量声明，禁止运行期猜测——只认下表逐字精确匹配，不做前缀/模糊
// 匹配，不引入运行期学习或 LLM 推断；未登记别名原样返回。
struct AliasSpec {
    std::string_view alias;      // 异名
    std::string_view canonical;  // 规范实体名
};

inline constexpr AliasSpec kAliases[] = {
    {"北平", "北京"},   // 北京旧称（P35 失效链用例中的实体）
    {"魔都", "上海"},   // 上海别称（同用例中的实体）
};

// 实体名规范化：只按 kAliases 做精确匹配；未登记者原样返回。
// rebuild() 与 entities_in()/propose() 共用本函数 → 异名与规范名逐位同果；
// canonical "S|P|O" 文本本身不参与改写（memory 模块零改动）。
std::string normalize_entity(std::string_view entity);

// SPO 倒排索引（派生层，ADD-only 候选册之上的只读投影）。
class RelationIndex {
public:
    // 整册重建：遍历 View 候选册，EntryKind::Fact 且成文合法的条目按
    //   subject/object 双侧实体入倒排。指纹序遍历 + map 容器 → 同册同索引。
    void rebuild(const memory::View& view);

    // 查询实体抽取：规范实体 + 常量别名的最长匹配扫描；别名命中经
    //   normalize_entity() 转规范名。返回命中的规范实体（去重、map 序）。
    std::vector<std::string> entities_in(std::string_view query) const;

    // 关系路命中：查询命中实体的并集条目下标（升序、去重——确定性）。
    // 空 = 零命中（召回零影响）。
    std::vector<std::size_t> propose(std::string_view query) const;

    // View::recall 的候选闭包形态（&index 存活期须覆盖召回调用）。
    memory::View::CandidateProposer proposer() const;

    std::size_t total_postings() const noexcept { return total_; }
    std::size_t entity_count() const noexcept { return postings_.size(); }

private:
    // 实体 → 条目下标（升序）。map = 字典序确定遍历（N2 重建一致）。
    std::map<std::string, std::vector<std::size_t>> postings_;
    std::size_t total_ = 0;   // 倒排总条目数（观测用）
};

}   // namespace oly::relation
