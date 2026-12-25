#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace radmake {

// FNV-1a 64-bit hash, hex-encoded. Stable across platforms/runs.
std::string fnv1a64(const std::string& data);
std::string fnv1a64(const std::vector<uint8_t>& data);

// Hash a file's contents. Returns empty string if the file cannot be read.
std::string hashFile(const std::string& path);

// Hash a string value (convenience).
std::string hashString(const std::string& s);

// Combine multiple hash strings into one deterministic hash.
std::string hashCombine(const std::vector<std::string>& parts);

// Normalize a path for stable hashing/comparison (forward slashes, lowercased on Windows).
std::string normalizePath(const std::string& path);

// Returns true if path exists (file or dir).
bool pathExists(const std::string& path);

// Returns true if path is a regular file.
bool isRegularFile(const std::string& path);

// Returns true if path is a directory.
bool isDirectory(const std::string& path);

// Get file size, or -1 on error.
int64_t fileSize(const std::string& path);

// Ensure parent directory of a file path exists.
bool ensureParentDir(const std::string& filePath);

// Read entire file into string. Returns false on error.
bool readFileToString(const std::string& path, std::string& out);

// Write string to file (creates/truncates). Returns false on error.
bool writeStringToFile(const std::string& path, const std::string& content);

// List files matching a simple glob pattern (supports '*' and '?' in the filename
// component, and '**' for recursive directory match). Results are sorted.
std::vector<std::string> globFiles(const std::string& pattern);

// Current working directory.
std::string currentDir();

// Join paths.
std::string joinPath(const std::string& a, const std::string& b);

// First executable/token of a command line (respects quotes).
std::string firstCommandToken(const std::string& command);

// If `command` invokes a shell with a command string (cmd /C "...", sh -c '...'),
// return that inner command string; otherwise return "".
std::string shellInnerCommand(const std::string& command);

// Resolve a command token via PATH (or directly when it contains a path separator).
// Returns an absolute path, or "" if not found.
std::string resolveExecutable(const std::string& token);

// Stable hash contribution for the tool executable(s) a command invokes.
// Includes the resolved path and the binary's content hash, so tool upgrades
// or PATH changes that select a different tool invalidate the cache.
std::string toolBinaryHash(const std::string& command);

} // namespace radmake
