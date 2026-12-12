#include <oly/app/task_handoff_spool.hpp>

#include <algorithm>
#include <cerrno>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace oly::app {
namespace {
constexpr const char* prefix = "app.task_handoff_spool.";
constexpr const char* lock_name = ".oly-handoff.lock";
Error failure(const char* code, std::string detail = {}) {
    return err(std::string(prefix) + code, std::move(detail));
}
Error os_failure(const char* operation) {
#ifdef _WIN32
    const auto number = GetLastError();
#else
    const auto number = errno;
#endif
    return failure("io", std::string(operation) + ": OS error " + std::to_string(number));
}
Error unknown(Error cause) {
    return failure("publication_unknown", cause.code + ": " + cause.message);
}
#ifdef _WIN32
using Native = HANDLE;
const Native invalid_native = INVALID_HANDLE_VALUE;
#else
using Native = int;
constexpr Native invalid_native = -1;
#endif
struct File {
    Native value{invalid_native};
    File() = default;
    explicit File(Native v) : value(v) {}
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    File(File&& other) noexcept : value(std::exchange(other.value, invalid_native)) {}
    File& operator=(File&& other) noexcept {
        if (this != &other) { discard(); value = std::exchange(other.value, invalid_native); }
        return *this;
    }
    ~File() { discard(); }
    bool valid() const { return value != invalid_native; }
    Result<void> close() {
        if (!valid()) return {};
        auto v = std::exchange(value, invalid_native);
#ifdef _WIN32
        if (!CloseHandle(v)) return unexpected(os_failure("CloseHandle"));
#else
        // Do not retry close(EINTR): on common local platforms the descriptor has
        // already been released, and retry could close a different thread's fd.
        if (::close(v) != 0) return unexpected(os_failure("close"));
#endif
        return {};
    }
    void discard() noexcept {
        if (!valid()) return;
#ifdef _WIN32
        CloseHandle(std::exchange(value, invalid_native));
#else
        ::close(std::exchange(value, invalid_native));
#endif
    }
};
Result<std::uint64_t> regular_size(const File& file) {
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file.value, &info))
        return unexpected(os_failure("GetFileInformationByHandle"));
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        GetFileType(file.value) != FILE_TYPE_DISK)
        return unexpected(failure("unsafe_entry", "Expected regular non-reparse file"));
    return (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
#else
    struct stat info{};
    if (fstat(file.value, &info) != 0) return unexpected(os_failure("fstat"));
    if (!S_ISREG(info.st_mode) || info.st_size < 0)
        return unexpected(failure("unsafe_entry", "Expected regular file"));
    return static_cast<std::uint64_t>(info.st_size);
#endif
}
Result<void> flush(const File& file) {
#ifdef _WIN32
    if (!FlushFileBuffers(file.value)) return unexpected(os_failure("FlushFileBuffers"));
#else
    int rc;
    do { rc = fsync(file.value); } while (rc != 0 && errno == EINTR);
    if (rc != 0) return unexpected(os_failure("fsync"));
#endif
    return {};
}
bool canonical_id(std::string_view text, CommandId& id) {
    auto parsed = CommandId::from_string(text);
    if (!parsed || parsed->is_nil() || parsed->str() != text) return false;
    id = *parsed;
    return true;
}
struct Entry {
    std::string name;
    CommandId id;
    std::uint64_t size{};
    bool temporary{};
};
struct Inventory {
    std::vector<Entry> entries;
    std::uint64_t bytes{};
};
} // namespace

struct TaskHandoffSpool::Impl {
    Options options;
    File root;
    File lock;
    mutable std::mutex mutex;
    mutable UlidFactory names;

    explicit Impl(Options value) : options(std::move(value)) {}
    bool fault(FaultStage stage) const {
        return options.fault_hook && options.fault_hook(stage);
    }
    Result<File> open_file(const std::string& name, bool create = false,
                           bool writable = false) const {
#ifdef _WIN32
        auto path = options.directory / name;
        File file(CreateFileW(path.c_str(), GENERIC_READ | (writable || create ? GENERIC_WRITE : 0),
                              FILE_SHARE_READ, nullptr, create ? CREATE_NEW : OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
#else
        int flags = (writable || create ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        if (create) flags |= O_CREAT | O_EXCL;
        File file(openat(root.value, name.c_str(), flags, 0600));
#endif
        if (!file.valid()) return unexpected(os_failure("open regular file"));
        auto size = regular_size(file);
        if (!size) return unexpected(size.error());
        return file;
    }

    Result<Inventory> inventory() const {
        Inventory out;
        std::error_code ec;
        std::filesystem::directory_iterator it(options.directory, ec), end;
        if (ec) return unexpected(failure("io", "directory scan: " + ec.message()));
        for (; it != end; it.increment(ec)) {
            if (ec) return unexpected(failure("io", "directory scan: " + ec.message()));
            const auto status = it->symlink_status(ec);
            if (ec) return unexpected(failure("io", "entry status: " + ec.message()));
            if (!std::filesystem::is_regular_file(status) || std::filesystem::is_symlink(status))
                return unexpected(failure("unsafe_entry", "Nonregular spool entry"));
            // Only ASCII is accepted; avoid locale-dependent narrow conversion of
            // an arbitrary administrator-created Unicode filename on Windows.
            const auto native_name = it->path().filename().u8string();
            std::string name;
            name.reserve(native_name.size());
            for (auto c : native_name) {
                if (static_cast<unsigned char>(c) > 127)
                    return unexpected(failure("unknown_entry", "Non-ASCII spool filename"));
                name.push_back(static_cast<char>(c));
            }
            if (name == lock_name) {
                auto size = regular_size(lock);
                if (!size) return unexpected(size.error());
                if (*size != 0) return unexpected(failure("unsafe_entry", "Nonempty lock file"));
                continue;
            }
            auto file = open_file(name);
            if (!file) return unexpected(file.error());
            auto size = regular_size(*file);
            if (!size) return unexpected(size.error());
            auto closed = file->close();
            if (!closed) return unexpected(closed.error());
            Entry entry;
            entry.name = std::move(name); entry.size = *size;
            if (entry.name.size() == 34 && entry.name.ends_with(".pending") &&
                canonical_id(std::string_view(entry.name).substr(0, 26), entry.id)) {
                if (entry.size > cell_svc::max_task_handoff_snapshot_bytes)
                    return unexpected(failure("invalid_frame", "Committed frame exceeds codec limit"));
            } else if (entry.name.size() == 57 && entry.name[26] == '.' && entry.name.ends_with(".tmp") &&
                       canonical_id(std::string_view(entry.name).substr(0, 26), entry.id)) {
                CommandId suffix;
                if (!canonical_id(std::string_view(entry.name).substr(27, 26), suffix))
                    return unexpected(failure("unknown_entry", "Malformed temporary filename"));
                entry.temporary = true;
            } else {
                return unexpected(failure("unknown_entry", "Unrecognized spool filename"));
            }
            if (out.entries.size() >= options.max_files || entry.size > options.max_total_bytes - out.bytes)
                return unexpected(failure("capacity", "Existing files exceed configured bounds"));
            out.bytes += entry.size;
            out.entries.push_back(std::move(entry));
        }
        if (ec) return unexpected(failure("io", "directory scan: " + ec.message()));
        std::sort(out.entries.begin(), out.entries.end(), [](const Entry& a, const Entry& b) {
            // Match scan's decoded-ID cursor comparison. The current shared ULID
            // formatter does not preserve numeric byte order lexicographically.
            if (a.id != b.id) return a.id < b.id;
            return a.name < b.name;
        });
        return out;
    }

    Result<std::vector<std::byte>> load(const Entry& entry) const {
        auto file = open_file(entry.name);
        if (!file) return unexpected(file.error());
        auto size = regular_size(*file);
        if (!size) return unexpected(size.error());
        if (*size != entry.size || *size > cell_svc::max_task_handoff_snapshot_bytes)
            return unexpected(failure("invalid_frame", "File size changed or exceeds codec bound"));
        std::vector<std::byte> bytes(static_cast<std::size_t>(*size));
        std::size_t offset{};
        while (offset < bytes.size()) {
#ifdef _WIN32
            DWORD count{};
            const auto request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1024 * 1024));
            if (!ReadFile(file->value, bytes.data() + offset, request, &count, nullptr))
                return unexpected(os_failure("ReadFile"));
#else
            auto count = ::read(file->value, bytes.data() + offset, bytes.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) return unexpected(os_failure("read"));
#endif
            if (count == 0) return unexpected(failure("invalid_frame", "Short file read"));
            offset += static_cast<std::size_t>(count);
        }
        // Check EOF too, rather than accepting an appended malformed suffix.
        std::byte extra{};
#ifdef _WIN32
        DWORD count{};
        if (!ReadFile(file->value, &extra, 1, &count, nullptr)) return unexpected(os_failure("ReadFile EOF"));
#else
        ssize_t count;
        do { count = ::read(file->value, &extra, 1); } while (count < 0 && errno == EINTR);
        if (count < 0) return unexpected(os_failure("read EOF"));
#endif
        if (count != 0) return unexpected(failure("invalid_frame", "File grew during read"));
        auto closed = file->close();
        if (!closed) return unexpected(closed.error());
        return bytes;
    }
    Result<cell_svc::TaskHandoffSnapshot> decode(const Entry& entry,
                                                std::span<const std::byte> bytes) const {
        auto snapshot = cell_svc::decode_task_handoff_snapshot(bytes);
        if (!snapshot) return unexpected(failure("invalid_frame", snapshot.error().code));
        if (snapshot->store_namespace != options.store_namespace || snapshot->partition != options.partition)
            return unexpected(failure("scope", "Snapshot namespace/partition differs from spool"));
        if (snapshot->handoff_id != entry.id)
            return unexpected(failure("identity", "Snapshot ID differs from filename"));
        return snapshot;
    }
    Result<void> validate(const Inventory& inv) const {
        for (const auto& entry : inv.entries) {
            if (entry.temporary) continue;
            auto bytes = load(entry);
            if (!bytes) return unexpected(bytes.error());
            auto value = decode(entry, *bytes);
            if (!value) return unexpected(value.error());
        }
        return {};
    }
    Result<void> sync_directory() const {
        if (fault(FaultStage::dir_sync)) return unexpected(failure("injected", "dir_sync"));
#ifdef _WIN32
        // FlushFileBuffers on a directory is not a supported durability primitive.
        // Initial publication instead uses checked MOVEFILE_WRITE_THROUGH. Replay
        // checks the existing file flush and relies on those local move semantics.
        return {};
#else
        return flush(root);
#endif
    }
    Result<void> sync_existing(const Entry& entry) const {
        auto file = open_file(entry.name, false, true);
        if (!file) return unexpected(file.error());
        if (fault(FaultStage::file_sync)) return unexpected(failure("injected", "file_sync"));
        auto synced = flush(*file);
        if (!synced) return unexpected(synced.error());
        auto closed = file->close();
        if (!closed) return unexpected(closed.error());
        if (fault(FaultStage::close)) return unexpected(failure("injected", "close"));
        return sync_directory();
    }
};

TaskHandoffSpool::TaskHandoffSpool(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
TaskHandoffSpool::~TaskHandoffSpool() = default;
TaskHandoffSpool::TaskHandoffSpool(TaskHandoffSpool&&) noexcept = default;
TaskHandoffSpool& TaskHandoffSpool::operator=(TaskHandoffSpool&&) noexcept = default;

Result<std::unique_ptr<TaskHandoffSpool>> TaskHandoffSpool::open(Options options) {
    if (options.directory.empty() || options.store_namespace.is_nil() || options.max_files == 0 ||
        options.max_total_bytes == 0 || options.partition.value >= cell::virtual_partition_count)
        return unexpected(failure("options", "Invalid spool options"));
    // Resolve relative paths once; changing process cwd must not redirect a spool.
    std::error_code ec;
    options.directory = std::filesystem::absolute(options.directory, ec);
    if (ec) return unexpected(failure("io", "absolute directory: " + ec.message()));
    // A trailing separator or '/.' must not hide a symlink root from no-follow.
    options.directory = options.directory.lexically_normal();
    while (options.directory != options.directory.root_path() && options.directory.filename().empty())
        options.directory = options.directory.parent_path();
    auto impl = std::make_unique<Impl>(std::move(options));
#ifdef _WIN32
    impl->root = File(CreateFileW(impl->options.directory.c_str(), FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!impl->root.valid()) return unexpected(os_failure("open spool directory"));
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(impl->root.value, &info))
        return unexpected(os_failure("directory attributes"));
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return unexpected(failure("unsafe_root", "Expected non-reparse directory"));
    auto lock_path = impl->options.directory / lock_name;
    impl->lock = File(CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                 OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!impl->lock.valid()) return unexpected(os_failure("acquire spool lock"));
#else
    impl->root = File(::open(impl->options.directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!impl->root.valid()) return unexpected(os_failure("open spool directory"));
    impl->lock = File(openat(impl->root.value, lock_name, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600));
    if (!impl->lock.valid()) return unexpected(os_failure("open spool lock"));
    if (flock(impl->lock.value, LOCK_EX | LOCK_NB) != 0)
        return unexpected(os_failure("acquire spool lock"));
#endif
    auto size = regular_size(impl->lock);
    if (!size) return unexpected(size.error());
    if (*size != 0) return unexpected(failure("unsafe_entry", "Nonempty lock file"));
    // Validate eagerly while the exclusive lock is held, before exposing a spool.
    auto inv = impl->inventory();
    if (!inv) return unexpected(inv.error());
    auto valid = impl->validate(*inv);
    if (!valid) return unexpected(valid.error());
    return std::unique_ptr<TaskHandoffSpool>(new TaskHandoffSpool(std::move(impl)));
}

Result<TaskHandoffSpool::PublishReport> TaskHandoffSpool::publish(
    const cell_svc::TaskHandoffSnapshot& snapshot) const {
    return publish(cell_svc::TaskHandoffSnapshotView{snapshot.store_namespace, snapshot.handoff_id,
                                                  snapshot.partition, snapshot.source_epoch, snapshot.handoff});
}

Result<TaskHandoffSpool::PublishReport> TaskHandoffSpool::publish(
    cell_svc::TaskHandoffSnapshotView snapshot) const {
    if (!impl_) return unexpected(failure("closed"));
    std::lock_guard guard(impl_->mutex);
    if (snapshot.store_namespace != impl_->options.store_namespace || snapshot.partition != impl_->options.partition)
        return unexpected(failure("scope", "Snapshot namespace/partition differs from spool"));
    auto bytes = cell_svc::encode_task_handoff_snapshot(snapshot);
    if (!bytes) return unexpected(bytes.error());
    // We cannot establish that this ID is absent if preliminary filesystem I/O
    // fails: a previous call may already have published it before losing sync
    // confirmation. Preserve that uncertainty on retries; definite evidence
    // validation failures (scope, identity, corruption, capacity) stay distinct.
    const auto preliminary_error = [](const Error& cause) {
        return cause.code == "app.task_handoff_spool.io" ? unknown(cause) : cause;
    };
    auto inv = impl_->inventory();
    if (!inv) return unexpected(preliminary_error(inv.error()));
    auto valid = impl_->validate(*inv);
    if (!valid) return unexpected(preliminary_error(valid.error()));
    for (const auto& entry : inv->entries) {
        if (entry.temporary || entry.id != snapshot.handoff_id) continue;
        auto existing = impl_->load(entry);
        if (!existing) return unexpected(unknown(existing.error()));
        if (*existing != *bytes) return unexpected(failure("conflict", "Handoff ID already has different bytes"));
        auto synced = impl_->sync_existing(entry);
        if (!synced) return unexpected(unknown(synced.error()));
        return PublishReport{PublicationState::confirmed, true};
    }
    // Reserve the entire staging footprint before creating anything. POSIX link
    // publication briefly retains both names (also if unlink subsequently fails),
    // so conservatively charge both entries and both logical file lengths. This
    // needs one spare slot/frame beyond the eventual retained set on POSIX.
#ifdef _WIN32
    constexpr std::size_t reservation = 1;
#else
    constexpr std::size_t reservation = 2;
#endif
    if (reservation > impl_->options.max_files - inv->entries.size() ||
        bytes->size() > (impl_->options.max_total_bytes - inv->bytes) / reservation)
        return unexpected(failure("capacity", "Insufficient bounded staging capacity"));
    const auto final_name = snapshot.handoff_id.str() + ".pending";
    const auto temp_name = snapshot.handoff_id.str() + "." + impl_->names.next().str() + ".tmp";
    auto file = impl_->open_file(temp_name, true, true);
    if (!file) return unexpected(file.error());
    // Failed temps remain evidence and consume capacity; there is no sweeping.
    std::size_t offset{};
    while (offset < bytes->size()) {
        if (impl_->fault(FaultStage::write)) return unexpected(failure("injected", "write"));
#ifdef _WIN32
        DWORD count{};
        const auto request = static_cast<DWORD>(std::min<std::size_t>(bytes->size() - offset, 1024 * 1024));
        if (!WriteFile(file->value, bytes->data() + offset, request, &count, nullptr))
            return unexpected(os_failure("WriteFile"));
#else
        auto count = ::write(file->value, bytes->data() + offset, bytes->size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return unexpected(os_failure("write"));
#endif
        if (count == 0) return unexpected(failure("io", "Zero-length write"));
        offset += static_cast<std::size_t>(count);
    }
    if (impl_->fault(FaultStage::file_sync)) return unexpected(failure("injected", "file_sync"));
    auto synced = flush(*file);
    if (!synced) return unexpected(synced.error());
    auto closed = file->close();
    if (!closed) return unexpected(closed.error());
    if (impl_->fault(FaultStage::close)) return unexpected(failure("injected", "close"));
    if (impl_->fault(FaultStage::publish)) return unexpected(failure("injected", "publish"));
#ifdef _WIN32
    const auto temp_path = impl_->options.directory / temp_name;
    const auto final_path = impl_->options.directory / final_name;
    if (!MoveFileExW(temp_path.c_str(), final_path.c_str(), MOVEFILE_WRITE_THROUGH))
        return unexpected(unknown(os_failure("MoveFileExW WRITE_THROUGH")));
#else
    if (linkat(impl_->root.value, temp_name.c_str(), impl_->root.value, final_name.c_str(), 0) != 0)
        return unexpected(unknown(os_failure("linkat no replacement")));
    if (unlinkat(impl_->root.value, temp_name.c_str(), 0) != 0)
        return unexpected(unknown(os_failure("unlink published temporary name")));
#endif
    auto parent_synced = impl_->sync_directory();
    if (!parent_synced) return unexpected(unknown(parent_synced.error()));
    return PublishReport{PublicationState::confirmed, false};
}

Result<std::vector<CommandId>> TaskHandoffSpool::scan(std::optional<CommandId> after,
                                                     std::size_t limit) const {
    if (!impl_) return unexpected(failure("closed"));
    std::lock_guard guard(impl_->mutex);
    if (limit == 0)
        return unexpected(failure("page_limit", "Page limit must be positive"));
    limit = std::min(limit, impl_->options.max_files);
    auto inv = impl_->inventory();
    if (!inv) return unexpected(inv.error());
    auto valid = impl_->validate(*inv);
    if (!valid) return unexpected(valid.error());
    std::vector<CommandId> ids;
    for (const auto& entry : inv->entries) {
        if (entry.temporary || (after && entry.id <= *after)) continue;
        if (ids.size() == limit) break;
        ids.push_back(entry.id);
    }
    return ids;
}

Result<cell_svc::TaskHandoffSnapshot> TaskHandoffSpool::read(CommandId id) const {
    if (!impl_) return unexpected(failure("closed"));
    std::lock_guard guard(impl_->mutex);
    if (id.is_nil()) return unexpected(failure("identity", "Nil handoff ID"));
    auto inv = impl_->inventory();
    if (!inv) return unexpected(inv.error());
    auto valid = impl_->validate(*inv);
    if (!valid) return unexpected(valid.error());
    for (const auto& entry : inv->entries) {
        if (entry.temporary || entry.id != id) continue;
        auto bytes = impl_->load(entry);
        if (!bytes) return unexpected(bytes.error());
        return impl_->decode(entry, *bytes);
    }
    return unexpected(failure("not_found"));
}

} // namespace oly::app
