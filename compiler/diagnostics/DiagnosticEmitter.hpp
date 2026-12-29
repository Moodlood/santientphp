#pragma once

#include "Diagnostic.hpp"
#include "compiler/source/SourceManager.hpp"
#include <iosfwd>
#include <string>
#include <vector>

namespace sph {

enum class DiagnosticFormat {
    Text,
    Json
};

class DiagnosticEmitter {
public:
    explicit DiagnosticEmitter(const SourceManager& sourceManager, std::ostream* outStream = nullptr);

    void setFormat(DiagnosticFormat fmt) noexcept { m_format = fmt; }
    [[nodiscard]] DiagnosticFormat getFormat() const noexcept { return m_format; }
    void setColorEnabled(bool enabled) noexcept { m_colorEnabled = enabled; }
    [[nodiscard]] bool isColorEnabled() const noexcept { return m_colorEnabled; }
    void setShowSourceContext(bool show) noexcept { m_showSourceContext = show; }
    [[nodiscard]] bool getShowSourceContext() const noexcept { return m_showSourceContext; }

    void emit(const Diagnostic& diagnostic);

    [[nodiscard]] std::string format(const Diagnostic& diagnostic) const;
    [[nodiscard]] std::string formatJson(const Diagnostic& diagnostic) const;
    [[nodiscard]] std::string formatAllJson() const;

    [[nodiscard]] uint32_t getErrorCount() const noexcept { return m_errorCount; }
    [[nodiscard]] uint32_t getWarningCount() const noexcept { return m_warningCount; }
    [[nodiscard]] bool hasErrors() const noexcept { return m_errorCount > 0; }
    [[nodiscard]] const std::vector<Diagnostic>& getDiagnostics() const noexcept { return m_diagnostics; }

    void resetCounts() noexcept {
        m_errorCount = 0;
        m_warningCount = 0;
        m_diagnostics.clear();
    }

private:
    const SourceManager& m_sourceManager;
    std::ostream* m_outStream;
    DiagnosticFormat m_format = DiagnosticFormat::Text;
    bool m_colorEnabled = false;
    bool m_showSourceContext = true;
    uint32_t m_errorCount = 0;
    uint32_t m_warningCount = 0;
    std::vector<Diagnostic> m_diagnostics;
};

} // namespace sph

