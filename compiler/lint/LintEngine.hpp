#pragma once

#include "compiler/ast/DeclAST.hpp"
#include "compiler/source/SourceLocation.hpp"
#include "compiler/source/SourceManager.hpp"
#include <string>
#include <vector>

namespace sph {

enum class LintSeverity {
    Warning,
    Error,
    Note
};

struct LintIssue {
    std::string code; // e.g. "L001"
    LintSeverity severity = LintSeverity::Warning;
    std::string message;
    std::string file;
    uint32_t line = 1;
    uint32_t column = 1;
    uint32_t endLine = 1;
    uint32_t endColumn = 1;
    std::string fixHint;
};

class LintEngine {
public:
    [[nodiscard]] std::vector<LintIssue> lintProgram(
        const ProgramAST& program,
        const SourceManager& sm,
        uint32_t fileId) const;

    [[nodiscard]] std::vector<LintIssue> lintSource(
        const std::string& filename,
        const std::string& code) const;

    [[nodiscard]] static std::string formatText(const std::vector<LintIssue>& issues);
    [[nodiscard]] static std::string formatJson(const std::vector<LintIssue>& issues);
    [[nodiscard]] static std::string formatSarif(const std::vector<LintIssue>& issues);
};

} // namespace sph
