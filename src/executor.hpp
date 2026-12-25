#pragma once

#include "model.hpp"
#include "graph.hpp"
#include "log.hpp"
#include "cache.hpp"

#include <map>
#include <string>
#include <vector>

namespace radmake {

struct BuildOptions {
    std::string workDir;
    std::string stateDir; // .radmake
    int jobs = 1;
    bool dryRun = false;
    bool explainWhy = false;
    bool noCache = false;
    bool enableTrace = true;
};

struct TaskResult {
    std::string name;
    bool ran = false;
    bool success = true;
    bool upToDate = false;
    bool cached = false;
    BuildReason reason;
    double durationSec = 0.0;
    std::string command;
    std::string output;      // captured stdout/stderr summary
    std::string traceError;  // non-empty if OS tracing could not be enabled
};

struct BuildResult {
    bool success = true;
    std::vector<TaskResult> tasks;
    int ranCount = 0;
    int upToDateCount = 0;
    int failedCount = 0;
};

class Executor {
public:
    Executor(const BuildFile& bf, const BuildOptions& opts, Logger& log);

    // File paths recorded by OS tracing on previous runs, keyed by task name.
    // Used by buildGraph to learn ordering edges without parsing commands.
    std::map<std::string, std::vector<std::string>> learnedDeps() const;

    // Compute rebuild reasons without executing.
    std::vector<TaskResult> plan(const GraphBuildResult& graph);

    // Execute the build for the given graph.
    BuildResult build(const GraphBuildResult& graph);

private:
    const BuildFile& bf_;
    BuildOptions opts_;
    Logger& log_;
    Cache cache_;

    StateDB state_;

    std::string statePath() const;
    void loadState();
    void saveState();

    std::string computeInputHash(const Task& task, const std::vector<std::string>& discoveredDeps,
                                 const std::vector<std::string>& outsideDeps = {}) const;
    BuildReason decide(const Task& task, const StateDB& state, std::string& outInputHash,
                       std::vector<std::string>& outDiscoveredFromState,
                       std::vector<std::string>& outOutsideFromState) const;

    // Executes a task command (no state mutation). Returns result and the new state to commit.
    TaskResult runTaskNoState(const Task& task, const BuildReason& reason,
                              const std::string& inputHash,
                              const std::vector<std::string>& discoveredPrev,
                              const std::vector<std::string>& outsidePrev,
                              TaskState& outState);
};

} // namespace radmake
