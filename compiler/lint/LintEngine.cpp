#include "LintEngine.hpp"
#include "compiler/ast/ASTVisitor.hpp"
#include "compiler/ast/DeclAST.hpp"
#include "compiler/diagnostics/DiagnosticEmitter.hpp"
#include "compiler/lsp/Json.hpp"
#include "compiler/parser/Parser.hpp"
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace sph {

namespace {

class LinterVisitor : public ASTVisitor {
public:
    LinterVisitor(const SourceManager& sm, uint32_t fileId, std::vector<LintIssue>& outIssues)
        : m_sm(sm), m_fileId(fileId), m_issues(outIssues) {}

    void visit(ProgramAST& node) override {
        for (const auto& st : node.getStructs()) {
            if (st) st->accept(*this);
        }
        for (const auto& cl : node.getClasses()) {
            if (cl) cl->accept(*this);
        }
        for (const auto& fn : node.getFunctions()) {
            if (fn) fn->accept(*this);
        }
    }

    void visit(ImportDecl&) override {}
    void visit(StructDecl&) override {}
    void visit(EnumDecl&) override {}
    void visit(InterfaceDecl&) override {}

    void visit(ClassDecl& node) override {
        for (const auto& m : node.getMethods()) {
            if (m) m->accept(*this);
        }
    }

    void visit(FunctionDecl& node) override {
        if (node.isExtern()) return;
        const std::string& fnName = node.getName();
        if (node.getParams().size() > 8) {
            emit("L007", LintSeverity::Warning,
                 "Function '" + fnName + "' takes " + std::to_string(node.getParams().size()) +
                 " parameters (consider grouping into a struct)",
                 node.getSpan(), "");
        }

        pushScope();
        for (const auto& p : node.getParams()) {
            if (p.name != "this") {
                declareVar(p.name, p.isByRef, true, p.span);
            }
        }
        node.getBody().accept(*this);
        popScope();
    }

    void visit(BlockStmt& node) override {
        pushScope();
        bool terminated = false;
        bool warnedDead = false;
        for (const auto& st : node.getStatements()) {
            if (!st) continue;
            if (terminated && !warnedDead) {
                emit("L003", LintSeverity::Warning,
                     "Unreachable statement after control-flow terminator",
                     st->getSpan(), "Remove unreachable code");
                warnedDead = true;
            }
            st->accept(*this);
            if (dynamic_cast<const ReturnStmt*>(st.get()) ||
                dynamic_cast<const BreakStmt*>(st.get()) ||
                dynamic_cast<const ContinueStmt*>(st.get()) ||
                dynamic_cast<const ThrowStmt*>(st.get())) {
                terminated = true;
            }
        }
        popScope();
    }

    void visit(UnsafeBlockStmt& node) override {
        if (node.getBlock().getStatements().empty()) {
            emit("L003", LintSeverity::Note,
                 "Empty 'unsafe' block serves no purpose",
                 node.getSpan(), "Remove empty unsafe block");
        }
        node.getBlock().accept(*this);
    }

    void visit(VarDeclStmt& node) override {
        node.getInitializer().accept(*this);
        if (hasOuterVar(node.getName()) && !node.getName().empty() && node.getName()[0] != '_') {
            emit("L004", LintSeverity::Note,
                 "Variable '" + node.getName() + "' shadows an outer binding",
                 node.getSpan(), "Rename variable to avoid shadowing");
        }
        declareVar(node.getName(), node.isMut(), false, node.getSpan());
    }

    void visit(ReturnStmt& node) override {
        if (node.hasValue() && node.getValue()) {
            node.getValue()->accept(*this);
        }
    }

    void visit(IfStmt& node) override {
        node.getCondition().accept(*this);
        if (node.getThenBranch().getStatements().empty()) {
            emit("L006", LintSeverity::Warning,
                 "Empty 'if' branch body",
                 node.getThenBranch().getSpan(), "Add implementation or remove empty branch");
        }
        node.getThenBranch().accept(*this);
        if (node.hasElse() && node.getElseBranch()) {
            if (const auto* elseBlk = dynamic_cast<const BlockStmt*>(node.getElseBranch())) {
                if (elseBlk->getStatements().empty()) {
                    emit("L006", LintSeverity::Warning,
                         "Empty 'else' branch body",
                         elseBlk->getSpan(), "Remove empty else branch");
                }
            }
            const_cast<StmtAST*>(node.getElseBranch())->accept(*this);
        }
    }

    void visit(WhileStmt& node) override {
        node.getCondition().accept(*this);
        if (node.getBody().getStatements().empty()) {
            emit("L006", LintSeverity::Warning,
                 "Empty 'while' loop body",
                 node.getBody().getSpan(), "");
        }
        node.getBody().accept(*this);
    }

    void visit(ForeachStmt& node) override {
        node.getCollection().accept(*this);
        pushScope();
        if (node.hasKeyVar()) {
            declareVar(node.getKeyVar(), false, false, node.getSpan());
        }
        declareVar(node.getValVar(), false, false, node.getSpan());
        node.getBody().accept(*this);
        popScope();
    }

    void visit(BreakStmt&) override {}
    void visit(ContinueStmt&) override {}

    void visit(ExprStmt& node) override {
        // L008: Warn if discarding a try/call result via bare variable or literal
        if (const auto* lit = dynamic_cast<const IntegerLiteralExpr*>(&node.getExpr())) {
            (void)lit;
            emit("L008", LintSeverity::Note,
                 "Statement expression evaluates to a constant with no side effects",
                 node.getSpan(), "");
        }
        node.getExpr().accept(*this);
    }

    void visit(EchoStmt& node) override {
        for (const auto& e : node.getExpressions()) {
            if (e) e->accept(*this);
        }
    }

    void visit(ThrowStmt& node) override {
        node.getExpr().accept(*this);
    }

    void visit(TryStmt& node) override {
        node.getTryBlock().accept(*this);
        for (const auto& c : node.getCatchClauses()) {
            if (!c.body) continue;
            if (c.body->getStatements().empty()) {
                emit("L005", LintSeverity::Warning,
                     "Empty 'catch' block silently swallows exceptions",
                     c.span, "Log or rethrow the caught exception");
            }
            pushScope();
            if (!c.varName.empty()) {
                declareVar(c.varName, false, true, c.span);
            }
            c.body->accept(*this);
            popScope();
        }
        if (node.hasFinally() && node.getFinallyBlock()) {
            const_cast<BlockStmt*>(node.getFinallyBlock())->accept(*this);
        }
    }

    void visit(DeferStmt& node) override {
        node.getStatement().accept(*this);
    }

    void visit(IntegerLiteralExpr&) override {}
    void visit(FloatLiteralExpr&) override {}
    void visit(StringLiteralExpr&) override {}
    void visit(BoolLiteralExpr&) override {}
    void visit(ThisExpr&) override {}
    void visit(ScopedAccessExpr&) override {}
    void visit(SizeofExpr&) override {}

    void visit(VariableExpr& node) override {
        markUsed(node.getName());
    }

    void visit(BinaryExpr& node) override {
        if (node.getOp() == BinaryOp::Equal || node.getOp() == BinaryOp::NotEqual) {
            const auto* lhsVar = dynamic_cast<const VariableExpr*>(&node.getLhs());
            const auto* rhsVar = dynamic_cast<const VariableExpr*>(&node.getRhs());
            if (lhsVar && rhsVar && lhsVar->getName() == rhsVar->getName()) {
                emit("L006", LintSeverity::Warning,
                     "Self-comparison of '" + lhsVar->getName() + "' with itself",
                     node.getSpan(), "");
            }
        }
        node.getLhs().accept(*this);
        node.getRhs().accept(*this);
    }

    void visit(UnaryExpr& node) override {
        if (node.getOp() == UnaryOp::AddressOf && node.isMut()) {
            if (const auto* v = dynamic_cast<const VariableExpr*>(&node.getOperand())) {
                markMutated(v->getName());
            }
        }
        node.getOperand().accept(*this);
    }

    void visit(CallExpr& node) override {
        for (const auto& a : node.getArgs()) {
            if (a) {
                if (const auto* v = dynamic_cast<const VariableExpr*>(a.get())) {
                    markMutated(v->getName()); // might pass by-ref
                }
                a->accept(*this);
            }
        }
    }

    void visit(AssignExpr& node) override {
        if (const auto* v = dynamic_cast<const VariableExpr*>(&node.getTarget())) {
            markUsed(v->getName());
            markMutated(v->getName());
        } else if (const auto* m = dynamic_cast<const MemberAccessExpr*>(&node.getTarget())) {
            if (const auto* bv = dynamic_cast<const VariableExpr*>(&m->getBase())) {
                markMutated(bv->getName());
            }
        } else if (const auto* idx = dynamic_cast<const IndexExpr*>(&node.getTarget())) {
            if (const auto* bv = dynamic_cast<const VariableExpr*>(&idx->getBase())) {
                markMutated(bv->getName());
            }
        }
        node.getTarget().accept(*this);
        node.getValue().accept(*this);
    }

    void visit(StructInitExpr& node) override {
        for (const auto& f : node.getFields()) {
            if (f.second) f.second->accept(*this);
        }
    }

    void visit(MemberAccessExpr& node) override {
        node.getBase().accept(*this);
    }

    void visit(ArrayLiteralExpr& node) override {
        for (const auto& el : node.getElements()) {
            if (el.key) el.key->accept(*this);
            if (el.value) el.value->accept(*this);
        }
    }

    void visit(IndexExpr& node) override {
        node.getBase().accept(*this);
        if (node.hasIndex()) node.getIndex().accept(*this);
    }

    void visit(RangeExpr& node) override {
        if (node.hasStart() && node.getStart()) const_cast<ExprAST*>(node.getStart())->accept(*this);
        if (node.hasEnd() && node.getEnd()) const_cast<ExprAST*>(node.getEnd())->accept(*this);
    }

    void visit(SliceExpr& node) override {
        node.getBase().accept(*this);
        node.getRange().accept(*this);
    }

    void visit(MethodCallExpr& node) override {
        if (const auto* v = dynamic_cast<const VariableExpr*>(&node.getReceiver())) {
            markMutated(v->getName());
        }
        node.getReceiver().accept(*this);
        for (const auto& a : node.getArgs()) {
            if (a) a->accept(*this);
        }
    }

    void visit(CastExpr& node) override { node.getExpr().accept(*this); }
    void visit(RcNewExpr& node) override { node.getValue().accept(*this); }
    void visit(RcCountExpr& node) override { node.getPointer().accept(*this); }
    void visit(ArcNewExpr& node) override { node.getValue().accept(*this); }
    void visit(ArcCountExpr& node) override { node.getPointer().accept(*this); }
    void visit(ArcCloneExpr& node) override { node.getPointer().accept(*this); }
    void visit(BoxNewExpr& node) override { node.getValue().accept(*this); }
    void visit(ArenaNewExpr& node) override {
        if (node.hasCapacity()) node.getCapacity().accept(*this);
    }
    void visit(ArenaAllocExpr& node) override {
        node.getArena().accept(*this);
        node.getValue().accept(*this);
    }
    void visit(ArenaResetExpr& node) override { node.getArena().accept(*this); }
    void visit(ArenaDestroyExpr& node) override { node.getArena().accept(*this); }
    void visit(VecNewExpr& node) override {
        if (node.hasCapacity()) node.getCapacity().accept(*this);
    }
    void visit(NewExpr& node) override {
        for (const auto& a : node.getArgs()) {
            if (a) a->accept(*this);
        }
    }
    void visit(AwaitExpr& node) override { node.getExpr().accept(*this); }

    void visit(MatchExpr& node) override {
        node.getCondition().accept(*this);
        for (const auto& arm : node.getArms()) {
            pushScope();
            for (const auto& pat : arm.patterns) {
                declarePatternVars(pat.get());
            }
            if (arm.guard) arm.guard->accept(*this);
            if (arm.body) arm.body->accept(*this);
            popScope();
        }
    }

    void visit(TryPropagateExpr& node) override { node.getExpr().accept(*this); }

    void visit(ClosureExpr& node) override {
        pushScope();
        for (const auto& p : node.getParams()) {
            declareVar(p.name, p.isByRef, true, p.span);
        }
        node.getBody().accept(*this);
        popScope();
    }

private:
    struct VarInfo {
        bool isMut = false;
        bool isParam = false;
        bool used = false;
        bool mutated = false;
        SourceSpan span;
    };

    void pushScope() { m_scopes.emplace_back(); }

    void popScope() {
        if (m_scopes.empty()) return;
        for (const auto& [name, info] : m_scopes.back()) {
            if (name.empty() || name[0] == '_') continue;
            if (!info.used && !info.isParam) {
                emit("L001", LintSeverity::Warning,
                     "Unused local variable '" + name + "'",
                     info.span, "Prefix with '_' (" + ("_" + name) + ") or remove");
            } else if (info.isMut && !info.isParam && !info.mutated && info.used) {
                emit("L002", LintSeverity::Note,
                     "Variable '" + name + "' does not need to be mutable ('mut')",
                     info.span, "Remove 'mut'");
            }
        }
        m_scopes.pop_back();
    }

    void declarePatternVars(const Pattern* p) {
        if (!p) return;
        if (p->kind == PatternKind::Variable && !p->name.empty()) {
            declareVar(p->name, false, false, p->span);
        }
        for (const auto& sub : p->subPatterns) {
            declarePatternVars(sub.get());
        }
    }

    void declareVar(const std::string& name, bool isMut, bool isParam, const SourceSpan& span) {
        if (m_scopes.empty()) pushScope();
        m_scopes.back()[name] = VarInfo{isMut, isParam, false, false, span};
    }

    bool hasOuterVar(const std::string& name) const {
        if (m_scopes.size() <= 1) return false;
        for (size_t i = m_scopes.size() - 1; i > 0; --i) {
            if (m_scopes[i - 1].count(name)) return true;
        }
        return false;
    }

    void markUsed(const std::string& name) {
        for (auto it = m_scopes.rbegin(); it != m_scopes.rend(); ++it) {
            auto found = it->find(name);
            if (found != it->end()) {
                found->second.used = true;
                return;
            }
        }
    }

    void markMutated(const std::string& name) {
        for (auto it = m_scopes.rbegin(); it != m_scopes.rend(); ++it) {
            auto found = it->find(name);
            if (found != it->end()) {
                found->second.mutated = true;
                return;
            }
        }
    }

    void emit(const std::string& code, LintSeverity sev, const std::string& msg,
              const SourceSpan& span, const std::string& fixHint) {
        if (span.start.fileId != m_fileId && span.start.fileId != 0) return;
        std::string filename = "<unknown>";
        if (const auto* sf = m_sm.getFile(m_fileId)) {
            filename = sf->getFilename();
        }
        m_issues.push_back(LintIssue{
            code, sev, msg, filename,
            span.start.line > 0 ? span.start.line : 1,
            span.start.column > 0 ? span.start.column : 1,
            span.end.line > 0 ? span.end.line : (span.start.line > 0 ? span.start.line : 1),
            span.end.column > 0 ? span.end.column : (span.start.column > 0 ? span.start.column + 1 : 2),
            fixHint
        });
    }

    const SourceManager& m_sm;
    uint32_t m_fileId;
    std::vector<LintIssue>& m_issues;
    std::vector<std::unordered_map<std::string, VarInfo>> m_scopes;
};

} // namespace

std::vector<LintIssue> LintEngine::lintProgram(
    const ProgramAST& program,
    const SourceManager& sm,
    uint32_t fileId) const {
    std::vector<LintIssue> issues;
    LinterVisitor visitor(sm, fileId, issues);
    const_cast<ProgramAST&>(program).accept(visitor);
    return issues;
}

std::vector<LintIssue> LintEngine::lintSource(
    const std::string& filename,
    const std::string& code) const {
    SourceManager sm;
    uint32_t fileId = sm.addSource(filename, code);
    DiagnosticEmitter emitter(sm, nullptr);
    Parser parser(fileId, sm, &emitter);
    auto program = parser.parseProgram();
    std::vector<LintIssue> issues;
    for (const auto& d : emitter.getDiagnostics()) {
        issues.push_back(LintIssue{
            "E001", LintSeverity::Error, d.message, filename,
            d.span.start.line > 0 ? d.span.start.line : 1,
            d.span.start.column > 0 ? d.span.start.column : 1,
            d.span.end.line > 0 ? d.span.end.line : 1,
            d.span.end.column > 0 ? d.span.end.column : 2,
            ""
        });
    }
    if (program) {
        auto lints = lintProgram(*program, sm, fileId);
        issues.insert(issues.end(), lints.begin(), lints.end());
    }
    return issues;
}

std::string LintEngine::formatText(const std::vector<LintIssue>& issues) {
    std::ostringstream oss;
    for (const auto& it : issues) {
        const char* sevStr = (it.severity == LintSeverity::Error) ? "error" :
                             (it.severity == LintSeverity::Warning) ? "warning" : "note";
        oss << it.file << ":" << it.line << ":" << it.column << ": "
            << sevStr << "[" << it.code << "]: " << it.message;
        if (!it.fixHint.empty()) {
            oss << " (hint: " << it.fixHint << ")";
        }
        oss << "\n";
    }
    return oss.str();
}

std::string LintEngine::formatJson(const std::vector<LintIssue>& issues) {
    lsp::JsonValue::Array arr;
    for (const auto& it : issues) {
        std::string sevStr = (it.severity == LintSeverity::Error) ? "error" :
                             (it.severity == LintSeverity::Warning) ? "warning" : "note";
        arr.push_back(lsp::JsonValue::Object{
            {"code", lsp::JsonValue(it.code)},
            {"severity", lsp::JsonValue(sevStr)},
            {"message", lsp::JsonValue(it.message)},
            {"file", lsp::JsonValue(it.file)},
            {"line", lsp::JsonValue(static_cast<int>(it.line))},
            {"column", lsp::JsonValue(static_cast<int>(it.column))},
            {"fixHint", lsp::JsonValue(it.fixHint)}
        });
    }
    return lsp::JsonValue(std::move(arr)).serialize();
}

std::string LintEngine::formatSarif(const std::vector<LintIssue>& issues) {
    lsp::JsonValue::Array results;
    for (const auto& it : issues) {
        std::string level = (it.severity == LintSeverity::Error) ? "error" :
                            (it.severity == LintSeverity::Warning) ? "warning" : "note";
        results.push_back(lsp::JsonValue::Object{
            {"ruleId", lsp::JsonValue(it.code)},
            {"level", lsp::JsonValue(level)},
            {"message", lsp::JsonValue::Object{{"text", lsp::JsonValue(it.message)}}},
            {"locations", lsp::JsonValue::Array{
                lsp::JsonValue::Object{
                    {"physicalLocation", lsp::JsonValue::Object{
                        {"artifactLocation", lsp::JsonValue::Object{{"uri", lsp::JsonValue(it.file)}}},
                        {"region", lsp::JsonValue::Object{
                            {"startLine", lsp::JsonValue(static_cast<int>(it.line))},
                            {"startColumn", lsp::JsonValue(static_cast<int>(it.column))}
                        }}
                    }}
                }
            }}
        });
    }

    lsp::JsonValue sarif = lsp::JsonValue::Object{
        {"version", lsp::JsonValue("2.1.0")},
        {"$schema", lsp::JsonValue("https://json.schemastore.org/sarif-2.1.0.json")},
        {"runs", lsp::JsonValue::Array{
            lsp::JsonValue::Object{
                {"tool", lsp::JsonValue::Object{
                    {"driver", lsp::JsonValue::Object{
                        {"name", lsp::JsonValue("sphc lint")},
                        {"version", lsp::JsonValue("0.3.0")}
                    }}
                }},
                {"results", lsp::JsonValue(std::move(results))}
            }
        }}
    };
    return sarif.serialize();
}

} // namespace sph

