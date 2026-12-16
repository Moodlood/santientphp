#include "compiler/playground/PlaygroundEngine.hpp"
#include "compiler/Version.hpp"
#include <string>

#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

extern "C" {

EMSCRIPTEN_KEEPALIVE
const char* sph_playground_version() {
    return SPH_VERSION_STRING;
}

EMSCRIPTEN_KEEPALIVE
const char* sph_playground_run(const char* requestJson) {
    static std::string s_lastResult;
    if (!requestJson) {
        s_lastResult = R"({"compiled":false,"executed":false,"diagnostics":[{"line":1,"column":1,"severity":"error","code":"WASM001","message":"null request","formatted":"null request"}]})";
        return s_lastResult.c_str();
    }
    s_lastResult = sph::PlaygroundEngine::evaluateJson(requestJson);
    return s_lastResult.c_str();
}

} // extern "C"

