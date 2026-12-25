#include "cache.hpp"
#include "hash.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

namespace fs = std::filesystem;

namespace radmake {

Cache::Cache(const std::string& rootDir, bool enabled)
    : root_(rootDir), enabled_(enabled) {}

std::string Cache::keyDir(const std::string& key) const {
    // Split key to avoid huge single directories.
    if (key.size() < 4) return joinPath(root_, key);
    return joinPath(joinPath(root_, key.substr(0, 2)), key.substr(2));
}

bool Cache::restore(const std::string& key,
                    const std::vector<std::string>& outputs,
                    std::string* detail) {
    if (!enabled_) return false;
    if (key.empty()) return false;
    std::string dir = keyDir(key);
    if (!pathExists(dir)) {
        if (detail) *detail = "cache miss (no entry)";
        return false;
    }

    // Manifest lists output files stored as blobs.
    std::string manifestPath = joinPath(dir, "manifest.txt");
    std::string manifest;
    if (!readFileToString(manifestPath, manifest)) {
        if (detail) *detail = "cache miss (no manifest)";
        return false;
    }

    // Verify all requested outputs exist in manifest.
    // Manifest format: <normalized-name>\t<blob-name>\n
    std::map<std::string, std::string> blobs;
    std::istringstream iss(manifest);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string name = line.substr(0, tab);
        std::string blob = line.substr(tab + 1);
        blobs[name] = blob;
    }

    for (const auto& out : outputs) {
        std::string norm = normalizePath(out);
        // Match by basename-normalized key stored below.
        std::string base = std::filesystem::path(out).filename().generic_string();
        std::string keyName = normalizePath(base);
        // Prefer exact normalized full path match, else basename.
        if (blobs.find(norm) == blobs.end() && blobs.find(keyName) == blobs.end()) {
            // Also try the raw out
            if (blobs.find(out) == blobs.end()) {
                if (detail) *detail = "cache miss (output not in entry): " + out;
                return false;
            }
        }
    }

    // Restore.
    for (const auto& out : outputs) {
        std::string norm = normalizePath(out);
        std::string base = std::filesystem::path(out).filename().generic_string();
        std::string keyName = normalizePath(base);
        std::string blobName;
        if (blobs.count(norm)) blobName = blobs[norm];
        else if (blobs.count(keyName)) blobName = blobs[keyName];
        else if (blobs.count(out)) blobName = blobs[out];
        else continue;

        if (blobName == "@dir") {
            std::error_code ec;
            fs::create_directories(fs::path(out), ec);
            if (ec && !fs::is_directory(fs::path(out), ec)) {
                if (detail) *detail = "cache restore mkdir failed: " + ec.message();
                return false;
            }
            continue;
        }

        std::string blobPath = joinPath(dir, blobName);
        if (!isRegularFile(blobPath)) {
            if (detail) *detail = "cache miss (missing blob for " + out + ")";
            return false;
        }
        ensureParentDir(out);
        std::error_code ec;
        fs::copy_file(fs::path(blobPath), fs::path(out), fs::copy_options::overwrite_existing, ec);
        if (ec) {
            if (detail) *detail = "cache restore copy failed: " + ec.message();
            return false;
        }
    }

    if (detail) *detail = "cache hit";
    return true;
}

bool Cache::store(const std::string& key,
                  const std::vector<std::string>& outputs,
                  std::string* detail) {
    if (!enabled_) return false;
    if (key.empty()) return false;
    if (outputs.empty()) return false; // nothing to cache for phony/no-output tasks

    std::string dir = keyDir(key);
    std::error_code ec;
    fs::create_directories(fs::path(dir), ec);
    if (ec) {
        if (detail) *detail = "cache store mkdir failed: " + ec.message();
        return false;
    }

    std::ostringstream manifest;
    int idx = 0;
    for (const auto& out : outputs) {
        if (isDirectory(out)) {
            // Directory outputs are satisfied by existence; nothing to blob-copy.
            manifest << normalizePath(out) << "\t@dir\n";
            continue;
        }
        if (!isRegularFile(out)) {
            if (detail) *detail = "cache store skipped (output missing): " + out;
            return false;
        }
        std::string base = std::filesystem::path(out).filename().generic_string();
        // Blob name includes index to avoid collisions.
        std::string blobName = std::to_string(idx++) + "_" + base;
        std::string blobPath = joinPath(dir, blobName);
        fs::copy_file(fs::path(out), fs::path(blobPath), fs::copy_options::overwrite_existing, ec);
        if (ec) {
            if (detail) *detail = "cache store copy failed: " + ec.message();
            return false;
        }
        // Write both normalized full path and basename keys for flexible restore.
        manifest << normalizePath(out) << "\t" << blobName << "\n";
        manifest << normalizePath(base) << "\t" << blobName << "\n";
    }

    if (!writeStringToFile(joinPath(dir, "manifest.txt"), manifest.str())) {
        if (detail) *detail = "cache store manifest write failed";
        return false;
    }
    if (detail) *detail = "stored";
    return true;
}

} // namespace radmake
