#include "trace.hpp"
#include "hash.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace radmake {

static std::string makeTempName(const std::string& suffix) {
    std::error_code ec;
    auto tmp = fs::temp_directory_path(ec);
    std::string base = ec ? "." : tmp.string();
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<int> dist(0, 0xffff);
    for (int i = 0; i < 32; ++i) {
        std::ostringstream ss;
        ss << "radmake-" << std::hex << dist(gen) << dist(gen) << suffix;
        auto p = fs::path(base) / ss.str();
        if (!fs::exists(p, ec)) return p.string();
    }
    return (fs::path(base) / ("radmake-trace" + suffix)).string();
}

static std::string readAllFile(const std::string& path) {
    std::string s;
    readFileToString(path, s);
    return s;
}

#ifdef _WIN32
static std::mutex g_traceEnvMutex;

static std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::wstring exeDir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L".";
    fs::path p(buf);
    return p.parent_path().wstring();
}

static std::wstring findTraceDll() {
    // Look next to radmake.exe, then in common build locations.
    std::vector<fs::path> candidates;
    fs::path dir = fs::path(exeDir());
    candidates.push_back(dir / L"radmake_trace.dll");
    candidates.push_back(dir / L"radmake_trace64.dll");
    candidates.push_back(dir / L"radmake_trace32.dll");
    // When running from build/vs/x64/Debug, also check sibling build dirs.
    candidates.push_back(dir.parent_path().parent_path() / L"radmake_trace.dll");

    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(c, ec)) return c.wstring();
    }
    return L"";
}

static bool injectDll(HANDLE process, const std::wstring& dllPath, std::string& err) {
    size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) {
        err = "VirtualAllocEx failed (" + std::to_string(GetLastError()) + ")";
        return false;
    }
    if (!WriteProcessMemory(process, remote, dllPath.c_str(), bytes, nullptr)) {
        err = "WriteProcessMemory failed (" + std::to_string(GetLastError()) + ")";
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    auto loadLib = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(k32, "LoadLibraryW"));
    if (!loadLib) {
        err = "GetProcAddress(LoadLibraryW) failed";
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    HANDLE th = CreateRemoteThread(process, nullptr, 0, loadLib, remote, 0, nullptr);
    if (!th) {
        err = "CreateRemoteThread failed (" + std::to_string(GetLastError()) + ")";
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return false;
    }

    WaitForSingleObject(th, 10000);
    DWORD exitCode = 0;
    GetExitCodeThread(th, &exitCode);
    CloseHandle(th);
    // Leave remote allocation (small, one-time). Freeing before LoadLibrary finishes is unsafe.

    if (exitCode == 0) {
        err = "LoadLibraryW returned NULL in target process (DLL path/arch mismatch?)";
        return false;
    }
    return true;
}

static std::string cleanLoggedPath(const std::string& p) {
    std::string s = p;
    // Strip Win32 extended-length/device prefixes that break prefix matching.
    if (s.rfind("\\\\?\\UNC\\", 0) == 0) {
        s = "\\\\" + s.substr(8);
    } else if (s.rfind("\\\\?\\", 0) == 0) {
        s = s.substr(4);
    } else if (s.rfind("\\??\\", 0) == 0) {
        s = s.substr(4);
    }
    // Some APIs report forward-slash variants.
    if (s.rfind("//?/UNC/", 0) == 0) {
        s = "//" + s.substr(8);
    } else if (s.rfind("//?/", 0) == 0) {
        s = s.substr(4);
    }
    return s;
}

static bool underAnyRoot(const std::string& norm, const std::vector<std::string>& roots) {
    for (const auto& r : roots) {
        if (r.empty()) continue;
        if (r.back() == '/') {
            if (norm.rfind(r, 0) == 0) return true;
        } else if (norm == r || norm.rfind(r + "/", 0) == 0) {
            return true;
        }
    }
    return false;
}

static void parseTraceLog(const std::string& logPath,
                          const std::string& projectRoot,
                          const std::vector<std::string>& outsideRoots,
                          std::vector<std::string>& reads,
                          std::vector<std::string>& writes,
                          std::vector<std::string>& outsideReads) {
    std::ifstream f(logPath);
    if (!f) return;

    std::string root = normalizePath(projectRoot);
    if (!root.empty() && root.back() != '/') root.push_back('/');

    std::set<std::string> readSet;
    std::set<std::string> writeSet;
    std::set<std::string> outsideReadSet;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() < 3 || line[1] != '\t') continue;
        char kind = line[0];
        std::string path = cleanLoggedPath(line.substr(2));
        if (path.empty()) continue;

        fs::path fp(path);
        if (fp.is_relative()) fp = fs::path(projectRoot) / fp;

        std::string norm = normalizePath(fp.string());
        if (norm.empty()) continue;
        bool inProject = root.empty() || norm.rfind(root, 0) == 0 ||
                         norm == root.substr(0, root.size() - 1);
        if (!inProject && !underAnyRoot(norm, outsideRoots)) continue;

        std::error_code ec;
        // Keep only real files (skip dirs / pipes that were normalized oddly).
        if (!fs::is_regular_file(fp, ec)) {
            // A write may have created then deleted; still record as write if it was under root.
            if (kind != 'W' || !inProject) continue;
        }

        if (kind == 'W') { if (inProject) writeSet.insert(norm); }
        else if (inProject) readSet.insert(norm);
        else outsideReadSet.insert(norm);
    }

    reads.assign(readSet.begin(), readSet.end());
    writes.assign(writeSet.begin(), writeSet.end());
    outsideReads.assign(outsideReadSet.begin(), outsideReadSet.end());
}

static std::string traceLogStats(const std::string& logPath, const std::string& projectRoot) {
    std::ifstream f(logPath);
    if (!f) return "trace log missing";
    size_t lines = 0;
    size_t rw = 0;
    std::string line;
    std::string samples;
    size_t sampleCount = 0;
    while (std::getline(f, line)) {
        lines++;
        if (line.size() >= 3 && line[1] == '\t' && (line[0] == 'R' || line[0] == 'W')) {
            rw++;
            if (sampleCount < 5) {
                std::string p = cleanLoggedPath(line.substr(2));
                fs::path fp(p);
                if (fp.is_relative()) fp = fs::path(projectRoot) / fp;
                if (!samples.empty()) samples += " | ";
                samples += normalizePath(fp.string());
                sampleCount++;
            }
        }
    }
    std::string s = "trace log lines=" + std::to_string(lines) + " rw=" + std::to_string(rw);
    if (!samples.empty()) s += "; samples=" + samples;
    return s;
}

static TraceResult runPlain(const std::string& command, const std::string& workDir);

static TraceResult runWithInjectedDll(const std::string& command, const std::string& workDir,
                                      const std::vector<std::string>& outsideRoots) {
    auto fallback = [&](const std::string& err) {
        TraceResult r = runPlain(command, workDir);
        r.traceError = err;
        return r;
    };

    std::wstring dllPath = findTraceDll();
    if (dllPath.empty()) {
        return fallback("radmake_trace.dll not found next to radmake.exe; "
                        "build the radmake_trace target or use --no-trace");
    }

    std::string logPath = makeTempName(".trace.log");
    std::string outPath = makeTempName(".out.txt");
    std::string errPath = makeTempName(".err.txt");

    // Make sure the log file exists (DLL opens with append).
    {
        std::ofstream f(logPath, std::ios::binary | std::ios::app);
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hOut = CreateFileW(utf8ToWide(outPath).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE hErr = CreateFileW(utf8ToWide(errPath).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hOut == INVALID_HANDLE_VALUE || hErr == INVALID_HANDLE_VALUE) {
        if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);
        if (hErr != INVALID_HANDLE_VALUE) CloseHandle(hErr);
        return fallback("failed to create output capture files");
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = hOut;
    si.hStdError = hErr;

    PROCESS_INFORMATION pi{};
    // Direct exec by default (no implicit shell). Commands that need shell
    // features should invoke a shell explicitly (e.g. cmd /C ..., sh -c ...).
    std::wstring cmdLine = utf8ToWide(command);
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');

    std::wstring work = utf8ToWide(workDir);
    BOOL ok = FALSE;
    {
        // Serialize env mutation + CreateProcess so parallel tasks don't inherit
        // each other's RADMAKE_TRACE_LOG value.
        std::lock_guard<std::mutex> envLock(g_traceEnvMutex);
        std::wstring prevLog;
        {
            wchar_t old[32768];
            DWORD n = GetEnvironmentVariableW(L"RADMAKE_TRACE_LOG", old, 32768);
            if (n > 0 && n < 32768) prevLog.assign(old, n);
        }
        SetEnvironmentVariableW(L"RADMAKE_TRACE_LOG", utf8ToWide(logPath).c_str());

        ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                            CREATE_SUSPENDED | CREATE_NO_WINDOW,
                            nullptr, work.empty() ? nullptr : work.c_str(),
                            &si, &pi);

        // Restore env in parent.
        if (prevLog.empty()) SetEnvironmentVariableW(L"RADMAKE_TRACE_LOG", nullptr);
        else SetEnvironmentVariableW(L"RADMAKE_TRACE_LOG", prevLog.c_str());
    }

    if (!ok) {
        DWORD e = GetLastError();
        CloseHandle(hOut);
        CloseHandle(hErr);
        return fallback("CreateProcessW failed (" + std::to_string(e) + ")");
    }

    std::string injErr;
    bool injected = injectDll(pi.hProcess, dllPath, injErr);
    ResumeThread(pi.hThread);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(hOut);
    CloseHandle(hErr);

    TraceResult res;
    res.exitCode = static_cast<int>(exitCode);
    res.stdoutText = readAllFile(outPath);
    res.stderrText = readAllFile(errPath);

    if (!injected) {
        // Command already ran without tracing; report the trace error but keep result.
        res.traced = false;
        res.traceError = "DLL injection failed: " + injErr;
    } else {
        parseTraceLog(logPath, workDir, outsideRoots, res.reads, res.writes, res.outsideReads);
        res.traced = true;
        if (res.reads.empty() && res.writes.empty() && res.outsideReads.empty()) {
            res.traceError = "trace hook produced no project file accesses (" + traceLogStats(logPath, workDir) +
                             ", root=" + normalizePath(workDir) + ", log=" + logPath + ")";
        }
    }

    std::error_code ec;
    fs::remove(outPath, ec);
    fs::remove(errPath, ec);
    if (res.traceError.empty()) fs::remove(logPath, ec); // keep log on error for debugging
    return res;
}
#endif // _WIN32

static TraceResult runPlain(const std::string& command, const std::string& workDir) {
    TraceResult res;
    std::string stdoutPath = makeTempName(".out.txt");
    std::string stderrPath = makeTempName(".err.txt");

#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE hOut = CreateFileW(utf8ToWide(stdoutPath).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE hErr = CreateFileW(utf8ToWide(stderrPath).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hOut == INVALID_HANDLE_VALUE || hErr == INVALID_HANDLE_VALUE) {
        if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);
        if (hErr != INVALID_HANDLE_VALUE) CloseHandle(hErr);
        res.exitCode = 1;
        res.stderrText = "radmake: failed to create output capture files\n";
        return res;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = hOut;
    si.hStdError = hErr;

    PROCESS_INFORMATION pi{};
    // Direct exec by default (no implicit shell). Commands that need shell
    // features should invoke a shell explicitly (e.g. cmd /C ...).
    std::wstring cmdLine = utf8ToWide(command);
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');
    std::wstring work = utf8ToWide(workDir);

    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW,
                             nullptr, work.empty() ? nullptr : work.c_str(),
                             &si, &pi);
    if (!ok) {
        DWORD e = GetLastError();
        CloseHandle(hOut);
        CloseHandle(hErr);
        res.exitCode = 127;
        res.stderrText = "radmake: CreateProcess failed (" + std::to_string(e) + ") for: " + command + "\n";
        std::error_code ec2;
        fs::remove(stdoutPath, ec2);
        fs::remove(stderrPath, ec2);
        return res;
    }

    CloseHandle(hOut);
    CloseHandle(hErr);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    res.exitCode = static_cast<int>(exitCode);
#else
    // Direct exec by default (no implicit shell). Commands that need shell
    // features should invoke a shell explicitly (e.g. sh -c '...').
    std::string scriptPath = makeTempName(".sh");
    {
        std::ofstream sh(scriptPath, std::ios::binary);
        sh << "#!/bin/sh\n";
        sh << "cd \"" << workDir << "\" || exit 1\n";
        sh << "exec " << command << " > \"" << stdoutPath << "\" 2> \"" << stderrPath << "\"\n";
    }
    {
        std::error_code ec;
        fs::permissions(scriptPath,
            fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write,
            fs::perm_options::add, ec);
    }
    std::ostringstream cmd;
    cmd << "/bin/sh \"" << scriptPath << "\"";
    res.exitCode = std::system(cmd.str().c_str());
    std::error_code ec;
    fs::remove(scriptPath, ec);
#endif

    res.stdoutText = readAllFile(stdoutPath);
    res.stderrText = readAllFile(stderrPath);
    res.traced = false;

    std::error_code ec2;
    fs::remove(stdoutPath, ec2);
    fs::remove(stderrPath, ec2);
    return res;
}

#ifndef _WIN32
static void parseStraceLog(const std::string& logPath, const std::string& workDir,
                           const std::vector<std::string>& outsideRoots,
                           std::vector<std::string>& reads,
                           std::vector<std::string>& outsideReads) {
    std::ifstream f(logPath);
    if (!f) return;
    std::string root = normalizePath(workDir);
    if (!root.empty() && root.back() != '/') root.push_back('/');
    std::string line;
    std::set<std::string> uniq;
    std::set<std::string> outside;
    while (std::getline(f, line)) {
        if (line.find("ENOENT") != std::string::npos) continue;
        size_t q1 = line.find('"');
        if (q1 == std::string::npos) continue;
        size_t q2 = line.find('"', q1 + 1);
        if (q2 == std::string::npos) continue;

        std::string path = line.substr(q1 + 1, q2 - q1 - 1);
        if (path.empty()) continue;
        if (!fs::path(path).is_absolute()) path = joinPath(workDir, path);

        std::error_code ec;
        if (!fs::is_regular_file(fs::path(path), ec)) continue;
        std::string norm = normalizePath(path);
        bool inProject = root.empty() || norm.rfind(root, 0) == 0 ||
                         norm == root.substr(0, root.size() - 1);
        if (inProject) uniq.insert(norm);
        else if (underAnyRoot(norm, outsideRoots)) outside.insert(norm);
    }
    reads.assign(uniq.begin(), uniq.end());
    outsideReads.assign(outside.begin(), outside.end());
}

static TraceResult runWithStrace(const std::string& command, const std::string& workDir,
                                 const std::vector<std::string>& outsideRoots) {
    TraceResult res;
    std::string logPath = makeTempName(".strace.log");
    std::string outPath = makeTempName(".out.txt");
    std::string errPath = makeTempName(".err.txt");
    std::string scriptPath = makeTempName(".sh");

    {
        std::ostringstream sh;
        // Direct exec by default (no implicit shell). Commands that need shell
        // features should invoke a shell explicitly (e.g. sh -c ...).
        sh << "#!/bin/sh\ncd \"" << workDir << "\" || exit 1\n"
           << command << " > \"" << outPath << "\" 2> \"" << errPath << "\"\n";
        writeStringToFile(scriptPath, sh.str());
    }
    {
        std::error_code ec;
        fs::permissions(scriptPath,
            fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write,
            fs::perm_options::add, ec);
    }

    std::ostringstream cmd;
    cmd << "strace -f -qq -e trace=open,openat,creat,access,stat,newfstatat,statx "
        << "-o \"" << logPath << "\" /bin/sh \"" << scriptPath << "\"";

    res.exitCode = std::system(cmd.str().c_str());
    res.stdoutText = readAllFile(outPath);
    res.stderrText = readAllFile(errPath);

    if (!pathExists(logPath)) {
        res.traceError = "strace did not produce a log; is strace installed?";
        res.traced = false;
    } else {
        parseStraceLog(logPath, workDir, outsideRoots, res.reads, res.outsideReads);
        res.traced = true;
    }

    std::error_code ec;
    fs::remove(logPath, ec);
    fs::remove(outPath, ec);
    fs::remove(errPath, ec);
    fs::remove(scriptPath, ec);
    return res;
}
#endif

TraceResult runTracedCommand(const std::string& command,
                             const std::string& workDir,
                             bool enableTrace,
                             const std::vector<std::string>& outsideRoots) {
    if (command.empty()) {
        TraceResult r;
        r.exitCode = 0;
        r.traced = false;
        return r;
    }

#ifdef _WIN32
    if (enableTrace) return runWithInjectedDll(command, workDir, outsideRoots);
#else
    if (enableTrace) return runWithStrace(command, workDir, outsideRoots);
#endif
    return runPlain(command, workDir);
}

} // namespace radmake
