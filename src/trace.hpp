#pragma once

#include <string>
#include <vector>

namespace radmake {

struct TraceResult {
    int exitCode = -1;
    std::vector<std::string> reads;        // absolute or normalized paths opened/read under project root
    std::vector<std::string> writes;       // paths written under project root
    std::vector<std::string> outsideReads; // reads under allowed outside roots (tracked separately)
    std::string stdoutText;
    std::string stderrText;
    bool traced = false;      // true when OS-level file tracing was active
    std::string traceError;   // non-empty if tracing could not be enabled
};

// Run a shell command, optionally tracing filesystem accesses.
// workDir: working directory.
// On Windows, injects radmake_trace.dll into the command process to record real
// file opens (IAT hook for CreateFile*/CreateProcess*/LoadLibrary*). No admin
// rights are required. On POSIX, uses strace when available.
// With tracing disabled/unavailable, falls back to plain execution (traced=false).
TraceResult runTracedCommand(const std::string& command,
                             const std::string& workDir,
                             bool enableTrace,
                             const std::vector<std::string>& outsideRoots = {});

} // namespace radmake
