#pragma once

#include "model.hpp"

#include <string>
#include <vector>

namespace radmake {

class Cache {
public:
    explicit Cache(const std::string& rootDir, bool enabled = true);

    // Returns true if a cached result exists for this key and was restored.
    // Restores output files into place.
    bool restore(const std::string& key,
                 const std::vector<std::string>& outputs,
                 std::string* detail = nullptr);

    // Store output files under the given key.
    bool store(const std::string& key,
               const std::vector<std::string>& outputs,
               std::string* detail = nullptr);

    std::string root() const { return root_; }
    bool enabled() const { return enabled_; }

private:
    std::string root_;
    bool enabled_ = true;

    std::string keyDir(const std::string& key) const;
};

} // namespace radmake
