// TextTaskExecutor: pure-text model tasks over a scriptable completion source.
// No PostgreSQL and no HTTP are used here; the fake source exercises the same
// narrow begin/take/take_or_abort boundary as the production adapter.
#include <oly/app/text_task_executor.hpp>
#include <oly/cell_svc/text_task.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::cell;

namespace {

using cell_svc::TaskCompletion;
using cell_svc::TaskPreparation;
using cell_svc::TextTaskEnvelope;

template <class Id>
Id id(std::uint32_t n) {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i < 4; ++i) {
        bytes[15 - i] = static_cast<std::byte>(n & 255u);
        n >>= 8;
    }
    return Id::from_bytes(bytes);
}

TextTaskEnvelope sample_envelope(std::uint32_t command = 4) {
    TextTaskEnvelope value;
    auto& origin = value.origin;
    origin.format = command_identity_version;
    origin.key.resource = {id<TenantId>(1), id<StreamId>(2)};
    origin.key.principal = id<PrincipalId>(3);
    origin.key.action = "model.text.generate";
    origin.key.command = id<CommandId>(command);
    origin.issuer_generation = Generation{5};
    origin.issued_at = UnixMillis{1000};
    origin.admission_until = UnixMillis{61000};
    for (std::size_t i = 0; i < origin.authentication.bytes.size(); ++i) {
        origin.authentication.bytes[i] =
            static_cast<std::byte>((i * 7 + 3) & 0xffu);
    }
    value.digest.version = request_digest_version;
    for (std::size_t i = 0; i < value.digest.hash.bytes.size(); ++i) {
        value.digest.hash.bytes[i] = static_cast<std::byte>((i * 11 + 1) & 0xffu);
    }
    value.prompt = "hello text task";
    value.max_output_bytes = 4096;
    value.provider = "test-provider";
    value.model = "test-model";
    value.config_version = "cfg-v1";
    value.required_permissions = 2;
    value.admission_guard = {partition_for(origin.key.resource), OwnerEpoch{7},
                             {Sequence{11}, Revision{12}, Revision{13}, Revision{14}}, 2};
    value.receipt_retention_ms = 86400000;
    return value;
}

app::TextTaskExecutorOptions executor_options(std::uint32_t max_in_flight) {
    app::TextTaskExecutorOptions options;
    options.max_in_flight = max_in_flight;
    options.trusted_provider = "test-provider";
    options.trusted_model = "test-model";
    options.trusted_config_version = "cfg-v1";
    return options;
}

TaskClaim make_claim(const TextTaskEnvelope& envelope, std::uint32_t task_number,
                     std::int64_t generation = 2, std::int64_t attempt = 1) {
    const auto encoded = cell_svc::encode_text_task_envelope(envelope);
    REQUIRE(encoded);
    TaskClaim claim;
    claim.task.id = id<TaskId>(task_number);
    claim.task.stream = envelope.origin.key.resource;
    claim.task.origin = envelope.origin.key.command;
    claim.task.state = TaskState::claimed;
    claim.task.generation = Generation{generation};
    claim.task.attempt = Attempt{attempt};
    claim.task.input = *encoded;
    claim.generation = claim.task.generation;
    claim.claim_until = UnixMillis{900000};
    return claim;
}

TaskDispatchIntent empty_intent(const TaskClaim& claim) {
    return TaskDispatchIntent{TaskClaimRef{claim.task.id, claim.task.stream, OwnerEpoch{0},
                                           claim.generation, claim.task.attempt}, {}, {}, false};
}

TaskDispatchIntent dispatch_intent(const TaskClaim& claim, TaskPreparation preparation) {
    TaskDispatchIntent intent = std::move(preparation.intent);
    intent.claim = TaskClaimRef{claim.task.id, claim.task.stream, OwnerEpoch{9},
                                claim.generation, claim.task.attempt};
    return intent;
}

gateway::Completion success_completion(std::uint64_t ref, std::string text = "ok") {
    gateway::Completion completion;
    completion.request_ref = ref;
    completion.ok = true;
    completion.text = std::move(text);
    completion.provider = "fake-upstream";
    return completion;
}

std::int64_t wall_ms() {
    const auto count = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return static_cast<std::int64_t>(count);
}

bool same_identity(const CommandIdentity& a, const CommandIdentity& b) {
    return a.format == b.format && a.key.resource == b.key.resource &&
           a.key.principal == b.key.principal && a.key.action == b.key.action &&
           a.key.command == b.key.command && a.issuer_generation == b.issuer_generation &&
           a.issued_at == b.issued_at && a.admission_until == b.admission_until &&
           a.authentication == b.authentication;
}

class FakeSource final : public app::TextCompletionSource {
public:
    struct Attempt {
        std::uint64_t ref{};
        gateway::CompletionRequest request;
        Ready ready;
        std::optional<gateway::Completion> result;
        bool aborted{};
    };

    bool begin_result{true};
    bool throw_begin{};
    bool throw_take{};
    std::uint32_t take_calls{};
    bool auto_complete{};
    bool auto_usage{};
    std::string auto_text{"hello"};
    std::string auto_provider{"fake-upstream"};
    std::uint32_t auto_tokens_in{11};
    std::uint32_t auto_tokens_out{5};
    std::uint32_t begin_calls{};
    std::vector<Attempt> attempts;

    bool begin_notified(const gateway::CompletionRequest& request, std::uint64_t ref,
                        Ready ready) override {
        ++begin_calls;
        if (throw_begin) throw std::runtime_error("fake begin");
        if (!begin_result) return false;
        Attempt attempt;
        attempt.ref = ref;
        attempt.request = request;
        attempt.ready = std::move(ready);
        attempts.push_back(std::move(attempt));
        if (auto_complete) {
            attempts.back().result = auto_completion(ref);
            if (attempts.back().ready) attempts.back().ready();
        }
        return true;
    }

    std::optional<gateway::Completion> take(std::uint64_t ref) override {
        ++take_calls;
        if (throw_take) throw std::runtime_error("fake take");
        auto* attempt = find(ref);
        if (!attempt || !attempt->result) return std::nullopt;
        auto result = std::move(*attempt->result);
        attempt->result.reset();
        return result;
    }

    std::optional<gateway::Completion> take_or_abort(std::uint64_t ref) noexcept override {
        auto* attempt = find(ref);
        if (!attempt) return std::nullopt;
        // Close even when returning a result: subsequent finish() must not publish.
        attempt->aborted = true;
        if (attempt->result) {
            auto result = std::move(*attempt->result);
            attempt->result.reset();
            return result;
        }
        return std::nullopt;
    }

    void finish(std::uint64_t ref, gateway::Completion completion, bool notify = true) {
        auto* attempt = find(ref);
        if (!attempt || attempt->aborted) return;
        completion.request_ref = ref;
        attempt->result = std::move(completion);
        if (notify && attempt->ready) attempt->ready();
    }

    const Attempt* attempt(std::uint64_t ref) const { return find(ref); }

private:
    Attempt* find(std::uint64_t ref) {
        for (auto& attempt : attempts) {
            if (attempt.ref == ref) return &attempt;
        }
        return nullptr;
    }

    const Attempt* find(std::uint64_t ref) const {
        for (const auto& attempt : attempts) {
            if (attempt.ref == ref) return &attempt;
        }
        return nullptr;
    }

    gateway::Completion auto_completion(std::uint64_t ref) const {
        gateway::Completion completion = success_completion(ref, auto_text);
        completion.provider = auto_provider;
        completion.usage_present = auto_usage;
        completion.tokens_in = auto_tokens_in;
        completion.tokens_out = auto_tokens_out;
        return completion;
    }
};

struct StartedJob {
    TaskClaim claim;
    std::uint64_t ref{};
};

StartedJob start_job(app::TextTaskExecutor& executor, FakeSource& fake,
                     const TextTaskEnvelope& envelope, std::uint32_t task_number,
                     std::int64_t generation = 2, std::int64_t attempt = 1) {
    StartedJob started;
    started.claim = make_claim(envelope, task_number, generation, attempt);
    auto preparation = executor.prepare(started.claim);
    REQUIRE(preparation.kind == TaskPreparation::Kind::dispatch);
    const auto intent = dispatch_intent(started.claim, preparation);
    executor.start(started.claim, intent);
    REQUIRE(!fake.attempts.empty());
    started.ref = fake.attempts.back().ref;
    return started;
}

void cancel_job(app::TextTaskExecutor& executor, const StartedJob& job) {
    executor.request_cancel(job.claim.task.stream, job.claim.task.id, job.claim.generation);
}

static_assert(noexcept(std::declval<app::TextCompletionSource&>().take_or_abort(0)));
static_assert(noexcept(std::declval<app::HttpTextCompletionSource&>().take_or_abort(0)));
static_assert(noexcept(std::declval<FakeSource&>().take_or_abort(0)));

} // namespace

TEST_CASE("TextTaskExecutor prepare is stable and domain separates effect keys",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(4));
    const auto envelope = sample_envelope();
    const auto encoded = cell_svc::encode_text_task_envelope(envelope);
    REQUIRE(encoded);
    const auto decoded = cell_svc::decode_text_task_envelope(
        std::span<const std::byte>(encoded->data(), encoded->size()));
    REQUIRE(decoded);
    auto claim = make_claim(*decoded, 17);

    const auto first = executor.prepare(claim);
    REQUIRE(first.kind == TaskPreparation::Kind::dispatch);
    const auto second = executor.prepare(claim);
    REQUIRE(second.kind == TaskPreparation::Kind::dispatch);
    CHECK(first.intent.effect_key == second.intent.effect_key);
    CHECK(first.intent.supplier == "openai-http-text");
    CHECK_FALSE(first.intent.supplier_supports_idempotency);
    CHECK(first.intent.effect_key.size() == 64);
    const auto is_hex = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    };
    CHECK(std::all_of(first.intent.effect_key.begin(), first.intent.effect_key.end(), is_hex));

    claim.generation = Generation{3};
    claim.task.generation = Generation{3};
    const auto third = executor.prepare(claim);
    REQUIRE(third.kind == TaskPreparation::Kind::dispatch);
    CHECK(third.intent.effect_key != first.intent.effect_key);

    claim.task.attempt = Attempt{2};
    const auto fourth = executor.prepare(claim);
    REQUIRE(fourth.kind == TaskPreparation::Kind::dispatch);
    CHECK(fourth.intent.effect_key != third.intent.effect_key);
}

TEST_CASE("TextTaskExecutor publishes a committed result batch", "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    fake->auto_complete = true;
    app::TextTaskExecutor executor(fake, executor_options(3));
    const auto envelope = sample_envelope();
    const auto job = start_job(executor, *fake, envelope, 31);

    REQUIRE(fake->begin_calls == 1);
    REQUIRE(fake->attempts.size() == 1);
    CHECK(fake->attempts.front().request.prompt == envelope.prompt);
    CHECK(fake->attempts.front().request.max_tokens == envelope.max_output_bytes);

    const auto before = wall_ms();
    std::vector<TaskCompletion> out;
    out.reserve(cell_svc::TaskExecutor::completion_capacity);
    const auto drained = executor.poll(out, 8);
    REQUIRE(drained == 1);
    const auto after = wall_ms();
    REQUIRE(out.size() == 1);

    const auto& completion = out.front();
    CHECK(completion.kind == TaskCompletion::Kind::delivered);
    CHECK(completion.task == job.claim.task.id);
    CHECK(completion.stream == job.claim.task.stream);
    CHECK(completion.generation == job.claim.generation);
    CHECK(completion.reason.code.empty());

    const auto& batch = completion.result;
    CHECK(same_identity(batch.identity, envelope.origin));
    CHECK(batch.digest == envelope.digest);
    CHECK(batch.guard.partition == envelope.admission_guard.partition);
    CHECK(batch.guard.epoch == envelope.admission_guard.epoch);
    CHECK(batch.guard.expected == envelope.admission_guard.expected);
    CHECK(batch.guard.required_permissions == envelope.required_permissions);
    CHECK(batch.terminal_state == CommandState::committed);
    CHECK(batch.result_code == "model-text-ok");
    CHECK(batch.now.value >= before);
    CHECK(batch.now.value <= after);
    CHECK(batch.retain_until.value ==
          batch.now.value + envelope.receipt_retention_ms);

    REQUIRE(batch.facts.size() == 1);
    CHECK(batch.facts.front().kind == "model.text.completed");
    CHECK(batch.facts.front().payload == batch.result);
    CHECK_FALSE(batch.facts.front().event.is_nil());
    REQUIRE(cell::validate_batch(batch));

    const auto result = cell_svc::decode_text_task_result(
        std::span<const std::byte>(batch.result.data(), batch.result.size()));
    REQUIRE(result);
    CHECK(result->output == "hello");
    CHECK(result->provider == envelope.provider); // Trusted admitted supplier identity.
    CHECK(result->model == envelope.model);
    CHECK_FALSE(result->input_tokens.has_value());
    CHECK_FALSE(result->output_tokens.has_value());

    const auto again = executor.poll(out, 4);
    CHECK(again == 0);
    CHECK(out.size() == 1);
}

TEST_CASE("TextTaskExecutor records token usage only when the upstream supplied it",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    fake->auto_complete = true;
    fake->auto_usage = true;
    fake->auto_tokens_in = 19;
    fake->auto_tokens_out = 7;
    app::TextTaskExecutor executor(fake, executor_options(2));
    const auto envelope = sample_envelope();
    const auto job = start_job(executor, *fake, envelope, 32);
    (void)job;

    std::vector<TaskCompletion> out;
    out.reserve(cell_svc::TaskExecutor::completion_capacity);
    const auto drained = executor.poll(out, 4);
    REQUIRE(drained == 1);
    REQUIRE(out.size() == 1);
    REQUIRE(out.front().kind == TaskCompletion::Kind::delivered);

    const auto result = cell_svc::decode_text_task_result(
        std::span<const std::byte>(out.front().result.result.data(),
                                   out.front().result.result.size()));
    REQUIRE(result);
    REQUIRE(result->input_tokens.has_value());
    REQUIRE(result->output_tokens.has_value());
    CHECK(*result->input_tokens == 19);
    CHECK(*result->output_tokens == 7);
}

TEST_CASE("TextTaskExecutor falls back to the envelope provider when upstream omits it",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    fake->auto_complete = true;
    fake->auto_provider.clear();
    app::TextTaskExecutor executor(fake, executor_options(1));
    const auto envelope = sample_envelope();
    const auto job = start_job(executor, *fake, envelope, 33);
    (void)job;

    std::vector<TaskCompletion> out;
    out.reserve(cell_svc::TaskExecutor::completion_capacity);
    const auto drained = executor.poll(out, 4);
    REQUIRE(drained == 1);
    REQUIRE(out.size() == 1);
    const auto result = cell_svc::decode_text_task_result(
        std::span<const std::byte>(out.front().result.result.data(),
                                   out.front().result.result.size()));
    REQUIRE(result);
    CHECK(result->provider == envelope.provider);
}

TEST_CASE("TextTaskExecutor turns upstream failure into unknown, never a result",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(2));
    const auto envelope = sample_envelope();
    const auto job = start_job(executor, *fake, envelope, 34);

    gateway::Completion failure;
    failure.ok = false;
    failure.error = "upstream boom";
    failure.error_type = "transport";
    fake->finish(job.ref, failure);

    std::vector<TaskCompletion> out;
    out.reserve(cell_svc::TaskExecutor::completion_capacity);
    const auto drained = executor.poll(out, 4);
    REQUIRE(drained == 1);
    REQUIRE(out.size() == 1);
    const auto& completion = out.front();
    CHECK(completion.kind == TaskCompletion::Kind::unknown);
    CHECK(completion.task == job.claim.task.id);
    CHECK(completion.stream == job.claim.task.stream);
    CHECK(completion.generation == job.claim.generation);
    CHECK(completion.reason.code == "text_task.upstream_failed");
    CHECK(completion.result.result.empty());
    CHECK(completion.result.facts.empty());
    CHECK(completion.result.identity.key.command.is_nil());
    CHECK(completion.result.guard.epoch.value == 0);
    CHECK_FALSE(cell::validate_batch(completion.result));
}

TEST_CASE("TextTaskExecutor turns malformed model output into unknown",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(1));
    const auto envelope = sample_envelope();
    const auto job = start_job(executor, *fake, envelope, 35);

    gateway::Completion malformed;
    malformed.ok = true;
    malformed.text = std::string(1, static_cast<char>(0xff));
    malformed.provider = "fake-upstream";
    fake->finish(job.ref, malformed);

    std::vector<TaskCompletion> out;
    out.reserve(cell_svc::TaskExecutor::completion_capacity);
    const auto drained = executor.poll(out, 4);
    REQUIRE(drained == 1);
    REQUIRE(out.size() == 1);
    CHECK(out.front().kind == TaskCompletion::Kind::unknown);
    CHECK(out.front().reason.code == "text_task.result_encode_failed");
    CHECK(out.front().result.result.empty());
}

TEST_CASE("TextTaskExecutor cancel before arrival closes publication", "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(1));
    const auto envelope = sample_envelope();
    const auto job = start_job(executor, *fake, envelope, 36);

    executor.request_cancel(job.claim.task.stream, job.claim.task.id, job.claim.generation);
    REQUIRE(fake->attempt(job.ref) != nullptr);
    CHECK(fake->attempt(job.ref)->aborted);

    // A late reply exists in the source but the job is gone, so it is not published.
    fake->finish(job.ref, success_completion(job.ref, "late"));
    std::vector<TaskCompletion> out;
    out.reserve(cell_svc::TaskExecutor::completion_capacity);
    const auto drained = executor.poll(out, 4);
    CHECK(drained == 0);
    CHECK(out.empty());
    CHECK(executor.has_capacity());
}

TEST_CASE("TextTaskExecutor cancel preserves an already-published result",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(1));
    const auto envelope = sample_envelope();
    const auto job = start_job(executor, *fake, envelope, 37);

    // The source result is visible but Ready was not invoked yet.
    fake->finish(job.ref, success_completion(job.ref, "survivor"), false);
    executor.request_cancel(job.claim.task.stream, job.claim.task.id, job.claim.generation);
    REQUIRE(fake->attempt(job.ref) != nullptr);
    CHECK(fake->attempt(job.ref)->aborted);
    fake->finish(job.ref, success_completion(job.ref, "late overwrite"));
    CHECK_FALSE(fake->attempt(job.ref)->result.has_value());

    std::vector<TaskCompletion> out;
    out.reserve(cell_svc::TaskExecutor::completion_capacity);
    const auto drained = executor.poll(out, 4);
    REQUIRE(drained == 1);
    REQUIRE(out.size() == 1);
    const auto& completion = out.front();
    CHECK(completion.kind == TaskCompletion::Kind::delivered);
    CHECK(completion.task == job.claim.task.id);
    CHECK(completion.stream == job.claim.task.stream);
    CHECK(completion.generation == job.claim.generation);
    const auto result = cell_svc::decode_text_task_result(
        std::span<const std::byte>(completion.result.result.data(),
                                   completion.result.result.size()));
    REQUIRE(result);
    CHECK(result->output == "survivor");

    const auto again = executor.poll(out, 4);
    CHECK(again == 0);
    CHECK(out.size() == 1);
}

TEST_CASE("TextTaskExecutor begin failure publishes unknown instead of success",
          "[app][text_task_executor]") {
    const auto envelope = sample_envelope();

    SECTION("source declined") {
        auto fake = std::make_shared<FakeSource>();
        fake->begin_result = false;
        app::TextTaskExecutor executor(fake, executor_options(1));
        const auto claim = make_claim(envelope, 38);
        const auto preparation = executor.prepare(claim);
        REQUIRE(preparation.kind == TaskPreparation::Kind::dispatch);
        executor.start(claim, dispatch_intent(claim, preparation));
        CHECK(fake->begin_calls == 1);
        CHECK(fake->attempts.empty());

        std::vector<TaskCompletion> out;
        out.reserve(cell_svc::TaskExecutor::completion_capacity);
        const auto drained = executor.poll(out, 4);
        REQUIRE(drained == 1);
        CHECK(out.front().kind == TaskCompletion::Kind::unknown);
        CHECK(out.front().reason.code == "text_task.begin_failed");
        CHECK(out.front().result.facts.empty());
    }

    SECTION("source threw") {
        auto fake = std::make_shared<FakeSource>();
        fake->throw_begin = true;
        app::TextTaskExecutor executor(fake, executor_options(1));
        const auto claim = make_claim(envelope, 39);
        const auto preparation = executor.prepare(claim);
        REQUIRE(preparation.kind == TaskPreparation::Kind::dispatch);
        executor.start(claim, dispatch_intent(claim, preparation));
        CHECK(fake->begin_calls == 1);
        CHECK(fake->attempts.empty());

        std::vector<TaskCompletion> out;
        out.reserve(cell_svc::TaskExecutor::completion_capacity);
        const auto drained = executor.poll(out, 4);
        REQUIRE(drained == 1);
        CHECK(out.front().kind == TaskCompletion::Kind::unknown);
        CHECK(out.front().reason.code == "text_task.begin_failed");
    }
}

TEST_CASE("TextTaskExecutor refuses invalid input without an outbound request",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(1));
    const auto envelope = sample_envelope();

    SECTION("undecodable bytes") {
        auto claim = make_claim(envelope, 40);
        claim.task.input = {std::byte{0x00}, std::byte{0x01}, std::byte{0x02}};
        const auto preparation = executor.prepare(claim);
        CHECK(preparation.kind == TaskPreparation::Kind::retryable);
        CHECK(preparation.reason.code == "text_task.invalid_input");
        executor.start(claim, empty_intent(claim));
        CHECK(fake->begin_calls == 0);

        std::vector<TaskCompletion> out;
        out.reserve(cell_svc::TaskExecutor::completion_capacity);
        const auto drained = executor.poll(out, 4);
        REQUIRE(drained == 1);
        CHECK(out.front().kind == TaskCompletion::Kind::unknown);
        CHECK(out.front().reason.code == "text_task.invalid_input");
        CHECK(out.front().result.facts.empty());
    }

    SECTION("origin scope mismatch") {
        auto claim = make_claim(envelope, 41);
        claim.task.stream = {id<TenantId>(9), id<StreamId>(10)};
        const auto preparation = executor.prepare(claim);
        CHECK(preparation.kind == TaskPreparation::Kind::retryable);
        CHECK(preparation.reason.code == "text_task.scope_mismatch");
        executor.start(claim, empty_intent(claim));
        CHECK(fake->begin_calls == 0);
    }

    SECTION("generation mismatch") {
        auto claim = make_claim(envelope, 42);
        claim.generation = Generation{4};
        const auto preparation = executor.prepare(claim);
        CHECK(preparation.kind == TaskPreparation::Kind::retryable);
        CHECK(preparation.reason.code == "text_task.scope_mismatch");
        executor.start(claim, empty_intent(claim));
        CHECK(fake->begin_calls == 0);
    }
}

TEST_CASE("TextTaskExecutor enforces max_in_flight and bounds poll",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(2));
    const auto envelope = sample_envelope();
    const auto first = start_job(executor, *fake, envelope, 50);
    const auto second = start_job(executor, *fake, envelope, 51);

    CHECK_FALSE(executor.has_capacity());
    std::vector<TaskCompletion> out;
    out.reserve(cell_svc::TaskExecutor::completion_capacity);
    const auto empty = executor.poll(out, 4);
    CHECK(empty == 0);
    CHECK(out.empty());

    cancel_job(executor, first);
    CHECK(executor.has_capacity());

    fake->finish(second.ref, success_completion(second.ref, "second"));
    const auto delivered = executor.poll(out, 4);
    REQUIRE(delivered == 1);
    REQUIRE(out.size() == 1);
    CHECK(out.front().task == second.claim.task.id);
    const auto none = executor.poll(out, 4);
    CHECK(none == 0);
    CHECK(out.size() == 1);
    CHECK(executor.has_capacity());

    fake->auto_complete = true;
    const auto third = start_job(executor, *fake, envelope, 52);
    const auto fourth = start_job(executor, *fake, envelope, 53);
    (void)third;
    (void)fourth;

    std::vector<TaskCompletion> bounded;
    bounded.reserve(cell_svc::TaskExecutor::completion_capacity);
    const auto one = executor.poll(bounded, 1);
    REQUIRE(one == 1);
    const auto two = executor.poll(bounded, 1);
    REQUIRE(two == 1);
    CHECK(bounded.size() == 2);
    const auto zero = executor.poll(bounded, 4);
    CHECK(zero == 0);
    CHECK(bounded.size() == 2);
    CHECK(bounded[0].result.facts.size() == 1);
    CHECK(bounded[1].result.facts.size() == 1);
    CHECK(bounded[0].result.facts.front().event !=
          bounded[1].result.facts.front().event);
}

TEST_CASE("TextTaskExecutor caps total publishable completions at 64",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(32));
    const auto envelope = sample_envelope();

    std::vector<StartedJob> first_batch;
    first_batch.reserve(32);
    for (std::uint32_t i = 0; i < 32; ++i) {
        first_batch.push_back(start_job(executor, *fake, envelope, 1000 + i));
    }
    for (auto& job : first_batch) {
        fake->finish(job.ref, success_completion(job.ref, "early"));
        cancel_job(executor, job);
    }
    CHECK(executor.has_capacity()); // jobs drained, 32 ready

    std::vector<StartedJob> second_batch;
    second_batch.reserve(30);
    for (std::uint32_t i = 0; i < 30; ++i) {
        second_batch.push_back(start_job(executor, *fake, envelope, 2000 + i));
    }
    for (auto& job : second_batch) {
        fake->finish(job.ref, success_completion(job.ref, "later"));
        cancel_job(executor, job);
    }
    CHECK(executor.has_capacity()); // jobs drained, 62 ready

    const auto extra = start_job(executor, *fake, envelope, 3000);
    CHECK(executor.has_capacity()); // 62 ready + 1 job = 63
    const auto overflow = start_job(executor, *fake, envelope, 3001);
    CHECK_FALSE(executor.has_capacity()); // 62 ready + 2 jobs = 64
    (void)extra;
    (void)overflow;

    std::vector<TaskCompletion> out;
    out.reserve(cell_svc::TaskExecutor::completion_capacity);
    const auto drained = executor.poll(out, 1);
    REQUIRE(drained == 1);
    REQUIRE(out.size() == 1);
    CHECK(executor.has_capacity()); // 61 ready + 2 jobs = 63

    const auto third = start_job(executor, *fake, envelope, 3002);
    (void)third;
    CHECK_FALSE(executor.has_capacity()); // 61 ready + 3 jobs = 64
}

TEST_CASE("TextTaskExecutor requires complete trusted configuration",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    auto options = executor_options(1);
    SECTION("provider missing") { options.trusted_provider.clear(); }
    SECTION("model missing") { options.trusted_model.clear(); }
    SECTION("version missing") { options.trusted_config_version.clear(); }
    SECTION("all missing") { options = app::TextTaskExecutorOptions{}; }
    REQUIRE_THROWS_AS(app::TextTaskExecutor(fake, options), std::invalid_argument);
    CHECK(fake->begin_calls == 0);
}

TEST_CASE("TextTaskExecutor fences old configuration in both prepare and start",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    const auto envelope = sample_envelope();
    const auto claim = make_claim(envelope, 4000);
    app::TextTaskExecutor old_executor(fake, executor_options(1));
    auto prepared = old_executor.prepare(claim);
    REQUIRE(prepared.kind == TaskPreparation::Kind::dispatch);
    const auto old_intent = dispatch_intent(claim, std::move(prepared));
    auto options = executor_options(1);
    SECTION("provider differs") { options.trusted_provider = "other-provider"; }
    SECTION("model differs") { options.trusted_model = "other-model"; }
    SECTION("version differs") { options.trusted_config_version = "cfg-v2"; }
    SECTION("case differs") { options.trusted_model = "Test-model"; }
    app::TextTaskExecutor executor(fake, options);
    const auto rejected = executor.prepare(claim);
    CHECK(rejected.kind == TaskPreparation::Kind::retryable);
    CHECK(rejected.reason.code == "text_task.config_mismatch");
    CHECK(rejected.rejection.result.empty());
    // Even a previously valid persisted dispatch intent cannot bypass start's check.
    executor.start(claim, old_intent);
    CHECK(fake->begin_calls == 0);
    std::vector<TaskCompletion> out; // no reserve: use the prepared carrier
    REQUIRE(executor.poll(out, 1) == 1);
    REQUIRE(out.size() == 1);
    CHECK(out.front().kind == TaskCompletion::Kind::unknown);
    CHECK(out.front().reason.code == "text_task.config_mismatch");
    CHECK(out.front().result.facts.empty());
}

TEST_CASE("TextTaskExecutor transfers known results through empty unreserved carriers",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(3));
    auto envelope = sample_envelope();
    envelope.max_output_bytes = static_cast<std::uint32_t>(cell_svc::max_text_task_output_bytes);
    const auto first = start_job(executor, *fake, envelope, 4100);
    const auto second = start_job(executor, *fake, envelope, 4101);
    const auto third = start_job(executor, *fake, envelope, 4102);
    auto raw = success_completion(first.ref, std::string(envelope.max_output_bytes, 'x'));
    raw.usage_present = true;
    raw.tokens_in = 0xffffffffu;
    raw.tokens_out = 0;
    fake->finish(first.ref, raw, false);
    fake->finish(second.ref, raw, false);
    fake->finish(third.ref, raw, false);
    SECTION("live take") {}
    SECTION("cancel before shutdown collection") {
        cancel_job(executor, first);
        cancel_job(executor, second);
        cancel_job(executor, third);
    }
    for (const auto& job : {first, second, third}) {
        std::vector<TaskCompletion> out;
        CHECK(out.capacity() == 0);
        REQUIRE_NOTHROW(executor.poll(out, 1));
        REQUIRE(out.size() == 1);
        CHECK(out.capacity() >= cell_svc::TaskExecutor::completion_capacity);
        const auto& completion = out.front();
        REQUIRE(completion.kind == TaskCompletion::Kind::delivered);
        CHECK(completion.task == job.claim.task.id);
        CHECK(completion.reason.code.empty());
        REQUIRE(completion.result.facts.size() == 1);
        CHECK(completion.result.facts.front().payload == completion.result.result);
        const auto decoded = cell_svc::decode_text_task_result(completion.result.result);
        REQUIRE(decoded);
        CHECK(decoded->output == raw.text);
        CHECK(decoded->input_tokens == std::optional<std::uint64_t>{0xffffffffu});
        CHECK(decoded->output_tokens == std::optional<std::uint64_t>{0});
        // Byte-for-byte agreement with the authoritative codec, including zero usage.
        const auto encoded = cell_svc::encode_text_task_result(*decoded);
        REQUIRE(encoded);
        CHECK(*encoded == completion.result.result);
    }
    std::vector<TaskCompletion> empty;
    REQUIRE(executor.poll(empty, 1) == 0);
    CHECK(empty.empty());
}

TEST_CASE("TextTaskExecutor validates nonempty output capacity before taking ownership",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(1));
    const auto job = start_job(executor, *fake, sample_envelope(), 4200);
    fake->finish(job.ref, success_completion(job.ref, "kept"));
    std::vector<TaskCompletion> occupied;
    occupied.reserve(1);
    occupied.resize(occupied.capacity());
    REQUIRE_THROWS_AS(executor.poll(occupied, 1), std::invalid_argument);
    CHECK(fake->take_calls == 0);
    REQUIRE(fake->attempt(job.ref) != nullptr);
    CHECK(fake->attempt(job.ref)->result.has_value());
    // Even when limit exceeds the executor's total capacity, the nonempty-out
    // precondition is expressed in caller-requested slots, not min(limit,64).
    occupied.clear();
    occupied.reserve(cell_svc::TaskExecutor::completion_capacity + 1);
    occupied.emplace_back();
    const auto too_many = static_cast<std::uint32_t>(occupied.capacity());
    REQUIRE_THROWS_AS(executor.poll(occupied, too_many), std::invalid_argument);
    CHECK(fake->take_calls == 0);
    CHECK(fake->attempt(job.ref)->result.has_value());
    occupied.clear();
    REQUIRE(executor.poll(occupied, 1) == 1);
    REQUIRE(occupied.size() == 1);
    CHECK(occupied.front().kind == TaskCompletion::Kind::delivered);
}

TEST_CASE("TextTaskExecutor batches shallow moves into an unreserved output carrier",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    fake->auto_complete = true;
    app::TextTaskExecutor executor(fake, executor_options(3));
    const auto first = start_job(executor, *fake, sample_envelope(), 4400);
    const auto second = start_job(executor, *fake, sample_envelope(), 4401);
    const auto third = start_job(executor, *fake, sample_envelope(), 4402);
    std::vector<TaskCompletion> out;
    REQUIRE(executor.poll(out, 2) == 2);
    REQUIRE(out.size() == 2);
    CHECK(out[0].task == first.claim.task.id);
    CHECK(out[1].task == second.claim.task.id);
    out.clear();
    REQUIRE(executor.poll(out, 2) == 1);
    REQUIRE(out.size() == 1);
    CHECK(out.front().task == third.claim.task.id);
    CHECK(out.front().kind == TaskCompletion::Kind::delivered);
    out.clear();
    CHECK(executor.poll(out, 1) == 0);
}

TEST_CASE("TextTaskExecutor preserves published success when take throws",
          "[app][text_task_executor]") {
    auto fake = std::make_shared<FakeSource>();
    app::TextTaskExecutor executor(fake, executor_options(1));
    const auto job = start_job(executor, *fake, sample_envelope(), 4300);
    fake->finish(job.ref, success_completion(job.ref, "known"));
    fake->throw_take = true;
    std::vector<TaskCompletion> out;
    REQUIRE_NOTHROW(executor.poll(out, 1));
    REQUIRE(out.size() == 1);
    CHECK(out.front().kind == TaskCompletion::Kind::delivered);
    out.clear();
    CHECK(executor.poll(out, 1) == 0);
    CHECK(out.empty());
}
