#include "compiler/config/IniConfig.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>

namespace sph {

namespace {

std::string_view trimView(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::string toLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string stripValueAndComment(std::string_view rawVal) {
    rawVal = trimView(rawVal);
    if (rawVal.empty()) return "";

    if (rawVal.front() == '"' || rawVal.front() == '\'') {
        char q = rawVal.front();
        std::string out;
        for (size_t i = 1; i < rawVal.size(); ++i) {
            char c = rawVal[i];
            if (c == '\\' && i + 1 < rawVal.size()) {
                out.push_back(rawVal[++i]);
                continue;
            }
            if (c == q) {
                break;
            }
            out.push_back(c);
        }
        return out;
    }

    size_t cut = std::string_view::npos;
    for (size_t i = 0; i < rawVal.size(); ++i) {
        if (rawVal[i] == ';' || rawVal[i] == '#') {
            cut = i;
            break;
        }
    }
    if (cut != std::string_view::npos) {
        rawVal = rawVal.substr(0, cut);
    }
    return std::string(trimView(rawVal));
}

void splitIncludePaths(std::string_view raw, std::vector<std::string>& out) {
    out.clear();
    size_t start = 0;
    while (start <= raw.size()) {
        size_t sep = raw.find_first_of(";:", start);
        if (sep != std::string_view::npos && raw[sep] == ':' &&
            sep == start + 1 && std::isalpha(static_cast<unsigned char>(raw[start])) &&
            sep + 1 < raw.size() && (raw[sep + 1] == '/' || raw[sep + 1] == '\\')) {
            // Windows drive prefix (e.g. C:\path); find next separator after drive colon
            sep = raw.find_first_of(';', sep + 1);
        }
        std::string_view part = (sep == std::string_view::npos)
                                    ? raw.substr(start)
                                    : raw.substr(start, sep - start);
        part = trimView(part);
        if (!part.empty()) {
            out.emplace_back(part);
        }
        if (sep == std::string_view::npos) break;
        start = sep + 1;
    }
}

} // namespace

std::optional<bool> IniConfig::parseBool(std::string_view raw) {
    std::string v = toLowerAscii(trimView(raw));
    if (v == "1" || v == "true" || v == "on" || v == "yes" || v == "enabled") return true;
    if (v == "0" || v == "false" || v == "off" || v == "no" || v == "disabled") return false;
    return std::nullopt;
}

std::optional<OptimizationLevel> IniConfig::parseOptLevel(std::string_view raw) {
    std::string v = toLowerAscii(trimView(raw));
    if (v == "0" || v == "o0" || v == "-o0") return OptimizationLevel::O0;
    if (v == "1" || v == "o1" || v == "-o1") return OptimizationLevel::O1;
    if (v == "2" || v == "o2" || v == "-o2") return OptimizationLevel::O2;
    if (v == "3" || v == "o3" || v == "-o3") return OptimizationLevel::O3;
    if (v == "s" || v == "os" || v == "-os") return OptimizationLevel::Os;
    if (v == "z" || v == "oz" || v == "-oz") return OptimizationLevel::Oz;
    return std::nullopt;
}

std::optional<int64_t> IniConfig::parseByteSize(std::string_view raw) {
    raw = trimView(raw);
    if (raw.empty()) return std::nullopt;

    std::string lower = toLowerAscii(raw);
    if (lower == "-1" || lower == "0" || lower == "unlimited" || lower == "none") {
        return int64_t{0};
    }
    if (raw.front() == '-') {
        return std::nullopt;
    }

    size_t pos = 0;
    uint64_t val = 0;
    while (pos < raw.size() && std::isdigit(static_cast<unsigned char>(raw[pos]))) {
        uint64_t digit = static_cast<uint64_t>(raw[pos] - '0');
        if (val > (static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) - digit) / 10ULL) {
            return std::nullopt;
        }
        val = val * 10ULL + digit;
        ++pos;
    }
    if (pos == 0) return std::nullopt;

    std::string suffix = toLowerAscii(trimView(raw.substr(pos)));
    uint64_t mult = 1ULL;
    if (suffix.empty() || suffix == "b") {
        mult = 1ULL;
    } else if (suffix == "k" || suffix == "kb" || suffix == "kib") {
        mult = 1024ULL;
    } else if (suffix == "m" || suffix == "mb" || suffix == "mib") {
        mult = 1024ULL * 1024ULL;
    } else if (suffix == "g" || suffix == "gb" || suffix == "gib") {
        mult = 1024ULL * 1024ULL * 1024ULL;
    } else {
        return std::nullopt;
    }

    if (val > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) / mult) {
        return std::nullopt;
    }
    return static_cast<int64_t>(val * mult);
}

std::optional<IniConfig> IniConfig::parseString(std::string_view content, std::string* outError) {
    IniConfig cfg;
    std::string section;
    size_t lineNo = 0;

    size_t cursor = 0;
    while (cursor <= content.size()) {
        size_t eol = content.find('\n', cursor);
        std::string_view line = (eol == std::string_view::npos)
                                    ? content.substr(cursor)
                                    : content.substr(cursor, eol - cursor);
        ++lineNo;
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (lineNo == 1 && line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line.remove_prefix(3);
        }

        std::string_view trimmed = trimView(line);
        if (!trimmed.empty() && trimmed.front() != ';' && trimmed.front() != '#') {
            if (trimmed.front() == '[') {
                size_t closeBracket = trimmed.find(']');
                if (closeBracket == std::string_view::npos) {
                    if (outError) {
                        *outError = "sph.ini:" + std::to_string(lineNo) + ": unterminated section header";
                    }
                    return std::nullopt;
                }
                section = toLowerAscii(trimView(trimmed.substr(1, closeBracket - 1)));
            } else {
                size_t eq = trimmed.find('=');
                if (eq == std::string_view::npos) {
                    if (outError) {
                        *outError = "sph.ini:" + std::to_string(lineNo) + ": expected key = value";
                    }
                    return std::nullopt;
                }
                std::string key = toLowerAscii(trimView(trimmed.substr(0, eq)));
                std::string val = stripValueAndComment(trimmed.substr(eq + 1));

                if (key == "version") {
                    cfg.version = val;
                } else if (key == "default_target") {
                    if (!val.empty()) cfg.defaultTarget = val;
                } else if (key == "default_optimization") {
                    auto opt = parseOptLevel(val);
                    if (!opt) {
                        if (outError) {
                            *outError = "sph.ini:" + std::to_string(lineNo) +
                                        ": invalid default_optimization '" + val + "'";
                        }
                        return std::nullopt;
                    }
                    cfg.defaultOptimization = *opt;
                } else if (key == "color_diagnostics") {
                    auto b = parseBool(val);
                    if (!b) {
                        if (outError) *outError = "sph.ini:" + std::to_string(lineNo) + ": invalid boolean '" + val + "' for color_diagnostics";
                        return std::nullopt;
                    }
                    cfg.colorDiagnostics = *b;
                } else if (key == "show_source_context") {
                    auto b = parseBool(val);
                    if (!b) {
                        if (outError) *outError = "sph.ini:" + std::to_string(lineNo) + ": invalid boolean '" + val + "' for show_source_context";
                        return std::nullopt;
                    }
                    cfg.showSourceContext = *b;
                } else if (key == "runtime_path") {
                    if (!val.empty()) cfg.runtimePath = val;
                } else if (key == "include_path") {
                    splitIncludePaths(val, cfg.includePaths);
                } else if (key == "arena_initial_mb") {
                    auto mb = parseByteSize(val);
                    if (!mb) {
                        if (outError) {
                            *outError = "sph.ini:" + std::to_string(lineNo) +
                                        ": invalid arena_initial_mb '" + val + "'";
                        }
                        return std::nullopt;
                    }
                    // Plain number without suffix in arena_initial_mb means MiB
                    bool hasAlpha = false;
                    for (unsigned char ch : val) {
                        if (std::isalpha(ch)) {
                            hasAlpha = true;
                            break;
                        }
                    }
                    if (!hasAlpha && *mb > 0) {
                        int64_t mib = *mb;
                        if (mib > std::numeric_limits<int64_t>::max() / (1024LL * 1024LL)) {
                            if (outError) *outError = "sph.ini:" + std::to_string(lineNo) + ": arena_initial_mb overflow";
                            return std::nullopt;
                        }
                        cfg.arenaInitialBytes = mib * 1024LL * 1024LL;
                    } else {
                        cfg.arenaInitialBytes = *mb;
                    }
                } else if (key == "memory_limit") {
                    auto lim = parseByteSize(val);
                    if (!lim) {
                        if (outError) {
                            *outError = "sph.ini:" + std::to_string(lineNo) +
                                        ": invalid memory_limit '" + val + "'";
                        }
                        return std::nullopt;
                    }
                    cfg.memoryLimitBytes = *lim;
                } else if (key == "thread_safety") {
                    auto b = parseBool(val);
                    if (!b) {
                        if (outError) *outError = "sph.ini:" + std::to_string(lineNo) + ": invalid boolean '" + val + "' for thread_safety";
                        return std::nullopt;
                    }
                    cfg.threadSafety = *b;
                } else if (key == "debug_symbols") {
                    auto b = parseBool(val);
                    if (!b) {
                        if (outError) *outError = "sph.ini:" + std::to_string(lineNo) + ": invalid boolean '" + val + "' for debug_symbols";
                        return std::nullopt;
                    }
                    cfg.debugSymbols = *b;
                } else if (key == "verbose_codegen") {
                    auto b = parseBool(val);
                    if (!b) {
                        if (outError) *outError = "sph.ini:" + std::to_string(lineNo) + ": invalid boolean '" + val + "' for verbose_codegen";
                        return std::nullopt;
                    }
                    cfg.verboseCodegen = *b;
                } else if (key == "allow_url_fopen") {
                    auto b = parseBool(val);
                    if (!b) {
                        if (outError) *outError = "sph.ini:" + std::to_string(lineNo) + ": invalid boolean '" + val + "' for allow_url_fopen";
                        return std::nullopt;
                    }
                    cfg.allowUrlFopen = *b;
                } else if (key == "runtime_source") {
                    cfg.runtimeSource = val;
                } else if (key == "winhttp_enabled") {
                    auto b = parseBool(val);
                    if (!b) {
                        if (outError) *outError = "sph.ini:" + std::to_string(lineNo) + ": invalid boolean '" + val + "' for winhttp_enabled";
                        return std::nullopt;
                    }
                    cfg.winhttpEnabled = *b;
                } else if (key == "winsqlite3_enabled") {
                    auto b = parseBool(val);
                    if (!b) {
                        if (outError) *outError = "sph.ini:" + std::to_string(lineNo) + ": invalid boolean '" + val + "' for winsqlite3_enabled";
                        return std::nullopt;
                    }
                    cfg.winsqlite3Enabled = *b;
                }
                (void)section;
            }
        }

        if (eol == std::string_view::npos) break;
        cursor = eol + 1;
    }

    return cfg;
}

std::optional<IniConfig> IniConfig::loadFromFile(const std::filesystem::path& path, std::string* outError) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || !std::filesystem::is_regular_file(path, ec)) {
        if (outError) *outError = "configuration file not found: " + path.string();
        return std::nullopt;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        if (outError) *outError = "cannot open configuration file: " + path.string();
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    auto parsed = parseString(ss.str(), outError);
    if (parsed) {
        parsed->loadedPath = path;
    }
    return parsed;
}

std::optional<std::filesystem::path> IniConfig::discoverDefaultPath(const std::filesystem::path& exeDir) {
    std::error_code ec;
    if (const char* envIni = std::getenv("SPH_INI_PATH")) {
        if (envIni[0] != '\0') {
            std::filesystem::path p(envIni);
            if (std::filesystem::exists(p, ec) && std::filesystem::is_regular_file(p, ec)) {
                return p;
            }
        }
    }

    std::vector<std::filesystem::path> candidates;
    candidates.emplace_back("sph.ini");
    if (!exeDir.empty()) {
        candidates.push_back(exeDir / "sph.ini");
        candidates.push_back(exeDir.parent_path() / "sph.ini");
        candidates.push_back(exeDir.parent_path() / "etc" / "santientphp" / "sph.ini");
    }
    if (const char* sphHome = std::getenv("SPH_HOME")) {
        if (sphHome[0] != '\0') {
            candidates.push_back(std::filesystem::path(sphHome) / "sph.ini");
        }
    }
#if !defined(_WIN32)
    candidates.emplace_back("/etc/santientphp/sph.ini");
#endif

    for (const auto& cand : candidates) {
        if (!cand.empty() && std::filesystem::exists(cand, ec) && std::filesystem::is_regular_file(cand, ec)) {
            return cand;
        }
    }
    return std::nullopt;
}

} // namespace sph

