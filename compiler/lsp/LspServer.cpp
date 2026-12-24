#include "LspServer.hpp"
#include "compiler/Version.hpp"
#include "compiler/formatter/Formatter.hpp"
#include "compiler/lexer/Lexer.hpp"
#include "compiler/lint/LintEngine.hpp"
#include <cctype>
#include <filesystem>
#include <fstream>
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
        {"textDocumentSync", JsonValue(1)}, // Full sync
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

void LspServer::handleDidChange(const JsonValue& params, std::ostream* out) {
    const auto& doc = params["textDocument"];
    std::string uri = doc["uri"].asString();
    int version = static_cast<int>(doc["version"].asInt(0));

    const auto& changes = params["contentChanges"].asArray();
    if (!changes.empty()) {
        // Full text synchronization
        std::string newText = changes.back()["text"].asString();
        m_documents[uri] = DocumentState{uri, newText, version};
        publishDiagnostics(uri, newText, out);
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

void LspServer::publishDiagnostics(const std::string& uri, const std::string& text, std::ostream* out) {
    if (!out) return;

    SourceManager sm;
    uint32_t fileId = sm.addSource(uri, text);
    DiagnosticEmitter emitter(sm, nullptr); // Do not output to std::cerr, capture into diagnostics vector

    Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();

    if (program) {
        SemanticAnalyzer analyzer(emitter);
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
        // 2. Check AST for declared symbols
        SourceManager sm;
        uint32_t fileId = sm.addSource(uri, it->second.text);
        DiagnosticEmitter emitter(sm, nullptr);
        Parser parser(fileId, sm, &emitter);
        auto program = parser.parseProgram();

        if (program) {
            for (const auto& fn : program->getFunctions()) {
                if (fn->getName() == word) {
                    std::ostringstream sig;
                    sig << "```santientphp\n";
                    if (fn->isAsync()) sig << "async ";
                    sig << "fn " << fn->getName() << "(";
                    const auto& params = fn->getParams();
                    for (size_t p = 0; p < params.size(); ++p) {
                        if (p > 0) sig << ", ";
                        if (params[p].isByRef) sig << "&";
                        sig << params[p].name << ": " << params[p].type;
                    }
                    sig << "): " << fn->getReturnType() << "\n```";
                    markdown = sig.str();
                    break;
                }
            }
            if (markdown.empty()) {
                for (const auto& st : program->getStructs()) {
                    if (st->getName() == word) {
                        std::ostringstream sig;
                        sig << "```santientphp\nstruct " << st->getName() << " {\n";
                        for (const auto& f : st->getFields()) {
                            sig << "    " << f.name << ": " << f.type << ",\n";
                        }
                        sig << "}\n```";
                        markdown = sig.str();
                        break;
                    }
                }
            }
            if (markdown.empty()) {
                for (const auto& cl : program->getClasses()) {
                    if (cl->getName() == word) {
                        markdown = "```santientphp\nclass " + cl->getName() + "\n```";
                        break;
                    }
                }
            }
            if (markdown.empty()) {
                for (const auto& en : program->getEnums()) {
                    if (en->getName() == word) {
                        markdown = "```santientphp\nenum " + en->getName() + "\n```";
                        break;
                    }
                }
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
        "i32", "i64", "u32", "u64", "f32", "f64", "bool", "string", "void", "dynamic",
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

    // 4. In-scope AST symbols from document (via AST cache)
    auto it = m_documents.find(uri);
    if (it != m_documents.end()) {
        auto program = getOrParseProgram(uri, it->second.text);
        if (program) {
            for (const auto& fn : program->getFunctions()) {
                addItem(fn->getName(), 3, "fn " + fn->getName() + "(...): " + fn->getReturnType());
            }
            for (const auto& st : program->getStructs()) {
                addItem(st->getName(), 22, "struct " + st->getName());
            }
            for (const auto& cl : program->getClasses()) {
                addItem(cl->getName(), 7, "class " + cl->getName());
            }
            for (const auto& en : program->getEnums()) {
                addItem(en->getName(), 13, "enum " + en->getName());
            }
        }
    }

    return JsonValue(std::move(items));
}

namespace {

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
    return std::filesystem::path(pathStr);
}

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

    // Recursively resolve on-disk imports from queued documents
    std::error_code ec;
    for (size_t idx = 0; idx < docs.size() && docs.size() < 64; ++idx) {
        SourceManager sm;
        uint32_t fid = sm.addSource(docs[idx].first, docs[idx].second);
        DiagnosticEmitter emitter(sm, nullptr);
        Parser parser(fid, sm, &emitter);
        auto prog = parser.parseProgram();
        if (!prog) continue;

        std::filesystem::path baseDir = uriToFilesystemPath(docs[idx].first).parent_path();
        for (const auto& imp : prog->getImports()) {
            if (!imp) continue;
            std::string rel = imp->getPath();
            std::vector<std::filesystem::path> candidates;
            if (!baseDir.empty()) candidates.push_back(baseDir / rel);
            candidates.push_back(std::filesystem::path("stdlib") / rel);
            candidates.push_back(std::filesystem::path("stdlib/std") / rel);

            // Also match open in-memory document ending with the imported filename
            for (const auto& [openUri, openState] : m_documents) {
                if (openUri.size() >= rel.size() &&
                    openUri.compare(openUri.size() - rel.size(), rel.size(), rel) == 0) {
                    pushDoc(openUri, openState.text);
                }
            }

            for (const auto& cand : candidates) {
                if (std::filesystem::exists(cand, ec) && std::filesystem::is_regular_file(cand, ec)) {
                    std::string resolvedUri = filesystemPathToUri(cand);
                    if (m_documents.find(resolvedUri) == m_documents.end() && seen.find(resolvedUri) == seen.end()) {
                        std::ifstream ifs(cand);
                        if (ifs.is_open()) {
                            std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                            pushDoc(resolvedUri, std::move(content));
                        }
                    }
                    break;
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
        SourceManager sm;
        uint32_t fileId = sm.addSource(docUri, docText);
        DiagnosticEmitter emitter(sm, nullptr);
        Parser parser(fileId, sm, &emitter);
        auto program = parser.parseProgram();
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
        SourceManager sm;
        uint32_t fid = sm.addSource(docUri, docText);
        DiagnosticEmitter emitter(sm, nullptr);
        Parser parser(fid, sm, &emitter);
        auto prog = parser.parseProgram();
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

    SourceManager sm;
    uint32_t fileId = sm.addSource(uri, it->second.text);
    DiagnosticEmitter emitter(sm, nullptr);
    Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();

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
    uint32_t fid = sm.addSource(uri, text);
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

    auto isIdentChar = [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '$';
    };

    JsonValue::Array locations;
    auto docs = collectWorkspaceDocuments(uri);
    for (const auto& [docUri, docText] : docs) {
        int curLine = 0;
        size_t pos = 0;
        while (pos <= docText.size()) {
            size_t nl = docText.find('\n', pos);
            std::string lineStr = (nl == std::string::npos) ? docText.substr(pos) : docText.substr(pos, nl - pos);
            size_t scan = 0;
            while (scan < lineStr.size()) {
                size_t hit = lineStr.find(word, scan);
                if (hit == std::string::npos) break;
                bool leftOk = (hit == 0) || !isIdentChar(static_cast<unsigned char>(lineStr[hit - 1]));
                size_t rightIdx = hit + word.size();
                bool rightOk = (rightIdx >= lineStr.size()) || !isIdentChar(static_cast<unsigned char>(lineStr[rightIdx]));
                if (leftOk && rightOk) {
                    locations.push_back(JsonValue::Object{
                        {"uri", JsonValue(docUri)},
                        {"range", JsonValue::Object{
                            {"start", JsonValue::Object{{"line", JsonValue(curLine)}, {"character", JsonValue(static_cast<int>(hit))}}},
                            {"end", JsonValue::Object{{"line", JsonValue(curLine)}, {"character", JsonValue(static_cast<int>(rightIdx))}}}
                        }}
                    });
                }
                scan = hit + word.size();
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
            ++curLine;
        }
    }
    return JsonValue(std::move(locations));
}

JsonValue LspServer::handleCodeAction(const JsonValue& /*id*/, const JsonValue& params) {
    std::string uri = params["textDocument"]["uri"].asString();
    JsonValue::Array actions;
    const auto& diags = params["context"]["diagnostics"].asArray();
    for (const auto& diag : diags) {
        std::string code = diag["code"].asString();
        const JsonValue& range = diag["range"];
        if (code == "L001") {
            JsonValue editRange = JsonValue::Object{
                {"start", range["start"]},
                {"end", range["start"]}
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
            actions.push_back(JsonValue::Object{
                {"title", JsonValue("Variable does not need 'mut'")},
                {"kind", JsonValue("quickfix")}
            });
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

    JsonValue::Array hints;
    for (const auto& fn : prog->getFunctions()) {
        if (!fn || fn->isExtern()) continue;
        for (const auto& st : fn->getBody().getStatements()) {
            const auto* vd = dynamic_cast<const VarDeclStmt*>(st.get());
            if (!vd || vd->getTypeAnnotation().has_value()) continue;
            std::string inferred;
            if (dynamic_cast<const IntegerLiteralExpr*>(&vd->getInitializer())) inferred = ": i32";
            else if (dynamic_cast<const FloatLiteralExpr*>(&vd->getInitializer())) inferred = ": f64";
            else if (dynamic_cast<const StringLiteralExpr*>(&vd->getInitializer())) inferred = ": string";
            else if (dynamic_cast<const BoolLiteralExpr*>(&vd->getInitializer())) inferred = ": bool";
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
                        {"label", JsonValue(inferred)},
                        {"kind", JsonValue(1)}
                    });
                }
            }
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

