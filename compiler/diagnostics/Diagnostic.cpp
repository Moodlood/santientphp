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
        {"E0382", "borrow", "Use or borrow of moved value",
         "A non-Copy value was used or borrowed after ownership was moved elsewhere. Clone/borrow before moving or restructure value ownership."},
        {"E0400", "safety", "Unsafe operation outside 'unsafe' block",
         "Raw pointer casts, raw pointer dereferences, or unchecked FFI pointer operations must be enclosed inside an explicit `unsafe { ... }` block."},
        {"E0502", "borrow", "Conflicting mutable and immutable borrow",
         "A variable cannot be borrowed mutably while another mutable or immutable borrow is still live. Narrow the lifetime scope of the conflicting borrow."},
        {"E0506", "borrow", "Assignment to borrowed variable",
         "A binding cannot be overwritten or mutated directly while an active reference borrows from it."},
        {"E0597", "lifetime", "Borrowed value does not live long enough",
         "A reference to a local variable cannot outlive its declaring scope or be returned from its function."},
        {"W0001", "warning", "Use of deprecated API or construct",
         "The referenced method or construct has been superseded and may be removed in a future release."},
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

