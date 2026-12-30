#pragma once

#include "compiler/optimizer/Pass.hpp"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sph {

struct IniConfig {
    std::filesystem::path loadedPath;
    std::optional<std::string> version;
    std::optional<std::string> defaultTarget;
    std::optional<OptimizationLevel> defaultOptimization;
    std::optional<bool> colorDiagnostics;
    std::optional<bool> showSourceContext;
    std::optional<std::string> runtimePath;
    std::vector<std::string> includePaths;
    std::optional<int64_t> arenaInitialBytes;
    std::optional<int64_t> memoryLimitBytes; // <= 0 means unlimited
    std::optional<bool> threadSafety;
    std::optional<bool> debugSymbols;
    std::optional<bool> verboseCodegen;
    std::optional<bool> allowUrlFopen;
    std::optional<std::string> runtimeSource;
    std::optional<bool> winhttpEnabled;
    std::optional<bool> winsqlite3Enabled;

    [[nodiscard]] static std::optional<IniConfig> parseString(std::string_view content,
                                                              std::string* outError = nullptr);
    [[nodiscard]] static std::optional<IniConfig> loadFromFile(const std::filesystem::path& path,
                                                               std::string* outError = nullptr);
    [[nodiscard]] static std::optional<std::filesystem::path> discoverDefaultPath(
        const std::filesystem::path& exeDir = {});
    [[nodiscard]] static std::optional<int64_t> parseByteSize(std::string_view raw);
    [[nodiscard]] static std::optional<bool> parseBool(std::string_view raw);
    [[nodiscard]] static std::optional<OptimizationLevel> parseOptLevel(std::string_view raw);
};

} // namespace sph

