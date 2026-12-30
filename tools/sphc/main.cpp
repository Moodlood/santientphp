#include "compiler/ast/ASTPrinter.hpp"
#include "compiler/cache/IncrementalCache.hpp"
#include "compiler/codegen/Linker.hpp"
#include "compiler/common/Process.hpp"
#include "compiler/config/IniConfig.hpp"
#include "compiler/dap/DapServer.hpp"
#include "compiler/lint/LintEngine.hpp"
#include "compiler/profiler/CompileProfiler.hpp"
#include "compiler/codegen/llvm/LLVMEmitter.hpp"
#include "compiler/codegen/x86_64/X86_64CodeGen.hpp"
#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/docgen/DocExtractor.hpp"
#include "compiler/docgen/DocGenerator.hpp"
#include "compiler/doctor/Doctor.hpp"
#include "compiler/formatter/Formatter.hpp"
#include "compiler/lsp/LspServer.hpp"
#include "compiler/package/PackageManager.hpp"
#include "compiler/ir/IRGenerator.hpp"
#include "compiler/ir/IRPrinter.hpp"
#include "compiler/ir/IRVerifier.hpp"
#include "compiler/lexer/Lexer.hpp"
#include "compiler/manifest/Manifest.hpp"
#include "compiler/optimizer/PassManager.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/source/SourceManager.hpp"
#include "compiler/target/Target.hpp"
#include "compiler/Version.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <unistd.h>
#include <sys/wait.h>
#endif

namespace {

struct ActiveRuntimeDefaults {
    bool colorDiagnostics = false;
    bool showSourceContext = true;
    int64_t memoryLimitBytes = 0;
    int64_t arenaInitialBytes = 0;
    bool allowUrlFopen = false;
    bool verboseCodegen = false;
    std::string runtimePath;
    std::vector<std::filesystem::path> includePaths;
};

static ActiveRuntimeDefaults g_runtimeDefaults;

static void applyEmitterDefaults(sph::DiagnosticEmitter& emitter) {
    emitter.setColorEnabled(g_runtimeDefaults.colorDiagnostics);
    emitter.setShowSourceContext(g_runtimeDefaults.showSourceContext);
}

static void injectRuntimeLimits(sph::IRModule& module) {
    if (g_runtimeDefaults.memoryLimitBytes <= 0 &&
        g_runtimeDefaults.arenaInitialBytes <= 0 &&
        !g_runtimeDefaults.allowUrlFopen) {
        return;
    }
    sph::IRFunction* mainFn = module.getFunction("main");
    if (!mainFn || mainFn->isDeclaration() || mainFn->getBlocks().empty()) {
        return;
    }
    auto& entryBb = mainFn->getBlocks().front();
    if (!entryBb) return;
    auto& entryInsts = entryBb->getInstructions();
    size_t insertPos = 0;
    while (insertPos < entryInsts.size() &&
           entryInsts[insertPos] &&
           entryInsts[insertPos]->getOpcode() == sph::IROpcode::Alloca) {
        ++insertPos;
    }
    if (g_runtimeDefaults.memoryLimitBytes > 0 || g_runtimeDefaults.arenaInitialBytes > 0) {
        auto cfgCall = std::make_shared<sph::CallInst>(
            "sph_runtime_configure_limits",
            std::vector<std::shared_ptr<sph::IRValue>>{
                sph::ConstantInt::get(g_runtimeDefaults.memoryLimitBytes, sph::Type::getI64()),
                sph::ConstantInt::get(g_runtimeDefaults.arenaInitialBytes, sph::Type::getI64())
            },
            sph::Type::getVoid(),
            "");
        cfgCall->setParent(entryBb.get());
        entryBb->insertInstruction(insertPos++, cfgCall);
    }
    if (g_runtimeDefaults.allowUrlFopen) {
        auto fopenCall = std::make_shared<sph::CallInst>(
            "sph_runtime_set_allow_url_fopen",
            std::vector<std::shared_ptr<sph::IRValue>>{
                sph::ConstantInt::get(1, sph::Type::getI32())
            },
            sph::Type::getVoid(),
            "");
        fopenCall->setParent(entryBb.get());
        entryBb->insertInstruction(insertPos++, fopenCall);
    }
    mainFn->invalidateDefUse();
}

static std::filesystem::path getExecutableDir() {
#if defined(_WIN32)
    wchar_t buffer[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, buffer, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(buffer).parent_path();
    }
#elif defined(__APPLE__)
    char buffer[1024];
    uint32_t size = sizeof(buffer);
    if (_NSGetExecutablePath(buffer, &size) == 0) {
        std::error_code ec;
        return std::filesystem::canonical(buffer, ec).parent_path();
    }
#else
    char buffer[1024];
    ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (len > 0) {
        buffer[len] = '\0';
        std::error_code ec;
        return std::filesystem::canonical(buffer, ec).parent_path();
    }
#endif
    return std::filesystem::current_path();
}

void printVersion() {
    std::cout << "sphc " << SPH_VERSION_STRING << " (SantientPHP - Performance Parity, Loop-Safe Memory & Platform Completeness)\n"
              << "Baseline: SPH " << SPH_VERSION_STRING << "\n"
              << "Default Host Target: " << sph::Target::getHostTarget().getCanonicalTriple() << "\n";
}

void printTargets() {
    sph::Target host = sph::Target::getHostTarget();
    std::cout << "SantientPHP Supported Targets:\n\n";
    std::cout << "  Triple                 Canonical Triple             Description\n";
    std::cout << "  ----------------------------------------------------------------------------------\n";
    for (const auto& t : sph::Target::getSupportedTargets()) {
        bool isHost = (t == host);
        std::cout << "  " << std::left << std::setw(23) << t.getShortName()
                  << std::left << std::setw(29) << t.getCanonicalTriple()
                  << t.getDescription();
        if (isHost) {
            std::cout << " [HOST]";
        }
        std::cout << "\n";
    }
    std::cout << "\nDefault host target: " << host.getCanonicalTriple() << " (" << host.getShortName() << ")\n";
}

void printHelp() {
    std::cout << "Usage: sphc <command> [options] [file.sph]\n\n"
              << "Commands:\n"
              << "  build      [file.sph]   Compile source file to target binary\n"
              << "  run        [file.sph]   Compile and run executable (host only)\n"
              << "  check      [file.sph]   Check syntax and semantics\n"
              << "  test       [file.sph]   Run unit tests or test suite\n"
              << "  lint       [path]       Run static linter (L001-L008, --deny-warnings, --format=text|json|sarif)\n"
              << "  profile    <file.sph>   Profile compiler stages & optional runtime memory (--profile-mem, --trace-out=)\n"
              << "  dap                     Run Debug Adapter Protocol engine (JSON over stdio)\n"
              << "  clean                   Clean build artifacts and cache\n"
              << "  inspect    <file.sph>   Inspect compiler stages (--tokens, --ast, --ir, --asm, --llvm)\n"
              << "  tokens     <file.sph>   Tokenize file and print token stream\n"
              << "  ast        <file.sph>   Parse file and display AST\n"
              << "  ir         [file.sph]   Compile to verified IR and display\n"
              << "  emit-asm   [file.sph]   Emit target machine assembly\n"
              << "  emit-llvm  [file.sph]   Emit standard LLVM IR (.ll)\n"
              << "  fmt        [file.sph]   Format source code (--check, --stdout)\n"
              << "  doc        [file.sph]   Generate API documentation (--format=html|md, -o <path>)\n"
              << "  lsp                     Run Language Server Protocol engine (JSON-RPC over stdio)\n"
              << "  explain    <code>       Display explanation and guidance for a diagnostic code (e.g. E0308)\n"
              << "  doctor                  Run environment and toolchain health diagnostics\n"
              << "  bench                   Run multi-language compiler benchmark suite\n"
              << "  new        <name>       Create a new SantientPHP project structure\n"
              << "  init                    Initialize sph.toml in current directory\n"
              << "  pkg        <subcommand> Manage packages and dependencies (add, list)\n"
              << "  targets                 List supported target triples and architectures\n\n"
              << "Options:\n"
              << "  -o <path>               Output binary or file path\n"
              << "  -t, --target <triple>   Set target compilation triple (e.g. x86_64-linux, aarch64-linux)\n"
              << "  --backend=<name>        Select codegen backend: native (default x86_64) or llvm (via clang)\n"
              << "  --list-targets          List supported target triples and architectures\n"
              << "  -g, -g0..3              Emit debug information (DWARF / line tables)\n"
              << "  -O, -O0..3, -Os, -Oz    Set optimization level (default: -O0 or manifest)\n"
              << "  --check                 Check formatting without modifying files (for 'fmt')\n"
              << "  --stdout                Print formatted output to stdout without modifying file\n"
              << "  --format=<fmt>          Output format for 'doc' (html, md)\n"
              << "  --title=<title>         Custom title for documentation\n"
              << "  --mode=<mode>           Set compatibility mode (strict, transitional, dynamic)\n"
              << "  --compat-php            Enable PHP compatibility mode\n"
              << "  --gui                   Compile as native GUI application (Windows GUI subsystem)\n"
              << "  --subsystem=<subsys>    Set PE subsystem (windows, console)\n"
              << "  --check-bounds          Enable runtime array/slice/string bounds and null traps (default)\n"
              << "  --no-bounds-check       Disable runtime bounds and null traps\n"
              << "  --release               Optimize at -O2 (bounds checks remain enabled unless --no-bounds-check is passed)\n"
              << "  --no-pie                Disable Position Independent Executable (PIE) linking on ELF targets\n"
              << "  --no-cache              Bypass the .sph_cache incremental .sphir/.o artifact cache\n"
              << "  --cache-stats           Print .sph_cache hit/miss/eviction statistics after build\n"
              << "  --config=<path>         Load compiler and runtime defaults from an explicit sph.ini file\n"
              << "  --memory-limit=<size>   Bake soft runtime heap memory ceiling (e.g. 512M, 1G, -1 unlimited)\n"
              << "  --no-color              Disable ANSI color output in compiler diagnostics\n"
              << "  --diagnostics-format=<f> Output compiler diagnostics as 'text' (default) or 'json'\n"
              << "  --verify-each-pass      Verify SPHIR invariants after every optimization pass and report culprit\n"
              << "  --sanitize=<modes>      Forward sanitizer instrumentation flags (e.g. address,undefined)\n"
              << "  --filter=<substr>       Filter #[test] tests by name substring (for 'test')\n"
              << "  --deny-warnings         Exit non-zero on lint warnings (for 'lint')\n"
              << "  --format=<fmt>          Output format for 'doc' (html, md) or 'lint' (text, json, sarif)\n"
              << "  --profile-time          Print per-stage compiler timings (for 'profile')\n"
              << "  --profile-mem           Run compiled binary with heap/slab allocation profiler enabled\n"
              << "  --trace-out=<path>      Write Chrome Trace JSON for compiler stages (for 'profile')\n"
              << "  -l<lib>                 Link external system library (e.g. -luser32 -lgdi32)\n"
              << "  -L<dir>                 Add directory to library search path\n"
              << "  -v, --version           Display version information\n"
              << "  -h, --help              Display this help message\n";
}

int cmdFmt(const std::string& path, bool checkOnly, bool toStdout) {
    sph::Formatter formatter;
    if (path.empty()) {
        std::cerr << "error: missing source file argument for 'fmt'\n";
        return 1;
    }
    if (!std::filesystem::exists(path)) {
        std::cerr << "error: file not found '" << path << "'\n";
        return 1;
    }

    if (toStdout) {
        std::ifstream file(path);
        std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        auto res = formatter.format(content);
        if (!res.success) {
            std::cerr << "error formatting: " << res.errorMessage << "\n";
            return 1;
        }
        std::cout << res.formattedCode;
        return 0;
    }

    if (checkOnly) {
        if (!formatter.isFileFormatted(path)) {
            std::cout << "needs formatting: " << path << "\n";
            return 1;
        }
        return 0;
    }

    auto res = formatter.formatFile(path, true);
    if (!res.success) {
        std::cerr << "error: failed to format '" << path << "': " << res.errorMessage << "\n";
        return 1;
    }

    if (res.changed) {
        std::cout << "formatted: " << path << "\n";
    }
    return 0;
}

/// Locates a named SantientPHP runtime archive across build, install, and env directories.
std::filesystem::path findArchiveByName(const std::string& archiveName) {
    std::vector<std::filesystem::path> candidates;
    if (!g_runtimeDefaults.runtimePath.empty()) {
        std::filesystem::path rtBase(g_runtimeDefaults.runtimePath);
        candidates.push_back(rtBase / archiveName);
        candidates.push_back(rtBase / "lib" / archiveName);
        candidates.push_back(rtBase / "build" / "lib" / archiveName);
    }
    std::filesystem::path exeDir = getExecutableDir();
    candidates.push_back(exeDir / archiveName);
    candidates.push_back(exeDir / "lib" / archiveName);
    candidates.push_back(exeDir.parent_path() / "lib" / archiveName);
    candidates.push_back(exeDir.parent_path() / archiveName);
    candidates.push_back(exeDir.parent_path().parent_path() / "build" / "lib" / archiveName);
    candidates.push_back(exeDir.parent_path().parent_path() / "lib" / archiveName);

    candidates.push_back(std::filesystem::path("build") / "lib" / archiveName);
    candidates.push_back(std::filesystem::path("lib") / archiveName);
    candidates.push_back(std::filesystem::path("..") / "lib" / archiveName);
    candidates.push_back(std::filesystem::path("../..") / "lib" / archiveName);
    candidates.push_back(std::filesystem::path("..") / "build" / "lib" / archiveName);

    if (const char* sphHome = std::getenv("SPH_HOME")) {
        candidates.push_back(std::filesystem::path(sphHome) / "lib" / archiveName);
        candidates.push_back(std::filesystem::path(sphHome) / archiveName);
    }
    if (const char* sphHome2 = std::getenv("SANTIENTPHP_HOME")) {
        candidates.push_back(std::filesystem::path(sphHome2) / "lib" / archiveName);
        candidates.push_back(std::filesystem::path(sphHome2) / archiveName);
    }

    candidates.push_back(std::filesystem::path("C:/Program Files/SantientPHP/lib") / archiveName);
    candidates.push_back(std::filesystem::path("C:/SantientPHP/lib") / archiveName);

    for (const auto& c : candidates) {
        std::error_code ec;
        if (!c.empty() && std::filesystem::exists(c, ec)) {
            return std::filesystem::canonical(c, ec);
        }
    }
    return std::filesystem::path("build/lib") / archiveName;
}

std::filesystem::path findRuntimeLibrary() {
    return findArchiveByName("libsph_runtime.a");
}

std::filesystem::path findGuiRuntimeLibrary() {
    return findArchiveByName("libsph_gui.a");
}

std::filesystem::path compileWindowsGuiResource(const std::string& iconPath, const std::string& baseName) {
#if defined(_WIN32)
    std::string windresPath = sph::Process::findExecutable("windres");
    if (windresPath.empty()) {
        return "";
    }

    std::filesystem::path tempDir = std::filesystem::temp_directory_path();
    std::filesystem::path manifestPath = tempDir / (baseName + "_app.manifest");
    std::filesystem::path rcPath = tempDir / (baseName + "_app.rc");
    std::filesystem::path objPath = tempDir / (baseName + "_res.o");

    {
        std::ofstream mf(manifestPath);
        if (mf.is_open()) {
            mf << "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
               << "<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">\n"
               << "  <assemblyIdentity version=\"1.0.0.0\" processorArchitecture=\"*\" name=\"SantientPHP.App\" type=\"win32\"/>\n"
               << "  <description>SantientPHP Native GUI Application</description>\n"
               << "  <dependency>\n"
               << "    <dependentAssembly>\n"
               << "      <assemblyIdentity type=\"win32\" name=\"Microsoft.Windows.Common-Controls\" version=\"6.0.0.0\" processorArchitecture=\"*\" publicKeyToken=\"6595b64144ccf1df\" language=\"*\"/>\n"
               << "    </dependentAssembly>\n"
               << "  </dependency>\n"
               << "  <application xmlns=\"urn:schemas-microsoft-com:asm.v3\">\n"
               << "    <windowsSettings>\n"
               << "      <dpiAware xmlns=\"http://schemas.microsoft.com/SMI/2005/WindowsSettings\">true/pm</dpiAware>\n"
               << "      <dpiAwareness xmlns=\"http://schemas.microsoft.com/SMI/2016/WindowsSettings\">PerMonitorV2, PerMonitor</dpiAwareness>\n"
               << "    </windowsSettings>\n"
               << "  </application>\n"
               << "  <compatibility xmlns=\"urn:schemas-microsoft-com:compatibility.v1\">\n"
               << "    <application>\n"
               << "      <supportedOS Id=\"{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}\"/>\n"
               << "      <supportedOS Id=\"{1f676c76-80e1-4239-95bb-83d0f6d0da78}\"/>\n"
               << "      <supportedOS Id=\"{4a2f28e3-53b9-4441-ba9c-d69d4a4a6e38}\"/>\n"
               << "      <supportedOS Id=\"{35138b9a-5d96-4fbd-8e2d-a2440225f93a}\"/>\n"
               << "    </application>\n"
               << "  </compatibility>\n"
               << "</assembly>\n";
        }
    }

    {
        std::ofstream rc(rcPath);
        if (rc.is_open()) {
            if (!iconPath.empty() && std::filesystem::exists(iconPath)) {
                std::string normIcon = std::filesystem::path(iconPath).generic_string();
                rc << "1 ICON \"" << normIcon << "\"\n";
            }
            std::string normManifest = manifestPath.generic_string();
            rc << "1 24 \"" << normManifest << "\"\n";
        }
    }

    auto res = sph::Process::run(windresPath, {"-i", rcPath.string(), "-o", objPath.string()});
    if (res.started && res.exitCode == 0 && std::filesystem::exists(objPath)) {
        return objPath;
    }
    return "";
#else
    (void)iconPath;
    (void)baseName;
    return "";
#endif
}

std::unique_ptr<sph::IRModule> compileToIR(const std::string& path, sph::SourceManager& sourceManager,
                                           sph::DiagnosticEmitter& emitter, bool forceDynamic = false,
                                           sph::OptimizationLevel optLevel = sph::OptimizationLevel::O0,
                                           bool checkBounds = true, bool verifyEachPass = false) {
    auto fileIdOpt = sourceManager.loadFile(path);
    if (!fileIdOpt) {
        std::cerr << "error: could not open source file '" << path << "'\n";
        return nullptr;
    }

    uint32_t fileId = *fileIdOpt;
    sph::Parser parser(fileId, sourceManager, &emitter, nullptr, g_runtimeDefaults.includePaths);

    auto program = parser.parseProgram();
    if (emitter.hasErrors() || !program) {
        std::cerr << emitter.getErrorCount() << " syntax error(s) found.\n";
        return nullptr;
    }

    sph::SemanticAnalyzer analyzer(emitter);
    std::filesystem::path srcP(path);
    auto manifestOpt = sph::Manifest::findInPath(srcP.has_parent_path() ? srcP.parent_path().string() : ".");
    if (forceDynamic || (manifestOpt && manifestOpt->isDynamicMode())) {
        analyzer.setDynamicMode(true);
    }

    if (!analyzer.analyze(*program) || emitter.hasErrors()) {
        std::cerr << emitter.getErrorCount() << " semantic error(s) found.\n";
        return nullptr;
    }

    sph::IRGenerator irGen;
    irGen.setBoundsCheck(checkBounds);
    auto irModule = irGen.generate(*program, path, &sourceManager);

    sph::IRVerifier verifier;
    std::vector<std::string> verifierErrors;
    if (!verifier.verify(*irModule, verifierErrors)) {
        std::cerr << "IR verification failed (" << verifierErrors.size() << " errors):\n";
        for (const auto& err : verifierErrors) {
            std::cerr << "  " << err << "\n";
        }
        return nullptr;
    }

    if (optLevel != sph::OptimizationLevel::O0) {
        auto pm = sph::PassManager::createForLevel(optLevel);
        pm.setVerifyEachPass(verifyEachPass);
        pm.run(*irModule);
        if (pm.hasVerificationErrors()) {
            return nullptr;
        }

        verifierErrors.clear();
        if (!verifier.verify(*irModule, verifierErrors)) {
            std::cerr << "IR verification failed after optimization (" << verifierErrors.size() << " errors):\n";
            for (const auto& err : verifierErrors) {
                std::cerr << "  " << err << "\n";
            }
            return nullptr;
        }
    }

    return irModule;
}

int cmdTokens(const std::string& path) {
    sph::SourceManager sourceManager;
    auto fileIdOpt = sourceManager.loadFile(path);
    if (!fileIdOpt) {
        std::cerr << "error: could not open source file '" << path << "'\n";
        return 1;
    }

    uint32_t fileId = *fileIdOpt;
    sph::DiagnosticEmitter emitter(sourceManager, &std::cerr);
    sph::Lexer lexer(fileId, sourceManager, &emitter);

    std::vector<sph::Token> tokens = lexer.tokenizeAll();

    std::cout << "Tokens for " << path << ":\n";
    for (const auto& tok : tokens) {
        std::cout << "  [" << tok.span.start.line << ":" << tok.span.start.column << "] "
                  << sph::tokenKindToString(tok.kind);
        if (!tok.text.empty()) {
            std::cout << " (" << tok.text << ")";
        }
        std::cout << "\n";
    }

    return emitter.hasErrors() ? 1 : 0;
}

int cmdAst(const std::string& path) {
    sph::SourceManager sourceManager;
    auto fileIdOpt = sourceManager.loadFile(path);
    if (!fileIdOpt) {
        std::cerr << "error: could not open source file '" << path << "'\n";
        return 1;
    }

    uint32_t fileId = *fileIdOpt;
    sph::DiagnosticEmitter emitter(sourceManager, &std::cerr);
    sph::Parser parser(fileId, sourceManager, &emitter);

    auto program = parser.parseProgram();
    if (emitter.hasErrors() || !program) {
        std::cerr << emitter.getErrorCount() << " error(s) found during parsing.\n";
        return 1;
    }

    sph::ASTPrinter printer(std::cout);
    printer.print(*program);
    return 0;
}

int cmdCheck(const std::string& path, bool forceDynamic = false, sph::OptimizationLevel optLevel = sph::OptimizationLevel::O0,
             sph::DiagnosticFormat diagFormat = sph::DiagnosticFormat::Text) {
    sph::SourceManager sourceManager;
    sph::DiagnosticEmitter emitter(sourceManager, &std::cerr);
    applyEmitterDefaults(emitter);
    emitter.setFormat(diagFormat);
    auto irModule = compileToIR(path, sourceManager, emitter, forceDynamic, optLevel);
    if (!irModule) {
        return 1;
    }

    std::cout << "Syntax and semantic check passed: " << path << "\n";
    return 0;
}

int cmdIr(const std::string& path, bool forceDynamic = false, sph::OptimizationLevel optLevel = sph::OptimizationLevel::O0,
          bool checkBounds = true, bool verifyEachPass = false) {
    sph::SourceManager sourceManager;
    sph::DiagnosticEmitter emitter(sourceManager, &std::cerr);
    auto irModule = compileToIR(path, sourceManager, emitter, forceDynamic, optLevel, checkBounds, verifyEachPass);
    if (!irModule) {
        return 1;
    }

    sph::IRPrinter printer(std::cout);
    printer.print(*irModule);
    return 0;
}

struct RuntimeDeps {
    bool needsCore = true;
    bool needsAsync = false;
    bool needsCompat = false;
    bool needsNet = false;
    bool needsGui = false;
};

static RuntimeDeps analyzeModuleRuntimeDeps(const sph::IRModule& module) {
    RuntimeDeps deps;
    auto inspectSymbol = [&](const std::string& sym) {
        if (sym.empty()) return;
        if (sym == "var_dump" ||
            sym.rfind("sph_var_dump", 0) == 0 ||
            sym.rfind("sph_value_", 0) == 0 ||
            sym.rfind("sph_array_", 0) == 0 ||
            sym.rfind("sph_object_", 0) == 0 ||
            sym.rfind("sph_dynamic_", 0) == 0 ||
            sym.rfind("sph_echo", 0) == 0 ||
            sym.rfind("sph_php_", 0) == 0 ||
            sym.rfind("sph_pdo_", 0) == 0 ||
            sym.rfind("sph_regex_", 0) == 0 ||
            sym.rfind("sph_json_", 0) == 0 ||
            sym.rfind("sph_sprintf", 0) == 0 ||
            sym.rfind("sph_compat_", 0) == 0 ||
            sym.rfind("sph_exception_", 0) == 0 ||
            sym.rfind("sph_setjmp", 0) == 0 ||
            sym.rfind("sph_longjmp", 0) == 0) {
            deps.needsCompat = true;
        } else if (sym.rfind("sph_curl_", 0) == 0) {
            deps.needsCompat = true;
            deps.needsNet = true;
        } else if (sym.rfind("sph_thread_", 0) == 0 ||
                   sym.rfind("sph_mutex_", 0) == 0 ||
                   sym.rfind("sph_atomic_", 0) == 0 ||
                   sym.rfind("sph_promise_", 0) == 0 ||
                   sym.rfind("sph_cancel_token_", 0) == 0 ||
                   sym.rfind("sph_event_loop_", 0) == 0 ||
                   sym.rfind("sph_sleep", 0) == 0 ||
                   sym.rfind("sph_fiber_", 0) == 0 ||
                   sym.rfind("Thread::", 0) == 0 ||
                   sym.rfind("EventLoop::", 0) == 0 ||
                   sym.rfind("Mutex::", 0) == 0) {
            deps.needsAsync = true;
        } else if (sym.rfind("sph_net_", 0) == 0 ||
                   sym.rfind("sph_server_", 0) == 0 ||
                   sym.rfind("sph_http_", 0) == 0 ||
                   sym.rfind("sph_ws_", 0) == 0 ||
                   sym.rfind("sph_epoll_", 0) == 0) {
            deps.needsNet = true;
        } else if (sym.rfind("sph_gui_", 0) == 0 ||
                   sym.rfind("sph_canvas_", 0) == 0 ||
                   sym.rfind("sph_audio_", 0) == 0 ||
                   sym.rfind("sph_webview_", 0) == 0) {
            deps.needsGui = true;
        }
    };

    for (const auto& fn : module.getFunctions()) {
        if (!fn) continue;
        if (fn->isDeclaration()) {
            inspectSymbol(fn->getName());
        }
        for (const auto& bb : fn->getBlocks()) {
            if (!bb) continue;
            for (const auto& inst : bb->getInstructions()) {
                if (!inst) continue;
                if (inst->getOpcode() == sph::IROpcode::SetJmp) {
                    deps.needsCompat = true;
                } else if (inst->getOpcode() == sph::IROpcode::Call) {
                    const auto& c = static_cast<const sph::CallInst&>(*inst);
                    if (!c.isIndirect()) {
                        inspectSymbol(c.getCallee());
                    }
                }
            }
        }
    }
    return deps;
}

static std::vector<std::filesystem::path> resolveModularRuntimeLibs(const RuntimeDeps& deps, bool& outLinkNetwork) {
    std::error_code ec;
    auto coreLib = findArchiveByName("libsph_core.a");
    if (!std::filesystem::exists(coreLib, ec)) {
        outLinkNetwork = true;
        return {findRuntimeLibrary()};
    }

    std::vector<std::filesystem::path> libs;
    if (deps.needsCompat) {
        auto compatLib = findArchiveByName("libsph_compat.a");
        if (std::filesystem::exists(compatLib, ec)) libs.push_back(compatLib);
    }
    if (deps.needsNet || deps.needsCompat) {
        auto netLib = findArchiveByName("libsph_net.a");
        if (std::filesystem::exists(netLib, ec)) libs.push_back(netLib);
    }
    if (deps.needsAsync) {
        auto asyncLib = findArchiveByName("libsph_async.a");
        if (std::filesystem::exists(asyncLib, ec)) libs.push_back(asyncLib);
    }
    libs.push_back(coreLib);
    outLinkNetwork = deps.needsNet || deps.needsCompat;
    return libs;
}

int cmdEmitAsm(const std::string& path, const std::string& outPath, bool forceDynamic = false,
               sph::OptimizationLevel optLevel = sph::OptimizationLevel::O0, bool debugInfo = false,
               const sph::Target& target = sph::Target::getHostTarget(),
               RuntimeDeps* outDeps = nullptr, bool checkBounds = true,
               std::string* outIrText = nullptr, bool verifyEachPass = false,
               sph::DiagnosticFormat diagFormat = sph::DiagnosticFormat::Text) {
    sph::SourceManager sourceManager;
    sph::DiagnosticEmitter emitter(sourceManager, &std::cerr);
    applyEmitterDefaults(emitter);
    emitter.setFormat(diagFormat);
    auto irModule = compileToIR(path, sourceManager, emitter, forceDynamic, optLevel, checkBounds, verifyEachPass);
    if (!irModule) {
        return 1;
    }
    injectRuntimeLimits(*irModule);

    if (outDeps) {
        *outDeps = analyzeModuleRuntimeDeps(*irModule);
    }
    if (outIrText) {
        std::ostringstream irOss;
        sph::IRPrinter irPrinter(irOss);
        irPrinter.print(*irModule);
        *outIrText = irOss.str();
    }

    if (!outPath.empty()) {
        std::ofstream outFile(outPath);
        if (!outFile.is_open()) {
            std::cerr << "error: could not open output file '" << outPath << "'\n";
            return 1;
        }
        sph::X86_64CodeGen codegen(outFile);
        codegen.setTarget(target);
        codegen.setDebugInfo(debugInfo);
        codegen.setOptimizationLevel(optLevel);
        codegen.generate(*irModule);
    } else {
        sph::X86_64CodeGen codegen(std::cout);
        codegen.setTarget(target);
        codegen.setDebugInfo(debugInfo);
        codegen.setOptimizationLevel(optLevel);
        codegen.generate(*irModule);
    }

    return 0;
}

int cmdEmitLlvm(const std::string& path, const std::string& outPath, bool forceDynamic = false,
                sph::OptimizationLevel optLevel = sph::OptimizationLevel::O0, bool debugInfo = false,
                const sph::Target& target = sph::Target::getHostTarget(), bool checkBounds = true,
                RuntimeDeps* outDeps = nullptr, bool verifyEachPass = false,
                sph::DiagnosticFormat diagFormat = sph::DiagnosticFormat::Text) {
    sph::SourceManager sourceManager;
    sph::DiagnosticEmitter emitter(sourceManager, &std::cerr);
    applyEmitterDefaults(emitter);
    emitter.setFormat(diagFormat);
    auto irModule = compileToIR(path, sourceManager, emitter, forceDynamic, optLevel, checkBounds, verifyEachPass);
    if (!irModule) {
        return 1;
    }
    injectRuntimeLimits(*irModule);

    if (outDeps) {
        *outDeps = analyzeModuleRuntimeDeps(*irModule);
    }

    if (!outPath.empty()) {
        std::ofstream outFile(outPath);
        if (!outFile.is_open()) {
            std::cerr << "error: could not open output file '" << outPath << "'\n";
            return 1;
        }
        sph::LLVMEmitter llvmEmitter(outFile);
        llvmEmitter.setTarget(target);
        llvmEmitter.setDebugInfo(debugInfo);
        llvmEmitter.emit(*irModule);
    } else {
        sph::LLVMEmitter llvmEmitter(std::cout);
        llvmEmitter.setTarget(target);
        llvmEmitter.setDebugInfo(debugInfo);
        llvmEmitter.emit(*irModule);
    }

    return 0;
}

int cmdInspect(const std::string& path, const std::string& stage, bool forceDynamic = false,
               sph::OptimizationLevel optLevel = sph::OptimizationLevel::O0, bool debugInfo = false,
               const sph::Target& target = sph::Target::getHostTarget()) {
    if (stage == "--tokens" || stage == "-tokens" || stage == "tokens") {
        return cmdTokens(path);
    }
    if (stage == "--ast" || stage == "-ast" || stage == "ast") {
        return cmdAst(path);
    }
    if (stage == "--ir" || stage == "-ir" || stage == "ir") {
        return cmdIr(path, forceDynamic, optLevel);
    }
    if (stage == "--asm" || stage == "-asm" || stage == "asm" || stage == "--emit-asm") {
        return cmdEmitAsm(path, "", forceDynamic, optLevel, debugInfo, target);
    }
    if (stage == "--llvm" || stage == "-llvm" || stage == "llvm" || stage == "--emit-llvm") {
        return cmdEmitLlvm(path, "", forceDynamic, optLevel, debugInfo, target);
    }

    std::cout << "=== AST: " << path << " ===\n";
    int r = cmdAst(path);
    if (r != 0) return r;
    std::cout << "\n=== SPHIR: " << path << " ===\n";
    return cmdIr(path, forceDynamic, optLevel);
}

int cmdBuild(const std::string& path, std::string outExe, bool forceDynamic = false,
             sph::OptimizationLevel optLevel = sph::OptimizationLevel::O0, bool debugInfo = false,
             const sph::Target& target = sph::Target::getHostTarget(),
             bool isGui = false, const std::string& iconPath = "",
             const std::vector<std::string>& extraLibs = {},
             const std::vector<std::filesystem::path>& libSearchPaths = {},
             bool subsystemExplicit = false, bool checkBounds = true,
             const std::string& sanitizeFlags = "", bool useLlvmBackend = false,
             bool noPie = false, bool noCache = false, bool verifyEachPass = false,
             bool explicitVerifyPasses = false, bool cacheStats = false,
             sph::DiagnosticFormat diagFormat = sph::DiagnosticFormat::Text) {
    std::filesystem::path srcPath(path);
    if (outExe.empty()) {
        outExe = srcPath.stem().string() + target.getExecutableExtension();
    }

    if (target.getArch() == sph::TargetArch::AArch64) {
        useLlvmBackend = true;
    }
    bool effectiveLlvm = useLlvmBackend || (target.getArch() == sph::TargetArch::AArch64);
    bool useCache = !noCache && !explicitVerifyPasses && !effectiveLlvm && !target.isCrossCompileFromHost() && sanitizeFlags.empty();

    RuntimeDeps runtimeDeps;
    sph::IncrementalCache cache;
    std::string cacheKey;
    std::filesystem::path linkInputPath;
    auto pidTag = std::to_string(
#if defined(_WIN32)
        static_cast<unsigned long>(_getpid())
#else
        static_cast<unsigned long>(getpid())
#endif
    );
    std::filesystem::path codePath = target.isCrossCompileFromHost()
        ? std::filesystem::path(srcPath.stem().string() + (effectiveLlvm ? ".ll" : ".s"))
        : (std::filesystem::temp_directory_path() / (srcPath.stem().string() + "_" + pidTag + (effectiveLlvm ? ".ll" : ".s")));
    std::filesystem::path tempObjPath;

    auto computeCompilerAbiTag = [&]() -> std::string {
        std::ostringstream oss;
        oss << "abi-" << SPH_VERSION_STRING;
        std::error_code ec;
        std::vector<std::filesystem::path> candidates;
        std::filesystem::path exeDir = getExecutableDir();
        for (const char* cand : {"sphc.exe", "sphc"}) {
            std::filesystem::path p = exeDir / cand;
            if (std::filesystem::exists(p, ec)) {
                auto sz = std::filesystem::file_size(p, ec);
                auto mt = static_cast<long long>(
                    std::filesystem::last_write_time(p, ec).time_since_epoch().count());
                oss << ":bin=" << sz << "@" << mt;
                break;
            }
        }
        for (const char* libName : {"libsph_core.a", "libsph_runtime.a", "libsph_async.a",
                                    "libsph_compat.a", "libsph_net.a", "libsph_gui.a"}) {
            std::filesystem::path libPath = findArchiveByName(libName);
            if (!libPath.empty() && std::filesystem::exists(libPath, ec)) {
                auto sz = std::filesystem::file_size(libPath, ec);
                auto mt = static_cast<long long>(
                    std::filesystem::last_write_time(libPath, ec).time_since_epoch().count());
                oss << ":" << libName << "=" << sz << "@" << mt;
            }
        }
        oss << ":url_fopen=" << (g_runtimeDefaults.allowUrlFopen ? 1 : 0);
        return oss.str();
    };

    const char* cacheLogEnv = std::getenv("SPH_CACHE_LOG");
    bool logCache = (cacheLogEnv && cacheLogEnv[0] == '1' && cacheLogEnv[1] == '\0');

    if (useCache) {
        auto srcManifestOpt = sph::Manifest::findInPath(srcPath.has_parent_path() ? srcPath.parent_path().string() : ".");
        bool effectiveDynamic = forceDynamic || (srcManifestOpt && srcManifestOpt->isDynamicMode());
        sph::IncrementalCacheKeyInput keyIn;
        keyIn.sourcePath = srcPath;
        keyIn.target = target;
        keyIn.optLevel = optLevel;
        keyIn.forceDynamic = effectiveDynamic;
        keyIn.debugInfo = debugInfo;
        keyIn.checkBounds = checkBounds;
        keyIn.useLlvmBackend = effectiveLlvm;
        keyIn.noPie = noPie;
        keyIn.isGui = isGui;
        keyIn.sanitizeFlags = sanitizeFlags;
        keyIn.compilerAbiTag = computeCompilerAbiTag();
        keyIn.memoryLimitBytes = g_runtimeDefaults.memoryLimitBytes;
        keyIn.arenaInitialBytes = g_runtimeDefaults.arenaInitialBytes;
        cacheKey = cache.computeKey(keyIn);
        if (auto hit = cache.lookup(cacheKey)) {
            runtimeDeps.needsNet = hit->linkNet;
            runtimeDeps.needsGui = hit->needsGui;
            runtimeDeps.needsAsync = hit->needsAsync;
            runtimeDeps.needsCompat = hit->needsCompat;
            linkInputPath = hit->objPath;
            if (logCache) {
                std::cerr << "[cache] hit key=" << cacheKey.substr(0, 12) << "\n";
            }
        } else if (logCache) {
            std::cerr << "[cache] miss key=" << cacheKey.substr(0, 12) << "\n";
        }
    }

    if (!srcPath.empty() && g_runtimeDefaults.verboseCodegen) {
        std::cerr << "[sphc] verbose_codegen: target=" << target.getCanonicalTriple()
                  << " backend=" << (effectiveLlvm ? "llvm" : "native")
                  << " opt=" << sph::optimizationLevelToString(optLevel) << "\n";
    }
    std::string irTextForCache;
    if (linkInputPath.empty()) {
        int emitRes = effectiveLlvm
            ? cmdEmitLlvm(path, codePath.string(), forceDynamic, optLevel, debugInfo, target, checkBounds, &runtimeDeps, verifyEachPass, diagFormat)
            : cmdEmitAsm(path, codePath.string(), forceDynamic, optLevel, debugInfo, target, &runtimeDeps, checkBounds,
                         useCache ? &irTextForCache : nullptr, verifyEachPass, diagFormat);
        if (emitRes != 0) {
            std::error_code rmEc;
            std::filesystem::remove(codePath, rmEc);
            return emitRes;
        }
        linkInputPath = codePath;
        if (useCache) {
            sph::Linker asmLinker;
            std::string asmErr;
            tempObjPath = std::filesystem::temp_directory_path() / (srcPath.stem().string() + "_" + pidTag + "_" + cacheKey.substr(0, 8) + ".o");
            if (asmLinker.assembleToObject(codePath, tempObjPath, asmErr, debugInfo, target)) {
                (void)cache.storeObject(cacheKey, tempObjPath, irTextForCache,
                                        runtimeDeps.needsNet, runtimeDeps.needsGui,
                                        runtimeDeps.needsAsync, runtimeDeps.needsCompat);
                linkInputPath = tempObjPath;
            }
        }
    }

    bool linkNet = false;
    auto runtimeLibs = resolveModularRuntimeLibs(runtimeDeps, linkNet);
    // Respect explicit --subsystem=console even if GUI/Win32 libraries are linked!
    bool linkGui = isGui || runtimeDeps.needsGui;
    bool guiSubsystem = subsystemExplicit ? isGui : (isGui || runtimeDeps.needsGui);
    std::filesystem::path guiLib = linkGui ? findGuiRuntimeLibrary() : std::filesystem::path();
    std::filesystem::path resObj;
    if (guiSubsystem && target.isWindows()) {
        resObj = compileWindowsGuiResource(iconPath, srcPath.stem().string());
    }

    sph::Linker linker;
    std::string errorMsg;
    std::string optFlag = (optLevel != sph::OptimizationLevel::O0) ? sph::optimizationLevelToString(optLevel) : "";
    bool linkOk = effectiveLlvm
        ? linker.linkLLVMExecutable(linkInputPath, outExe, runtimeLibs, errorMsg, optFlag, debugInfo, target,
                                    guiSubsystem, guiLib, resObj, extraLibs, libSearchPaths, linkNet, sanitizeFlags, noPie)
        : linker.linkExecutable(linkInputPath, outExe, runtimeLibs, errorMsg, optFlag, debugInfo, target,
                                guiSubsystem, guiLib, resObj, extraLibs, libSearchPaths, linkNet, sanitizeFlags, noPie);

    if (!resObj.empty()) {
        std::error_code ec;
        std::filesystem::remove(resObj, ec);
        std::filesystem::path tempDir = std::filesystem::temp_directory_path();
        std::filesystem::remove(tempDir / (srcPath.stem().string() + "_app.manifest"), ec);
        std::filesystem::remove(tempDir / (srcPath.stem().string() + "_app.rc"), ec);
    }

    if (!linkOk) {
        if (target.isCrossCompileFromHost()) {
            std::cout << "sphc: note: " << errorMsg << "\n";
            std::cout << "sphc: target output generated: " << codePath.string() << "\n";
            return 0;
        }
        std::error_code ec;
        std::filesystem::remove(codePath, ec);
        if (!tempObjPath.empty()) std::filesystem::remove(tempObjPath, ec);
        std::cerr << "error: " << errorMsg << "\n";
        return 1;
    }

    // Clean up temporary .s / .ll / .o files on successful host link
    std::error_code ec;
    std::filesystem::remove(codePath, ec);
    if (!tempObjPath.empty()) std::filesystem::remove(tempObjPath, ec);

    std::cout << "Successfully compiled: " << outExe << " (target: " << target.getShortName()
              << ", backend: " << (effectiveLlvm ? "llvm" : "native")
              << (guiSubsystem ? ", subsystem: windows" : ", subsystem: console") << ")\n";
    if (cacheStats) {
        auto st = cache.getStats();
        std::cout << "[Cache] hits=" << st.hits
                  << " misses=" << st.misses
                  << " corrupt_rejected=" << st.corruptRejected
                  << " stores=" << st.stores
                  << " evictions=" << st.evictions
                  << " entries=" << st.entries
                  << " bytes=" << st.totalBytes << "\n";
    }
    return 0;
}

int cmdRun(const std::string& path, bool forceDynamic = false,
           sph::OptimizationLevel optLevel = sph::OptimizationLevel::O0, bool debugInfo = false,
           const sph::Target& target = sph::Target::getHostTarget(),
           bool isGui = false, const std::string& iconPath = "",
           const std::vector<std::string>& extraLibs = {},
           const std::vector<std::filesystem::path>& libSearchPaths = {},
           bool subsystemExplicit = false, bool checkBounds = true,
           const std::string& sanitizeFlags = "", bool useLlvmBackend = false,
           bool noPie = false, bool noCache = false, bool verifyEachPass = false) {
    if (target.isCrossCompileFromHost()) {
        std::cerr << "error: 'run' command cannot execute binaries cross-compiled for target '"
                  << target.getCanonicalTriple() << "' on host system '"
                  << sph::Target::getHostTarget().getCanonicalTriple() << "'\n";
        std::cerr << "note: use 'sphc build --target=" << target.getShortName() << " " << path << "' to produce target binary\n";
        return 1;
    }

    std::filesystem::path srcPath(path);
    std::string ext = target.isWindows() ? "_run.exe" : "_run";
    std::string tempExe = (std::filesystem::temp_directory_path() / (srcPath.stem().string() + ext)).string();

    int buildRes = cmdBuild(path, tempExe, forceDynamic, optLevel, debugInfo, target, isGui, iconPath,
                            extraLibs, libSearchPaths, subsystemExplicit, checkBounds, sanitizeFlags, useLlvmBackend,
                            noPie, noCache, verifyEachPass);
    if (buildRes != 0) {
        return buildRes;
    }

    auto runRes = sph::Process::run(tempExe, {});
    std::error_code ec;
    std::filesystem::remove(tempExe, ec);
    return runRes.started ? runRes.exitCode : 1;
}

static int runSphTestFile(const std::string& filePath, const std::string& filter,
                          sph::OptimizationLevel optLevel, bool debugInfo,
                          const sph::Target& target, bool checkBounds,
                          const std::string& sanitizeFlags, bool verifyEachPass = false) {
    sph::SourceManager sourceManager;
    sph::DiagnosticEmitter emitter(sourceManager, &std::cerr);
    auto fileIdOpt = sourceManager.loadFile(filePath);
    if (!fileIdOpt) {
        std::cerr << "error: could not open test file '" << filePath << "'\n";
        return 1;
    }

    sph::Parser parser(*fileIdOpt, sourceManager, &emitter, nullptr, g_runtimeDefaults.includePaths);
    auto program = parser.parseProgram();
    if (emitter.hasErrors() || !program) {
        std::cerr << emitter.getErrorCount() << " syntax error(s) in " << filePath << "\n";
        return 1;
    }

    struct DiscoveredTest {
        std::string name;
        bool shouldPanic = false;
        bool ignored = false;
    };
    std::vector<DiscoveredTest> allTests;
    for (const auto& fn : program->getFunctions()) {
        if (fn && fn->isTest()) {
            allTests.push_back({fn->getName(), fn->shouldPanic(), fn->isIgnored()});
        }
    }

    if (allTests.empty()) {
        if (!filter.empty() && filePath.find(filter) == std::string::npos) {
            return 0;
        }
        std::cout << "Running test script: " << filePath << "\n";
        return cmdRun(filePath, false, optLevel, debugInfo, target, false, "", {}, {}, true, checkBounds, sanitizeFlags,
                      false, false, false, verifyEachPass);
    }

    sph::SemanticAnalyzer analyzer(emitter);
    std::filesystem::path srcP(filePath);
    auto manifestOpt = sph::Manifest::findInPath(srcP.has_parent_path() ? srcP.parent_path().string() : ".");
    if (manifestOpt && manifestOpt->isDynamicMode()) {
        analyzer.setDynamicMode(true);
    }
    if (!analyzer.analyze(*program) || emitter.hasErrors()) {
        std::cerr << emitter.getErrorCount() << " semantic error(s) in " << filePath << "\n";
        return 1;
    }

    sph::IRGenerator irGen;
    irGen.setBoundsCheck(checkBounds);
    auto irModule = irGen.generate(*program, filePath, &sourceManager);

    for (auto& fn : irModule->getFunctions()) {
        if (fn && fn->getName() == "main") {
            fn->setName("__sph_user_main");
        }
    }

    std::vector<DiscoveredTest> activeTests;
    int32_t ignoredCount = 0;
    for (const auto& t : allTests) {
        if (!filter.empty() && t.name.find(filter) == std::string::npos) {
            continue;
        }
        if (t.ignored) {
            std::cout << "[IGNORED] " << t.name << "\n";
            ignoredCount++;
        } else {
            activeTests.push_back(t);
        }
    }

    if (activeTests.empty()) {
        std::cout << filePath << ": 0 active tests (" << ignoredCount << " ignored)\n";
        return 0;
    }

    std::cout << "\n=== Running " << activeTests.size() << " test(s) in " << filePath << " ===\n";

    auto runnerMain = std::make_unique<sph::IRFunction>("main", sph::Type::getI32(), std::vector<std::shared_ptr<sph::IRParameter>>{});
    auto* curBb = runnerMain->createBlock("entry");
    curBb->addInstruction(std::make_shared<sph::CallInst>(
        "sph_install_crash_handler", std::vector<std::shared_ptr<sph::IRValue>>{}, sph::Type::getVoid(), "%t_crash"));

    auto passedSlot = std::make_shared<sph::AllocaInst>(sph::Type::getI32(), "%test_passed");
    auto failedSlot = std::make_shared<sph::AllocaInst>(sph::Type::getI32(), "%test_failed");
    curBb->addInstruction(passedSlot);
    curBb->addInstruction(failedSlot);
    curBb->addInstruction(std::make_shared<sph::StoreInst>(sph::ConstantInt::get(0, sph::Type::getI32()), passedSlot));
    curBb->addInstruction(std::make_shared<sph::StoreInst>(sph::ConstantInt::get(0, sph::Type::getI32()), failedSlot));

    for (size_t idx = 0; idx < activeTests.size(); ++idx) {
        const auto& t = activeTests[idx];
        std::string sIdx = std::to_string(idx);
        auto fnGlobal = sph::ConstantGlobal::get(t.name, sph::PointerType::get(sph::Type::getVoid()));
        auto okCall = std::make_shared<sph::CallInst>(
            "sph_test_exec",
            std::vector<std::shared_ptr<sph::IRValue>>{
                sph::ConstantString::get(t.name),
                fnGlobal,
                sph::ConstantInt::get(t.shouldPanic ? 1 : 0, sph::Type::getI32())
            },
            sph::Type::getI32(),
            "%ok_" + sIdx);
        curBb->addInstruction(okCall);

        auto isOk = std::make_shared<sph::BinaryInst>(
            sph::IROpcode::NotEqual, okCall, sph::ConstantInt::get(0, sph::Type::getI32()), sph::Type::getBool(), "%is_ok_" + sIdx);
        curBb->addInstruction(isOk);

        auto* passBb = runnerMain->createBlock("test.pass." + sIdx);
        auto* failBb = runnerMain->createBlock("test.fail." + sIdx);
        auto* nextBb = runnerMain->createBlock("test.next." + sIdx);
        curBb->addInstruction(std::make_shared<sph::CondBranchInst>(isOk, passBb, failBb));

        auto pCur = std::make_shared<sph::LoadInst>(sph::Type::getI32(), passedSlot, "%p_cur_" + sIdx);
        auto pNext = std::make_shared<sph::BinaryInst>(sph::IROpcode::Add, pCur, sph::ConstantInt::get(1, sph::Type::getI32()), sph::Type::getI32(), "%p_next_" + sIdx);
        passBb->addInstruction(pCur);
        passBb->addInstruction(pNext);
        passBb->addInstruction(std::make_shared<sph::StoreInst>(pNext, passedSlot));
        passBb->addInstruction(std::make_shared<sph::BranchInst>(nextBb));

        auto fCur = std::make_shared<sph::LoadInst>(sph::Type::getI32(), failedSlot, "%f_cur_" + sIdx);
        auto fNext = std::make_shared<sph::BinaryInst>(sph::IROpcode::Add, fCur, sph::ConstantInt::get(1, sph::Type::getI32()), sph::Type::getI32(), "%f_next_" + sIdx);
        failBb->addInstruction(fCur);
        failBb->addInstruction(fNext);
        failBb->addInstruction(std::make_shared<sph::StoreInst>(fNext, failedSlot));
        failBb->addInstruction(std::make_shared<sph::BranchInst>(nextBb));

        curBb = nextBb;
    }

    auto totalPassed = std::make_shared<sph::LoadInst>(sph::Type::getI32(), passedSlot, "%tot_passed");
    auto totalFailed = std::make_shared<sph::LoadInst>(sph::Type::getI32(), failedSlot, "%tot_failed");
    curBb->addInstruction(totalPassed);
    curBb->addInstruction(totalFailed);
    curBb->addInstruction(std::make_shared<sph::CallInst>(
        "sph_test_summary",
        std::vector<std::shared_ptr<sph::IRValue>>{
            sph::ConstantInt::get(static_cast<int64_t>(activeTests.size()), sph::Type::getI32()),
            totalPassed,
            totalFailed,
            sph::ConstantInt::get(static_cast<int64_t>(ignoredCount), sph::Type::getI32())
        },
        sph::Type::getVoid(), "%t_summary"));

    auto hasFail = std::make_shared<sph::BinaryInst>(
        sph::IROpcode::NotEqual, totalFailed, sph::ConstantInt::get(0, sph::Type::getI32()), sph::Type::getBool(), "%has_fail");
    auto exitCode = std::make_shared<sph::CastInst>(hasFail, sph::Type::getI32(), "%exit_code");
    curBb->addInstruction(hasFail);
    curBb->addInstruction(exitCode);
    curBb->addInstruction(std::make_shared<sph::RetInst>(exitCode));

    irModule->addFunction(std::move(runnerMain));

    sph::IRVerifier verifier;
    std::vector<std::string> verifierErrors;
    if (!verifier.verify(*irModule, verifierErrors)) {
        std::cerr << "IR verification failed for test harness (" << verifierErrors.size() << " errors)\n";
        for (const auto& e : verifierErrors) std::cerr << "  " << e << "\n";
        return 1;
    }

    if (optLevel != sph::OptimizationLevel::O0) {
        auto pm = sph::PassManager::createForLevel(optLevel);
        pm.setVerifyEachPass(verifyEachPass);
        pm.run(*irModule);
        if (pm.hasVerificationErrors()) {
            return 1;
        }
        verifierErrors.clear();
        if (!verifier.verify(*irModule, verifierErrors)) {
            std::cerr << "IR verification failed after test optimization (" << verifierErrors.size() << " errors)\n";
            for (const auto& e : verifierErrors) std::cerr << "  " << e << "\n";
            return 1;
        }
    }

    RuntimeDeps deps = analyzeModuleRuntimeDeps(*irModule);
    bool linkNet = false;
    auto runtimeLibs = resolveModularRuntimeLibs(deps, linkNet);
    std::filesystem::path guiLib = deps.needsGui ? findGuiRuntimeLibrary() : std::filesystem::path();

    std::filesystem::path tempDir = std::filesystem::temp_directory_path();
    std::string stem = srcP.stem().string();
    std::filesystem::path asmPath = tempDir / (stem + "_sphtest.s");
    std::filesystem::path exePath = tempDir / (stem + "_sphtest" + target.getExecutableExtension());

    {
        std::ofstream asmOut(asmPath);
        sph::X86_64CodeGen codegen(asmOut);
        codegen.setTarget(target);
        codegen.setDebugInfo(debugInfo);
        codegen.setOptimizationLevel(optLevel);
        codegen.generate(*irModule);
    }

    sph::Linker linker;
    std::string errMsg;
    std::string optStr = (optLevel != sph::OptimizationLevel::O0) ? sph::optimizationLevelToString(optLevel) : "";
    bool linked = linker.linkExecutable(asmPath, exePath, runtimeLibs, errMsg, optStr, debugInfo, target,
                                        false, guiLib, "", {}, {}, linkNet, sanitizeFlags);
    std::error_code ec;
    std::filesystem::remove(asmPath, ec);
    if (!linked) {
        std::cerr << "error linking test runner: " << errMsg << "\n";
        return 1;
    }

    auto runRes = sph::Process::run(exePath.string(), {});
    std::filesystem::remove(exePath, ec);
    return runRes.started ? runRes.exitCode : 1;
}

int cmdTest(const std::string& path, sph::OptimizationLevel optLevel = sph::OptimizationLevel::O0, bool debugInfo = false,
            const sph::Target& target = sph::Target::getHostTarget(),
            const std::string& filter = "", bool checkBounds = true,
            const std::string& sanitizeFlags = "", bool verifyEachPass = false) {
    if (!path.empty()) {
        if (std::filesystem::is_directory(path)) {
            std::vector<std::filesystem::path> testFiles;
            for (const auto& entry : std::filesystem::recursive_directory_iterator(path)) {
                if (entry.is_regular_file() && entry.path().extension() == ".sph") {
                    testFiles.push_back(entry.path());
                }
            }
            std::sort(testFiles.begin(), testFiles.end());
            if (testFiles.empty()) {
                std::cout << "No .sph test files found in directory: " << path << "\n";
                return 0;
            }
            int failures = 0;
            for (const auto& tf : testFiles) {
                if (runSphTestFile(tf.string(), filter, optLevel, debugInfo, target, checkBounds, sanitizeFlags, verifyEachPass) != 0) {
                    failures++;
                }
            }
            return failures == 0 ? 0 : 1;
        }
        return runSphTestFile(path, filter, optLevel, debugInfo, target, checkBounds, sanitizeFlags, verifyEachPass);
    }

    if (std::filesystem::exists("sph.toml") && std::filesystem::is_directory("tests")) {
        return cmdTest("tests", optLevel, debugInfo, target, filter, checkBounds, sanitizeFlags, verifyEachPass);
    }

    std::vector<std::filesystem::path> candidates;
    std::filesystem::path exeDir = getExecutableDir();
    std::vector<std::filesystem::path> testBins = {
        exeDir / "sph_tests.exe",
        exeDir / "sph_tests",
        exeDir.parent_path() / "build" / "bin" / "sph_tests.exe",
        "build/bin/sph_tests.exe",
        "bin/sph_tests.exe"
    };
    for (const auto& tb : testBins) {
        if (std::filesystem::exists(tb)) {
            std::cout << "Executing SantientPHP test suite (" << tb.string() << ")...\n";
            auto res = sph::Process::run(tb.string(), {});
            return res.started ? res.exitCode : 1;
        }
    }
    std::cout << "No test suite executable found. Specify a test file or directory: sphc test <path>\n";
    return 1;
}

int cmdClean() {
    std::cout << "Cleaning SantientPHP build artifacts...\n";
    std::error_code ec;
    size_t removedCount = 0;
    for (const auto& entry : std::filesystem::directory_iterator(".")) {
        if (!entry.is_regular_file()) continue;
        std::string ext = entry.path().extension().string();
        if (ext == ".asm" || ext == ".ll" || ext == ".o" || ext == ".obj") {
            std::filesystem::remove(entry.path(), ec);
            if (!ec) {
                std::cout << "  removed: " << entry.path().filename().string() << "\n";
                ++removedCount;
            }
        }
    }
    if (std::filesystem::exists(".sph_cache")) {
        std::filesystem::remove_all(".sph_cache", ec);
        std::cout << "  removed: .sph_cache/\n";
        ++removedCount;
    }
    std::cout << "Clean complete (" << removedCount << " items removed).\n";
    return 0;
}

int cmdDoc(const std::string& inputPath, const std::string& outputPath, std::string_view format,
           const std::string& docTitle) {
    sph::SourceManager sourceManager;
    sph::DocExtractor extractor(sourceManager);
    sph::DocProject project;

    if (!docTitle.empty()) {
        project.title = docTitle;
    } else {
        auto manifest = sph::Manifest::findInPath(".");
        if (manifest && !manifest->projectName.empty()) {
            project.title = manifest->projectName + " API Reference";
            project.version = manifest->version;
        } else {
            project.title = "SantientPHP API Reference";
        }
    }

    std::vector<std::filesystem::path> filesToDoc;

    if (!inputPath.empty() && std::filesystem::is_directory(inputPath)) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(inputPath)) {
            if (entry.is_regular_file() && entry.path().extension() == ".sph") {
                filesToDoc.push_back(entry.path());
            }
        }
    } else if (!inputPath.empty() && std::filesystem::exists(inputPath)) {
        filesToDoc.push_back(inputPath);
    } else {
        // Look in current dir / src
        if (std::filesystem::exists("src") && std::filesystem::is_directory("src")) {
            for (const auto& entry : std::filesystem::recursive_directory_iterator("src")) {
                if (entry.is_regular_file() && entry.path().extension() == ".sph") {
                    filesToDoc.push_back(entry.path());
                }
            }
        } else {
            for (const auto& entry : std::filesystem::directory_iterator(".")) {
                if (entry.is_regular_file() && entry.path().extension() == ".sph") {
                    filesToDoc.push_back(entry.path());
                }
            }
        }
    }

    if (filesToDoc.empty()) {
        std::cerr << "error: no .sph source files found to document\n";
        return 1;
    }

    for (const auto& p : filesToDoc) {
        auto fileIdOpt = sourceManager.loadFile(p);
        if (!fileIdOpt) {
            std::cerr << "warning: could not load " << p.string() << "\n";
            continue;
        }

        sph::DiagnosticEmitter emitter(sourceManager);
        sph::Parser parser(*fileIdOpt, sourceManager, &emitter, nullptr, g_runtimeDefaults.includePaths);
        auto program = parser.parseProgram();
        if (!program || emitter.hasErrors()) {
            std::cerr << "warning: errors parsing " << p.string() << ", documentation may be partial\n";
        }

        if (program) {
            auto mod = extractor.extractModule(*fileIdOpt, *program);
            project.modules.push_back(std::move(mod));
        }
    }

    std::string fmt = format.empty() ? "html" : std::string(format);
    std::filesystem::path out = outputPath;
    if (out.empty()) {
        if (filesToDoc.size() == 1 && !std::filesystem::is_directory(inputPath) && !inputPath.empty()) {
            std::string ext = (fmt == "md" || fmt == "markdown") ? ".md" : ".html";
            out = std::filesystem::path("docs") / (std::filesystem::path(inputPath).stem().string() + ext);
        } else {
            std::string ext = (fmt == "md" || fmt == "markdown") ? "index.md" : "index.html";
            out = std::filesystem::path("docs") / ext;
        }
    }

    sph::DocGenerator generator;
    if (!generator.generateToFile(project, out, fmt)) {
        std::cerr << "error: failed to write documentation to '" << out.string() << "'\n";
        return 1;
    }

    std::cout << "sphc: generated documentation (" << project.modules.size() << " module(s)) in " << out.string() << "\n";
    return 0;
}

int cmdNew(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "error: missing project name for 'new'\n";
        return 1;
    }
    std::string projectName = argv[2];
    sph::ProjectTemplate tmpl = sph::ProjectTemplate::CLI;
    for (int i = 3; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--template=gui" || arg == "--gui") {
            tmpl = sph::ProjectTemplate::GUI;
        } else if (arg == "--template=web" || arg == "--web") {
            tmpl = sph::ProjectTemplate::Web;
        } else if (arg == "--template=lib" || arg == "--lib") {
            tmpl = sph::ProjectTemplate::Lib;
        } else if (arg == "--template=cli" || arg == "--cli") {
            tmpl = sph::ProjectTemplate::CLI;
        }
    }
    std::string err;
    if (!sph::PackageManager::createProject(projectName, ".", tmpl, err)) {
        std::cerr << "error: " << err << "\n";
        return 1;
    }
    std::cout << "sphc: created project '" << projectName << "'\n";
    return 0;
}

int cmdInit() {
    std::string err;
    if (!sph::PackageManager::initProject(".", err)) {
        std::cerr << "error: " << err << "\n";
        return 1;
    }
    std::cout << "sphc: initialized project in current directory\n";
    return 0;
}

int cmdPkg(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Usage: sphc pkg <subcommand> [options]\n\n"
                  << "Subcommands:\n"
                  << "  add <name> [--path=<path> | --git=<url>]   Add a dependency\n"
                  << "  lock                                      Generate/update sph.lock\n"
                  << "  verify                                    Verify dependencies match sph.lock\n"
                  << "  restore                                   Restore git dependencies pinned in sph.lock\n"
                  << "  list                                      List dependencies\n";
        return 1;
    }

    std::string_view subcmd = argv[2];
    std::string err;

    if (subcmd == "list") {
        auto deps = sph::PackageManager::listDependencies(".", err);
        if (!err.empty()) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        std::cout << "Dependencies (" << deps.size() << "):\n";
        for (const auto& d : deps) {
            std::cout << "  " << d.name;
            if (!d.path.empty()) std::cout << " (path: " << d.path << ")";
            if (!d.gitUrl.empty()) std::cout << " (git: " << d.gitUrl << ")";
            if (!d.version.empty()) std::cout << " [version: " << d.version << "]";
            std::cout << "\n";
        }
        return 0;
    }

    if (subcmd == "add") {
        if (argc < 4) {
            std::cerr << "error: missing dependency name for 'pkg add'\n";
            return 1;
        }
        std::string depName = argv[3];
        std::string loc;
        bool isGit = false;

        for (int i = 4; i < argc; ++i) {
            std::string_view arg = argv[i];
            if (arg.rfind("--path=", 0) == 0) {
                loc = std::string(arg.substr(7));
                isGit = false;
            } else if (arg.rfind("--git=", 0) == 0) {
                loc = std::string(arg.substr(6));
                isGit = true;
            } else {
                std::cerr << "error: unknown option '" << arg << "' for 'pkg add'\n";
                return 1;
            }
        }

        if (loc.empty()) {
            std::cerr << "error: must specify --path=<path> or --git=<url>\n";
            return 1;
        }

        if (!sph::PackageManager::addDependency(".", depName, loc, isGit, err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }

        std::cout << "sphc: added dependency '" << depName << "'\n";
        return 0;
    }

    if (subcmd == "lock") {
        if (!sph::PackageManager::generateLockfile(".", err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        std::cout << "sphc: generated sph.lock successfully\n";
        return 0;
    }

    if (subcmd == "verify") {
        std::string pubkeyHex;
        for (int i = 3; i < argc; ++i) {
            std::string_view arg = argv[i];
            if (arg.rfind("--pubkey=", 0) == 0) {
                pubkeyHex = std::string(arg.substr(9));
            } else {
                std::cerr << "error: unknown option '" << arg << "' for 'pkg verify'\n";
                return 1;
            }
        }
        if (!sph::PackageManager::verifyLockfile(".", err, pubkeyHex)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        std::cout << "sphc: verified sph.lock successfully\n";
        return 0;
    }

    if (subcmd == "restore") {
        if (!sph::PackageManager::restoreDependencies(".", err)) {
            std::cerr << "error: " << err << "\n";
            return 1;
        }
        std::cout << "sphc: restored locked dependencies successfully\n";
        return 0;
    }

    std::cerr << "error: unknown pkg subcommand '" << subcmd << "'\n";
    return 1;
}

} // namespace

int cmdLint(const std::string& targetPath, bool denyWarnings, const std::string& format) {
    sph::LintEngine engine;
    std::vector<std::filesystem::path> files;
    std::filesystem::path root = targetPath.empty() ? std::filesystem::path(".") : std::filesystem::path(targetPath);
    std::error_code ec;
    if (std::filesystem::is_directory(root, ec)) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
            if (entry.is_regular_file() && entry.path().extension() == ".sph") {
                files.push_back(entry.path());
            }
        }
        std::sort(files.begin(), files.end());
    } else {
        files.push_back(root);
    }

    std::vector<sph::LintIssue> allIssues;
    for (const auto& f : files) {
        std::ifstream ifs(f, std::ios::binary);
        if (!ifs.is_open()) {
            std::cerr << "error: cannot open '" << f.string() << "'\n";
            return 1;
        }
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        auto issues = engine.lintSource(f.string(), content);
        allIssues.insert(allIssues.end(), issues.begin(), issues.end());
    }

    if (format == "json") {
        std::cout << sph::LintEngine::formatJson(allIssues) << "\n";
    } else if (format == "sarif") {
        std::cout << sph::LintEngine::formatSarif(allIssues) << "\n";
    } else {
        std::string txt = sph::LintEngine::formatText(allIssues);
        if (!txt.empty()) std::cout << txt;
        else std::cout << "lint: 0 issues found across " << files.size() << " file(s)\n";
    }

    bool hasErrors = false;
    bool hasWarnings = false;
    for (const auto& is : allIssues) {
        if (is.severity == sph::LintSeverity::Error) hasErrors = true;
        if (is.severity == sph::LintSeverity::Warning) hasWarnings = true;
    }
    if (hasErrors || (denyWarnings && hasWarnings)) return 1;
    return 0;
}

static void instrumentFunctionProfiling(sph::IRModule& module) {
    for (auto& fn : module.getFunctions()) {
        if (!fn || fn->isDeclaration() || fn->getBlocks().empty()) continue;
        auto nameConst = sph::ConstantString::get(fn->getName());
        auto& entryBb = fn->getBlocks().front();
        if (entryBb) {
            auto& entryInsts = entryBb->getInstructions();
            size_t insertPos = 0;
            while (insertPos < entryInsts.size() &&
                   entryInsts[insertPos] &&
                   entryInsts[insertPos]->getOpcode() == sph::IROpcode::Alloca) {
                ++insertPos;
            }
            auto enterCall = std::make_shared<sph::CallInst>(
                "sph_prof_func_enter",
                std::vector<std::shared_ptr<sph::IRValue>>{nameConst},
                sph::Type::getVoid(),
                "");
            entryBb->insertInstruction(insertPos, enterCall);
        }
        for (auto& bb : fn->getBlocks()) {
            if (!bb) continue;
            auto& insts = bb->getInstructions();
            for (size_t i = 0; i < insts.size(); ++i) {
                if (insts[i] && insts[i]->getOpcode() == sph::IROpcode::Ret) {
                    auto exitCall = std::make_shared<sph::CallInst>(
                        "sph_prof_func_exit",
                        std::vector<std::shared_ptr<sph::IRValue>>{nameConst},
                        sph::Type::getVoid(),
                        "");
                    bb->insertInstruction(i, exitCall);
                    ++i;
                }
            }
        }
        fn->invalidateDefUse();
    }
}

int cmdProfile(const std::string& path, bool forceDynamic, sph::OptimizationLevel optLevel,
               const sph::Target& target, bool profileMem, bool profileFuncs,
               const std::string& traceOutPath, const std::string& runtimeTraceOutPath,
               bool verifyEachPass = false) {
    sph::CompileProfiler profiler;
    sph::SourceManager sm;
    sph::DiagnosticEmitter emitter(sm, &std::cerr);

    uint32_t fileId = 0;
    {
        sph::ScopedProfileStage st(&profiler, "LoadFile");
        auto optId = sm.loadFile(path);
        if (!optId) {
            std::cerr << "error: could not open file '" << path << "'\n";
            return 1;
        }
        fileId = *optId;
    }

    {
        sph::ScopedProfileStage st(&profiler, "Lex");
        sph::Lexer lex(fileId, sm);
        (void)lex.tokenizeAll();
    }

    std::unique_ptr<sph::ProgramAST> program;
    {
        sph::ScopedProfileStage st(&profiler, "Parser");
        sph::Parser parser(fileId, sm, &emitter);
        program = parser.parseProgram();
        if (emitter.hasErrors() || !program) return 1;
    }

    {
        sph::ScopedProfileStage st(&profiler, "SemanticAndBorrowCheck");
        sph::SemanticAnalyzer analyzer(emitter);
        if (forceDynamic) analyzer.setDynamicMode(true);
        if (!analyzer.analyze(*program) || emitter.hasErrors()) return 1;
    }

    std::unique_ptr<sph::IRModule> irModule;
    {
        sph::ScopedProfileStage st(&profiler, "IRGen");
        sph::IRGenerator irGen;
        irModule = irGen.generate(*program, path, &sm);
        if (!irModule) return 1;
    }

    {
        sph::ScopedProfileStage st(&profiler, "Optimizer");
        auto pm = sph::PassManager::createForLevel(optLevel);
        pm.setVerifyEachPass(verifyEachPass);
        pm.setProfiler(&profiler);
        pm.run(*irModule);
        if (pm.hasVerificationErrors()) return 1;
    }

    if (profileFuncs || !runtimeTraceOutPath.empty()) {
        instrumentFunctionProfiling(*irModule);
    }
    injectRuntimeLimits(*irModule);

    std::filesystem::path srcPath(path);
    std::filesystem::path tempAsm = std::filesystem::temp_directory_path() / (srcPath.stem().string() + "_prof.s");
    std::filesystem::path tempExe = std::filesystem::temp_directory_path() / (srcPath.stem().string() + "_prof" + target.getExecutableExtension());
    {
        sph::ScopedProfileStage st(&profiler, "X86_64CodeGen");
        std::ofstream out(tempAsm);
        sph::X86_64CodeGen cg(out);
        cg.setTarget(target);
        cg.setOptimizationLevel(optLevel);
        cg.generate(*irModule);
    }

    {
        sph::ScopedProfileStage st(&profiler, "Linker");
        auto deps = analyzeModuleRuntimeDeps(*irModule);
        bool linkNet = false;
        auto libs = resolveModularRuntimeLibs(deps, linkNet);
        sph::Linker linker;
        std::string errMsg;
        if (!linker.linkExecutable(tempAsm, tempExe, libs, errMsg,
                                   sph::optimizationLevelToString(optLevel), false, target,
                                   false, "", "", {}, {}, linkNet)) {
            std::cerr << "error: " << errMsg << "\n";
            std::error_code ec;
            std::filesystem::remove(tempAsm, ec);
            return 1;
        }
    }

    std::cout << profiler.formatSummary();
    if (!traceOutPath.empty()) {
        if (profiler.writeChromeTrace(traceOutPath)) {
            std::cout << "Wrote Chrome trace to: " << traceOutPath << "\n";
        }
    }

    int runRc = 0;
    if (profileMem || profileFuncs || !runtimeTraceOutPath.empty()) {
#if defined(_WIN32)
        if (profileMem) _putenv_s("SPH_MEM_PROFILE", "1");
        if (profileFuncs) _putenv_s("SPH_FUNC_PROFILE", "1");
        if (!runtimeTraceOutPath.empty()) _putenv_s("SPH_TRACE_OUT", runtimeTraceOutPath.c_str());
#else
        if (profileMem) setenv("SPH_MEM_PROFILE", "1", 1);
        if (profileFuncs) setenv("SPH_FUNC_PROFILE", "1", 1);
        if (!runtimeTraceOutPath.empty()) setenv("SPH_TRACE_OUT", runtimeTraceOutPath.c_str(), 1);
#endif
        auto r = sph::Process::run(tempExe.string(), {});
        runRc = r.started ? r.exitCode : 1;
#if defined(_WIN32)
        _putenv_s("SPH_MEM_PROFILE", "0");
        _putenv_s("SPH_FUNC_PROFILE", "0");
        _putenv_s("SPH_TRACE_OUT", "");
#else
        unsetenv("SPH_MEM_PROFILE");
        unsetenv("SPH_FUNC_PROFILE");
        unsetenv("SPH_TRACE_OUT");
#endif
    }

    std::error_code ec;
    std::filesystem::remove(tempAsm, ec);
    std::filesystem::remove(tempExe, ec);
    return runRc;
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        printHelp();
        return 0;
    }

    std::string_view arg1 = argv[1];

    if (arg1 == "-v" || arg1 == "--version") {
        printVersion();
        return 0;
    }

    if (arg1 == "-h" || arg1 == "--help") {
        printHelp();
        return 0;
    }

    if (arg1 == "targets" || arg1 == "--list-targets") {
        printTargets();
        return 0;
    }

    if (arg1 == "bench" || arg1 == "benchmark") {
        auto res = sph::Process::run("python", {"tools/benchmarks/run_benchmarks.py"});
        return res.started ? res.exitCode : 1;
    }

    if (arg1 == "lsp") {
        sph::lsp::LspServer server;
        return server.run(std::cin, std::cout);
    }

    if (arg1 == "dap") {
        sph::dap::DapServer dapServer;
        return dapServer.run(std::cin, std::cout);
    }

    if (arg1 == "explain") {
        if (argc < 3) {
            std::cerr << "error: missing diagnostic code argument (e.g. 'sphc explain E0308')\n";
            return 1;
        }
        std::string info = sph::formatDiagnosticExplanation(argv[2]);
        if (info.empty()) {
            std::cerr << "error: unknown diagnostic code '" << argv[2] << "'\n";
            return 1;
        }
        std::cout << info;
        return 0;
    }

    if (arg1 == "init") {
        return cmdInit();
    }

    if (arg1 == "new") {
        if (argc < 3) {
            std::cerr << "error: missing project name for 'new'\n";
            return 1;
        }
        return cmdNew(argc, argv);
    }

    if (arg1 == "pkg") {
        return cmdPkg(argc, argv);
    }

    std::string srcFile;
    std::string outPath;
    std::string targetStr;
    bool targetExplicit = false;
    bool forceDynamic = false;
    bool modeExplicit = false;
    sph::OptimizationLevel optLevel = sph::OptimizationLevel::O0;
    bool optSpecified = false;
    bool debugInfo = false;
    bool debugSpecified = false;
    bool checkOnly = false;
    bool toStdout = false;
    std::string docFormat = "html";
    std::string docTitle;
    bool isGui = false;
    bool subsystemExplicit = false;
    bool checkBounds = true;
    bool boundsExplicit = false;
    bool useLlvmBackend = false;
    bool noPie = false;
    bool noCache = false;
    bool cacheStats = false;
    sph::DiagnosticFormat diagFormat = sph::DiagnosticFormat::Text;
#ifndef NDEBUG
    bool verifyEachPass = true;
#else
    bool verifyEachPass = false;
#endif
    bool explicitVerifyPasses = false;
    std::string sanitizeFlags;
    std::string testFilter;
    bool denyWarnings = false;
    bool profileTime = false;
    bool profileMem = false;
    bool profileFuncs = false;
    std::string traceOutPath;
    std::string runtimeTraceOutPath;
    std::string iconPath;
    std::string configPath;
    bool configExplicit = false;
    std::optional<int64_t> cliMemoryLimit;
    bool noColorExplicit = false;
    std::vector<std::string> extraLibs;
    std::vector<std::filesystem::path> libSearchPaths;

    for (int i = 2; i < argc; ++i) {
        std::string_view a = argv[i];
        if (a == "-o" && i + 1 < argc) {
            outPath = argv[++i];
        } else if (a.rfind("--config=", 0) == 0) {
            configPath = std::string(a.substr(9));
            configExplicit = true;
        } else if (a == "--config" && i + 1 < argc) {
            configPath = argv[++i];
            configExplicit = true;
        } else if (a.rfind("--memory-limit=", 0) == 0) {
            auto lim = sph::IniConfig::parseByteSize(a.substr(15));
            if (!lim) {
                std::cerr << "error: invalid --memory-limit value '" << a.substr(15) << "'\n";
                return 1;
            }
            cliMemoryLimit = *lim;
        } else if (a == "--no-color") {
            noColorExplicit = true;
        } else if (a == "-l" && i + 1 < argc) {
            extraLibs.push_back(argv[++i]);
        } else if (a.rfind("-l", 0) == 0 && a.size() > 2) {
            extraLibs.push_back(std::string(a.substr(2)));
        } else if (a == "-L" && i + 1 < argc) {
            libSearchPaths.push_back(argv[++i]);
        } else if (a.rfind("-L", 0) == 0 && a.size() > 2) {
            libSearchPaths.push_back(std::string(a.substr(2)));
        } else if ((a == "-t" || a == "--target") && i + 1 < argc) {
            targetStr = argv[++i];
            targetExplicit = true;
        } else if (a.rfind("--target=", 0) == 0) {
            targetStr = std::string(a.substr(9));
            targetExplicit = true;
        } else if (a == "--gui" || a == "--subsystem=windows" || a == "--subsystem=gui") {
            isGui = true;
            subsystemExplicit = true;
        } else if (a == "--subsystem=console") {
            isGui = false;
            subsystemExplicit = true;
        } else if (a == "--check-bounds") {
            checkBounds = true;
            boundsExplicit = true;
        } else if (a == "--no-bounds-check") {
            checkBounds = false;
            boundsExplicit = true;
        } else if (a == "--release") {
            if (!optSpecified) {
                optLevel = sph::OptimizationLevel::O2;
                optSpecified = true;
            }
        } else if (a == "--no-pie") {
            noPie = true;
        } else if (a == "--no-cache") {
            noCache = true;
        } else if (a == "--cache-stats") {
            cacheStats = true;
        } else if (a.rfind("--diagnostics-format=", 0) == 0) {
            std::string fmt = std::string(a.substr(21));
            if (fmt == "json") {
                diagFormat = sph::DiagnosticFormat::Json;
            } else if (fmt == "text") {
                diagFormat = sph::DiagnosticFormat::Text;
            } else {
                std::cerr << "error: unknown --diagnostics-format '" << fmt << "' (expected 'text' or 'json')\n";
                return 1;
            }
        } else if (a == "--verify-each-pass") {
            verifyEachPass = true;
            explicitVerifyPasses = true;
        } else if (a == "--no-verify-each-pass") {
            verifyEachPass = false;
        } else if (a == "--deny-warnings") {
            denyWarnings = true;
        } else if (a == "--profile-time") {
            profileTime = true;
        } else if (a == "--profile-mem") {
            profileMem = true;
        } else if (a == "--profile-funcs" || a == "--instrument-funcs") {
            profileFuncs = true;
        } else if (a.rfind("--trace-out=", 0) == 0) {
            traceOutPath = std::string(a.substr(12));
        } else if (a.rfind("--runtime-trace-out=", 0) == 0) {
            runtimeTraceOutPath = std::string(a.substr(20));
        } else if (a.rfind("--backend=", 0) == 0) {
            std::string b = std::string(a.substr(10));
            if (b == "llvm") {
                useLlvmBackend = true;
            } else if (b == "native") {
                useLlvmBackend = false;
            } else {
                std::cerr << "error: unknown backend '" << b << "' (expected 'native' or 'llvm')\n";
                return 1;
            }
        } else if (a == "--backend" && i + 1 < argc) {
            std::string b = argv[++i];
            if (b == "llvm") {
                useLlvmBackend = true;
            } else if (b == "native") {
                useLlvmBackend = false;
            } else {
                std::cerr << "error: unknown backend '" << b << "' (expected 'native' or 'llvm')\n";
                return 1;
            }
        } else if (a.rfind("--sanitize=", 0) == 0) {
            sanitizeFlags = std::string(a.substr(11));
        } else if (a.rfind("--filter=", 0) == 0) {
            testFilter = std::string(a.substr(9));
        } else if (a == "--filter" && i + 1 < argc) {
            testFilter = argv[++i];
        } else if (a.rfind("--format=", 0) == 0) {
            docFormat = std::string(a.substr(9));
        } else if (a.rfind("--title=", 0) == 0) {
            docTitle = std::string(a.substr(8));
        } else if (a == "--list-targets") {
            printTargets();
            return 0;
        } else if (a == "--check") {
            checkOnly = true;
        } else if (a == "--stdout") {
            toStdout = true;
        } else if (a == "-g" || a == "-g1" || a == "-g2" || a == "-g3") {
            debugInfo = true;
            debugSpecified = true;
        } else if (a == "-g0") {
            debugInfo = false;
            debugSpecified = true;
        } else if (a == "-O0") {
            optLevel = sph::OptimizationLevel::O0;
            optSpecified = true;
        } else if (a == "-O1") {
            optLevel = sph::OptimizationLevel::O1;
            optSpecified = true;
        } else if (a == "-O2" || a == "-O") {
            optLevel = sph::OptimizationLevel::O2;
            optSpecified = true;
        } else if (a == "-O3") {
            optLevel = sph::OptimizationLevel::O3;
            optSpecified = true;
        } else if (a == "-Os") {
            optLevel = sph::OptimizationLevel::Os;
            optSpecified = true;
        } else if (a == "-Oz") {
            optLevel = sph::OptimizationLevel::Oz;
            optSpecified = true;
        } else if (a == "--mode=dynamic" || a == "--compat-php") {
            forceDynamic = true;
            modeExplicit = true;
        } else if (a == "--mode=transitional") {
            forceDynamic = true;
            modeExplicit = true;
        } else if (a == "--mode=strict") {
            forceDynamic = false;
            modeExplicit = true;
        } else if (a == "--verbose") {
            g_runtimeDefaults.verboseCodegen = true;
        } else if (!a.empty() && a[0] == '-') {
            std::cerr << "error: unknown option '" << a << "'\n";
            return 1;
        } else if (!a.empty() && srcFile.empty()) {
            srcFile = std::string(a);
        } else {
            std::cerr << "error: unexpected positional argument '" << a << "'\n";
            return 1;
        }
    }

    std::optional<sph::IniConfig> iniCfg;
    if (configExplicit) {
        std::string iniErr;
        iniCfg = sph::IniConfig::loadFromFile(configPath, &iniErr);
        if (!iniCfg) {
            std::cerr << "error: " << iniErr << "\n";
            return 1;
        }
    } else if (auto discoveredIni = sph::IniConfig::discoverDefaultPath(getExecutableDir())) {
        iniCfg = sph::IniConfig::loadFromFile(*discoveredIni);
    }

    if (iniCfg) {
        if (iniCfg->colorDiagnostics) {
            g_runtimeDefaults.colorDiagnostics = *iniCfg->colorDiagnostics;
        }
        if (iniCfg->showSourceContext) {
            g_runtimeDefaults.showSourceContext = *iniCfg->showSourceContext;
        }
        if (iniCfg->memoryLimitBytes) {
            g_runtimeDefaults.memoryLimitBytes = *iniCfg->memoryLimitBytes;
        }
        if (iniCfg->arenaInitialBytes) {
            g_runtimeDefaults.arenaInitialBytes = *iniCfg->arenaInitialBytes;
        }
        if (iniCfg->allowUrlFopen) {
            g_runtimeDefaults.allowUrlFopen = *iniCfg->allowUrlFopen;
        }
        if (iniCfg->verboseCodegen) {
            g_runtimeDefaults.verboseCodegen = *iniCfg->verboseCodegen;
        }
        if (iniCfg->runtimePath) {
            g_runtimeDefaults.runtimePath = *iniCfg->runtimePath;
        }
        for (const auto& ip : iniCfg->includePaths) {
            g_runtimeDefaults.includePaths.emplace_back(ip);
        }
    }

    if (arg1 == "doctor") {
        sph::Doctor doctor;
        std::optional<std::filesystem::path> explicitDocCfg;
        if (configExplicit) explicitDocCfg = std::filesystem::path(configPath);
        return doctor.report(std::cout, explicitDocCfg);
    }
    if (noColorExplicit) {
        g_runtimeDefaults.colorDiagnostics = false;
    }
    if (cliMemoryLimit) {
        g_runtimeDefaults.memoryLimitBytes = *cliMemoryLimit;
    }

    if (targetStr.empty()) {
        auto manifest = sph::Manifest::findInPath(".");
        if (!configExplicit && manifest && !manifest->targetTriple.empty() && manifest->targetTriple != "host") {
            targetStr = manifest->targetTriple;
        } else if (iniCfg && iniCfg->defaultTarget && !iniCfg->defaultTarget->empty() &&
                   *iniCfg->defaultTarget != "host") {
            targetStr = *iniCfg->defaultTarget;
        }
    }

    sph::Target target = sph::Target::getHostTarget();
    if (!targetStr.empty() && targetStr != "host") {
        auto parsed = sph::Target::parse(targetStr);
        if (!parsed) {
            std::cerr << "error: unknown or unsupported target triple '" << targetStr << "'\n";
            std::cerr << "note: run 'sphc --list-targets' to view all supported targets\n";
            return 1;
        }
        target = *parsed;
    }

    if (!optSpecified && !(debugSpecified && debugInfo)) {
        auto manifest = sph::Manifest::findInPath(".");
        if (!configExplicit && manifest && !manifest->optimization.empty()) {
            if (auto mOpt = sph::IniConfig::parseOptLevel(manifest->optimization)) {
                optLevel = *mOpt;
            }
        } else if (iniCfg && iniCfg->defaultOptimization) {
            optLevel = *iniCfg->defaultOptimization;
        }
    }

    if (!debugSpecified && !optSpecified) {
        auto manifest = sph::Manifest::findInPath(".");
        if (!configExplicit && manifest && (manifest->buildMode == "debug" || manifest->optimization == "debug")) {
            debugInfo = true;
        } else if (iniCfg && iniCfg->debugSymbols) {
            debugInfo = *iniCfg->debugSymbols;
        }
    }

    {
        auto manifest = sph::Manifest::findInPath(".");
        if (manifest) {
            if (!subsystemExplicit && manifest->isGuiSubsystem()) {
                isGui = true;
            }
            if (iconPath.empty() && !manifest->icon.empty()) {
                iconPath = manifest->icon;
            }
        }
    }

    if (!boundsExplicit && debugInfo) {
        checkBounds = true;
    }

    {
        auto manifest = sph::Manifest::findInPath(".");
        if (manifest && !modeExplicit && manifest->isDynamicMode()) {
            forceDynamic = true;
        }
    }

    if (srcFile.empty() && (arg1 == "check" || arg1 == "ir" || arg1 == "emit-asm" ||
                            arg1 == "emit-llvm" || arg1 == "build" || arg1 == "run" || arg1 == "fmt" ||
                            arg1 == "inspect" || arg1 == "profile")) {
        auto manifest = sph::Manifest::findInPath(".");
        if (manifest && !manifest->entry.empty()) {
            srcFile = manifest->entry;
        }
    }

    if (arg1 == "inspect") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'inspect'\n";
            return 1;
        }
        std::string stage;
        for (int i = 2; i < argc; ++i) {
            std::string_view a = argv[i];
            if (a == "--tokens" || a == "--ast" || a == "--ir" || a == "--asm" || a == "--llvm" ||
                a == "-tokens" || a == "-ast" || a == "-ir" || a == "-asm" || a == "-llvm" ||
                a == "tokens" || a == "ast" || a == "ir" || a == "asm" || a == "llvm") {
                stage = std::string(a);
            }
        }
        return cmdInspect(srcFile, stage, forceDynamic, optLevel, debugInfo, target);
    }

    if (arg1 == "tokens") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'tokens'\n";
            return 1;
        }
        return cmdTokens(srcFile);
    }

    if (arg1 == "ast") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'ast'\n";
            return 1;
        }
        return cmdAst(srcFile);
    }

    if (arg1 == "check") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'check'\n";
            return 1;
        }
        return cmdCheck(srcFile, forceDynamic, optLevel, diagFormat);
    }

    if (arg1 == "ir") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'ir'\n";
            return 1;
        }
        return cmdIr(srcFile, forceDynamic, optLevel, checkBounds, verifyEachPass);
    }

    if (arg1 == "emit-asm") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'emit-asm'\n";
            return 1;
        }
        return cmdEmitAsm(srcFile, outPath, forceDynamic, optLevel, debugInfo, target, nullptr, checkBounds, nullptr, verifyEachPass);
    }

    if (arg1 == "emit-llvm") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'emit-llvm'\n";
            return 1;
        }
        return cmdEmitLlvm(srcFile, outPath, forceDynamic, optLevel, debugInfo, target, checkBounds, nullptr, verifyEachPass);
    }

    if (arg1 == "build") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'build'\n";
            return 1;
        }
        sph::CompileProfiler buildProf;
        if (profileTime || !traceOutPath.empty()) {
            buildProf.startStage("Build");
        }
        int brc = cmdBuild(srcFile, outPath, forceDynamic, optLevel, debugInfo, target, isGui, iconPath,
                           extraLibs, libSearchPaths, subsystemExplicit, checkBounds, sanitizeFlags,
                           useLlvmBackend, noPie, noCache, verifyEachPass, explicitVerifyPasses, cacheStats, diagFormat);
        if (profileTime || !traceOutPath.empty()) {
            buildProf.endStage("Build");
            if (profileTime) {
                std::cout << buildProf.formatSummary();
            }
            if (!traceOutPath.empty() && buildProf.writeChromeTrace(traceOutPath)) {
                std::cout << "Wrote Chrome trace to: " << traceOutPath << "\n";
            }
        }
        return brc;
    }

    if (arg1 == "run") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'run'\n";
            return 1;
        }
        sph::Target runTarget = targetExplicit ? target : sph::Target::getHostTarget();
        return cmdRun(srcFile, forceDynamic, optLevel, debugInfo, runTarget, isGui, iconPath,
                      extraLibs, libSearchPaths, subsystemExplicit, checkBounds, sanitizeFlags,
                      useLlvmBackend, noPie, noCache, verifyEachPass);
    }

    if (arg1 == "test") {
        sph::Target testTarget = targetExplicit ? target : sph::Target::getHostTarget();
        bool testBounds = boundsExplicit ? checkBounds : true;
        return cmdTest(srcFile, optLevel, debugInfo, testTarget, testFilter, testBounds, sanitizeFlags, verifyEachPass);
    }

    if (arg1 == "lint") {
        std::string fmt = (docFormat == "html") ? "text" : docFormat;
        for (int i = 2; i < argc; ++i) {
            std::string_view a = argv[i];
            if (a.rfind("--format=", 0) == 0) fmt = std::string(a.substr(9));
        }
        return cmdLint(srcFile, denyWarnings, fmt);
    }

    if (arg1 == "profile") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'profile'\n";
            return 1;
        }
        return cmdProfile(srcFile, forceDynamic, optLevel, target, profileMem, profileFuncs, traceOutPath, runtimeTraceOutPath, verifyEachPass);
    }

    if (arg1 == "clean") {
        return cmdClean();
    }

    if (arg1 == "fmt") {
        if (srcFile.empty()) {
            std::cerr << "error: missing source file argument for 'fmt'\n";
            return 1;
        }
        return cmdFmt(srcFile, checkOnly, toStdout);
    }

    if (arg1 == "doc") {
        return cmdDoc(srcFile, outPath, docFormat, docTitle);
    }

    std::cerr << "error: unknown command or option '" << arg1 << "'\n";
    printHelp();
    return 1;
}
