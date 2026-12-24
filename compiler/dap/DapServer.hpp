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

private:
    lsp::JsonValue makeResponse(int seq, const std::string& command, bool success,
                                const lsp::JsonValue& body, const std::string& message = "");
    lsp::JsonValue makeEvent(const std::string& event, const lsp::JsonValue& body);

    bool spawnGdbMi(const std::string& executablePath, const std::vector<std::string>& args);
    std::string sendMiCommand(const std::string& miCmd);
    void stopGdb();

    int m_seq = 1;
    bool m_initialized = false;
    bool m_exitRequested = false;
    bool m_stopOnEntry = false;
    std::string m_executablePath;
    std::map<std::string, std::vector<int>> m_breakpoints;

    struct MiPipeState;
    MiPipeState* m_mi = nullptr;
};

} // namespace sph::dap

