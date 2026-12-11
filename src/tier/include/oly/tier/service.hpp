// OLY · tier —— 归档服务：多流注册表 + 归档线（预算表 archive=1，启用时）。
// 谁在跑：tier 是**I/O 面**（网络 PG 或本地归档文件），不能借会话 loop（阻塞拍）、
// 不能借 api io（阻塞请求）、不能借 compute pool（其契约是"纯计算、不做 I/O"）、
// 也不该借 writer 车道（那条线只该跑 fsync，归档一慢就把提交一起拖下去）。
// 因此启用归档时固定 1 条归档线——装配期定容，不随流/请求增长（与 memory_writer、
// snapshot_writer 同形态）。
//
// 一致性：一次 pass 内逐流 mirror（sink 批次原子收口）；某流失败只记错并跳过，
// 不阻断其它流——一个坏 sink 不该让所有流的 lag 一起涨。注册表读快照后即可释放
// 锁：Entry 持 shared_ptr 持有的段存储，detach 不会让在途 mirror 悬垂。
#pragma once

#include "oly/tier/tier.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace oly::tier {

struct StreamStatus {
    std::string stream;
    std::optional<uint64_t> committed;   // 源的持久游标（空 = 尚无记录）
    std::optional<uint64_t> mirrored;    // sink 已入档游标
    uint64_t lag = 0;                    // 未镜像记录数
    uint64_t cold_uploaded = 0;          // 本实例累计成功上传的冷段数
};

class TierService {
public:
    struct Options {
        TiererOptions tierer{};
        uint32_t interval_ms = 1000;   // 归档线轮询间隔（0 = 不轮询，仅手动 run_once）
        bool autostart = false;        // 构造即起归档线（服务端装配形态）
    };

    explicit TierService(PgSink& sink, Options opt = {});
    ~TierService();
    TierService(const TierService&) = delete;
    TierService& operator=(const TierService&) = delete;

    // 登记一条流（stream 由调用方给出，须与 MirrorRow::stream 同源；用 stream_key()）。
    // 同键重复登记 = 替换（热重载/重新挂载同一流）。
    void attach(std::string stream, EventSource src);
    // 摘除：只从注册表移除；在途 pass 持有 Entry 的 shared_ptr，段存储由它保活。
    bool detach(std::string_view stream);

    // 一轮：所有已登记流各 mirror 一次。返回本轮镜像行数（失败流跳过并记错）。
    // 与归档线同一条路径（pass 互斥）——运维"手动追平"不需要另一套实现。
    std::size_t run_once();

    void start();          // 起归档线（幂等；interval_ms == 0 时无效）
    void stop() noexcept;  // 停归档线（在途 pass 跑完再 join）

    // 观测：每流游标/lag（缓存值，随 pass 刷新；不因一次 pass 阻塞读面）。
    std::vector<StreamStatus> status() const;
    std::string last_error() const;
    std::size_t streams() const noexcept;

private:
    struct Entry {
        std::string key;
        EventSource src;
        std::unique_ptr<Tierer> tierer;
    };

    void run_loop();
    void refresh_status(const std::vector<std::shared_ptr<Entry>>& pass);

    PgSink& sink_;
    Options opt_;

    // 锁序：pass_mu_ → mu_（run_once/refresh_status）。attach/detach 只取 mu_。
    mutable std::mutex pass_mu_;   // 序列化 pass（归档线 + 手动 run_once）
    mutable std::mutex mu_;        // 注册表 + 状态缓存
    std::map<std::string, std::shared_ptr<Entry>, std::less<>> entries_;
    std::map<std::string, StreamStatus, std::less<>> status_;

    mutable std::mutex err_mu_;
    std::string last_error_;

    std::mutex wait_mu_;
    std::condition_variable cv_;
    bool stopping_ = false;
    std::thread worker_;
};

}   // namespace oly::tier
