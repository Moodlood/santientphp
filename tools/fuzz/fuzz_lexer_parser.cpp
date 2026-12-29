#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/lexer/Lexer.hpp"
#include "compiler/lsp/Json.hpp"
#include "compiler/manifest/Manifest.hpp"
#include "compiler/package/Lockfile.hpp"
#include "compiler/package/SemVer.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/source/SourceManager.hpp"
#include "runtime/core/core.h"
#include "runtime/net/websocket.h"
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size == 0 || size > 65536) return 0;

    std::string source(reinterpret_cast<const char*>(data), size);

    sph::SourceManager sm;
    uint32_t fileId = sm.addSource("fuzz_input.sph", source);
    std::ostringstream nullSink;
    sph::DiagnosticEmitter emitter(sm, &nullSink);

    // Lexer Fuzzing
    try {
        sph::Lexer lexer(fileId, sm, &emitter);
        std::vector<sph::Token> tokens;
        while (true) {
            auto tok = lexer.nextToken();
            tokens.push_back(tok);
            if (tok.is(sph::TokenKind::EndOfFile)) break;
            if (tokens.size() > 10000) break; // bounded
        }
    } catch (...) {
        // Must never crash on any arbitrary input
    }

    // Parser + Semantic Fuzzing
    try {
        sph::Parser parser(fileId, sm, &emitter);
        auto program = parser.parseProgram();
        if (program) {
            sph::SemanticAnalyzer analyzer(emitter);
            (void)analyzer.analyze(*program);
        }
    } catch (...) {
        // Must never crash on any arbitrary input
    }

    // LSP JSON Parser Fuzzing
    try {
        auto parsedJson = sph::lsp::JsonValue::parse(source);
        (void)parsedJson.serialize();
    } catch (...) {
        // Must never crash on any arbitrary input
    }

    // Lockfile, Manifest & SemVer Parser Fuzzing
    try {
        if (auto lf = sph::Lockfile::fromString(source)) {
            (void)lf->toString();
        }
        (void)sph::Manifest::fromString(source);
        (void)sph::SemVer::parse(source);
    } catch (...) {
        // Must never crash on any arbitrary input
    }

    // Protocol, Path Containment & Crypto Fuzzing
    int64_t parsedCl = -1;
    (void)sph_http_validate_request(source.c_str(), &parsedCl);
    if (size >= 2) {
        int64_t frameLen = static_cast<int64_t>(data[0]) | (static_cast<int64_t>(data[1]) << 8);
        if (size >= 6) {
            frameLen |= (static_cast<int64_t>(data[2]) << 24) | (static_cast<int64_t>(data[3]) << 32);
        }
        (void)sph_ws_validate_frame_header(data[0], data[1], frameLen, static_cast<int32_t>(size & 1U));
    }
    (void)sph_path_is_within_root("/tmp/sph_fuzz_root", source.c_str());
    (void)sph_path_resolve_within_root("/tmp/sph_fuzz_root", source.c_str());
    (void)sph_crypto_timingsafe_eq(source.c_str(), "fuzz_constant_time_token");

    return 0;
}

#ifndef LIBFUZZER_ENTRY
int main(int argc, char** argv) {
    if (argc > 1) {
        // Read from argument file
        std::string filename = argv[1];
        std::ifstream file(filename, std::ios::binary);
        if (file) {
            std::vector<uint8_t> buffer((std::istreambuf_iterator<char>(file)),
                                         std::istreambuf_iterator<char>());
            return LLVMFuzzerTestOneInput(buffer.data(), buffer.size());
        }
    }

    // Pseudo-random deterministic fuzz suite
    std::cout << "[Fuzz Harness] Running 5000 synthetic fuzz iterations (Lexer, Parser, Semantic, JSON, Protocol, Manifest)...\n";
    uint32_t seed = 0x12345678;
    for (int iter = 0; iter < 5000; ++iter) {
        size_t len = (iter % 256) + 1;
        std::vector<uint8_t> bytes(len);
        for (size_t i = 0; i < len; ++i) {
            seed = seed * 1664525u + 1013904223u;
            bytes[i] = static_cast<uint8_t>(seed >> 16);
        }
        LLVMFuzzerTestOneInput(bytes.data(), bytes.size());
    }
    std::cout << "[Fuzz Harness] 5000 fuzz iterations completed with zero crashes.\n";
    return 0;
}
#endif

