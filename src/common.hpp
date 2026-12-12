#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#else
#include <unistd.h>
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace mailapp {
namespace fs = std::filesystem;

inline std::string trim(std::string s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    return first == std::string::npos ? "" : s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}
inline std::string lower(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}
inline bool starts(const std::string& s, const std::string& prefix) {
    return s.compare(0, prefix.size(), prefix) == 0;
}
inline std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot read file: " + path.u8string());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
inline fs::path executableDirectory() {
#ifdef _WIN32
    std::vector<wchar_t> buffer(32768);
    auto count = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (!count || count == buffer.size()) throw std::runtime_error("Cannot locate executable directory");
    return fs::path(std::wstring(buffer.data(), count)).parent_path();
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> buffer(size);
    if (_NSGetExecutablePath(buffer.data(), &size)) throw std::runtime_error("Cannot locate executable directory");
    return fs::canonical(buffer.data()).parent_path();
#else
    std::vector<char> buffer(4096);
    while (buffer.size() <= 1024 * 1024) {
        auto count = readlink("/proc/self/exe", buffer.data(), buffer.size());
        if (count < 0) throw std::runtime_error("Cannot locate executable directory");
        if (static_cast<std::size_t>(count) < buffer.size())
            return fs::path(std::string(buffer.data(), static_cast<std::size_t>(count))).parent_path();
        buffer.resize(buffer.size() * 2);
    }
    throw std::runtime_error("Executable path is too long");
#endif
}
inline std::string timestamp() {
    auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    std::ostringstream out;
    out << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
    return out.str();
}
inline void log(const std::string& level, std::string message) {
    static std::mutex mutex;
    std::replace(message.begin(), message.end(), '\r', ' ');
    std::replace(message.begin(), message.end(), '\n', ' ');
    std::lock_guard<std::mutex> lock(mutex);
    std::cout << '[' << timestamp() << "] [" << level << "] " << message << std::endl;
}
inline std::string redact(std::string s, const std::string& secret) {
    if (!secret.empty()) {
        std::size_t pos = 0;
        while ((pos = s.find(secret, pos)) != std::string::npos) {
            s.replace(pos, secret.size(), "***");
            pos += 3;
        }
    }
    return s.substr(0, 1000);
}
}
