#include "Diagnostic.hpp"

namespace sph {

const char* diagnosticSeverityToString(DiagnosticSeverity severity) noexcept {
    switch (severity) {
        case DiagnosticSeverity::Error:   return "error";
        case DiagnosticSeverity::Warning: return "warning";
        case DiagnosticSeverity::Note:    return "note";
    }
    return "unknown";
}

const DiagnosticCodeInfo* lookupDiagnosticCode(std::string_view code) noexcept {
    static const DiagnosticCodeInfo kTable[] = {
        {"E0001", "driver", "Internal or driver invocation failure",
         "The compiler driver encountered a fatal configuration or I/O condition. Verify input file paths, toolchain setup with `sphc doctor`, and CLI flags."},
        {"E0100", "lexer", "Lexical tokenization error",
         "Invalid UTF-8 byte sequence, unterminated string literal, or unexpected character encountered during lexing. Check quotes, escape sequences, and encoding."},
        {"E0200", "parser", "Syntax / grammar error",
         "The parser found an unexpected token or missing delimiter such as ';' or '}'. Verify matching braces and statement terminators."},
        {"E0300", "semantic", "Name resolution or semantic rule violation",
         "Referenced symbol, field, or module import could not be resolved cleanly, or an ownership/borrowing constraint was violated."},
        {"E0308", "typeck", "Mismatched types",
         "An expression's static type does not match the expected parameter, return, or binding type. Insert an explicit conversion (`as`) or align declared types."},
        {"E0400", "safety", "Unsafe operation outside 'unsafe' block",
         "Raw pointer casts, raw pointer dereferences, or unchecked FFI pointer operations must be enclosed inside an explicit `unsafe { ... }` block."},
        {"L001", "lint", "Unused local variable",
         "A local variable is declared but never read. Prefix its name with '_' or remove the unused binding."},
        {"L002", "lint", "Unreachable code after terminator",
         "Statements appear after an unconditional `return`, `break`, `continue`, or `throw` and will never execute."},
    };
    for (const auto& entry : kTable) {
        if (code == entry.code) {
            return &entry;
        }
    }
    return nullptr;
}

std::string formatDiagnosticExplanation(std::string_view code) {
    const DiagnosticCodeInfo* info = lookupDiagnosticCode(code);
    if (!info) return "";
    std::string out;
    out += std::string(info->code) + " [" + info->category + "] - " + info->title + "\n\n";
    out += info->explanation;
    out += "\n";
    return out;
}

} // namespace sph

