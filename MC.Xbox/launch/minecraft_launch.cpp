#include "minecraft_launch.h"
#include "i18n.h"

#include "app_globals.h"
#include "crash_report.h"
#include "launch_internal.h"
#include "loader.h"
#include "loader_common.h"
#include "launch_diagnostics.h"
#include "startup_timer.h"
#include "startup_report.h"
#include "neoforge.h"
#include "launcher_common.h"
#include "mod_defaults.h"
#include "mods_browser.h"
#include "profiles.h"
#include "runtime_manager.h"
#include "telemetry.h"

#include <jni.h>
#include <roapi.h>
#include <io.h>
#include <fcntl.h>
#include <share.h>
#include <errno.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include <roapi.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.applicationmodel.core.h>
#include <windows.foundation.h>
#include <windows.foundation.collections.h>
#include <windows.ui.core.h>

#include "third_party/miniz/miniz.h"

using i18n::Tr;
using i18n::TrFormat;

using namespace Microsoft::WRL;
using Microsoft::WRL::Wrappers::HStringReference;
using namespace ABI::Windows::ApplicationModel::Core;
using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Foundation::Collections;
using namespace ABI::Windows::UI::Core;

typedef jint(JNICALL* JNI_CreateJavaVM_t)(JavaVM**, void**, void*);

// hotspot allows one vm per process and refuses forever after DestroyJavaVM, so a failed launch
// leaves the process unable to start anything else. JNI_CreateJavaVM answers -1 or -5 and the
// user just sees a launch that did nothing
static bool g_embeddedJvmUsed = false;

bool EmbeddedJvmAlreadyUsed() {
    return g_embeddedJvmUsed;
}

static void DestroyEmbeddedJvm(JavaVM*& vm, JNIEnv*& env) {
    if (!vm) return;
    vm->DestroyJavaVM();
    vm = nullptr;
    env = nullptr;
    WriteLog(L"Embedded JVM destroyed after launch preparation failure");
}

// Verify that a directory is writable by creating and removing a uniquely named probe file.
// This is diagnostic only: a failed probe is logged but does not change launch behavior.
static bool ProbeDirectoryWriteAccess(const std::wstring& directory, const wchar_t* label) {
    const DWORD attrs = GetFileAttributesW(directory.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        WriteLogF(L"Temp directory probe [%s]: GetFileAttributes failed path=%s winerr=%u",
            label, directory.c_str(), error);
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        WriteLogF(L"Temp directory probe [%s]: path is not a directory path=%s attrs=0x%08X",
            label, directory.c_str(), attrs);
        return false;
    }

    const std::wstring probePath = directory + L"\\.java-uwp-write-test-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L".tmp";
    CREATEFILE2_EXTENDED_PARAMETERS createParams = {};
    createParams.dwSize = sizeof(createParams);
    createParams.dwFileAttributes = FILE_ATTRIBUTE_TEMPORARY;
    createParams.dwFileFlags = FILE_FLAG_DELETE_ON_CLOSE;
    HANDLE file = CreateFile2(
        probePath.c_str(),
        GENERIC_WRITE | DELETE,
        0,
        CREATE_NEW,
        &createParams);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        WriteLogF(L"Temp directory probe [%s]: CreateFile2 failed path=%s winerr=%u",
            label, probePath.c_str(), error);
        return false;
    }

    const char marker = 'x';
    DWORD written = 0;
    const BOOL writeOk = WriteFile(file, &marker, 1, &written, nullptr);
    const DWORD writeError = writeOk ? ERROR_SUCCESS : GetLastError();
    const BOOL flushOk = writeOk ? FlushFileBuffers(file) : FALSE;
    const DWORD flushError = flushOk ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    // FILE_FLAG_DELETE_ON_CLOSE normally removes the file; this is a harmless fallback.
    DeleteFileW(probePath.c_str());

    const bool ok = writeOk && written == 1 && flushOk;
    WriteLogF(L"Temp directory probe [%s]: %s path=%s bytes=%u writeErr=%u flushErr=%u",
        label, ok ? L"PASS" : L"FAIL", directory.c_str(), written, writeError, flushError);
    return ok;
}

static constexpr wchar_t kEGLNativeWindowTypeProperty[] = L"EGLNativeWindowTypeProperty";

static unsigned long long ShimPresentedFrames() {
    using ReaderFn = unsigned long long (*)();
    static ReaderFn reader = nullptr;
    // lwjgl loads the shim after startup
    if (!reader) {
        HMODULE shim = GetModuleHandleW(L"glfw.dll");
        if (shim) {
            reader = reinterpret_cast<ReaderFn>(GetProcAddress(shim, "BanditShimPresentedFrames"));
        }
    }
    return reader ? reader() : 0ull;
}

static volatile LONG g_logTailerRunning = 0;
static HANDLE g_logTailerThreads[8] = {};
static int g_logTailerThreadCount = 0;
static HANDLE g_redirectedStdoutHandle = INVALID_HANDLE_VALUE;
static HANDLE g_redirectedStderrHandle = INVALID_HANDLE_VALUE;

static std::wstring LaunchLocalTimeText() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t text[64];
    swprintf(text, 64, L"%04u-%02u-%02u %02u:%02u:%02u",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return text;
}

// Wall clock in unix milliseconds, from the same system clock the game logs use.
// The startup traces are stamped with std::chrono in the JVM and with startup::
// offsets in the launcher; this is the bridge the gap report needs to line them up.
static long long NowUnixMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

static const ULONGLONG kLogTailerFastWindowMs = 120000;
static const DWORD kLogTailerFastPollMs = 250;
static const DWORD kLogTailerIdlePollMs = 2000;

static constexpr char kPlayableMarker[] = "banditvault:playable";

struct LogTailerConfig {
    std::wstring path;
    std::wstring label;
};
static std::wstring TailTextForUi(const std::wstring& text, size_t maxLines = 14, size_t maxChars = 4200) {
    if (text.empty()) return Tr(L"Waiting for pre-launch log output...");

    size_t end = text.size();
    while (end > 0 && (text[end - 1] == L'\r' || text[end - 1] == L'\n')) {
        --end;
    }
    size_t start = end;
    size_t lines = 0;
    while (start > 0 && lines < maxLines) {
        --start;
        if (text[start] == L'\n') {
            ++lines;
        }
    }
    if (lines >= maxLines && start < end) {
        ++start;
    }
    if (end > start && end - start > maxChars) {
        start = end - maxChars;
        while (start < end && text[start] != L'\n') {
            ++start;
        }
        if (start < end) {
            ++start;
        }
    }

    std::wstring tail = text.substr(start, end - start);
    tail.erase(std::remove(tail.begin(), tail.end(), L'\r'), tail.end());
    for (wchar_t& ch : tail) {
        if (ch == L'\t') ch = L' ';
    }
    if (tail.empty()) return Tr(L"Waiting for pre-launch log output...");

    // The launch panel is not interactive, so keep each logical log line to one
    // visual row. Very long paths otherwise wrap and hide the newest entries.
    constexpr size_t maxLineChars = 150;
    std::wstring compact;
    size_t lineStart = 0;
    while (lineStart <= tail.size()) {
        size_t lineEnd = tail.find(L'\n', lineStart);
        if (lineEnd == std::wstring::npos) lineEnd = tail.size();
        std::wstring line = tail.substr(lineStart, lineEnd - lineStart);
        if (line.size() > maxLineChars) {
            constexpr size_t headChars = 96;
            constexpr size_t tailChars = maxLineChars - headChars - 5;
            line = line.substr(0, headChars) + L" ... " + line.substr(line.size() - tailChars);
        }
        if (!compact.empty()) compact += L'\n';
        compact += line;
        if (lineEnd >= tail.size()) break;
        lineStart = lineEnd + 1;
    }
    return compact.empty() ? Tr(L"Waiting for pre-launch log output...") : compact;
}

std::wstring ReadLaunchLogTailForUi(const std::vector<std::wstring>& paths, size_t maxLines) {
    for (const std::wstring& path : paths) {
        std::wstring text;
        if (ReadTextFile(path, text) && !text.empty()) {
            return TailTextForUi(text, maxLines);
        }
    }
    return Tr(L"Waiting for pre-launch log output...");
}

static void LogTextFileTail(const std::wstring& path, const wchar_t* label, DWORD maxBytes = 16384) {
    int fd = -1;
    errno_t openErr = _wsopen_s(&fd, path.c_str(), _O_RDONLY | _O_BINARY, _SH_DENYNO, _S_IREAD);
    if (openErr != 0 || fd < 0) {
        WriteLogF(L"%s unavailable: %s errno=%d winerr=%u", label ? label : L"log file", path.c_str(), openErr, GetLastError());
        return;
    }

    const __int64 size = _lseeki64(fd, 0, SEEK_END);
    if (size <= 0) {
        _close(fd);
        WriteLogF(L"%s empty: %s", label ? label : L"log file", path.c_str());
        return;
    }

    const DWORD bytesToRead = static_cast<DWORD>(size < maxBytes ? size : maxBytes);
    _lseeki64(fd, size - bytesToRead, SEEK_SET);

    std::string data(bytesToRead, '\0');
    const int bytesRead = _read(fd, data.data(), bytesToRead);
    _close(fd);
    if (bytesRead <= 0) {
        WriteLogF(L"%s read failed: %s errno=%d", label ? label : L"log file", path.c_str(), errno);
        return;
    }

    data.resize(static_cast<size_t>(bytesRead));
    for (char& ch : data) {
        if (ch == '\0') ch = ' ';
    }

    const int wideLen = MultiByteToWideChar(CP_UTF8, 0, data.c_str(), static_cast<int>(data.size()), nullptr, 0);
    std::wstring wide;
    if (wideLen > 0) {
        wide.resize(wideLen);
        MultiByteToWideChar(CP_UTF8, 0, data.c_str(), static_cast<int>(data.size()), wide.data(), wideLen);
    } else {
        wide = a2w(data.c_str());
    }

    WriteLogF(L"%s tail (%u bytes):\n%s", label ? label : L"log file", static_cast<unsigned>(bytesRead), wide.c_str());
}

// Milestones the game itself prints, matched against the tailed log. They turn
// "Minecraft init" into named phases without touching a single mod, and they are
// the only honest way to say where the remaining time goes once the JVM is up.
struct StartupMilestone {
    const wchar_t* phase;
    const wchar_t* first;
    const wchar_t* second;
};

static const StartupMilestone kStartupMilestones[] = {
    { L"game bootstrap",      L"loading minecraft ",       nullptr },
    { L"modlauncher start",   L"modlauncher running",      nullptr },
    // The three silences 1.0.25.27 ranked are bounded by these lines. Naming them
    // turns "37.9 s of nothing" into "mixin configs applied" without a single
    // change to what the game logs or when.
    { L"mixin java 21",       L"compatibility level java_21", nullptr },
    { L"launch target",       L"launching target 'forgeclient'", nullptr },
    { L"mixin java 17",       L"compatibility level set to java_17", nullptr },
    { L"lwjgl backend",       L"backend library: lwjgl",     nullptr },
    { L"narrator loaded",     L"narrator library",           nullptr },
    { L"mod discovery",       L"found mod file",           nullptr },
    { L"mod list ready",      L"loading ",                 L" mods" },
    { L"mod construction",    L"mod construction took",    nullptr },
    { L"mod construction",    L"completed construction",    nullptr },
    { L"data freeze",         L"freezing data",            nullptr },
    { L"data unfreeze",       L"unfreezing data",          nullptr },
    { L"load events sent",    L"sending load",             nullptr },
    { L"resource reload",     L"reloading resourcemanager", nullptr },
    { L"texture atlases",     L"created:",                 L"atlas" },
    { L"main menu ready",     L"sound engine started",     nullptr },
    { L"main menu ready",     L"openal initialized",       nullptr },
};

static std::wstring ToLowerForMilestones(const std::wstring& text) {
    std::wstring lower = text;
    for (wchar_t& ch : lower) ch = static_cast<wchar_t>(towlower(ch));
    return lower;
}

// ---------------------------------------------------------------------------
// Startup log timeline
//
// The phase marks say how long a stage took; this says what the game was doing
// inside it. Every line of latest.log is appended to startup_log_timeline.txt
// prefixed with its millisecond offset, and the largest silences between two
// consecutive lines are written into startup_timing.txt at the end of the
// session. A mod waiting on a socket, a lock or a 40 second class load shows up
// as a hole in that timeline with the exact line before it.
// ---------------------------------------------------------------------------

struct TimelineGap {
    long long ms = 0;
    std::wstring before;
    std::wstring after;
};

std::mutex g_timelineMutex;
std::ofstream g_timelineFile;
bool g_timelineDisabled = false;
bool g_timelineOpened = false;
long long g_timelineBytes = 0;
long long g_timelineLastMs = 0;
std::wstring g_timelineLastLine;
std::vector<TimelineGap> g_timelineGaps;
bool g_timelineFlushed = false;
// One pair of readings is all the gap report needs to place the launcher timeline on
// the wall clock. The sampler writes wall clock and the JVM logs write JVM uptime, so
// without this the four traces cannot be joined.
bool g_timelineClockSet = false;
long long g_timelineAnchorElapsedMs = 0;
long long g_timelineAnchorWallMs = 0;
// startup::ElapsedMs() immediately before JNI_CreateJavaVM. Fallback clock for the
// JVM logs when the sampler is disabled: off by the time the VM takes to boot, which
// does not matter for silences measured in seconds.
long long g_jvmCreateElapsedMs = 0;

constexpr long long kTimelineMaxBytes = 16LL * 1024 * 1024;
constexpr size_t kTimelineGapCount = 12;

static std::wstring StartupTimelinePath() {
    return GetEnvVarString(L"MC_LOG_DIR") + L"\\startup_log_timeline.txt";
}

static void RememberTimelineGap(long long gapMs, const std::wstring& before, const std::wstring& after) {
    if (gapMs < 1000) return;
    TimelineGap gap;
    gap.ms = gapMs;
    gap.before = before;
    gap.after = after;
    g_timelineGaps.push_back(gap);
    std::sort(g_timelineGaps.begin(), g_timelineGaps.end(),
        [](const TimelineGap& left, const TimelineGap& right) { return left.ms > right.ms; });
    if (g_timelineGaps.size() > kTimelineGapCount) g_timelineGaps.resize(kTimelineGapCount);
}

static void RecordStartupTimelineText(const std::wstring& text) {
    std::lock_guard<std::mutex> lock(g_timelineMutex);
    if (g_timelineDisabled) return;

    if (!g_timelineClockSet) {
        g_timelineClockSet = true;
        g_timelineAnchorElapsedMs = startup::ElapsedMs();
        g_timelineAnchorWallMs = NowUnixMs();
    }

    if (!g_timelineOpened) {
        g_timelineOpened = true;
        g_timelineFile.open(StartupTimelinePath(), std::ios::binary | std::ios::trunc);
        if (!g_timelineFile) {
            g_timelineDisabled = true;
            return;
        }
    }
    if (g_timelineBytes >= kTimelineMaxBytes) return;

    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos) end = text.size();
        std::wstring line = text.substr(start, end - start);
        start = end + 1;
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.pop_back();
        if (line.empty()) continue;

        const long long ms = startup::ElapsedMs();
        if (g_timelineLastMs > 0) RememberTimelineGap(ms - g_timelineLastMs, g_timelineLastLine, line);
        g_timelineLastMs = ms;
        g_timelineLastLine = line;

        std::string wide8;
        const int size = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()),
            nullptr, 0, nullptr, nullptr);
        if (size > 0) {
            wide8.resize(static_cast<size_t>(size));
            WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()),
                wide8.data(), size, nullptr, nullptr);
        }
        char prefix[32];
        const int prefixLen = sprintf_s(prefix, "%8lld\t", ms);
        g_timelineFile.write(prefix, prefixLen);
        g_timelineFile.write(wide8.data(), static_cast<std::streamsize>(wide8.size()));
        g_timelineFile.put('\n');
        g_timelineBytes += prefixLen + static_cast<long long>(wide8.size()) + 1;
    }
    g_timelineFile.flush();
}

static void FlushStartupTimelineGaps() {
    std::vector<TimelineGap> gaps;
    {
        std::lock_guard<std::mutex> lock(g_timelineMutex);
        if (g_timelineFlushed) return;
        g_timelineFlushed = true;
        gaps = g_timelineGaps;
        if (g_timelineFile.is_open()) g_timelineFile.flush();
    }
    if (gaps.empty()) return;
    startup::Mark(L"slowest silences in latest.log");
    for (const TimelineGap& gap : gaps) {
        wchar_t line[512];
        const std::wstring before = gap.before.size() > 90 ? gap.before.substr(0, 90) : gap.before;
        swprintf(line, 512, L"gap %6.1f s after: %s", static_cast<double>(gap.ms) / 1000.0, before.c_str());
        startup::Mark(line);
    }
}

// Milliseconds since the last line of latest.log, or 0 while the game has written
// nothing yet. A large number here is exactly the "silence" the timeline ranks.
static long long StartupSilentMs() {
    std::lock_guard<std::mutex> lock(g_timelineMutex);
    if (g_timelineLastMs <= 0) return 0;
    const long long now = startup::ElapsedMs();
    return now > g_timelineLastMs ? now - g_timelineLastMs : 0;
}

static std::wstring LastTimelineLine() {
    std::lock_guard<std::mutex> lock(g_timelineMutex);
    return g_timelineLastLine;
}

static startup_report::Clock CurrentReportClock() {
    startup_report::Clock clock;
    clock.elapsedAtWallAnchorMs = g_timelineAnchorElapsedMs;
    clock.wallAtAnchorMs = g_timelineAnchorWallMs;
    clock.jvmCreateElapsedMs = g_jvmCreateElapsedMs;
    return clock;
}

std::mutex g_gapReportMutex;

static int WriteGapReportNow(const wchar_t* reason) {
    const std::wstring directory = GetEnvVarString(L"MC_LOG_DIR");
    if (directory.empty()) return -1;
    std::lock_guard<std::mutex> lock(g_gapReportMutex);
    const startup_report::Clock clock = CurrentReportClock();
    const int windows = startup_report::WriteGapReport(directory, clock);
    WriteLogF(L"startup gap report after %s: %d window(s) analysed, see startup_gap_report.txt",
        reason ? reason : L"startup", windows);
    return windows;
}

std::atomic<bool> g_gapReportScheduled{ false };

// The useful moment is the end of the startup, not the end of the session: by then
// every trace is complete and the game is idle, so reading a few megabytes cannot be
// mistaken for a startup cost.
static void ScheduleGapReport(const wchar_t* reason) {
    bool expected = false;
    if (!g_gapReportScheduled.compare_exchange_strong(expected, true)) return;
    const std::wstring copy = reason ? reason : L"startup";
    std::thread([copy]() {
        // The JVM buffers its own log files; this also lets the main menu settle.
        std::this_thread::sleep_for(std::chrono::seconds(5));
        WriteGapReportNow(copy.c_str());
    }).detach();
}

static void ScanLogForStartupMilestones(const std::wstring& label, const std::wstring& text) {
    if (label != L"latest.log" || text.empty()) return;

    static std::mutex milestoneMutex;
    static std::wstring carry;
    std::lock_guard<std::mutex> lock(milestoneMutex);
    std::wstring window = carry + text;
    if (window.size() > 256) carry = window.substr(window.size() - 256);

    const std::wstring lower = ToLowerForMilestones(window);
    for (const StartupMilestone& milestone : kStartupMilestones) {
        if (lower.find(milestone.first) == std::wstring::npos) continue;
        if (milestone.second && lower.find(milestone.second) == std::wstring::npos) continue;
        if (!startup::MarkOnce(milestone.phase)) continue;
        if (std::wstring(milestone.phase) == L"main menu ready") ScheduleGapReport(L"main menu ready");
    }
}

static void LogUtf8Chunk(const std::wstring& label, const char* data, DWORD length) {
    if (!data || length == 0) return;

    UINT codePage = CP_UTF8;
    int wideLen = MultiByteToWideChar(codePage, 0, data, static_cast<int>(length), nullptr, 0);
    if (wideLen <= 0) {
        codePage = CP_ACP;
        wideLen = MultiByteToWideChar(codePage, 0, data, static_cast<int>(length), nullptr, 0);
    }
    if (wideLen <= 0) return;

    std::wstring wide(static_cast<size_t>(wideLen), L'\0');
    MultiByteToWideChar(codePage, 0, data, static_cast<int>(length), wide.data(), wideLen);
    for (wchar_t& ch : wide) {
        if (ch == L'\0') ch = L' ';
    }

    while (!wide.empty() && (wide.back() == L'\r' || wide.back() == L'\n')) {
        wide.pop_back();
    }
    if (!wide.empty()) {
        ScanLogForStartupMilestones(label, wide);
        if (label == L"latest.log") RecordStartupTimelineText(wide);
        WriteLogF(L"%s:\n%s", label.empty() ? L"log" : label.c_str(), wide.c_str());
    }
}

static DWORD WINAPI LogTailerThreadProc(LPVOID param) {
    std::wstring path;
    std::wstring label;
    if (param) {
        LogTailerConfig* config = static_cast<LogTailerConfig*>(param);
        path = config->path;
        label = config->label;
        delete config;
    }

    LARGE_INTEGER offset = {};
    char buffer[4096];
    bool attached = false;
    // keep enough overlap for a marker split across reads
    const bool watchPlayable = (label == L"xbox_compat.log");
    bool playableSent = false;
    std::string carry;
    // 5 tailers at 250ms is 20 file opens a second against files the jvm is writing
    ULONGLONG startedAt = GetTickCount64();

    while (InterlockedCompareExchange(&g_logTailerRunning, 1, 1) == 1) {
        HANDLE file = CreateFile2(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            OPEN_EXISTING,
            nullptr);

        if (file != INVALID_HANDLE_VALUE) {
            if (!attached) {
                WriteLogF(L"log tailer attached: %s -> %s", label.c_str(), path.c_str());
                attached = true;
            }

            LARGE_INTEGER fileSize = {};
            if (GetFileSizeEx(file, &fileSize)) {
                if (offset.QuadPart > fileSize.QuadPart) {
                    offset.QuadPart = 0;
                }

                SetFilePointerEx(file, offset, nullptr, FILE_BEGIN);
                for (;;) {
                    DWORD bytesRead = 0;
                    if (!ReadFile(file, buffer, sizeof(buffer), &bytesRead, nullptr) || bytesRead == 0) {
                        break;
                    }
                    offset.QuadPart += bytesRead;
                    if (watchPlayable && !playableSent) {
                        carry.append(buffer, bytesRead);
                        if (carry.find(kPlayableMarker) != std::string::npos) {
                            playableSent = true;
                            carry.clear();
                            telemetry::SendPlayable();
                        } else if (carry.size() > 1024) {
                            carry.erase(0, carry.size() - 64);
                        }
                    }
                    LogUtf8Chunk(label, buffer, bytesRead);
                }
            }
            CloseHandle(file);
        }

        const bool stillStarting = (GetTickCount64() - startedAt) < kLogTailerFastWindowMs;
        Sleep(stillStarting ? kLogTailerFastPollMs : kLogTailerIdlePollMs);
    }

    return 0;
}

static void StartOneLogTailer(const LogTailerConfig& config) {
    if (config.path.empty() ||
        g_logTailerThreadCount >= static_cast<int>(sizeof(g_logTailerThreads) / sizeof(g_logTailerThreads[0]))) {
        return;
    }

    LogTailerConfig* threadConfig = new (std::nothrow) LogTailerConfig(config);
    if (!threadConfig) {
        WriteLogF(L"Failed to allocate log tailer config for %s", config.label.c_str());
        return;
    }

    HANDLE thread = CreateThread(nullptr, 0, LogTailerThreadProc, threadConfig, 0, nullptr);
    if (!thread) {
        delete threadConfig;
        WriteLogF(L"Failed to start log tailer for %s err=%u", config.label.c_str(), GetLastError());
        return;
    }

    g_logTailerThreads[g_logTailerThreadCount++] = thread;
}

static bool StartLogTailers(const std::vector<LogTailerConfig>& configs) {
    if (configs.empty()) return false;
    if (InterlockedCompareExchange(&g_logTailerRunning, 1, 0) != 0) return false;

    g_logTailerThreadCount = 0;
    for (const auto& config : configs) {
        StartOneLogTailer(config);
    }

    if (g_logTailerThreadCount == 0) {
        InterlockedExchange(&g_logTailerRunning, 0);
        return false;
    }

    WriteLogF(L"started %d log tailer(s)", g_logTailerThreadCount);
    return true;
}

static void StopLogTailers() {
    FlushStartupTimelineGaps();
    if (InterlockedExchange(&g_logTailerRunning, 0) == 0) return;
    for (int i = 0; i < g_logTailerThreadCount; ++i) {
        if (!g_logTailerThreads[i]) continue;
        WaitForSingleObject(g_logTailerThreads[i], 1000);
        CloseHandle(g_logTailerThreads[i]);
        g_logTailerThreads[i] = NULL;
    }
    g_logTailerThreadCount = 0;
}

struct LogTailerGuard {
    bool active;

    explicit LogTailerGuard(bool started) : active(started) {}
    ~LogTailerGuard() {
        if (active) {
            StopLogTailers();
        }
    }
};
static std::wstring FileUriFromPath(const std::wstring& path) {
    const std::wstring normalized = fwd(path);
    if (normalized.empty()) return L"file:///";

    std::wstring uri = L"file:///";
    for (wchar_t c : normalized) {
        switch (c) {
        case L' ':
            uri += L"%20";
            break;
        case L'#':
            uri += L"%23";
            break;
        case L'%':
            uri += L"%25";
            break;
        case L'?':
            uri += L"%3F";
            break;
        default:
            uri += c;
            break;
        }
    }
    return uri;
}

static bool IsJvmMemoryOption(const std::wstring& arg) {
    const std::wstring trimmed = TrimWhitespace(arg);
    if (trimmed.empty()) return false;
    const std::wstring lower = ToLowerW(trimmed);
    return lower.rfind(L"-xmx", 0) == 0 ||
        lower.rfind(L"-xms", 0) == 0 ||
        lower.rfind(L"-xx:maxram", 0) == 0 ||
        lower.rfind(L"-xx:initialram", 0) == 0 ||
        lower.rfind(L"-xx:heap", 0) == 0;
}

void CollectManifestLibraryJars(
    const std::wstring& manifestPath,
    const std::wstring& runtimeRoot,
    const std::wstring& packageDir,
    std::vector<std::wstring>& jars) {
    std::vector<DownloadManifestEntry> entries;
    if (!ReadDownloadManifest(manifestPath, entries)) return;
    for (const auto& e : entries) {
        std::wstring rel = e.relativePath;
        std::replace(rel.begin(), rel.end(), L'\\', L'/');
        for (wchar_t& c : rel) c = static_cast<wchar_t>(towlower(c));
        if (rel.rfind(L"game/libraries/", 0) != 0) continue;
        if (rel.size() < 4 || rel.compare(rel.size() - 4, 4, L".jar") != 0) continue;
        if (rel.find(L"-natives-") != std::wstring::npos) continue;
        if (rel.find(L"-installer.jar") != std::wstring::npos) continue;
        const std::wstring libraryRelative = e.relativePath.substr(wcslen(L"game\\libraries\\"));
        const std::wstring packagedOverride = packageDir + L"\\runtime\\libraries\\" + libraryRelative;
        const std::wstring abs =
            GetFileAttributesW(packagedOverride.c_str()) != INVALID_FILE_ATTRIBUTES
                ? packagedOverride
                : JoinRuntimeRelativePath(runtimeRoot, e.relativePath);
        if (!abs.empty()) jars.push_back(abs);
    }
}

static HANDLE OpenRedirectOutputFile(const std::wstring& path) {
    EnsureDirectoryTree(GetParentDir(path));
    return CreateFile2(
        path.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        CREATE_ALWAYS,
        nullptr);
}

static bool BindCrtFdToHandle(int targetFd, HANDLE fileHandle) {
    if (fileHandle == INVALID_HANDLE_VALUE) return false;

    HANDLE crtHandle = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(
            GetCurrentProcess(),
            fileHandle,
            GetCurrentProcess(),
            &crtHandle,
            0,
            TRUE,
            DUPLICATE_SAME_ACCESS)) {
        return false;
    }

    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(crtHandle), _O_TEXT);
    if (fd < 0) {
        CloseHandle(crtHandle);
        return false;
    }

    if (_dup2(fd, targetFd) != 0) {
        _close(fd);
        return false;
    }
    _close(fd);
    return true;
}

static bool RedirectStdStreams(const std::wstring& stdoutPath, const std::wstring& stderrPath) {
    if (g_redirectedStdoutHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_redirectedStdoutHandle);
        g_redirectedStdoutHandle = INVALID_HANDLE_VALUE;
    }
    if (g_redirectedStderrHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_redirectedStderrHandle);
        g_redirectedStderrHandle = INVALID_HANDLE_VALUE;
    }

    g_redirectedStdoutHandle = OpenRedirectOutputFile(stdoutPath);
    if (g_redirectedStdoutHandle == INVALID_HANDLE_VALUE) {
        return false;
    }

    g_redirectedStderrHandle = OpenRedirectOutputFile(stderrPath.empty() ? stdoutPath : stderrPath);
    if (g_redirectedStderrHandle == INVALID_HANDLE_VALUE) {
        CloseHandle(g_redirectedStdoutHandle);
        g_redirectedStdoutHandle = INVALID_HANDLE_VALUE;
        return false;
    }

    if (!SetStdHandle(STD_OUTPUT_HANDLE, g_redirectedStdoutHandle) ||
        !SetStdHandle(STD_ERROR_HANDLE, g_redirectedStderrHandle)) {
        return false;
    }

    if (!BindCrtFdToHandle(1, g_redirectedStdoutHandle) ||
        !BindCrtFdToHandle(2, g_redirectedStderrHandle)) {
        return false;
    }

    FILE* out = _fdopen(_dup(1), "w");
    FILE* err = _fdopen(_dup(2), "w");
    if (out) *stdout = *out;
    if (err) *stderr = *err;
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);

    printf("[launcher] stdout redirect probe\n");
    fprintf(stderr, "[launcher] stderr redirect probe\n");
    fflush(stdout);
    fflush(stderr);

    DWORD written = 0;
    static const char kStdoutProbe[] = "[launcher] Win32 stdout redirect probe\r\n";
    static const char kStderrProbe[] = "[launcher] Win32 stderr redirect probe\r\n";
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), kStdoutProbe, sizeof(kStdoutProbe) - 1, &written, nullptr);
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), kStderrProbe, sizeof(kStderrProbe) - 1, &written, nullptr);
    return true;
}

bool PublishCoreWindowProperty(ICoreWindow* window) {
    if (!window) return false;

    ComPtr<ICoreApplication> coreApp;
    HRESULT hr = GetActivationFactory(
        HStringReference(RuntimeClass_Windows_ApplicationModel_Core_CoreApplication).Get(),
        &coreApp);
    if (FAILED(hr)) {
        WriteLogF(L"CoreApplication activation failed hr=0x%08X", hr);
        return false;
    }

    ComPtr<IPropertySet> props;
    hr = coreApp->get_Properties(props.GetAddressOf());
    if (FAILED(hr)) {
        WriteLogF(L"CoreApplication.get_Properties failed hr=0x%08X", hr);
        return false;
    }

    ComPtr<IMap<HSTRING, IInspectable*>> propMap;
    hr = props.As(&propMap);
    if (FAILED(hr)) {
        WriteLogF(L"CoreApplication properties As(IMap) failed hr=0x%08X", hr);
        return false;
    }

    boolean replaced = false;
    hr = propMap->Insert(HStringReference(kEGLNativeWindowTypeProperty).Get(), window, &replaced);
    if (FAILED(hr)) {
        WriteLogF(L"CoreApplication properties insert failed hr=0x%08X", hr);
        return false;
    }

    Rect bounds = {};
    if (SUCCEEDED(window->get_Bounds(&bounds))) {
        WriteLogF(L"Published CoreWindow for EGL (%dx%d)%s",
            (int)bounds.Width, (int)bounds.Height, replaced ? L" [replaced]" : L"");
    } else {
        WriteLogF(L"Published CoreWindow for EGL%s", replaced ? L" [replaced]" : L"");
    }
    return true;
}

static bool PreloadJvm(
    const std::wstring& exeDir,
    const std::wstring& jreDir,
    const std::wstring& packagedJreRelativeDir,
    const std::wstring& nativesDir,
    HMODULE* jvmModule) {
    const std::wstring jreBin = jreDir + L"\\bin";
    const std::wstring jreServer = jreBin + L"\\server";
    const std::wstring path = jreBin + L";" + jreServer + L";" + exeDir + L";" + nativesDir + L";" + GetEnvVarString(L"PATH");
    SetEnvironmentVariableW(L"PATH", path.c_str());
    SetEnvironmentVariableW(L"JAVA_HOME", jreDir.c_str());

    const std::wstring packagedPrefix = packagedJreRelativeDir.empty() ? L"jre" : packagedJreRelativeDir;
    auto loadPackaged = [&](const std::wstring& relativePath, const wchar_t* label) -> HMODULE {
        HMODULE module = LoadPackagedLibrary(relativePath.c_str(), 0);
        if (!module) {
            WriteLogF(L"LoadPackagedLibrary(%s) failed err=%u", label, GetLastError());
        }
        return module;
    };

    // Preload the JRE CRT/runtime DLLs from jre\bin so jvm.dll can resolve
    // its non-system imports while running inside the app package.
	loadPackaged(packagedPrefix + L"\\bin\\vcruntime140.dll", L"vcruntime140.dll");
    loadPackaged(packagedPrefix + L"\\bin\\vcruntime140_1.dll", L"vcruntime140_1.dll");
    loadPackaged(packagedPrefix + L"\\bin\\msvcp140.dll", L"msvcp140.dll");
    loadPackaged(packagedPrefix + L"\\bin\\jli.dll", L"jli.dll");

    *jvmModule = loadPackaged(packagedPrefix + L"\\bin\\server\\jvm.dll", L"jvm.dll");
    if (!*jvmModule) {
        return false;
    }

	loadPackaged(packagedPrefix + L"\\bin\\java.dll", L"java.dll");

    WriteLogF(L"JVM DLLs loaded from package runtime %s", packagedPrefix.c_str());
    return true;
}

static std::wstring JStringToWide(JNIEnv* env, jstring value) {
    if (!env || !value) return std::wstring();
    const char* utf8 = env->GetStringUTFChars(value, nullptr);
    if (!utf8) {
        env->ExceptionClear();
        return std::wstring();
    }
    std::wstring wide = a2w(utf8);
    env->ReleaseStringUTFChars(value, utf8);
    return wide;
}

static std::wstring JavaObjectToWideString(JNIEnv* env, jobject object) {
    if (!env || !object) return std::wstring();
    jclass objectClass = env->FindClass("java/lang/Object");
    if (!objectClass) {
        env->ExceptionClear();
        return std::wstring();
    }
    jmethodID toString = env->GetMethodID(objectClass, "toString", "()Ljava/lang/String;");
    env->DeleteLocalRef(objectClass);
    if (!toString) {
        env->ExceptionClear();
        return std::wstring();
    }
    jstring stringValue = static_cast<jstring>(env->CallObjectMethod(object, toString));
    if (!stringValue || env->ExceptionCheck()) {
        env->ExceptionClear();
        return std::wstring();
    }
    std::wstring wide = JStringToWide(env, stringValue);
    env->DeleteLocalRef(stringValue);
    return wide;
}

static bool CheckAndClearReturnToLauncherSignal(JNIEnv* env, const wchar_t* stage) {
    if (!env || !env->ExceptionCheck()) return false;

    jthrowable throwable = env->ExceptionOccurred();
    env->ExceptionClear();
    if (!throwable) {
        return false;
    }

    const std::wstring exceptionText = JavaObjectToWideString(env, throwable);
    const bool isReturnSignal =
        exceptionText.find(L"BanditVaultReturnToLauncher") != std::wstring::npos ||
        exceptionText.find(L"ReturnToLauncherSignal") != std::wstring::npos;

    if (isReturnSignal) {
        WriteLogF(L"Java return-to-launcher signal during %s: %s", stage, exceptionText.c_str());
        env->DeleteLocalRef(throwable);
        return true;
    }

    env->Throw(throwable);
    env->DeleteLocalRef(throwable);
    return false;
}




static void DumpJavaThreadStacks(JavaVM* vm, const wchar_t* reason) {
    if (!vm) return;

    JNIEnv* env = nullptr;
    bool attached = false;
    jint envResult = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_8);
    if (envResult == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr) != JNI_OK || !env) {
            WriteLog(L"Java thread dump failed: AttachCurrentThread failed");
            return;
        }
        attached = true;
    } else if (envResult != JNI_OK || !env) {
        WriteLogF(L"Java thread dump failed: GetEnv => %d", envResult);
        return;
    }

    WriteLogF(L"Java thread dump begin: %s", reason ? reason : L"watchdog");

    jclass threadClass = env->FindClass("java/lang/Thread");
    jclass mapClass = env->FindClass("java/util/Map");
    jclass setClass = env->FindClass("java/util/Set");
    jclass iteratorClass = env->FindClass("java/util/Iterator");
    jclass entryClass = env->FindClass("java/util/Map$Entry");
    if (!threadClass || !mapClass || !setClass || !iteratorClass || !entryClass || env->ExceptionCheck()) {
        env->ExceptionClear();
        WriteLog(L"Java thread dump failed: class lookup failed");
        goto done;
    }

    {
        jmethodID getAllStackTraces = env->GetStaticMethodID(threadClass, "getAllStackTraces", "()Ljava/util/Map;");
        jmethodID getName = env->GetMethodID(threadClass, "getName", "()Ljava/lang/String;");
        jmethodID getState = env->GetMethodID(threadClass, "getState", "()Ljava/lang/Thread$State;");
        jmethodID entrySet = env->GetMethodID(mapClass, "entrySet", "()Ljava/util/Set;");
        jmethodID iterator = env->GetMethodID(setClass, "iterator", "()Ljava/util/Iterator;");
        jmethodID hasNext = env->GetMethodID(iteratorClass, "hasNext", "()Z");
        jmethodID next = env->GetMethodID(iteratorClass, "next", "()Ljava/lang/Object;");
        jmethodID getKey = env->GetMethodID(entryClass, "getKey", "()Ljava/lang/Object;");
        jmethodID getValue = env->GetMethodID(entryClass, "getValue", "()Ljava/lang/Object;");
        if (!getAllStackTraces || !getName || !getState || !entrySet || !iterator ||
            !hasNext || !next || !getKey || !getValue || env->ExceptionCheck()) {
            env->ExceptionClear();
            WriteLog(L"Java thread dump failed: method lookup failed");
            goto done;
        }

        jobject traces = env->CallStaticObjectMethod(threadClass, getAllStackTraces);
        jobject entries = traces ? env->CallObjectMethod(traces, entrySet) : nullptr;
        jobject iter = entries ? env->CallObjectMethod(entries, iterator) : nullptr;
        if (!iter || env->ExceptionCheck()) {
            env->ExceptionClear();
            WriteLog(L"Java thread dump failed: iterator creation failed");
            if (traces) env->DeleteLocalRef(traces);
            if (entries) env->DeleteLocalRef(entries);
            goto done;
        }

        int threadCount = 0;
        while (threadCount < 64 && env->CallBooleanMethod(iter, hasNext) == JNI_TRUE && !env->ExceptionCheck()) {
            jobject entry = env->CallObjectMethod(iter, next);
            jobject thread = entry ? env->CallObjectMethod(entry, getKey) : nullptr;
            jobjectArray frames = entry ? static_cast<jobjectArray>(env->CallObjectMethod(entry, getValue)) : nullptr;
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                WriteLog(L"Java thread dump stopped: entry read failed");
                if (entry) env->DeleteLocalRef(entry);
                break;
            }

            jstring nameString = thread ? static_cast<jstring>(env->CallObjectMethod(thread, getName)) : nullptr;
            jobject stateObject = thread ? env->CallObjectMethod(thread, getState) : nullptr;
            std::wstring name = JStringToWide(env, nameString);
            std::wstring state = JavaObjectToWideString(env, stateObject);
            const jsize frameCount = frames ? env->GetArrayLength(frames) : 0;

            WriteLogF(L"  Thread \"%s\" state=%s frames=%d",
                name.empty() ? L"?" : name.c_str(),
                state.empty() ? L"?" : state.c_str(),
                static_cast<int>(frameCount));

            const jsize framesToLog = frameCount < 12 ? frameCount : 12;
            for (jsize i = 0; i < framesToLog; ++i) {
                jobject frame = env->GetObjectArrayElement(frames, i);
                std::wstring frameText = JavaObjectToWideString(env, frame);
                WriteLogF(L"    at %s", frameText.empty() ? L"?" : frameText.c_str());
                if (frame) env->DeleteLocalRef(frame);
            }

            if (nameString) env->DeleteLocalRef(nameString);
            if (stateObject) env->DeleteLocalRef(stateObject);
            if (frames) env->DeleteLocalRef(frames);
            if (thread) env->DeleteLocalRef(thread);
            if (entry) env->DeleteLocalRef(entry);
            ++threadCount;
        }

        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            WriteLog(L"Java thread dump ended after clearing an exception");
        }
        WriteLogF(L"Java thread dump end: %d threads", threadCount);

        env->DeleteLocalRef(iter);
        env->DeleteLocalRef(entries);
        env->DeleteLocalRef(traces);
    }

done:
    if (entryClass) env->DeleteLocalRef(entryClass);
    if (iteratorClass) env->DeleteLocalRef(iteratorClass);
    if (setClass) env->DeleteLocalRef(setClass);
    if (mapClass) env->DeleteLocalRef(mapClass);
    if (threadClass) env->DeleteLocalRef(threadClass);
    if (attached) {
        vm->DetachCurrentThread();
    }
}

bool RunEmbeddedMinecraft(const std::wstring& exeDir,
    const std::wstring& packageDir,
    const std::wstring& jreDir,
    const std::wstring& packagedJreRelativeDir,
    const std::wstring& javaBasePatchName,
    const std::wstring& javaZipfsPatchName,
    const std::wstring& javaDesktopPatchName,
    const std::wstring& gameDir,
    const std::wstring& assetsDir,
    const std::wstring& nativesDir,
    const std::wstring& bundledModsDir,
    const std::wstring& userModsDir,
    const std::wstring& clientJar,
    const std::wstring& javaLog,
    const std::wstring& argsPath,
    const std::wstring& classPath,
    const std::wstring& launchVersion,
    const std::wstring& assetIndex,
    const std::wstring& minecraftVersion,
    const std::wstring& loader,
    const std::wstring& loaderVersion,
    const std::wstring& mainClassName,
    const std::vector<std::wstring>& extraJvmArgs,
    const std::vector<std::wstring>& extraGameArgs,
    const std::wstring& neoFormVersion,
    const std::wstring& neoForgeInstallToolsVersion,
    const std::wstring& neoForgeBinaryPatcherVersion,
    const LaunchAuthConfig& authConfig,
    LaunchProgressCallback progress)
{
    const auto reportProgress = [&](const wchar_t* status, const wchar_t* detail, float value) {
        if (progress) {
            progress(status, detail, value);
        }
    };

    if (g_embeddedJvmUsed) {
        WriteLog(L"Refusing launch: this process has already run a JVM, it cannot start another");
        reportProgress(
            Tr(L"Restart the launcher"),
            Tr(L"A previous launch already used this session's Java runtime. Close the launcher and open it again."),
            1.0f);
        return false;
    }

    const LoaderId loaderId = ParseLoaderId(loader);
    std::wstring loaderLabel = L"Minecraft";
    if (loaderId == LoaderId::Fabric) {
        loaderLabel = L"Fabric";
    } else if (loaderId == LoaderId::NeoForge) {
        loaderLabel = L"NeoForge";
    } else if (loaderId == LoaderId::Forge || loaderId == LoaderId::Cleanroom) {
        loaderLabel = L"Forge";
    }
    reportProgress(
        Tr(L"Starting Minecraft"),
        (TrFormat(L"Preparing {0} and launch files.", { loaderLabel })).c_str(),
        0.12f);
    const std::wstring effectiveMainClass = LoaderDefaultMainClass(loaderId, mainClassName);
    std::wstring mainClassPath = effectiveMainClass;
    std::replace(mainClassPath.begin(), mainClassPath.end(), L'.', L'/');
    const std::wstring libraryDir = exeDir + L"\\game\\libraries";
    const std::wstring neoForgeVersionForLaunch = NeoForgeVersionFromLaunchVersion(launchVersion);
    std::wstring neoFormVersionForLaunch = !neoFormVersion.empty()
        ? neoFormVersion
        : FirstArgValue(extraGameArgs, L"--fml.neoFormVersion");
    if (neoFormVersionForLaunch.empty() && loaderId == LoaderId::Forge) {
        neoFormVersionForLaunch = FirstArgValue(extraGameArgs, L"--fml.mcpVersion");
    }
    const std::wstring neoForgeUniversalJar =
        loaderId == LoaderId::NeoForge && !neoForgeVersionForLaunch.empty()
            ? libraryDir + L"\\" + MavenPath(L"net.neoforged", L"neoforge", neoForgeVersionForLaunch, L"universal")
            : L"";
    std::wstring neoForgeMinecraftSrgJar;
    if (!minecraftVersion.empty() && !neoFormVersionForLaunch.empty()) {
        const std::wstring mcAndNeoForm = minecraftVersion + L"-" + neoFormVersionForLaunch;
        neoForgeMinecraftSrgJar = libraryDir + L"\\" + MavenPath(L"net.minecraft", L"client", mcAndNeoForm, L"srg");
    }
    if (loaderId == LoaderId::NeoForge && CompareVersionNumbers(w2a(minecraftVersion), "1.21.10") >= 0) {
        neoForgeMinecraftSrgJar = libraryDir + L"\\" + MavenPath(L"net.neoforged", L"minecraft-client-patched", neoForgeVersionForLaunch);
    }
    auto expandLaunchArg = [&](std::wstring arg) {
        auto replaceAll = [&](const std::wstring& from, const std::wstring& to) {
            size_t pos = 0;
            while ((pos = arg.find(from, pos)) != std::wstring::npos) {
                arg.replace(pos, from.size(), to);
                pos += to.size();
            }
        };
        replaceAll(L"${library_directory}", fwd(libraryDir));
        replaceAll(L"${classpath_separator}", L";");
        replaceAll(L"${version_name}", launchVersion);
        replaceAll(L"${natives_directory}", fwd(nativesDir));
        replaceAll(L"${launcher_name}", L"BanditLauncher");
        replaceAll(L"${launcher_version}", L"1");
        return arg;
    };
    // Use the app's LocalState root for native extraction. Profile/game subdirectories
    // can be visible to Java but rejected by WindowsFileStore/JNA on Xbox UWP.
    const std::wstring jnaTmpDir = exeDir + L"\\tmp";
    const std::wstring lwjglTmpDir = exeDir + L"\\tmp";
    const std::wstring launcherOverrideDir = gameDir + L"\\launcher-overrides";
    const std::wstring packagedNativesDir = packageDir + L"\\natives";
    const bool suppliedNativesReady =
        GetFileAttributesW((nativesDir + L"\\lwjgl.dll").c_str()) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW((nativesDir + L"\\glfw.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
    const bool packagedNativesReady =
        GetFileAttributesW((packagedNativesDir + L"\\lwjgl.dll").c_str()) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW((packagedNativesDir + L"\\glfw.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
    const std::wstring lwjglNativeDir =
        suppliedNativesReady ? nativesDir :
        (packagedNativesReady ? packagedNativesDir : nativesDir);
    const std::wstring lwjglGlfwDll = lwjglNativeDir + L"\\glfw.dll";
    const std::wstring logConfigPath = exeDir + L"\\game\\log_configs\\client-uwp.xml";
    const std::wstring fabricLogPath = gameDir + L"\\logs\\fabric-loader.log";
    const std::wstring forgeLogPath = gameDir + L"\\logs\\forge-loader.log";
    const std::wstring latestLogPath = gameDir + L"\\logs\\latest.log";
    const std::wstring xboxCompatLogPath = gameDir + L"\\xbox_compat.log";
    const std::wstring launcherLogDir = LogsCurrentDir(exeDir);
    EnsureDirectoryTree(launcherLogDir);
    const std::wstring stderrLogPath = launcherLogDir + L"\\stderr_stream.log";

    EnsureDirectoryTree(gameDir + L"\\logs");
    EnsureDirectoryTree(gameDir + L"\\crash-reports");
    EnsureDirectoryTree(gameDir + L"\\saves");
    EnsureDirectoryTree(gameDir + L"\\resourcepacks");
    EnsureDirectoryTree(gameDir + L"\\screenshots");
    EnsureDirectoryTree(gameDir + L"\\config");
    const bool jnaTmpCreated = EnsureDirectoryTree(jnaTmpDir);
    WriteLogF(L"JNA/Java temp directory: path=%s ensure=%d", jnaTmpDir.c_str(), jnaTmpCreated ? 1 : 0);
    ProbeDirectoryWriteAccess(jnaTmpDir, L"java.io.tmpdir / jna.tmpdir");
    EnsureDirectoryTree(launcherOverrideDir);
    DeleteDirectoryTree(gameDir + L"\\showdown");
    DeleteDirectoryTree(exeDir + L"\\showdown");
    EnsureDirectoryTree(gameDir + L"\\showdown");
    EnsureDirectoryTree(exeDir + L"\\showdown");
    EnsureDirectoryTree(userModsDir);
    if ((loaderId == LoaderId::Forge || loaderId == LoaderId::NeoForge || loaderId == LoaderId::Cleanroom) &&
        !bundledModsDir.empty() &&
        DirectoryExists(bundledModsDir)) {
        SyncDirectoryContents(bundledModsDir, userModsDir);
        WriteLogF(L"Synced bundled loader mods from %s to %s", bundledModsDir.c_str(), userModsDir.c_str());
    }
    const int earlyBlockedRemoved = PurgeBlockedModsFromDir(exeDir, userModsDir);
    if (earlyBlockedRemoved > 0) {
        WriteLogF(L"Removed %d blocked mod(s) from active profile before configuring launch", earlyBlockedRemoved);
    }
    ConfigureKnownModDefaults(gameDir, userModsDir, minecraftVersion, bundledModsDir);
    if (SetCurrentDirectoryW(gameDir.c_str())) {
        WriteLogF(L"Process current directory set to gameDir: %s", gameDir.c_str());
    } else {
        WriteLogF(L"Failed to set process current directory to gameDir err=%u", GetLastError());
    }
    const bool lwjglTmpCreated = EnsureDirectoryTree(lwjglTmpDir);
    WriteLogF(L"LWJGL temp directory: path=%s ensure=%d", lwjglTmpDir.c_str(), lwjglTmpCreated ? 1 : 0);
    ProbeDirectoryWriteAccess(lwjglTmpDir, L"LWJGL extraction directory");
    DeleteFileW(javaLog.c_str());
    DeleteFileW(stderrLogPath.c_str());
    DeleteFileW(fabricLogPath.c_str());
    DeleteFileW(forgeLogPath.c_str());
    DeleteFileW(latestLogPath.c_str());
    DeleteFileW(xboxCompatLogPath.c_str());

    if (!RedirectStdStreams(javaLog, stderrLogPath)) {
        WriteLogF(L"Failed to redirect stdout/stderr errno=%d winerr=%u", errno, GetLastError());
    } else {
        WriteLog(L"stdout redirected to logs/current/java_output.log; stderr redirected to logs/current/stderr_stream.log");
    }

    const std::vector<LogTailerConfig> tailerConfigs = {
        LogTailerConfig{ javaLog, L"java_output.log" },
        LogTailerConfig{ stderrLogPath, L"stderr_stream.log" },
        LogTailerConfig{ loaderId == LoaderId::Fabric ? fabricLogPath : forgeLogPath, LoaderTailLogLabel(loaderId) },
        LogTailerConfig{ latestLogPath, L"latest.log" },
        LogTailerConfig{ xboxCompatLogPath, L"xbox_compat.log" }
    };
    LogTailerGuard logTailers(StartLogTailers(tailerConfigs));

    FILE* af = nullptr;
    _wfopen_s(&af, argsPath.c_str(), L"w");
    if (!af) {
        WriteLogF(L"FAILED args file err=%u", GetLastError());
        return false;
    }

    LoaderJvmContext loaderCtx;
    loaderCtx.loader = loaderId;
    loaderCtx.mainClass = effectiveMainClass;
    loaderCtx.prepClassPath = classPath;
    loaderCtx.exeDir = exeDir;
    loaderCtx.packageDir = packageDir;
    loaderCtx.gameDir = gameDir;
    loaderCtx.clientJar = clientJar;
    loaderCtx.bundledModsDir = bundledModsDir;
    loaderCtx.userModsDir = userModsDir;
    loaderCtx.launchVersion = launchVersion;
    loaderCtx.loaderVersion = loaderVersion;
    loaderCtx.minecraftVersion = minecraftVersion;
    loaderCtx.neoFormVersion = neoFormVersion;
    loaderCtx.neoForgeInstallToolsVersion = neoForgeInstallToolsVersion;
    loaderCtx.neoForgeBinaryPatcherVersion = neoForgeBinaryPatcherVersion;
    loaderCtx.extraGameArgs = extraGameArgs;
    loaderCtx.launcherOverrideDir = launcherOverrideDir;
    loaderCtx.launcherLogDir = launcherLogDir;
    loaderCtx.fabricLogPath = fabricLogPath;
    loaderCtx.libraryDir = libraryDir;
    loaderCtx.neoForgeMinecraftSrgJar = neoForgeMinecraftSrgJar;
    loaderCtx.expandLaunchArg = expandLaunchArg;

    std::wstring effectiveClassPath = classPath;
    LoaderJvmSetupResult loaderSetup;
    LoaderAdjustClasspath(loaderCtx, effectiveClassPath, loaderSetup);
    effectiveClassPath = loaderSetup.effectiveClassPath;
    const bool neoForgeStartedWithGameClassPath = loaderSetup.neoForgeStartedWithGameClassPath;

    std::vector<std::string> vmOptionStorage;
    vmOptionStorage.reserve(64);
    // 5120 MB app budget on series s dev mode, so a 3G heap that never resizes fits
    vmOptionStorage.push_back("-Xmx3G");
    // 512M made G1 grow the heap in steps while the loader registered blocks and
    // models, but committing 2G up front leaves less headroom in the 5120 MB app
    // budget for mesa and the driver, which is where the D3DKMT failures come from
    // when a 100 mod pack sits at 4.2 GB. 1G is the compromise; jvm_args.txt can
    // override it on the console for a measurement without rebuilding.
    const std::string xmsOption = "-Xms1G";
    vmOptionStorage.push_back(xmsOption);
    vmOptionStorage.push_back("-XX:MaxDirectMemorySize=512M");

    // ignoreUnrecognized is JNI_FALSE, so a typo in jvm_args.txt would stop it booting
    vmOptionStorage.push_back("-XX:+IgnoreUnrecognizedVMOptions");
    vmOptionStorage.push_back("-XX:+UnlockExperimentalVMOptions");
    vmOptionStorage.push_back("-XX:+UseG1GC");
    // the 200ms default target lets young gen reach 2.2G before collecting
    vmOptionStorage.push_back("-XX:MaxGCPauseMillis=50");
    vmOptionStorage.push_back("-XX:G1NewSizePercent=20");
    vmOptionStorage.push_back("-XX:G1ReservePercent=20");
    vmOptionStorage.push_back("-XX:G1HeapRegionSize=32M");
    // hsperfdata is mmapped and rewritten every collection, on console storage that is a frame hitch
    vmOptionStorage.push_back("-XX:+PerfDisableSharedMem");
    // reference processing off the main thread: mod loading keeps thousands of
    // class loader references alive and the serial phase showed up in the launch log
    vmOptionStorage.push_back("-XX:+ParallelRefProcEnabled");
    // mods and forge still call System.gc() in a few places; a full collection in
    // the middle of startup costs seconds and gains nothing
    vmOptionStorage.push_back("-XX:+DisableExplicitGC");
    WriteLogF(L"JVM heap: -Xmx3G %s -XX:MaxDirectMemorySize=512M, G1 at 50ms pause target, parallel ref processing, explicit GCs ignored",
        a2w(xmsOption.c_str()).c_str());
    // 1.0.25.28 diagnostics: the JVM's own record of what it was doing while it was
    // printing nothing. gc* answers "was it collecting", class+load answers "what was
    // it loading and from which jar", safepoint answers "how long did the world stop".
    // Both files land in LocalState next to the launcher logs, so latest.log stays
    // readable, and a path HotSpot cannot open is a warning on stderr, never a failed
    // launch. jvm_args.txt is applied after this, so either can be switched off with
    // -Xlog:gc*=off / -Xlog:class+load=off without rebuilding.
    // MC_LOG_DIR is the directory the timeline and the timing file already use, so the
    // JVM traces go next to the report that reads them even if the launcher was
    // started with a different root.
    std::wstring traceDir = GetEnvVarString(L"MC_LOG_DIR");
    if (traceDir.empty()) traceDir = launcherLogDir;
    const std::wstring jvmGcLog = traceDir + L"\\jvm_gc.log";
    const std::wstring jvmClassLog = traceDir + L"\\jvm_classes.log";
    vmOptionStorage.push_back("-Xlog:gc*,safepoint=info:file=" + w2a(fwd(jvmGcLog)) + ":uptime,level,tags");
    vmOptionStorage.push_back("-Xlog:class+load=info:file=" + w2a(fwd(jvmClassLog)) + ":uptime");
    vmOptionStorage.push_back("-Dbanditvault.log.dir=" + w2a(fwd(traceDir)));
    WriteLogF(L"JVM traces: %s and %s", jvmGcLog.c_str(), jvmClassLog.c_str());
    vmOptionStorage.push_back("--enable-native-access=ALL-UNNAMED");
    // Run before Minecraft/ForgeRust so Java-level temp access checks are captured
    // independently of the native Win32 write probe above.
    const std::wstring tempProbeAgent =
        packageDir + L"\\runtime\\diagnostics\\temp-access-probe.jar";
    if (GetFileAttributesW(tempProbeAgent.c_str()) != INVALID_FILE_ATTRIBUTES) {
        vmOptionStorage.push_back("-javaagent:" + w2a(fwd(tempProbeAgent)));
        WriteLogF(L"Java temp access diagnostic agent enabled: %s", tempProbeAgent.c_str());
    } else {
        WriteLogF(L"Java temp access diagnostic agent missing: %s", tempProbeAgent.c_str());
    }

    vmOptionStorage.push_back("--add-opens=jdk.zipfs/jdk.nio.zipfs=ALL-UNNAMED");
    const std::wstring selectedJavaBasePatchName =
        javaBasePatchName.empty() ? L"java-base-uwp-filesystem.jar" : javaBasePatchName;
    const std::wstring localJavaBasePatch = exeDir + L"\\" + selectedJavaBasePatchName;
    const std::wstring packagedJavaBasePatch = packageDir + L"\\" + selectedJavaBasePatchName;
    const std::wstring javaBasePatch =
        GetFileAttributesW(localJavaBasePatch.c_str()) != INVALID_FILE_ATTRIBUTES
            ? localJavaBasePatch
            : packagedJavaBasePatch;
    if (GetFileAttributesW(javaBasePatch.c_str()) != INVALID_FILE_ATTRIBUTES) {
        vmOptionStorage.push_back("--patch-module=java.base=" + w2a(fwd(javaBasePatch)));
        WriteLogF(L"Java base UWP filesystem patch enabled: %s", javaBasePatch.c_str());
    } else {
        WriteLogF(L"Java base UWP filesystem patch missing: %s", javaBasePatch.c_str());
    }
    const std::wstring selectedJavaZipfsPatchName =
        javaZipfsPatchName.empty() ? L"java-zipfs-realpath.jar" : javaZipfsPatchName;
    const std::wstring localJavaZipfsPatch = exeDir + L"\\" + selectedJavaZipfsPatchName;
    const std::wstring packagedJavaZipfsPatch = packageDir + L"\\" + selectedJavaZipfsPatchName;
    const std::wstring javaZipfsPatch =
        GetFileAttributesW(localJavaZipfsPatch.c_str()) != INVALID_FILE_ATTRIBUTES
            ? localJavaZipfsPatch
            : packagedJavaZipfsPatch;
    if (GetFileAttributesW(javaZipfsPatch.c_str()) != INVALID_FILE_ATTRIBUTES) {
        vmOptionStorage.push_back("--patch-module=jdk.zipfs=" + w2a(fwd(javaZipfsPatch)));
        WriteLogF(L"Java ZipFS realpath patch enabled: %s", javaZipfsPatch.c_str());
    } else {
        WriteLogF(L"Java ZipFS realpath patch missing: %s", javaZipfsPatch.c_str());
    }
    if (javaDesktopPatchName.empty()) return false;
    const std::wstring localJavaDesktopPatch = exeDir + L"\\" + javaDesktopPatchName;
    const std::wstring packagedJavaDesktopPatch = packageDir + L"\\" + javaDesktopPatchName;
    const std::wstring javaDesktopPatch =
        GetFileAttributesW(localJavaDesktopPatch.c_str()) != INVALID_FILE_ATTRIBUTES
            ? localJavaDesktopPatch
            : packagedJavaDesktopPatch;
    if (GetFileAttributesW(javaDesktopPatch.c_str()) != INVALID_FILE_ATTRIBUTES) {
        vmOptionStorage.push_back("--patch-module=java.desktop=" + w2a(fwd(javaDesktopPatch)));
        WriteLogF(L"Java desktop UWP AWT patch enabled: %s", javaDesktopPatch.c_str());
    } else {
        WriteLogF(L"Java desktop UWP AWT patch missing: %s", javaDesktopPatch.c_str());
        return false;
    }
    vmOptionStorage.push_back("-Djava.home=" + w2a(fwd(jreDir)));
    vmOptionStorage.push_back("-Djava.security.properties=" + w2a(fwd(jreDir + L"\\conf\\security\\xbox.properties")));
    vmOptionStorage.push_back("-Djava.security.egd=file:/dev/urandom");
    vmOptionStorage.push_back("-Djava.awt.headless=true");
    vmOptionStorage.push_back("-Dbanditvault.awt.skipDesktopProperties=true");
    vmOptionStorage.push_back("-Dswing.defaultlaf=javax.swing.plaf.metal.MetalLookAndFeel");
    vmOptionStorage.push_back("-Dfml.readTimeout=300");
    vmOptionStorage.push_back("-Dfml.loginTimeout=300");
    LoaderAddJvmOptions(loaderCtx, vmOptionStorage);
    for (const std::wstring& arg : extraJvmArgs) {
        const std::wstring expanded = expandLaunchArg(arg);
        if (IsJvmMemoryOption(expanded)) {
            WriteLogF(L"Ignoring modpack JVM memory override on Xbox: %s", expanded.c_str());
        } else if (!expanded.empty()) {
            vmOptionStorage.push_back(w2a(expanded));
        }
    }
    if (VerboseLoggingEnabled()) {
        vmOptionStorage.push_back("-Dmixin.debug.verbose=true");
    }
    vmOptionStorage.push_back("-Djava.io.tmpdir=" + w2a(fwd(jnaTmpDir)));
    vmOptionStorage.push_back("-Djna.tmpdir=" + w2a(fwd(jnaTmpDir)));
    // Allow JNA to extract its bundled jnidispatch.dll into the verified LocalState temp directory.
    vmOptionStorage.push_back("-Djna.boot.library.name=jnidispatch");
    vmOptionStorage.push_back("-Djna.boot.library.path=" + w2a(fwd(nativesDir)));
    vmOptionStorage.push_back("-Djava.library.path=" + w2a(fwd(lwjglNativeDir)));
    vmOptionStorage.push_back("-Dorg.lwjgl.librarypath=" + w2a(fwd(lwjglNativeDir)));
    if (VerboseLoggingEnabled()) {
        vmOptionStorage.push_back("-Dorg.lwjgl.util.Debug=true");
        vmOptionStorage.push_back("-Dorg.lwjgl.util.DebugLoader=true");
        vmOptionStorage.push_back("-Djna.debug_load=true");
        vmOptionStorage.push_back("-Djna.debug_load.jna=true");
    }
    vmOptionStorage.push_back("-Dorg.lwjgl.system.SharedLibraryExtractDirectory=" + w2a(fwd(lwjglTmpDir)));
    vmOptionStorage.push_back("-Dorg.lwjgl.glfw.libname=" + w2a(fwd(lwjglGlfwDll)));
    WriteLogF(L"LWJGL native directory: %s", lwjglNativeDir.c_str());
    WriteLogF(L"LWJGL GLFW library forced: %s", lwjglGlfwDll.c_str());
    std::wstring graphicsRuntime = GetEnvVarString(L"MC_GRAPHICS_RUNTIME");
    if (graphicsRuntime.empty()) {
        graphicsRuntime = L"mesa";
    }
    const std::wstring packagedOpenGl = packageDir + L"\\graphics\\" + graphicsRuntime + L"\\opengl32.dll";
    const std::wstring localOpenGl = exeDir + L"\\graphics\\" + graphicsRuntime + L"\\opengl32.dll";
    const std::wstring selectedOpenGl =
        GetFileAttributesW(packagedOpenGl.c_str()) != INVALID_FILE_ATTRIBUTES
            ? packagedOpenGl
            : localOpenGl;
    if (GetFileAttributesW(selectedOpenGl.c_str()) != INVALID_FILE_ATTRIBUTES) {
        vmOptionStorage.push_back("-Dorg.lwjgl.opengl.libname=" + w2a(fwd(selectedOpenGl)));
        WriteLogF(L"LWJGL OpenGL library forced: %s", selectedOpenGl.c_str());
    } else {
        WriteLogF(L"LWJGL OpenGL library override missing: %s", selectedOpenGl.c_str());
    }
    WriteLogF(L"Log4j configuration: %s", FileUriFromPath(logConfigPath).c_str());
    vmOptionStorage.push_back("-Djava.class.path=" + w2a(effectiveClassPath));
    if (loaderId == LoaderId::Forge) {
        vmOptionStorage.push_back("-DlegacyClassPath=" + w2a(effectiveClassPath));
        WriteLog(L"Forge legacyClassPath aligned with game classpath");
    }
    vmOptionStorage.push_back("-Duser.dir=" + w2a(fwd(gameDir)));
    // UWP has no writable user profile, so anything asking for user.home (skin
    // caches, config helpers, javafml's own scratch files) used to get an empty or
    // read-only path and fall back to retries or silent failures.
    vmOptionStorage.push_back("-Duser.home=" + w2a(fwd(gameDir)));
    vmOptionStorage.push_back("-Dlog4j.configurationFile=" + w2a(FileUriFromPath(logConfigPath)));
    vmOptionStorage.push_back("-XX:ErrorFile=" + w2a(fwd(gameDir + L"\\hs_err_pid%p.log")));

    // appended last on purpose, hotspot takes the last occurrence so this overrides the built ins
    const std::wstring jvmArgsPath = exeDir + L"\\jvm_args.txt";
    if (GetFileAttributesW(jvmArgsPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // resolved here because the template has no way to know where LocalState landed
        const std::wstring gcLogPath = fwd(launcherLogDir) + L"/gc.log";
        const std::wstring tpl =
            L"# Bandit Launcher JVM options\n"
            L"# One option per line. Lines starting with # are ignored.\n"
            L"#\n"
            L"# These are appended after the launcher's own options, so anything set here\n"
            L"# overrides the built in value. The built ins are:\n"
            L"#   -Xmx3G -Xms1G -XX:MaxDirectMemorySize=512M\n"
            L"#\n"
            L"# The heap starts at 1G and may grow to 3G. A larger starting size avoids\n"
            L"# growing while the loader registers blocks, but it also commits memory up\n"
            L"# front out of the 5120 MB app budget that mesa and the driver need.\n"
            L"#-Xms2G\n"
            L"#   -XX:+UseG1GC -XX:+PerfDisableSharedMem\n"
            L"#   -XX:MaxGCPauseMillis=50 -XX:G1NewSizePercent=20\n"
            L"#   -XX:G1ReservePercent=20 -XX:G1HeapRegionSize=32M\n"
            L"#\n"
            L"# Unrecognised options are ignored rather than failing the launch, so a typo\n"
            L"# here will not stop the game starting. Check mc_launch.log for lines reading\n"
            L"# \"jvm_args.txt applying:\" to confirm what was actually picked up.\n"
            L"\n"
            L"# The GC log and the class load log are on by default since 1.0.25.28, in\n"
            L"# LocalState\\logs\\current along with the rest of the startup traces. That\n"
            L"# directory holds, per launch:\n"
            L"#   startup_log_timeline.txt  every latest.log line with its offset\n"
            L"#   startup_profile.txt       per-thread stacks, sampled every 100 ms\n"
            L"#   jvm_gc.log                GC pauses and safepoints\n"
            L"#   jvm_classes.log           every class load and the jar it came from\n"
            L"#   startup_gap_report.txt    the joined result: each silence, with evidence\n"
            L"#\n"
            L"# Switch the sampler off (it is a stop-the-world sample, low priority, and its\n"
            L"# own cost is written into the report):\n"
            L"#-Dbanditvault.profile.seconds=0\n"
            L"# Sample less often, if the profile file is too large:\n"
            L"#-Dbanditvault.profile.intervalMs=250\n"
            L"# Switch a trace off by tag; -Xlog settings add up, so this disables just one:\n"
            L"#-Xlog:class+load=off\n"
            L"#-Xlog:gc*=off\n"
            L"\n"
            L"# Any other garbage collection log of your own.\n"
            L"#-Xlog:gc:file=" + gcLogPath + L":time,uptime\n"
            L"\n"
            L"# The 50ms pause target is now a built in, measured on box: it took the worst\n"
            L"# young collection from 154ms down to 62ms. Lower it further if stalls are still\n"
            L"# visible, at the cost of collecting more often.\n"
            L"#-XX:MaxGCPauseMillis=20\n"
            L"\n"
            L"# More aggressive alternative, derived from server side flag sets. Only worth\n"
            L"# trying if the built ins are not enough and you want to push further.\n"
            L"#-XX:G1NewSizePercent=30\n"
            L"#-XX:G1MaxNewSizePercent=40\n"
            L"#-XX:G1HeapRegionSize=8M\n"
            L"#-XX:MaxGCPauseMillis=37\n"
            L"#-XX:+ParallelRefProcEnabled\n"
            L"#-XX:+DisableExplicitGC\n"
            L"\n"
            L"# Cap concurrent marking to one thread if half second mark cycles are stealing\n"
            L"# cores from the render thread. 8 cores here, minus render, server and glthread.\n"
            L"#-XX:ConcGCThreads=1\n"
            L"\n"
            L"# Cap the background worker pools if chunk loading starves the render thread.\n"
            L"#-Dmax.bg.threads=3\n"
            L"#-XX:ActiveProcessorCount=4\n";
        if (WriteTextFile(jvmArgsPath, tpl)) {
            WriteLogF(L"jvm_args.txt seeded at %s", jvmArgsPath.c_str());
        } else {
            WriteLogF(L"jvm_args.txt could not be seeded at %s", jvmArgsPath.c_str());
        }
    }

    std::wstring jvmArgsText;
    if (ReadTextFile(jvmArgsPath, jvmArgsText)) {
        int applied = 0;
        size_t pos = 0;
        while (pos < jvmArgsText.size()) {
            size_t end = jvmArgsText.find(L'\n', pos);
            if (end == std::wstring::npos) end = jvmArgsText.size();
            const std::wstring arg = TrimWhitespace(jvmArgsText.substr(pos, end - pos));
            pos = end + 1;

            if (arg.empty() || arg[0] == L'#') continue;
            if (arg[0] != L'-') {
                WriteLogF(L"jvm_args.txt ignoring line, not an option: %s", arg.c_str());
                continue;
            }
            vmOptionStorage.push_back(w2a(arg));
            if (IsJvmMemoryOption(arg)) {
                // this file is applied last, so a stale line here silently beats the built in heap
                WriteLogF(L"jvm_args.txt OVERRIDES the built in heap setting: %s", arg.c_str());
            } else {
                WriteLogF(L"jvm_args.txt applying: %s", arg.c_str());
            }
            ++applied;
        }
        WriteLogF(L"jvm_args.txt applied %d option(s) from %s", applied, jvmArgsPath.c_str());
    } else {
        WriteLogF(L"jvm_args.txt not present at %s, using built in options only", jvmArgsPath.c_str());
    }

    std::vector<std::string> appArgs = {
        "--username", authConfig.username,
        "--version", w2a(launchVersion),
        "--gameDir", w2a(fwd(gameDir)),
        "--assetsDir", w2a(fwd(assetsDir)),
        "--assetIndex", w2a(assetIndex),
        "--uuid", authConfig.uuid,
        "--accessToken", authConfig.accessToken,
        "--versionType", "release"
    };
    for (const std::wstring& arg : extraGameArgs) {
        appArgs.push_back(w2a(expandLaunchArg(arg)));
    }
    if (loaderId == LoaderId::NeoForge && !neoForgeUniversalJar.empty()) {
        if (GetFileAttributesW(neoForgeUniversalJar.c_str()) != INVALID_FILE_ATTRIBUTES) {
            WriteLogF(L"NeoForge universal jar available for launch-handler discovery: %s", neoForgeUniversalJar.c_str());
        } else {
            WriteLogF(L"NeoForge universal jar missing for launch-handler discovery: %s", neoForgeUniversalJar.c_str());
        }
    }

    fprintf(af, "# JVM options\n");
    for (const auto& opt : vmOptionStorage) {
        fprintf(af, "%s\n", opt.c_str());
    }
    fprintf(af, "# Main class\n%s\n", w2a(effectiveMainClass).c_str());
    fprintf(af, "# App args\n");
    for (size_t i = 0; i < appArgs.size(); ++i) {
        fprintf(af, "%s\n", launchdiag::DiagnosticMinecraftAppArg(appArgs, i).c_str());
    }
    fclose(af);
    WriteLog(L"Embedded JVM options written");
    reportProgress(
        Tr(L"Starting Java runtime"),
        Tr(L"Loading the embedded JVM."),
        0.24f);

    startup::Mark(L"jvm preload");
    HMODULE jvmModule = nullptr;
    if (!PreloadJvm(exeDir, jreDir, packagedJreRelativeDir, nativesDir, &jvmModule)) {
        return false;
    }

    auto createJavaVm = reinterpret_cast<JNI_CreateJavaVM_t>(GetProcAddress(jvmModule, "JNI_CreateJavaVM"));
    if (!createJavaVm) {
        WriteLogF(L"GetProcAddress(JNI_CreateJavaVM) failed err=%u", GetLastError());
        return false;
    }

    std::vector<JavaVMOption> vmOptions(vmOptionStorage.size());
    for (size_t i = 0; i < vmOptionStorage.size(); ++i) {
        vmOptions[i].optionString = const_cast<char*>(vmOptionStorage[i].c_str());
        vmOptions[i].extraInfo = nullptr;
    }

    JavaVMInitArgs vmArgs = {};
    vmArgs.version = JNI_VERSION_1_8;
    vmArgs.nOptions = static_cast<jint>(vmOptions.size());
    vmArgs.options = vmOptions.data();
    vmArgs.ignoreUnrecognized = JNI_FALSE;

    JavaVM* vm = nullptr;
    JNIEnv* env = nullptr;
    startup::Mark(L"jvm create start");
    // Fallback anchor for the gap report if the sampler never wrote one.
    g_jvmCreateElapsedMs = startup::ElapsedMs();
    const jint createResult = createJavaVm(&vm, reinterpret_cast<void**>(&env), &vmArgs);
    startup::Mark(L"jvm created");
    WriteLogF(L"JNI_CreateJavaVM => %d", createResult);
    if (createResult != JNI_OK || !vm || !env) {
        return false;
    }
    g_embeddedJvmUsed = true;
    {
        // App.cpp reads this before the heap exists, so that one says nothing about headroom
        unsigned long long limitMb = 0;
        unsigned long long usedMb = 0;
        if (ReadAppMemoryBudget(limitMb, usedMb)) {
            WriteLogF(L"app memory after jvm create: %llu of %llu MB", usedMb, limitMb);
        }
    }
    reportProgress(
        Tr(L"Starting Java runtime"),
        Tr(L"Java is online. Preparing loader startup next."),
        0.38f);

    if (!LoaderPrepareArtifactsAfterJvm(env, loaderCtx, effectiveClassPath, neoForgeStartedWithGameClassPath)) {
        DestroyEmbeddedJvm(vm, env);
        return false;
    }
    startup::Mark(L"loader artifacts ready");
    reportProgress(
        (TrFormat(L"Loading {0}", { loaderLabel })).c_str(),
        Tr(L"Loader artifacts are ready. Minecraft main is starting next."),
        0.52f);

    jclass mainClass = env->FindClass(w2a(mainClassPath).c_str());
    if (!mainClass || CheckAndLogJavaException(env, (L"FindClass(" + effectiveMainClass + L")").c_str())) {
        DestroyEmbeddedJvm(vm, env);
        return false;
    }

    jmethodID mainMethod = env->GetStaticMethodID(mainClass, "main", "([Ljava/lang/String;)V");
    if (!mainMethod || CheckAndLogJavaException(env, L"GetStaticMethodID(main)")) {
        DestroyEmbeddedJvm(vm, env);
        return false;
    }

    jclass stringClass = env->FindClass("java/lang/String");
    if (!stringClass || CheckAndLogJavaException(env, L"FindClass(String)")) {
        DestroyEmbeddedJvm(vm, env);
        return false;
    }

    jobjectArray argv = env->NewObjectArray(static_cast<jsize>(appArgs.size()), stringClass, nullptr);
    if (!argv || CheckAndLogJavaException(env, L"NewObjectArray")) {
        DestroyEmbeddedJvm(vm, env);
        return false;
    }

    for (jsize i = 0; i < static_cast<jsize>(appArgs.size()); ++i) {
        jstring value = env->NewStringUTF(appArgs[i].c_str());
        if (!value || CheckAndLogJavaException(env, L"NewStringUTF")) {
            DestroyEmbeddedJvm(vm, env);
            return false;
        }
        env->SetObjectArrayElement(argv, i, value);
        env->DeleteLocalRef(value);
        if (CheckAndLogJavaException(env, L"SetObjectArrayElement")) {
            DestroyEmbeddedJvm(vm, env);
            return false;
        }
    }

    WriteLogF(L"Invoking %s.main via embedded JVM", effectiveMainClass.c_str());
    reportProgress(
        (TrFormat(L"Loading {0}", { loaderLabel })).c_str(),
        Tr(L"Mods and libraries are starting. The Mojang loading screen appears once graphics initialize."),
        0.64f);
    const std::wstring modsetHash = telemetry::ComputeModsetHash(userModsDir);
    WriteTextFile(CrashLaunchMarkerPath(exeDir),
        std::wstring(L"minecraftVersion=") + minecraftVersion + L"\n" +
        L"launchVersion=" + launchVersion + L"\n" +
        L"jreDir=" + jreDir + L"\n" +
        L"gameDir=" + gameDir + L"\n" +
        L"nativesDir=" + nativesDir + L"\n" +
        L"launcherBuild=" + telemetry::LauncherBuild() + L"\n" +
        L"loader=" + loader + L"\n" +
        L"loaderVersion=" + loaderVersion + L"\n" +
        L"modsetHash=" + modsetHash + L"\n" +
        L"startedAt=" + LaunchLocalTimeText() + L"\n");
    DeleteFileW(LaunchSuspendedMarkerPath(exeDir).c_str());

    telemetry::LaunchContext telemetryContext;
    telemetryContext.launcherBuild = telemetry::LauncherBuild();
    telemetryContext.mcVersion = minecraftVersion;
    telemetryContext.loader = loader;
    telemetryContext.loaderVersion = loaderVersion;
    telemetryContext.modsetHash = modsetHash;
    const unsigned long long presentedFramesAtLaunch = ShimPresentedFrames();
    telemetry::BeginLaunch(telemetryContext);
    telemetry::SendLaunch();

    std::atomic<bool> javaMainRunning{ true };
    // getAllStackTraces is a safepoint, every dump stalls the render thread
    const bool alwaysDumpThreads = !GetEnvVarString(L"BANDIT_JAVA_THREAD_DUMPS").empty();
    std::thread javaMainWatchdog([
        &javaMainRunning,
        vm,
        effectiveMainClass,
        alwaysDumpThreads,
        presentedFramesAtLaunch]() {
        // MemoryManager is a winrt static, without an apartment here every read throws
        const HRESULT roHr = RoInitialize(RO_INIT_MULTITHREADED);
        unsigned seconds = 0;
        bool firstFrameSent = false;
        int stallDumps = 0;
        long long lastStallDumpMs = -1;
        while (javaMainRunning.load()) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            ++seconds;
            // A hole of several seconds in latest.log is where a launch stalls, and the
            // only honest way to say why is to look at the threads while it happens,
            // not afterwards. Bounded on purpose: twelve dumps at most, twenty seconds
            // apart, and only while the startup itself is still running.
            {
                const long long silentMs = StartupSilentMs();
                const long long startupElapsedMs = startup::ElapsedMs();
                if (stallDumps < 12 && silentMs >= 8000 && startupElapsedMs < 480000 &&
                    (lastStallDumpMs < 0 || (startupElapsedMs - lastStallDumpMs) >= 20000)) {
                    lastStallDumpMs = startupElapsedMs;
                    ++stallDumps;
                    std::wstring last = LastTimelineLine();
                    if (last.size() > 80) last = last.substr(0, 80);
                    wchar_t reason[512];
                    swprintf(reason, 512, L"startup silent for %.1f s after: %s",
                        static_cast<double>(silentMs) / 1000.0, last.c_str());
                    DumpJavaThreadStacks(vm, reason);
                }
            }
            if (!firstFrameSent && ShimPresentedFrames() > presentedFramesAtLaunch) {
                firstFrameSent = true;
                telemetry::SendFirstFrame();
            }
            if ((seconds % 5) != 0) continue;
            if (javaMainRunning.load()) {
                unsigned long long limitMb = 0;
                unsigned long long usedMb = 0;
                if (ReadAppMemoryBudget(limitMb, usedMb)) {
                    WriteLogF(L"%s.main still running after %u seconds, app memory %llu of %llu MB",
                        effectiveMainClass.c_str(), seconds, usedMb, limitMb);
                } else {
                    WriteLogF(L"%s.main still running after %u seconds", effectiveMainClass.c_str(), seconds);
                }
                const bool dumpDue = alwaysDumpThreads
                    ? (seconds == 15 || (seconds >= 30 && (seconds % 30) == 0))
                    : (seconds == 15 || seconds == 45);
                if (dumpDue) {
                    DumpJavaThreadStacks(vm, (effectiveMainClass + L".main watchdog").c_str());
                }
            }
        }
        if (SUCCEEDED(roHr)) {
            RoUninitialize();
        }
    });

    startup::Mark(L"main invoked");
    env->CallStaticVoidMethod(mainClass, mainMethod, argv);
    javaMainRunning.store(false);
    if (javaMainWatchdog.joinable()) {
        javaMainWatchdog.join();
    }

    if (CheckAndClearReturnToLauncherSignal(env, L"CallStaticVoidMethod(main)")) {
        LogTextFileTail(javaLog, L"java_output.log");
        LogTextFileTail(stderrLogPath, L"stderr_stream.log");
        WriteLog(L"Minecraft requested return to launcher");
        telemetry::SendExit();
        telemetry::EndLaunch();
        StopLogTailers();
        WriteGapReportNow(L"return to launcher");
        DeleteFileW(CrashLaunchMarkerPath(exeDir).c_str());
        return true;
    }

    if (CheckAndLogJavaMainException(env, L"CallStaticVoidMethod(main)")) {
        LogTextFileTail(javaLog, L"java_output.log");
        LogTextFileTail(stderrLogPath, L"stderr_stream.log");
        WriteLog(L"Embedded JVM failed after startup; terminating host process to avoid JVM/native reuse");
        StopLogTailers();
        CreateCrashReportZip(exeDir, L"Java exception after Minecraft startup");
        // the local crash screen links to the zip written above
        telemetry::ReportSoftCrash(exeDir);
        telemetry::EndLaunch();
        DeleteFileW(CrashLaunchMarkerPath(exeDir).c_str());
        ExitProcess(1);
        return false;
    }

    WriteLogF(L"%s.main returned", effectiveMainClass.c_str());
    g_minecraftRunning.store(false);
    WriteLog(L"Minecraft exited normally; returning to launcher menu");
    telemetry::SendExit();
    telemetry::EndLaunch();
    StopLogTailers();
    WriteGapReportNow(L"session end");
    DeleteFileW(CrashLaunchMarkerPath(exeDir).c_str());
    return true;
}
