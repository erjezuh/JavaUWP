#pragma once

#include <string>

// Turns the raw startup traces into one readable report.
//
// 1.0.25.27 could already say *when* the launch went quiet: startup_timing.txt had
// the phases and startup_log_timeline.txt had every game log line with its offset,
// so the largest silences could be ranked. What was missing is the other half, the
// reason: during a silence the game prints nothing, and the launcher had no way to
// say whether the JVM was loading classes, collecting garbage, waiting on a lock or
// sitting inside the D3D12 driver.
//
// This module joins the four traces the launcher now produces and writes
// startup_gap_report.txt:
//
//   startup_log_timeline.txt  silences, in launcher milliseconds      (1.0.25.27)
//   startup_profile.txt       per-thread stacks, sampled by the agent  (new)
//   jvm_gc.log                GC pauses and safepoints                 (new)
//   jvm_classes.log           every class load and its source jar      (new)
//
// Everything is streamed and only the aggregated counters are kept, because this
// runs inside the launcher process, which shares a 5120 MB budget with the game that
// is sitting at 4.2 GB by the time the main menu appears.
namespace startup_report {

// Clocks the launcher already has, in the units it already uses.
struct Clock {
    // startup::ElapsedMs() and the wall clock (unix milliseconds) read back to back,
    // so any offset in startup_log_timeline.txt becomes an absolute instant.
    long long elapsedAtWallAnchorMs = 0;
    long long wallAtAnchorMs = 0;
    // startup::ElapsedMs() immediately before JNI_CreateJavaVM. Only used as a
    // fallback clock for the JVM logs when the sampler anchor is missing; it is off
    // by the few hundred milliseconds the VM takes to start, which does not matter
    // for silences measured in seconds.
    long long jvmCreateElapsedMs = 0;
};

// Reads the traces written into `directory` and writes startup_gap_report.txt in the
// same directory. Returns the number of windows analysed, or -1 when the launcher
// timeline is missing. Never throws and never fails the launch.
int WriteGapReport(const std::wstring& directory, const Clock& clock);

} // namespace startup_report
