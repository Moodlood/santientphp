#include "LspServer.hpp"
#include "compiler/Version.hpp"
#include "compiler/formatter/Formatter.hpp"
#include "compiler/lexer/Lexer.hpp"
#include "compiler/lint/LintEngine.hpp"
#include "compiler/manifest/Manifest.hpp"
#include "compiler/parser/Parser.hpp"
#include "compiler/semantic/SemanticAnalyzer.hpp"
#include "compiler/source/ImportResolver.hpp"
#include "compiler/source/SourceManager.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <unordered_set>

namespace sph::lsp {

LspServer::LspServer() = default;

int LspServer::run(std::istream& in, std::ostream& out) {
    while (in && !m_exitRequested) {
        std::string line;
        size_t contentLength = 0;

        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                break;
            }
            if (line.rfind("Content-Length:", 0) == 0) {
                std::string lenStr = line.substr(15);
                while (!lenStr.empty() && (lenStr.front() == ' ' || lenStr.front() == '\t')) {
                    lenStr.erase(0, 1);
                }
                try {
                    contentLength = std::stoul(lenStr);
                } catch (...) {
                    contentLength = 0;
                }
            }
        }

        if (!in || contentLength == 0) {
            break;
        }

        std::string payload(contentLength, '\0');
        in.read(&payload[0], contentLength);
        if (!in) {
            break;
        }

        std::string response = handleMessage(payload, &out);
        if (!response.empty()) {
            sendFramedMessage(out, response);
        }

        if (m_exitRequested) {
            break;
        }
    }

    return m_shutdown ? 0 : 1;
}

std::string LspServer::handleMessage(const std::string& rawJson, std::ostream* out) {
    JsonValue msg = JsonValue::parse(rawJson);
    if (!msg.isObject()) {
        return "";
    }

    std::string method = msg["method"].asString();
    JsonValue id = msg["id"];
    JsonValue params = msg["params"];

    if (method == "initialize") {
        return formatResponse(id, handleInitialize(id, params));
    }
    if (method == "initialized") {
        handleInitialized(params);
        return "";
    }
    if (method == "shutdown") {
        return formatResponse(id, handleShutdown(id));
    }
    if (method == "exit") {
        handleExit();
        return "";
    }
    if (method == "textDocument/didOpen") {
        handleDidOpen(params, out);
        return "";
    }
    if (method == "textDocument/didChange") {
        handleDidChange(params, out);
        return "";
    }
    if (method == "textDocument/didClose") {
        handleDidClose(params, out);
        return "";
    }
    if (method == "workspace/didChangeWatchedFiles") {
        handleDidChangeWatchedFiles(params);
        return "";
    }
    if (method == "textDocument/hover") {
        return formatResponse(id, handleHover(id, params));
    }
    if (method == "textDocument/completion") {
        return formatResponse(id, handleCompletion(id, params));
    }
    if (method == "textDocument/definition") {
        return formatResponse(id, handleDefinition(id, params));
    }
    if (method == "textDocument/references") {
        return formatResponse(id, handleReferences(id, params));
    }
    if (method == "textDocument/codeAction") {
        return formatResponse(id, handleCodeAction(id, params));
    }
    if (method == "textDocument/inlayHint") {
        return formatResponse(id, handleInlayHint(id, params));
    }
    if (method == "textDocument/formatting") {
        return formatResponse(id, handleFormatting(id, params));
    }
    if (method == "textDocument/documentSymbol") {
        return formatResponse(id, handleDocumentSymbol(id, params));
    }
    if (method == "workspace/symbol") {
        return formatResponse(id, handleWorkspaceSymbol(id, params));
    }
    if (method == "textDocument/prepareRename") {
        return formatResponse(id, handlePrepareRename(id, params));
    }
    if (method == "textDocument/rename") {
        return formatResponse(id, handleRename(id, params));
    }
    if (method == "textDocument/signatureHelp") {
        return formatResponse(id, handleSignatureHelp(id, params));
    }

    // Unhandled request with ID -> MethodNotFound
    if (!id.isNull()) {
        return formatError(id, -32601, "Method not found: " + method);
    }

    return "";
}

JsonValue LspServer::handleInitialize(const JsonValue& /*id*/, const JsonValue& /*params*/) {
    m_initialized = true;

    JsonValue::Array triggerChars = {
        JsonValue("."), JsonValue(":"), JsonValue(">"), JsonValue("$")
    };

    JsonValue capabilities = JsonValue::Object{
        {"textDocumentSync", JsonValue(2)}, // Incremental + full fallback
        {"hoverProvider", JsonValue(true)},
        {"completionProvider", JsonValue::Object{
            {"resolveProvider", JsonValue(false)},
            {"triggerCharacters", JsonValue(triggerChars)}
        }},
        {"definitionProvider", JsonValue(true)},
        {"referencesProvider", JsonValue(true)},
        {"codeActionProvider", JsonValue(true)},
        {"inlayHintProvider", JsonValue(true)},
        {"documentFormattingProvider", JsonValue(true)},
        {"documentSymbolProvider", JsonValue(true)},
        {"workspaceSymbolProvider", JsonValue(true)},
        {"renameProvider", JsonValue::Object{
            {"prepareProvider", JsonValue(true)}
        }},
        {"signatureHelpProvider", JsonValue::Object{
            {"triggerCharacters", JsonValue::Array{JsonValue("("), JsonValue(",")}}
        }}
    };

    JsonValue serverInfo = JsonValue::Object{
        {"name", JsonValue("sphc-lsp")},
        {"version", JsonValue(SPH_VERSION_STRING)}
    };

    return JsonValue::Object{
        {"capabilities", std::move(capabilities)},
        {"serverInfo", std::move(serverInfo)}
    };
}

void LspServer::handleInitialized(const JsonValue& /*params*/) {
    m_initialized = true;
}

JsonValue LspServer::handleShutdown(const JsonValue& /*id*/) {
    m_shutdown = true;
    return JsonValue(); // null
}

void LspServer::handleExit() {
    m_exitRequested = true;
}

void LspServer::handleDidOpen(const JsonValue& params, std::ostream* out) {
    const auto& doc = params["textDocument"];
    std::string uri = doc["uri"].asString();
    std::string text = doc["text"].asString();
    int version = static_cast<int>(doc["version"].asInt(1));

    m_documents[uri] = DocumentState{uri, text, version};
    publishDiagnostics(uri, text, out);
}

namespace {

std::string percentDecodeUri(std::string_view input) {
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            int hi = hexVal(input[i + 1]);
            int lo = hexVal(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

std::filesystem::path uriToFilesystemPath(const std::string& uri) {
    std::string pathStr = uri;
    if (pathStr.rfind("file:///", 0) == 0) {
        pathStr = pathStr.substr(8);
#if !defined(_WIN32)
        pathStr = "/" + pathStr;
#endif
    } else if (pathStr.rfind("file://", 0) == 0) {
        pathStr = pathStr.substr(7);
    }
    return std::filesystem::path(percentDecodeUri(pathStr));
}

size_t lspPosToOffset(const std::string& text, int targetLine, int targetChar) {
    if (targetLine <= 0 && targetChar <= 0) return 0;
    size_t i = 0;
    int line = 0;
    while (i < text.size() && line < targetLine) {
        if (text[i] == '\n') {
            ++line;
        }
        ++i;
    }
    int col = 0;
    while (i < text.size() && text[i] != '\n' && col < targetChar) {
        if (text[i] == '\r') break;
        ++col;
        ++i;
    }
    return i;
}

void applyContentChange(std::string& text, const JsonValue& change) {
    const std::string replacement = change["text"].asString();
    const auto& range = change["range"];
    if (!range.isObject()) {
        text = replacement;
        return;
    }
    const auto& startPos = range["start"];
    const auto& endPos = range["end"];
    size_t startOff = lspPosToOffset(text, static_cast<int>(startPos["line"].asInt(0)),
                                     static_cast<int>(startPos["character"].asInt(0)));
    size_t endOff = lspPosToOffset(text, static_cast<int>(endPos["line"].asInt(0)),
                                   static_cast<int>(endPos["character"].asInt(0)));
    if (endOff < startOff) endOff = startOff;
    if (startOff > text.size()) startOff = text.size();
    if (endOff > text.size()) endOff = text.size();
    text.replace(startOff, endOff - startOff, replacement);
}

struct RecoveredSymbol {
    std::string name;
    int kind = 12; // 12=Function, 23=Struct, 5=Class, 11=Interface, 10=Enum, 13=Variable
    std::string detail;
    int line0 = 0;
    int col0 = 0;
};

std::vector<RecoveredSymbol> scanSymbolsRecovery(const std::string& uri, const std::string& text) {
    std::vector<RecoveredSymbol> syms;
    std::unordered_set<std::string> seen;
    SourceManager sm;
    std::string sourcePath = (uri.rfind("file://", 0) == 0) ? uriToFilesystemPath(uri).string() : uri;
    uint32_t fid = sm.addSource(sourcePath, text);
    DiagnosticEmitter emitter(sm, nullptr);
    Lexer lexer(fid, sm, &emitter);

    std::vector<Token> toks;
    while (true) {
        Token t = lexer.nextToken();
        if (t.is(TokenKind::EndOfFile)) break;
        toks.push_back(std::move(t));
    }

    for (size_t i = 0; i + 1 < toks.size(); ++i) {
        const std::string& kw = toks[i].text;
        int kind = 0;
        if (kw == "fn" || kw == "function") kind = 12;
        else if (kw == "struct") kind = 23;
        else if (kw == "class") kind = 5;
        else if (kw == "interface") kind = 11;
        else if (kw == "enum") kind = 10;
        else if (kw == "let") {
            size_t nextIdx = i + 1;
            if (nextIdx < toks.size() && toks[nextIdx].text == "mut") ++nextIdx;
            if (nextIdx < toks.size() && toks[nextIdx].is(TokenKind::Identifier)) {
                const auto& idTok = toks[nextIdx];
                if (seen.insert("v:" + idTok.text).second) {
                    syms.push_back(RecoveredSymbol{
                        idTok.text, 13, "let " + idTok.text,
                        idTok.span.start.line > 0 ? static_cast<int>(idTok.span.start.line - 1) : 0,
                        idTok.span.start.column > 0 ? static_cast<int>(idTok.span.start.column - 1) : 0
                    });
                }
            }
            continue;
        }
        if (kind != 0 && toks[i + 1].is(TokenKind::Identifier)) {
            const auto& idTok = toks[i + 1];
            if (seen.insert(kw + ":" + idTok.text).second) {
                syms.push_back(RecoveredSymbol{
                    idTok.text, kind, kw + " " + idTok.text,
                    idTok.span.start.line > 0 ? static_cast<int>(idTok.span.start.line - 1) : 0,
                    idTok.span.start.column > 0 ? static_cast<int>(idTok.span.start.column - 1) : 0
                });
            }
        }
    }
    return syms;
}

std::vector<std::string> scanImportPathsRecovery(const std::string& uri, const std::string& text) {
    std::vector<std::string> paths;
    SourceManager sm;
    std::string sourcePath = (uri.rfind("file://", 0) == 0) ? uriToFilesystemPath(uri).string() : uri;
    uint32_t fid = sm.addSource(sourcePath, text);
    DiagnosticEmitter emitter(sm, nullptr);
    Lexer lexer(fid, sm, &emitter);
    Token prev = lexer.nextToken();
    while (!prev.is(TokenKind::EndOfFile)) {
        Token cur = lexer.nextToken();
        if (cur.is(TokenKind::EndOfFile)) break;
        if (prev.text == "import" && cur.is(TokenKind::StringLiteral) && !cur.text.empty()) {
            paths.push_back(cur.text);
        }
        prev = std::move(cur);
    }
    return paths;
}

} // namespace

void LspServer::handleDidChange(const JsonValue& params, std::ostream* out) {
    const auto& doc = params["textDocument"];
    std::string uri = doc["uri"].asString();
    int version = static_cast<int>(doc["version"].asInt(0));

    const auto& changes = params["contentChanges"].asArray();
    if (!changes.empty()) {
        std::string curText;
        auto existingIt = m_documents.find(uri);
        if (existingIt != m_documents.end()) {
            curText = existingIt->second.text;
        }
        for (const auto& ch : changes) {
            applyContentChange(curText, ch);
        }
        m_astCache.erase(uri);
        m_documents[uri] = DocumentState{uri, curText, version};
        publishDiagnostics(uri, curText, out);
    }
}

void LspServer::handleDidClose(const JsonValue& params, std::ostream* out) {
    const auto& doc = params["textDocument"];
    std::string uri = doc["uri"].asString();
    m_documents.erase(uri);
    m_astCache.erase(uri);

    // Clear diagnostics on client
    if (out) {
        JsonValue emptyDiag = JsonValue::Object{
            {"uri", JsonValue(uri)},
            {"diagnostics", JsonValue(JsonValue::Array{})}
        };
        sendFramedMessage(*out, formatNotification("textDocument/publishDiagnostics", emptyDiag));
    }
}

void LspServer::handleDidChangeWatchedFiles(const JsonValue& params) {
    const auto& changes = params["changes"].asArray();
    for (const auto& ch : changes) {
        std::string changedUri = ch["uri"].asString();
        if (!changedUri.empty()) {
            m_astCache.erase(changedUri);
        }
    }
}

void LspServer::publishDiagnostics(const std::string& uri, const std::string& text, std::ostream* out) {
    if (!out) return;

    SourceManager sm;
    std::string sourcePath = (uri.rfind("file://", 0) == 0) ? uriToFilesystemPath(uri).string() : uri;
    uint32_t fileId = sm.addSource(sourcePath, text);
    DiagnosticEmitter emitter(sm, nullptr); // Capture diagnostics for LSP publishDiagnostics

    Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();

    if (program) {
        SemanticAnalyzer analyzer(emitter);
        std::filesystem::path srcFs(sourcePath);
        auto manifestOpt = Manifest::findInPath(srcFs.has_parent_path() ? srcFs.parent_path().string() : ".");
        if (manifestOpt && manifestOpt->isDynamicMode()) {
            analyzer.setDynamicMode(true);
        }
        analyzer.analyze(*program);
    }

    JsonValue::Array diagArray;
    for (const auto& diag : emitter.getDiagnostics()) {
        int startLine = diag.span.start.line > 0 ? static_cast<int>(diag.span.start.line - 1) : 0;
        int startCol = diag.span.start.column > 0 ? static_cast<int>(diag.span.start.column - 1) : 0;
        int endLine = diag.span.end.line > 0 ? static_cast<int>(diag.span.end.line - 1) : startLine;
        int endCol = diag.span.end.column > 0 ? static_cast<int>(diag.span.end.column - 1) : (startCol + 1);

        if (endCol <= startCol && endLine == startLine) {
            endCol = startCol + 1;
        }

        int severity = 1; // 1: Error, 2: Warning, 3: Information
        if (diag.severity == DiagnosticSeverity::Warning) {
            severity = 2;
        } else if (diag.severity == DiagnosticSeverity::Note) {
            severity = 3;
        }

        JsonValue d = JsonValue::Object{
            {"range", JsonValue::Object{
                {"start", JsonValue::Object{{"line", JsonValue(startLine)}, {"character", JsonValue(startCol)}}},
                {"end", JsonValue::Object{{"line", JsonValue(endLine)}, {"character", JsonValue(endCol)}}}
            }},
            {"severity", JsonValue(severity)},
            {"source", JsonValue("sphc")},
            {"message", JsonValue(diag.message)}
        };
        if (!diag.code.empty()) {
            d["code"] = JsonValue(diag.code);
        }
        diagArray.push_back(std::move(d));
    }

    if (program) {
        LintEngine linter;
        auto lintIssues = linter.lintProgram(*program, sm, fileId);
        for (const auto& li : lintIssues) {
            int sLine = li.line > 0 ? static_cast<int>(li.line - 1) : 0;
            int sCol = li.column > 0 ? static_cast<int>(li.column - 1) : 0;
            int eLine = li.endLine > 0 ? static_cast<int>(li.endLine - 1) : sLine;
            int eCol = li.endColumn > 0 ? static_cast<int>(li.endColumn - 1) : (sCol + 1);
            if (eCol <= sCol && eLine == sLine) eCol = sCol + 1;
            int sev = (li.severity == LintSeverity::Error) ? 1 :
                      (li.severity == LintSeverity::Warning) ? 2 : 3;
            diagArray.push_back(JsonValue::Object{
                {"range", JsonValue::Object{
                    {"start", JsonValue::Object{{"line", JsonValue(sLine)}, {"character", JsonValue(sCol)}}},
                    {"end", JsonValue::Object{{"line", JsonValue(eLine)}, {"character", JsonValue(eCol)}}}
                }},
                {"severity", JsonValue(sev)},
                {"code", JsonValue(li.code)},
                {"source", JsonValue("sphc-lint")},
                {"message", JsonValue(li.message)}
            });
        }
    }

    JsonValue notificationParams = JsonValue::Object{
        {"uri", JsonValue(uri)},
        {"diagnostics", JsonValue(std::move(diagArray))}
    };

    sendFramedMessage(*out, formatNotification("textDocument/publishDiagnostics", notificationParams));
}

bool LspServer::getWordRangeAtPosition(const std::string& text, int line, int character,
                                       std::string& outWord, int& outStartChar, int& outEndChar) {
    std::string lineStr = getLine(text, line);
    if (lineStr.empty() || character < 0 || character > static_cast<int>(lineStr.size())) {
        return false;
    }
    int probe = character;
    if (probe == static_cast<int>(lineStr.size()) && probe > 0) {
        --probe;
    }
    auto isIdentChar = [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '$';
    };
    if (!isIdentChar(static_cast<unsigned char>(lineStr[probe]))) {
        if (probe > 0 && isIdentChar(static_cast<unsigned char>(lineStr[probe - 1]))) {
            --probe;
        } else {
            return false;
        }
    }

    int start = probe;
    while (start > 0 && isIdentChar(static_cast<unsigned char>(lineStr[start - 1]))) {
        --start;
    }
    int end = probe;
    while (end < static_cast<int>(lineStr.size()) && isIdentChar(static_cast<unsigned char>(lineStr[end]))) {
        ++end;
    }
    if (start >= end) return false;
    outWord = lineStr.substr(start, end - start);
    outStartChar = start;
    outEndChar = end;
    return true;
}

std::string LspServer::getWordAtPosition(const std::string& text, int line, int character) {
    std::string word;
    int s = 0, e = 0;
    if (!getWordRangeAtPosition(text, line, character, word, s, e)) {
        return "";
    }
    return word;
}

std::string LspServer::getLine(const std::string& text, int targetLine) {
    int currentLine = 0;
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        if (currentLine == targetLine) {
            std::string l = text.substr(start, end - start);
            if (!l.empty() && l.back() == '\r') l.pop_back();
            return l;
        }
        currentLine++;
        start = end + 1;
    }
    return "";
}

JsonValue LspServer::handleHover(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();
    int line = static_cast<int>(params["position"]["line"].asInt(0));
    int character = static_cast<int>(params["position"]["character"].asInt(0));

    auto it = m_documents.find(uri);
    if (it == m_documents.end()) {
        return JsonValue(); // null
    }

    std::string word = getWordAtPosition(it->second.text, line, character);
    if (word.empty()) {
        return JsonValue();
    }

    std::string markdown;

    // 1. Language keywords & syntax
    if (word == "fn") {
        markdown = "```santientphp\nfn <name>(<params>): <type>\n```\nDeclares a function in SantientPHP.";
    } else if (word == "let") {
        markdown = "```santientphp\nlet <name>: <type> = <value>;\n```\nDeclares an immutable variable.";
    } else if (word == "mut") {
        markdown = "```santientphp\nlet mut <name>: <type> = <value>;\n```\nDeclares a mutable variable.";
    } else if (word == "async") {
        markdown = "```santientphp\nasync fn <name>(<params>): Promise<T>\n```\nDeclares an asynchronous function executing as a cooperative coroutine.";
    } else if (word == "await") {
        markdown = "```santientphp\nawait <promise_expr>\n```\nSuspends coroutine execution until the target Promise is resolved.";
    } else if (word == "dynamic") {
        markdown = "```santientphp\ndynamic\n```\nPHP compatibility dynamic value type supporting loose coercion, dynamic properties, and associative arrays.";
    } else if (word == "class") {
        markdown = "```santientphp\nclass <Name> [implements <Interface>]\n```\nDeclares an object-oriented class.";
    } else if (word == "interface") {
        markdown = "```santientphp\ninterface <Name>\n```\nDeclares an interface contract.";
    } else if (word == "struct") {
        markdown = "```santientphp\nstruct <Name>\n```\nDeclares a memory-layout value-type struct.";
    } else if (word == "enum") {
        markdown = "```santientphp\nenum <Name>\n```\nDeclares an enumerated type.";
    } else if (word == "foreach") {
        markdown = "```santientphp\nforeach ($arr as $key => $val)\n```\nPHP-style associative and sequential collection iteration.";
    } else if (word == "match") {
        markdown = "```santientphp\nmatch (<expr>) { <pattern> => <result>, ... }\n```\nExhaustive pattern matching expression.";
    } else if (word == "f32x4" || word == "i32x4" || word == "f64x2" || word == "i64x2") {
        markdown = "```santientphp\n" + word + "\n```\n128-bit SIMD vector type accelerated with SSE/AVX CPU instructions.";
    } else if (word == "AtomicI32" || word == "AtomicI64" || word == "AtomicBool") {
        markdown = "```santientphp\n" + word + "\n```\nThread-safe hardware atomic concurrency primitive.";
    } else if (word == "println" || word == "print") {
        markdown = "```santientphp\nfn " + word + "(val: any): void\n```\nOutputs formatted text to standard output.";
    } else if (word == "echo") {
        markdown = "```santientphp\necho <expr>, ...;\n```\nPHP-compatible output statement.";
    } else if (word == "var_dump") {
        markdown = "```santientphp\nfn var_dump(val: any): void\n```\nPHP-compatible detailed value inspection and debugging dump.";
    } else if (word == "Window") {
        markdown = "```santientphp\nstruct Window\n```\nNative GUI window handle with title, dimensions, and lifecycle control.";
    } else if (word == "Button") {
        markdown = "```santientphp\nstruct Button\n```\nNative Win32 push button control.";
    } else if (word == "TextBox") {
        markdown = "```santientphp\nstruct TextBox\n```\nSingle or multi-line native text input control.";
    } else if (word == "ProgressBar") {
        markdown = "```santientphp\nstruct ProgressBar\n```\nNative Win32 visual progress indicator.";
    } else if (word == "Canvas2D") {
        markdown = "```santientphp\nstruct Canvas2D\n```\nHardware-accelerated 32-bit RGBA pixel surface powered by 128-bit SIMD vectors and OpenGL.";
    } else if (word == "GuiWindow") {
        markdown = "```santientphp\nclass GuiWindow\n```\nDynamic PHP-mode OOP window wrapper with event bindings.";
    } else if (word == "GuiButton") {
        markdown = "```santientphp\nclass GuiButton\n```\nDynamic PHP-mode button control.";
    } else if (word == "GuiInput") {
        markdown = "```santientphp\nclass GuiInput\n```\nDynamic PHP-mode text input field.";
    } else if (word == "GuiEvent") {
        markdown = "```santientphp\n#[repr(C)] struct GuiEvent\n```\nLow-level C-compatible GUI event structure for Win32 message procedure hooks.";
    } else {
        // 2. Check AST for declared symbols across the current file and imported/workspace files
        auto lookupInProgram = [&](const std::shared_ptr<ProgramAST>& prog) -> std::string {
            if (!prog) return "";
            for (const auto& fn : prog->getFunctions()) {
                if (fn->getName() == word) {
                    std::ostringstream sig;
                    sig << "```santientphp\n";
                    if (fn->isAsync()) sig << "async ";
                    sig << "fn " << fn->getName() << "(";
                    const auto& fnParams = fn->getParams();
                    for (size_t p = 0; p < fnParams.size(); ++p) {
                        if (p > 0) sig << ", ";
                        if (fnParams[p].isByRef) sig << "&";
                        sig << fnParams[p].name << ": " << fnParams[p].type;
                    }
                    sig << "): " << fn->getReturnType() << "\n```";
                    return sig.str();
                }
            }
            for (const auto& st : prog->getStructs()) {
                if (st->getName() == word) {
                    std::ostringstream sig;
                    sig << "```santientphp\nstruct " << st->getName() << " {\n";
                    for (const auto& f : st->getFields()) {
                        sig << "    " << f.name << ": " << f.type << ",\n";
                    }
                    sig << "}\n```";
                    return sig.str();
                }
            }
            for (const auto& cl : prog->getClasses()) {
                if (cl->getName() == word) {
                    return "```santientphp\nclass " + cl->getName() + "\n```";
                }
                for (const auto& m : cl->getMethods()) {
                    if (m && m->getName() == word) {
                        std::ostringstream sig;
                        sig << "```santientphp\n// " << cl->getName() << "::" << m->getName() << "\nfn "
                            << m->getName() << "(";
                        const auto& mParams = m->getParams();
                        for (size_t p = 0; p < mParams.size(); ++p) {
                            if (p > 0) sig << ", ";
                            sig << mParams[p].name << ": " << mParams[p].type;
                        }
                        sig << "): " << m->getReturnType() << "\n```";
                        return sig.str();
                    }
                }
            }
            for (const auto& en : prog->getEnums()) {
                if (en->getName() == word) {
                    return "```santientphp\nenum " + en->getName() + "\n```";
                }
            }
            return "";
        };

        auto program = getOrParseProgram(uri, it->second.text);
        markdown = lookupInProgram(program);
        if (markdown.empty()) {
            auto docs = collectWorkspaceDocuments(uri);
            for (const auto& [docUri, docText] : docs) {
                if (docUri == uri) continue;
                markdown = lookupInProgram(getOrParseProgram(docUri, docText));
                if (!markdown.empty()) break;
            }
        }
    }

    if (markdown.empty()) {
        return JsonValue(); // null
    }

    return JsonValue::Object{
        {"contents", JsonValue::Object{
            {"kind", JsonValue("markdown")},
            {"value", JsonValue(markdown)}
        }}
    };
}

JsonValue LspServer::handleCompletion(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();

    JsonValue::Array items;

    // Helper lambda to add completion
    auto addItem = [&](const std::string& label, int kind, const std::string& detail, const std::string& doc = "") {
        JsonValue::Object it{
            {"label", JsonValue(label)},
            {"kind", JsonValue(kind)},
            {"detail", JsonValue(detail)}
        };
        if (!doc.empty()) {
            it["documentation"] = JsonValue(doc);
        }
        items.push_back(JsonValue(std::move(it)));
    };

    // 1. Language Keywords (Kind 14: Keyword)
    const std::vector<std::pair<std::string, std::string>> keywords = {
        {"fn", "Function declaration"},
        {"let", "Immutable variable declaration"},
        {"mut", "Mutable variable modifier"},
        {"class", "Class declaration"},
        {"interface", "Interface contract declaration"},
        {"struct", "Value-type struct declaration"},
        {"enum", "Enumerated type declaration"},
        {"return", "Return statement"},
        {"if", "Conditional branch"},
        {"else", "Alternative conditional branch"},
        {"while", "While loop"},
        {"for", "For loop"},
        {"foreach", "PHP collection loop"},
        {"match", "Pattern matching expression"},
        {"try", "Exception try block"},
        {"catch", "Exception handler block"},
        {"finally", "Exception cleanup block"},
        {"throw", "Exception throw statement"},
        {"new", "Object instantiation"},
        {"async", "Asynchronous coroutine declaration"},
        {"await", "Coroutine suspension operator"},
        {"unsafe", "Unsafe systems block"},
        {"pub", "Public visibility modifier"},
        {"use", "Namespace / trait import"},
        {"const", "Constant declaration"}
    };

    for (const auto& [kw, det] : keywords) {
        addItem(kw, 14, det);
    }

    // 2. Types (Kind 7: Class / Type)
    const std::vector<std::string> types = {
        "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "usize",
        "f32", "f64", "bool", "string", "void", "dynamic",
        "Option", "Result", "StringBuf", "FmtBuf",
        "f32x4", "i32x4", "f64x2", "i64x2",
        "AtomicI32", "AtomicI64", "AtomicBool",
        "Vec", "Rc", "Box", "Arena", "Promise",
        "Window", "Button", "TextBox", "ProgressBar", "Canvas2D",
        "GuiWindow", "GuiButton", "GuiInput", "GuiTable", "GuiEvent"
    };

    for (const auto& ty : types) {
        addItem(ty, 7, "Type " + ty);
    }

    // 3. Builtins (Kind 3: Function)
    const std::vector<std::pair<std::string, std::string>> builtins = {
        {"println", "fn println(val: any): void"},
        {"print", "fn print(val: any): void"},
        {"echo", "echo statement"},
        {"var_dump", "fn var_dump(val: any): void"},
        {"count", "fn count(arr: dynamic): i32"},
        {"array_push", "fn array_push(&arr: dynamic, val: any): void"},
        {"array_pop", "fn array_pop(&arr: dynamic): dynamic"},
        {"explode", "fn explode(delim: string, str: string): dynamic"},
        {"implode", "fn implode(glue: string, pieces: dynamic): string"},
        {"strlen", "fn strlen(s: string): i32"},
        {"sph_gui_window_create", "fn sph_gui_window_create(title: string, w: i32, h: i32): *mut void"},
        {"sph_canvas_create", "fn sph_canvas_create(hwnd: *mut void, w: i32, h: i32): *mut void"},
        {"sph_gui_pump_events", "fn sph_gui_pump_events(): i32"},
        {"sph_gui_run_event_loop", "fn sph_gui_run_event_loop(): void"}
    };

    for (const auto& [b, det] : builtins) {
        addItem(b, 3, det);
    }

    // 4. In-scope AST + imported workspace + error-recovery symbols
    std::unordered_set<std::string> addedLabels;
    for (const auto& item : items) {
        addedLabels.insert(item["label"].asString());
    }
    auto addUniqueItem = [&](const std::string& label, int kind, const std::string& detail, const std::string& doc = "") {
        if (label.empty() || !addedLabels.insert(label).second) return;
        addItem(label, kind, detail, doc);
    };

    auto workspaceDocs = collectWorkspaceDocuments(uri);
    for (const auto& [docUri, docText] : workspaceDocs) {
        auto program = getOrParseProgram(docUri, docText);
        if (program) {
            for (const auto& fn : program->getFunctions()) {
                addUniqueItem(fn->getName(), 3, "fn " + fn->getName() + "(...): " + fn->getReturnType());
            }
            for (const auto& st : program->getStructs()) {
                addUniqueItem(st->getName(), 22, "struct " + st->getName());
            }
            for (const auto& cl : program->getClasses()) {
                addUniqueItem(cl->getName(), 7, "class " + cl->getName());
            }
            for (const auto& en : program->getEnums()) {
                addUniqueItem(en->getName(), 13, "enum " + en->getName());
            }
            for (const auto& iface : program->getInterfaces()) {
                addUniqueItem(iface->getName(), 8, "interface " + iface->getName());
            }
        }
        // Error recovery pass ensures partial/incomplete files still supply symbols after imports
        for (const auto& rec : scanSymbolsRecovery(docUri, docText)) {
            int compKind = (rec.kind == 12) ? 3 : (rec.kind == 23 ? 22 : (rec.kind == 5 ? 7 : (rec.kind == 11 ? 8 : (rec.kind == 10 ? 13 : 6))));
            addUniqueItem(rec.name, compKind, rec.detail);
        }
    }

    return JsonValue(std::move(items));
}

namespace {

std::string filesystemPathToUri(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::path norm = std::filesystem::weakly_canonical(p, ec);
    std::string s = (ec ? p.lexically_normal() : norm).generic_string();
    if (!s.empty() && s[0] != '/') {
        return "file:///" + s;
    }
    return "file://" + s;
}

JsonValue makeLocationJson(const std::string& uri, const SourceSpan& span, size_t len) {
    int defLine = span.start.line > 0 ? static_cast<int>(span.start.line - 1) : 0;
    int defCol = span.start.column > 0 ? static_cast<int>(span.start.column - 1) : 0;
    return JsonValue::Object{
        {"uri", JsonValue(uri)},
        {"range", JsonValue::Object{
            {"start", JsonValue::Object{{"line", JsonValue(defLine)}, {"character", JsonValue(defCol)}}},
            {"end", JsonValue::Object{{"line", JsonValue(defLine)}, {"character", JsonValue(defCol + static_cast<int>(len))}}}
        }}
    };
}

} // namespace

std::vector<std::pair<std::string, std::string>> LspServer::collectWorkspaceDocuments(const std::string& primaryUri) const {
    std::vector<std::pair<std::string, std::string>> docs;
    std::unordered_set<std::string> seen;

    auto pushDoc = [&](const std::string& u, const std::string& text) {
        if (seen.insert(u).second) {
            docs.emplace_back(u, text);
        }
    };

    auto primaryIt = m_documents.find(primaryUri);
    if (primaryIt != m_documents.end()) {
        pushDoc(primaryIt->first, primaryIt->second.text);
    }

    for (const auto& [u, docState] : m_documents) {
        pushDoc(u, docState.text);
    }

    // Recursively resolve on-disk imports from queued documents (with lexer fallback when incomplete)
    std::error_code ec;
    for (size_t idx = 0; idx < docs.size() && docs.size() < 64; ++idx) {
        std::vector<std::string> importRelPaths;
        if (auto prog = getOrParseProgram(docs[idx].first, docs[idx].second)) {
            for (const auto& imp : prog->getImports()) {
                if (imp) importRelPaths.push_back(imp->getPath());
            }
        }
        if (importRelPaths.empty()) {
            importRelPaths = scanImportPathsRecovery(docs[idx].first, docs[idx].second);
        }

        std::filesystem::path fromFile = uriToFilesystemPath(docs[idx].first);
        for (const auto& rel : importRelPaths) {
            // Also match open in-memory document ending with the imported filename
            for (const auto& [openUri, openState] : m_documents) {
                if (openUri.size() >= rel.size() &&
                    openUri.compare(openUri.size() - rel.size(), rel.size(), rel) == 0) {
                    pushDoc(openUri, openState.text);
                }
            }

            if (auto resolved = ImportResolver::resolveImportPath(rel, fromFile)) {
                std::string resolvedUri = filesystemPathToUri(*resolved);
                if (m_documents.find(resolvedUri) == m_documents.end() && seen.find(resolvedUri) == seen.end()) {
                    std::ifstream ifs(*resolved);
                    if (ifs.is_open()) {
                        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                        pushDoc(resolvedUri, std::move(content));
                    }
                }
            }
        }
    }

    return docs;
}

JsonValue LspServer::handleDefinition(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();
    int line = static_cast<int>(params["position"]["line"].asInt(0));
    int character = static_cast<int>(params["position"]["character"].asInt(0));

    auto it = m_documents.find(uri);
    if (it == m_documents.end()) {
        return JsonValue(); // null
    }

    std::string word = getWordAtPosition(it->second.text, line, character);
    if (word.empty()) {
        return JsonValue();
    }

    auto docs = collectWorkspaceDocuments(uri);
    for (const auto& [docUri, docText] : docs) {
        auto program = getOrParseProgram(docUri, docText);
        if (!program) continue;

        for (const auto& fn : program->getFunctions()) {
            if (fn->getName() == word) {
                return makeLocationJson(docUri, fn->getSpan(), word.size());
            }
        }
        for (const auto& st : program->getStructs()) {
            if (st->getName() == word) {
                return makeLocationJson(docUri, st->getSpan(), word.size());
            }
        }
        for (const auto& cl : program->getClasses()) {
            if (cl->getName() == word) {
                return makeLocationJson(docUri, cl->getSpan(), word.size());
            }
            for (const auto& m : cl->getMethods()) {
                if (m && m->getName() == word) {
                    return makeLocationJson(docUri, m->getSpan(), word.size());
                }
            }
        }
        for (const auto& iface : program->getInterfaces()) {
            if (iface->getName() == word) {
                return makeLocationJson(docUri, iface->getSpan(), word.size());
            }
        }
        for (const auto& en : program->getEnums()) {
            if (en->getName() == word) {
                return makeLocationJson(docUri, en->getSpan(), word.size());
            }
        }
    }

    return JsonValue(); // null
}

JsonValue LspServer::handlePrepareRename(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();
    int line = static_cast<int>(params["position"]["line"].asInt(0));
    int character = static_cast<int>(params["position"]["character"].asInt(0));

    auto it = m_documents.find(uri);
    if (it == m_documents.end()) {
        return JsonValue();
    }

    std::string word;
    int startChar = 0, endChar = 0;
    if (!getWordRangeAtPosition(it->second.text, line, character, word, startChar, endChar)) {
        return JsonValue();
    }

    SourceManager sm;
    uint32_t fid = sm.addSource(uri, it->second.text);
    DiagnosticEmitter emitter(sm, nullptr);
    Lexer lexer(fid, sm, &emitter);
    while (true) {
        auto tok = lexer.nextToken();
        if (tok.is(TokenKind::EndOfFile)) break;
        int tokLine = tok.span.start.line > 0 ? static_cast<int>(tok.span.start.line - 1) : 0;
        int tokStart = tok.span.start.column > 0 ? static_cast<int>(tok.span.start.column - 1) : 0;
        if (tokLine == line && tokStart == startChar) {
            if (!tok.is(TokenKind::Identifier)) {
                return JsonValue(); // Cannot rename keywords or literals
            }
            return JsonValue::Object{
                {"range", JsonValue::Object{
                    {"start", JsonValue::Object{{"line", JsonValue(line)}, {"character", JsonValue(startChar)}}},
                    {"end", JsonValue::Object{{"line", JsonValue(line)}, {"character", JsonValue(endChar)}}}
                }},
                {"placeholder", JsonValue(word)}
            };
        }
    }

    return JsonValue();
}

JsonValue LspServer::handleRename(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();
    int line = static_cast<int>(params["position"]["line"].asInt(0));
    int character = static_cast<int>(params["position"]["character"].asInt(0));
    std::string newName = params["newName"].asString();

    auto it = m_documents.find(uri);
    if (it == m_documents.end() || newName.empty()) {
        return JsonValue();
    }

    std::string targetWord = getWordAtPosition(it->second.text, line, character);
    if (targetWord.empty()) {
        return JsonValue();
    }

    JsonValue::Object changes;
    auto docs = collectWorkspaceDocuments(uri);
    for (const auto& [docUri, docText] : docs) {
        SourceManager sm;
        uint32_t fid = sm.addSource(docUri, docText);
        DiagnosticEmitter emitter(sm, nullptr);
        Lexer lexer(fid, sm, &emitter);
        JsonValue::Array edits;
        while (true) {
            auto tok = lexer.nextToken();
            if (tok.is(TokenKind::EndOfFile)) break;
            if (tok.is(TokenKind::Identifier) && tok.text == targetWord) {
                int tLine = tok.span.start.line > 0 ? static_cast<int>(tok.span.start.line - 1) : 0;
                int tStart = tok.span.start.column > 0 ? static_cast<int>(tok.span.start.column - 1) : 0;
                int tEnd = tStart + static_cast<int>(targetWord.size());
                edits.push_back(JsonValue::Object{
                    {"range", JsonValue::Object{
                        {"start", JsonValue::Object{{"line", JsonValue(tLine)}, {"character", JsonValue(tStart)}}},
                        {"end", JsonValue::Object{{"line", JsonValue(tLine)}, {"character", JsonValue(tEnd)}}}
                    }},
                    {"newText", JsonValue(newName)}
                });
            }
        }
        if (!edits.empty()) {
            changes[docUri] = JsonValue(std::move(edits));
        }
    }

    return JsonValue::Object{
        {"changes", JsonValue(std::move(changes))}
    };
}

JsonValue LspServer::handleSignatureHelp(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();
    int line = static_cast<int>(params["position"]["line"].asInt(0));
    int character = static_cast<int>(params["position"]["character"].asInt(0));

    auto it = m_documents.find(uri);
    if (it == m_documents.end()) {
        return JsonValue();
    }

    // Compute byte offset corresponding to (line, character)
    const std::string& text = it->second.text;
    size_t offset = 0;
    int curLine = 0;
    while (offset < text.size() && curLine < line) {
        if (text[offset] == '\n') ++curLine;
        ++offset;
    }
    int curCol = 0;
    while (offset < text.size() && curCol < character && text[offset] != '\n') {
        ++offset;
        ++curCol;
    }

    // Walk backwards to locate the enclosing unmatched '(' and active comma index
    int parenDepth = 0;
    int activeParam = 0;
    size_t openParenPos = std::string::npos;
    for (size_t pos = offset; pos > 0; --pos) {
        char ch = text[pos - 1];
        if (ch == ')') {
            ++parenDepth;
        } else if (ch == '(') {
            if (parenDepth == 0) {
                openParenPos = pos - 1;
                break;
            }
            --parenDepth;
        } else if (ch == ',' && parenDepth == 0) {
            ++activeParam;
        } else if (ch == ';' || ch == '{' || ch == '}') {
            break;
        }
    }

    if (openParenPos == std::string::npos) {
        return JsonValue();
    }

    size_t nameEnd = openParenPos;
    while (nameEnd > 0 && std::isspace(static_cast<unsigned char>(text[nameEnd - 1]))) {
        --nameEnd;
    }
    size_t nameStart = nameEnd;
    while (nameStart > 0 && (std::isalnum(static_cast<unsigned char>(text[nameStart - 1])) || text[nameStart - 1] == '_')) {
        --nameStart;
    }
    if (nameStart >= nameEnd) {
        return JsonValue();
    }
    std::string callee = text.substr(nameStart, nameEnd - nameStart);

    JsonValue::Array signatures;
    auto pushFunctionSig = [&](const FunctionDecl& fn) {
        std::string label = "fn " + fn.getName() + "(";
        JsonValue::Array paramInfos;
        const auto& fnParams = fn.getParams();
        for (size_t i = 0; i < fnParams.size(); ++i) {
            std::string pStr = fnParams[i].name + ": " + fnParams[i].type;
            if (i > 0) label += ", ";
            label += pStr;
            paramInfos.push_back(JsonValue::Object{{"label", JsonValue(pStr)}});
        }
        label += "): " + fn.getReturnType();
        signatures.push_back(JsonValue::Object{
            {"label", JsonValue(label)},
            {"parameters", JsonValue(std::move(paramInfos))}
        });
    };

    auto docs = collectWorkspaceDocuments(uri);
    for (const auto& [docUri, docText] : docs) {
        auto prog = getOrParseProgram(docUri, docText);
        if (!prog) continue;
        for (const auto& fn : prog->getFunctions()) {
            if (fn && fn->getName() == callee) {
                pushFunctionSig(*fn);
            }
        }
        for (const auto& cl : prog->getClasses()) {
            if (!cl) continue;
            for (const auto& m : cl->getMethods()) {
                if (m && m->getName() == callee) {
                    pushFunctionSig(*m);
                }
            }
        }
    }

    if (signatures.empty()) {
        struct BuiltinSig { const char* name; const char* sig; std::vector<const char*> args; };
        const std::vector<BuiltinSig> builtins = {
            {"println", "fn println(val: any): void", {"val: any"}},
            {"print", "fn print(val: any): void", {"val: any"}},
            {"count", "fn count(arr: dynamic): i32", {"arr: dynamic"}},
            {"array_push", "fn array_push(&arr: dynamic, val: any): void", {"&arr: dynamic", "val: any"}},
            {"explode", "fn explode(delim: string, str: string): dynamic", {"delim: string", "str: string"}},
            {"implode", "fn implode(glue: string, pieces: dynamic): string", {"glue: string", "pieces: dynamic"}},
            {"strlen", "fn strlen(s: string): i32", {"s: string"}}
        };
        for (const auto& b : builtins) {
            if (callee == b.name) {
                JsonValue::Array paramInfos;
                for (const char* a : b.args) {
                    paramInfos.push_back(JsonValue::Object{{"label", JsonValue(a)}});
                }
                signatures.push_back(JsonValue::Object{
                    {"label", JsonValue(b.sig)},
                    {"parameters", JsonValue(std::move(paramInfos))}
                });
            }
        }
    }

    if (signatures.empty()) {
        return JsonValue();
    }

    return JsonValue::Object{
        {"signatures", JsonValue(std::move(signatures))},
        {"activeSignature", JsonValue(0)},
        {"activeParameter", JsonValue(activeParam)}
    };
}

JsonValue LspServer::handleDocumentSymbol(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();

    auto it = m_documents.find(uri);
    if (it == m_documents.end()) {
        return JsonValue(JsonValue::Array{});
    }

    auto program = getOrParseProgram(uri, it->second.text);

    if (!program) {
        return JsonValue(JsonValue::Array{});
    }

    JsonValue::Array symbols;

    // Helper to build range
    auto makeRange = [](const SourceSpan& span, const std::string& name) {
        int l = span.start.line > 0 ? static_cast<int>(span.start.line - 1) : 0;
        int c = span.start.column > 0 ? static_cast<int>(span.start.column - 1) : 0;
        return JsonValue::Object{
            {"start", JsonValue::Object{{"line", JsonValue(l)}, {"character", JsonValue(c)}}},
            {"end", JsonValue::Object{{"line", JsonValue(l)}, {"character", JsonValue(c + static_cast<int>(name.size()))}}}
        };
    };

    // Functions (Kind 12: Function)
    for (const auto& fn : program->getFunctions()) {
        JsonValue rng = makeRange(fn->getSpan(), fn->getName());
        symbols.push_back(JsonValue::Object{
            {"name", JsonValue(fn->getName())},
            {"kind", JsonValue(12)},
            {"range", rng},
            {"selectionRange", rng}
        });
    }

    // Structs (Kind 23: Struct)
    for (const auto& st : program->getStructs()) {
        JsonValue rng = makeRange(st->getSpan(), st->getName());
        symbols.push_back(JsonValue::Object{
            {"name", JsonValue(st->getName())},
            {"kind", JsonValue(23)},
            {"range", rng},
            {"selectionRange", rng}
        });
    }

    // Classes (Kind 5: Class)
    for (const auto& cl : program->getClasses()) {
        JsonValue rng = makeRange(cl->getSpan(), cl->getName());
        symbols.push_back(JsonValue::Object{
            {"name", JsonValue(cl->getName())},
            {"kind", JsonValue(5)},
            {"range", rng},
            {"selectionRange", rng}
        });
    }

    // Interfaces (Kind 11: Interface)
    for (const auto& iface : program->getInterfaces()) {
        JsonValue rng = makeRange(iface->getSpan(), iface->getName());
        symbols.push_back(JsonValue::Object{
            {"name", JsonValue(iface->getName())},
            {"kind", JsonValue(11)},
            {"range", rng},
            {"selectionRange", rng}
        });
    }

    // Enums (Kind 10: Enum)
    for (const auto& en : program->getEnums()) {
        JsonValue rng = makeRange(en->getSpan(), en->getName());
        symbols.push_back(JsonValue::Object{
            {"name", JsonValue(en->getName())},
            {"kind", JsonValue(10)},
            {"range", rng},
            {"selectionRange", rng}
        });
    }

    return JsonValue(std::move(symbols));
}

JsonValue LspServer::handleWorkspaceSymbol(const JsonValue& /*id*/, const JsonValue& params) {
    std::string query = params["query"].asString();
    std::string queryLower = query;
    std::transform(queryLower.begin(), queryLower.end(), queryLower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    std::string primaryUri = m_documents.empty() ? "" : m_documents.begin()->first;
    auto docs = collectWorkspaceDocuments(primaryUri);

    JsonValue::Array results;
    std::unordered_set<std::string> seenKeys;

    auto pushSym = [&](const std::string& docUri, const std::string& name, int kind, int line0, int col0) {
        if (name.empty()) return;
        if (!queryLower.empty()) {
            std::string nameLower = name;
            std::transform(nameLower.begin(), nameLower.end(), nameLower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (nameLower.find(queryLower) == std::string::npos) return;
        }
        if (!seenKeys.insert(docUri + ":" + name + ":" + std::to_string(line0)).second) return;
        JsonValue rng = JsonValue::Object{
            {"start", JsonValue::Object{{"line", JsonValue(line0)}, {"character", JsonValue(col0)}}},
            {"end", JsonValue::Object{{"line", JsonValue(line0)}, {"character", JsonValue(col0 + static_cast<int>(name.size()))}}}
        };
        results.push_back(JsonValue::Object{
            {"name", JsonValue(name)},
            {"kind", JsonValue(kind)},
            {"location", JsonValue::Object{
                {"uri", JsonValue(docUri)},
                {"range", rng}
            }}
        });
    };

    for (const auto& [docUri, docText] : docs) {
        auto prog = getOrParseProgram(docUri, docText);
        if (prog) {
            for (const auto& fn : prog->getFunctions()) {
                pushSym(docUri, fn->getName(), 12,
                        fn->getSpan().start.line > 0 ? static_cast<int>(fn->getSpan().start.line - 1) : 0,
                        fn->getSpan().start.column > 0 ? static_cast<int>(fn->getSpan().start.column - 1) : 0);
            }
            for (const auto& st : prog->getStructs()) {
                pushSym(docUri, st->getName(), 23,
                        st->getSpan().start.line > 0 ? static_cast<int>(st->getSpan().start.line - 1) : 0,
                        st->getSpan().start.column > 0 ? static_cast<int>(st->getSpan().start.column - 1) : 0);
            }
            for (const auto& cl : prog->getClasses()) {
                pushSym(docUri, cl->getName(), 5,
                        cl->getSpan().start.line > 0 ? static_cast<int>(cl->getSpan().start.line - 1) : 0,
                        cl->getSpan().start.column > 0 ? static_cast<int>(cl->getSpan().start.column - 1) : 0);
            }
            for (const auto& iface : prog->getInterfaces()) {
                pushSym(docUri, iface->getName(), 11,
                        iface->getSpan().start.line > 0 ? static_cast<int>(iface->getSpan().start.line - 1) : 0,
                        iface->getSpan().start.column > 0 ? static_cast<int>(iface->getSpan().start.column - 1) : 0);
            }
            for (const auto& en : prog->getEnums()) {
                pushSym(docUri, en->getName(), 10,
                        en->getSpan().start.line > 0 ? static_cast<int>(en->getSpan().start.line - 1) : 0,
                        en->getSpan().start.column > 0 ? static_cast<int>(en->getSpan().start.column - 1) : 0);
            }
        }
        for (const auto& rec : scanSymbolsRecovery(docUri, docText)) {
            if (rec.kind != 13) {
                pushSym(docUri, rec.name, rec.kind, rec.line0, rec.col0);
            }
        }
    }

    return JsonValue(std::move(results));
}

std::shared_ptr<ProgramAST> LspServer::getOrParseProgram(const std::string& uri, const std::string& text) const {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : text) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    auto cit = m_astCache.find(uri);
    if (cit != m_astCache.end() && cit->second.textHash == h && cit->second.program) {
        return cit->second.program;
    }
    SourceManager sm;
    std::string sourcePath = (uri.rfind("file://", 0) == 0) ? uriToFilesystemPath(uri).string() : uri;
    uint32_t fid = sm.addSource(sourcePath, text);
    DiagnosticEmitter emitter(sm, nullptr);
    Parser parser(fid, sm, &emitter);
    std::shared_ptr<ProgramAST> prog = parser.parseProgram();
    if (prog) {
        m_astCache[uri] = CachedAstEntry{h, prog};
    }
    return prog;
}

JsonValue LspServer::handleReferences(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();
    int line = static_cast<int>(params["position"]["line"].asInt(0));
    int character = static_cast<int>(params["position"]["character"].asInt(0));

    auto it = m_documents.find(uri);
    if (it == m_documents.end()) {
        return JsonValue(JsonValue::Array{});
    }
    std::string word = getWordAtPosition(it->second.text, line, character);
    if (word.empty()) {
        return JsonValue(JsonValue::Array{});
    }

    // Determine if cursor refers to a local binding within a function body
    bool isLocalSymbol = false;
    uint32_t scopeStartLine = 0;
    uint32_t scopeEndLine = 0;
    if (auto primaryProg = getOrParseProgram(uri, it->second.text)) {
        bool isTopDecl = false;
        for (const auto& fn : primaryProg->getFunctions()) {
            if (fn && fn->getName() == word) { isTopDecl = true; break; }
        }
        if (!isTopDecl) {
            for (const auto& st : primaryProg->getStructs()) {
                if (st && st->getName() == word) { isTopDecl = true; break; }
            }
        }
        if (!isTopDecl) {
            for (const auto& cl : primaryProg->getClasses()) {
                if (cl && cl->getName() == word) { isTopDecl = true; break; }
            }
        }
        if (!isTopDecl) {
            uint32_t cursorLine1 = static_cast<uint32_t>(line + 1);
            std::function<bool(const StmtAST*)> hasLocalVar = [&](const StmtAST* s) -> bool {
                if (!s) return false;
                if (const auto* vd = dynamic_cast<const VarDeclStmt*>(s)) {
                    if (vd->getName() == word) return true;
                } else if (const auto* blk = dynamic_cast<const BlockStmt*>(s)) {
                    for (const auto& sub : blk->getStatements()) {
                        if (hasLocalVar(sub.get())) return true;
                    }
                } else if (const auto* ifs = dynamic_cast<const IfStmt*>(s)) {
                    if (hasLocalVar(&ifs->getThenBranch())) return true;
                    if (ifs->hasElse() && hasLocalVar(ifs->getElseBranch())) return true;
                } else if (const auto* wh = dynamic_cast<const WhileStmt*>(s)) {
                    if (hasLocalVar(&wh->getBody())) return true;
                } else if (const auto* fe = dynamic_cast<const ForeachStmt*>(s)) {
                    if (fe->getValVar() == word || (fe->hasKeyVar() && fe->getKeyVar() == word)) return true;
                    if (hasLocalVar(&fe->getBody())) return true;
                } else if (const auto* tr = dynamic_cast<const TryStmt*>(s)) {
                    if (hasLocalVar(&tr->getTryBlock())) return true;
                    for (const auto& cc : tr->getCatchClauses()) {
                        if (cc.varName == word) return true;
                        if (hasLocalVar(cc.body.get())) return true;
                    }
                    if (tr->hasFinally() && hasLocalVar(tr->getFinallyBlock())) return true;
                }
                return false;
            };
            for (const auto& fn : primaryProg->getFunctions()) {
                if (!fn || fn->isExtern()) continue;
                const auto& sp = fn->getSpan();
                if (cursorLine1 >= sp.start.line && cursorLine1 <= sp.end.line) {
                    bool foundInFn = hasLocalVar(&fn->getBody());
                    if (!foundInFn) {
                        for (const auto& p : fn->getParams()) {
                            if (p.name == word) { foundInFn = true; break; }
                        }
                    }
                    if (foundInFn) {
                        isLocalSymbol = true;
                        scopeStartLine = sp.start.line;
                        scopeEndLine = sp.end.line;
                    }
                    break;
                }
            }
        }
    }

    JsonValue::Array locations;
    auto scanDocTokens = [&](const std::string& docUri, const std::string& docText,
                             uint32_t minLine1, uint32_t maxLine1) {
        SourceManager sm;
        uint32_t fid = sm.addSource(docUri, docText);
        DiagnosticEmitter emitter(sm, nullptr);
        Lexer lexer(fid, sm, &emitter);
        while (true) {
            auto tok = lexer.nextToken();
            if (tok.is(TokenKind::EndOfFile)) break;
            if (tok.is(TokenKind::Identifier) && tok.text == word) {
                if (minLine1 > 0 && (tok.span.start.line < minLine1 || tok.span.start.line > maxLine1)) {
                    continue;
                }
                int tLine = tok.span.start.line > 0 ? static_cast<int>(tok.span.start.line - 1) : 0;
                int tStart = tok.span.start.column > 0 ? static_cast<int>(tok.span.start.column - 1) : 0;
                int tEnd = tStart + static_cast<int>(tok.text.size());
                locations.push_back(JsonValue::Object{
                    {"uri", JsonValue(docUri)},
                    {"range", JsonValue::Object{
                        {"start", JsonValue::Object{{"line", JsonValue(tLine)}, {"character", JsonValue(tStart)}}},
                        {"end", JsonValue::Object{{"line", JsonValue(tLine)}, {"character", JsonValue(tEnd)}}}
                    }}
                });
            }
        }
    };

    if (isLocalSymbol) {
        scanDocTokens(uri, it->second.text, scopeStartLine, scopeEndLine);
    } else {
        auto docs = collectWorkspaceDocuments(uri);
        for (const auto& [docUri, docText] : docs) {
            scanDocTokens(docUri, docText, 0, 0);
        }
    }
    return JsonValue(std::move(locations));
}

JsonValue LspServer::handleCodeAction(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();
    auto docIt = m_documents.find(uri);
    const std::string& docText = (docIt != m_documents.end()) ? docIt->second.text : "";

    JsonValue::Array actions;
    const auto& diags = params["context"]["diagnostics"].asArray();
    for (const auto& diag : diags) {
        std::string code = diag["code"].asString();
        const JsonValue& range = diag["range"];
        int diagLine = static_cast<int>(range["start"]["line"].asInt(0));
        int diagChar = static_cast<int>(range["start"]["character"].asInt(0));

        if (code == "L001") {
            int insertLine = diagLine;
            int insertChar = diagChar;
            if (!docText.empty()) {
                SourceManager sm;
                uint32_t fid = sm.addSource(uri, docText);
                DiagnosticEmitter emitter(sm, nullptr);
                Lexer lexer(fid, sm, &emitter);
                while (true) {
                    auto tok = lexer.nextToken();
                    if (tok.is(TokenKind::EndOfFile)) break;
                    int tLine = tok.span.start.line > 0 ? static_cast<int>(tok.span.start.line - 1) : 0;
                    int tStart = tok.span.start.column > 0 ? static_cast<int>(tok.span.start.column - 1) : 0;
                    if (tLine == diagLine && tStart >= diagChar) {
                        if (tok.is(TokenKind::Identifier)) {
                            insertChar = (!tok.text.empty() && tok.text[0] == '$') ? (tStart + 1) : tStart;
                            break;
                        }
                    }
                }
            }
            JsonValue editRange = JsonValue::Object{
                {"start", JsonValue::Object{{"line", JsonValue(insertLine)}, {"character", JsonValue(insertChar)}}},
                {"end", JsonValue::Object{{"line", JsonValue(insertLine)}, {"character", JsonValue(insertChar)}}}
            };
            actions.push_back(JsonValue::Object{
                {"title", JsonValue("Prefix unused variable with '_'")},
                {"kind", JsonValue("quickfix")},
                {"edit", JsonValue::Object{
                    {"changes", JsonValue::Object{
                        {uri, JsonValue::Array{
                            JsonValue::Object{{"range", editRange}, {"newText", JsonValue("_")}}
                        }}
                    }}
                }}
            });
        } else if (code == "L002") {
            JsonValue::Object actionObj{
                {"title", JsonValue("Remove unneeded 'mut'")},
                {"kind", JsonValue("quickfix")}
            };
            if (!docText.empty()) {
                SourceManager sm;
                uint32_t fid = sm.addSource(uri, docText);
                DiagnosticEmitter emitter(sm, nullptr);
                Lexer lexer(fid, sm, &emitter);
                int mutStart = -1;
                while (true) {
                    auto tok = lexer.nextToken();
                    if (tok.is(TokenKind::EndOfFile)) break;
                    int tLine = tok.span.start.line > 0 ? static_cast<int>(tok.span.start.line - 1) : 0;
                    int tStart = tok.span.start.column > 0 ? static_cast<int>(tok.span.start.column - 1) : 0;
                    if (tLine == diagLine && tStart >= diagChar && tok.is(TokenKind::KwMut)) {
                        mutStart = tStart;
                        break;
                    }
                }
                if (mutStart >= 0) {
                    std::string lineStr = getLine(docText, diagLine);
                    int mutEnd = mutStart + 3;
                    while (mutEnd < static_cast<int>(lineStr.size()) &&
                           (lineStr[mutEnd] == ' ' || lineStr[mutEnd] == '\t')) {
                        ++mutEnd;
                    }
                    JsonValue delRange = JsonValue::Object{
                        {"start", JsonValue::Object{{"line", JsonValue(diagLine)}, {"character", JsonValue(mutStart)}}},
                        {"end", JsonValue::Object{{"line", JsonValue(diagLine)}, {"character", JsonValue(mutEnd)}}}
                    };
                    actionObj["edit"] = JsonValue::Object{
                        {"changes", JsonValue::Object{
                            {uri, JsonValue::Array{
                                JsonValue::Object{{"range", delRange}, {"newText", JsonValue("")}}
                            }}
                        }}
                    };
                }
            }
            actions.push_back(JsonValue(std::move(actionObj)));
        } else if (code == "E0300" || diag["message"].asString().find("undefined") != std::string::npos) {
            std::string msg = diag["message"].asString();
            std::string sym;
            size_t q1 = msg.find('\'');
            if (q1 != std::string::npos) {
                size_t q2 = msg.find('\'', q1 + 1);
                if (q2 != std::string::npos && q2 > q1 + 1) {
                    sym = msg.substr(q1 + 1, q2 - q1 - 1);
                }
            }
            std::string modPath;
            if (sym.rfind("crypto_", 0) == 0 || sym == "sha256" || sym == "hmac_sha256") {
                modPath = "std/crypto.sph";
            } else if (sym.rfind("json_", 0) == 0 || sym == "JsonDoc" || sym == "JsonNode") {
                modPath = "std/json.sph";
            } else if (sym.rfind("list_", 0) == 0 || sym.rfind("hash_map_", 0) == 0 || sym == "List" || sym == "HashMap") {
                modPath = "std/collections.sph";
            } else if (sym == "read_file" || sym == "write_file" || sym == "append_file" || sym == "file_exists") {
                modPath = "std/fs.sph";
            } else if (sym.rfind("tcp_", 0) == 0 || sym.rfind("http_", 0) == 0 || sym.rfind("ws_", 0) == 0) {
                modPath = "std/net.sph";
            }
            if (!modPath.empty()) {
                int insertLine = 0;
                if (!docText.empty()) {
                    std::istringstream iss(docText);
                    std::string ln;
                    int idx = 0;
                    while (std::getline(iss, ln)) {
                        std::string trimmed = ln;
                        size_t first = trimmed.find_first_not_of(" \t\r");
                        if (first != std::string::npos) trimmed = trimmed.substr(first);
                        else trimmed.clear();
                        if (trimmed.rfind("<?", 0) == 0 || trimmed.rfind("import ", 0) == 0) {
                            insertLine = idx + 1;
                        } else if (!trimmed.empty()) {
                            break;
                        }
                        ++idx;
                    }
                }
                std::string importStmt = "import \"" + modPath + "\";\n";
                if (docText.find(modPath) == std::string::npos) {
                    JsonValue insRange = JsonValue::Object{
                        {"start", JsonValue::Object{{"line", JsonValue(insertLine)}, {"character", JsonValue(0)}}},
                        {"end", JsonValue::Object{{"line", JsonValue(insertLine)}, {"character", JsonValue(0)}}}
                    };
                    actions.push_back(JsonValue::Object{
                        {"title", JsonValue("Import '" + modPath + "'")},
                        {"kind", JsonValue("quickfix")},
                        {"edit", JsonValue::Object{
                            {"changes", JsonValue::Object{
                                {uri, JsonValue::Array{
                                    JsonValue::Object{{"range", insRange}, {"newText", JsonValue(importStmt)}}
                                }}
                            }}
                        }}
                    });
                }
            }
        }
    }
    return JsonValue(std::move(actions));
}

JsonValue LspServer::handleInlayHint(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();
    auto it = m_documents.find(uri);
    if (it == m_documents.end()) {
        return JsonValue(JsonValue::Array{});
    }
    auto prog = getOrParseProgram(uri, it->second.text);
    if (!prog) {
        return JsonValue(JsonValue::Array{});
    }

    std::unordered_map<std::string, std::string> fnReturnTypes;
    for (const auto& [docUri, docSrc] : collectWorkspaceDocuments(uri)) {
        auto wProg = getOrParseProgram(docUri, docSrc);
        if (!wProg) continue;
        for (const auto& fn : wProg->getFunctions()) {
            if (fn && !fn->getReturnType().empty()) {
                fnReturnTypes[fn->getName()] = fn->getReturnType();
            }
        }
    }
    for (const auto& fn : prog->getFunctions()) {
        if (fn && !fn->getReturnType().empty()) {
            fnReturnTypes[fn->getName()] = fn->getReturnType();
        }
    }

    std::function<std::string(const ExprAST&)> inferType = [&](const ExprAST& e) -> std::string {
        if (dynamic_cast<const IntegerLiteralExpr*>(&e)) return "i32";
        if (dynamic_cast<const FloatLiteralExpr*>(&e)) return "f64";
        if (dynamic_cast<const StringLiteralExpr*>(&e)) return "string";
        if (dynamic_cast<const BoolLiteralExpr*>(&e)) return "bool";
        if (const auto* ce = dynamic_cast<const CastExpr*>(&e)) return ce->getTargetType();
        if (const auto* si = dynamic_cast<const StructInitExpr*>(&e)) return si->getStructName();
        if (const auto* ne = dynamic_cast<const NewExpr*>(&e)) return ne->getClassName();
        if (const auto* call = dynamic_cast<const CallExpr*>(&e)) {
            auto rIt = fnReturnTypes.find(call->getCallee());
            if (rIt != fnReturnTypes.end() && rIt->second != "void") return rIt->second;
            return "";
        }
        if (const auto* ue = dynamic_cast<const UnaryExpr*>(&e)) {
            if (ue->getOp() == UnaryOp::LogicalNot) return "bool";
            return inferType(ue->getOperand());
        }
        if (const auto* be = dynamic_cast<const BinaryExpr*>(&e)) {
            auto op = be->getOp();
            if (op == BinaryOp::Equal || op == BinaryOp::NotEqual ||
                op == BinaryOp::Less || op == BinaryOp::LessEqual ||
                op == BinaryOp::Greater || op == BinaryOp::GreaterEqual ||
                op == BinaryOp::LogicalAnd || op == BinaryOp::LogicalOr) {
                return "bool";
            }
            std::string lt = inferType(be->getLhs());
            std::string rt = inferType(be->getRhs());
            if (lt == "string" || rt == "string") return "string";
            if (lt == "f64" || rt == "f64") return "f64";
            if (!lt.empty()) return lt;
            return rt;
        }
        return "";
    };

    JsonValue::Array hints;
    std::function<void(const StmtAST*)> walkStmt = [&](const StmtAST* st) {
        if (!st) return;
        if (const auto* vd = dynamic_cast<const VarDeclStmt*>(st)) {
            if (!vd->getTypeAnnotation().has_value()) {
                std::string inferred = inferType(vd->getInitializer());
                if (!inferred.empty() && vd->getSpan().start.line > 0) {
                    int ln = static_cast<int>(vd->getSpan().start.line - 1);
                    std::string lineStr = getLine(it->second.text, ln);
                    size_t namePos = lineStr.find(vd->getName());
                    if (namePos != std::string::npos) {
                        hints.push_back(JsonValue::Object{
                            {"position", JsonValue::Object{
                                {"line", JsonValue(ln)},
                                {"character", JsonValue(static_cast<int>(namePos + vd->getName().size()))}
                            }},
                            {"label", JsonValue(": " + inferred)},
                            {"kind", JsonValue(1)}
                        });
                    }
                }
            }
        } else if (const auto* blk = dynamic_cast<const BlockStmt*>(st)) {
            for (const auto& sub : blk->getStatements()) walkStmt(sub.get());
        } else if (const auto* ifs = dynamic_cast<const IfStmt*>(st)) {
            walkStmt(&ifs->getThenBranch());
            if (ifs->hasElse()) walkStmt(ifs->getElseBranch());
        } else if (const auto* wh = dynamic_cast<const WhileStmt*>(st)) {
            walkStmt(&wh->getBody());
        } else if (const auto* fe = dynamic_cast<const ForeachStmt*>(st)) {
            walkStmt(&fe->getBody());
        } else if (const auto* ub = dynamic_cast<const UnsafeBlockStmt*>(st)) {
            walkStmt(&ub->getBlock());
        } else if (const auto* df = dynamic_cast<const DeferStmt*>(st)) {
            walkStmt(&df->getStatement());
        } else if (const auto* tr = dynamic_cast<const TryStmt*>(st)) {
            walkStmt(&tr->getTryBlock());
            for (const auto& cc : tr->getCatchClauses()) {
                walkStmt(cc.body.get());
            }
            if (tr->hasFinally()) walkStmt(tr->getFinallyBlock());
        }
    };

    for (const auto& fn : prog->getFunctions()) {
        if (!fn || fn->isExtern()) continue;
        walkStmt(&fn->getBody());
    }
    for (const auto& cl : prog->getClasses()) {
        if (!cl) continue;
        for (const auto& m : cl->getMethods()) {
            if (m && !m->isExtern()) walkStmt(&m->getBody());
        }
    }
    return JsonValue(std::move(hints));
}

JsonValue LspServer::handleFormatting(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();
    auto it = m_documents.find(uri);
    if (it == m_documents.end()) {
        return JsonValue(JsonValue::Array{});
    }
    Formatter formatter;
    auto res = formatter.format(it->second.text);
    if (!res.success) {
        return JsonValue(JsonValue::Array{});
    }
    int endLine = 0;
    size_t lastNl = 0;
    for (size_t i = 0; i < it->second.text.size(); ++i) {
        if (it->second.text[i] == '\n') {
            ++endLine;
            lastNl = i + 1;
        }
    }
    int endCol = static_cast<int>(it->second.text.size() - lastNl);
    return JsonValue(JsonValue::Array{
        JsonValue::Object{
            {"range", JsonValue::Object{
                {"start", JsonValue::Object{{"line", JsonValue(0)}, {"character", JsonValue(0)}}},
                {"end", JsonValue::Object{{"line", JsonValue(endLine)}, {"character", JsonValue(endCol)}}}
            }},
            {"newText", JsonValue(res.formattedCode)}
        }
    });
}

void LspServer::sendFramedMessage(std::ostream& out, const std::string& payload) {
    out << "Content-Length: " << payload.size() << "\r\n\r\n" << payload;
    out.flush();
}

std::string LspServer::formatResponse(const JsonValue& id, const JsonValue& result) {
    JsonValue res = JsonValue::Object{
        {"jsonrpc", JsonValue("2.0")},
        {"id", id},
        {"result", result}
    };
    return res.serialize();
}

std::string LspServer::formatError(const JsonValue& id, int code, const std::string& message) {
    JsonValue res = JsonValue::Object{
        {"jsonrpc", JsonValue("2.0")},
        {"id", id},
        {"error", JsonValue::Object{
            {"code", JsonValue(code)},
            {"message", JsonValue(message)}
        }}
    };
    return res.serialize();
}

std::string LspServer::formatNotification(const std::string& method, const JsonValue& params) {
    JsonValue notif = JsonValue::Object{
        {"jsonrpc", JsonValue("2.0")},
        {"method", JsonValue(method)},
        {"params", params}
    };
    return notif.serialize();
}

} // namespace sph::lsp

