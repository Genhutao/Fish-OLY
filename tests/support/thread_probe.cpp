// 线程泄漏探针（docs/04-engineering.md）：只在 OLY_TEST_THREAD_PROBE=1 时工作。
//
// 为什么需要：全量跑出现过"偶发挂起 + 偶发断言失败（identity applied=1）"，两者都
// 单独跑 40 轮不复现——典型的**用例间污染**：某个用例没停掉 server/host/池，泄漏的
// 线程继续跑、继续打日志、继续抢 CPU，后一个用例的等待窗被吃满。
// 与其在污染条件下调生产代码，先把污染源找出来：每个用例结束时对比进程线程数，
// 只报告"比开始时多出来的"（自然波动用 slack 容忍），并打印用例名。
//
// 默认关闭：探针要 sleep 让线程收尾，全量 326 个用例会加几秒——只在调查时打开。
#include <catch2/catch_test_case_info.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#if defined(_WIN32)
#include <windows.h>

#include <tlhelp32.h>
#else
#include <dirent.h>
#endif

namespace {

std::size_t live_threads() {
#if defined(_WIN32)
    const DWORD pid = ::GetCurrentProcessId();
    const HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    std::size_t n = 0;
    if (::Thread32First(snap, &te) != FALSE) {
        do {
            if (te.th32OwnerProcessID == pid) ++n;
        } while (::Thread32Next(snap, &te) != FALSE);
    }
    ::CloseHandle(snap);
    return n;
#else
    std::size_t n = 0;
    if (DIR* d = ::opendir("/proc/self/task")) {
        while (const dirent* e = ::readdir(d)) {
            if (e->d_name[0] != '.') ++n;
        }
        ::closedir(d);
    }
    return n;
#endif
}

bool enabled() {
    char buf[8]{};
    std::size_t len = 0;
    // getenv 在 MSVC /W4 下是 C4996（本项目 /WX）——用条件编译的最简安全形式。
#if defined(_WIN32)
    if (::getenv_s(&len, buf, sizeof(buf), "OLY_TEST_THREAD_PROBE") != 0 || len == 0) {
        return false;
    }
#else
    const char* v = std::getenv("OLY_TEST_THREAD_PROBE");
    if (v == nullptr) return false;
    std::snprintf(buf, sizeof(buf), "%s", v);
#endif
    return buf[0] != '0' && buf[0] != '\0';
}

void settle() {
    // 给上一例的收尾线程一点时间退出：worker join 是异步可见的，
    // 立刻采样会把"正在退出"误判成"泄漏"。
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
}

}   // namespace

class ThreadLeakProbe final : public Catch::EventListenerBase {
public:
    using Catch::EventListenerBase::EventListenerBase;

    void testCaseStarting(const Catch::TestCaseInfo& info) override {
        if (!enabled()) return;
        // 起点也打一行：出现挂起时，最后一行就是"卡在哪个用例"——这是探针的主要用途。
        std::fprintf(stderr, "TEST-START \"%s\"\n", info.name.c_str());
        settle();
        base_ = live_threads();
        name_ = info.name;
    }

    void testCaseEnded(const Catch::TestCaseStats&) override {
        if (!enabled()) return;
        settle();
        const auto now = live_threads();
        // slack=1：容许一个正在退出的线程（join 完成到句柄回收之间有一瞬）
        if (now <= base_ + 1) return;
        std::fprintf(stderr, "THREAD-LEAK test=\"%s\" base=%zu now=%zu delta=%zu\n",
                     name_.c_str(), base_, now, now - base_);
    }

private:
    std::size_t base_ = 0;
    std::string name_;
};

CATCH_REGISTER_LISTENER(ThreadLeakProbe)
