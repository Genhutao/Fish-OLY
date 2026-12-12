// Bounded local recovery evidence, never installation or current ownership authority.
#pragma once

#include <oly/cell_svc/task_handoff_codec.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace oly::app {

class TaskHandoffSpool final {
public:
    // Blocking host shutdown/recovery domain ONLY. Never call on a reactor or IO
    // loop. The instance mutex serializes complete filesystem operations, including
    // flush and capacity checks; this is not a short event-loop critical section.
    enum class FaultStage { write, file_sync, close, publish, dir_sync };
    enum class PublicationState { confirmed };
    struct PublishReport {
        PublicationState state{PublicationState::confirmed};
        bool replayed{};
    };
    struct Options {
        // Existing, preprovisioned directory owned by a trusted administrator.
        // Root symlinks/reparse points and nonregular entries are rejected. Ancestors
        // and concurrent administrator mutation are outside the trust boundary.
        std::filesystem::path directory;
        ContentId store_namespace;
        cell::PartitionId partition;
        // Includes retained .pending AND orphan .tmp files; excludes the one lock
        // file. No evidence is auto-deleted, including failed publication temps.
        // POSIX reserves two entries/frame lengths during link publication;
        // Windows reserves one. Thus POSIX needs a spare slot beyond retained files.
        std::size_t max_files{256};
        std::uint64_t max_total_bytes{256ULL * 1024 * 1024};
        // Optional per-instance fault injection: true simulates failure at the
        // named operation (close still releases the native handle). Called under
        // the instance mutex; must not throw or reenter.
        std::function<bool(FaultStage)> fault_hook;
    };

    // Owns an exclusive OS lock until destruction. Windows uses no sharing;
    // POSIX uses nonblocking flock. Reopening after failure releases all handles.
    static Result<std::unique_ptr<TaskHandoffSpool>> open(Options options);
    ~TaskHandoffSpool();
    TaskHandoffSpool(TaskHandoffSpool&&) noexcept;
    TaskHandoffSpool& operator=(TaskHandoffSpool&&) noexcept;
    TaskHandoffSpool(const TaskHandoffSpool&) = delete;
    TaskHandoffSpool& operator=(const TaskHandoffSpool&) = delete;

    // Never consumes or modifies the caller's recovery evidence. Identity is
    // handoff_id.str()+".pending"; a different byte sequence is an ID conflict.
    // Exact-byte retries sync the file and directory before reporting replayed.
    // All errors preserve caller ownership; code
    // "app.task_handoff_spool.publication_unknown" means the final may exist:
    // retain the same ID/bytes and retry. No success means business installation.
    // POSIX checks file fsync, close, link/unlink and parent fsync. Windows checks
    // FlushFileBuffers, CloseHandle and MoveFileExW(MOVEFILE_WRITE_THROUGH), with
    // no replacement. This assumes a local filesystem honoring these operations,
    // not universal power-loss/HA durability; Windows directory flush is not used.
    Result<PublishReport> publish(const cell_svc::TaskHandoffSnapshot& snapshot) const;
    Result<PublishReport> publish(cell_svc::TaskHandoffSnapshotView snapshot) const;

    // Bounded keyset page in numeric ULID order, exclusively after the cursor.
    // Zero limit is invalid; larger limits are clamped to max_files. Calls are
    // serialized within an instance. Every committed entry is validated, even
    // outside the requested page. Unknown
    // names, malformed frames, scope/filename mismatches and excess capacity fail
    // closed. Orphan temps are counted but are never decoded/replayed/deleted.
    Result<std::vector<CommandId>> scan(std::optional<CommandId> after = {},
                                        std::size_t limit = 64) const;
    Result<cell_svc::TaskHandoffSnapshot> read(CommandId id) const;

private:
    struct Impl;
    explicit TaskHandoffSpool(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::app
