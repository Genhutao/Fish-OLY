// OLY · app —— `oly-supervisor`：单节点双进程（任务 worker + API 服务）编排入口。
//
// 用法与 `oly-server` 一致：[--demo|--production] [port [root]]；环境变量原样传给
// 子进程，子进程可执行文件默认取本程序同目录（可用 OLY_SUPERVISOR_CHILD_DIR 覆盖）。
// 启动序 worker → server；停机序 server → worker。健康/就绪仍由两个子进程各自暴露
// （`oly-server` /v1/health/* 与 `oly-task-worker` 运营监听），本进程只负责生命周期、
// 退避重启、崩溃循环保护、优雅停机宽限与强制终止，不代理业务流量、不输出凭据。
#include <oly/app/startup_config.hpp>
#include <oly/app/supervisor_config.hpp>
#include <oly/app/supervisor_policy.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#endif

namespace {

namespace sup = oly::app::supervisor;

constexpr int invalid_config_exit = 2;
constexpr int runtime_failure_exit = 1;

void log_event(const std::string& text) {
    // std::cerr is unit-buffered, so lifecycle lines stay visible in redirected logs
    // while children are still running (used by operators and process smoke tests).
    std::cerr << "[supervisor] " << text << '\n';
}

std::uint64_t monotonic_now_ms() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

std::filesystem::path executable_directory(const char* const argv0) {
#if defined(_WIN32)
    (void)argv0;
    std::wstring buffer(32768, L'\0');
    const auto length =
        GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) return {};
    buffer.resize(length);
    return std::filesystem::path(buffer).parent_path();
#else
    std::array<char, 4096> buffer{};
    const auto length = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
    if (length > 0) {
        return std::filesystem::path(std::string(buffer.data(), static_cast<std::size_t>(length)))
            .parent_path();
    }
    std::error_code error;
    const auto absolute = std::filesystem::absolute(argv0 != nullptr ? argv0 : "", error);
    if (error) return {};
    return absolute.parent_path();
#endif
}

void print_help() {
    std::cout <<
        "usage: oly-supervisor [--demo|--production] [port [root]]\n"
        "Supervises oly-task-worker and oly-server as child processes.\n"
        "Environment (inherited by both children):\n"
        "  OLY_SUPERVISOR_CHILD_DIR         directory with both executables "
        "(default: this binary's directory)\n"
        "  OLY_SUPERVISOR_BACKOFF_BASE_MS   restart backoff base ms (10..60000, default 250)\n"
        "  OLY_SUPERVISOR_BACKOFF_MAX_MS    restart backoff cap ms (>= base, default 30000)\n"
        "  OLY_SUPERVISOR_STABLE_MS         clean run time that resets backoff ms "
        "(100..3600000, default 10000)\n"
        "  OLY_SUPERVISOR_GRACE_MS          per-child graceful stop grace ms "
        "(100..600000, default 30000)\n"
        "  OLY_SUPERVISOR_MAX_FAILURES      consecutive fast failures before giving up "
        "(1..64, default 8)\n" << std::flush;
}

#if defined(_WIN32)

std::atomic<bool> g_stop_pending{false};
std::atomic<HANDLE> g_stop_event{nullptr};

BOOL WINAPI console_handler(const DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_stop_pending.store(true, std::memory_order_release);
            if (const auto event = g_stop_event.load(std::memory_order_acquire);
                event != nullptr) {
                SetEvent(event);
            }
            return TRUE;
        default:
            return FALSE;
    }
}

std::wstring quote_windows_argument(const std::wstring& argument) {
    if (!argument.empty() &&
        argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return argument;
    }
    std::wstring quoted;
    quoted.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t ch : argument) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
            continue;
        }
        quoted.append(backslashes, L'\\');
        backslashes = 0;
        quoted.push_back(ch);
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

class Platform final {
public:
    struct Child {
        HANDLE process{nullptr};
        std::uint32_t pid{0};
    };

    Platform() = default;
    Platform(const Platform&) = delete;
    Platform& operator=(const Platform&) = delete;
    ~Platform() { shutdown(); }

    bool init(std::string& error) {
        const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (event == nullptr) {
            error = "CreateEvent failed code=" + std::to_string(GetLastError());
            return false;
        }
        g_stop_event.store(event, std::memory_order_release);
        if (SetConsoleCtrlHandler(console_handler, TRUE) == 0) {
            error = "SetConsoleCtrlHandler failed code=" + std::to_string(GetLastError());
            return false;
        }
        handler_installed_ = true;
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (job_ == nullptr) {
            error = "CreateJobObject failed code=" + std::to_string(GetLastError());
            return false;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits,
                                    sizeof(limits)) == 0) {
            error = "SetInformationJobObject failed code=" + std::to_string(GetLastError());
            return false;
        }
        return true;
    }

    bool spawn(const std::filesystem::path& program, const std::vector<std::string>& args,
               Child& out, std::string& error) {
        std::wstring command_line = quote_windows_argument(program.wstring());
        for (const auto& argument : args) {
            command_line.push_back(L' ');
            command_line +=
                quote_windows_argument(std::filesystem::path(argument).wstring());
        }
        std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
        mutable_command.push_back(L'\0');
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        constexpr DWORD flags = CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED;
        if (CreateProcessW(program.c_str(), mutable_command.data(), nullptr, nullptr, TRUE,
                           flags, nullptr, nullptr, &startup, &process) == 0) {
            error = "CreateProcess failed code=" + std::to_string(GetLastError());
            return false;
        }
        if (AssignProcessToJobObject(job_, process.hProcess) == 0) {
            error = "AssignProcessToJobObject failed code=" + std::to_string(GetLastError());
            TerminateProcess(process.hProcess, 1);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            return false;
        }
        if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
            error = "ResumeThread failed code=" + std::to_string(GetLastError());
            TerminateProcess(process.hProcess, 1);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            return false;
        }
        CloseHandle(process.hThread);
        out.process = process.hProcess;
        out.pid = process.dwProcessId;
        return true;
    }

    void graceful_stop(Child& child) {
        if (child.process == nullptr) return;
        if (GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, child.pid) != 0) return;
        // No console is shared (detached/service launch): waiting out the grace period
        // cannot drain anything, so fall back to immediate termination and report failure.
        log_event("graceful_signal_unavailable role_pid=" + std::to_string(child.pid) +
                  " code=" + std::to_string(GetLastError()));
        TerminateProcess(child.process, 1);
    }

    void force_kill(Child& child) {
        if (child.process != nullptr) TerminateProcess(child.process, 1);
    }

    std::vector<sup::ChildExit> collect(std::array<Child, 2>& children) {
        std::vector<sup::ChildExit> exits;
        for (std::size_t i = 0; i < children.size(); ++i) {
            auto& child = children[i];
            if (child.process == nullptr) continue;
            if (WaitForSingleObject(child.process, 0) != WAIT_OBJECT_0) continue;
            DWORD code = 1;
            if (GetExitCodeProcess(child.process, &code) == 0) code = 1;
            CloseHandle(child.process);
            child.process = nullptr;
            child.pid = 0;
            exits.push_back(sup::ChildExit{static_cast<sup::Role>(i),
                                           static_cast<std::uint32_t>(code)});
        }
        return exits;
    }

    void wait(const std::array<Child, 2>& children, const int timeout_ms) {
        std::array<HANDLE, 3> handles{};
        DWORD count = 0;
        if (const auto event = g_stop_event.load(std::memory_order_acquire);
            event != nullptr) {
            handles[count++] = event;
        }
        for (const auto& child : children) {
            if (child.process != nullptr) handles[count++] = child.process;
        }
        if (count == 0) return;
        const DWORD timeout = timeout_ms < 0 ? 0 : static_cast<DWORD>(timeout_ms);
        const DWORD result = WaitForMultipleObjects(count, handles.data(), FALSE, timeout);
        if (result == WAIT_OBJECT_0 && g_stop_event.load(std::memory_order_acquire) != nullptr) {
            // Consume the wake-up; the handler latches the pending flag separately.
            ResetEvent(g_stop_event.load(std::memory_order_acquire));
        }
    }

    bool take_stop_request() {
        return g_stop_pending.exchange(false, std::memory_order_acq_rel);
    }

    void close_children(std::array<Child, 2>& children) {
        for (auto& child : children) {
            if (child.process != nullptr) {
                CloseHandle(child.process);
                child.process = nullptr;
                child.pid = 0;
            }
        }
    }

    void shutdown() {
        if (job_ != nullptr) {
            // KILL_ON_JOB_CLOSE terminates any child that survived the kill confirmation
            // window (or the supervisor itself exiting abnormally).
            CloseHandle(job_);
            job_ = nullptr;
        }
        if (handler_installed_) {
            SetConsoleCtrlHandler(console_handler, FALSE);
            handler_installed_ = false;
        }
        if (const auto event = g_stop_event.exchange(nullptr, std::memory_order_acq_rel);
            event != nullptr) {
            CloseHandle(event);
        }
    }

private:
    HANDLE job_{nullptr};
    bool handler_installed_{false};
};

#else

volatile std::sig_atomic_t g_stop_pending = 0;
int g_signal_pipe[2] = {-1, -1};

extern "C" void posix_signal_handler(const int signo) {
    if (signo == SIGINT || signo == SIGTERM) g_stop_pending = 1;
    const int saved_errno = errno;
    const char byte = 1;
    if (g_signal_pipe[1] >= 0) {
        const auto ignored = ::write(g_signal_pipe[1], &byte, 1);
        (void)ignored;
    }
    errno = saved_errno;
}

class Platform final {
public:
    struct Child {
        pid_t pid{-1};
    };

    Platform() = default;
    Platform(const Platform&) = delete;
    Platform& operator=(const Platform&) = delete;
    ~Platform() { shutdown(); }

    bool init(std::string& error) {
        if (::pipe(g_signal_pipe) != 0) {
            error = "pipe failed errno=" + std::to_string(errno);
            return false;
        }
        for (const int fd : {g_signal_pipe[0], g_signal_pipe[1]}) {
            const int fd_flags = ::fcntl(fd, F_GETFD);
            if (fd_flags >= 0) (void)::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
            const int status_flags = ::fcntl(fd, F_GETFL);
            if (status_flags >= 0) (void)::fcntl(fd, F_SETFL, status_flags | O_NONBLOCK);
        }
        struct sigaction action {};
        action.sa_handler = posix_signal_handler;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART;
        for (const int signo : {SIGINT, SIGTERM, SIGCHLD}) {
            if (::sigaction(signo, &action, nullptr) != 0) {
                error = "sigaction failed errno=" + std::to_string(errno);
                return false;
            }
        }
        return true;
    }

    bool spawn(const std::filesystem::path& program, const std::vector<std::string>& args,
               Child& out, std::string& error) {
        std::vector<std::string> storage;
        storage.reserve(args.size() + 1);
        storage.push_back(program.string());
        storage.insert(storage.end(), args.begin(), args.end());
        std::vector<char*> argv;
        argv.reserve(storage.size() + 1);
        for (auto& value : storage) argv.push_back(value.data());
        argv.push_back(nullptr);
        const pid_t parent = ::getpid();
        const pid_t pid = ::fork();
        if (pid < 0) {
            error = "fork failed errno=" + std::to_string(errno);
            return false;
        }
        if (pid == 0) {
            (void)::setpgid(0, 0);
#if defined(__linux__)
            (void)::prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
            if (::getppid() != parent) ::_exit(0);
            ::execv(program.c_str(), argv.data());
            ::_exit(127);
        }
        out.pid = pid;
        return true;
    }

    void graceful_stop(Child& child) {
        if (child.pid <= 0) return;
        if (::kill(child.pid, SIGTERM) != 0) {
            log_event("graceful_signal_failed pid=" + std::to_string(child.pid) +
                      " errno=" + std::to_string(errno));
        }
    }

    void force_kill(Child& child) {
        if (child.pid > 0) (void)::kill(child.pid, SIGKILL);
    }

    std::vector<sup::ChildExit> collect(std::array<Child, 2>& children) {
        std::vector<sup::ChildExit> exits;
        for (std::size_t i = 0; i < children.size(); ++i) {
            auto& child = children[i];
            if (child.pid <= 0) continue;
            int status = 0;
            const pid_t reaped = ::waitpid(child.pid, &status, WNOHANG);
            if (reaped == 0) continue;
            int code = 1;
            if (reaped > 0) {
                if (WIFEXITED(status)) {
                    code = WEXITSTATUS(status);
                } else if (WIFSIGNALED(status)) {
                    code = 128 + WTERMSIG(status);
                }
            } else if (errno == EINTR) {
                continue;
            }
            child.pid = -1;
            exits.push_back(sup::ChildExit{static_cast<sup::Role>(i),
                                           static_cast<std::uint32_t>(code)});
        }
        return exits;
    }

    void wait(const std::array<Child, 2>& /*children*/, const int timeout_ms) {
        if (g_signal_pipe[0] < 0) return;
        struct pollfd descriptor {};
        descriptor.fd = g_signal_pipe[0];
        descriptor.events = POLLIN;
        const int ready = ::poll(&descriptor, 1, timeout_ms < 0 ? 0 : timeout_ms);
        if (ready > 0 && (descriptor.revents & POLLIN) != 0) {
            char buffer[64];
            while (::read(g_signal_pipe[0], buffer, sizeof(buffer)) > 0) {
            }
        }
    }

    bool take_stop_request() {
        if (g_stop_pending == 0) return false;
        g_stop_pending = 0;
        return true;
    }

    void close_children(std::array<Child, 2>& children) {
        for (auto& child : children) {
            if (child.pid > 0) (void)::kill(child.pid, SIGKILL);
            child.pid = -1;
        }
    }

    void shutdown() {
        for (int& fd : g_signal_pipe) {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    }
};

#endif

int run(const int argc, char** argv) {
    std::vector<std::string_view> args;
    args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0);
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    const auto options = oly::app::startup::parse_options(args, std::getenv("OLY_DEMO"),
                                                          "oly-supervisor");
    if (options.help) {
        print_help();
        return 0;
    }
    const auto config = sup::parse_config([](const std::string_view name) {
        const std::string key{name};
        const char* const value = std::getenv(key.c_str());
        if (value == nullptr) return std::optional<std::string_view>{};
        return std::optional<std::string_view>{std::string_view{value}};
    });

    const auto executable_dir = executable_directory(argc > 0 ? argv[0] : nullptr);
    const auto child_dir = config.child_dir.value_or(executable_dir);
    if (child_dir.empty()) {
        std::fprintf(stderr, "startup configuration rejected: cannot resolve child directory\n");
        return invalid_config_exit;
    }
#if defined(_WIN32)
    const std::string suffix = ".exe";
#else
    const std::string suffix;
#endif
    const auto server_program = child_dir / ("oly-server" + suffix);
    const auto worker_program = child_dir / ("oly-task-worker" + suffix);
    std::error_code fs_error;
    if (!std::filesystem::is_regular_file(server_program, fs_error)) {
        std::fprintf(stderr, "startup configuration rejected: missing child executable oly-server\n");
        return invalid_config_exit;
    }
    fs_error.clear();
    if (!std::filesystem::is_regular_file(worker_program, fs_error)) {
        std::fprintf(stderr,
                     "startup configuration rejected: missing child executable oly-task-worker\n");
        return invalid_config_exit;
    }

    std::vector<std::string> server_args;
    server_args.push_back(options.demo ? "--demo" : "--production");
    server_args.push_back(std::to_string(options.port));
    server_args.push_back(options.root_dir);
    const std::vector<std::string> no_args;

    sup::Supervisor supervisor(config.policy);
    Platform platform;
    std::string platform_error;
    if (!platform.init(platform_error)) {
        std::fprintf(stderr, "supervisor initialization failed: %s\n", platform_error.c_str());
        return runtime_failure_exit;
    }
    std::array<Platform::Child, sup::role_count> children{};
    log_event(std::string{"starting mode="} + (options.demo ? "demo" : "production") +
              " port=" + std::to_string(options.port) +
              " grace_ms=" + std::to_string(config.policy.shutdown_grace_ms));

    for (;;) {
        const auto now_ms = monotonic_now_ms();
        if (platform.take_stop_request()) {
            if (!supervisor.stopping()) log_event("stop_requested");
            supervisor.request_stop(now_ms);
        }
        auto exits = platform.collect(children);
        for (const auto& exit : exits) {
            log_event(std::string{"exit role="} + sup::role_name(exit.role) +
                      " code=" + std::to_string(exit.code));
        }
        const auto actions = supervisor.tick(now_ms, exits);
        for (const auto& action : actions) {
            const auto index = sup::role_index(action.role);
            const auto& program = action.role == sup::Role::server ? server_program : worker_program;
            const auto& child_args = action.role == sup::Role::server ? server_args : no_args;
            switch (action.kind) {
                case sup::ActionKind::start: {
                    log_event(std::string{"start role="} + sup::role_name(action.role));
                    std::string spawn_error;
                    if (!platform.spawn(program, child_args, children[index], spawn_error)) {
                        log_event(std::string{"spawn_failed role="} + sup::role_name(action.role) +
                                  " " + spawn_error);
                        supervisor.note_spawn_failed(action.role, monotonic_now_ms());
                    } else {
                        log_event(std::string{"started role="} + sup::role_name(action.role) +
                                  " pid=" + std::to_string(children[index].pid));
                        supervisor.note_spawned(action.role, monotonic_now_ms());
                    }
                    break;
                }
                case sup::ActionKind::stop:
                    log_event(std::string{"stop role="} + sup::role_name(action.role));
                    platform.graceful_stop(children[index]);
                    break;
                case sup::ActionKind::kill:
                    log_event(std::string{"kill role="} + sup::role_name(action.role));
                    platform.force_kill(children[index]);
                    break;
            }
        }
        if (supervisor.finished()) break;
        if (!actions.empty() || !exits.empty()) continue;
        int timeout_ms = 100;
        if (const auto deadline = supervisor.next_deadline_ms()) {
            if (*deadline <= now_ms) {
                timeout_ms = 0;
            } else {
                timeout_ms = static_cast<int>(
                    std::min<std::uint64_t>(*deadline - now_ms, std::uint64_t{1000}));
            }
        }
        platform.wait(children, timeout_ms);
    }

    const int code = supervisor.exit_code();
    log_event("finished code=" + std::to_string(code));
    platform.close_children(children);
    platform.shutdown();
    return code;
}

} // namespace

int main(const int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::invalid_argument& error) {
        std::fprintf(stderr, "startup configuration rejected: %s\n", error.what());
        return invalid_config_exit;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "supervisor failed: %s\n", error.what());
        return runtime_failure_exit;
    } catch (...) {
        std::fputs("supervisor failed: unknown exception\n", stderr);
        return runtime_failure_exit;
    }
}
