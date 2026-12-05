// OLY · memory · 结构层（B1：结构 = 语法）
//
// 裁决（docs/05-memory.md）：结构不写成条目字段、不新增事件、不进指纹——
//   "类型"落在 Fact 条目的 canonical 文本 `S|P|O` 上，由**代码里的谓词词表**
//   声明元数据（基数/时态/宾语类），解析结果只在 View 发布期派生为只读索引。
//   理由：候选条目唯一持久载体是内容文本本身（指纹 = session ‖ sources ‖ content），
//   任何驻内存字段重启即丢，写回条目则破坏"删库重建逐位一致"（公理 A1/A2）。
//
// 语法契约与 relation 模块共用一份：`parse_fact_shape` 是 `relation::fact_text`
//   的逆运算。relation.cpp 不另起私有解析——两份实现必然漂移（memory.cpp:113
//   已吃过同类教训），故收敛到此处。
#pragma once

#include <cstdint>
#include <string_view>

namespace oly::memory {

// 宾语类别：只用于解释与查询算子，不改变 valid（§2.5）。
enum class ObjType : uint8_t {
    Entity = 0,    // 宾语是主体（关系）
    Time,          // 宾语是时点/时段（词表声明，不做自然语言时间解析）
    Literal,       // 宾语是字面量（属性值）
};

// 基数：single = 同一 (owner, persona, S, P) 只应有一个权威值 → 新事实必须取代旧条；
//       multi  = 多条并存（历史提及、承诺列表），**不得**取代。
enum class Cardinality : uint8_t { Single = 0, Multi };

// 时态：instant（事件，时刻由 observed_seq 承载）/ state（持续状态）/ interval（跨时段）。
// 只影响查询算子（如 latest 取 observed_seq 最大者），**不闭合 valid**——
// 闭合会让历史事件在 at_seq 之后"不存在"（§2.5 的关键辨析）。
enum class Temporality : uint8_t { Instant = 0, State, Interval };

// 谓词声明。词表是**代码常量**，不是配置：规则变更 → 全册重解析，不回写历史（A3）。
struct PredicateSpec {
    std::string_view name;
    Cardinality cardinality = Cardinality::Multi;
    Temporality temporal = Temporality::Instant;
    ObjType object_type = ObjType::Entity;
};

// 词表查询：未登记者返回 nullptr（调用方按"保守沿用旧语义"处理，见下）。
const PredicateSpec* predicate_spec(std::string_view name) noexcept;

// 是否应当对同 (S,P) 的既有事实做取代（cardinality = single 才取代）。
//
// **未登记谓词 → true（沿用旧语义）**。这不是偷懒，是兼容性裁决：
//   生产上已有的 LLM 事实谓词（如"喜欢"）一直按 (S,P) 取代运行，
//   若把未登记谓词默认改为"不取代"，会静默改变既有召回名次并让陈旧状态事实
//   长期污染召回（"漏取代"比"误取代"更难回收——历史提及丢了是考古损失，
//   状态事实不失效是当下的错误答案）。词表的职责因此是**显式豁免 multi**，
//   而不是重新发明默认值。
bool supersedes_by_cardinality(std::string_view predicate) noexcept;

// content 的结构解析结果：**不拥有**文本，视图指向调用方提供的存储
// （View 内为 entries_/overlays_，两者随 View 一起发布且不再变更）。
struct FactShape {
    std::string_view subject;
    std::string_view predicate;
    std::string_view object;
    ObjType otype = ObjType::Literal;
    bool parsed = false;   // false = 非 SPO 文本（Summary 的常态）或格式不合法
};

// 拆 canonical "S|P|O"：分隔符恰好两个、三段均非空，否则 parsed=false。
// 宁缺毋造歧义（三段以上/两段都不猜——猜错会产出"看似结构化"的假事实）。
FactShape parse_fact_shape(std::string_view content) noexcept;

}   // namespace oly::memory
