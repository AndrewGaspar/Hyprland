#include "Log.hpp"

#include <chrono>
#include <cstdio>
#include <format>
#include <mutex>
#include <string>

static std::string g_prefix = "hypxr-srweave";
static std::mutex  g_mutex;

void               SrWeave::Log::setPrefix(std::string_view prefix) {
    std::lock_guard lock(g_mutex);
    g_prefix = prefix;
}

void SrWeave::Log::line(std::string_view text) {
    const double    T = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    std::lock_guard lock(g_mutex);
    const auto      OUT = std::format("[{} {:.3f}] {}\n", g_prefix, T, text);
    std::fwrite(OUT.data(), 1, OUT.size(), stderr);
    std::fflush(stderr);
}
