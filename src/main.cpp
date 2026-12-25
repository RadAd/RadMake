#include "parser.hpp"
#include "graph.hpp"
#include "executor.hpp"
#include "log.hpp"
#include "hash.hpp"

#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace radmake;

static void printHelp() {
    std::cout <<
R"(radmake - a small experimental build tool (content-hashed, trace-aware)

Usage:
  radmake [options] [target...]

Options:
  -f, --file <file>     Build file (default: radmake.rmk)
  -j, --jobs <n>        Parallel jobs (default: hardware concurrency)
  -n, --dry-run         Print what would run, do not execute
      --why             Explain why each target is (re)built
      --graph           Print the dependency graph and exit
      --dot             Print the dependency graph as DOT and exit
      --log <text|json> Log format (default: text)
  -C, --dir <dir>       Change working directory before building
      --no-cache        Disable the local action cache
      --no-trace        Disable filesystem tracing (use declared deps only)
  -v, --verbose         Verbose output
  -h, --help            Show this help

Examples:
  radmake                   Build the default target
  radmake app -j4           Build 'app' with 4 workers
  radmake --dry-run --why   Show plan and rebuild reasons
  radmake --graph           Show the dependency graph
)";
}


static int toInt(const std::string& s, int def) {
    try { return std::stoi(s); } catch (...) { return def; }
}

int main(int argc, char** argv) {
    std::string file = "radmake.rmk";
    std::string workDir;
    std::vector<std::string> targets;
    bool dryRun = false;
    bool why = false;
    bool showGraph = false;
    bool showDot = false;
    bool verbose = false;
    bool noCache = false;
    bool noTrace = false;
    LogFormat logFmt = LogFormat::Text;
    int jobs = (int)std::thread::hardware_concurrency();
    if (jobs < 1) jobs = 1;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { printHelp(); return 0; }
        else if (a == "-f" || a == "--file") {
            if (i + 1 >= argc) { std::cerr << "radmake: --file needs an argument\n"; return 2; }
            file = argv[++i];
        } else if (a == "-j" || a == "--jobs") {
            if (i + 1 >= argc) { std::cerr << "radmake: --jobs needs an argument\n"; return 2; }
            jobs = toInt(argv[++i], jobs);
        } else if (a == "-n" || a == "--dry-run") { dryRun = true; }
        else if (a == "--why") { why = true; }
        else if (a == "--graph") { showGraph = true; }
        else if (a == "--dot") { showDot = true; }
        else if (a == "--no-cache") { noCache = true; }
        else if (a == "--no-trace") { noTrace = true; }
        else if (a == "-v" || a == "--verbose") { verbose = true; }
        else if (a == "-C" || a == "--dir") {
            if (i + 1 >= argc) { std::cerr << "radmake: --dir needs an argument\n"; return 2; }
            workDir = argv[++i];
        } else if (a == "--log") {
            if (i + 1 >= argc) { std::cerr << "radmake: --log needs an argument\n"; return 2; }
            std::string v = argv[++i];
            if (v == "json") logFmt = LogFormat::Json;
            else if (v == "text") logFmt = LogFormat::Text;
            else { std::cerr << "radmake: unknown log format '" << v << "'\n"; return 2; }
        } else if (!a.empty() && a[0] == '-') {
            std::cerr << "radmake: unknown option '" << a << "'\n";
            return 2;
        } else {
            targets.push_back(a);
        }
    }

    // Resolve working directory.
    std::error_code ec;
    if (!workDir.empty()) {
        fs::current_path(fs::path(workDir), ec);
        if (ec) { std::cerr << "radmake: cannot change directory to '" << workDir << "': " << ec.message() << "\n"; return 2; }
    }
    std::string cwd = fs::current_path(ec).string();
    if (ec) cwd = ".";

    Logger log(logFmt, verbose);

    // Load build file.
    BuildFile bf;
    try {
        bf = Parser::parseFile(file);
    } catch (const ParseError& e) {
        log.error(std::string(e.what()));
        return 2;
    } catch (const std::exception& e) {
        log.error(std::string("parse error: ") + e.what());
        return 2;
    }

    if (targets.empty()) {
        if (!bf.defaultTarget.empty()) targets.push_back(bf.defaultTarget);
    }
    if (targets.empty()) {
        log.error("no targets specified and no default target defined");
        return 2;
    }

    // Validate targets exist (or are files).
    for (const auto& t : targets) {
        if (bf.tasks.find(t) == bf.tasks.end() && !pathExists(t)) {
            log.error("unknown target '" + t + "'");
            return 2;
        }
    }

    BuildOptions opts;
    opts.workDir = cwd;
    opts.stateDir = joinPath(cwd, ".radmake");
    opts.jobs = jobs;
    opts.dryRun = dryRun;
    opts.explainWhy = why;
    opts.noCache = noCache;
    opts.enableTrace = !noTrace;

    // Load traced state first so the graph can include ordering edges learned
    // from real file accesses on previous runs.
    Executor exec(bf, opts, log);

    GraphBuildResult graph = buildGraph(bf, targets, exec.learnedDeps());
    if (!graph.missing.empty()) {
        for (const auto& m : graph.missing) {
            log.warn("referenced dependency '" + m + "' is neither a task nor an existing file");
        }
    }
    if (graph.hasCycle) {
        std::ostringstream ss;
        ss << "dependency cycle: ";
        for (size_t i = 0; i < graph.cycle.size(); ++i) {
            if (i) ss << " -> ";
            ss << graph.cycle[i];
        }
        log.error(ss.str());
        return 2;
    }

    if (showGraph || showDot) {
        if (showDot) {
            std::cout << renderGraphDot(graph);
        } else {
            std::cout << renderGraphText(graph, bf);
        }
        return 0;
    }

    if (dryRun) {
        // Truthful plan: use the same decision logic.
        auto plan = exec.plan(graph);
        int wouldRun = 0;
        const char* reset = log.color() ? "\x1b[0m" : "";
        const char* bold  = log.color() ? "\x1b[1m" : "";
        const char* dim   = log.color() ? "\x1b[2m" : "";
        const char* green = log.color() ? "\x1b[32m" : "";
        const char* yellow= log.color() ? "\x1b[33m" : "";
        for (const auto& tr : plan) {
            bool up = (tr.reason.status == BuildStatus::UpToDate);
            if (!up) wouldRun++;
            const Task* taskPtr = nullptr;
            auto it = bf.tasks.find(tr.name);
            if (it != bf.tasks.end()) taskPtr = &it->second;
            std::string label = (taskPtr && !taskPtr->desc.empty()) ? taskPtr->desc : tr.name;

            if (logFmt == LogFormat::Json) {
                std::vector<std::pair<std::string, std::string>> f;
                f.push_back({"task", Logger::jsonString(tr.name)});
                if (taskPtr && !taskPtr->desc.empty()) f.push_back({"desc", Logger::jsonString(taskPtr->desc)});
                f.push_back({"status", Logger::jsonString(toString(tr.reason.status))});
                f.push_back({"reason", Logger::jsonString(tr.reason.detail)});
                f.push_back({"would_run", up ? "false" : "true"});
                if (!tr.command.empty()) f.push_back({"command", Logger::jsonString(tr.command)});
                log.event("plan", f);
            } else {
                if (up) std::cout << "  " << dim << "skip   " << reset << label
                                  << "  " << dim << "[" << toString(tr.reason.status) << "]" << reset;
                else    std::cout << "  " << yellow << bold << "build  " << reset << label
                                  << "  " << dim << "[" << toString(tr.reason.status) << "]" << reset;
                if (why || verbose) std::cout << " " << dim << tr.reason.detail << reset;
                if (!up && verbose && !tr.command.empty()) std::cout << "\n         " << dim << tr.command << reset;
                std::cout << std::endl;
            }
        }
        if (logFmt == LogFormat::Text) {
            std::cout << "\n" << (wouldRun == 0 ? green : yellow) << bold
                      << wouldRun << " to build" << reset << dim << ", "
                      << (plan.size() - wouldRun) << " up-to-date" << reset << std::endl;
        }
        return 0;
    }

    BuildResult result = exec.build(graph);

    if (logFmt == LogFormat::Text) {
        const char* reset = log.color() ? "\x1b[0m" : "";
        const char* bold  = log.color() ? "\x1b[1m" : "";
        const char* dim   = log.color() ? "\x1b[2m" : "";
        const char* green = log.color() ? "\x1b[32m" : "";
        const char* red   = log.color() ? "\x1b[31m" : "";
        std::cout << "\n";
        if (result.success) {
            std::cout << green << bold << "ok" << reset << dim << "  "
                      << result.ranCount << " ran, " << result.upToDateCount << " up-to-date" << reset;
        } else {
            std::cout << red << bold << "failed" << reset << dim << "  "
                      << result.failedCount << " failed, " << result.ranCount << " ran, "
                      << result.upToDateCount << " up-to-date" << reset;
        }
        std::cout << std::endl;
    } else {
        std::vector<std::pair<std::string, std::string>> f;
        f.push_back({"success", result.success ? "true" : "false"});
        f.push_back({"ran", std::to_string(result.ranCount)});
        f.push_back({"up_to_date", std::to_string(result.upToDateCount)});
        f.push_back({"failed", std::to_string(result.failedCount)});
        log.event("summary", f);
    }

    return result.success ? 0 : 1;
}
