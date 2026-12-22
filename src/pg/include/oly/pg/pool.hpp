// OLY · pg —— shared bounded libpq connection pool for the PostgreSQL adapters.
//
// Every adapter leases one dedicated PGconn per operation and returns it when the
// operation ends. The pool only owns slot assignment; no connection is shared by
// concurrent operations. Two historical modes are supported without changing
// behaviour:
//   * lazy:        broken slots are reopened on the next acquire; release only frees
//                  the slot (budget/memory/timeline). Waiting/opening runs under the
//                  pool mutex, exactly as before.
//   * closeable:   acquire/release are close-aware; release rolls back an aborted
//                  transaction and drops unhealthy connections; close_all notifies
//                  waiters (director/entitlement).
#pragma once

#include "oly/core/error.hpp"
#include "oly/core/result.hpp"

#include <libpq-fe.h>

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace oly::pg {

struct PoolOptions {
    std::string connection_string;
    int statement_timeout_ms{30000};
    int lock_timeout_ms{5000};
    int pool_size{4};
    int pool_acquire_timeout_ms{5000};
};

struct PoolVocabulary {
    std::string_view open_failed_code;
    std::string_view open_failed_message;
    std::string_view exhausted_code;
    std::string_view exhausted_message;
    // Only consulted in closeable mode.
    std::string_view closed_code;
    std::string_view closed_message;
};

enum class PoolMode { lazy, closeable };

class ConnectionPool {
public:
    class Lease {
    public:
        Lease() = default;
        Lease(ConnectionPool* owner, PGconn* conn, std::size_t slot)
            : owner_(owner), conn(conn), slot(slot) {}
        ~Lease() {
            if (owner_) owner_->release(slot, conn);
        }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept
            : owner_(other.owner_), conn(other.conn), slot(other.slot) {
            other.owner_ = nullptr;
            other.conn = nullptr;
        }
        Lease& operator=(Lease&&) = delete;

        PGconn* conn{};
        std::size_t slot{};

    private:
        ConnectionPool* owner_{};
    };

    ConnectionPool(PoolOptions options, PoolVocabulary vocabulary, PoolMode mode);
    ~ConnectionPool();
    ConnectionPool(const ConnectionPool&) = delete;
    ConnectionPool& operator=(const ConnectionPool&) = delete;

    // Opens one connection with the mode-specific session settings. Never throws;
    // returns nullptr on any failure (callers own the module-specific error text).
    PGconn* open_connection() const;

    // Installs the connection opened and schema-verified by store open() into slot 0.
    void adopt_first(PGconn* conn);

    Result<Lease> acquire();
    void close_all();

private:
    void release(std::size_t slot, PGconn* conn);

    PoolOptions options_;
    PoolVocabulary vocabulary_;
    PoolMode mode_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<PGconn*> connections_;
    std::vector<bool> busy_;
    bool closed_{false};
};

} // namespace oly::pg
