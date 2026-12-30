#pragma once

#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

namespace sph {

struct ToolchainCheck {
    std::string category;
    std::string name;
    std::string details;
    bool isHealthy = false;
    bool isOptional = false;
};

class Doctor {
public:
    Doctor() = default;

    // Runs all system and toolchain checks
    [[nodiscard]] std::vector<ToolchainCheck> runChecks(
        const std::optional<std::filesystem::path>& explicitConfigPath = std::nullopt) const;

    // Formats and prints doctor report to out stream
    // Returns 0 if all required toolchains are healthy, 1 if any required check failed
    int report(std::ostream& out,
               const std::optional<std::filesystem::path>& explicitConfigPath = std::nullopt) const;

private:
    static bool findTool(const std::string& tool, std::string& versionOut);
    static bool checkSystemLibrary(const std::string& dllName);
};

} // namespace sph

