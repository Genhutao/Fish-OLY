// OLY · pg —— shared bounded libpq connection pool implementation.
#include "oly/pg/pool.hpp"

#include <algorithm>
#include <chrono>

namespace oly::pg {
namespace {

Error vocabulary_error(std::string_view code, std::string_view message) {
    return err(std::string{code}, std::string{message});
}

} // namespace

ConnectionPool::ConnectionPool(PoolOptions options, PoolVocabulary vocabulary, PoolMode mode)
    : options_(std::move(options)), vocabulary_(vocabulary), mode_(mode) {
    const auto slots = static_cast<std::size_t>(std::max(options_.pool_size, 1));
    connections_.assign(slots, nullptr);
    busy_.assign(slots, false);
}

ConnectionPool::~ConnectionPool() { close_all(); }

PGconn* ConnectionPool::open_connection() const {
    PGconn* conn = PQconnectdb(options_.connection_string.c_str());
    if (!conn || PQstatus(conn) != CONNECTION_OK) {
        if (conn) PQfinish(conn);
        return nullptr;
    }
    if (mode_ == PoolMode::lazy) {
        if (options_.statement_timeout_ms > 0) {
            const std::string statement =
                "SET statement_timeout = " + std::to_string(options_.statement_timeout_ms);
            PGresult* set_result = PQexec(conn, statement.c_str());
            if (set_result) PQclear(set_result);
        }
        if (options_.lock_timeout_ms > 0) {
            const std::string lock =
                "SET lock_timeout = " + std::to_string(options_.lock_timeout_ms);
            PGresult* lock_result = PQexec(conn, lock.c_str());
            if (lock_result) PQclear(lock_result);
        }
        PGresult* encoding = PQexec(conn, "SET client_encoding TO 'UTF8'");
        if (encoding) PQclear(encoding);
        return conn;
    }
    const std::string timeout = std::to_string(options_.statement_timeout_ms);
    const std::string lock_timeout = std::to_string(options_.lock_timeout_ms);
    PGresult* r1 = PQexec(conn, ("SET statement_timeout = " + timeout).c_str());
    if (!r1 || (PQresultStatus(r1) != PGRES_COMMAND_OK &&
                PQresultStatus(r1) != PGRES_TUPLES_OK)) {
        if (r1) PQclear(r1);
        PQfinish(conn);
        return nullptr;
    }
    PQclear(r1);
    PGresult* r2 = PQexec(conn, ("SET lock_timeout = " + lock_timeout).c_str());
    if (!r2 || (PQresultStatus(r2) != PGRES_COMMAND_OK &&
                PQresultStatus(r2) != PGRES_TUPLES_OK)) {
        if (r2) PQclear(r2);
        PQfinish(conn);
        return nullptr;
    }
    PQclear(r2);
    PGresult* r3 = PQexec(conn, "SET client_encoding TO 'UTF8'");
    if (r3) PQclear(r3);
    return conn;
}

void ConnectionPool::adopt_first(PGconn* conn) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (!connections_.empty()) connections_[0] = conn;
}

Result<ConnectionPool::Lease> ConnectionPool::acquire() {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(options_.pool_acquire_timeout_ms);
    std::unique_lock<std::mutex> lock(mutex_);
    if (mode_ == PoolMode::lazy) {
        for (;;) {
            for (std::size_t i = 0; i < busy_.size(); ++i) {
                if (busy_[i]) continue;
                PGconn* conn = connections_[i];
                if (!conn || PQstatus(conn) != CONNECTION_OK) {
                    if (conn) {
                        PQfinish(conn);
                        connections_[i] = nullptr;
                    }
                    conn = open_connection();
                    connections_[i] = conn;
                }
                if (!conn) {
                    return unexpected(vocabulary_error(vocabulary_.open_failed_code,
                                                       vocabulary_.open_failed_message));
                }
                busy_[i] = true;
                return Lease{this, conn, i};
            }
            if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
                return unexpected(vocabulary_error(vocabulary_.exhausted_code,
                                                   vocabulary_.exhausted_message));
            }
        }
    }
    for (;;) {
        if (closed_) {
            return unexpected(
                vocabulary_error(vocabulary_.closed_code, vocabulary_.closed_message));
        }
        for (std::size_t i = 0; i < busy_.size(); ++i) {
            if (busy_[i]) continue;
            if (connections_[i] == nullptr) {
                lock.unlock();
                PGconn* conn = open_connection();
                lock.lock();
                if (closed_) {
                    if (conn) PQfinish(conn);
                    return unexpected(
                        vocabulary_error(vocabulary_.closed_code, vocabulary_.closed_message));
                }
                if (!conn) {
                    return unexpected(vocabulary_error(vocabulary_.open_failed_code,
                                                       vocabulary_.open_failed_message));
                }
                connections_[i] = conn;
            }
            busy_[i] = true;
            return Lease{this, connections_[i], i};
        }
        if (!cv_.wait_until(lock, deadline, [&] {
                return closed_ ||
                       std::any_of(busy_.begin(), busy_.end(), [](bool value) { return !value; });
            })) {
            return unexpected(vocabulary_error(vocabulary_.exhausted_code,
                                               vocabulary_.exhausted_message));
        }
    }
}

void ConnectionPool::release(std::size_t slot, PGconn* conn) {
    if (mode_ == PoolMode::lazy) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (slot < busy_.size()) busy_[slot] = false;
        cv_.notify_one();
        return;
    }
    bool healthy = conn != nullptr && PQstatus(conn) == CONNECTION_OK;
    if (healthy) {
        // Only an aborted/open transaction needs a rollback; a committed connection is
        // already idle (issuing ROLLBACK there just logs a server warning). A broken or
        // unknown transaction state drops the slot instead of leaking it into reuse.
        const auto tx = PQtransactionStatus(conn);
        if (tx == PQTRANS_INTRANS || tx == PQTRANS_INERROR) {
            PGresult* r = PQexec(conn, "ROLLBACK");
            if (r) PQclear(r);
        } else if (tx != PQTRANS_IDLE) {
            healthy = false;
        }
        if (healthy && PQstatus(conn) != CONNECTION_OK) healthy = false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot < connections_.size()) {
        if (!healthy && connections_[slot]) {
            PQfinish(connections_[slot]);
            connections_[slot] = nullptr;
        }
        busy_[slot] = false;
    } else if (conn) {
        PQfinish(conn);
    }
    cv_.notify_one();
}

void ConnectionPool::close_all() {
    std::lock_guard<std::mutex> guard(mutex_);
    if (mode_ == PoolMode::closeable) closed_ = true;
    for (PGconn*& conn : connections_) {
        if (conn) PQfinish(conn);
        conn = nullptr;
    }
    busy_.assign(connections_.size(), false);
    if (mode_ == PoolMode::closeable) cv_.notify_all();
}

} // namespace oly::pg
