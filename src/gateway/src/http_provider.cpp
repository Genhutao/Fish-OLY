#include "oly/gateway/http_provider.hpp"

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <atomic>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace oly::gateway {
namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace json = boost::json;
using tcp = net::ip::tcp;

// 请求体：OpenAI chat/completions 最小形态（不声明 stream，也不要额外参数——
// 上游差异越大，越难把失败归因到"我方编排"还是"上游怪癖"）。
std::string build_body(const std::string& model, const CompletionRequest& req) {
    json::object root;
    root["model"] = model;
    json::object msg;
    msg["role"] = "user";
    msg["content"] = req.prompt;
    json::array msgs;
    msgs.push_back(std::move(msg));
    root["messages"] = std::move(msgs);
    if (req.max_tokens > 0) root["max_tokens"] = req.max_tokens;
    root["stream"] = false;
    return json::serialize(root);
}

// 状态码 → P19 五态分桶（Auth/Rate/Quota/Upstream/Other）。
// 分桶错会让熔断与换号矩阵学错东西：把 429 记成 Upstream 就会去换号而不是退避。
ErrorClass class_of_status(const unsigned status) {
    if (status == 401 || status == 403) return ErrorClass::Auth;
    if (status == 402) return ErrorClass::Quota;
    if (status == 429) return ErrorClass::Rate;
    if (status >= 500) return ErrorClass::Upstream;
    return ErrorClass::Other;
}

}   // namespace

struct HttpLLMProvider::Impl {
    explicit Impl(const Config& c)
        : cfg(c), guard(net::make_work_guard(io)) {}

    struct Job;

    const Config& cfg;
    net::io_context io;
    net::executor_work_guard<net::io_context::executor_type> guard;
    std::vector<std::thread> threads;

    std::mutex mu;                                        // 只护下面两张表
    std::unordered_map<uint64_t, Completion> done;        // 已到货（take 取走即删）
    std::unordered_map<uint64_t, std::shared_ptr<Job>> jobs;   // 在途（abort 删之即放弃）

    std::atomic<bool> stopping{false};
};

// 一次往返 = 一个 Job：解析 → 连接 → 写 → 读 → 解析 JSON → 写结果槽。
// 全部操作挂在自有 io 上（不碰网关 loop）；任何失败都落一条带分桶的 Completion，
// 绝不静默丢弃——"为什么没回复"必须能从五态里读出来。
struct HttpLLMProvider::Impl::Job
    : std::enable_shared_from_this<HttpLLMProvider::Impl::Job> {
    Impl& o;
    const uint64_t ref;
    std::string body;
    Ready ready;
    net::strand<net::io_context::executor_type> executor;
    bool finished = false;  // accessed only on this job's strand
    tcp::resolver resolver;
    beast::tcp_stream stream;
    net::steady_timer watchdog;   // 整条往返的上界（连接/写/读统一计时）
    beast::flat_buffer buf;
    http::response_parser<http::string_body> parser;

    Job(Impl& owner, const uint64_t r, std::string b, Ready on_ready)
        : o(owner),
          ref(r),
          body(std::move(b)),
          ready(std::move(on_ready)),
          executor(net::make_strand(owner.io)),
          resolver(executor),
          stream(executor),
          watchdog(executor) {
        parser.body_limit(owner.cfg.max_body);
    }

    void start() {
        if (finished) return;
        // 看门狗：到点关 socket，在途操作立刻以 operation_aborted 返回。
        // 单靠 beast 的 expires_after 覆盖不到解析/连接阶段的全部路径。
        watchdog.expires_after(o.cfg.timeout);
        auto self = shared_from_this();
        watchdog.async_wait([self](const boost::system::error_code ec) {
            if (ec || self->finished) return;   // 正常完成时被 cancel
            self->resolver.cancel();
            boost::system::error_code ig;
            self->stream.socket().close(ig);
            self->fail(beast::error::timeout, "timeout");
        });
        resolver.async_resolve(
            o.cfg.host, o.cfg.port,
            [self](const boost::system::error_code ec, const tcp::resolver::results_type results) {
                if (self->finished) return;
                if (ec) return self->fail(ec, "resolve");
                if (results.empty()) return self->fail({}, "no_endpoint");
                net::async_connect(
                    self->stream.socket(), results,
                    [self](const boost::system::error_code ec2, const tcp::endpoint&) {
                        if (self->finished) return;
                        if (ec2) return self->fail(ec2, "connect");
                        self->send();
                    });
            });
    }

    void send() {
        auto self = shared_from_this();
        auto req = std::make_shared<http::request<http::string_body>>();
        req->method(http::verb::post);
        req->target(o.cfg.target);
        req->version(11);
        req->set(http::field::host, o.cfg.host);
        req->set(http::field::user_agent, "oly-gateway/1");
        req->set(http::field::content_type, "application/json");
        if (!o.cfg.api_key.empty()) {
            req->set(http::field::authorization, "Bearer " + o.cfg.api_key);
        }
        req->body() = body;
        req->prepare_payload();
        stream.expires_after(o.cfg.timeout);
        http::async_write(stream, *req,
                          [self, req](const boost::system::error_code ec, const std::size_t) {
                              if (self->finished) return;
                              if (ec) return self->fail(ec, "write");
                              self->recv();
                          });
    }

    void recv() {
        auto self = shared_from_this();
        stream.expires_after(o.cfg.timeout);
        http::async_read(stream, buf, parser,
                         [self](const boost::system::error_code ec, const std::size_t) {
                             if (self->finished) return;
                             if (ec) return self->fail(ec, "read");
                             self->parse();
                         });
    }

    void parse() {
        const auto status = static_cast<unsigned>(parser.get().result_int());
        if (status < 200 || status >= 300) {
            Completion c;
            c.request_ref = ref;
            c.provider = "http";
            c.error = "http_status";
            c.error_class = class_of_status(status);
            c.error_type = std::to_string(status);
            return reply(std::move(c));
        }
        boost::system::error_code jec;
        const auto v = boost::json::parse(parser.get().body(), jec);
        if (jec) {
            Completion c;
            c.request_ref = ref;
            c.provider = "http";
            c.error = "bad_json";
            c.error_class = ErrorClass::Upstream;
            c.error_type = "bad_json";
            return reply(std::move(c));
        }
        if (!v.is_object()) {
            Completion c;
            c.request_ref = ref;
            c.provider = "http";
            c.error = "bad_json:not_object";
            c.error_class = ErrorClass::Upstream;
            c.error_type = "bad_json";
            return reply(std::move(c));
        }
        std::string text;
        if (const auto* choices = v.as_object().if_contains("choices");
            choices != nullptr && choices->is_array() && !choices->as_array().empty()) {
            const auto& first = choices->as_array().front();
            if (!first.is_object()) {
                Completion c;
                c.request_ref = ref;
                c.provider = "http";
                c.error = "bad_json:choice";
                c.error_class = ErrorClass::Upstream;
                c.error_type = "bad_json";
                return reply(std::move(c));
            }
            const auto* msg = first.as_object().if_contains("message");
            if (msg != nullptr && msg->is_object()) {
                if (const auto* content = msg->as_object().if_contains("content");
                    content != nullptr && content->is_string()) {
                    text = std::string(content->as_string());
                }
            }
        }
        if (text.empty()) {
            // 空文本不能当成功：上层会把它当"发言"落一条空消息（静默污染投影）。
            Completion c;
            c.request_ref = ref;
            c.provider = "http";
            c.error = "empty_content";
            c.error_class = ErrorClass::Upstream;
            c.error_type = "empty_content";
            return reply(std::move(c));
        }
        Completion c;
        c.request_ref = ref;
        c.provider = "http";
        c.ok = true;
        c.text = std::move(text);
        // Usage is all-or-nothing: both token fields must be valid uint32. An absent or
        // malformed usage object must not masquerade as a measured zero (durable task
        // settlement treats missing usage as unknown, never as zero).
        if (const auto* usage = v.as_object().if_contains("usage"); usage != nullptr &&
            usage->is_object()) {
            const auto& u = usage->as_object();
            const auto read_token = [](const json::value* field, uint32_t& out) {
                if (field == nullptr) return false;
                if (field->is_uint64()) {
                    const auto n = field->as_uint64();
                    if (n > std::numeric_limits<uint32_t>::max()) return false;
                    out = static_cast<uint32_t>(n);
                    return true;
                }
                if (field->is_int64()) {
                    const auto n = field->as_int64();
                    if (n < 0 || n > static_cast<std::int64_t>(std::numeric_limits<uint32_t>::max()))
                        return false;
                    out = static_cast<uint32_t>(n);
                    return true;
                }
                return false;
            };
            uint32_t in = 0, out = 0;
            if (read_token(u.if_contains("prompt_tokens"), in) &&
                read_token(u.if_contains("completion_tokens"), out)) {
                c.tokens_in = in;
                c.tokens_out = out;
                c.usage_present = true;
            }
        }
        reply(std::move(c));
    }

    void fail(const boost::system::error_code ec, const char* stage) {
        Completion c;
        c.request_ref = ref;
        c.provider = "http";
        c.error = std::string(stage) + (ec ? (": " + ec.message()) : "");
        const bool timeout = (ec == beast::error::timeout);
        c.error_class = timeout ? ErrorClass::Other : ErrorClass::Upstream;
        c.error_type = timeout ? "timeout" : stage;
        reply(std::move(c));
    }

    // 只在"仍在途"时写结果：abort/已被取走 = 丢弃（不伪造完成，也不复活已取消件）。
    void reply(Completion c) {
        if (finished) return;
        finished = true;
        (void)watchdog.cancel();
        std::lock_guard lk(o.mu);
        const auto it = o.jobs.find(ref);
        if (it == o.jobs.end() || it->second.get() != this) return;
        o.jobs.erase(it);
        o.done.emplace(ref, std::move(c));
        // Post-only callback, under the slot lock: abort fences the notification
        // before owner teardown. take() cannot observe readiness before publication.
        if (auto notify = std::move(ready)) notify();
    }
};

HttpLLMProvider::HttpLLMProvider(Config cfg)
    : cfg_(std::move(cfg)), impl_(std::make_unique<Impl>(cfg_)) {
    for (std::size_t i = 0; i < cfg_.io_threads; ++i) {
        impl_->threads.emplace_back([&io = impl_->io] { io.run(); });
    }
}

HttpLLMProvider::~HttpLLMProvider() {
    impl_->stopping.store(true, std::memory_order_release);
    impl_->guard.reset();
    impl_->io.stop();
    for (auto& t : impl_->threads) {
        if (t.joinable()) t.join();
    }
}

Result<std::unique_ptr<HttpLLMProvider>> HttpLLMProvider::create(Config cfg) {
    if (cfg.host.empty() || cfg.port.empty() || cfg.target.empty()) {
        return unexpected(err("gateway:http-config", "host/port/target must be non-empty"));
    }
    if (cfg.io_threads == 0) {
        return unexpected(err("gateway:http-config", "io_threads must be >= 1"));
    }
    if (cfg.timeout.count() <= 0) {
        return unexpected(err("gateway:http-config", "timeout must be > 0"));
    }
    if (cfg.max_body == 0) {
        return unexpected(err("gateway:http-config", "max_body must be > 0"));
    }
    return std::unique_ptr<HttpLLMProvider>(new HttpLLMProvider(std::move(cfg)));
}

Completion HttpLLMProvider::complete(const CompletionRequest& /*req*/) {
    Completion c;
    c.provider = "http";
    c.error = "async_only: this adapter never blocks the caller";
    c.error_type = "async_only";
    c.error_class = ErrorClass::Other;
    return c;
}

bool HttpLLMProvider::begin(const CompletionRequest& req, const uint64_t ref) {
    return begin_notified(req, ref, {});
}

bool HttpLLMProvider::begin_notified(const CompletionRequest& req, const uint64_t ref, Ready ready) {
    if (impl_->stopping.load(std::memory_order_acquire)) return false;
    auto job = std::make_shared<Impl::Job>(*impl_, ref, build_body(cfg_.model, req), std::move(ready));
    {
        std::lock_guard lk(impl_->mu);
        // 先登记再启动：IO 可能在任意时刻回来，槽必须已在。
        if (impl_->done.contains(ref) || !impl_->jobs.emplace(ref, job).second) return false;
    }
    net::post(job->executor, [job] { job->start(); });
    return true;
}

std::optional<Completion> HttpLLMProvider::take(const uint64_t ref) {
    std::lock_guard lk(impl_->mu);
    const auto it = impl_->done.find(ref);
    if (it == impl_->done.end()) return std::nullopt;
    auto out = std::move(it->second);
    impl_->done.erase(it);
    return out;
}

void HttpLLMProvider::abort(const uint64_t ref) {
    (void)take_or_abort(ref);
}

std::optional<Completion> HttpLLMProvider::take_or_abort(const uint64_t ref) noexcept {
    std::shared_ptr<Impl::Job> job;
    {
        std::lock_guard lk(impl_->mu);
        // One lock decides the outcome: an already-published completion is transferred
        // (never erased), otherwise the job is removed so no later reply can publish.
        if (const auto it = impl_->done.find(ref); it != impl_->done.end()) {
            auto out = std::move(it->second);
            impl_->done.erase(it);
            return out;
        }
        auto slot = impl_->jobs.extract(ref);
        if (!slot.empty()) {
            job = std::move(slot.mapped());
            job->ready = {};
        }
    }
    if (job) {
        try {
            net::post(job->executor, [job] {
                if (job->finished) return;
                job->finished = true;
                (void)job->watchdog.cancel();
                job->resolver.cancel();
                boost::system::error_code ec;
                job->stream.socket().close(ec);
            });
        } catch (...) {
            // Publication is already closed under mu. If scheduling cancellation cannot
            // allocate, the bounded watchdog/IO owns the remaining job until it exits;
            // reply cannot resurrect the removed slot or notify its retired caller.
        }
    }
    return std::nullopt;
}

}   // namespace oly::gateway
