#include "hash.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <system_error>
#include <unordered_map>

namespace fs = std::filesystem;

namespace radmake {

std::string fnv1a64(const std::vector<uint8_t>& data) {
    uint64_t hash = 14695981039346656037ull;
    for (uint8_t b : data) {
        hash ^= static_cast<uint64_t>(b);
        hash *= 1099511628211ull;
    }
    static const char* hex = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[i] = hex[hash & 0xF];
        hash >>= 4;
    }
    return out;
}

std::string fnv1a64(const std::string& data) {
    std::vector<uint8_t> bytes(data.begin(), data.end());
    return fnv1a64(bytes);
}

std::string hashString(const std::string& s) {
    return fnv1a64(s);
}

std::string hashFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    // Stream in chunks to handle large files.
    uint64_t hash = 14695981039346656037ull;
    char buf[16384];
    while (f.good()) {
        f.read(buf, sizeof(buf));
        std::streamsize n = f.gcount();
        if (n <= 0) break;
        for (std::streamsize i = 0; i < n; ++i) {
            hash ^= static_cast<uint8_t>(buf[i]);
            hash *= 1099511628211ull;
        }
    }
    // An empty readable file still has a valid hash (distinct from unreadable).
    static const char* hex = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[i] = hex[hash & 0xF];
        hash >>= 4;
    }
    return out;
}

std::string hashCombine(const std::vector<std::string>& parts) {
    // Hash the concatenation with length prefixes to avoid ambiguity.
    std::string combined;
    for (const auto& p : parts) {
        combined += std::to_string(p.size());
        combined += ":";
        combined += p;
        combined += ";";
    }
    return fnv1a64(combined);
}

std::string normalizePath(const std::string& path) {
    if (path.empty()) return path;
    std::string p = path;
    // Normalize separators to forward slash.
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    // Collapse repeated slashes.
    std::string out;
    out.reserve(p.size());
    bool lastSlash = false;
    for (size_t i = 0; i < p.size(); ++i) {
        char c = p[i];
        if (c == '/') {
            if (!lastSlash) out.push_back(c);
            lastSlash = true;
        } else {
            out.push_back(c);
            lastSlash = false;
        }
    }
    // Lowercase on Windows for stable comparisons.
#ifdef _WIN32
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
    // Trim trailing slash (except root-like).
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

bool pathExists(const std::string& path) {
    std::error_code ec;
    return fs::exists(fs::path(path), ec);
}

bool isRegularFile(const std::string& path) {
    std::error_code ec;
    return fs::is_regular_file(fs::path(path), ec);
}

bool isDirectory(const std::string& path) {
    std::error_code ec;
    return fs::is_directory(fs::path(path), ec);
}

int64_t fileSize(const std::string& path) {
    std::error_code ec;
    auto sz = fs::file_size(fs::path(path), ec);
    if (ec) return -1;
    return static_cast<int64_t>(sz);
}

bool ensureParentDir(const std::string& filePath) {
    std::error_code ec;
    fs::path p(filePath);
    fs::path parent = p.parent_path();
    if (parent.empty()) return true;
    fs::create_directories(parent, ec);
    return !ec;
}

bool readFileToString(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

bool writeStringToFile(const std::string& path, const std::string& content) {
    ensureParentDir(path);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    return f.good();
}

std::string currentDir() {
    std::error_code ec;
    auto p = fs::current_path(ec);
    if (ec) return ".";
    return p.string();
}

std::string joinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    fs::path p = fs::path(a) / fs::path(b);
    return p.string();
}

static bool matchGlobComponent(const std::string& pat, const std::string& str) {
    // Simple wildcard match: * and ?
    size_t p = 0, s = 0, star = std::string::npos, match = 0;
    while (s < str.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == str[s])) {
            ++p; ++s;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            match = s;
        } else if (star != std::string::npos) {
            p = star + 1;
            s = ++match;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

std::vector<std::string> globFiles(const std::string& pattern) {
    std::vector<std::string> results;
    std::string norm = pattern;
    for (char& c : norm) if (c == '\\') c = '/';

    // Split into base dir (literal prefix) and remainder pattern.
    size_t firstWild = norm.find_first_of("*?");
    if (firstWild == std::string::npos) {
        // No wildcard: just return if exists.
        if (pathExists(norm)) results.push_back(norm);
        return results;
    }
    size_t slashBefore = norm.rfind('/', firstWild);
    std::string baseDir = (slashBefore == std::string::npos) ? "." : norm.substr(0, slashBefore);
    std::string rem = (slashBefore == std::string::npos) ? norm : norm.substr(slashBefore + 1);

    // Handle "**/" prefix for recursive match.
    bool recursive = false;
    std::string filePat = rem;
    if (rem.rfind("**/", 0) == 0) {
        recursive = true;
        filePat = rem.substr(3);
    } else if (rem == "**") {
        recursive = true;
        filePat = "*";
    }

    std::error_code ec;
    if (recursive) {
        for (auto it = fs::recursive_directory_iterator(fs::path(baseDir), ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) break;
            if (!it->is_regular_file(ec)) continue;
            std::string name = it->path().filename().string();
            if (matchGlobComponent(filePat, name)) {
                results.push_back(it->path().generic_string());
            }
        }
    } else {
        for (auto it = fs::directory_iterator(fs::path(baseDir), ec);
             it != fs::directory_iterator(); it.increment(ec)) {
            if (ec) break;
            if (!it->is_regular_file(ec)) continue;
            std::string name = it->path().filename().string();
            if (matchGlobComponent(filePat, name)) {
                results.push_back(it->path().generic_string());
            }
        }
    }

    std::sort(results.begin(), results.end());
    results.erase(std::unique(results.begin(), results.end()), results.end());
    return results;
}

std::string firstCommandToken(const std::string& command) {
    size_t i = 0;
    while (i < command.size() && std::isspace(static_cast<unsigned char>(command[i]))) ++i;
    if (i >= command.size()) return "";
    std::string tok;
    char quote = 0;
    if (command[i] == '"' || command[i] == '\'') quote = command[i++];
    while (i < command.size()) {
        char c = command[i];
        if (quote) {
            if (c == quote) break;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            break;
        }
        tok.push_back(c);
        ++i;
    }
    return tok;
}

std::string shellInnerCommand(const std::string& command) {
    std::string sh = firstCommandToken(command);
    std::string low = sh;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    bool isCmd = (low == "cmd" || low == "cmd.exe");
    bool isSh = (low == "sh" || low == "sh.exe" || low == "bash" || low == "bash.exe" ||
                 low == "dash" || low == "zsh");
    if (!isCmd && !isSh) return "";

    size_t i = 0;
    while (i < command.size() && std::isspace(static_cast<unsigned char>(command[i]))) ++i;
    i += sh.size();
    while (i < command.size() && std::isspace(static_cast<unsigned char>(command[i]))) ++i;
    // Extract the shell's command flag token.
    size_t flagStart = i;
    while (i < command.size() && !std::isspace(static_cast<unsigned char>(command[i]))) ++i;
    std::string flag = command.substr(flagStart, i - flagStart);
    bool hasFlag = false;
    if (isCmd && (flag == "/c" || flag == "/C")) hasFlag = true;
    if (isSh && flag == "-c") hasFlag = true;
    if (!hasFlag) return "";

    while (i < command.size() && std::isspace(static_cast<unsigned char>(command[i]))) ++i;
    std::string inner = command.substr(i);
    // Strip one pair of surrounding quotes around the whole inner command.
    if (inner.size() >= 2 &&
        ((inner.front() == '"' && inner.back() == '"') ||
         (inner.front() == '\'' && inner.back() == '\''))) {
        inner = inner.substr(1, inner.size() - 2);
    }
    return inner;
}

static std::string getEnvValue(const char* name) {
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

std::string resolveExecutable(const std::string& token) {
    if (token.empty()) return "";
    std::error_code ec;
    auto tryFile = [&](const fs::path& p) -> std::string {
        if (fs::is_regular_file(p, ec) && !ec) {
            auto abs = fs::absolute(p, ec);
            return ec ? "" : abs.generic_string();
        }
        return "";
    };

    if (token.find('/') != std::string::npos || token.find('\\') != std::string::npos) {
        return tryFile(fs::path(token));
    }

    std::string paths = getEnvValue("PATH");
    if (paths.empty()) return "";
#ifdef _WIN32
    const char pathSep = ';';
    std::vector<std::string> exts = {""};
    std::string pe = getEnvValue("PATHEXT");
    if (pe.empty()) pe = ".COM;.EXE;.BAT;.CMD";
    size_t es = 0;
    while (es <= pe.size()) {
        size_t ep = pe.find(';', es);
        std::string e = pe.substr(es, ep == std::string::npos ? std::string::npos : ep - es);
        if (!e.empty()) {
            for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            exts.push_back(e);
        }
        if (ep == std::string::npos) break;
        es = ep + 1;
    }
#else
    const char pathSep = ':';
    std::vector<std::string> exts = {""};
#endif

    size_t start = 0;
    while (start <= paths.size()) {
        size_t pos = paths.find(pathSep, start);
        std::string dir = paths.substr(start, pos == std::string::npos ? std::string::npos : pos - start);
        if (dir.size() >= 2 && ((dir.front() == '"' && dir.back() == '"') ||
                                (dir.front() == '\'' && dir.back() == '\''))) {
            dir = dir.substr(1, dir.size() - 2);
        }
        if (!dir.empty()) {
            for (const auto& ext : exts) {
                std::string found = tryFile(fs::path(dir) / (token + ext));
                if (!found.empty()) return found;
            }
        }
        if (pos == std::string::npos) break;
        start = pos + 1;
    }
    return "";
}

static std::string hashToolBinary(const std::string& resolved) {
    static std::mutex m;
    static std::unordered_map<std::string, std::string> cache;
    std::string key = normalizePath(resolved);
    std::error_code ec;
    auto sz = fs::file_size(resolved, ec);
    auto mt = fs::last_write_time(resolved, ec);
    std::string stamp = ec ? "" : (std::to_string(sz) + ":" + std::to_string(mt.time_since_epoch().count()));
    if (stamp.empty()) return "";

    {
        std::lock_guard<std::mutex> lock(m);
        auto it = cache.find(key);
        if (it != cache.end() && it->second.substr(0, stamp.size() + 1) == stamp + "|") {
            return it->second.substr(stamp.size() + 1);
        }
    }
    std::string h = hashFile(resolved);
    if (h.empty()) return "";
    {
        std::lock_guard<std::mutex> lock(m);
        cache[key] = stamp + "|" + h;
    }
    return h;
}

std::string toolBinaryHash(const std::string& command) {
    // Fold resolved tool executable paths and binary hashes into the action key.
    if (command.empty()) return "";
    std::vector<std::string> parts;
    auto addTool = [&](const std::string& cmd) {
        std::string tok = firstCommandToken(cmd);
        if (tok.empty()) return;
        std::string resolved = resolveExecutable(tok);
        if (resolved.empty()) {
            parts.push_back("tool:" + normalizePath(tok) + "=UNRESOLVED");
        } else {
            std::string h = hashToolBinary(resolved);
            parts.push_back("tool:" + normalizePath(resolved) + "=" + (h.empty() ? "UNREADABLE" : h));
        }
    };

    addTool(command);
    std::string inner = shellInnerCommand(command);
    if (!inner.empty()) addTool(inner);
    return parts.empty() ? "" : hashCombine(parts);
}

} // namespace radmake
