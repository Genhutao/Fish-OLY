#include "oly/tier/file_sink.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>

namespace oly::tier {

namespace {

constexpr std::string_view kArchiveName = "events.jsonl";
constexpr std::size_t kReadChunk = 1u << 20;   // 启动扫描的读块（1MB）

std::string escape_field(const std::string_view v) {
    std::string out;
    out.reserve(v.size());
    for (const char c : v) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

// 目录名安全化：stream 键含 ':'，段名可能含路径分隔符（换型存储不该越出归档目录）。
std::string sanitize_path(const std::string_view v) {
    std::string out;
    out.reserve(v.size());
    for (const char c : v) {
        out.push_back((c == ':' || c == '/' || c == '\\') ? '_' : c);
    }
    return out;
}

// 一行 → (seq, stream)；非法 = 归档损坏（不静默跳过：游标会因此偏低而重投到坏档里）。
bool parse_head(const std::string_view line, uint64_t& seq, std::string& stream) {
    const auto t1 = line.find('\t');
    if (t1 == std::string_view::npos || t1 == 0) return false;
    const auto t2 = line.find('\t', t1 + 1);
    if (t2 == std::string_view::npos || t2 == t1 + 1) return false;
    const std::string seq_text{line.substr(0, t1)};
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(seq_text.c_str(), &end, 10);
    if (errno != 0 || end == seq_text.c_str() || *end != '\0') return false;
    stream.assign(line.substr(t1 + 1, t2 - t1 - 1));
    if (stream.find(':') == std::string::npos) return false;   // stream_key 形态
    seq = static_cast<uint64_t>(v);
    return true;
}

}   // namespace

void FileSink::Closer::operator()(std::FILE* f) const noexcept {
    if (f != nullptr) std::fclose(f);
}

Result<std::unique_ptr<FileSink>> FileSink::open(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return unexpected(err("tier:sink-io", ec.message()));
    const auto path = dir / std::string(kArchiveName);
    std::FILE* f = std::fopen(path.string().c_str(), "ab");
    if (f == nullptr) {
        return unexpected(err("tier:sink-io",
                              "cannot open " + path.string() + ": " + std::strerror(errno)));
    }
    auto sink = std::unique_ptr<FileSink>(new FileSink(f, path));
    if (auto r = sink->recover_cursors(); !r) return unexpected(r.error());
    return sink;
}

FileSink::~FileSink() = default;

Result<void> FileSink::recover_cursors() {
    std::FILE* in = std::fopen(path_.string().c_str(), "rb");
    if (in == nullptr) {
        return unexpected(err("tier:sink-io", "cannot read " + path_.string()));
    }
    std::unique_ptr<std::FILE, Closer> rd(in);
    std::string pending;               // 跨块残留（未见到 '\n' 的半行/半块）
    std::uintmax_t good_bytes = 0;     // 最后一条完整记录的字节边界
    std::uint64_t lines = 0;
    std::vector<char> chunk(kReadChunk);
    for (;;) {
        const std::size_t n = std::fread(chunk.data(), 1, chunk.size(), rd.get());
        if (n == 0) break;
        pending.append(chunk.data(), n);
        std::size_t start = 0;
        for (;;) {
            const auto nl = pending.find('\n', start);
            if (nl == std::string::npos) break;
            std::string_view line{pending.data() + start, nl - start};
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (!line.empty()) {
                uint64_t seq = 0;
                std::string stream;
                if (!parse_head(line, seq, stream)) {
                    return unexpected(err("tier:corrupt-record",
                                          "bad archive line at record " +
                                              std::to_string(lines + 1)));
                }
                auto it = cursors_.find(stream);
                if (it == cursors_.end() || seq > it->second) cursors_[stream] = seq;
                ++lines;
            }
            good_bytes += static_cast<std::uintmax_t>(nl - start + 1);
            start = nl + 1;
        }
        pending.erase(0, start);   // 未成行的尾巴留到下一块
        if (n < chunk.size()) break;
    }
    rows_ = lines;
    // 尾部半行（断电/ENOSPC）：截断到最后一条完整记录——否则下一次 append 会把它
    // 拼成一条永远解析不了的怪行，游标扫描从此失败。
    std::error_code ec;
    const auto size = std::filesystem::file_size(path_, ec);
    if (!ec && size > good_bytes) {
        std::fflush(f_.get());
        f_.reset();   // fclose：后续按新长度重开
        std::filesystem::resize_file(path_, good_bytes, ec);
        if (ec) return unexpected(err("tier:sink-io", "truncate torn tail: " + ec.message()));
        if (!reopen_append()) {
            return unexpected(err("tier:sink-io", "cannot reopen archive"));
        }
    }
    return {};
}

bool FileSink::reopen_append() {
    std::FILE* f = std::fopen(path_.string().c_str(), "ab");
    if (f == nullptr) return false;
    f_.reset(f);
    return true;
}

Result<void> FileSink::begin_copy() {
    const std::scoped_lock lk(mu_);
    if (in_copy_) return unexpected(err("tier:sink-state", "begin_copy while in copy"));
    in_copy_ = true;
    staged_.clear();
    return {};
}

Result<void> FileSink::copy(const std::span<const MirrorRow> rows) {
    const std::scoped_lock lk(mu_);
    if (!in_copy_) return unexpected(err("tier:sink-state", "copy without begin_copy"));
    staged_.insert(staged_.end(), rows.begin(), rows.end());
    return {};
}

Result<void> FileSink::commit() {
    const std::scoped_lock lk(mu_);
    if (!in_copy_) return unexpected(err("tier:sink-state", "commit without begin_copy"));
    in_copy_ = false;
    if (staged_.empty()) return {};

    std::string out;
    out.reserve(staged_.size() * 96);
    for (const auto& r : staged_) {
        out += std::to_string(r.seq);
        out.push_back('\t');
        out += r.stream;
        out.push_back('\t');
        out += escape_field(r.type);
        out.push_back('\t');
        out += std::to_string(r.ts_ms);
        out.push_back('\t');
        out += r.payload;
        out.push_back('\n');
    }
    const long off = std::ftell(f_.get());
    if (off < 0) return unexpected(err("tier:sink-io", "ftell failed"));
    if (std::fwrite(out.data(), 1, out.size(), f_.get()) != out.size()) {
        // 半截写入：回退到本批起点（游标不动 → 整批重投）。不退回就会留下
        // "半行 + 下一次整行" 的粘连记录，归档此后无法解析。
        std::fflush(f_.get());
        f_.reset();
        std::error_code ec;
        std::filesystem::resize_file(path_, static_cast<std::uintmax_t>(off), ec);
        if (!ec) (void)reopen_append();
        return unexpected(err("tier:sink-io", "short write on archive batch"));
    }
    if (std::fflush(f_.get()) != 0) {
        return unexpected(err("tier:sink-io", "flush archive failed"));
    }
    for (const auto& r : staged_) {
        auto it = cursors_.find(r.stream);
        if (it == cursors_.end() || r.seq > it->second) cursors_[r.stream] = r.seq;
        ++rows_;
    }
    staged_.clear();
    return {};
}

std::optional<uint64_t> FileSink::last_mirrored_seq(const std::string_view stream) const {
    const std::scoped_lock lk(mu_);
    const auto it = cursors_.find(stream);
    return it == cursors_.end() ? std::nullopt : std::optional<uint64_t>{it->second};
}

Result<void> FileSink::attach_cold_segment(const std::string_view stream,
                                           const std::string_view name,
                                           const std::span<const std::byte> bytes) {
    const auto dir = path_.parent_path() / "cold" / sanitize_path(stream);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return unexpected(err("tier:sink-io", ec.message()));
    const auto target = dir / sanitize_path(name);
    std::FILE* f = std::fopen(target.string().c_str(), "wb");
    if (f == nullptr) {
        return unexpected(err("tier:sink-io", "cannot write " + target.string()));
    }
    std::unique_ptr<std::FILE, Closer> out(f);
    if (!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), out.get()) != bytes.size()) {
        return unexpected(err("tier:sink-io", "short write on cold segment"));
    }
    if (std::fflush(out.get()) != 0) {
        return unexpected(err("tier:sink-io", "flush cold segment failed"));
    }
    return {};
}

std::uint64_t FileSink::rows() const noexcept {
    const std::scoped_lock lk(mu_);
    return rows_;
}

}   // namespace oly::tier
