#include "startup_timer.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <set>
#include <vector>

namespace startup {
namespace {

struct MarkEntry {
    std::wstring phase;
    long long msSinceLaunch = 0;
    long long msSincePrevious = 0;
};

std::mutex g_mutex;
bool g_began = false;
std::chrono::steady_clock::time_point g_begin;
long long g_lastMs = 0;
std::vector<MarkEntry> g_marks;
std::set<std::wstring> g_seen;
std::wstring g_directory;

std::wstring ReportPath() {
    const std::wstring directory = g_directory.empty()
        ? std::wstring(L".")
        : g_directory;
    return directory + L"\\startup_timing.txt";
}

// Mark() runs from the launcher thread and from the log tailer, so the append and
// the in-memory bookkeeping share one mutex.
void AppendLine(const std::wstring& line) {
    std::ofstream out(ReportPath(), std::ios::binary | std::ios::app);
    if (!out) return;
    const std::string utf8 = [&line]() {
        if (line.empty()) return std::string();
        const int size = WideCharToMultiByte(CP_UTF8, 0, line.c_str(),
            static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
        if (size <= 0) return std::string();
        std::string out8(static_cast<size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()),
            out8.data(), size, nullptr, nullptr);
        return out8;
    }();
    out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
    out.put('\n');
}

long long ElapsedMsLocked() {
    if (!g_began) return 0;
    const auto now = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - g_begin).count();
}

void MarkLocked(const wchar_t* phase) {
    const std::wstring name = (phase && *phase) ? std::wstring(phase) : std::wstring(L"unnamed");
    const long long ms = ElapsedMsLocked();
    const long long delta = g_marks.empty() ? ms : (ms - g_lastMs);

    MarkEntry entry;
    entry.phase = name;
    entry.msSinceLaunch = ms;
    entry.msSincePrevious = delta < 0 ? 0 : delta;
    g_marks.push_back(entry);
    g_seen.insert(name);
    g_lastMs = ms;

    wchar_t line[512];
    swprintf(line, 512, L"%-46s %8lld ms   +%lld ms", name.c_str(), ms, entry.msSincePrevious);
    AppendLine(line);
}

} // namespace

void SetReportDirectory(const std::wstring& directory) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_directory = directory;
}

void Start(const wchar_t* reason) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_began = true;
    g_begin = std::chrono::steady_clock::now();
    g_lastMs = 0;
    g_marks.clear();
    g_seen.clear();

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t header[256];
    swprintf(header, 256, L"==== session %04u-%02u-%02u %02u:%02u:%02u  %s ====",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
        reason && *reason ? reason : L"");
    AppendLine(header);
}

void BeginLaunch(const wchar_t* reason) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_began) {
        g_began = true;
        g_begin = std::chrono::steady_clock::now();
        g_lastMs = 0;
    }
    g_seen.clear();
    AppendLine(std::wstring(L"---- launch: ") + (reason && *reason ? reason : L"") + L" ----");
}

void Mark(const wchar_t* phase) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_began) {
        g_began = true;
        g_begin = std::chrono::steady_clock::now();
        g_lastMs = 0;
    }
    MarkLocked(phase);
}

bool MarkOnce(const wchar_t* phase) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_began) return false;
    const std::wstring name = (phase && *phase) ? std::wstring(phase) : std::wstring(L"unnamed");
    if (g_seen.find(name) != g_seen.end()) return false;
    MarkLocked(name);
    return true;
}

long long ElapsedMs() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return ElapsedMsLocked();
}

std::wstring Table() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::wstring out;
    for (const MarkEntry& entry : g_marks) {
        wchar_t line[512];
        swprintf(line, 512, L"%-46s %8lld ms   +%lld ms\r\n",
            entry.phase.c_str(), entry.msSinceLaunch, entry.msSincePrevious);
        out += line;
    }
    return out;
}

std::wstring WriteReport() {
    const std::wstring table = Table();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        long long total = 0;
        if (!g_marks.empty()) total = g_marks.back().msSinceLaunch;
        wchar_t line[256];
        swprintf(line, 256, L"total to last mark: %lld ms", total);
        AppendLine(line);
        AppendLine(L"");
    }
    return table;
}

} // namespace startup
