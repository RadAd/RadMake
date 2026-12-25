#pragma once

#include "model.hpp"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace radmake {

struct Graph {
    // Adjacency: task -> list of dependency task names
    std::map<std::string, std::vector<std::string>> edges;
    // Reverse edges: task -> dependents
    std::map<std::string, std::vector<std::string>> reverse;
    // All task names in graph
    std::vector<std::string> nodes;
};

// Build a dependency graph for the requested targets (transitively).
// Also synthesizes implicit deps: if a task's input matches another task's name or output,
// a dependency edge is added. File-only deps (no producing task) are recorded as external.
struct GraphBuildResult {
    Graph graph;
    std::vector<std::string> missing; // referenced but not defined and not existing files
    std::vector<std::string> order;   // topological order (deps before dependents)
    bool hasCycle = false;
    std::vector<std::string> cycle;  // one cycle, if any
};

// `learnedDeps` maps a task name to file paths observed by OS tracing on
// previous runs. If one of those paths is produced by another task, an implicit
// ordering edge is added — without inspecting commands or source files.
GraphBuildResult buildGraph(const BuildFile& bf,
                            const std::vector<std::string>& targets,
                            const std::map<std::string, std::vector<std::string>>& learnedDeps = {});

// Render graph as text (adjacency list).
std::string renderGraphText(const GraphBuildResult& g, const BuildFile& bf);

// Render graph as DOT.
std::string renderGraphDot(const GraphBuildResult& g);

} // namespace radmake
