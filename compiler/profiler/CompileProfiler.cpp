#include "CompileProfiler.hpp"
#include "compiler/lsp/Json.hpp"
#include <fstream>
#include <iomanip>
#include <sstream>

namespace sph {

CompileProfiler::CompileProfiler()
    : m_origin(Clock::now()) {}

void CompileProfiler::startStage(const std::string& name) {
    m_active.emplace_back(name, Clock::now());
}

void CompileProfiler::endStage(const std::string& name) {
    auto now = Clock::now();
    for (size_t i = m_active.size(); i > 0; --i) {
        if (m_active[i - 1].first == name) {
            auto startTp = m_active[i - 1].second;
            int depth = static_cast<int>(i - 1);
            m_active.erase(m_active.begin() + static_cast<ptrdiff_t>(i - 1));
            double startUs = std::chrono::duration<double, std::micro>(startTp - m_origin).count();
            double durUs = std::chrono::duration<double, std::micro>(now - startTp).count();
            m_events.push_back(ProfileEvent{name, startUs, durUs, depth});
            return;
        }
    }
}

double CompileProfiler::getTotalDurationMs() const noexcept {
    double totalUs = 0.0;
    for (const auto& ev : m_events) {
        if (ev.depth == 0) totalUs += ev.durationUs;
    }
    if (totalUs == 0.0) {
        for (const auto& ev : m_events) totalUs += ev.durationUs;
    }
    return totalUs / 1000.0;
}

std::string CompileProfiler::formatSummary() const {
    std::ostringstream oss;
    double totalUs = getTotalDurationMs() * 1000.0;
    oss << "=== SantientPHP Compile Profile ===\n";
    for (const auto& ev : m_events) {
        double ms = ev.durationUs / 1000.0;
        double pct = (totalUs > 0.0) ? (ev.durationUs * 100.0 / totalUs) : 0.0;
        std::string label = std::string(static_cast<size_t>(ev.depth * 2), ' ') + ev.name;
        oss << "  " << std::left << std::setw(26) << label
            << std::right << std::setw(9) << std::fixed << std::setprecision(2) << ms << " ms"
            << " (" << std::setw(5) << std::setprecision(1) << pct << "%)\n";
    }
    oss << "  " << std::left << std::setw(26) << "Total"
        << std::right << std::setw(9) << std::fixed << std::setprecision(2) << (totalUs / 1000.0) << " ms\n";
    return oss.str();
}

std::string CompileProfiler::formatChromeTraceJson() const {
    lsp::JsonValue::Array arr;
    arr.push_back(lsp::JsonValue::Object{
        {"name", lsp::JsonValue("process_name")},
        {"ph", lsp::JsonValue("M")},
        {"pid", lsp::JsonValue(1)},
        {"tid", lsp::JsonValue(1)},
        {"args", lsp::JsonValue::Object{{"name", lsp::JsonValue("sphc")}}}
    });
    arr.push_back(lsp::JsonValue::Object{
        {"name", lsp::JsonValue("thread_name")},
        {"ph", lsp::JsonValue("M")},
        {"pid", lsp::JsonValue(1)},
        {"tid", lsp::JsonValue(1)},
        {"args", lsp::JsonValue::Object{{"name", lsp::JsonValue("CompilerPipeline")}}}
    });
    for (const auto& ev : m_events) {
        arr.push_back(lsp::JsonValue::Object{
            {"name", lsp::JsonValue(ev.name)},
            {"cat", lsp::JsonValue("compiler")},
            {"ph", lsp::JsonValue("X")},
            {"ts", lsp::JsonValue(ev.startUs)},
            {"dur", lsp::JsonValue(ev.durationUs)},
            {"pid", lsp::JsonValue(1)},
            {"tid", lsp::JsonValue(1)}
        });
    }
    lsp::JsonValue root = lsp::JsonValue::Object{
        {"traceEvents", lsp::JsonValue(std::move(arr))},
        {"displayTimeUnit", lsp::JsonValue("ms")}
    };
    return root.serialize();
}

bool CompileProfiler::writeChromeTrace(const std::string& outPath) const {
    std::ofstream ofs(outPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << formatChromeTraceJson();
    return ofs.good();
}

} // namespace sph

