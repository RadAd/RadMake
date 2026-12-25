#include "executor.hpp"
#include "hash.hpp"
#include "trace.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <mutex>
#include <queue>
#include <set>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace radmake {

static std::string jsonQuote(const std::string& s) { return Logger::jsonString(s); }

// Collect every path that should affect a task's rebuild decision:
// declared inputs, file deps, and file accesses discovered by OS tracing.
static std::vector<std::string> collectInputPaths(const Task& task,
                                                  const BuildFile& bf,
                                                  const std::vector<std::string>& discovered) {
    std::vector<std::string> ins = task.inputs;

    for (const auto& d : task.deps) {
        if (bf.tasks.find(d) == bf.tasks.end()) ins.push_back(d); // file dep
    }
    for (const auto& d : discovered) ins.push_back(d);

    for (auto& s : ins) s = normalizePath(s);
    std::sort(ins.begin(), ins.end());
    ins.erase(std::unique(ins.begin(), ins.end()), ins.end());
    return ins;
}

static std::string getEnvVal(const char* name) {
#ifdef _WIN32
    char* buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, name) != 0 || !buf) return "";
    std::string val(buf);
    free(buf);
    return val;
#else
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
#endif
}

// Roots outside the project whose read files should be tracked as dependencies.
// Automatic roots come from compiler search-path env vars; explicit roots come
// from TRACK_OUTSIDE / RADMAKE_TRACK_OUTSIDE and `outside` on tasks/rules.
static std::vector<std::string> outsideRootsFor(const Task& task, const BuildFile& bf) {
    std::vector<std::pair<std::string, bool>> raw;
    auto addList = [&](const std::string& s, char sep, bool explicitRoot) {
        size_t start = 0;
        while (start <= s.size()) {
            size_t pos = s.find(sep, start);
            std::string item = s.substr(start, pos == std::string::npos ? std::string::npos : pos - start);
            while (!item.empty() && (item.front() == ' ' || item.front() == '\t' ||
                                     item.front() == '"' || item.front() == '\'')) item.erase(item.begin());
            while (!item.empty() && (item.back() == ' ' || item.back() == '\t' ||
                                     item.back() == '"' || item.back() == '\'')) item.pop_back();
            if (!item.empty()) raw.push_back({item, explicitRoot});
            if (pos == std::string::npos) break;
            start = pos + 1;
        }
    };
#ifdef _WIN32
    const char sep = ';';
#else
    const char sep = ':';
#endif
    for (const char* name : {"INCLUDE", "LIB", "LIBPATH", "CPATH", "C_INCLUDE_PATH",
                             "CPLUS_INCLUDE_PATH", "LIBRARY_PATH"}) {
        addList(getEnvVal(name), sep, false);
    }
    addList(getEnvVal("RADMAKE_TRACK_OUTSIDE"), sep, true);
    auto vit = bf.vars.find("TRACK_OUTSIDE");
    if (vit != bf.vars.end()) addList(vit->second, sep, true);
    for (const auto& r : task.outsideRoots) raw.push_back({r, true});

    std::string tmp;
    {
        std::error_code ec;
        auto tp = fs::temp_directory_path(ec);
        if (!ec) tmp = normalizePath(tp.string());
    }
    std::vector<std::string> out;
    for (const auto& kv : raw) {
        std::error_code ec;
        fs::path p(kv.first);
        if (p.is_relative()) p = fs::current_path(ec) / p;
        p = p.lexically_normal();
        std::string norm = normalizePath(p.string());
        if (norm.empty()) continue;
        if (fs::is_directory(p, ec) && !ec && norm.back() != '/') norm.push_back('/');
        // Temp dirs are noise for automatic compiler paths, but allowed when explicit.
        if (!kv.second && !tmp.empty() && norm.rfind(tmp, 0) == 0) continue;
        out.push_back(norm);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

Executor::Executor(const BuildFile& bf, const BuildOptions& opts, Logger& log)
    : bf_(bf), opts_(opts), log_(log),
      cache_(joinPath(opts_.stateDir, "cache"), !opts_.noCache) {
    loadState();
}

std::map<std::string, std::vector<std::string>> Executor::learnedDeps() const {
    std::map<std::string, std::vector<std::string>> out;
    for (const auto& kv : state_.tasks) {
        if (!kv.second.discoveredDeps.empty()) out[kv.first] = kv.second.discoveredDeps;
    }
    return out;
}

std::string Executor::statePath() const {
    return joinPath(opts_.stateDir, "state.tsv");
}

static std::string hexEncodeField(const std::string& s) {
    // Simple escaping for TSV: percent-encode tabs/newlines/percent.
    std::string out;
    for (unsigned char c : s) {
        if (c == '%' || c == '\t' || c == '\n' || c == '\r') {
            static const char* hex = "0123456789ABCDEF";
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        } else {
            out.push_back((char)c);
        }
    }
    return out;
}

static std::string hexDecodeField(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto hexv = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            int hi = hexv(s[i + 1]);
            int lo = hexv(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back((char)((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

static std::string joinVec(const std::vector<std::string>& v) {
    std::ostringstream ss;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) ss << ",";
        ss << hexEncodeField(v[i]);
    }
    return ss.str();
}

static std::vector<std::string> splitVec(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == ',') { out.push_back(hexDecodeField(cur)); cur.clear(); }
        else cur.push_back(s[i]);
    }
    if (!cur.empty() || (!s.empty() && s.back() == ',')) out.push_back(hexDecodeField(cur));
    // remove empties
    std::vector<std::string> r;
    for (auto& x : out) if (!x.empty()) r.push_back(x);
    return r;
}

void Executor::loadState() {
    state_ = StateDB{};
    std::ifstream f(statePath());
    if (!f) return;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        // Format: name\tinputHash\tduration\tsuccess\toutputs\toutputHashes\tdeps\toutsideDeps
        std::vector<std::string> cols;
        std::string cur;
        for (size_t i = 0; i < line.size(); ++i) {
            if (line[i] == '\t') { cols.push_back(cur); cur.clear(); }
            else if (line[i] == '\r') { /* skip */ }
            else cur.push_back(line[i]);
        }
        cols.push_back(cur);
        if (cols.size() < 4) continue;
        TaskState ts;
        std::string name = hexDecodeField(cols[0]);
        ts.inputHash = hexDecodeField(cols[1]);
        try { ts.lastDurationSec = std::stod(cols[2]); } catch (...) { ts.lastDurationSec = 0; }
        ts.success = (cols[3] == "1");
        if (cols.size() > 4) ts.outputs = splitVec(cols[4]);
        if (cols.size() > 5) {
            // outputHashes encoded as k=v,k=v
            auto parts = splitVec(cols[5]);
            for (auto& p : parts) {
                auto eq = p.find('=');
                if (eq != std::string::npos) ts.outputHashes[p.substr(0, eq)] = p.substr(eq + 1);
                else {
                    // try raw
                    auto eq2 = p.find(':');
                    if (eq2 != std::string::npos) ts.outputHashes[p.substr(0, eq2)] = p.substr(eq2 + 1);
                }
            }
        }
        if (cols.size() > 6) ts.discoveredDeps = splitVec(cols[6]);
        if (cols.size() > 7) ts.outsideDeps = splitVec(cols[7]);
        state_.tasks[name] = ts;
    }
}

void Executor::saveState() {
    std::error_code ec;
    fs::create_directories(fs::path(opts_.stateDir), ec);
    std::ofstream f(statePath(), std::ios::binary | std::ios::trunc);
    if (!f) return;
    f << "# radmake state v1\n";
    f << "# name\tinputHash\tduration\tsuccess\toutputs\toutputHashes\tdeps\toutsideDeps\n";
    for (const auto& kv : state_.tasks) {
        const auto& name = kv.first;
        const auto& ts = kv.second;
        std::vector<std::string> oh;
        // deterministic order
        std::vector<std::pair<std::string, std::string>> ohv(ts.outputHashes.begin(), ts.outputHashes.end());
        std::sort(ohv.begin(), ohv.end());
        for (auto& p : ohv) oh.push_back(p.first + "=" + p.second);
        f << hexEncodeField(name) << "\t"
          << hexEncodeField(ts.inputHash) << "\t"
          << std::setprecision(6) << std::fixed << ts.lastDurationSec << "\t"
          << (ts.success ? "1" : "0") << "\t"
          << joinVec(ts.outputs) << "\t"
          << joinVec(oh) << "\t"
          << joinVec(ts.discoveredDeps) << "\t"
          << joinVec(ts.outsideDeps)
          << "\n";
    }
}

std::string Executor::computeInputHash(const Task& task,
                                       const std::vector<std::string>& discoveredDeps,
                                       const std::vector<std::string>& outsideDeps) const {
    std::vector<std::string> parts;
    parts.push_back("v4");
    parts.push_back("cmd=" + task.command);

    // Tool executable identity (resolved path + binary content hash), so compiler
    // upgrades or PATH changes that select a different tool invalidate the cache.
    std::string tool = toolBinaryHash(task.command);
    if (!tool.empty()) parts.push_back("tool=" + tool);

    // Explicitly declared environment dependencies (name + value, including unset).
    std::vector<std::string> envDeps = task.envDeps;
    std::sort(envDeps.begin(), envDeps.end());
    envDeps.erase(std::unique(envDeps.begin(), envDeps.end()), envDeps.end());
    for (const auto& name : envDeps) {
#ifdef _WIN32
        char* buf = nullptr;
        size_t len = 0;
        if (_dupenv_s(&buf, &len, name.c_str()) == 0 && buf) {
            parts.push_back("env:" + name + "=" + std::string(buf));
            free(buf);
        } else {
            parts.push_back("env:" + name + "=<unset>");
        }
#else
        if (const char* val = std::getenv(name.c_str())) {
            parts.push_back("env:" + name + "=" + std::string(val));
        } else {
            parts.push_back("env:" + name + "=<unset>");
        }
#endif
    }

    // Declared inputs + OS-traced discovered deps.
    std::vector<std::string> ins = collectInputPaths(task, bf_, discoveredDeps);
    for (const auto& in : ins) {
        std::string h = hashFile(in);
        if (h.empty()) {
            // Missing/unreadable input: include a sentinel so it changes when it appears.
            parts.push_back("in:" + in + ":MISSING");
        } else {
            parts.push_back("in:" + in + ":" + h);
        }
    }

    // Outside-root discovered deps, stored separately from project deps in state.
    std::vector<std::string> outsides = outsideDeps;
    std::sort(outsides.begin(), outsides.end());
    outsides.erase(std::unique(outsides.begin(), outsides.end()), outsides.end());
    for (const auto& in : outsides) {
        std::string h = hashFile(in);
        if (h.empty()) parts.push_back("xdep:" + in + ":MISSING");
        else parts.push_back("xdep:" + in + ":" + h);
    }

    // Declared outputs names matter (so changing output name is a rebuild).
    std::vector<std::string> outs = task.outputs;
    for (auto& s : outs) s = normalizePath(s);
    std::sort(outs.begin(), outs.end());
    for (const auto& o : outs) parts.push_back("out:" + o);

    // Phony tasks are never up-to-date via hash.
    parts.push_back(task.phony ? "phony=1" : "phony=0");

    return hashCombine(parts);
}

BuildReason Executor::decide(const Task& task, const StateDB& state,
                             std::string& outInputHash,
                             std::vector<std::string>& outDiscoveredFromState,
                             std::vector<std::string>& outOutsideFromState) const {
    BuildReason r;
    outOutsideFromState.clear();
    if (task.phony) {
        r.status = BuildStatus::Phony;
        r.detail = "task is marked phony (always runs)";
        outInputHash = computeInputHash(task, {}, {});
        return r;
    }

    auto it = state.tasks.find(task.name);
    if (it == state.tasks.end()) {
        r.status = BuildStatus::NewTask;
        r.detail = "no previous state for this task";
        outDiscoveredFromState.clear();
        outInputHash = computeInputHash(task, outDiscoveredFromState, {});
        return r;
    }

    const TaskState& ts = it->second;
    outDiscoveredFromState = ts.discoveredDeps;
    outOutsideFromState = ts.outsideDeps;
    outInputHash = computeInputHash(task, outDiscoveredFromState, outOutsideFromState);

    // Check outputs exist.
    for (const auto& out : task.outputs) {
        if (!pathExists(out)) {
            r.status = BuildStatus::MissingOutput;
            r.detail = "declared output is missing: " + out;
            return r;
        }
    }

    // Also if no outputs declared but task has a command, we can use state hash only.
    if (outInputHash != ts.inputHash) {
        r.status = BuildStatus::InputChanged;
        // Try to give a helpful detail.
        std::string oldH = ts.inputHash;
        std::string newH = outInputHash;
        r.detail = "input/command hash changed (" + oldH.substr(0, 12) + " -> " + newH.substr(0, 12) + ")";
        // Find a missing input to give a better hint.
        std::vector<std::string> ins = collectInputPaths(task, bf_, outDiscoveredFromState);
        for (const auto& in : ins) {
            std::string h = hashFile(in);
            // We don't store per-input hashes in state, so this is best-effort:
            // report the first missing/unreadable input now.
            if (h.empty()) { r.detail += "; input missing/unreadable: " + in; break; }
        }
        if (!task.envDeps.empty()) {
            std::string envList;
            for (const auto& e : task.envDeps) {
                if (!envList.empty()) envList += " ";
                envList += e;
            }
            r.detail += "; env deps: " + envList;
        }
        if (!outOutsideFromState.empty()) {
            r.detail += "; outside deps: " + std::to_string(outOutsideFromState.size());
        }
        return r;
    }

    if (!ts.success) {
        r.status = BuildStatus::NeedsBuild;
        r.detail = "previous run failed";
        return r;
    }

    r.status = BuildStatus::UpToDate;
    r.detail = "inputs and command unchanged, outputs present";
    return r;
}

std::vector<TaskResult> Executor::plan(const GraphBuildResult& graph) {
    std::vector<TaskResult> results;
    for (const auto& name : graph.order) {
        auto it = bf_.tasks.find(name);
        if (it == bf_.tasks.end()) continue;
        const Task& task = it->second;
        std::string inputHash;
        std::vector<std::string> discovered;
        std::vector<std::string> outside;
        BuildReason reason = decide(task, state_, inputHash, discovered, outside);
        TaskResult tr;
        tr.name = name;
        tr.reason = reason;
        tr.command = task.command;
        tr.upToDate = (reason.status == BuildStatus::UpToDate);
        tr.ran = false;
        results.push_back(tr);
    }
    return results;
}

TaskResult Executor::runTaskNoState(const Task& task, const BuildReason& reason,
                                   const std::string& inputHash,
                                   const std::vector<std::string>& discoveredPrev,
                                   const std::vector<std::string>& outsidePrev,
                                   TaskState& outState) {
    TaskResult tr;
    tr.name = task.name;
    tr.reason = reason;
    tr.command = task.command;

    if (reason.status == BuildStatus::UpToDate) {
        tr.upToDate = true;
        tr.success = true;
        return tr;
    }

    // Try cache restore for non-phony tasks with outputs.
    if (!task.phony && !task.outputs.empty() && !opts_.noCache) {
        std::string cacheDetail;
        if (cache_.restore(inputHash, task.outputs, &cacheDetail)) {
            tr.cached = true;
            tr.upToDate = true;
            tr.success = true;
            tr.reason.detail = "restored from cache (" + inputHash.substr(0, 12) + ")";
            outState.inputHash = inputHash;
            outState.outputs = task.outputs;
            outState.discoveredDeps = discoveredPrev;
            outState.outsideDeps = outsidePrev;
            outState.success = true;
            outState.lastDurationSec = 0.0;
            for (const auto& o : task.outputs) outState.outputHashes[normalizePath(o)] = hashFile(o);
            return tr;
        }
    }

    if (opts_.dryRun) {
        tr.ran = false;
        tr.upToDate = false;
        tr.success = true;
        tr.reason = reason;
        return tr;
    }

    // No command: a pure aggregator task (e.g. depends on rule instances).
    if (task.command.empty()) {
        tr.ran = false;
        tr.upToDate = !task.phony;
        tr.success = true;
        outState.inputHash = inputHash;
        outState.outputs = task.outputs;
        outState.discoveredDeps = discoveredPrev;
        outState.success = true;
        outState.lastDurationSec = 0.0;
        return tr;
    }

    // Ensure output directories exist.
    for (const auto& out : task.outputs) ensureParentDir(out);

    bool traceThis = opts_.enableTrace && !task.noTrace;
    std::vector<std::string> outsideRoots = traceThis ? outsideRootsFor(task, bf_) : std::vector<std::string>{};
    auto t0 = std::chrono::steady_clock::now();
    TraceResult exec = runTracedCommand(task.command, opts_.workDir, traceThis, outsideRoots);
    auto t1 = std::chrono::steady_clock::now();
    double dur = std::chrono::duration<double>(t1 - t0).count();

    tr.ran = true;
    tr.durationSec = dur;
    tr.success = (exec.exitCode == 0);
    tr.traceError = traceThis ? exec.traceError : "";
    if (!exec.stdoutText.empty() || !exec.stderrText.empty()) {
        std::string combined = exec.stdoutText;
        if (!combined.empty() && !exec.stderrText.empty()) combined += "\n";
        combined += exec.stderrText;
        if (combined.size() > 4000) combined = combined.substr(0, 4000) + "\n...(truncated)...";
        tr.output = combined;
    }

    // When tracing is requested, missing/failed tracing means dependency discovery
    // is incomplete; fail loudly for setup/injection failures. For "traced but no
    // usable project deps observed" warn (can happen for shell builtins, or if the
    // hook misses a tool's file API) so builds aren't blocked; --no-trace silences.
    if (traceThis && !exec.traceError.empty()) {
        bool hardFailure = !exec.traced; // injection/setup failed
        if (hardFailure) {
            tr.success = false;
            tr.reason.status = BuildStatus::NeedsBuild;
            tr.reason.detail = reason.detail;
            std::string msg = "filesystem tracing unavailable: " + exec.traceError +
                              " (use --no-trace to allow declared-input-only builds)";
            if (!tr.output.empty()) tr.output += "\n";
            tr.output += msg;
            outState = TaskState{};
            outState.discoveredDeps = discoveredPrev;
            outState.outsideDeps = outsidePrev;
            outState.success = false;
            outState.lastDurationSec = dur;
            return tr;
        }
        // Traced but no observable project file accesses: warn, keep command result.
        tr.traceError = exec.traceError;
    }

    // Collect discovered deps from OS-level tracing (plus previous runs).
    std::vector<std::string> discovered = discoveredPrev;
    std::set<std::string> outSet;
    for (const auto& o : task.outputs) {
        outSet.insert(normalizePath(o));
        std::error_code ec;
        fs::path op = fs::path(o);
        if (op.is_relative()) op = fs::path(opts_.workDir) / op;
        outSet.insert(normalizePath(op.lexically_normal().string()));
    }
    if (exec.traced) {
        for (auto& r : exec.reads) {
            std::string n = normalizePath(r);
            if (!n.empty()) discovered.push_back(n);
        }
        // Some tools show up only as writes; include existing written files too (conservative).
        for (auto& w : exec.writes) {
            std::string n = normalizePath(w);
            if (!n.empty() && isRegularFile(n)) discovered.push_back(n);
        }
        std::sort(discovered.begin(), discovered.end());
        discovered.erase(std::unique(discovered.begin(), discovered.end()), discovered.end());
        // Remove outputs from discovered deps.
        std::vector<std::string> filtered;
        for (const auto& d : discovered) {
            if (outSet.count(d)) continue;
            // also compare by absolute normalized form
            std::error_code ec;
            fs::path dp = fs::path(d);
            if (dp.is_relative()) dp = fs::path(opts_.workDir) / dp;
            std::string dn = normalizePath(dp.lexically_normal().string());
            if (outSet.count(dn)) continue;
            if (isRegularFile(d) || pathExists(d) || isRegularFile(dn) || pathExists(dn)) filtered.push_back(dn.empty() ? d : dn);
        }
        discovered.swap(filtered);

        // Tracing reported success but observed nothing at all. Some commands
        // (e.g. shell builtins like mkdir) may legitimately produce no observable
        // file accesses; warn for phony tasks, fail for real build tasks.
        if (traceThis && discoveredPrev.empty() && outsidePrev.empty() &&
            exec.reads.empty() && exec.writes.empty() && exec.outsideReads.empty()) {
            std::string msg = "filesystem tracing captured no file accesses for this command"
                              " (dependency discovery unavailable; use --no-trace to override)";
            if (task.phony) {
                tr.traceError = msg;
            } else {
                tr.success = false;
                tr.reason.status = BuildStatus::NeedsBuild;
                tr.reason.detail = reason.detail;
                if (!tr.output.empty()) tr.output += "\n";
                tr.output += msg;
                outState = TaskState{};
                outState.discoveredDeps = discoveredPrev;
                outState.outsideDeps = outsidePrev;
                outState.success = false;
                outState.lastDurationSec = dur;
                return tr;
            }
        }
    }

    // Outside-root discovered deps are kept separate from project deps.
    std::vector<std::string> outside = outsidePrev;
    for (const auto& r : exec.outsideReads) {
        std::string n = normalizePath(r);
        if (!n.empty() && isRegularFile(n) && !outSet.count(n)) outside.push_back(n);
    }
    std::sort(outside.begin(), outside.end());
    outside.erase(std::unique(outside.begin(), outside.end()), outside.end());

    // Compute post-run hash using discovered deps (project + outside).
    std::string finalHash = computeInputHash(task, discovered, outside);

    outState.inputHash = finalHash;
    outState.outputs = task.outputs;
    outState.discoveredDeps = discovered;
    outState.outsideDeps = outside;
    outState.success = tr.success;
    outState.lastDurationSec = dur;
    for (const auto& o : task.outputs) outState.outputHashes[normalizePath(o)] = hashFile(o);

    // Store in cache on success.
    if (tr.success && !task.phony && !task.outputs.empty() && !opts_.noCache) {
        std::string cd;
        cache_.store(finalHash, task.outputs, &cd);
    }

    return tr;
}

BuildResult Executor::build(const GraphBuildResult& graph) {
    BuildResult br;
    if (graph.hasCycle) {
        br.success = false;
        log_.error("dependency cycle detected");
        return br;
    }

    // Plan first (determines reasons / up-to-date).
    // We execute in topo order but respect deps; since order is topo, a simple
    // parallel scheduler works by tracking remaining dep counts.

    struct Node {
        std::string name;
        int pendingDeps = 0;
        BuildStatus plannedStatus = BuildStatus::NeedsBuild;
        BuildReason reason;
    };

    std::map<std::string, Node> nodes;
    std::map<std::string, std::vector<std::string>> dependents;
    for (const auto& name : graph.order) {
        Node n; n.name = name;
        nodes[name] = n;
    }
    for (const auto& kv : graph.graph.edges) {
        const auto& name = kv.first;
        if (!nodes.count(name)) continue;
        for (const auto& d : kv.second) {
            if (nodes.count(d)) {
                nodes[name].pendingDeps++;
                dependents[d].push_back(name);
            }
        }
    }

    // Precompute reasons.
    for (auto& kv : nodes) {
        auto it = bf_.tasks.find(kv.first);
        if (it == bf_.tasks.end()) continue;
        std::string h; std::vector<std::string> disc, outside;
        kv.second.reason = decide(it->second, state_, h, disc, outside);
        kv.second.plannedStatus = kv.second.reason.status;
    }

    std::mutex mu;
    std::condition_variable cv;
    std::queue<std::string> ready;
    std::set<std::string> done;
    std::set<std::string> failed;
    int finishedCount = 0;
    int total = (int)nodes.size();

    for (auto& kv : nodes) {
        if (kv.second.pendingDeps == 0) ready.push(kv.first);
    }

    auto worker = [&]() {
        for (;;) {
            std::string name;
            {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait(lock, [&]() { return !ready.empty() || finishedCount >= total; });
                if (ready.empty() && finishedCount >= total) return;
                if (ready.empty()) continue;
                name = ready.front();
                ready.pop();
            }

            TaskResult tr;
            auto tit = bf_.tasks.find(name);
            if (tit == bf_.tasks.end()) {
                tr.name = name; tr.success = true; tr.upToDate = true;
                tr.reason.status = BuildStatus::UpToDate; tr.reason.detail = "no task definition (file dependency)";
            } else {
                const Task& task = tit->second;
                // If any dep failed, skip.
                bool depFailed = false;
                {
                    std::lock_guard<std::mutex> lock(mu);
                    auto eit = graph.graph.edges.find(name);
                    if (eit != graph.graph.edges.end()) {
                        for (const auto& d : eit->second) {
                            if (failed.count(d)) { depFailed = true; break; }
                        }
                    }
                }
                if (depFailed) {
                    tr.name = name; tr.success = false; tr.ran = false;
                    tr.reason.status = BuildStatus::NeedsBuild; tr.reason.detail = "skipped (dependency failed)";
                } else {
                    // Decide based on current state (locked). Execute outside the lock so
                    // independent tasks can run in parallel. Commit state after.
                    BuildReason reason;
                    std::string inputHash;
                    std::vector<std::string> discoveredPrev, outsidePrev;
                    {
                        std::lock_guard<std::mutex> lock(mu);
                        reason = decide(task, state_, inputHash, discoveredPrev, outsidePrev);
                    }

                    // Emit start/why events.
                    if (opts_.explainWhy || opts_.dryRun || log_.isVerbose()) {
                        std::vector<std::pair<std::string, std::string>> fields;
                        fields.push_back({"task", jsonQuote(name)});
                        fields.push_back({"status", jsonQuote(toString(reason.status))});
                        fields.push_back({"reason", jsonQuote(reason.detail)});
                        if (!task.desc.empty()) fields.push_back({"desc", jsonQuote(task.desc)});
                        if (!task.command.empty()) fields.push_back({"command", jsonQuote(task.command)});
                        log_.event(opts_.dryRun ? "plan" : "task", fields);
                    }

                    if (opts_.dryRun) {
                        tr.name = name; tr.command = task.command; tr.reason = reason;
                        tr.upToDate = (reason.status == BuildStatus::UpToDate);
                        tr.success = true;
                    } else {
                        if (reason.status != BuildStatus::UpToDate) {
                            std::vector<std::pair<std::string, std::string>> f;
                            f.push_back({"task", jsonQuote(name)});
                            if (!task.desc.empty()) f.push_back({"desc", jsonQuote(task.desc)});
                            if (!task.command.empty()) f.push_back({"command", jsonQuote(task.command)});
                            f.push_back({"reason", jsonQuote(reason.detail)});
                            log_.event("run", f);
                        }

                        TaskState newState;
                        TaskResult ran = runTaskNoState(task, reason, inputHash, discoveredPrev, outsidePrev, newState);
                        tr = ran;

                        if (!tr.traceError.empty()) {
                            log_.warn("filesystem tracing unavailable for '" + name + "': " + tr.traceError +
                                      " (only declared inputs will be tracked)");
                        }

                        // Commit state.
                        {
                            std::lock_guard<std::mutex> lock(mu);
                            if (tr.ran || tr.cached) {
                                state_.tasks[task.name] = newState;
                            }
                        }

                        if (tr.ran && !tr.success) {
                            std::vector<std::pair<std::string, std::string>> f;
                            f.push_back({"task", jsonQuote(name)});
                            if (!task.desc.empty()) f.push_back({"desc", jsonQuote(task.desc)});
                            f.push_back({"status", jsonQuote("failed")});
                            f.push_back({"duration_s", std::to_string(tr.durationSec)});
                            if (!tr.output.empty()) f.push_back({"output", jsonQuote(tr.output)});
                            log_.event("fail", f);
                        } else if (tr.cached) {
                            std::vector<std::pair<std::string, std::string>> f;
                            f.push_back({"task", jsonQuote(name)});
                            if (!task.desc.empty()) f.push_back({"desc", jsonQuote(task.desc)});
                            f.push_back({"status", jsonQuote("cache-hit")});
                            log_.event("cache", f);
                        } else if (tr.ran && tr.success) {
                            std::vector<std::pair<std::string, std::string>> f;
                            f.push_back({"task", jsonQuote(name)});
                            if (!task.desc.empty()) f.push_back({"desc", jsonQuote(task.desc)});
                            f.push_back({"status", jsonQuote("ok")});
                            f.push_back({"duration_s", std::to_string(tr.durationSec)});
                            log_.event("done", f);
                        }
                    }
                }
            }

            {
                std::lock_guard<std::mutex> lock(mu);
                br.tasks.push_back(tr);
                if (tr.success) {
                    if (tr.upToDate || tr.cached) br.upToDateCount++;
                    else if (tr.ran) br.ranCount++;
                    else if (opts_.dryRun && tr.reason.status != BuildStatus::UpToDate) br.ranCount++; // would run
                    else br.upToDateCount++;
                } else {
                    br.failedCount++;
                    br.success = false;
                    failed.insert(name);
                }
                done.insert(name);
                finishedCount++;

                // Unlock dependents.
                auto dit = dependents.find(name);
                if (dit != dependents.end()) {
                    for (const auto& dep : dit->second) {
                        auto nit = nodes.find(dep);
                        if (nit == nodes.end()) continue;
                        nit->second.pendingDeps--;
                        if (nit->second.pendingDeps == 0) {
                            ready.push(dep);
                        }
                    }
                }
            }
            cv.notify_all();
        }
    };

    int jobCount = opts_.jobs;
    if (jobCount < 1) jobCount = 1;
    if (jobCount > (int)nodes.size()) jobCount = (int)nodes.size();
    if (jobCount < 1) jobCount = 1;

    // For correctness of this reference impl (state mutation is locked inside worker),
    // running multiple workers is safe; they serialize around state/runTask.
    // We still launch the requested number to honor the structure.
    std::vector<std::thread> threads;
    threads.reserve(jobCount);
    for (int i = 0; i < jobCount; ++i) threads.emplace_back(worker);
    for (auto& t : threads) t.join();

    // Save state.
    if (!opts_.dryRun) {
        saveState();
    }

    // Mark any not-done nodes as blocked.
    if (finishedCount < total) {
        br.success = false;
    }

    return br;
}

} // namespace radmake
