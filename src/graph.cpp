#include "graph.hpp"
#include "hash.hpp"

#include <algorithm>
#include <functional>
#include <queue>
#include <sstream>

namespace radmake {

static void collectDeps(const std::string& name,
                        const BuildFile& bf,
                        const std::map<std::string, std::string>& outputOwner,
                        std::set<std::string>& visited,
                        std::set<std::string>& visiting,
                        std::vector<std::string>& order,
                        bool& hasCycle,
                        std::vector<std::string>& cycle,
                        Graph& graph,
                        std::vector<std::string>& missing,
                         const std::map<std::string, std::vector<std::string>>& learnedDeps) {
    if (visited.count(name)) return;
    if (visiting.count(name)) {
        hasCycle = true;
        if (cycle.empty()) cycle.push_back(name);
        return;
    }
    visiting.insert(name);

    auto it = bf.tasks.find(name);
    if (it == bf.tasks.end()) {
        // Not a task. It's fine if it's an existing file.
        if (!pathExists(name)) {
            missing.push_back(name);
        }
        visiting.erase(name);
        visited.insert(name);
        return;
    }

    const Task& t = it->second;
    std::vector<std::string> depNames;
    auto addDep = [&](const std::string& d) {
        if (d.empty()) return;
        if (std::find(depNames.begin(), depNames.end(), d) == depNames.end()) depNames.push_back(d);
    };

    // Explicit deps.
    for (const auto& d : t.deps) addDep(d);

    // Implicit deps, without inspecting commands or source files:
    //   1. declared inputs that are produced by another task,
    //   2. file paths observed by OS tracing on previous runs that are produced
    //      by another task (learned from real file opens, tool-independent).
    auto addProducerOf = [&](const std::string& path) {
        std::string norm = normalizePath(path);
        auto oit = outputOwner.find(norm);
        if (oit != outputOwner.end() && oit->second != name) {
            addDep(oit->second);
            return;
        }
        auto tit = bf.tasks.find(path);
        if (tit != bf.tasks.end() && path != name) addDep(path);
    };

    for (const auto& in : t.inputs) addProducerOf(in);

    auto lit = learnedDeps.find(name);
    if (lit != learnedDeps.end()) {
        for (const auto& p : lit->second) addProducerOf(p);
    }

    // Sort for determinism.
    std::sort(depNames.begin(), depNames.end());
    graph.edges[name] = depNames;

    for (const auto& d : depNames) {
        graph.reverse[d].push_back(name);
        collectDeps(d, bf, outputOwner, visited, visiting, order, hasCycle, cycle,
                    graph, missing, learnedDeps);
        if (hasCycle && !cycle.empty()) {
            // Capture cycle path loosely.
            if (cycle.back() != name && std::find(cycle.begin(), cycle.end(), name) == cycle.end()) {
                // don't overcomplicate
            }
        }
    }

    visiting.erase(name);
    visited.insert(name);
    order.push_back(name);
    graph.nodes.push_back(name);
}

GraphBuildResult buildGraph(const BuildFile& bf,
                            const std::vector<std::string>& targets,
                            const std::map<std::string, std::vector<std::string>>& learnedDeps) {
    GraphBuildResult res;

    // Map normalized output path -> task name (for implicit dep discovery).
    std::map<std::string, std::string> outputOwner;
    for (const auto& kv : bf.tasks) {
        for (const auto& out : kv.second.outputs) {
            outputOwner[normalizePath(out)] = kv.first;
        }
        // Also map task name itself if it looks like a file path that might be an output.
        outputOwner[normalizePath(kv.first)] = kv.first;
    }

    std::set<std::string> visited;
    std::set<std::string> visiting;
    std::vector<std::string> order;

    for (const auto& target : targets) {
        collectDeps(target, bf, outputOwner, visited, visiting, order, res.hasCycle, res.cycle,
                    res.graph, res.missing, learnedDeps);
    }

    // Dedup missing.
    std::sort(res.missing.begin(), res.missing.end());
    res.missing.erase(std::unique(res.missing.begin(), res.missing.end()), res.missing.end());

    // If cycle detected, try to produce a clearer cycle via DFS coloring.
    if (res.hasCycle) {
        // Reconstruct a cycle using standard DFS.
        std::map<std::string, int> color; // 0=unseen,1=visiting,2=done
        std::vector<std::string> stack;
        std::vector<std::string> found;
        std::function<bool(const std::string&)> dfs = [&](const std::string& n) -> bool {
            color[n] = 1; stack.push_back(n);
            auto it = res.graph.edges.find(n);
            if (it != res.graph.edges.end()) {
                for (const auto& d : it->second) {
                    if (color[d] == 0) { if (dfs(d)) return true; }
                    else if (color[d] == 1) {
                        // extract cycle
                        auto pos = std::find(stack.begin(), stack.end(), d);
                        if (pos != stack.end()) found.assign(pos, stack.end());
                        found.push_back(d);
                        return true;
                    }
                }
            }
            stack.pop_back();
            color[n] = 2;
            return false;
        };
        for (const auto& t : targets) { if (color[t] == 0) { if (dfs(t)) break; } }
        if (!found.empty()) res.cycle = found;
    }

    // Topological order is 'order' (deps first) which collectDeps already produced.
    // But ensure uniqueness.
    std::vector<std::string> uniq;
    std::set<std::string> seen;
    for (const auto& n : order) { if (seen.insert(n).second) uniq.push_back(n); }
    res.order = uniq;

    // De-dup nodes.
    std::sort(res.graph.nodes.begin(), res.graph.nodes.end());
    res.graph.nodes.erase(std::unique(res.graph.nodes.begin(), res.graph.nodes.end()), res.graph.nodes.end());

    return res;
}

std::string renderGraphText(const GraphBuildResult& g, const BuildFile& bf) {
    std::ostringstream out;
    out << "Dependency graph (" << g.order.size() << " tasks)\n";
    for (const auto& n : g.order) {
        auto it = g.graph.edges.find(n);
        out << "  " << n;
        auto tit = bf.tasks.find(n);
        if (tit != bf.tasks.end() && tit->second.phony) out << " (phony)";
        out << "\n";
        if (it != g.graph.edges.end() && !it->second.empty()) {
            for (const auto& d : it->second) {
                out << "    <- " << d << "\n";
            }
        }
    }
    if (g.hasCycle) {
        out << "  CYCLE: ";
        for (size_t i = 0; i < g.cycle.size(); ++i) {
            if (i) out << " -> ";
            out << g.cycle[i];
        }
        out << "\n";
    }
    return out.str();
}

std::string renderGraphDot(const GraphBuildResult& g) {
    std::ostringstream out;
    out << "digraph radmake {\n";
    out << "  rankdir=LR;\n";
    out << "  node [shape=box];\n";
    for (const auto& n : g.order) {
        out << "  \"" << n << "\";\n";
    }
    for (const auto& kv : g.graph.edges) {
        for (const auto& d : kv.second) {
            out << "  \"" << kv.first << "\" -> \"" << d << "\";\n";
        }
    }
    out << "}\n";
    return out.str();
}

} // namespace radmake
