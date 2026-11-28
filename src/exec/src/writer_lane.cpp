#include "oly/exec/writer_lane.hpp"

namespace oly::exec {

WriterLane& default_writer_lane() {
    // 故意泄漏（log 基建同型）：进程退出期 writer 线不 join，退出路径安全
    static WriterLane* lane = new WriterLane(WriterLane::Options{});
    return *lane;
}

}   // namespace oly::exec
