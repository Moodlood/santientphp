#pragma once

#include <chrono>
#include <string>
#include <vector>

namespace sph {

struct ProfileEvent {
    std::string name;
    double startUs = 0.0;
    double durationUs = 0.0;
    int depth = 0;
};

class CompileProfiler {
public:
    CompileProfiler();

    void startStage(const std::string& name);
    void endStage(const std::string& name);

    [[nodiscard]] const std::vector<ProfileEvent>& getEvents() const noexcept { return m_events; }
    [[nodiscard]] double getTotalDurationMs() const noexcept;

    [[nodiscard]] std::string formatSummary() const;
    [[nodiscard]] std::string formatChromeTraceJson() const;
    bool writeChromeTrace(const std::string& outPath) const;

private:
    using Clock = std::chrono::steady_clock;
    Clock::time_point m_origin;
    std::vector<std::pair<std::string, Clock::time_point>> m_active;
    std::vector<ProfileEvent> m_events;
};

class ScopedProfileStage {
public:
    ScopedProfileStage(CompileProfiler* profiler, std::string name)
        : m_profiler(profiler), m_name(std::move(name)) {
        if (m_profiler) m_profiler->startStage(m_name);
    }
    ~ScopedProfileStage() {
        if (m_profiler) m_profiler->endStage(m_name);
    }
    ScopedProfileStage(const ScopedProfileStage&) = delete;
    ScopedProfileStage& operator=(const ScopedProfileStage&) = delete;

private:
    CompileProfiler* m_profiler;
    std::string m_name;
};

} // namespace sph

