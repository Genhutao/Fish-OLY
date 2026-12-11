// OLY · tier —— 归档分层器（docs/01-architecture.md）。
// 边界纪律（05 §8.1）：
//   PG 只做归档镜像与查询面——不在写关键路径、不在恢复路径、不是运行时真相。
//   tierer 在 writer 完成游标**之后**异步转投：滞后秒–分钟级；归档不可用只让
//   lag 增长与历史深查询降级，在线服务零影响（在线端永不等待 tierer）。
// 形态：caller-driven——宿主在归档线（预算表 archive=1，启用时）上按 interval
//   调 mirror()，不自起线程；测试/运维可手动 run_once()（同一条 pass 路径）。
// 游标：**按流**。mirrored_seq 随镜像推进；sink 侧 last_mirrored_seq(stream) 是
//   恢复源——重启后 sync_from_sink() 对齐游标，已镜像区间零重发（与 P14 同纪律）。
//   seq 域是流内的（0 起，与会话/进程流创世一致），跨流不可比：漏掉 stream 维度
//   会让第二个流的游标被第一个流的 seq 顶走，表现为"新流一条都不镜像"。
// 冷段：attach_cold_segment 上传段副本（blob 冷备，05 §8.2）；归档线每轮
//   也会驱动 mirror_cold_segments()，源的 cold_segments 空则该路为空操作。
#pragma once

#include "oly/core/result.hpp"
#include "oly/events/envelope.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::tier {

// 流的归档标识（PG events.stream 列 / 文件行第二列）= events::stream_key
// （kind 数字 + ':' + id 十六进制）。格式的唯一属主在 events：归档键、复制键、
// 进程流观测键共用一份，生成与解析同源。本模块不再自带同名函数——它会让
// "stream_key(e.stream)" 这类未限定调用同时命中两个声明（ADL 引入 events 那份）。

// 镜像行（PG events 表一行；05 §8.2 表草案的字段裁剪版）。
struct MirrorRow {
    uint64_t seq = 0;            // 流内 seq（与段文件一致——对账键）
    std::string stream;          // 流标识（stream_key 形态）
    std::string type;            // 事件类型
    uint64_t ts_ms = 0;          // 事件时间戳（信息性；seq 是权威序）
    std::string payload;         // envelope 原文（编码后字节的安全文本化）
};

// 归档 sink 接口（换型点：真实 libpq 连接池 / 文件）。
// commit 语义 = COPY 批次收口：成功即整批原子入档（游标可推进）；
// 失败即整批丢弃（游标不动，重试整批）。
class PgSink {
public:
    virtual ~PgSink() = default;

    // 批量 COPY：begin → copy（可多批数据）→ commit。三段间不得穿插其他批次。
    virtual Result<void> begin_copy() = 0;
    virtual Result<void> copy(std::span<const MirrorRow> rows) = 0;
    virtual Result<void> commit() = 0;

    // sink 侧游标：该流已入档的最大 seq（空 = 尚无）。重启续接的对齐源。
    virtual std::optional<uint64_t> last_mirrored_seq(std::string_view stream) const = 0;

    // 冷段副本（05 §8：blob 冷备）。name = 段文件名，bytes = 段原文。
    virtual Result<void> attach_cold_segment(std::string_view stream, std::string_view name,
                                             std::span<const std::byte> bytes) = 0;
};

// 段存储读面（对 logdb::SegmentStore 的最小耦合面——依赖函数而非类型，
// 换型存储引擎时 tierer 零改动）。
struct EventSource {
    // **持久**游标（"drain ≠ 已提交"纪律：只镜像 sync 收口之后的记录）
    std::function<std::optional<uint64_t>()> committed_seq;
    // 从 from_seq（含）读至多 limit 条
    std::function<Result<std::vector<events::EventEnvelope>>(uint64_t from,
                                                             std::size_t limit)>
        read_range;
    // 冷段枚举 + 读取（可选：空函数 = 跳过冷备路径）
    std::function<std::vector<std::pair<std::string, std::vector<std::byte>>>()> cold_segments;
};

struct TiererOptions {
    std::size_t batch_rows = 512;    // 每次镜像的最大行数（批量 COPY 摊销）
    uint64_t min_lag_to_run = 1;     // lag ≥ 此值才起批（闲时驱动的怠速阈值）
};

class Tierer {
public:
    // stream = 归档标识（sink 游标键，与 MirrorRow::stream 逐字相同）
    Tierer(EventSource src, PgSink& sink, std::string stream,
           TiererOptions opts = {});

    // 镜像一轮：持久游标之后的未镜像记录 → 批量 COPY → 推进游标。
    // 返回本轮镜像行数；sink 失败 → 游标不动（lag 自然增长，重试整批）。
    // 首轮自动 sync_from_sink()（恢复语义内联——调用方无须区分冷/热启动）。
    Result<std::size_t> mirror();

    // 冷段上传一轮：source 枚举的段 → attach_cold_segment。
    // 返回上传段数；无冷段面（source.cold_segments 空）恒 0。
    // 任一上传失败显式返回错误（不吞成"没有冷段"）；同名段由 sink 幂等覆盖。
    Result<std::size_t> mirror_cold_segments();

    // tier lag（05 §8.4 监控面）：未镜像的记录数；无记录 = 0。
    uint64_t lag() const noexcept;
    std::optional<uint64_t> mirrored_seq() const noexcept { return mirrored_; }
    uint64_t cold_uploaded() const noexcept { return cold_uploaded_; }
    const std::string& stream() const noexcept { return stream_; }

private:
    Result<void> sync_from_sink();

    EventSource src_;
    PgSink& sink_;
    std::string stream_;
    TiererOptions opts_;
    std::optional<uint64_t> mirrored_;       // 本地游标（与 sink 游标对齐后推进）
    std::size_t cold_uploaded_ = 0;          // 本实例成功上传的段数（累计，供状态读面）
};

}   // namespace oly::tier
