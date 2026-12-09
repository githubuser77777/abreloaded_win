#include "common.h"

#include <windows.h>

#include <cstdio>
#include <mutex>
#include <set>

namespace abr {

static std::mutex g_log_mutex;
static FILE* g_log_file = nullptr;
static std::set<std::string> g_trace;
static bool g_trace_all = false;

void log_open(const std::string& path) {
    std::lock_guard lk(g_log_mutex);
    g_log_file = std::fopen(path.c_str(), "w");
}

void logv(const char* fmt, va_list ap) {
    char buf[4096];
    va_list ap2;
    va_copy(ap2, ap);
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap2);
    va_end(ap2);
    if (n < 0) return;
    std::lock_guard lk(g_log_mutex);
    std::fputs(buf, stderr);
    if (g_log_file) {
        std::fputs(buf, g_log_file);
        std::fflush(g_log_file);
    }
}

void logf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    logv(fmt, ap);
    va_end(ap);
}

void fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    logf("[fatal] ");
    logv(fmt, ap);
    va_end(ap);
    logf("\n");
    std::fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 1);
    for (;;) {}
}

bool trace_enabled(const char* category) {
    if (g_trace_all) return true;
    return !g_trace.empty() && g_trace.count(category) != 0;
}

void trace_enable(const std::string& list) {
    size_t start = 0;
    while (start <= list.size()) {
        size_t end = list.find(',', start);
        if (end == std::string::npos) end = list.size();
        std::string item = list.substr(start, end - start);
        if (item == "all") g_trace_all = true;
        else if (!item.empty()) g_trace.insert(item);
        start = end + 1;
    }
}

}  // namespace abr
