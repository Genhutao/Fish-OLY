// OLY · app: pure-text model TaskExecutor.
//
// This executor is a same-lane state machine: prepare/start/poll/request_cancel
// must all be called on the assembly-owned serial storage lane. It performs no
// blocking call inline; the completion source owns its own IO domain and reports
// readiness through the atomic hint below.
//
// Lifetime: the source is held by shared_ptr. The provider Ready callback only
// captures a shared_ptr<std::atomic<bool>>, so a late callback after executor
// destruction cannot touch executor state. The production adapter borrows an
// HttpLLMProvider reference; its provider must outlive the adapter and executor.
//
// Publication is bounded: at most TaskExecutor::completion_capacity (64)
// completions may be queued or publishable, and at most max_in_flight jobs may
// be in flight. Cancellation atomically closes one attempt's publication gate
// via the source's take_or_abort; a result already published before cancellation
// is preserved for poll.
#pragma once

#include "oly/cell_svc/task_runner.hpp"
#include "oly/gateway/gateway.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace oly::gateway {
class HttpLLMProvider;
}

namespace oly::app {

// Narrow async completion boundary. Implementations must be non-blocking:
//  * begin_notified registers + starts IO and returns immediately;
//  * take returns a ready completion or nullopt, never waits;
//  * take_or_abort atomically closes publication and never throws. Every result
//    published before the close MUST be returned with ownership; nullopt proves
//    none was published. After return no later result (or Ready callback) may be
//    published for that ref, including when a published result was returned.
// A take exception is followed by this no-throw close; an already-published
// success must still be returned and must never be downgraded to unknown.
class TextCompletionSource {
public:
    using Ready = gateway::LLMProvider::Ready;

    virtual ~TextCompletionSource() = default;
    virtual bool begin_notified(const gateway::CompletionRequest& request, std::uint64_t ref,
                                Ready ready) = 0;
    virtual std::optional<gateway::Completion> take(std::uint64_t ref) = 0;
    virtual std::optional<gateway::Completion> take_or_abort(std::uint64_t ref) noexcept = 0;
};

// Production adapter. Borrows the provider; the provider must outlive this object.
class HttpTextCompletionSource final : public TextCompletionSource {
public:
    explicit HttpTextCompletionSource(gateway::HttpLLMProvider& provider) noexcept;

    bool begin_notified(const gateway::CompletionRequest& request, std::uint64_t ref,
                        Ready ready) override;
    std::optional<gateway::Completion> take(std::uint64_t ref) override;
    std::optional<gateway::Completion> take_or_abort(std::uint64_t ref) noexcept override;

private:
    gateway::HttpLLMProvider& provider_;
};

struct TextTaskExecutorOptions {
    // 1..32 simultaneous started dispatches. The 64-completion cap is fixed by
    // the TaskExecutor contract, not by this option.
    std::uint32_t max_in_flight{4};
    // Trusted configuration of the injected source. All three are mandatory and
    // must match the decoded envelope exactly, including case. Composition must
    // bind these values to the actual provider configuration; a configuration
    // change fences old queued tasks before any outbound call.
    std::string trusted_provider;
    std::string trusted_model;
    std::string trusted_config_version;
};

class TextTaskExecutor final : public cell_svc::TaskExecutor {
public:
    // Throws std::invalid_argument for a null source, max_in_flight outside
    // 1..32, or an empty trusted provider/model/config_version.
    explicit TextTaskExecutor(std::shared_ptr<TextCompletionSource> source,
                              TextTaskExecutorOptions options = {});
    ~TextTaskExecutor() override;

    TextTaskExecutor(const TextTaskExecutor&) = delete;
    TextTaskExecutor& operator=(const TextTaskExecutor&) = delete;
    TextTaskExecutor(TextTaskExecutor&&) = delete;
    TextTaskExecutor& operator=(TextTaskExecutor&&) = delete;

    bool has_capacity() const noexcept override;
    // Decode/scope validation only; no outbound request. Invalid input is retryable
    // (it never fabricates an installable rejection result).
    cell_svc::TaskPreparation prepare(const cell::TaskClaim& claim) override;
    // Non-blocking hand-off. Invariant failures and begin failure publish an
    // unknown completion and never a successful one. A repeated identical start
    // does not create a second attempt; the original job remains the publisher.
    void start(const cell::TaskClaim& claim, const cell::TaskDispatchIntent& intent) override;
    // Non-blocking bounded drain. All result storage is prepared before dispatch;
    // taking/cancelling a known success never allocates or defers materialization.
    // Caller precondition: out is empty, OR has at least limit available slots.
    // A violation throws invalid_argument BEFORE inspecting/taking source results;
    // invalid calls are outside the TaskExecutor completion-progress guarantee.
    // The runner uses an empty vector reserved to 64. Empty vectors need no reserve:
    // a job-owned carrier is swapped to out without allocation when necessary.
    // limit==0 is a no-op, not evidence that the ready queue is empty.
    std::uint32_t poll(std::vector<cell_svc::TaskCompletion>& out,
                       std::uint32_t limit) override;
    // Same-lane, noexcept publication close. Already-published results survive
    // for poll; no later result for this attempt can be published.
    void request_cancel(const cell::StreamKey& stream, cell::TaskId task,
                        cell::Generation generation) noexcept override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::app
