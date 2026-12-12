#pragma once
#include "common.hpp"
#include <csignal>
#ifdef _WIN32
#include <shellapi.h>
#else
#include <cerrno>
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

namespace mailapp {
inline std::atomic<bool> stopRequested{false};
static_assert(std::atomic<bool>::is_always_lock_free, "Signal handling requires a lock-free flag");
inline void stopSignalHandler(int) { stopRequested.store(true, std::memory_order_relaxed); }
#ifdef _WIN32
inline BOOL WINAPI consoleHandler(DWORD event) {
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT || event == CTRL_CLOSE_EVENT || event == CTRL_SHUTDOWN_EVENT) {
        stopRequested.store(true, std::memory_order_relaxed);
        return TRUE;
    }
    return FALSE;
}
#endif

class StopSignals {
    using Handler = void (*)(int);
    Handler previousInterrupt_, previousTerminate_;
public:
    StopSignals() {
        stopRequested.store(false, std::memory_order_relaxed);
        previousInterrupt_ = std::signal(SIGINT, stopSignalHandler);
        previousTerminate_ = std::signal(SIGTERM, stopSignalHandler);
#ifdef _WIN32
        SetConsoleCtrlHandler(consoleHandler, TRUE);
#endif
    }
    ~StopSignals() {
#ifdef _WIN32
        SetConsoleCtrlHandler(consoleHandler, FALSE);
#endif
        if (previousInterrupt_ != SIG_ERR) std::signal(SIGINT, previousInterrupt_);
        if (previousTerminate_ != SIG_ERR) std::signal(SIGTERM, previousTerminate_);
    }
    StopSignals(const StopSignals&) = delete;
    StopSignals& operator=(const StopSignals&) = delete;
    bool requested() const { return stopRequested.load(std::memory_order_relaxed); }
};

inline void initializeConsole() {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
}

inline bool openBrowser(const std::string& url) {
#ifdef _WIN32
    auto wide = fs::u8path(url).wstring();
    return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
#else
#ifdef __APPLE__
    const char* command = "open";
#else
    const char* command = "xdg-open";
#endif
    char* arguments[] = {const_cast<char*>(command), const_cast<char*>(url.c_str()), nullptr};
    pid_t child = 0;
    if (posix_spawnp(&child, command, nullptr, nullptr, arguments, environ) != 0) return false;
    std::thread([child] {
        int status = 0;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    }).detach();
    return true;
#endif
}
}
