#include "oly/logdb/shared_journal.hpp"

#include "file_sync.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <limits>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <share.h>
#else
#include <sys/file.h>
#include <unistd.h>
#endif

namespace oly::logdb {
namespace {

// Header: magic, u32 version, u32 CRC. Group: u32 byte size (including CRC),
// u64 zero-based ordinal, u32 batch count, then single-stream batches (u32 record count,
// repeated u32 length + envelope), then u32 CRC over all preceding group bytes.
constexpr std::array kMagic{std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'J'},
                            std::byte{'R'}, std::byte{'N'}, std::byte{'L'}, std::byte{0}};
constexpr uint32_t kVersion = 1;
constexpr std::size_t kU32 = 4;
constexpr std::size_t kHeaderBytes = kMagic.size() + 2 * kU32;
constexpr std::size_t kGroupOverhead = 3 * kU32 + 8;  // size, ordinal, batch count, CRC
// v1 envelope: fixed fields (including the two hashes and all length/count prefixes).
constexpr std::size_t kEnvelopeBase = 2 + 16 + 3 * 8 + 16 + 4 + 2 * 16 + 4 + 2 + 4 + 2 * 32;
constexpr std::size_t kMinRecordBytes = kU32 + kEnvelopeBase;
constexpr std::size_t kMinGroupBytes = kGroupOverhead + kU32 + kMinRecordBytes;
constexpr std::size_t kMaxReadRecords = 4096;
constexpr std::size_t kMaxReadBytes = SharedJournal::Options{}.max_group_bytes;
static_assert(SharedJournal::Options{}.max_file_bytes <= static_cast<uint64_t>(std::numeric_limits<long>::max()));
static_assert(SharedJournal::Options{}.max_file_bytes <= std::numeric_limits<uint32_t>::max());

struct CloseFile {
    void operator()(std::FILE* file) const noexcept { std::fclose(file); }
};
using File = std::unique_ptr<std::FILE, CloseFile>;

struct OpenedFile {
    File file;
    bool created;
    uint64_t size;
};

Result<OpenedFile> open_exclusive(const std::filesystem::path& path) {
    int fd = -1;
    bool created = false;
#ifdef _WIN32
    constexpr int flags = _O_RDWR | _O_BINARY | _O_NOINHERIT;
    auto error = ::_wsopen_s(&fd, path.c_str(), flags | _O_CREAT | _O_EXCL,
                             _SH_DENYWR, _S_IREAD | _S_IWRITE);
    created = error == 0;
    if (error == EEXIST) error = ::_wsopen_s(&fd, path.c_str(), flags, _SH_DENYWR, 0);
    if (error != 0) return unexpected(err("logdb:io", "cannot exclusively open journal"));
    struct __stat64 st{};
    if (::_fstat64(fd, &st) != 0 || (st.st_mode & _S_IFMT) != _S_IFREG || st.st_size < 0) {
        ::_close(fd);
        return unexpected(err("logdb:io", "cannot stat regular journal file"));
    }
    File file(::_fdopen(fd, "r+b"));
    if (!file) ::_close(fd);
#else
    constexpr int flags = O_RDWR | O_CLOEXEC | O_NONBLOCK;
    fd = ::open(path.c_str(), flags | O_CREAT | O_EXCL, 0600);
    created = fd >= 0;
    if (!created && errno == EEXIST) fd = ::open(path.c_str(), flags);
    if (fd < 0) return unexpected(err("logdb:io", "cannot open journal"));
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return unexpected(err("logdb:io", "cannot exclusively lock journal"));
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        ::close(fd);
        return unexpected(err("logdb:io", "cannot stat regular journal file"));
    }
    File file(::fdopen(fd, "r+b"));
    if (!file) ::close(fd);
#endif
    // Do not leave dirty stdio bytes for fclose to retry after a failed append/sync.
    if (!file || std::setvbuf(file.get(), nullptr, _IONBF, 0) != 0) {
        return unexpected(err("logdb:io", "cannot configure journal file"));
    }
    return OpenedFile{std::move(file), created, static_cast<uint64_t>(st.st_size)};
}

#ifndef _WIN32
Result<File> open_parent(const std::filesystem::path& path) {
    auto parent = path.parent_path();
    if (parent.empty()) parent = ".";
    const int fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return unexpected(err("logdb:io", "cannot open journal parent directory"));
    File file(::fdopen(fd, "rb"));
    if (!file) {
        ::close(fd);
        return unexpected(err("logdb:io", "cannot configure journal parent directory"));
    }
    return file;
}
#endif

#ifdef _WIN32
struct CloseNativeHandle {
    void operator()(HANDLE handle) const noexcept { ::CloseHandle(handle); }
};
using NativeHandle = std::unique_ptr<void, CloseNativeHandle>;
using ReaderFile = NativeHandle;

Result<ReaderFile> open_position_reader(std::FILE* writer) {
    const auto fd = ::_fileno(writer);
    if (fd < 0) return unexpected(err("logdb:io", "cannot get journal writer descriptor"));
    const auto original = ::_get_osfhandle(fd);
    if (original == -1) return unexpected(err("logdb:io", "cannot get journal writer handle"));
    // Reopen the same file object, never the pathname. Allow the existing writer's
    // access; its own share mode still denies other writers and deletion.
    const auto reader = ::ReOpenFile(reinterpret_cast<HANDLE>(original), GENERIC_READ,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_FLAG_OVERLAPPED);
    if (reader == INVALID_HANDLE_VALUE) {
        return unexpected(err("logdb:io", "cannot open journal position reader"));
    }
    return ReaderFile(reader);
}
#else
using ReaderFile = int;

Result<ReaderFile> open_position_reader(std::FILE* writer) {
    const auto fd = ::fileno(writer);
    if (fd < 0) return unexpected(err("logdb:io", "cannot get journal writer descriptor"));
    return fd;  // Borrowed for the journal lifetime; pread does not change its offset.
}
#endif

class PositionRead {
public:
#ifdef _WIN32
    explicit PositionRead(const ReaderFile& reader) : handle_(reader.get()) {}
#else
    explicit PositionRead(ReaderFile reader) : fd_(reader) {}
#endif

    Result<void> exact(uint64_t offset, std::span<std::byte> out) {
#ifdef _WIN32
        static_assert(kMaxReadBytes <= std::numeric_limits<DWORD>::max());
        if (!event_) {
            event_.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!event_) return unexpected(err("logdb:io", "cannot create journal read event"));
        }
#endif
        while (!out.empty()) {
#ifdef _WIN32
            OVERLAPPED op{};
            op.Offset = static_cast<DWORD>(offset);
            op.OffsetHigh = static_cast<DWORD>(offset >> 32);
            op.hEvent = event_.get();  // Unique to this read call, reused only after completion.
            DWORD got = 0;  // ReadFile requires a non-null pointer on Windows 7; use the completion count.
            if (!::ReadFile(handle_, out.data(), static_cast<DWORD>(out.size()), &got, &op)) {
                const auto error = ::GetLastError();
                if (error == ERROR_HANDLE_EOF) return unexpected(err("logdb:corrupt", "truncated journal"));
                if (error != ERROR_IO_PENDING) return unexpected(err("logdb:io", "journal position read failed"));
            }
            if (!::GetOverlappedResult(handle_, &op, &got, TRUE)) {
                if (::GetLastError() == ERROR_HANDLE_EOF) {
                    return unexpected(err("logdb:corrupt", "truncated journal"));
                }
                return unexpected(err("logdb:io", "journal position read completion failed"));
            }
#else
            const auto got = ::pread(fd_, out.data(), out.size(), static_cast<off_t>(offset));
            if (got < 0) {
                if (errno == EINTR) continue;
                return unexpected(err("logdb:io", "journal position read failed"));
            }
#endif
            if (got == 0) return unexpected(err("logdb:corrupt", "truncated journal"));
            const auto count = static_cast<std::size_t>(got);
            out = out.subspan(count);
            offset += count;
        }
        return {};
    }

private:
#ifdef _WIN32
    HANDLE handle_;
    NativeHandle event_;
#else
    int fd_;
#endif
};

Result<void> read_exact(std::FILE* file, std::span<std::byte> out) {
    if (std::fread(out.data(), 1, out.size(), file) == out.size()) return {};
    if (std::ferror(file) != 0) return unexpected(err("logdb:io", "journal read failed"));
    return unexpected(err("logdb:corrupt", "truncated journal"));
}

Result<void> check_end(std::FILE* file, uint64_t size) {
    if (std::fseek(file, 0, SEEK_END) != 0) {
        return unexpected(err("logdb:io", "journal seek failed"));
    }
    const auto end = std::ftell(file);
    if (end < 0) return unexpected(err("logdb:io", "journal tell failed"));
    if (static_cast<uint64_t>(end) != size) {
        return unexpected(err("logdb:corrupt", "journal length changed while open"));
    }
    return {};
}

bool valid_kind(const events::EventEnvelope& event) {
    const auto stream = event.stream.kind;
    const auto kind = event.kind;
    return (stream == events::StreamKind::Session || stream == events::StreamKind::Identity ||
            stream == events::StreamKind::Process) &&
           (kind == events::EventKind::CommandAccepted || kind == events::EventKind::Fact ||
            kind == events::EventKind::Denied || kind == events::EventKind::Notification);
}

// Compute the exact wire size before copying/encoding untrusted-size variable fields.
// In particular, do not allocate or partially prepare a batch that crosses a group boundary.
std::optional<std::size_t> batch_bytes(const JournalBatch& batch, std::size_t budget) {
    if (budget < kU32 || batch.facts.size() > (budget - kU32) / kMinRecordBytes) return {};
    auto remaining = budget - kU32;
    for (const auto& fact : batch.facts) {
        if (remaining < kMinRecordBytes) return {};
        remaining -= kMinRecordBytes;
        constexpr auto cause_bytes = sizeof(fact.causes.front());
        if (fact.causes.size() > remaining / cause_bytes) return {};
        remaining -= fact.causes.size() * cause_bytes;
        if (fact.type.size() > remaining) return {};
        remaining -= fact.type.size();
        if (fact.payload_bin.size() > remaining) return {};
        remaining -= fact.payload_bin.size();
    }
    return budget - remaining;
}

struct StreamLess {
    bool operator()(const events::StreamRef& lhs, const events::StreamRef& rhs) const noexcept {
        if (lhs.kind != rhs.kind) return lhs.kind < rhs.kind;
        return lhs.id < rhs.id;
    }
};

struct Record {
    uint32_t offset;
    uint32_t bytes;
    ContentId hash;   // trusted in-memory anchor, verifies a directed read without reading its group
};

using Records = std::vector<Record>;

struct StreamIndexEntry {
    Records records;
    std::shared_ptr<JournalCursor> cursor;
};

using StreamIndex = std::map<events::StreamRef, StreamIndexEntry, StreamLess>;
using EmptyCursors = std::map<events::StreamRef, std::shared_ptr<JournalCursor>, StreamLess>;

struct StreamPrefix {
    // Stream nodes are never erased; their record storage is accessed only under the lock.
    const Records* records = nullptr;
    std::size_t end = 0;
};

Result<events::EventEnvelope> read_record(PositionRead& reader, std::vector<std::byte>& wire,
                                          const Record& record, const events::StreamRef& stream,
                                          uint64_t seq) {
    wire.resize(record.bytes);
    if (auto r = reader.exact(record.offset, wire); !r) return unexpected(r.error());
    auto fact = events::decode_envelope(wire);
    if (!fact) return unexpected(fact.error());
    if (fact->stream != stream || fact->seq != seq || fact->hash != record.hash) {
        return unexpected(err("logdb:corrupt", "journal record disagrees with durable index"));
    }
    return fact;
}

struct SealedHead {
    events::EventEnvelope* fact;
    ContentId prev;
    ContentId hash;
};

}   // namespace

struct SharedJournal::Impl {
    Impl(File f, Options opts) : file(std::move(f)), options(opts) {}

    Result<void> sync(std::FILE* target) {
        attempts.fetch_add(1, std::memory_order_relaxed);
        if (auto r = detail::sync_file(target); !r) return r;
        if (options.force_sync_failure_for_test && options.force_sync_failure_for_test()) {
            return unexpected(err("logdb:io", "injected journal sync failure"));
        }
        return {};
    }

    Result<void> recover_group(std::span<const std::byte> frame, uint64_t offset) {
        const auto covered = frame.first(frame.size() - kU32);
        codec::Decoder trailer(frame.last(kU32));
        if (crc32c(covered) != trailer.u32()) {
            return unexpected(err("logdb:corrupt", "journal group CRC mismatch"));
        }
        codec::Decoder data(covered);
        (void)data.u32();   // its value has already been used to bound and read exactly this frame
        if (data.u64() != next_group) {
            return unexpected(err("logdb:corrupt", "journal group ordinal discontinuity"));
        }
        const auto batches = data.u32();
        if (batches == 0 || batches > data.remaining() / (kU32 + kMinRecordBytes)) {
            return unexpected(err("logdb:corrupt", "invalid journal batch count"));
        }
        for (uint32_t b = 0; b < batches; ++b) {
            const auto count = data.u32();
            if (count == 0 || count > data.remaining() / kMinRecordBytes) {
                return unexpected(err("logdb:corrupt", "invalid journal record count"));
            }
            std::optional<events::StreamRef> batch_stream;
            for (uint32_t i = 0; i < count; ++i) {
                const auto size = data.u32();
                const auto record_offset = offset + covered.size() - data.remaining();
                if (size < kEnvelopeBase || size > data.remaining()) {
                    return unexpected(err("logdb:corrupt", "invalid journal record length"));
                }
                auto fact = events::decode_envelope(data.raw(size));
                if (!fact) return unexpected(fact.error());
                if (!valid_kind(*fact)) return unexpected(err("logdb:corrupt", "invalid journal event kind"));
                if (batch_stream && fact->stream != *batch_stream) {
                    return unexpected(err("logdb:corrupt", "journal batch crosses streams"));
                }
                batch_stream = fact->stream;
                auto& stream = index[fact->stream].records;
                const auto& prev = stream.empty() ? events::genesis_prev_hash : stream.back().hash;
                if (fact->seq != stream.size() || fact->prev_hash != prev) {
                    return unexpected(err("logdb:corrupt", "journal sequence or hash chain discontinuity"));
                }
                stream.push_back(Record{static_cast<uint32_t>(record_offset), size, fact->hash});
            }
        }
        if (!data.ok() || data.remaining() != 0) {
            return unexpected(err("logdb:corrupt", "journal group framing mismatch"));
        }
        return {};
    }

    Result<void> recover(uint64_t size) {
        if (size < kHeaderBytes) return unexpected(err("logdb:corrupt", "missing journal header"));
        std::array<std::byte, kHeaderBytes> header{};
        if (auto r = read_exact(file.get(), header); !r) return r;
        codec::Decoder fields(header);
        if (!std::ranges::equal(fields.raw(kMagic.size()), kMagic) || fields.u32() != kVersion ||
            fields.u32() != crc32c(std::span{header}.first(kHeaderBytes - kU32))) {
            return unexpected(err("logdb:corrupt", "invalid journal header"));
        }
        std::vector<std::byte> frame;
        uint64_t offset = kHeaderBytes;
        while (offset < size) {
            if (size - offset < kMinGroupBytes) {
                return unexpected(err("logdb:corrupt", "truncated journal group"));
            }
            std::array<std::byte, kU32> prefix{};
            if (auto r = read_exact(file.get(), prefix); !r) return r;
            const auto bytes = codec::Decoder(prefix).u32();
            if (bytes < kMinGroupBytes || bytes > options.max_group_bytes || bytes > size - offset) {
                return unexpected(err("logdb:corrupt", "invalid journal group size"));
            }
            frame.resize(bytes);
            std::ranges::copy(prefix, frame.begin());
            if (auto r = read_exact(file.get(), std::span{frame}.subspan(kU32)); !r) return r;
            if (auto r = recover_group(frame, offset); !r) return r;
            ++next_group;
            offset += bytes;
        }
        return check_end(file.get(), size);
    }

    StreamPrefix snapshot_prefix(const events::StreamRef& stream, uint64_t before) const {
        const std::shared_lock lock(index_mu);
        const auto it = index.find(stream);
        if (it == index.end()) return {};
        const auto& records = it->second.records;
        return {&records, static_cast<std::size_t>(std::min<uint64_t>(before, records.size()))};
    }

    File file;
    ReaderFile reader{};
    const Options options;
    std::atomic<uint64_t> attempts{0};
    mutable std::shared_mutex index_mu;
    StreamIndex index;
    EmptyCursors empty_cursors;
    // Only the external writer accesses the append position and failure state.
    uint64_t file_bytes = 0;
    uint64_t next_group = 0;
    bool stopped = false;
};

SharedJournal::SharedJournal(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SharedJournal::~SharedJournal() = default;

Result<std::unique_ptr<SharedJournal>> SharedJournal::open(const std::filesystem::path& path) {
    return open(path, Options{});
}

Result<std::unique_ptr<SharedJournal>> SharedJournal::open(const std::filesystem::path& path,
                                                           Options options) {
    if (path.empty() || options.max_file_bytes < kHeaderBytes ||
        options.max_file_bytes > Options{}.max_file_bytes || options.max_group_bytes < kMinGroupBytes ||
        options.max_group_bytes > Options{}.max_group_bytes) {
        return unexpected(err("logdb:options", "invalid journal path or size limits"));
    }
    auto opened = open_exclusive(path);
    if (!opened) return unexpected(opened.error());
    if (opened->size > options.max_file_bytes) {
        return unexpected(err("logdb:limit", "journal exceeds file limit"));
    }
    auto impl = std::make_unique<Impl>(std::move(opened->file), options);
    if (opened->created) {
        if (auto r = check_end(impl->file.get(), 0); !r) return unexpected(r.error());
        codec::Encoder header;
        header.raw(kMagic);
        header.u32(kVersion);
        header.u32(crc32c(header.span()));
        if (std::fwrite(header.span().data(), 1, header.size(), impl->file.get()) != header.size()) {
            return unexpected(err("logdb:io", "journal header write failed"));
        }
        impl->file_bytes = kHeaderBytes;
    } else {
        if (auto r = impl->recover(opened->size); !r) return unexpected(r.error());
        impl->file_bytes = opened->size;
    }
    // Recovery syncs already readable bytes; it does not infer the prior process acknowledged them.
    if (auto r = impl->sync(impl->file.get()); !r) return unexpected(r.error());
#ifndef _WIN32
    // POSIX file sync does not persist the name. Also do this on recovery in case the
    // creator died between the initial file sync and the directory sync.
    auto parent = open_parent(path);
    if (!parent) return unexpected(parent.error());
    if (auto r = impl->sync(parent->get()); !r) return unexpected(r.error());
#endif
    auto reader = open_position_reader(impl->file.get());
    if (!reader) return unexpected(reader.error());
    impl->reader = std::move(*reader);
    return std::unique_ptr<SharedJournal>(new SharedJournal(std::move(impl)));
}

Result<std::size_t> SharedJournal::commit_ready(std::span<JournalBatch> batches) {
    if (batches.empty()) return std::size_t{0};
    auto& journal = *impl_;
    if (journal.stopped) return unexpected(err("logdb:stopped", "journal writes are stopped"));

    // Pick the longest prefix fitting one group and the remaining file. An over-limit
    // batch cannot be cut and is left for the caller's next attempt (or rejected at head).
    const auto capacity = static_cast<std::size_t>(std::min<uint64_t>(
        journal.options.max_group_bytes, journal.options.max_file_bytes - journal.file_bytes));
    std::size_t group_size = kGroupOverhead;
    std::size_t count = 0;
    std::size_t facts_count = 0;
    while (count < batches.size() && capacity >= group_size + kU32 + kMinRecordBytes) {
        const auto& batch = batches[count];
        if (batch.facts.empty()) break;
        auto fits = batch_bytes(batch, capacity - group_size);
        if (!fits) break;
        group_size += *fits;
        facts_count += batch.facts.size();
        ++count;
    }
    if (count == 0) {
        if (batches.front().facts.empty()) return unexpected(err("logdb:batch", "empty journal batch"));
        return unexpected(err("logdb:limit", "journal batch exceeds remaining group or file capacity"));
    }

    StreamIndex pending;
    std::vector<SealedHead> sealed_heads;
    sealed_heads.reserve(facts_count);
    codec::Encoder frame;
    frame.u32(static_cast<uint32_t>(group_size));
    frame.u64(journal.next_group);
    frame.u32(static_cast<uint32_t>(count));
    std::vector<std::byte> canonical;
    for (const auto& batch : batches.first(count)) {
        frame.u32(static_cast<uint32_t>(batch.facts.size()));
        const auto& batch_stream = batch.facts.front().stream;
        auto& prepared = pending[batch_stream].records;
        std::size_t base = 0;
        auto prev = events::genesis_prev_hash;
        {
            const std::shared_lock lock(journal.index_mu);
            const auto existing = journal.index.find(batch_stream);
            if (existing != journal.index.end()) {
                const auto& records = existing->second.records;
                base = records.size();
                prev = records.back().hash;
            }
        }
        if (!prepared.empty()) prev = prepared.back().hash;
        for (auto& fact : batch.facts) {
            if (fact.stream != batch_stream) {
                return unexpected(err("logdb:batch", "journal batch crosses streams"));
            }
            if (!valid_kind(fact)) return unexpected(err("logdb:event", "invalid journal event kind"));
            if (fact.seq != base + prepared.size()) {
                return unexpected(err("logdb:seq-mismatch", "journal sequence must be explicit and contiguous from zero"));
            }
            auto sealed = fact;
            sealed.prev_hash = prev;
            events::seal_with_canonical(sealed, canonical);
            prev = sealed.hash;
            const auto size = static_cast<uint32_t>(canonical.size() + sealed.hash.bytes.size());
            frame.u32(size);
            const auto offset = static_cast<uint32_t>(journal.file_bytes + frame.size());
            frame.raw(canonical);
            frame.content(sealed.hash.bytes);
            prepared.push_back(Record{offset, size, sealed.hash});
            sealed_heads.push_back(SealedHead{&fact, sealed.prev_hash, sealed.hash});
        }
    }
    if (frame.size() + kU32 != group_size) {
        return unexpected(err("logdb:format", "journal envelope sizing drift"));
    }
    frame.u32(crc32c(frame.span()));

    // Allocate existing streams' capacity up front; new stream nodes are already allocated
    // in pending. A successful disk sync must not be followed by a potentially failing allocation.
    // Neither existing index nodes nor pending nodes move or disappear during publication.
    std::vector<StreamIndex::value_type*> touched;
    touched.reserve(pending.size());
    {
        const std::unique_lock lock(journal.index_mu);
        for (auto& entry : pending) {
            const auto it = journal.index.find(entry.first);
            if (it == journal.index.end()) {
                touched.push_back(&entry);
                continue;
            }
            touched.push_back(&*it);
            auto& dest = it->second.records;
            const auto need = dest.size() + entry.second.records.size();
            if (need > dest.capacity()) dest.reserve(std::max(need, dest.capacity() * 2));
        }
    }
    // Once I/O starts, no error path may retry an ambiguous append in this process.
    journal.stopped = true;
    if (auto r = check_end(journal.file.get(), journal.file_bytes); !r) return unexpected(r.error());
    if (std::fwrite(frame.span().data(), 1, frame.size(), journal.file.get()) != frame.size()) {
        return unexpected(err("logdb:io", "journal group write failed"));
    }
    if (auto r = journal.sync(journal.file.get()); !r) return unexpected(r.error());
    for (const auto& head : sealed_heads) {
        head.fact->prev_hash = head.prev;
        head.fact->hash = head.hash;
    }
    {
        const std::unique_lock lock(journal.index_mu);
        // Only new keys transfer, leaving just the existing streams' suffixes in pending.
        journal.index.merge(pending);
        for (const auto& [key, entry] : pending) {
            auto& dest = journal.index.find(key)->second.records;
            dest.insert(dest.end(), entry.records.begin(), entry.records.end());
        }
        // Publish every stream's index before releasing any cursor in this group.
        for (auto* item : touched) {
            auto& [key, entry] = *item;
            if (!entry.cursor) {
                // A reader may have pinned this new stream while the group was syncing.
                const auto empty = journal.empty_cursors.find(key);
                if (empty == journal.empty_cursors.end()) continue;
                entry.cursor = std::move(empty->second);
                journal.empty_cursors.erase(empty);
            }
            entry.cursor->next_seq_.store(entry.records.size(), std::memory_order_release);
        }
    }
    journal.file_bytes += frame.size();
    ++journal.next_group;
    journal.stopped = false;
    return count;
}

uint64_t SharedJournal::sync_attempts() const noexcept {
    return impl_->attempts.load(std::memory_order_relaxed);
}

std::optional<uint64_t> SharedJournal::durable_seq(const events::StreamRef& stream) const {
    const auto prefix = impl_->snapshot_prefix(stream, std::numeric_limits<uint64_t>::max());
    if (prefix.end == 0) return std::nullopt;
    return static_cast<uint64_t>(prefix.end - 1);
}

Result<std::shared_ptr<const JournalCursor>> SharedJournal::pin_cursor(const events::StreamRef& stream) {
    auto& journal = *impl_;
    const std::unique_lock lock(journal.index_mu);
    if (const auto it = journal.index.find(stream); it != journal.index.end()) {
        auto& entry = it->second;
        if (!entry.cursor) {
            entry.cursor = std::make_shared<JournalCursor>();
            entry.cursor->next_seq_.store(entry.records.size(), std::memory_order_release);
        }
        return std::shared_ptr<const JournalCursor>(entry.cursor);
    }
    if (const auto it = journal.empty_cursors.find(stream); it != journal.empty_cursors.end()) {
        return std::shared_ptr<const JournalCursor>(it->second);
    }
    if (journal.empty_cursors.size() >= kMaxEmptyCursors) {
        return unexpected(err("logdb:limit", "journal empty cursor reservations exhausted"));
    }
    auto cursor = std::make_shared<JournalCursor>();
    journal.empty_cursors.emplace(stream, cursor);
    return std::shared_ptr<const JournalCursor>(std::move(cursor));
}

std::vector<events::StreamRef> SharedJournal::stream_refs() const {
    const auto& journal = *impl_;
    const std::shared_lock lock(journal.index_mu);
    std::vector<events::StreamRef> streams;
    streams.reserve(journal.index.size());
    for (const auto& [stream, entry] : journal.index) {
        if (!entry.records.empty()) streams.push_back(stream);
    }
    return streams;
}

Result<std::vector<events::EventEnvelope>> SharedJournal::read_range(const events::StreamRef& stream,
                                                                     uint64_t from_seq,
                                                                     std::size_t limit) const {
    std::vector<events::EventEnvelope> facts;
    if (limit == 0) return facts;
    const auto& journal = *impl_;
    const auto prefix = journal.snapshot_prefix(stream, std::numeric_limits<uint64_t>::max());
    if (from_seq >= prefix.end) return facts;
    const auto start = static_cast<std::size_t>(from_seq);
    const auto count = std::min({limit, prefix.end - start, kMaxReadRecords});
    Records window;
    window.reserve(count);
    {
        const std::shared_lock lock(journal.index_mu);
        auto budget = kMaxReadBytes;
        for (std::size_t i = start; i < start + count; ++i) {
            const auto& record = (*prefix.records)[i];
            if (record.bytes > budget) break;
            budget -= record.bytes;
            window.push_back(record);
        }
    }
    facts.reserve(window.size());
    PositionRead reader(journal.reader);
    std::vector<std::byte> wire;
    for (std::size_t i = 0; i < window.size(); ++i) {
        auto fact = read_record(reader, wire, window[i], stream, from_seq + i);
        if (!fact) return unexpected(fact.error());
        facts.push_back(std::move(*fact));
    }
    return facts;
}

Result<TailRead> SharedJournal::read_tail(const events::StreamRef& stream, uint64_t before,
                                          std::size_t limit, std::string_view type,
                                          std::size_t budget) const {
    TailRead out;
    if (limit == 0) return out;
    const auto& journal = *impl_;
    const auto prefix = journal.snapshot_prefix(stream, before);
    if (prefix.end == 0) return out;
    auto remaining = budget != 0 ? budget :
        std::min<std::size_t>(std::min<std::size_t>(limit, 10'000) * 32, 10'000);
    auto end = prefix.end;
    std::array<Record, 128> window;
    PositionRead reader(journal.reader);
    std::vector<std::byte> wire;
    while (end != 0 && remaining != 0 && out.events.size() < limit) {
        const auto count = std::min({end, remaining, window.size()});
        const auto start = end - count;
        {
            const std::shared_lock lock(journal.index_mu);
            std::copy_n(prefix.records->data() + start, count, window.begin());
        }
        for (std::size_t i = count; i != 0; --i) {
            auto fact = read_record(reader, wire, window[i - 1], stream, start + i - 1);
            if (!fact) return unexpected(fact.error());
            if (type.empty() || fact->type == type) {
                out.events.push_back(std::move(*fact));
                if (out.events.size() == limit) break;
            }
        }
        end = start;
        remaining -= count;
    }
    out.truncated = out.events.size() < limit && end != 0 && remaining == 0;
    std::reverse(out.events.begin(), out.events.end());
    return out;
}

}   // namespace oly::logdb
