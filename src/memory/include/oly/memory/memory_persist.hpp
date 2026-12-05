// OLY · memory —— 记忆册落盘（docs/04-engineering.md R10：启动加速，不是第二真相源）
//
// 为什么可以落盘：册是**事实流的确定性派生**（02 §5）。同一段历史重放必得同一册，
//   所以落盘只是一份"重算结果的缓存"，丢了/坏了就退回重放——绝不改变语义。
// 为什么值得落盘：挂驱动时要把整段历史折成窗口（每窗口一次 SHA-256 + 全文拷贝），
//   会话长、会话多时这是 O(总消息数) 的启动成本，而它是纯计算，没有新信息。
//
// 纪律（每条都对应一个真实的失败模式）：
//   ① 只存**候选册**，不存覆盖层：覆盖层来自 `memory.reviewed` 事实（可重放），
//      落盘会让"人工劳动"出现两份真相；
//   ② 文件自带内容哈希（body sha256），半写/损坏 → 视同没有（退回重放）；
//   ③ 指纹随条目一起存（32 字节）：加载时不必为每条重算 SHA-256。正确性由
//      "写读同一编解码 + 往返用例"保证，而不是靠运行时重算兜底；
//   ④ 覆盖判定用**条目自身的 observed_seq**（册里最大观测位点），不另存水位表：
//      多一份水位就多一份可能与册不一致的状态。会话最后一条消息的 seq ≤ 该位点
//      ⇒ 该会话（该 persona）已折完，可跳过整段重放。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/memory/memory.hpp"

#include <cstdint>
#include <filesystem>
#include <span>
#include <utility>
#include <vector>

namespace oly::memory {

// 一条落盘条目：指纹（内容寻址，等于 fingerprint(entry)）+ 条目本体。
// 用 pair 而不是独立结构：Store::export_entries / adopt 就是这个形态，
// 中间再包一层只会多一次拷贝。
using StoredEntry = std::pair<ContentId, LongTermEntry>;

struct MemDump {
    std::vector<StoredEntry> items;
    std::uint16_t ver = 1;
};

// 原子发布（tmp → rename）：半写崩溃只留 .tmp 孤儿，永不产生残缺 .bin。
Result<void> save_memory_dump(const std::filesystem::path& file,
                              std::span<const StoredEntry> items);

// 无文件 → nullopt（正常：首次启动）；损坏/版本超窗 → nullopt（退回重放）+ WARN。
Result<std::optional<MemDump>> load_memory_dump(const std::filesystem::path& file);

}   // namespace oly::memory
