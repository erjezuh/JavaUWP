#pragma once

#include <string>

// Phase timing for the launch path.
//
// Every mark records the time since the launch request and the time since the
// previous mark, appends both to startup_timing.txt next to the launcher logs and
// keeps them in memory for the final summary. The file is appended mark by mark
// on purpose: when a launch hangs or dies there is still a record of how far it
// got, which is exactly the case a single write at the end would lose.
namespace startup {

// Sets the directory of startup_timing.txt. Called once the launcher log
// directory is known; before that marks go to the current directory.
void SetReportDirectory(const std::wstring& directory);

// Sets the reference time once, at launcher start, and writes the header.
void Start(const wchar_t* reason);

// Marks the beginning of a launch inside the same session: log milestones may be
// recorded again, the clock keeps counting from Start().
void BeginLaunch(const wchar_t* reason);

// Records a mark unconditionally.
void Mark(const wchar_t* phase);

// Records a mark only the first time this phase name is seen in the launch. Log
// watchers poll and would otherwise record the same milestone again and again.
bool MarkOnce(const wchar_t* phase);

// Milliseconds since the launch request, or -1 when no launch started yet.
long long ElapsedMs();

// One line per mark, "phase<TAB>ms since launch<TAB>ms since previous".
std::wstring Table();

// Writes the table to startup_timing.txt and returns it.
std::wstring WriteReport();

} // namespace startup
