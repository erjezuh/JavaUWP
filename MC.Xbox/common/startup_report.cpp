#include "startup_report.h"

#include "startup_timer.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace startup_report {
namespace {

// ---------------------------------------------------------------------------
// Small helpers. Everything in this file works on UTF-8 std::string: the traces are
// UTF-8 on disk and the only wide strings involved are the startup::Mark() labels.
// ---------------------------------------------------------------------------

std::string Format(const char* fmt, ...) {
    char buffer[2048];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    buffer[sizeof(buffer) - 1] = '\0';
    return std::string(buffer);
}

std::string Trim(const std::string& value) {
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && (value[begin] == ' ' || value[begin] == '\t' || value[begin] == '\r')) ++begin;
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r')) --end;
    return value.substr(begin, end - begin);
}

std::string ToLowerAscii(const std::string& value) {
    std::string lower = value;
    for (char& ch : lower) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return lower;
}

bool Contains(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

std::string NarrowPath(const std::filesystem::path& path) {
    try {
        return path.u8string();
    } catch (...) {
        return std::string();
    }
}

// Bounds every read: a runaway log must not turn the report into a second problem.
bool OpenReader(const std::filesystem::path& path, std::ifstream& input) {
    const std::string narrow = NarrowPath(path);
    if (narrow.empty()) return false;
    input.open(narrow.c_str(), std::ios::binary);
    return input.is_open() && input.good();
}

std::wstring Widen(const std::string& utf8) {
#ifdef _WIN32
    if (utf8.empty()) return std::wstring();
    const int size = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (size <= 0) return std::wstring();
    std::wstring wide(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), &wide[0], size);
    return wide;
#else
    return std::wstring(utf8.begin(), utf8.end());
#endif
}

// "    9021\t[Render thread/INFO] ..." -> 9021 and the text after the tab.
bool ParseTimelineLine(const std::string& line, long long& offsetMs, std::string& text) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    const size_t digits = i;
    while (i < line.size() && line[i] >= '0' && line[i] <= '9') ++i;
    if (i == digits) return false;
    offsetMs = std::strtoll(line.c_str() + digits, nullptr, 10);
    if (i < line.size() && line[i] == '\t') ++i;
    text = line.substr(i);
    return true;
}

// "[  12.345s][info][gc] ..." -> 12345 and the text after the closing bracket.
bool ParseXlogUptime(const std::string& line, long long& uptimeMs, std::string& rest) {
    if (line.size() < 4 || line[0] != '[') return false;
    const size_t end = line.find(']');
    if (end == std::string::npos) return false;
    const std::string inner = Trim(line.substr(1, end - 1));
    if (inner.size() < 2 || inner.back() != 's') return false;
    const double seconds = std::strtod(inner.c_str(), nullptr);
    if (seconds < 0.0) return false;
    uptimeMs = static_cast<long long>(seconds * 1000.0 + 0.5);
    rest = line.substr(end + 1);
    return true;
}

// ".... 62.114ms" -> 62.114
bool TrailingMilliseconds(const std::string& line, double& milliseconds) {
    const std::string trimmed = Trim(line);
    if (trimmed.size() < 3) return false;
    if (trimmed.compare(trimmed.size() - 2, 2, "ms") != 0) return false;
    size_t i = trimmed.size() - 2;
    const size_t end = i;
    while (i > 0) {
        const char ch = trimmed[i - 1];
        if ((ch >= '0' && ch <= '9') || ch == '.' || ch == '-') {
            --i;
            continue;
        }
        break;
    }
    if (i == end) return false;
    milliseconds = std::strtod(trimmed.substr(i, end - i).c_str(), nullptr);
    return true;
}

// "file:///C:/.../mods/foo.jar!/META-INF/..." -> "foo.jar"; "jrt:/java.base" stays.
std::string SourceLabel(const std::string& rawSource) {
    std::string source = Trim(rawSource);
    if (source.empty()) return std::string("(unknown)");
    if (source.compare(0, 4, "jrt:") == 0) return source;
    const size_t nested = source.find(".jar!");
    if (nested != std::string::npos) source = source.substr(0, nested + 4);
    const size_t slash = source.find_last_of("/\\");
    if (slash != std::string::npos && slash + 1 < source.size()) source = source.substr(slash + 1);
    if (source.empty()) return std::string("(unknown)");
    return source;
}

// ---------------------------------------------------------------------------
// Data model
// ---------------------------------------------------------------------------

struct Window {
    std::string label;
    long long startMs = 0;
    long long endMs = 0;
    std::string before;
    std::string after;

    long long samples = 0;
    std::map<std::string, long long> frames;      // top frame -> samples
    std::map<std::string, long long> owners;      // owner frame -> samples
    std::map<std::string, long long> threads;     // thread name -> samples
    std::map<std::string, long long> threadState; // "thread|state" -> samples

    long long classes = 0;
    std::map<std::string, long long> sources;     // jar name -> classes loaded

    long long gcPauses = 0;
    double gcMs = 0.0;
    double gcWorstMs = 0.0;
    long long safepoints = 0;
    double safepointMs = 0.0;

    long long DurationMs() const { return endMs > startMs ? endMs - startMs : 0; }
};

struct Stats {
    long long timelineLines = 0;
    long long timelineEndMs = 0;
    long long samples = 0;
    long long samplesSeen = 0;
    long long ticks = 0;
    long long samplerOverheadMs = 0;
    bool profilePresent = false;
    bool gcPresent = false;
    bool classPresent = false;
    std::string profileFooter;

    long long classes = 0;
    long long gcPauses = 0;
    double gcMs = 0.0;
    double gcWorstMs = 0.0;
    long long safepoints = 0;
    double safepointMs = 0.0;

    std::map<std::string, long long> threads;
    std::map<std::string, long long> frames;
    std::map<std::string, long long> owners;
    std::map<std::string, long long> sources;
};

struct ProfileAnchor {
    bool valid = false;
    long long uptimeAtAnchorMs = 0;
    long long wallAtAnchorMs = 0;
};

// Launcher elapsed (seconds since Play) -> unix milliseconds.
long long WallOfElapsed(const Clock& clock, long long elapsedMs) {
    return clock.wallAtAnchorMs + (elapsedMs - clock.elapsedAtWallAnchorMs);
}

long long ElapsedOfWall(const Clock& clock, long long wallMs) {
    return clock.elapsedAtWallAnchorMs + (wallMs - clock.wallAtAnchorMs);
}

// JVM uptime milliseconds -> unix milliseconds. The sampler anchor is exact; the
// fallback is the launcher mark taken just before JNI_CreateJavaVM, which is only
// off by the time the VM itself takes to boot.
long long WallOfUptime(const Clock& clock, const ProfileAnchor& anchor, long long uptimeMs) {
    if (anchor.valid) return anchor.wallAtAnchorMs + (uptimeMs - anchor.uptimeAtAnchorMs);
    return WallOfElapsed(clock, clock.jvmCreateElapsedMs + uptimeMs);
}

// ---------------------------------------------------------------------------
// Loaders
// ---------------------------------------------------------------------------

bool LoadProfileAnchor(const std::filesystem::path& directory, ProfileAnchor& anchor, Stats& stats) {
    std::ifstream input;
    if (!OpenReader(directory / "startup_profile.txt", input)) return false;

    stats.profilePresent = true;
    std::string line;
    long long lineCount = 0;
    while (std::getline(input, line) && lineCount < 4000000) {
        ++lineCount;
        if (line.compare(0, 3, "#v1") == 0) {
            size_t pos = 0;
            while (pos < line.size()) {
                const size_t space = line.find(' ', pos);
                const std::string token = line.substr(pos, space == std::string::npos ? std::string::npos : space - pos);
                const size_t equals = token.find('=');
                if (equals != std::string::npos) {
                    const std::string key = token.substr(0, equals);
                    const std::string value = token.substr(equals + 1);
                    if (key == "anchorUptimeMs") anchor.uptimeAtAnchorMs = std::strtoll(value.c_str(), nullptr, 10);
                    if (key == "anchorWallMs") anchor.wallAtAnchorMs = std::strtoll(value.c_str(), nullptr, 10);
                }
                if (space == std::string::npos) break;
                pos = space + 1;
            }
            anchor.valid = anchor.wallAtAnchorMs > 0;
            continue;
        }
        if (line.compare(0, 4, "#end") == 0) {
            stats.profileFooter = Trim(line.substr(4));
            const size_t ticksPos = line.find("ticks=");
            const size_t samplesPos = line.find("samples=");
            const size_t overheadPos = line.find("overheadMs=");
            if (ticksPos != std::string::npos) stats.ticks = std::strtoll(line.c_str() + ticksPos + 6, nullptr, 10);
            if (samplesPos != std::string::npos) stats.samples = std::strtoll(line.c_str() + samplesPos + 8, nullptr, 10);
            if (overheadPos != std::string::npos) stats.samplerOverheadMs = std::strtoll(line.c_str() + overheadPos + 11, nullptr, 10);
        }
    }
    return anchor.valid;
}

void LoadStackTable(const std::filesystem::path& directory, std::map<int, std::string>& stacks) {
    std::ifstream input;
    if (!OpenReader(directory / "startup_profile.txt", input)) return;

    std::string line;
    long long lineCount = 0;
    while (std::getline(input, line) && lineCount < 4000000) {
        ++lineCount;
        if (line.size() < 4 || line[0] != 'T' || line[1] != ' ') continue;
        const size_t space = line.find(' ', 2);
        if (space == std::string::npos) continue;
        const int id = static_cast<int>(std::strtol(line.c_str() + 2, nullptr, 10));
        stacks[id] = line.substr(space + 1);
    }
}

// Splits "top frame | owner frame" without allocating a second copy of the frame text.
void SplitStackText(const std::string& text, std::string& top, std::string& owner) {
    const size_t bar = text.find(" | ");
    if (bar == std::string::npos) {
        top = text;
        owner = text;
        return;
    }
    top = text.substr(0, bar);
    owner = text.substr(bar + 3);
}

void LoadSamples(
    const std::filesystem::path& directory,
    const Clock& clock,
    std::vector<Window>& windows,
    const std::map<int, std::string>& stacks,
    Stats& stats) {
    std::ifstream input;
    if (!OpenReader(directory / "startup_profile.txt", input)) return;

    std::string line;
    long long lineCount = 0;
    while (std::getline(input, line) && lineCount < 4000000) {
        ++lineCount;
        if (line.size() < 8 || line[0] != 'S' || line[1] != ' ') continue;
        const size_t afterWall = line.find(' ', 2);
        if (afterWall == std::string::npos) continue;
        const size_t afterState = line.find(' ', afterWall + 1);
        if (afterState == std::string::npos) continue;
        const size_t afterStack = line.find(' ', afterState + 1);
        if (afterStack == std::string::npos) continue;

        const long long wallMs = std::strtoll(line.c_str() + 2, nullptr, 10);
        if (wallMs <= 0) continue;
        const char state = line[afterWall + 1];
        const int stackId = static_cast<int>(std::strtol(line.c_str() + afterState + 1, nullptr, 10));
        const std::string thread = line.substr(afterStack + 1);

        const auto stackIt = stacks.find(stackId);
        if (stackIt == stacks.end()) continue;
        std::string top;
        std::string owner;
        SplitStackText(stackIt->second, top, owner);

        stats.samplesSeen++;
        stats.threads[thread]++;
        stats.frames[top]++;
        stats.owners[owner]++;

        const long long elapsedMs = ElapsedOfWall(clock, wallMs);
        for (Window& window : windows) {
            if (elapsedMs < window.startMs || elapsedMs > window.endMs) continue;
            window.samples++;
            window.frames[top]++;
            window.owners[owner]++;
            window.threads[thread]++;
            window.threadState[thread + "|" + state]++;
        }
    }
}

void LoadClasses(
    const std::filesystem::path& directory,
    const Clock& clock,
    const ProfileAnchor& anchor,
    std::vector<Window>& windows,
    Stats& stats) {
    std::ifstream input;
    if (!OpenReader(directory / "jvm_classes.log", input)) return;
    stats.classPresent = true;

    std::string line;
    long long lineCount = 0;
    while (std::getline(input, line) && lineCount < 2000000) {
        ++lineCount;
        long long uptimeMs = 0;
        std::string rest;
        if (!ParseXlogUptime(line, uptimeMs, rest)) continue;
        const size_t marker = rest.find("[class,load]");
        if (marker == std::string::npos) continue;
        const std::string body = Trim(rest.substr(marker + 12));
        const size_t sourceAt = body.find(" source: ");
        const std::string source = sourceAt == std::string::npos ? std::string() : body.substr(sourceAt + 9);
        const std::string label = SourceLabel(source);

        stats.classes++;
        stats.sources[label]++;

        const long long elapsedMs = ElapsedOfWall(clock, WallOfUptime(clock, anchor, uptimeMs));
        for (Window& window : windows) {
            if (elapsedMs < window.startMs || elapsedMs > window.endMs) continue;
            window.classes++;
            window.sources[label]++;
        }
    }
}

void LoadGc(
    const std::filesystem::path& directory,
    const Clock& clock,
    const ProfileAnchor& anchor,
    std::vector<Window>& windows,
    Stats& stats) {
    std::ifstream input;
    if (!OpenReader(directory / "jvm_gc.log", input)) return;
    stats.gcPresent = true;

    std::string line;
    long long lineCount = 0;
    while (std::getline(input, line) && lineCount < 2000000) {
        ++lineCount;
        long long uptimeMs = 0;
        std::string rest;
        if (!ParseXlogUptime(line, uptimeMs, rest)) continue;

        const long long elapsedMs = ElapsedOfWall(clock, WallOfUptime(clock, anchor, uptimeMs));

        // Only the per-collection summary carries a duration and the before/after
        // heap sizes; the [gc,start] and [gc,phases] lines describe the same
        // collection and would count it several times.
        if (Contains(rest, "Pause ") && Contains(rest, "->")) {
            double pauseMs = 0.0;
            if (TrailingMilliseconds(rest, pauseMs)) {
                stats.gcPauses++;
                stats.gcMs += pauseMs;
                if (pauseMs > stats.gcWorstMs) stats.gcWorstMs = pauseMs;
                for (Window& window : windows) {
                    if (elapsedMs < window.startMs || elapsedMs > window.endMs) continue;
                    window.gcPauses++;
                    window.gcMs += pauseMs;
                    if (pauseMs > window.gcWorstMs) window.gcWorstMs = pauseMs;
                }
            }
            continue;
        }

        if (Contains(rest, "[safepoint]")) {
            const size_t totalAt = rest.find("Total:");
            if (totalAt == std::string::npos) continue;
            const double nanoseconds = std::strtod(rest.c_str() + totalAt + 6, nullptr);
            const double milliseconds = nanoseconds / 1000000.0;
            stats.safepoints++;
            stats.safepointMs += milliseconds;
            for (Window& window : windows) {
                if (elapsedMs < window.startMs || elapsedMs > window.endMs) continue;
                window.safepoints++;
                window.safepointMs += milliseconds;
            }
        }
    }
}

bool LoadTimeline(
    const std::filesystem::path& directory,
    std::vector<Window>& windows,
    Stats& stats) {
    std::ifstream input;
    if (!OpenReader(directory / "startup_log_timeline.txt", input)) return false;

    long long previousOffset = -1;
    std::string previousText;
    long long modListReady = -1;
    long long dataFreeze = -1;

    std::string line;
    while (std::getline(input, line) && stats.timelineLines < 400000) {
        ++stats.timelineLines;
        long long offsetMs = 0;
        std::string text;
        if (!ParseTimelineLine(line, offsetMs, text)) continue;

        const std::string lower = ToLowerAscii(text);
        if (modListReady < 0 && Contains(lower, "loading ") && Contains(lower, " mods")) modListReady = offsetMs;
        if (dataFreeze < 0 && Contains(lower, "freezing data")) dataFreeze = offsetMs;

        if (previousOffset >= 0) {
            const long long duration = offsetMs - previousOffset;
            if (duration >= 1000) {
                Window window;
                window.startMs = previousOffset;
                window.endMs = offsetMs;
                window.before = previousText;
                window.after = text;
                windows.push_back(window);
            }
        }
        previousOffset = offsetMs;
        previousText = text;
    }

    stats.timelineEndMs = previousOffset > 0 ? previousOffset : 0;
    if (windows.empty() && stats.timelineLines == 0) return false;

    std::sort(windows.begin(), windows.end(), [](const Window& left, const Window& right) {
        return left.DurationMs() > right.DurationMs();
    });
    if (windows.size() > 16) windows.resize(16);
    for (size_t i = 0; i < windows.size(); ++i) {
        windows[i].label = Format("window %d", static_cast<int>(i + 1));
    }

    // The mod construction block is the question that started all of this, so it
    // gets its own named window on top of the generic silences.
    if (modListReady >= 0 && dataFreeze > modListReady) {
        Window construction;
        construction.startMs = modListReady;
        construction.endMs = dataFreeze;
        construction.before = "(mod list ready)";
        construction.after = "(data freeze)";
        construction.label = "mod construction";
        windows.push_back(construction);
    } else if (modListReady >= 0 && stats.timelineEndMs > modListReady) {
        Window construction;
        construction.startMs = modListReady;
        construction.endMs = stats.timelineEndMs;
        construction.before = "(mod list ready)";
        construction.after = "(end of captured log)";
        construction.label = "mod construction";
        windows.push_back(construction);
    }
    return true;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

std::string Shorten(const std::string& text, size_t limit) {
    if (text.size() <= limit) return text;
    return text.substr(0, limit) + "...";
}

std::string Percent(long long part, long long total) {
    if (total <= 0) return std::string("0%");
    const double value = 100.0 * static_cast<double>(part) / static_cast<double>(total);
    return Format("%.1f%%", value);
}

// Top N entries of a counter map, highest first.
std::vector<std::pair<std::string, long long>> TopEntries(const std::map<std::string, long long>& counts, size_t limit) {
    std::vector<std::pair<std::string, long long>> entries(counts.begin(), counts.end());
    std::sort(entries.begin(), entries.end(),
        [](const std::pair<std::string, long long>& left, const std::pair<std::string, long long>& right) {
            if (left.second != right.second) return left.second > right.second;
            return left.first < right.first;
        });
    if (entries.size() > limit) entries.resize(limit);
    return entries;
}

// The dominant thread of a window and the state it was sampled in most often.
void DominantThread(const Window& window, std::string& thread, char& state, long long& count) {
    thread.clear();
    state = '?';
    count = 0;
    const auto top = TopEntries(window.threads, 1);
    if (top.empty()) return;
    thread = top.front().first;
    count = top.front().second;

    const std::string prefix = thread + "|";
    long long best = 0;
    for (const auto& entry : window.threadState) {
        if (entry.first.compare(0, prefix.size(), prefix) != 0) continue;
        if (entry.second <= best) continue;
        best = entry.second;
        state = entry.first[prefix.size()];
    }
}

const char* StateName(char state) {
    switch (state) {
        case 'R': return "RUNNABLE";
        case 'W': return "WAITING";
        case 'T': return "TIMED_WAITING";
        case 'B': return "BLOCKED";
        case 'N': return "NEW";
        case 'X': return "TERMINATED";
        default: return "?";
    }
}

// One line that says what the evidence points at. It is built from the numbers that
// are printed right above it, never from the name of a mod: the report is allowed to
// say "class loading", it is not allowed to say "this mod".
std::string Verdict(const Window& window) {
    const long long duration = window.DurationMs();
    if (duration <= 0) return std::string("empty window");

    std::string thread;
    char state = '?';
    long long threadSamples = 0;
    DominantThread(window, thread, state, threadSamples);

    std::string topFrame;
    long long topSamples = 0;
    if (!window.frames.empty()) {
        const auto top = TopEntries(window.frames, 1).front();
        topFrame = top.first;
        topSamples = top.second;
    }

    std::vector<std::string> tags;
    const double gcShare = 100.0 * window.gcMs / static_cast<double>(duration);
    if (gcShare >= 20.0) tags.push_back(Format("GC %.0f%% of the window", gcShare));

    const double classesPerSecond = window.classes * 1000.0 / static_cast<double>(duration);
    if (classesPerSecond >= 200.0) tags.push_back(Format("class loading %.0f/s", classesPerSecond));

    if (Contains(topFrame, "spongepowered") || Contains(topFrame, ".asm.") || Contains(topFrame, "Mixin")) {
        tags.push_back("mixin/class transform");
    }
    if (Contains(topFrame, "(Native Method)")) tags.push_back("native code");
    // WAITING on its own is weak evidence: a parked worker pool is healthy. Only call
    // it a wait when the frame actually is one, or when the thread is blocked on a
    // monitor, which cannot be anything else.
    const bool waitingFrame = Contains(topFrame, "park") || Contains(topFrame, "wait") ||
        Contains(topFrame, "await") || Contains(topFrame, "Condition") || Contains(topFrame, "sleep") ||
        Contains(topFrame, "Read") || Contains(topFrame, "readBytes");
    if (state == 'B' || ((state == 'W' || state == 'T') && waitingFrame)) {
        tags.push_back(Format("threads waiting (%s)", StateName(state)));
    }

    if (window.samples == 0) {
        tags.push_back("no samples: the sampler was not running, or the work never entered Java");
    }

    std::string line;
    if (!tags.empty()) {
        for (size_t i = 0; i < tags.size() && i < 4; ++i) {
            if (!line.empty()) line += " + ";
            line += tags[i];
        }
        line += "; ";
    }
    if (thread.empty()) {
        line += "no thread evidence in the window";
        return line;
    }
    line += Format("dominant \"%s\" (%s, %s of the samples)", thread.c_str(), StateName(state),
        Percent(threadSamples, window.samples).c_str());
    if (!topFrame.empty()) {
        line += Format(" at %s (%s)", Shorten(topFrame, 120).c_str(),
            Percent(topSamples, window.samples).c_str());
    }
    return line;
}

std::string CopyPhaseTable(const std::filesystem::path& directory) {
    std::ifstream input;
    if (!OpenReader(directory / "startup_timing.txt", input)) return std::string();
    std::string line;
    std::string block;
    std::string current;
    long long lineCount = 0;
    while (std::getline(input, line) && lineCount < 20000) {
        ++lineCount;
        if (line.compare(0, 13, "==== session ") == 0) {
            current.clear();
            continue;
        }
        if (Contains(line, "---- launch:")) {
            current.clear();
            continue;
        }
        if (!current.empty()) current += "\n";
        current += Shorten(Trim(line), 150);
    }
    if (lineCount > 0 && !current.empty()) block = current;
    return block;
}

} // namespace

int WriteGapReport(const std::wstring& directory, const Clock& clock) {
    if (directory.empty()) return -1;
    const std::filesystem::path dir(directory);

    std::vector<Window> windows;
    Stats stats;
    if (!LoadTimeline(dir, windows, stats)) {
        startup::Mark(L"gap report: no timeline to analyse");
        return -1;
    }

    ProfileAnchor anchor;
    LoadProfileAnchor(dir, anchor, stats);
    std::map<int, std::string> stacks;
    LoadStackTable(dir, stacks);
    LoadSamples(dir, clock, windows, stacks, stats);
    // A session that ended in a hard exit has no footer: fall back to what was read.
    if (stats.samplesSeen > stats.samples) stats.samples = stats.samplesSeen;
    LoadClasses(dir, clock, anchor, windows, stats);
    LoadGc(dir, clock, anchor, windows, stats);

    std::string report;
    report += "# Bandit Launcher startup gap report\n";
    report += "# offsets are milliseconds since the Play press, the same clock as\n";
    report += "# startup_timing.txt and startup_log_timeline.txt\n";
    report += Format("# inputs: timeline=%lld lines, profile=%s (%lld ticks, %lld samples, %lld ms of sampling),\n"
                     "#         gc=%s (%lld pauses), classes=%s (%lld loads)\n",
        stats.timelineLines,
        stats.profilePresent ? "present" : "missing", stats.ticks, stats.samples, stats.samplerOverheadMs,
        stats.gcPresent ? "present" : "missing", stats.gcPauses,
        stats.classPresent ? "present" : "missing", stats.classes);
    if (!anchor.valid && (stats.gcPresent || stats.classPresent)) {
        report += "# WARNING the sampler anchor is missing, so the JVM timestamps were mapped with\n"
                  "#         the launcher's pre-create mark and can be off by a few hundred ms\n";
    }
    if (stats.timelineEndMs > 0) {
        report += Format("# captured up to %lld ms (%.1f s)\n", stats.timelineEndMs,
            static_cast<double>(stats.timelineEndMs) / 1000.0);
    }
    report += "\n";

    const std::string phases = CopyPhaseTable(dir);
    if (!phases.empty()) {
        report += "== phases ==\n";
        report += phases;
        report += "\n\n";
    }

    int analysed = 0;
    std::string summaryMarks;
    for (const Window& window : windows) {
        if (window.DurationMs() < 1000) continue;
        ++analysed;
        report += Format("== %s: %.1f s (offset %lld -> %lld) ==\n",
            window.label.c_str(), static_cast<double>(window.DurationMs()) / 1000.0,
            window.startMs, window.endMs);
        report += Format("before: %s\n", Shorten(window.before, 160).c_str());
        report += Format("after : %s\n", Shorten(window.after, 160).c_str());

        if (window.samples > 0) {
            const auto threads = TopEntries(window.threads, 6);
            report += "threads: ";
            for (size_t i = 0; i < threads.size(); ++i) {
                if (i) report += " | ";
                report += Format("%s %s", threads[i].first.c_str(), Percent(threads[i].second, window.samples).c_str());
            }
            report += "\n";
            const auto frames = TopEntries(window.frames, 6);
            for (size_t i = 0; i < frames.size(); ++i) {
                report += Format("  %6s %s\n", Percent(frames[i].second, window.samples).c_str(),
                    Shorten(frames[i].first, 140).c_str());
            }
            const auto owners = TopEntries(window.owners, 4);
            if (!owners.empty()) {
                report += "  owners: ";
                for (size_t i = 0; i < owners.size(); ++i) {
                    if (i) report += " | ";
                    report += Format("%s %s", Percent(owners[i].second, window.samples).c_str(),
                        Shorten(owners[i].first, 70).c_str());
                }
                report += "\n";
            }
        } else {
            report += "threads: no samples in this window\n";
        }

        report += Format("classes: %lld loaded in the window", window.classes);
        if (window.classes > 0) {
            const auto sources = TopEntries(window.sources, 5);
            report += " from ";
            for (size_t i = 0; i < sources.size(); ++i) {
                if (i) report += ", ";
                report += Format("%s %lld", sources[i].first.c_str(), sources[i].second);
            }
        }
        report += "\n";
        report += Format("gc: %lld pauses, %.0f ms total, worst %.1f ms (%.1f%% of the window); safepoints %lld, %.0f ms stop-the-world\n",
            window.gcPauses, window.gcMs, window.gcWorstMs,
            100.0 * window.gcMs / static_cast<double>(window.DurationMs()), window.safepoints, window.safepointMs);

        const std::string verdict = Verdict(window);
        report += Format("verdict: %s\n\n", verdict.c_str());

        if (summaryMarks.size() < 900) {
            summaryMarks += Format("gap %.1f s %s: %s", static_cast<double>(window.DurationMs()) / 1000.0,
                window.label.c_str(), Shorten(verdict, 60).c_str());
            summaryMarks += "\n";
        }
    }

    report += "== overall ==\n";
    if (stats.samples > 0) {
        const double samplingMs = static_cast<double>(stats.samplerOverheadMs);
        const double captured = stats.timelineEndMs > 0 ? static_cast<double>(stats.timelineEndMs) : 1.0;
        report += Format("sampled %lld ticks, %lld samples, %.0f ms inside the sampler (%.2f%% of the captured %lld ms)\n",
            stats.ticks, stats.samples, samplingMs, 100.0 * samplingMs / captured, stats.timelineEndMs);
        report += "top threads: ";
        const auto threads = TopEntries(stats.threads, 8);
        for (size_t i = 0; i < threads.size(); ++i) {
            if (i) report += " | ";
            report += Format("%s %s", threads[i].first.c_str(), Percent(threads[i].second, stats.samples).c_str());
        }
        report += "\n";
        const auto frames = TopEntries(stats.frames, 15);
        report += "top frames (share of all samples):\n";
        for (size_t i = 0; i < frames.size(); ++i) {
            report += Format("  %6s %s\n", Percent(frames[i].second, stats.samples).c_str(),
                Shorten(frames[i].first, 150).c_str());
        }
        const auto owners = TopEntries(stats.owners, 10);
        if (!owners.empty()) {
            report += "top non-JDK owners:\n";
            for (size_t i = 0; i < owners.size(); ++i) {
                report += Format("  %6s %s\n", Percent(owners[i].second, stats.samples).c_str(),
                    Shorten(owners[i].first, 150).c_str());
            }
        }
    } else {
        report += "no samples: startup_profile.txt is missing or empty, so the windows above\n"
                  "can only be described by the log lines around them. Check mc_launch.log for\n"
                  "PROFILER_START / PROFILER_FAILED and for the jvm_args.txt lines.\n";
    }
    if (stats.gcPresent) {
        report += Format("gc (whole launch): %lld pauses, %.0f ms total, worst %.1f ms; safepoints %lld, %.0f ms stop-the-world\n",
            stats.gcPauses, stats.gcMs, stats.gcWorstMs, stats.safepoints, stats.safepointMs);
    }
    if (stats.classPresent) {
        report += Format("classes (whole launch): %lld loaded\n", stats.classes);
        const auto sources = TopEntries(stats.sources, 10);
        for (size_t i = 0; i < sources.size(); ++i) {
            report += Format("  %8lld %s\n", sources[i].second, sources[i].first.c_str());
        }
    }

    std::ofstream output;
    const std::string outputPath = NarrowPath(dir / "startup_gap_report.txt");
    if (!outputPath.empty()) output.open(outputPath.c_str(), std::ios::binary | std::ios::trunc);
    if (output.is_open()) {
        output.write(report.data(), static_cast<std::streamsize>(report.size()));
        output.close();
        startup::Mark(Widen(Format("gap report written: %d windows", analysed)).c_str());
        size_t start = 0;
        int marks = 0;
        while (start < summaryMarks.size() && marks < 6) {
            const size_t end = summaryMarks.find('\n', start);
            const std::string line = summaryMarks.substr(start, end == std::string::npos ? std::string::npos : end - start);
            startup::Mark(Widen(line).c_str());
            ++marks;
            if (end == std::string::npos) break;
            start = end + 1;
        }
    } else {
        startup::Mark(L"gap report could not be written");
    }
    return analysed;
}

} // namespace startup_report
