// Run fail-stop ownership checks in a child, never in the Catch2 test process.
#include <oly/app/task_storage_host.hpp>

#include <cstdlib>
#include <exception>
#include <memory>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <vector>
#else
#include <cerrno>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
constexpr int terminated_as_required = 86;

int child_probe() {
    oly::app::TaskStorageWorkerOptions options;
    auto worker = std::make_unique<oly::app::TaskStorageWorker>(
        options, oly::app::TaskStoreFactory{}, nullptr);
    oly::app::TaskStorageHandoffIdentity identity;
    {
        // Intentionally violate the slot's destruction contract. No worker is
        // started and no filesystem/database resource is touched in this child.
        oly::app::TaskStorageShutdownSlot unresolved(identity, std::move(worker));
        std::set_terminate([] { std::_Exit(terminated_as_required); });
    }
    return 87; // A silent destructor release is failure, not a successful probe.
}
} // namespace

int main(int argc, char**) {
    if (argc == 2) return child_probe();
#ifdef _WIN32
    std::vector<wchar_t> path(32768);
    const auto count = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!count || count >= path.size()) return 1;
    std::wstring command = L"\"" + std::wstring(path.data(), count) + L"\" --child";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!::CreateProcessW(path.data(), command.data(), nullptr, nullptr, FALSE,
                          CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) return 2;
    ::CloseHandle(process.hThread);
    const auto waited = ::WaitForSingleObject(process.hProcess, 10000);
    DWORD code = 0;
    if (waited != WAIT_OBJECT_0) {
        ::TerminateProcess(process.hProcess, 88);
        ::WaitForSingleObject(process.hProcess, 1000);
        ::CloseHandle(process.hProcess);
        return 3;
    }
    const bool got_code = ::GetExitCodeProcess(process.hProcess, &code) != FALSE;
    ::CloseHandle(process.hProcess);
    return got_code && code == terminated_as_required ? 0 : 4;
#else
    const auto child = ::fork();
    if (child < 0) return 2;
    if (child == 0) std::_Exit(child_probe());
    int status = 0;
    pid_t waited;
    do { waited = ::waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == terminated_as_required ? 0 : 4;
#endif
}
