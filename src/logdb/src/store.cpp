#include "oly/logdb/store.hpp"

#include "file_sync.hpp"
#include "oly/core/hash.hpp"
#include "oly/log/log.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace oly::logdb {

// P6：fsync 失败（磁盘满/IO 错误）意味着「已持久」的承诺破裂，必须上抛而非静默。
Result<void> detail::sync_file(std::FILE* f) {
    if (std::fflush(f) != 0 || std::ferror(f) != 0) {
        return unexpected(err("logdb:io", "fflush failed"));
    }
#ifdef _WIN32
    if (_commit(_fileno(f)) != 0) return unexpected(err("logdb:io", "commit failed"));
#else
    if (::fsync(::fileno(f)) != 0) return unexpected(err("logdb:io", "fsync failed"));
#endif
    return {};
}

using detail::sync_file;

namespace {

constexpr char kMagic[8] = {'O', 'L', 'Y', 'S', 'E', 'G', '1', '\0'};
constexpr uint16_t kFormatVer = 1;
constexpr std::size_t kHeaderSize = 8 + 2 + 1 + 16 + 8 + 4;   // magic+ver+kind+id+start+crc
// read_segments 的"无需 seek"哨兵（文件位置已由 open_segment_checked 落在段头之后）
constexpr std::uintmax_t kNoSeek = ~std::uintmax_t{0};

std::filesystem::path seg_path(const std::filesystem::path& dir, const uint32_t index) {
    char name[32];   // "seg-" + 8 位序号 + ".log" + NUL；缓冲必须完整容纳（曾因 16 字节截断成 .lo）
    std::snprintf(name, sizeof(name), "seg-%08u.log", index);
    return dir / name;
}

uint32_t read_file_index(const std::filesystem::path& p) {
    const auto stem = p.stem().string();   // "seg-00000042"
    uint32_t v = 0;
    if (stem.size() == 12 && stem.starts_with("seg-")) {
        std::from_chars(stem.data() + 4, stem.data() + 12, v);
    }
    return v;
}

struct SegCloser {
    void operator()(std::FILE* f) const noexcept {
        if (f != nullptr) std::fclose(f);
    }
};

struct CheckedSeg {
    std::FILE* f = nullptr;
    uint64_t start_seq = 0;
};

// 打开段文件并校验段头（magic / 版本 / 流清单 / CRC），回填段起始 seq。
// 成功时 f 非空、所有权移交调用方；open() 与 read_range() 共用（05 §2 段头契约唯一）。
Result<CheckedSeg> open_segment_checked(const std::filesystem::path& path,
                                        const events::StreamRef& stream) {
    CheckedSeg out;
    std::unique_ptr<std::FILE, SegCloser> f(std::fopen(path.string().c_str(), "rb"));
    if (f == nullptr) return unexpected(err("logdb:io", "cannot open segment: " + path.string()));

    std::vector<std::byte> hbuf(kHeaderSize);
    if (std::fread(hbuf.data(), 1, hbuf.size(), f.get()) != hbuf.size()) {
        return unexpected(err("logdb:corrupt", "truncated segment header"));
    }
    codec::Decoder hd(hbuf);
    if (std::memcmp(hd.raw(8).data(), kMagic, 8) != 0) {
        return unexpected(err("logdb:corrupt", "bad segment magic: " + path.string()));
    }
    if (hd.u16() != kFormatVer) return unexpected(err("logdb:corrupt", "unsupported format version"));
    if (static_cast<events::StreamKind>(hd.u8()) != stream.kind) {
        return unexpected(err("logdb:corrupt", "segment kind mismatch"));
    }
    if (hd.ulid() != stream.id) return unexpected(err("logdb:corrupt", "segment stream mismatch"));
    out.start_seq = hd.u64();
    const uint32_t stored_crc = hd.u32();
    codec::Encoder hb;
    hb.raw(std::span<const std::byte>(hbuf).first(kHeaderSize - 4));
    if (crc32c(hb.span()) != stored_crc) return unexpected(err("logdb:corrupt", "header crc mismatch"));

    out.f = f.release();
    return out;
}

Result<std::vector<std::filesystem::path>> list_segments_checked(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> segs;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(dir, ec);
         !ec && it != std::filesystem::directory_iterator{}; it.increment(ec)) {
        if (it->path().extension() == ".log" && it->is_regular_file(ec)) segs.push_back(it->path());
    }
    if (ec) return unexpected(err("logdb:io", "list segments: " + ec.message()));
    std::sort(segs.begin(), segs.end(), [](const auto& a, const auto& b) {
        return read_file_index(a) < read_file_index(b);
    });
    return segs;
}

std::vector<std::filesystem::path> list_segments(const std::filesystem::path& dir) {
    auto paths = list_segments_checked(dir);
    return paths ? std::move(*paths) : std::vector<std::filesystem::path>{};
}

struct ChainHead {
    uint64_t start_seq = 0;
    uint64_t last_seq = 0;
    ContentId prev_hash;
    uint32_t last_index = 0;
};

// 前置声明：批次读取定义在本文件后部（open() 的续链扫描先于此使用）
using BatchRecords = std::optional<std::vector<std::vector<std::byte>>>;
Result<BatchRecords> read_batch_records(std::FILE* f);

// 扫描既有段重建链头（05 §6 启动路径）：全链校验，任何损坏即拒——
// 写端不跨损坏续写（残批丢弃/截尾修复属恢复矩阵，交由运维显式决策）。
Result<std::optional<ChainHead>> scan_existing(const std::vector<std::filesystem::path>& segs,
                                               const events::StreamRef& stream) {
    if (segs.empty()) return std::optional<ChainHead>{};   // 全新流

    ChainHead h;
    ContentId prev = events::genesis_prev_hash;
    uint64_t expect = 0;
    bool first = true;
    for (const auto& path : segs) {
        auto seg = open_segment_checked(path, stream);
        if (!seg) return unexpected(seg.error());
        std::unique_ptr<std::FILE, SegCloser> f(seg.value().f);
        if (first) {
            h.start_seq = seg.value().start_seq;
            expect = h.start_seq;
            first = false;
        } else if (seg.value().start_seq != expect) {
            return unexpected(err("logdb:corrupt", "segment start discontinuity at " + path.string()));
        }
        while (true) {
            auto batch = read_batch_records(f.get());
            if (!batch) return unexpected(batch.error());
            if (!batch.value().has_value()) break;   // 干净 EOF，进下一段
            for (const auto& wire : batch.value().value()) {
                auto env = events::decode_envelope(wire);
                if (!env) return unexpected(env.error());
                if (env.value().seq != expect || env.value().prev_hash != prev) {
                    return unexpected(err("logdb:corrupt", "chain/seq discontinuity at seq " +
                                                                 std::to_string(expect)));
                }
                prev = env.value().hash;
                h.last_seq = expect++;
            }
        }
    }
    h.prev_hash = prev;
    h.last_index = read_file_index(segs.back());
    return h;
}

codec::Encoder header_bytes(const events::StreamRef& stream, const uint64_t seg_start_seq) {
    codec::Encoder e;
    e.raw({reinterpret_cast<const std::byte*>(kMagic), 8});
    e.u16(kFormatVer);
    e.u8(static_cast<uint8_t>(stream.kind));
    e.ulid(stream.id);
    e.u64(seg_start_seq);
    return e;
}

// 读一个批次的记录字节（含长度前缀的原始区域），返回按条拆分后的 wire 列表。
// 干净 EOF → 空 optional；任何截断/损坏 → 错误（05 §6：残批整体丢弃语义）。
using BatchRecords = std::optional<std::vector<std::vector<std::byte>>>;
Result<BatchRecords> read_batch_records(std::FILE* f) {
    uint8_t fixed[12];   // count(u32) + first_seq(u64)
    const std::size_t n = std::fread(fixed, 1, sizeof(fixed), f);
    if (n == 0) return BatchRecords{};
    if (n != sizeof(fixed)) return unexpected(err("logdb:truncated", "truncated batch header"));

    codec::Decoder head({reinterpret_cast<const std::byte*>(fixed), sizeof(fixed)});
    const uint32_t count = head.u32();
    (void)head.u64();   // first_seq：读端以流级连续性校验为准

    std::vector<std::byte> region;   // 记录原始区域（长度前缀 + envelope），CRC 对象
    region.reserve(count * 96 + 16);
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t lenbuf[4];
        if (std::fread(lenbuf, 1, 4, f) != 4) return unexpected(err("logdb:truncated", "truncated record length"));
        codec::Decoder ld({reinterpret_cast<const std::byte*>(lenbuf), 4});
        const uint32_t len = ld.u32();
        const auto at = region.size();
        region.resize(at + 4 + len);
        std::memcpy(region.data() + at, lenbuf, 4);
        if (len != 0 && std::fread(region.data() + at + 4, 1, len, f) != len) {
            return unexpected(err("logdb:truncated", "truncated record body"));
        }
    }

    uint8_t crcbuf[4];
    if (std::fread(crcbuf, 1, 4, f) != 4) return unexpected(err("logdb:truncated", "truncated crc"));
    codec::Decoder cd({reinterpret_cast<const std::byte*>(crcbuf), 4});
    if (crc32c(region) != cd.u32()) return unexpected(err("logdb:corrupt", "batch crc mismatch"));

    codec::Decoder rd(region);
    std::vector<std::vector<std::byte>> records;
    records.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t len = rd.u32();
        const auto wire = rd.raw(len);
        if (!rd.ok()) return unexpected(err("logdb:corrupt", "record framing broken"));
        records.emplace_back(wire.begin(), wire.end());
    }
    return records;
}

}   // namespace

void SegmentStore::FileCloser::operator()(std::FILE* f) const noexcept {
    if (f != nullptr) std::fclose(f);
}

Result<SegmentStore> SegmentStore::open(const std::filesystem::path& dir,
                                        const events::StreamRef stream,
                                        const uint64_t start_seq,
                                        const StoreOptions options) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return unexpected(err("logdb:io", ec.message()));

    SegmentStore s;
    s.dir_ = dir;
    s.stream_ = stream;
    s.opts_ = options;

    // 既有段 → 续链（05 §6：启动重放的前提；调用方传 start_seq 必须与流创世一致）
    auto paths = list_segments_checked(dir);
    if (!paths) return unexpected(paths.error());
    auto scan = scan_existing(*paths, stream);
    if (!scan) return unexpected(scan.error());
    if (scan.value().has_value()) {
        const auto& h = scan.value().value();
        if (start_seq != h.start_seq) {
            return unexpected(err("logdb:seq-mismatch",
                                  "stream exists with start_seq " + std::to_string(h.start_seq) +
                                      ", caller passed " + std::to_string(start_seq)));
        }
        s.start_seq_ = h.start_seq;
        s.head_seq_ = h.last_seq + 1;
        s.prev_hash_ = h.prev_hash;
        s.committed_ = h.last_seq;
        s.cur_index_ = h.last_index;   // 后续滚动从下一序号起
    } else {
        s.start_seq_ = start_seq;
        s.head_seq_ = start_seq;
    }
    // E2.5：重建批次边界索引（派生层；失败即拒——索引损坏不应静默降级为全扫描）
    if (auto r = s.build_index(); !r) return unexpected(r.error());
    // 兼容游标：可读尾部不证明旧进程实际收口。要求此证据的调用方应先 sync_recovered_prefix()。
    s.publish_cursors();
    s.durable_proj_.store(s.committed_.has_value() ? *s.committed_ : kNoSeq,
                          std::memory_order_release);
    return s;
}

Result<void> SegmentStore::roll_segment(const uint64_t seg_start_seq) {
    const bool first = cur_ == nullptr;
    // 组末只会同步当前文件；滚段前必须收口仍未覆盖的旧段。
    if (!first && opts_.fsync_on_commit && durable_seq() != committed_) {
        if (auto r = sync(); !r) return r;
    }
    cur_.reset();
    ++cur_index_;
    const auto path = seg_path(dir_, cur_index_);
    cur_.reset(std::fopen(path.string().c_str(), "wb"));
    if (cur_ == nullptr) return unexpected(err("logdb:io", "cannot create segment: " + path.string()));

    OLY_LOG_DEBUG(logdb, "logdb roll index={} start_seq={} first={}", cur_index_,
                  seg_start_seq, first);

    auto head = header_bytes(stream_, seg_start_seq);
    const auto body = std::move(head).take();
    codec::Encoder full;
    full.raw(body);
    full.u32(crc32c(body));
    const auto bytes = std::move(full).take();
    if (std::fwrite(bytes.data(), 1, bytes.size(), cur_.get()) != bytes.size()) {
        return unexpected(err("logdb:io", "short write on segment header"));
    }
    cur_bytes_ = bytes.size();
    return {};
}

Result<void> SegmentStore::append(const std::span<events::EventEnvelope> batch) {
    if (auto r = write_batch(batch, /*page_flush=*/true); !r) return r;
    return sync();
}

Result<void> SegmentStore::write_batch(const std::span<events::EventEnvelope> batch,
                                       const bool page_flush) {
    if (batch.empty()) return {};

    // 1) 只读校验：seq 连续（04 §3 无空洞；seq==0 表示由存储分配）
    uint64_t expected = head_seq_;
    for (const auto& env : batch) {
        const uint64_t s = (env.seq == 0) ? expected : env.seq;
        if (s != expected) {
            return unexpected(err("logdb:seq-mismatch",
                                  "expected seq " + std::to_string(expected) + ", got " +
                                      std::to_string(s) + " (batch size " +
                                      std::to_string(batch.size()) + ", first seq " +
                                      std::to_string(batch.front().seq) + ", last seq " +
                                      std::to_string(batch.back().seq) + ")"));
        }
        ++expected;
    }

    // 2) 编码 + 接链（链由本存储属主管理：prev 取内部游标，写前 seal——05 §6）。
    //    链头推进推迟到落盘成功之后（见 write_sealed 的 new_head）。
    std::vector<std::vector<std::byte>> wires;
    wires.reserve(batch.size());
    ContentId head = prev_hash_;
    const ContentId anchor = prev_hash_;
    uint64_t seq = head_seq_;
    for (auto& env : batch) {
        env.seq = seq++;
        env.prev_hash = head;
        // seal() 与 encode_envelope() 必须共用一份 canonical 编码——
        // 批量写每条省一次全字段编码（hash 链语义不变）。
        std::vector<std::byte> canonical;
        events::seal_with_canonical(env, canonical);
        head = env.hash;
        wires.push_back(encode_envelope(env, canonical));
    }
    return write_sealed(head_seq_, anchor, head, batch, std::move(wires), page_flush);
}

Result<void> SegmentStore::append_replicated(std::span<events::EventEnvelope> batch,
                                            bool fsync_tail) {
    if (batch.empty()) return {};

    // 1) 只读校验：seq 必须**显式**连续。这里不接受"seq==0 表示由存储分配"——
    //    复制里没有"本地补一条"这回事：对端少送一条必须是错误，不能是新记录。
    uint64_t expected = head_seq_;
    for (const auto& env : batch) {
        if (env.seq != expected) {
            return unexpected(err("replica:seq-mismatch",
                                  "expected seq " + std::to_string(expected) + ", got " +
                                      std::to_string(env.seq)));
        }
        ++expected;
    }

    // 2) 逐条验证 + 组帧：prev_hash 必须接上本地链头，hash 必须与规范字节一致。
    //    decode_envelope 已验一回 hash；这里再验一次是防"绕过解码的内存注入"
    //    （同进程内直接把解好的 envelope 递进来时，链的自洽性只有这一步在管）。
    std::vector<std::vector<std::byte>> wires;
    wires.reserve(batch.size());
    ContentId prev = prev_hash_;
    for (const auto& env : batch) {
        if (!(env.prev_hash == prev)) {
            return unexpected(err("replica:chain-mismatch",
                                  "prev_hash does not continue local chain at seq " +
                                      std::to_string(env.seq)));
        }
        events::EventEnvelope tmp = env;
        std::vector<std::byte> canonical;
        events::seal_with_canonical(tmp, canonical);
        if (!(tmp.hash == env.hash)) {
            return unexpected(err("replica:hash-mismatch",
                                  "sealed hash differs from record at seq " +
                                      std::to_string(env.seq)));
        }
        prev = env.hash;
        wires.push_back(encode_envelope(env, canonical));
    }

    if (auto r = write_sealed(head_seq_, prev_hash_, prev, batch, std::move(wires),
                              /*page_flush=*/true);
        !r) {
        return r;
    }
    // 回执语义由调用方选定：fsync_tail=false → 只到页缓存（复制收包，持久由复制线推进）。
    if (fsync_tail) return sync();
    return {};
}

Result<void> SegmentStore::write_sealed(const uint64_t first_seq, const ContentId& anchor,
                                        const ContentId& new_head,
                                        const std::span<const events::EventEnvelope> batch,
                                        std::vector<std::vector<std::byte>> wires,
                                        const bool page_flush) {
    if (batch.empty()) return {};

    // 批次尺寸（用实际 wire 长度：已编码完，不必再上界估算）→ 必要时滚动。
    // 滚动失败不触碰任何链状态，写路径保持原子。
    std::uintmax_t batch_bytes = 16;   // count(u32) + first_seq(u64) + crc(u32)
    for (const auto& w : wires) batch_bytes += 4 + w.size();
    if (cur_ == nullptr) {
        if (auto r = roll_segment(first_seq); !r) return r;
    } else if (cur_bytes_ + batch_bytes > opts_.max_segment_bytes) {
        if (auto r = roll_segment(first_seq); !r) return r;
    }

    // E2.5：先记批次边界（偏移 = 当前段已写字节数；锚点 = 写前链头）
    const std::uintmax_t batch_off = cur_bytes_;

    codec::Encoder recs;
    for (const auto& w : wires) {
        recs.u32(static_cast<uint32_t>(w.size()));
        recs.raw(w);
    }
    const auto records = std::move(recs).take();

    codec::Encoder frame;
    frame.u32(static_cast<uint32_t>(batch.size()));
    frame.u64(first_seq);
    frame.raw(records);
    frame.u32(crc32c(records));
    const auto out = std::move(frame).take();

    // 落盘（两段式：page_flush=fflush 页缓存；fsync 由 sync() 收口）
    if (std::fwrite(out.data(), 1, out.size(), cur_.get()) != out.size()) {
        return unexpected(err("logdb:io", "short write on batch"));
    }
    if (page_flush && (std::fflush(cur_.get()) != 0 || std::ferror(cur_.get()) != 0)) {
        return unexpected(err("logdb:io", "fflush failed on batch"));
    }
    cur_bytes_ += out.size();

    // 落盘成功后才接链/推游标：失败不留下"链头已前进、盘上无记录"的半状态。
    prev_hash_ = new_head;
    head_seq_ = first_seq + batch.size();
    committed_ = head_seq_ - 1;   // 游标推进 = 数据在页缓存可见；持久由 sync() 收口
    // 跨线程读面：先发布游标再入索引（读侧以 committed 为上界，不会读到
    // "已可见但未入索引"的批——入索引紧随其后，落后也只影响 seek 快路径）。
    publish_cursors();
    // E2.5：批次边界入索引（与落盘同序；写入失败不推进，索引不出现幽灵批）
    {
        const std::unique_lock lk(*index_mu_);
        index_.push_back(BatchIndex{first_seq, cur_index_, batch_off, anchor});
    }
    return {};
}

Result<void> SegmentStore::sync() {
    if (cur_ == nullptr) return {};
    const auto fl = [this]() -> Result<void> {
        if (opts_.fsync_on_commit) return sync_file(cur_.get());
        std::fflush(cur_.get());   // 未启用 fsync：仅页缓存可见（压测/易失场景）
        return {};
    };
    if (auto r = fl(); !r) return r;
    // 持久游标推进：只有收口成功的记录才允许归档镜像消费。
    durable_proj_.store(committed_.has_value() ? *committed_ : kNoSeq,
                        std::memory_order_release);
    return {};
}

Result<void> SegmentStore::sync_recovered_prefix() {
    if (!opts_.fsync_on_commit || cur_ != nullptr) {
        return unexpected(err("logdb:recovery-sync", "requires fsync and exclusive startup"));
    }
    const auto paths = list_segments_checked(dir_);
    if (!paths) return unexpected(paths.error());
    const auto scan = scan_existing(*paths, stream_);
    if (!scan) return unexpected(scan.error());
    const auto& chain = *scan;
    if (chain.has_value() != committed_.has_value() ||
        (chain && (chain->start_seq != start_seq_ || chain->last_seq != *committed_ ||
                   chain->prev_hash != prev_hash_ || chain->last_index != cur_index_))) {
        return unexpected(err("logdb:recovery-sync", "validated prefix changed after open"));
    }
    for (const auto& path : *paths) {
        // Windows 同步需要可写句柄。打开已有文件，不截断、不写入内容。
        std::unique_ptr<std::FILE, FileCloser> file(std::fopen(path.string().c_str(), "r+b"));
        if (!file) return unexpected(err("logdb:io", "cannot sync segment: " + path.string()));
        if (auto r = sync_file(file.get()); !r) return r;
    }
    return {};
}

Result<std::vector<events::EventEnvelope>> SegmentStore::read_range(const uint64_t from_seq,
                                                                    const std::size_t limit) const {
    // E2.5 段索引快路径：from_seq 落在某个批次边界之后 → 直接 seek 到该批次，
    // 跳过前置全链解码。链校验从索引锚点（该批首条的 prev_hash）起算——锚点在
    // 建立索引时已由全链校验确认，因此跳过的前缀不是"未验证"，而是"曾验证且不可变"。
    // 索引快照在锁内只取一条锚点（拷贝出锁），磁盘读取不持锁——写者的 push_back
    // 只被这一瞬阻塞，而不是整整一次读盘。
    std::optional<BatchIndex> anchor;
    {
        const std::shared_lock lk(*index_mu_);
        if (!index_.empty() && from_seq > start_seq_) {
            const auto it = std::upper_bound(
                index_.begin(), index_.end(), from_seq,
                [](const uint64_t v, const BatchIndex& e) { return v < e.first_seq; });
            if (it != index_.begin()) anchor = *(it - 1);
        }
    }
    if (anchor.has_value()) {
        return read_segments(false, anchor->seg, anchor->offset, anchor->first_seq,
                             anchor->prev_hash, from_seq, limit);
    }
    // 冷路径（索引空/从头读）：创世锚点起全链校验
    return read_segments(true, 0, kNoSeek, start_seq_, events::genesis_prev_hash, from_seq, limit);
}

Result<SegmentStore::TailRead> SegmentStore::read_tail(const uint64_t before_seq,
                                                       const std::size_t limit,
                                                       const std::string_view type_filter,
                                                       const std::size_t record_budget) const {
    TailRead out;
    if (limit == 0) return out;
    const std::size_t budget = record_budget != 0 ? record_budget :
        std::min<std::size_t>(std::min<std::size_t>(limit, 10'000) * 32, 10'000);

    // 建索引只发生在打开时；此后条目只追加。先确定尾部起点，之后逐批拷锚出锁。
    std::size_t i;
    {
        const std::shared_lock lk(*index_mu_);
        const auto it = std::lower_bound(index_.begin(), index_.end(), before_seq,
                                         [](const BatchIndex& e, const uint64_t v) {
                                             return e.first_seq < v;
                                         });
        if (it == index_.begin()) return out;
        i = static_cast<std::size_t>(it - index_.begin()) - 1;
    }

    const auto segs = list_segments(dir_);
    std::unique_ptr<std::FILE, FileCloser> f;   // 当前段（同段连续批复用，免逐批 open+校头）
    uint32_t seg_no = std::numeric_limits<uint32_t>::max();
    std::size_t decoded = 0;
    std::vector<events::EventEnvelope> batch_env;
    for (;;) {
        BatchIndex bi;
        {
            const std::shared_lock lk(*index_mu_);
            bi = index_[i];
        }
        if (f == nullptr || bi.seg != seg_no) {
            const auto sit = std::find_if(segs.begin(), segs.end(), [&](const auto& p) {
                return read_file_index(p) == bi.seg;
            });
            if (sit == segs.end()) break;   // 段已滚出（归档/清理）：尾窗到此为止
            auto seg = open_segment_checked(*sit, stream_);
            if (!seg) return unexpected(seg.error());
            f.reset(seg.value().f);
            seg_no = bi.seg;
        }
        if (std::fseek(f.get(), static_cast<long>(bi.offset), SEEK_SET) != 0) {
            return unexpected(err("logdb:io", "seek to batch failed"));
        }
        auto batch = read_batch_records(f.get());
        if (!batch) return unexpected(batch.error());
        if (!batch.value().has_value()) break;   // 该批已不可读（截断/滚出）：止于完好前缀

        // 批内逐条校验（seq 递增 + prev_hash 相接）；批首锚点来自索引（建索引时
        // 已全链校验），因此跳过的前缀是"曾验证且不可变"，不是未验证。
        ContentId prev = bi.prev_hash;
        uint64_t expect = bi.first_seq;
        batch_env.clear();
        for (const auto& wire : batch.value().value()) {
            auto env = events::decode_envelope(wire);
            if (!env) return unexpected(env.error());
            if (env.value().seq != expect || env.value().prev_hash != prev) {
                return unexpected(err("logdb:corrupt", "chain/seq discontinuity at seq " +
                                                           std::to_string(expect)));
            }
            prev = env.value().hash;
            ++expect;
            batch_env.push_back(std::move(env.value()));
        }
        decoded += batch_env.size();
        // 倒序收集（越后越新）：收满 limit 后截断，最后整体反转即升序窗口。
        for (auto rit = batch_env.rbegin(); rit != batch_env.rend(); ++rit) {
            if (rit->seq >= before_seq) continue;
            if (!type_filter.empty() && rit->type != type_filter) continue;
            out.events.push_back(std::move(*rit));
        }
        if (out.events.size() >= limit) {
            out.events.resize(limit);
            break;
        }
        if (i == 0) break;
        if (decoded >= budget) {
            out.truncated = true;   // 预算耗尽 ≠ 没有更多：调用方自行决定兜底
            break;
        }
        --i;
    }
    std::reverse(out.events.begin(), out.events.end());
    return out;
}

Result<void> SegmentStore::build_index() {
    // 派生层（N2 可重建）：按批头重建边界索引。每批只解码首条取链锚点，
    // 不重复解码全量记录（O(批次) 而非 O(记录) 的解码成本）。
    // open() 期单线程调用，但重建也可能是运维动作 → 独占写锁保护。
    std::vector<BatchIndex> built;
    const auto segs = list_segments(dir_);
    uint64_t expect_seq = start_seq_;
    for (std::size_t si = 0; si < segs.size(); ++si) {
        auto seg = open_segment_checked(segs[si], stream_);
        if (!seg) return unexpected(seg.error());
        const std::unique_ptr<std::FILE, FileCloser> f(seg.value().f);
        for (;;) {
            const long off = std::ftell(f.get());
            if (off < 0) return unexpected(err("logdb:io", "ftell failed"));
            auto batch = read_batch_records(f.get());
            if (!batch) break;                  // 末尾残批：索引止于完好前缀（读路径同样容忍）
            if (!batch.value().has_value()) break;   // 干净 EOF
            const auto& wires = batch.value().value();
            if (wires.empty()) continue;
            auto first = events::decode_envelope(wires.front());
            if (!first) return unexpected(first.error());
            if (first.value().seq != expect_seq) {
                return unexpected(err("logdb:corrupt", "index seq discontinuity at seq " +
                                                           std::to_string(expect_seq)));
            }
            built.push_back(BatchIndex{first.value().seq, read_file_index(segs[si]),
                                       static_cast<std::uintmax_t>(off), first.value().prev_hash});
            expect_seq += static_cast<uint64_t>(wires.size());
        }
    }
    {
        const std::unique_lock lk(*index_mu_);
        index_ = std::move(built);
    }
    OLY_LOG_DEBUG(logdb, "logdb index built batches={} head={}", index_batches(), expect_seq);
    return {};
}

Result<std::vector<events::EventEnvelope>> SegmentStore::read_segments(
    const bool from_first_seg, const std::uint32_t seg_file_index, const std::uintmax_t offset,
    const uint64_t expect_start, const ContentId prev_start, const uint64_t from_seq,
    const std::size_t limit) const {
    ContentId prev = prev_start;
    uint64_t expect_seq = expect_start;
    std::vector<events::EventEnvelope> out;
    out.reserve(std::min(limit, std::size_t{64}));

    const auto segs = list_segments(dir_);
    std::size_t start_pos = 0;
    if (!from_first_seg) {
        const auto it = std::find_if(segs.begin(), segs.end(), [&](const auto& p) {
            return read_file_index(p) == seg_file_index;
        });
        if (it == segs.end()) return out;   // 段已不存在（归档/滚出）：按空结果返回
        start_pos = static_cast<std::size_t>(it - segs.begin());
    }
    for (std::size_t si = start_pos; si < segs.size(); ++si) {
        const auto& path = segs[si];
        auto seg = open_segment_checked(path, stream_);
        if (!seg) {
            // 末段容忍（与 P23 尾部断批同纪律）：滚动中的新段可能只写了半截段头，
            // 读侧与写侧并发时就会撞上。它不是"已封存数据损坏"，而是"尾部还没长好"——
            // 照样返回已读到的完好前缀；非末段仍是硬错误（中间缺段 = 真损坏）。
            if (si + 1 == segs.size()) {
                OLY_LOG_WARN(logdb, "logdb tail_segment_incomplete dir={} seg={}",
                             dir_.string(), path.string());
                break;
            }
            return unexpected(seg.error());
        }
        const std::unique_ptr<std::FILE, FileCloser> f(seg.value().f);
        if (si == start_pos && offset != kNoSeek) {
            if (std::fseek(f.get(), static_cast<long>(offset), SEEK_SET) != 0) {
                return unexpected(err("logdb:io", "seek to batch failed: " + path.string()));
            }
        }

        // 批次循环（末段允许尾部断批：shadow 半写/断电 → 截断读取 + WARN；
        // 非末段 = 链中断，硬错误）
        const bool is_last_seg = si + 1 == segs.size();
        while (out.size() < limit) {
            auto batch = read_batch_records(f.get());
            if (!batch) {
                // P23 容忍面：仅真截断（EOF 短读 = 半写）且在末段；CRC 不符 = 真损坏
                if (is_last_seg && batch.error().code == "logdb:truncated") {
                    OLY_LOG_WARN(logdb, "logdb torn_tail dir={} dropped_after_seq={}",
                                 dir_.string(), expect_seq - 1);
                    break;   // 完好前缀照常返回（尾部丢弃语义）
                }
                return unexpected(batch.error());
            }
            if (!batch.value().has_value()) break;   // 干净 EOF，进下一段

            for (const auto& wire : batch.value().value()) {
                auto env = events::decode_envelope(wire);
                if (!env) return unexpected(env.error());
                if (env.value().seq != expect_seq || env.value().prev_hash != prev) {
                    return unexpected(err("logdb:corrupt", "chain/seq discontinuity at seq " +
                                                             std::to_string(expect_seq)));
                }
                prev = env.value().hash;
                ++expect_seq;
                if (env.value().seq >= from_seq) {
                    out.push_back(std::move(env.value()));
                    if (out.size() >= limit) return out;
                }
            }
        }
    }
    return out;
}

}   // namespace oly::logdb
