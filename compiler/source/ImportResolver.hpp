#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace sph {

class ImportResolver {
public:
    [[nodiscard]] static std::filesystem::path getExecutableDir();

    [[nodiscard]] static std::vector<std::filesystem::path> getStdlibSearchRoots(
        const std::filesystem::path& fromFile = {});

    [[nodiscard]] static std::optional<std::filesystem::path> resolveImportPath(
        const std::string& importPath,
        const std::filesystem::path& fromFile = {},
        const std::vector<std::filesystem::path>& extraIncludePaths = {});
};

} // namespace sph

