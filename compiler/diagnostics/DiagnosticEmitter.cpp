#include "DiagnosticEmitter.hpp"
#include <cstdlib>
#include <cstdio>
#include <iostream>
#include <sstream>
#if defined(_WIN32)
#include <io.h>
#elif !defined(__EMSCRIPTEN__)
#include <unistd.h>
#endif

namespace sph {

DiagnosticEmitter::DiagnosticEmitter(const SourceManager& sourceManager, std::ostream* outStream)
    : m_sourceManager(sourceManager), m_outStream(outStream ? outStream : &std::cerr) {}

void DiagnosticEmitter::emit(const Diagnostic& diagnostic) {
    m_diagnostics.push_back(diagnostic);
    if (diagnostic.severity == DiagnosticSeverity::Error) {
        ++m_errorCount;
    } else if (diagnostic.severity == DiagnosticSeverity::Warning) {
        ++m_warningCount;
    }

    if (m_outStream) {
        if (m_format == DiagnosticFormat::Json) {
            *m_outStream << formatJson(diagnostic) << "\n";
        } else {
            *m_outStream << format(diagnostic) << "\n";
        }
    }
}

namespace {

std::string jsonEscapeDiag(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

} // namespace

std::string DiagnosticEmitter::formatJson(const Diagnostic& diagnostic) const {
    const SourceFile* file = m_sourceManager.getFile(diagnostic.span.start.fileId);
    std::string filename = file ? file->getFilename() : "<unknown>";
    std::ostringstream ss;
    ss << "{"
       << "\"severity\":\"" << diagnosticSeverityToString(diagnostic.severity) << "\","
       << "\"code\":\"" << jsonEscapeDiag(diagnostic.code) << "\","
       << "\"message\":\"" << jsonEscapeDiag(diagnostic.message) << "\","
       << "\"file\":\"" << jsonEscapeDiag(filename) << "\","
       << "\"span\":{"
       << "\"start\":{\"line\":" << diagnostic.span.start.line << ",\"column\":" << diagnostic.span.start.column << "},"
       << "\"end\":{\"line\":" << diagnostic.span.end.line << ",\"column\":" << diagnostic.span.end.column << "}"
       << "}";
    if (!diagnostic.hint.empty()) {
        ss << ",\"hint\":\"" << jsonEscapeDiag(diagnostic.hint) << "\"";
    }
    if (!diagnostic.fixes.empty()) {
        ss << ",\"fixes\":[";
        for (size_t i = 0; i < diagnostic.fixes.size(); ++i) {
            const auto& fx = diagnostic.fixes[i];
            if (i > 0) ss << ",";
            ss << "{\"description\":\"" << jsonEscapeDiag(fx.description) << "\","
               << "\"replacement\":\"" << jsonEscapeDiag(fx.replacementText) << "\"}";
        }
        ss << "]";
    }
    ss << "}";
    return ss.str();
}

std::string DiagnosticEmitter::formatAllJson() const {
    std::ostringstream ss;
    ss << "[";
    for (size_t i = 0; i < m_diagnostics.size(); ++i) {
        if (i > 0) ss << ",";
        ss << formatJson(m_diagnostics[i]);
    }
    ss << "]";
    return ss.str();
}

std::string DiagnosticEmitter::format(const Diagnostic& diagnostic) const {
    std::ostringstream ss;

    bool emitAnsi = false;
    if (m_colorEnabled && m_outStream == &std::cerr) {
        const char* noColor = std::getenv("NO_COLOR");
        if (!noColor || noColor[0] == '\0') {
#if defined(_WIN32)
            emitAnsi = (_isatty(_fileno(stderr)) != 0);
#elif !defined(__EMSCRIPTEN__)
            emitAnsi = (isatty(fileno(stderr)) != 0);
#endif
        }
    }

    const char* sevColor = "";
    const char* resetColor = emitAnsi ? "\033[0m" : "";
    const char* boldColor = emitAnsi ? "\033[1m" : "";
    if (emitAnsi) {
        switch (diagnostic.severity) {
            case DiagnosticSeverity::Error: sevColor = "\033[1;31m"; break;
            case DiagnosticSeverity::Warning: sevColor = "\033[1;33m"; break;
            case DiagnosticSeverity::Note: sevColor = "\033[1;36m"; break;
        }
    }

    const SourceFile* file = m_sourceManager.getFile(diagnostic.span.start.fileId);
    std::string filename = file ? file->getFilename() : "<unknown>";
    uint32_t line = diagnostic.span.start.line;
    uint32_t col = diagnostic.span.start.column;

    ss << boldColor << filename << ":" << line << ":" << col << ": " << resetColor
       << sevColor << diagnosticSeverityToString(diagnostic.severity);
    if (!diagnostic.code.empty()) {
        ss << "[" << diagnostic.code << "]";
    }
    ss << resetColor << ": " << diagnostic.message;

    if (m_showSourceContext && file && line > 0) {
        std::string_view lineContent = file->getLineContent(line);
        if (!lineContent.empty()) {
            ss << "\n    " << lineContent << "\n    ";

            // Add spaces up to column (1-based)
            uint32_t prefixSpaces = (col > 0) ? (col - 1) : 0;
            // Handle tabs in source line cleanly by matching their width
            for (uint32_t i = 0; i < prefixSpaces && i < lineContent.size(); ++i) {
                if (lineContent[i] == '\t') {
                    ss << '\t';
                } else {
                    ss << ' ';
                }
            }

            // Determine caret span length
            uint32_t caretCount = 1;
            if (diagnostic.span.end.line == line && diagnostic.span.end.column >= col) {
                caretCount = (diagnostic.span.end.column - col);
                if (caretCount == 0) caretCount = 1;
            }

            for (uint32_t i = 0; i < caretCount; ++i) {
                ss << '^';
            }
        }
    }

    if (m_showSourceContext) {
        for (const auto& rel : diagnostic.relatedSpans) {
            const SourceFile* relFile = m_sourceManager.getFile(rel.span.start.fileId);
            uint32_t rLine = rel.span.start.line;
            uint32_t rCol = rel.span.start.column;
            if (relFile && rLine > 0) {
                std::string_view rLineContent = relFile->getLineContent(rLine);
                if (!rLineContent.empty()) {
                    ss << "\n    " << rLineContent << "\n    ";
                    uint32_t prefixSpaces = (rCol > 0) ? (rCol - 1) : 0;
                    for (uint32_t i = 0; i < prefixSpaces && i < rLineContent.size(); ++i) {
                        ss << (rLineContent[i] == '\t' ? '\t' : ' ');
                    }
                    uint32_t caretCount = 1;
                    if (rel.span.end.line == rLine && rel.span.end.column >= rCol) {
                        caretCount = (rel.span.end.column - rCol);
                        if (caretCount == 0) caretCount = 1;
                    }
                    for (uint32_t i = 0; i < caretCount; ++i) {
                        ss << '-';
                    }
                    if (!rel.label.empty()) {
                        ss << " " << rel.label;
                    }
                }
            }
        }
    }

    if (!diagnostic.hint.empty()) {
        ss << "\n    = help: " << diagnostic.hint;
    }

    return ss.str();
}

} // namespace sph

