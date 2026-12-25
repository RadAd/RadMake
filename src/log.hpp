#pragma once

#include <iostream>
#include <mutex>
#include <string>
#include <vector>
#include <utility>

namespace radmake {

enum class LogFormat { Text, Json };

class Logger {
public:
    explicit Logger(LogFormat fmt = LogFormat::Text, bool verbose = false);

    void info(const std::string& msg);
    void warn(const std::string& msg);
    void error(const std::string& msg);
    void verbose(const std::string& msg);

    // Structured event for machine-readable logs.
    // fields: list of (key, value) pairs (values are JSON-escaped strings/numbers/literals).
    void event(const std::string& type, const std::vector<std::pair<std::string, std::string>>& fields);

    LogFormat format() const { return fmt_; }
    bool isVerbose() const { return verbose_; }
    bool color() const { return color_; }

    static std::string jsonEscape(const std::string& s);
    static std::string jsonString(const std::string& s);

private:
    LogFormat fmt_;
    bool verbose_;
    bool color_ = false;
    std::mutex mu_;
};

} // namespace radmake
