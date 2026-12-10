#include "oly/logdb/shared_journal.hpp"

#include "file_sync.hpp"
#include "oly/core/hash.hpp"
#include "oly/log/log.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <limits>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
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
constexpr std::size_t kMaxSegments = 4096;
constexpr uint32_t kMaxSegmentOrdinal = 999999;   // six decimal digits in the file name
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

Result<File> open_read(const std::filesystem::path& path) {
#ifdef _WIN32
    File file(::_wfopen(path.c_str(), L"rb"));
#else
    File file(::fopen(path.c_str(), "rb"));
#endif
    if (!file) return unexpected(err("logdb:io", "cannot open journal file for reading"));
    return file;
}

Result<File> open_write(const std::filesystem::path& path) {
#ifdef _WIN32
    File file(::_wfopen(path.c_str(), L"wb"));
#else
    File file(::fopen(path.c_str(), "wb"));
#endif
    if (!file) return unexpected(err("logdb:io", "cannot create journal file"));
    return file;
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

std::filesystem::path segment_path(const std::filesystem::path& base, const uint32_t ordinal) {
    if (ordinal == 0) return base;
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), ".%06u", ordinal);
    return std::filesystem::path(base.string() + suffix);
}

// Archive names always carry the ordinal, including segment 0 (".000000"), so the
// archive root can never alias the live base name or the catalog.
std::filesystem::path archive_segment_path(const std::filesystem::path& archive_root,
                                           const std::filesystem::path& base,
                                           const uint32_t ordinal) {
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), ".%06u", ordinal);
    return archive_root / (base.filename().string() + suffix);
}

// Segment 0 keeps the historical base name. Rollover segments use exactly six
// decimal digits and a non-zero ordinal; ".000000" is not an alias for the base.
std::optional<uint32_t> segment_ordinal(const std::string_view base_name,
                                        const std::string_view name) {
    if (name == base_name) return 0;
    if (name.size() != base_name.size() + 7 || !name.starts_with(base_name) ||
        name[base_name.size()] != '.') {
        return std::nullopt;
    }
    uint32_t value = 0;
    for (std::size_t i = base_name.size() + 1; i < name.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(name[i]))) return std::nullopt;
        value = value * 10 + static_cast<uint32_t>(name[i] - '0');
    }
    if (value == 0) return std::nullopt;
    return value;
}

Result<void> truncate_to_zero(std::FILE* file) {
#ifdef _WIN32
    const auto fd = ::_fileno(file);
#else
    const auto fd = ::fileno(file);
#endif
    if (fd < 0) return unexpected(err("logdb:io", "cannot get journal descriptor"));
#ifdef _WIN32
    if (::_chsize_s(fd, 0) != 0) return unexpected(err("logdb:io", "cannot truncate journal"));
#else
    if (::ftruncate(fd, 0) != 0) return unexpected(err("logdb:io", "cannot truncate journal"));
#endif
    if (std::fseek(file, 0, SEEK_SET) != 0) return unexpected(err("logdb:io", "journal seek failed"));
    return {};
}

Result<void> truncate_to(std::FILE* file, const uint64_t bytes) {
#ifdef _WIN32
    const auto fd = ::_fileno(file);
#else
    const auto fd = ::fileno(file);
#endif
    if (fd < 0) return unexpected(err("logdb:io", "cannot get journal descriptor"));
#ifdef _WIN32
    if (::_chsize_s(fd, static_cast<__int64>(bytes)) != 0) {
        return unexpected(err("logdb:io", "cannot truncate journal"));
    }
#else
    if (::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
        return unexpected(err("logdb:io", "cannot truncate journal"));
    }
#endif
    if (std::fseek(file, 0, SEEK_END) != 0) {
        return unexpected(err("logdb:io", "journal seek failed"));
    }
    return {};
}

Result<void> write_header(std::FILE* file) {
    codec::Encoder header;
    header.raw(kMagic);
    header.u32(kVersion);
    header.u32(crc32c(header.span()));
    if (std::fwrite(header.span().data(), 1, header.size(), file) != header.size()) {
        return unexpected(err("logdb:io", "journal header write failed"));
    }
    return {};
}

// The manifest is a two-slot, CRC-protected pointer to the active segment.
// Alternating generations survive a torn slot write without an atomic rename.
constexpr std::array kManifestMagic{std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'J'},
                                    std::byte{'M'}, std::byte{'A'}, std::byte{'N'}, std::byte{0}};
constexpr uint32_t kManifestVersion = 1;
constexpr std::size_t kManifestSlotBytes = 32;
constexpr std::size_t kManifestBytes = 2 * kManifestSlotBytes;
constexpr std::size_t kManifestCrcOffset = 20;   // magic + version + generation + active

struct ManifestSlot {
    bool valid = false;
    uint32_t generation = 0;
    uint32_t active = 0;
};

ManifestSlot parse_manifest_slot(std::span<const std::byte> slot) {
    if (slot.size() < kManifestSlotBytes) return {};
    codec::Decoder fields(slot.first(kManifestSlotBytes));
    if (!std::ranges::equal(fields.raw(kManifestMagic.size()), kManifestMagic)) return {};
    if (fields.u32() != kManifestVersion) return {};
    const auto generation = fields.u32();
    const auto active = fields.u32();
    const auto crc = fields.u32();
    if (crc != crc32c(slot.first(kManifestCrcOffset))) return {};
    return {true, generation, active};
}

Result<std::vector<ManifestSlot>> read_manifest(std::FILE* file) {
    std::array<std::byte, kManifestBytes> bytes{};
    const auto got = std::fread(bytes.data(), 1, bytes.size(), file);
    if (std::ferror(file) != 0) {
        return unexpected(err("logdb:io", "journal manifest read failed"));
    }
    std::vector<ManifestSlot> slots;
    for (std::size_t offset = 0; offset + kManifestSlotBytes <= got;
         offset += kManifestSlotBytes) {
        slots.push_back(parse_manifest_slot(std::span{bytes}.subspan(offset, kManifestSlotBytes)));
    }
    return slots;
}

// Archive catalog: append-only 32-byte records naming byte-identical sealed
// segments. A torn tail is ignored; a confirmed record makes the archive copy
// authoritative and allows the live file to be removed on a later open.
constexpr std::array kArchiveMagic{std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'J'},
                                   std::byte{'A'}, std::byte{'R'}, std::byte{'C'}, std::byte{0}};
constexpr uint32_t kArchiveVersion = 1;
constexpr std::size_t kArchiveRecordBytes = 32;
constexpr std::size_t kArchiveCrcOffset = 28;   // magic + version + ordinal + bytes + file crc

struct ArchiveRecord {
    uint32_t ordinal = 0;
    uint64_t bytes = 0;
    uint32_t file_crc = 0;
};

Result<std::vector<ArchiveRecord>> read_archive_catalog(const std::filesystem::path& path) {
    std::vector<ArchiveRecord> records;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) return unexpected(err("logdb:io", "cannot stat journal archive catalog"));
        return records;
    }
    auto file = open_read(path);
    if (!file) return unexpected(file.error());
    std::array<std::byte, kArchiveRecordBytes> bytes{};
    for (;;) {
        const auto got = std::fread(bytes.data(), 1, bytes.size(), file->get());
        if (got == 0) {
            if (std::ferror(file->get()) != 0) {
                return unexpected(err("logdb:io", "journal archive catalog read failed"));
            }
            break;
        }
        if (got < bytes.size()) break;   // torn tail
        codec::Decoder fields(std::span<const std::byte>(bytes.data(), bytes.size()));
        if (!std::ranges::equal(fields.raw(kArchiveMagic.size()), kArchiveMagic)) break;
        if (fields.u32() != kArchiveVersion) break;
        const auto ordinal = fields.u32();
        const auto byte_count = fields.u64();
        const auto file_crc = fields.u32();
        const auto record_crc = fields.u32();
        if (record_crc != crc32c(std::span<const std::byte>(bytes.data(), kArchiveCrcOffset))) break;
        if (ordinal != records.size()) {
            return unexpected(err("logdb:corrupt", "journal archive catalog ordinal discontinuity"));
        }
        if (byte_count < kHeaderBytes || byte_count > SharedJournal::Options{}.max_file_bytes) {
            return unexpected(err("logdb:corrupt", "invalid journal archive record size"));
        }
        records.push_back({ordinal, byte_count, file_crc});
    }
    return records;
}

Result<void> append_archive_record(std::FILE* catalog, const ArchiveRecord& record) {
    codec::Encoder fields;
    fields.raw(kArchiveMagic);
    fields.u32(kArchiveVersion);
    fields.u32(record.ordinal);
    fields.u64(record.bytes);
    fields.u32(record.file_crc);
    fields.u32(crc32c(fields.span()));
    if (std::fseek(catalog, 0, SEEK_END) != 0) {
        return unexpected(err("logdb:io", "journal archive catalog seek failed"));
    }
    if (std::fwrite(fields.span().data(), 1, fields.span().size(), catalog) != fields.span().size()) {
        return unexpected(err("logdb:io", "journal archive catalog write failed"));
    }
    return detail::sync_file(catalog);
}

Result<uint32_t> file_crc32c(const std::filesystem::path& path) {
    auto file = open_read(path);
    if (!file) return unexpected(file.error());
    std::vector<std::byte> buffer(1u << 20);
    uint32_t crc = 0;
    for (;;) {
        const auto got = std::fread(buffer.data(), 1, buffer.size(), file->get());
        if (got != 0) crc = crc32c(std::span<const std::byte>(buffer.data(), got), crc);
        if (got < buffer.size()) {
            if (std::ferror(file->get()) != 0) {
                return unexpected(err("logdb:io", "journal archive file read failed"));
            }
            break;
        }
    }
    return crc;
}

Result<uint32_t> copy_file_with_crc(const std::filesystem::path& source,
                                    const std::filesystem::path& target) {
    auto in = open_read(source);
    if (!in) return unexpected(in.error());
    auto out = open_write(target);
    if (!out) return unexpected(out.error());
    std::vector<std::byte> buffer(1u << 20);
    uint32_t crc = 0;
    for (;;) {
        const auto got = std::fread(buffer.data(), 1, buffer.size(), in->get());
        if (got != 0) {
            crc = crc32c(std::span<const std::byte>(buffer.data(), got), crc);
            if (std::fwrite(buffer.data(), 1, got, out->get()) != got) {
                return unexpected(err("logdb:io", "journal archive write failed"));
            }
        }
        if (got < buffer.size()) {
            if (std::ferror(in->get()) != 0) {
                return unexpected(err("logdb:io", "journal archive source read failed"));
            }
            break;
        }
    }
    if (auto r = detail::sync_file(out->get()); !r) return unexpected(r.error());
    return crc;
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
    uint32_t segment;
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

struct Segment {
    std::filesystem::path path;
    File file;
    ReaderFile reader{};
    uint64_t bytes = 0;
    bool archived = false;
};

}   // namespace

struct SharedJournal::Impl {
    Impl(std::filesystem::path base, Options opts)
        : base_path(std::move(base)),
          manifest_path(base_path.string() + ".manifest"),
          options(opts) {}

    Result<void> sync(std::FILE* target) {
        attempts.fetch_add(1, std::memory_order_relaxed);
        if (auto r = detail::sync_file(target); !r) return r;
        if (options.force_sync_failure_for_test && options.force_sync_failure_for_test()) {
            return unexpected(err("logdb:io", "injected journal sync failure"));
        }
        return {};
    }

    Result<void> initialize_segment(Segment& segment) {
        if (auto r = truncate_to_zero(segment.file.get()); !r) return r;
        if (auto r = write_header(segment.file.get()); !r) return r;
        if (auto r = check_end(segment.file.get(), kHeaderBytes); !r) return r;
        if (auto r = sync(segment.file.get()); !r) return r;
#ifndef _WIN32
        // POSIX file sync does not persist the directory entry.
        auto parent = open_parent(segment.path);
        if (!parent) return unexpected(parent.error());
        if (auto r = sync(parent->get()); !r) return r;
#endif
        segment.bytes = kHeaderBytes;
        return {};
    }

    Result<void> recover_group(std::span<const std::byte> frame, uint64_t offset,
                               uint64_t& group_ordinal, uint32_t segment_index) {
        const auto covered = frame.first(frame.size() - kU32);
        codec::Decoder trailer(frame.last(kU32));
        if (crc32c(covered) != trailer.u32()) {
            return unexpected(err("logdb:corrupt", "journal group CRC mismatch"));
        }
        codec::Decoder data(covered);
        (void)data.u32();   // its value has already been used to bound and read exactly this frame
        if (data.u64() != group_ordinal) {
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
                stream.push_back(Record{static_cast<uint32_t>(record_offset), size, segment_index,
                                        fact->hash});
            }
        }
        if (!data.ok() || data.remaining() != 0) {
            return unexpected(err("logdb:corrupt", "journal group framing mismatch"));
        }
        return {};
    }

    // A trailing rollover segment whose header was interrupted is safe to reinitialize:
    // no group can exist before the header is synced. Every other short file is corrupt.
    Result<uint64_t> recover_segment(Segment& segment, uint32_t segment_index, bool last,
                                     bool created) {
        const auto size = segment.bytes;
        if (size < kHeaderBytes) {
            if (!last || (segment_index == 0 && !created)) {
                return unexpected(err("logdb:corrupt", "missing journal header"));
            }
            if (auto r = initialize_segment(segment); !r) return unexpected(r.error());
            return uint64_t{0};
        }
        std::array<std::byte, kHeaderBytes> header{};
        if (auto r = read_exact(segment.file.get(), header); !r) return unexpected(r.error());
        codec::Decoder fields(header);
        if (!std::ranges::equal(fields.raw(kMagic.size()), kMagic) || fields.u32() != kVersion ||
            fields.u32() != crc32c(std::span{header}.first(kHeaderBytes - kU32))) {
            return unexpected(err("logdb:corrupt", "invalid journal header"));
        }
        std::vector<std::byte> frame;
        uint64_t offset = kHeaderBytes;
        uint64_t group_ordinal = 0;
        const bool allow_tail_truncation =
            last && options.tail_recovery == Options::TailRecovery::TruncateIncompleteActiveGroup;
        bool torn_tail = false;
        while (offset < size) {
            if (size - offset < kMinGroupBytes) {
                if (allow_tail_truncation) {
                    torn_tail = true;
                    break;
                }
                return unexpected(err("logdb:corrupt", "truncated journal group"));
            }
            std::array<std::byte, kU32> prefix{};
            if (auto r = read_exact(segment.file.get(), prefix); !r) return unexpected(r.error());
            const auto bytes = codec::Decoder(prefix).u32();
            if (bytes < kMinGroupBytes || bytes > options.max_group_bytes || bytes > size - offset) {
                if (allow_tail_truncation) {
                    torn_tail = true;
                    break;
                }
                return unexpected(err("logdb:corrupt", "invalid journal group size"));
            }
            frame.resize(bytes);
            std::ranges::copy(prefix, frame.begin());
            if (auto r = read_exact(segment.file.get(), std::span{frame}.subspan(kU32)); !r) {
                return unexpected(r.error());
            }
            if (auto r = recover_group(frame, offset, group_ordinal, segment_index); !r) {
                return unexpected(r.error());
            }
            ++group_ordinal;
            offset += bytes;
        }
        if (torn_tail) {
            // Only bytes after the last complete group are discarded, so no acknowledged
            // prefix can be lost. Re-sync the truncated file before open exposes it; a
            // failed sync aborts the open rather than publishing an unproven repair.
            if (auto r = check_end(segment.file.get(), size); !r) return unexpected(r.error());
            if (auto r = truncate_to(segment.file.get(), offset); !r) {
                return unexpected(r.error());
            }
            if (auto r = sync(segment.file.get()); !r) return unexpected(r.error());
            if (auto r = check_end(segment.file.get(), offset); !r) {
                return unexpected(r.error());
            }
            OLY_LOG_WARN(logdb,
                         "journal truncated incomplete tail path={} discarded_bytes={} groups={}",
                         segment.path.string(), size - offset, group_ordinal);
            segment.bytes = offset;
            return group_ordinal;
        }
        if (auto r = check_end(segment.file.get(), size); !r) return unexpected(r.error());
        return group_ordinal;
    }

    Result<void> load_manifest() {
        std::error_code ec;
        if (!std::filesystem::exists(manifest_path, ec)) {
            if (ec) return unexpected(err("logdb:io", "cannot stat journal manifest"));
            return {};
        }
        auto opened = open_exclusive(manifest_path);
        if (!opened) return unexpected(opened.error());
        if (opened->created) {
            return unexpected(err("logdb:corrupt", "journal manifest appeared during open"));
        }
        manifest_file = std::move(opened->file);
        auto slots = read_manifest(manifest_file.get());
        if (!slots) return unexpected(slots.error());
        ManifestSlot best;
        for (const auto& slot : *slots) {
            if (slot.valid && (!best.valid || slot.generation > best.generation)) best = slot;
        }
        if (!best.valid) {
            // A base-only root may have an empty/partial manifest from an interrupted
            // initial write. Rollover segments make that indistinguishable from loss.
            if (segments.size() > 1) {
                return unexpected(err("logdb:corrupt", "journal manifest is missing or corrupt"));
            }
            manifest_present = false;
            manifest_generation = 0;
            manifest_active = 0;
            return {};
        }
        manifest_present = true;
        manifest_generation = best.generation;
        manifest_active = best.active;
        return {};
    }

    Result<void> write_manifest(const uint32_t active_segment) {
        // max_segments bounds live segments, not the ever-increasing ordinal: archived
        // prefixes may push the active ordinal past the configured live bound.
        if (active_segment > kMaxSegmentOrdinal) {
            return unexpected(err("logdb:limit", "journal segment ordinal exhausted"));
        }
        if (!manifest_file) {
            auto opened = open_exclusive(manifest_path);
            if (!opened) return unexpected(opened.error());
            if (!opened->created) {
                return unexpected(err("logdb:corrupt", "journal manifest appeared during open"));
            }
            manifest_file = std::move(opened->file);
            manifest_generation = 0;
        }
        const auto generation = ++manifest_generation;
        const auto slot_index = generation % 2;
        std::array<std::byte, kManifestSlotBytes> slot{};
        codec::Encoder fields;
        fields.raw(kManifestMagic);
        fields.u32(kManifestVersion);
        fields.u32(generation);
        fields.u32(active_segment);
        fields.u32(crc32c(fields.span()));
        std::copy(fields.span().begin(), fields.span().end(), slot.begin());
        const auto offset = static_cast<long>(slot_index * kManifestSlotBytes);
        if (std::fseek(manifest_file.get(), offset, SEEK_SET) != 0) {
            return unexpected(err("logdb:io", "journal manifest seek failed"));
        }
        if (std::fwrite(slot.data(), 1, slot.size(), manifest_file.get()) != slot.size()) {
            return unexpected(err("logdb:io", "journal manifest write failed"));
        }
        if (auto r = sync(manifest_file.get()); !r) return r;
#ifndef _WIN32
        auto parent = open_parent(manifest_path);
        if (!parent) return unexpected(parent.error());
        if (auto r = sync(parent->get()); !r) return r;
#endif
        manifest_present = true;
        manifest_active = active_segment;
        return {};
    }

    Result<void> roll_segment() {
        if (live_segment_count >= options.max_segments) {
            return unexpected(err("logdb:limit", "journal segment capacity exhausted"));
        }
        // Establish the manifest before the first rollover so a later deletion of the
        // trailing segment is detectable. The pointer is advanced only after the new
        // segment's header is durable.
        if (!manifest_present) {
            if (auto r = write_manifest(static_cast<uint32_t>(active)); !r) return r;
        }
        if (segments.size() > kMaxSegmentOrdinal) {
            return unexpected(err("logdb:limit", "journal segment ordinal exhausted"));
        }
        const auto ordinal = static_cast<uint32_t>(segments.size());
        const auto path = segment_path(base_path, ordinal);
        auto opened = open_exclusive(path);
        if (!opened) return unexpected(opened.error());
        if (!opened->created) {
            return unexpected(err("logdb:corrupt", "journal rollover target already exists"));
        }
        Segment segment{path, std::move(opened->file), {}, 0};
        auto reader = open_position_reader(segment.file.get());
        if (!reader) return unexpected(reader.error());
        segment.reader = std::move(*reader);
        if (auto r = initialize_segment(segment); !r) return unexpected(r.error());
        if (auto r = write_manifest(ordinal); !r) return r;
        {
            // Readers resolve a record's segment under this lock; publishing the
            // vector element must not race with their shared access.
            const std::unique_lock lock(index_mu);
            total_bytes.fetch_add(segment.bytes, std::memory_order_relaxed);
            live_bytes.fetch_add(segment.bytes, std::memory_order_relaxed);
            segments.push_back(std::move(segment));
            active = segments.size() - 1;
            ++live_segment_count;
        }
        file_bytes = kHeaderBytes;
        next_group = 0;
        return {};
    }

    // Writer-thread only. One warning per threshold per journal lifetime; the
    // operator read surface remains the authoritative continuous signal.
    void maybe_log_capacity() {
        const auto capacity = options.max_file_bytes * options.max_segments;
        const auto used = live_bytes.load(std::memory_order_relaxed);
        const auto pct = capacity == 0 ? 0u : static_cast<unsigned>(used * 100 / capacity);
        const unsigned threshold = pct >= 95 ? 95u : (pct >= 80 ? 80u : 0u);
        if (threshold == 0 || capacity_warned >= threshold) return;
        capacity_warned = static_cast<uint8_t>(threshold);
        OLY_LOG_WARN(logdb, "journal capacity high used={} capacity={} pct={} live_segments={} archived={} active={} path={}",
                     used, capacity, pct, live_segment_count, archived_count, active,
                     base_path.string());
    }

    StreamPrefix snapshot_prefix(const events::StreamRef& stream, uint64_t before) const {
        const std::shared_lock lock(index_mu);
        const auto it = index.find(stream);
        if (it == index.end()) return {};
        const auto& records = it->second.records;
        return {&records, static_cast<std::size_t>(std::min<uint64_t>(before, records.size()))};
    }

    std::filesystem::path base_path;
    std::filesystem::path manifest_path;
    std::vector<Segment> segments;
    std::size_t active = 0;
    // Segments [0, archived_count) live in the archive directory. live_segment_count
    // counts the active segment plus sealed live segments and is what max_segments bounds.
    std::size_t archived_count = 0;
    std::size_t live_segment_count = 0;
    const Options options;
    std::atomic<uint64_t> attempts{0};
    mutable std::shared_mutex index_mu;
    StreamIndex index;
    EmptyCursors empty_cursors;
    // Only the external writer accesses the append position and failure state.
    std::atomic<uint64_t> total_bytes{0};
    std::atomic<uint64_t> live_bytes{0};
    std::atomic<uint64_t> archived_bytes{0};
    uint64_t file_bytes = 0;   // active segment bytes
    uint64_t next_group = 0;   // active segment's next group ordinal
    File manifest_file;
    bool manifest_present = false;
    uint32_t manifest_generation = 0;
    uint32_t manifest_active = 0;
    uint8_t capacity_warned = 0;   // writer-thread only: 0 / 80 / 95
    bool stopped = false;
};

SharedJournal::SharedJournal(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SharedJournal::~SharedJournal() = default;

Result<std::unique_ptr<SharedJournal>> SharedJournal::open(const std::filesystem::path& path) {
    return open(path, Options{});
}

Result<std::unique_ptr<SharedJournal>> SharedJournal::open(const std::filesystem::path& path,
                                                           Options options) {
    if (path.empty() || options.max_file_bytes < kHeaderBytes + kMinGroupBytes ||
        options.max_file_bytes > Options{}.max_file_bytes ||
        options.max_group_bytes < kMinGroupBytes ||
        options.max_group_bytes > Options{}.max_group_bytes ||
        options.max_group_bytes > options.max_file_bytes - kHeaderBytes ||
        options.max_segments == 0 || options.max_segments > kMaxSegments ||
        (!options.archive_root.empty() &&
         options.retain_live_segments >= options.max_segments)) {
        return unexpected(err("logdb:options", "invalid journal path or size limits"));
    }

    // Enumerate the base file plus any rollover segments. Names define order; stream
    // sequence continuity across them is the authoritative check.
    const auto base_name = path.filename().string();
    std::vector<uint32_t> ordinals;
    std::error_code ec;
    const auto parent = path.parent_path().empty() ? std::filesystem::path{"."}
                                                   : path.parent_path();
    const std::filesystem::directory_iterator end;
    for (std::filesystem::directory_iterator it(parent, ec); !ec && it != end; it.increment(ec)) {
        if (auto ordinal = segment_ordinal(base_name, it->path().filename().string())) {
            ordinals.push_back(*ordinal);
        }
    }
    if (ec) return unexpected(err("logdb:io", "cannot list journal directory"));
    std::sort(ordinals.begin(), ordinals.end());

    const bool archive_enabled = !options.archive_root.empty();
    std::filesystem::path archive_root;
    std::filesystem::path archive_catalog_path;
    std::vector<ArchiveRecord> archive_records;
    if (archive_enabled) {
        archive_root = options.archive_root;
        std::error_code aec;
        const auto parent_abs = std::filesystem::absolute(parent, aec).lexically_normal();
        if (aec) return unexpected(err("logdb:io", "cannot resolve journal directory"));
        const auto archive_abs = std::filesystem::absolute(archive_root, aec).lexically_normal();
        if (aec) return unexpected(err("logdb:io", "cannot resolve journal archive directory"));
        const auto rel = archive_abs.lexically_relative(parent_abs);
        if (!rel.empty() && (rel == "." || *rel.begin() != "..")) {
            return unexpected(err("logdb:options",
                                  "journal archive root must be outside the live directory"));
        }
        std::filesystem::create_directories(archive_root, aec);
        if (aec || !std::filesystem::is_directory(archive_root, aec)) {
            return unexpected(err("logdb:io", "cannot prepare journal archive directory"));
        }
        archive_catalog_path = archive_root / (path.filename().string() + ".archive");
        auto records = read_archive_catalog(archive_catalog_path);
        if (!records) return unexpected(records.error());
        archive_records = std::move(*records);
    }
    const auto archived_count = archive_records.size();

    auto impl = std::make_unique<Impl>(path, options);
    impl->archived_count = archived_count;
    if (ordinals.empty()) {
        if (archived_count != 0) {
            return unexpected(err("logdb:corrupt", "journal archive exists without a base segment"));
        }
        // A manifest without a base means the first segment was lost.
        std::error_code manifest_ec;
        if (std::filesystem::exists(impl->manifest_path, manifest_ec)) {
            return unexpected(err("logdb:corrupt", "journal manifest exists without a base segment"));
        }
        if (manifest_ec) return unexpected(err("logdb:io", "cannot stat journal manifest"));
        auto opened = open_exclusive(path);
        if (!opened) return unexpected(opened.error());
        if (!opened->created) {
            return unexpected(err("logdb:corrupt", "journal appeared during open"));
        }
        Segment segment{path, std::move(opened->file), {}, opened->size};
        auto reader = open_position_reader(segment.file.get());
        if (!reader) return unexpected(reader.error());
        segment.reader = std::move(*reader);
        impl->segments.push_back(std::move(segment));
        impl->active = 0;
        impl->live_segment_count = 1;
        if (auto r = impl->initialize_segment(impl->segments.front()); !r) {
            return unexpected(r.error());
        }
        if (auto r = impl->write_manifest(0); !r) return unexpected(r.error());
        impl->total_bytes.store(impl->segments.front().bytes, std::memory_order_relaxed);
        impl->live_bytes.store(impl->segments.front().bytes, std::memory_order_relaxed);
        impl->file_bytes = impl->segments.front().bytes;
        impl->next_group = 0;
    } else {
        const auto highest = ordinals.back();
        if (ordinals.front() != 0 && ordinals.front() != archived_count) {
            return unexpected(err("logdb:corrupt",
                                  "journal live segments do not continue the archive prefix"));
        }
        for (std::size_t i = 1; i < ordinals.size(); ++i) {
            if (ordinals[i] != ordinals[i - 1] + 1) {
                return unexpected(err("logdb:corrupt", "journal segment sequence has a gap"));
            }
        }
        if (archived_count != 0 && highest < archived_count) {
            return unexpected(err("logdb:corrupt", "journal archive covers the active segment"));
        }
        impl->segments.reserve(static_cast<std::size_t>(highest) + 1);
        for (uint32_t ordinal = 0; ordinal <= highest; ++ordinal) {
            const bool has_live = std::binary_search(ordinals.begin(), ordinals.end(), ordinal);
            if (ordinal < archived_count) {
                const auto& record = archive_records[ordinal];
                const auto archive_path = archive_segment_path(archive_root, path, ordinal);
                std::error_code sec;
                if (!std::filesystem::is_regular_file(archive_path, sec) || sec) {
                    return unexpected(err("logdb:corrupt", "journal archive segment is missing"));
                }
                const auto size = std::filesystem::file_size(archive_path, sec);
                if (sec || size != record.bytes) {
                    return unexpected(err("logdb:corrupt", "journal archive segment size mismatch"));
                }
                auto crc = file_crc32c(archive_path);
                if (!crc) return unexpected(crc.error());
                if (*crc != record.file_crc) {
                    return unexpected(err("logdb:corrupt", "journal archive segment CRC mismatch"));
                }
                auto opened = open_exclusive(archive_path);
                if (!opened) return unexpected(opened.error());
                if (opened->created) {
                    return unexpected(err("logdb:corrupt",
                                          "journal archive segment disappeared during open"));
                }
                if (opened->size > options.max_file_bytes) {
                    return unexpected(err("logdb:limit", "journal segment exceeds file limit"));
                }
                Segment segment{archive_path, std::move(opened->file), {}, opened->size, true};
                auto reader = open_position_reader(segment.file.get());
                if (!reader) return unexpected(reader.error());
                segment.reader = std::move(*reader);
                impl->segments.push_back(std::move(segment));
                if (has_live) {
                    std::error_code rec_ec;
                    std::filesystem::remove(segment_path(path, ordinal), rec_ec);
                    if (rec_ec) {
                        OLY_LOG_WARN(logdb, "journal archive live_cleanup_failed ordinal={} what={}",
                                     ordinal, rec_ec.message());
                    }
                }
            } else {
                if (!has_live) {
                    return unexpected(err("logdb:corrupt", "journal segment sequence has a gap"));
                }
                const auto segment_file = segment_path(path, ordinal);
                auto opened = open_exclusive(segment_file);
                if (!opened) return unexpected(opened.error());
                if (opened->created) {
                    return unexpected(err("logdb:corrupt", "journal segment disappeared during open"));
                }
                if (opened->size > options.max_file_bytes) {
                    return unexpected(err("logdb:limit", "journal segment exceeds file limit"));
                }
                Segment segment{segment_file, std::move(opened->file), {}, opened->size, false};
                auto reader = open_position_reader(segment.file.get());
                if (!reader) return unexpected(reader.error());
                segment.reader = std::move(*reader);
                impl->segments.push_back(std::move(segment));
            }
        }
        impl->active = impl->segments.size() - 1;
        impl->live_segment_count = impl->segments.size() - archived_count;
        if (auto r = impl->load_manifest(); !r) return unexpected(r.error());
        if (impl->manifest_present) {
            if (impl->manifest_active > highest) {
                return unexpected(err("logdb:corrupt", "journal manifest references a missing segment"));
            }
            if (impl->manifest_active + 1 < highest) {
                return unexpected(err("logdb:corrupt", "journal manifest does not cover rollover segments"));
            }
        } else if (highest > 0) {
            return unexpected(err("logdb:corrupt", "missing manifest for rollover segments"));
        }
        for (std::size_t i = 0; i < impl->segments.size(); ++i) {
            auto& segment = impl->segments[i];
            const bool last = (i == impl->active);
            auto next = impl->recover_segment(segment, static_cast<uint32_t>(i), last,
                                              /*created=*/false);
            if (!next) return unexpected(next.error());
            if (last) {
                impl->next_group = *next;
                impl->file_bytes = segment.bytes;
            }
        }
        uint64_t live_bytes = 0;
        uint64_t archived_bytes = 0;
        for (const auto& segment : impl->segments) {
            if (segment.archived) archived_bytes += segment.bytes;
            else live_bytes += segment.bytes;
        }
        impl->live_bytes.store(live_bytes, std::memory_order_relaxed);
        impl->archived_bytes.store(archived_bytes, std::memory_order_relaxed);
        impl->total_bytes.store(live_bytes + archived_bytes, std::memory_order_relaxed);
        if (impl->manifest_present && impl->manifest_active + 1 == highest) {
            // Crash between creating a rollover header and advancing the manifest:
            // the extra segment is acceptable only if it has no confirmed groups.
            if (impl->next_group != 0) {
                return unexpected(err("logdb:corrupt", "unmanifested journal segment has confirmed groups"));
            }
            if (auto r = impl->write_manifest(highest); !r) return unexpected(r.error());
        } else if (!impl->manifest_present && highest == 0) {
            // Old single-file root: establish the manifest on first open.
            if (auto r = impl->write_manifest(0); !r) return unexpected(r.error());
        }

        if (archive_enabled && impl->archived_count < highest) {
            auto catalog = open_exclusive(archive_catalog_path);
            if (!catalog) return unexpected(catalog.error());
            if (catalog->created && !archive_records.empty()) {
                return unexpected(err("logdb:corrupt",
                                      "journal archive catalog disappeared during open"));
            }
            if (auto r = truncate_to(catalog->file.get(),
                                     static_cast<uint64_t>(impl->archived_count) *
                                         kArchiveRecordBytes); !r) {
                return unexpected(r.error());
            }
            if (auto r = detail::sync_file(catalog->file.get()); !r) {
                return unexpected(r.error());
            }
            while (impl->archived_count < highest &&
                   (highest - impl->archived_count) > options.retain_live_segments) {
                const auto ordinal = static_cast<uint32_t>(impl->archived_count);
                const auto live_path = segment_path(path, ordinal);
                const auto archive_path = archive_segment_path(archive_root, path, ordinal);
                const auto temp_path = std::filesystem::path(archive_path.string() + ".tmp");
                std::error_code archive_ec;
                std::filesystem::remove(temp_path, archive_ec);
                const auto size = std::filesystem::file_size(live_path, archive_ec);
                if (archive_ec) {
                    OLY_LOG_WARN(logdb, "journal archive_source_failed ordinal={} what={}",
                                 ordinal, archive_ec.message());
                    break;
                }
                auto crc = copy_file_with_crc(live_path, temp_path);
                if (!crc) {
                    OLY_LOG_WARN(logdb, "journal archive_copy_failed ordinal={} code={}",
                                 ordinal, crc.error().code);
                    std::filesystem::remove(temp_path, archive_ec);
                    break;
                }
                std::filesystem::remove(archive_path, archive_ec);
                std::filesystem::rename(temp_path, archive_path, archive_ec);
                if (archive_ec) {
                    OLY_LOG_WARN(logdb, "journal archive_rename_failed ordinal={} what={}",
                                 ordinal, archive_ec.message());
                    std::filesystem::remove(temp_path, archive_ec);
                    break;
                }
#ifndef _WIN32
                auto archive_parent = open_parent(archive_path);
                if (!archive_parent) {
                    OLY_LOG_WARN(logdb, "journal archive_dir_open_failed ordinal={}", ordinal);
                    break;
                }
                if (auto r = detail::sync_file(archive_parent->get()); !r) {
                    OLY_LOG_WARN(logdb, "journal archive_dir_sync_failed ordinal={} code={}",
                                 ordinal, r.error().code);
                    break;
                }
#endif
                if (auto r = append_archive_record(
                        catalog->file.get(),
                        ArchiveRecord{ordinal, static_cast<uint64_t>(size), *crc}); !r) {
                    OLY_LOG_WARN(logdb, "journal archive_catalog_failed ordinal={} code={}",
                                 ordinal, r.error().code);
                    break;
                }
                impl->segments[ordinal].archived = true;
                ++impl->archived_count;
                impl->live_bytes.fetch_sub(static_cast<uint64_t>(size),
                                           std::memory_order_relaxed);
                impl->archived_bytes.fetch_add(static_cast<uint64_t>(size),
                                               std::memory_order_relaxed);
            }
        }
        impl->live_segment_count = impl->segments.size() - impl->archived_count;
        if (impl->live_segment_count > options.max_segments) {
            return unexpected(err("logdb:limit", "journal exceeds live segment limit"));
        }
    }

    // Re-prove the complete readable prefix; this also covers an interrupted rollover.
    for (auto& segment : impl->segments) {
        if (segment.archived) continue;
        if (auto r = impl->sync(segment.file.get()); !r) return unexpected(r.error());
    }
#ifndef _WIN32
    // POSIX file sync does not persist the name. Also do this on recovery in case the
    // creator died between the initial file sync and the directory sync.
    auto parent_dir = open_parent(path);
    if (!parent_dir) return unexpected(parent_dir.error());
    if (auto r = impl->sync(parent_dir->get()); !r) return unexpected(r.error());
#endif
    return std::unique_ptr<SharedJournal>(new SharedJournal(std::move(impl)));
}

Result<std::size_t> SharedJournal::commit_ready(std::span<JournalBatch> batches) {
    if (batches.empty()) return std::size_t{0};
    auto& journal = *impl_;
    if (journal.stopped) return unexpected(err("logdb:stopped", "journal writes are stopped"));

    // Pick the longest prefix fitting one group in a fresh segment. If the active
    // segment no longer has room, seal it and roll before encoding offsets. An
    // over-limit batch cannot be cut and is left for the caller's next attempt.
    const auto capacity = static_cast<std::size_t>(std::min<uint64_t>(
        journal.options.max_group_bytes, journal.options.max_file_bytes - kHeaderBytes));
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
        return unexpected(err("logdb:limit", "journal batch exceeds group or segment capacity"));
    }
    if (journal.file_bytes + group_size > journal.options.max_file_bytes) {
        if (journal.segments[journal.active].bytes <= kHeaderBytes) {
            return unexpected(err("logdb:limit", "journal group exceeds empty segment capacity"));
        }
        if (journal.live_segment_count >= journal.options.max_segments) {
            return unexpected(err("logdb:limit", "journal segment capacity exhausted"));
        }
        if (auto r = journal.roll_segment(); !r) {
            // Creation/header/sync failure leaves the append state ambiguous.
            journal.stopped = true;
            return unexpected(r.error());
        }
    }
    const auto segment_index = static_cast<uint32_t>(journal.active);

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
            prepared.push_back(Record{offset, size, segment_index, sealed.hash});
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
    auto& active_file = journal.segments[segment_index].file;
    if (auto r = check_end(active_file.get(), journal.file_bytes); !r) return unexpected(r.error());
    if (std::fwrite(frame.span().data(), 1, frame.size(), active_file.get()) != frame.size()) {
        return unexpected(err("logdb:io", "journal group write failed"));
    }
    if (auto r = journal.sync(active_file.get()); !r) return unexpected(r.error());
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
    journal.segments[segment_index].bytes = journal.file_bytes;
    journal.total_bytes.fetch_add(frame.size(), std::memory_order_relaxed);
    journal.live_bytes.fetch_add(frame.size(), std::memory_order_relaxed);
    ++journal.next_group;
    journal.stopped = false;
    journal.maybe_log_capacity();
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

bool SharedJournal::contains(const events::StreamRef& stream) const {
    const auto& journal = *impl_;
    const std::shared_lock lock(journal.index_mu);
    const auto it = journal.index.find(stream);
    return it != journal.index.end() && !it->second.records.empty();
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

std::size_t SharedJournal::segment_count() const {
    const std::shared_lock lock(impl_->index_mu);
    return impl_->segments.size();
}

std::uint64_t SharedJournal::total_bytes() const noexcept {
    return impl_->total_bytes.load(std::memory_order_relaxed);
}

SharedJournal::Status SharedJournal::status() const {
    Status out;
    out.max_file_bytes = impl_->options.max_file_bytes;
    out.max_group_bytes = impl_->options.max_group_bytes;
    out.max_segments = impl_->options.max_segments;
    out.retain_live_segments = impl_->options.retain_live_segments;
    out.archive_root = impl_->options.archive_root;
    out.capacity_bytes = impl_->options.max_file_bytes * impl_->options.max_segments;
    out.total_bytes = impl_->total_bytes.load(std::memory_order_relaxed);
    out.live_bytes = impl_->live_bytes.load(std::memory_order_relaxed);
    out.archived_bytes = impl_->archived_bytes.load(std::memory_order_relaxed);
    {
        const std::shared_lock lock(impl_->index_mu);
        out.active_segment = static_cast<std::uint32_t>(impl_->active);
        out.segment_count = impl_->segments.size();
        out.archived_segments = impl_->archived_count;
        out.live_segments = impl_->segments.size() - impl_->archived_count;
    }
    return out;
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
    // One position reader per segment touched by this window; cold reads may run
    // concurrently, so the readers must not be shared between calls. Segment
    // handles are copied under index_mu because rollover appends to the vector.
    std::map<uint32_t, std::unique_ptr<PositionRead>> readers;
    std::vector<std::byte> wire;
    for (std::size_t i = 0; i < window.size(); ++i) {
        const auto& record = window[i];
        auto it = readers.find(record.segment);
        if (it == readers.end()) {
            const std::shared_lock lock(journal.index_mu);
            if (record.segment >= journal.segments.size()) {
                return unexpected(err("logdb:corrupt", "journal record references an unknown segment"));
            }
            auto reader = std::make_unique<PositionRead>(journal.segments[record.segment].reader);
            it = readers.emplace(record.segment, std::move(reader)).first;
        }
        auto fact = read_record(*it->second, wire, record, stream, from_seq + i);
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
    std::map<uint32_t, std::unique_ptr<PositionRead>> readers;
    std::vector<std::byte> wire;
    while (end != 0 && remaining != 0 && out.events.size() < limit) {
        const auto count = std::min({end, remaining, window.size()});
        const auto start = end - count;
        {
            const std::shared_lock lock(journal.index_mu);
            std::copy_n(prefix.records->data() + start, count, window.begin());
        }
        for (std::size_t i = count; i != 0; --i) {
            const auto& record = window[i - 1];
            auto it = readers.find(record.segment);
            if (it == readers.end()) {
                const std::shared_lock lock(journal.index_mu);
                if (record.segment >= journal.segments.size()) {
                    return unexpected(err("logdb:corrupt", "journal record references an unknown segment"));
                }
                auto reader = std::make_unique<PositionRead>(journal.segments[record.segment].reader);
                it = readers.emplace(record.segment, std::move(reader)).first;
            }
            auto fact = read_record(*it->second, wire, record, stream, start + i - 1);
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
