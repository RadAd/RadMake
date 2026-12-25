#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

namespace radmake {

struct RuleCall {
    std::string name;
    std::map<std::string, std::string> args;
};

struct RuleDef {
    std::string name;
    std::vector<std::string> params;
    // Templates (may contain ${var} references)
    std::map<std::string, std::string> props; // command, inputs, outputs, deps, phony, desc
    std::vector<RuleCall> calls; // rule-to-rule composition
};

struct Task {
    std::string name;
    std::string command;
    std::vector<std::string> inputs;   // declared inputs
    std::vector<std::string> outputs;  // declared outputs (files produced)
    std::vector<std::string> deps;     // explicit dependencies (other task names or files)
    std::vector<std::string> envDeps;   // env var names that affect this task's output
    std::vector<std::string> outsideRoots; // directories outside project root to track reads from
    bool phony = false;
    bool noTrace = false;              // suppress tracing / tracing-unavailable warnings
    std::string desc;                  // human description
    std::string sourceFile;
    int sourceLine = 0;
};

struct BuildFile {
    std::map<std::string, std::string> vars;
    std::map<std::string, RuleDef> rules;
    std::map<std::string, Task> tasks; // keyed by name
    std::vector<std::string> taskOrder; // preserve declaration order
    std::string defaultTarget;

    void merge(const BuildFile& other) {
        for (const auto& kv : other.vars) vars[kv.first] = kv.second;
        for (const auto& kv : other.rules) rules[kv.first] = kv.second;
        for (const auto& name : other.taskOrder) {
            auto it = other.tasks.find(name);
            if (it == other.tasks.end()) continue;
            if (tasks.find(name) == tasks.end()) taskOrder.push_back(name);
            tasks[name] = it->second;
        }
        if (defaultTarget.empty() && !other.defaultTarget.empty()) defaultTarget = other.defaultTarget;
    }
};

struct TaskState {
    std::string inputHash;                 // hash of command + declared inputs + discovered deps
    std::vector<std::string> outputs;
    std::map<std::string, std::string> outputHashes;
    std::vector<std::string> discoveredDeps; // files actually read under project root (auto-deps)
    std::vector<std::string> outsideDeps;    // files actually read outside project root, stored separately
    double lastDurationSec = 0.0;
    bool success = false;
};

struct StateDB {
    // key: task name -> state
    std::map<std::string, TaskState> tasks;
};

enum class BuildStatus {
    UpToDate,
    NeedsBuild,
    MissingOutput,
    InputChanged,
    CommandChanged,
    NewTask,
    Forced,
    Phony
};

inline const char* toString(BuildStatus s) {
    switch (s) {
        case BuildStatus::UpToDate:      return "up-to-date";
        case BuildStatus::NeedsBuild:    return "needs-build";
        case BuildStatus::MissingOutput: return "missing-output";
        case BuildStatus::InputChanged:  return "input-changed";
        case BuildStatus::CommandChanged:return "command-changed";
        case BuildStatus::NewTask:       return "new-task";
        case BuildStatus::Forced:        return "forced";
        case BuildStatus::Phony:         return "phony";
    }
    return "unknown";
}

struct BuildReason {
    BuildStatus status = BuildStatus::UpToDate;
    std::string detail; // human-readable explanation
};

} // namespace radmake
