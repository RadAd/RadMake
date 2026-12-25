#include "log.hpp"

#include <sstream>
#include <iomanip>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#endif

namespace radmake {

static const char* safeGetEnv(const char* name) {
#ifdef _WIN32
    static thread_local char buf[256];
    char* val = nullptr;
    size_t len = 0;
    if (_dupenv_s(&val, &len, name) != 0 || !val) return nullptr;
#ifdef _MSC_VER
    strncpy_s(buf, sizeof(buf), val, _TRUNCATE);
#else
    std::strncpy(buf, val, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
#endif
    std::free(val);
    return buf;
#else
    return std::getenv(name);
#endif
}

static bool detectColor() {
    if (safeGetEnv("NO_COLOR")) return false;
    const char* term = safeGetEnv("TERM");
    if (term && std::string(term) == "dumb") return false;
#ifdef _WIN32
    // Enable VT on stdout (where we print build output). Fall back to stderr.
    HANDLE handles[2] = { GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE) };
    bool ok = false;
    for (HANDLE h : handles) {
        if (h == INVALID_HANDLE_VALUE || h == nullptr) continue;
        DWORD mode = 0;
        if (!GetConsoleMode(h, &mode)) continue; // not a console (redirected)
        if (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) { ok = true; continue; }
        if (SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) { ok = true; continue; }
    }
    return ok;
#else
    return isatty(1) != 0;
#endif
}

Logger::Logger(LogFormat fmt, bool verbose) : fmt_(fmt), verbose_(verbose), color_(detectColor()) {}

std::string Logger::jsonEscape(const std::string& s) {
    std::ostringstream o;
    for (unsigned char c : s) {
        switch (c) {
            case '"':  o << "\\\""; break;
            case '\\': o << "\\\\"; break;
            case '\b': o << "\\b"; break;
            case '\f': o << "\\f"; break;
            case '\n': o << "\\n"; break;
            case '\r': o << "\\r"; break;
            case '\t': o << "\\t"; break;
            default:
                if (c < 0x20) {
                    o << "\\u" << std::hex << std::setw(4) << std::setfill('0') << (int)c
                      << std::dec;
                } else {
                    o << c;
                }
        }
    }
    return o.str();
}

std::string Logger::jsonString(const std::string& s) {
    return "\"" + jsonEscape(s) + "\"";
}

void Logger::info(const std::string& msg) {
    std::lock_guard<std::mutex> lock(mu_);
    if (fmt_ == LogFormat::Json) {
        std::cout << "{\"level\":\"info\",\"msg\":" << jsonString(msg) << "}" << std::endl;
    } else {
        std::cout << msg << std::endl;
    }
}

void Logger::warn(const std::string& msg) {
    std::lock_guard<std::mutex> lock(mu_);
    if (fmt_ == LogFormat::Json) {
        std::cerr << "{\"level\":\"warn\",\"msg\":" << jsonString(msg) << "}" << std::endl;
    } else {
        const char* y = color_ ? "\x1b[33m" : "";
        const char* b = color_ ? "\x1b[1m"  : "";
        const char* r = color_ ? "\x1b[0m"  : "";
        std::cerr << b << "radmake: " << y << "warning:" << r << " " << msg << std::endl;
    }
}

void Logger::error(const std::string& msg) {
    std::lock_guard<std::mutex> lock(mu_);
    if (fmt_ == LogFormat::Json) {
        std::cerr << "{\"level\":\"error\",\"msg\":" << jsonString(msg) << "}" << std::endl;
    } else {
        const char* red = color_ ? "\x1b[31m" : "";
        const char* b   = color_ ? "\x1b[1m"  : "";
        const char* r   = color_ ? "\x1b[0m"  : "";
        std::cerr << b << "radmake: " << red << "error:" << r << " " << msg << std::endl;
    }
}

void Logger::verbose(const std::string& msg) {
    if (!verbose_) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (fmt_ == LogFormat::Json) {
        std::cerr << "{\"level\":\"debug\",\"msg\":" << jsonString(msg) << "}" << std::endl;
    } else {
        const char* dim = color_ ? "\x1b[90m" : "";
        const char* r   = color_ ? "\x1b[0m"  : "";
        std::cerr << dim << "radmake: " << msg << r << std::endl;
    }
}

static std::string unquoteField(const std::string& v) {
    // Values may be JSON strings ("...") or literals (numbers/bools).
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        std::string out;
        out.reserve(v.size());
        for (size_t i = 1; i + 1 < v.size(); ++i) {
            char c = v[i];
            if (c == '\\' && i + 1 < v.size() - 1) {
                char n = v[++i];
                switch (n) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: out.push_back(n); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return out;
    }
    return v;
}

static std::string getField(const std::vector<std::pair<std::string, std::string>>& fields, const std::string& key) {
    for (const auto& kv : fields) if (kv.first == key) return unquoteField(kv.second);
    return {};
}

static std::string fmtDuration(const std::string& s) {
    if (s.empty()) return {};
    try {
        double d = std::stod(s);
        char buf[64];
        if (d < 0.1) std::snprintf(buf, sizeof(buf), "%.0fms", d * 1000.0);
        else if (d < 10.0) std::snprintf(buf, sizeof(buf), "%.2fs", d);
        else std::snprintf(buf, sizeof(buf), "%.1fs", d);
        return buf;
    } catch (...) {
        return s + "s";
    }
}

void Logger::event(const std::string& type, const std::vector<std::pair<std::string, std::string>>& fields) {
    std::lock_guard<std::mutex> lock(mu_);
    if (fmt_ == LogFormat::Json) {
        std::cout << "{\"event\":" << jsonString(type);
        for (const auto& kv : fields) {
            std::cout << "," << jsonString(kv.first) << ":" << kv.second;
        }
        std::cout << "}" << std::endl;
        return;
    }

    const char* reset = color_ ? "\x1b[0m" : "";
    const char* bold  = color_ ? "\x1b[1m" : "";
    const char* dim   = color_ ? "\x1b[2m" : "";
    const char* red   = color_ ? "\x1b[31m" : "";
    const char* green = color_ ? "\x1b[32m" : "";
    const char* yellow= color_ ? "\x1b[33m" : "";
    const char* cyan  = color_ ? "\x1b[36m" : "";

    std::string task = getField(fields, "task");
    std::string desc = getField(fields, "desc");
    std::string reason = getField(fields, "reason");
    std::string cmd = getField(fields, "command");
    std::string dur = fmtDuration(getField(fields, "duration_s"));
    std::string label = !desc.empty() ? desc : task;

    if (type == "done" || type == "ok") {
        std::cout << "  " << green << bold << "ok" << reset << "      " << label;
        if (!dur.empty()) std::cout << "  " << dim << dur << reset;
        std::cout << std::endl;
        return;
    }
    if (type == "cache") {
        std::cout << "  " << cyan << bold << "cache" << reset << "   " << label;
        std::cout << std::endl;
        return;
    }
    if (type == "fail") {
        std::cout << "  " << red << bold << "fail" << reset << "    " << label;
        if (!dur.empty()) std::cout << "  " << dim << dur << reset;
        std::cout << std::endl;
        std::string out = getField(fields, "output");
        if (!out.empty()) {
            // Indent output.
            std::istringstream iss(out);
            std::string line;
            while (std::getline(iss, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                std::cout << "          " << dim << line << reset << std::endl;
            }
        }
        return;
    }
    if (type == "run") {
        std::cout << "  " << yellow << bold << "run" << reset << "     " << label;
        if (verbose_) {
            if (!reason.empty()) std::cout << "  " << dim << "(" << reason << ")" << reset;
            if (!cmd.empty()) std::cout << "\n          " << dim << cmd << reset;
        }
        std::cout << std::endl;
        return;
    }
    if (type == "task" || type == "plan") {
        std::string status = getField(fields, "status");
        const char* sc = dim;
        std::string mark = "  ..    ";
        if (status == "up-to-date" || status == "up_to_date") { sc = dim; mark = "  skip  "; }
        else if (status == "phony") { sc = yellow; mark = "  run   "; }
        else if (status == "failed") { sc = red; mark = "  fail  "; }
        else { sc = yellow; mark = "  run   "; }
        std::cout << sc << mark << reset << label;
        if (!status.empty()) std::cout << "  " << dim << "[" << status << "]" << reset;
        if (!reason.empty()) std::cout << " " << dim << reason << reset;
        if (verbose_ && !cmd.empty()) std::cout << "\n          " << dim << cmd << reset;
        else if (!desc.empty() && verbose_) { /* name already implied */ }
        std::cout << std::endl;
        return;
    }

    // Fallback: compact key=value.
    std::string line = dim + std::string("[") + type + "]" + reset;
    for (const auto& kv : fields) {
        line += " " + kv.first + "=" + unquoteField(kv.second);
    }
    std::cout << line << std::endl;
}

} // namespace radmake
