#include "PlaygroundEngine.hpp"
#include "compiler/ast/ASTPrinter.hpp"
#include "compiler/codegen/llvm/LLVMEmitter.hpp"
#include "compiler/codegen/x86_64/X86_64CodeGen.hpp"
#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/formatter/Formatter.hpp"
#include "compiler/ir/IRGenerator.hpp"
#include "compiler/ir/IRInterpreter.hpp"
#include "compiler/ir/IRPrinter.hpp"
#include "compiler/ir/IRVerifier.hpp"
#include "compiler/lsp/Json.hpp"
#include "compiler/optimizer/PassManager.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/source/SourceManager.hpp"
#include "compiler/target/Target.hpp"
#include "compiler/Version.hpp"

#include <chrono>
#include <sstream>

namespace sph {

namespace {

OptimizationLevel parseOptLevel(int level) noexcept {
    switch (level) {
        case 0: return OptimizationLevel::O0;
        case 1: return OptimizationLevel::O1;
        case 2: return OptimizationLevel::O2;
        case 3: return OptimizationLevel::O3;
        default: return OptimizationLevel::O2;
    }
}

std::string severityToString(DiagnosticSeverity sev) {
    switch (sev) {
        case DiagnosticSeverity::Error: return "error";
        case DiagnosticSeverity::Warning: return "warning";
        case DiagnosticSeverity::Note: return "note";
    }
    return "error";
}

void collectDiagnostics(const DiagnosticEmitter& emitter, std::vector<PlaygroundDiagnostic>& out) {
    for (const auto& d : emitter.getDiagnostics()) {
        PlaygroundDiagnostic pd;
        pd.line = d.span.start.line > 0 ? static_cast<int>(d.span.start.line) : 1;
        pd.column = d.span.start.column > 0 ? static_cast<int>(d.span.start.column) : 1;
        pd.severity = severityToString(d.severity);
        pd.code = d.code;
        pd.message = d.message;
        pd.formatted = emitter.format(d);
        out.push_back(std::move(pd));
    }
}

} // namespace

PlaygroundResult PlaygroundEngine::evaluate(const PlaygroundRequest& request) {
    PlaygroundResult res;

    if (request.formatOnly) {
        Formatter fmt;
        auto fmtRes = fmt.format(request.source);
        res.compiled = fmtRes.success;
        res.formattedCode = fmtRes.success ? fmtRes.formattedCode : request.source;
        if (!fmtRes.success) {
            res.diagnostics.push_back(PlaygroundDiagnostic{1, 1, "error", "FMT001", fmtRes.errorMessage, fmtRes.errorMessage});
        }
        return res;
    }

    auto t0 = std::chrono::steady_clock::now();

    SourceManager sm;
    uint32_t fileId = sm.addSource(request.filename.empty() ? "playground.sph" : request.filename, request.source);
    DiagnosticEmitter emitter(sm);

    Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();
    if (!program || emitter.hasErrors()) {
        collectDiagnostics(emitter, res.diagnostics);
        auto t1 = std::chrono::steady_clock::now();
        res.compileMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return res;
    }

    {
        std::ostringstream astOs;
        ASTPrinter astPrinter(astOs);
        astPrinter.print(*program);
        res.astText = astOs.str();
    }

    SemanticAnalyzer analyzer(emitter);
    if (request.dynamicMode) {
        analyzer.setDynamicMode(true);
    }
    if (!analyzer.analyze(*program) || emitter.hasErrors()) {
        collectDiagnostics(emitter, res.diagnostics);
        auto t1 = std::chrono::steady_clock::now();
        res.compileMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return res;
    }

    // Also include any semantic warnings/notes
    collectDiagnostics(emitter, res.diagnostics);

    IRGenerator irGen;
    auto mod = irGen.generate(*program, request.filename, &sm);
    if (!mod) {
        res.diagnostics.push_back(PlaygroundDiagnostic{1, 1, "error", "IR001", "IR generation failed", "IR generation failed"});
        return res;
    }

    IRVerifier verifier;
    std::vector<std::string> verifyErrors;
    if (!verifier.verify(*mod, verifyErrors)) {
        for (const auto& ve : verifyErrors) {
            res.diagnostics.push_back(PlaygroundDiagnostic{1, 1, "error", "IRV001", ve, ve});
        }
        return res;
    }

    {
        std::ostringstream irBeforeOs;
        IRPrinter printer(irBeforeOs);
        printer.print(*mod);
        res.sphirBefore = irBeforeOs.str();
    }

    if (request.optLevel != OptimizationLevel::O0) {
        auto pm = PassManager::createForLevel(request.optLevel);
        pm.run(*mod);
        verifyErrors.clear();
        if (!verifier.verify(*mod, verifyErrors)) {
            for (const auto& ve : verifyErrors) {
                res.diagnostics.push_back(PlaygroundDiagnostic{1, 1, "error", "IRV002", ve, ve});
            }
            return res;
        }
    }

    {
        std::ostringstream irAfterOs;
        IRPrinter printer(irAfterOs);
        printer.print(*mod);
        res.sphirAfter = irAfterOs.str();
    }

    Target target = Target::parse(request.targetTriple).value_or(
        Target::parse("x86_64-linux").value_or(Target::getHostTarget()));

    {
        std::ostringstream asmOs;
        X86_64CodeGen codegen(asmOs);
        codegen.setTarget(target);
        codegen.setOptimizationLevel(request.optLevel);
        codegen.generate(*mod);
        res.x86Asm = asmOs.str();
    }

    {
        std::ostringstream llvmOs;
        LLVMEmitter llvmEmitter(llvmOs);
        llvmEmitter.setTarget(target);
        llvmEmitter.emit(*mod);
        res.llvmIr = llvmOs.str();
    }

    auto t1 = std::chrono::steady_clock::now();
    res.compileMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    res.compiled = true;

    if (request.runExecution) {
        auto e0 = std::chrono::steady_clock::now();
        IRInterpreterOptions interpOpts;
        interpOpts.maxSteps = request.maxSteps > 0 ? request.maxSteps : 500000;
        IRInterpreter interp(interpOpts);
        auto execRes = interp.execute(*mod);
        auto e1 = std::chrono::steady_clock::now();
        res.execMs = std::chrono::duration<double, std::milli>(e1 - e0).count();
        res.executed = execRes.success;
        res.nativeOnly = execRes.nativeOnly;
        res.timedOut = execRes.timedOut;
        res.exitCode = execRes.exitCode;
        res.stepsExecuted = execRes.stepsExecuted;
        res.stdoutText = execRes.stdoutText;
        res.executionNote = execRes.errorMessage;
    }

    return res;
}

std::string PlaygroundEngine::evaluateJson(const std::string& requestJson) {
    using sph::lsp::JsonValue;
    JsonValue reqObj = JsonValue::parse(requestJson);

    PlaygroundRequest req;
    req.source = reqObj["source"].asString("");
    if (reqObj.has("filename") && reqObj["filename"].isString()) {
        req.filename = reqObj["filename"].asString("playground.sph");
    }
    if (reqObj.has("optLevel") && reqObj["optLevel"].isNumber()) {
        req.optLevel = parseOptLevel(static_cast<int>(reqObj["optLevel"].asInt(2)));
    }
    if (reqObj.has("target") && reqObj["target"].isString()) {
        req.targetTriple = reqObj["target"].asString("x86_64-linux");
    }
    if (reqObj.has("dynamicMode") && reqObj["dynamicMode"].isBool()) {
        req.dynamicMode = reqObj["dynamicMode"].asBool(false);
    }
    if (reqObj.has("run") && reqObj["run"].isBool()) {
        req.runExecution = reqObj["run"].asBool(true);
    }
    if (reqObj.has("formatOnly") && reqObj["formatOnly"].isBool()) {
        req.formatOnly = reqObj["formatOnly"].asBool(false);
    }

    PlaygroundResult r = evaluate(req);

    JsonValue diags(JsonValue::Array{});
    for (const auto& d : r.diagnostics) {
        JsonValue item({
            {"line", d.line},
            {"column", d.column},
            {"severity", d.severity},
            {"code", d.code},
            {"message", d.message},
            {"formatted", d.formatted}
        });
        diags.asArray().push_back(std::move(item));
    }

    JsonValue out({
        {"version", SPH_VERSION_STRING},
        {"compiled", r.compiled},
        {"executed", r.executed},
        {"nativeOnly", r.nativeOnly},
        {"timedOut", r.timedOut},
        {"exitCode", r.exitCode},
        {"stepsExecuted", static_cast<int64_t>(r.stepsExecuted)},
        {"compileMs", r.compileMs},
        {"execMs", r.execMs},
        {"stdout", r.stdoutText},
        {"executionNote", r.executionNote},
        {"x86Asm", r.x86Asm},
        {"llvmIr", r.llvmIr},
        {"sphirBefore", r.sphirBefore},
        {"sphirAfter", r.sphirAfter},
        {"ast", r.astText},
        {"formattedCode", r.formattedCode},
        {"diagnostics", std::move(diags)}
    });
    return out.serialize();
}

} // namespace sph

