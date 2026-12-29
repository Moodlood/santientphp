#pragma once

#include "compiler/lsp/Json.hpp"
#include <iosfwd>
#include <map>
#include <string>
#include <vector>

namespace sph::dap {

struct BreakpointSpec {
    std::string sourcePath;
    int line = 0;
    std::string condition;
    std::string hitCondition;
};

class DapServer {
public:
    DapServer();
    ~DapServer();

    int run(std::istream& in, std::ostream& out);

    // Handle a single JSON DAP packet and write zero or more response/event payloads
    std::vector<std::string> handlePacket(const std::string& rawJson);

    [[nodiscard]] bool isInitialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool isExitRequested() const noexcept { return m_exitRequested; }
    [[nodiscard]] const std::map<std::string, std::vector<int>>& getBreakpoints() const noexcept {
        return m_breakpoints;
    }
    void setCompilerPath(const std::string& path) { m_compilerPath = path; }

private:
    lsp::JsonValue makeResponse(int seq, const std::string& command, bool success,
                                const lsp::JsonValue& body, const std::string& message = "");
    lsp::JsonValue makeEvent(const std::string& event, const lsp::JsonValue& body);

    [[nodiscard]] std::string resolveCompilerPath(const std::string& overridePath) const;
    bool spawnGdbMi(const std::string& executablePath, const std::vector<std::string>& args);
    std::string sendMiCommand(const std::string& miCmd, uint32_t timeoutMs = 5000);
    std::string runMiExecAndWait(const std::string& miCmd, uint32_t timeoutMs = 15000);
    std::string readMiUntil(bool waitForStop, uint32_t timeoutMs);
    void handleMiStopOutput(const std::string& miOut, std::vector<std::string>& replies);
    lsp::JsonValue applyFileBreakpoints(const std::string& srcPath, const std::vector<BreakpointSpec>& specs);
    void stopGdb();
    int createCompoundVarRef(int frameId, const std::string& expr);
    void clearCompoundRefs();

    struct CompoundVarRef {
        int frameId = 0;
        std::string miVarObj;
    };

    int m_seq = 1;
    int m_nextCompoundRef = 100000;
    std::map<int, CompoundVarRef> m_compoundRefs;
    bool m_initialized = false;
    bool m_exitRequested = false;
    bool m_stopOnEntry = false;
    bool m_entryStopPending = false;
    std::string m_optLevel = "0";
    std::string m_compilerPath;
    std::string m_executablePath;
    std::map<std::string, std::vector<int>> m_breakpoints;
    std::map<std::string, std::vector<BreakpointSpec>> m_breakpointSpecs;
    std::map<std::string, std::vector<int>> m_gdbBpIdsByFile;

    struct MiPipeState;
    MiPipeState* m_mi = nullptr;
};

} // namespace sph::dap

