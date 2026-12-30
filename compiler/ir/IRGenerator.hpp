#pragma once

#include "IRModule.hpp"
#include "compiler/ast/ASTVisitor.hpp"
#include "compiler/ast/DeclAST.hpp"
#include "compiler/ast/ExprAST.hpp"
#include "compiler/ast/StmtAST.hpp"
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sph {

class SourceManager;

class IRGenerator : public ASTVisitor {
public:
    IRGenerator() = default;
    ~IRGenerator();

    std::unique_ptr<IRModule> generate(ProgramAST& program, const std::string& moduleName = "main", const SourceManager* sm = nullptr);

    [[nodiscard]] const SourceLocation& getCurrentLoc() const noexcept { return m_currentLoc; }
    void setCurrentLoc(SourceLocation loc) noexcept { m_currentLoc = loc; }
    void setBoundsCheck(bool enabled) noexcept { m_boundsCheck = enabled; }
    [[nodiscard]] bool isBoundsCheckEnabled() const noexcept { return m_boundsCheck; }

    void visit(IntegerLiteralExpr& node) override;
    void visit(FloatLiteralExpr& node) override;
    void visit(StringLiteralExpr& node) override;
    void visit(BoolLiteralExpr& node) override;
    void visit(VariableExpr& node) override;
    void visit(BinaryExpr& node) override;
    void visit(UnaryExpr& node) override;
    void visit(CallExpr& node) override;
    void visit(AssignExpr& node) override;
    void visit(StructInitExpr& node) override;
    void visit(MemberAccessExpr& node) override;
    void visit(ArrayLiteralExpr& node) override;
    void visit(IndexExpr& node) override;
    void visit(RangeExpr& node) override;
    void visit(SliceExpr& node) override;
    void visit(ScopedAccessExpr& node) override;
    void visit(ThisExpr& node) override;
    void visit(MethodCallExpr& node) override;
    void visit(CastExpr& node) override;
    void visit(RcNewExpr& node) override;
    void visit(RcCountExpr& node) override;
    void visit(ArcNewExpr& node) override;
    void visit(ArcCountExpr& node) override;
    void visit(ArcCloneExpr& node) override;
    void visit(BoxNewExpr& node) override;
    void visit(ArenaNewExpr& node) override;
    void visit(ArenaAllocExpr& node) override;
    void visit(ArenaResetExpr& node) override;
    void visit(ArenaDestroyExpr& node) override;
    void visit(VecNewExpr& node) override;
    void visit(NewExpr& node) override;
    void visit(AwaitExpr& node) override;
    void visit(MatchExpr& node) override;
    void visit(TryPropagateExpr& node) override;
    void visit(SizeofExpr& node) override;
    void visit(ClosureExpr& node) override;

    void visit(VarDeclStmt& node) override;
    void visit(ReturnStmt& node) override;
    void visit(IfStmt& node) override;
    void visit(WhileStmt& node) override;
    void visit(ForeachStmt& node) override;
    void visit(BreakStmt& node) override;
    void visit(ContinueStmt& node) override;
    void visit(ExprStmt& node) override;
    void visit(EchoStmt& node) override;
    void visit(ThrowStmt& node) override;
    void visit(TryStmt& node) override;
    void visit(DeferStmt& node) override;
    void visit(BlockStmt& node) override;
    void visit(UnsafeBlockStmt& node) override;

    void visit(ImportDecl& node) override;
    void visit(FunctionDecl& node) override;
    void visit(StructDecl& node) override;
    void visit(EnumDecl& node) override;
    void visit(InterfaceDecl& node) override;
    void visit(ClassDecl& node) override;
    void visit(ProgramAST& node) override;

private:
    std::shared_ptr<Type> resolveType(const std::string& name) const;
    std::string nextTemp();
    void pushScope();
    void popScope();
    void setVariable(const std::string& name, std::shared_ptr<IRValue> slot);
    [[nodiscard]] std::shared_ptr<IRValue> getVariable(const std::string& name) const;
    std::shared_ptr<IRValue> coerceToInterface(std::shared_ptr<IRValue> val, const std::shared_ptr<Type>& targetType);
    static bool isValueAggregate(const std::shared_ptr<Type>& type) noexcept;
    std::shared_ptr<IRValue> emitLValueAddress(ExprAST& expr);
    std::shared_ptr<IRValue> emitBaseForMemberOrIndex(ExprAST& baseExpr);
    void emitAggregateCopy(std::shared_ptr<IRValue> dstPtr, std::shared_ptr<IRValue> srcPtr, const std::shared_ptr<Type>& type);
    std::shared_ptr<IRValue> coerceToClosure(std::shared_ptr<IRValue> fnVal, const std::shared_ptr<ClosureType>& closureType);
    void emitFunctionReturnCleanups(const std::string& returnedVarName);
    std::shared_ptr<IRValue> boxToDynamic(std::shared_ptr<IRValue> val);
    std::shared_ptr<IRValue> unboxFromDynamic(std::shared_ptr<IRValue> val, const std::shared_ptr<Type>& targetType);
    void executeDeferredInCurrentScope();
    void executeDeferredAcrossAllScopes();
    std::shared_ptr<IRValue> emitArenaAlloc(std::shared_ptr<IRValue> arenaVal, ExprAST& valueExpr);
    void emitInst(std::shared_ptr<IRInstruction> inst);

    std::shared_ptr<IRValue> makeStringSlice(std::shared_ptr<IRValue> ptrVal, std::shared_ptr<IRValue> lenVal);
    std::shared_ptr<IRValue> makeStringSliceFromLiteral(const std::string& text);
    std::shared_ptr<IRValue> extractStringPtr(std::shared_ptr<IRValue> strVal);
    std::shared_ptr<IRValue> extractStringLen(std::shared_ptr<IRValue> strVal);

    void emitDropForValue(std::shared_ptr<IRValue> valOrSlot, const std::shared_ptr<Type>& type, bool isSlotPtr = true);
    void registerCleanupVar(const std::string& name, std::shared_ptr<IRValue> slot, const std::shared_ptr<Type>& type);
    void markVarMoved(const std::string& name);
    void resetVarLive(const std::string& name, bool live);
    void emitDropVarIfLive(const std::string& name);
    void emitCleanupsDownTo(size_t targetDepth);
    void trackTempDrop(std::shared_ptr<IRValue> val, const std::shared_ptr<Type>& type);
    void consumeTempDrop(const std::shared_ptr<IRValue>& val);
    void flushTempDrops();
    void emitFormatCall(CallExpr& node);
    [[nodiscard]] std::string getFilenameForLoc(const SourceLocation& loc) const;
    void emitNullCheck(const std::shared_ptr<IRValue>& ptrVal, const SourceSpan& span);
    void emitBoundsCheck(std::shared_ptr<IRValue> idxVal, std::shared_ptr<IRValue> lenVal, const SourceSpan& span);

    std::unique_ptr<IRModule> m_module;
    IRFunction* m_currentFunction = nullptr;
    IRBasicBlock* m_currentBlock = nullptr;
    std::shared_ptr<IRValue> m_lastValue;
    size_t m_tempCounter = 0;
    size_t m_thunkCounter = 0;
    SourceLocation m_currentLoc;
    bool m_boundsCheck = false;
    std::unordered_map<uint32_t, std::string> m_sourceFilenames;

    struct CleanupEntry {
        enum class Kind { Defer, Var };
        Kind kind = Kind::Defer;
        StmtAST* deferStmt = nullptr;
        std::string varName;
        std::shared_ptr<IRValue> slot;
        std::shared_ptr<Type> type;
        std::shared_ptr<IRValue> dropFlag;
    };
    struct PendingTempDrop {
        std::shared_ptr<IRValue> val;
        std::shared_ptr<Type> type;
        bool isSlotPtr = true;
    };

    std::unordered_map<std::string, std::shared_ptr<Type>> m_types;
    std::unordered_map<std::string, std::vector<std::shared_ptr<Type>>> m_functionParamTypes;
    std::unordered_map<std::string, std::vector<bool>> m_functionParamByRef;
    std::unordered_map<std::string, std::shared_ptr<Type>> m_externFunctions;
    std::unordered_map<std::string, std::unordered_map<std::string, int64_t>> m_enumVariants;
    std::vector<std::unordered_map<std::string, std::shared_ptr<IRValue>>> m_variableScopes;
    std::vector<std::vector<CleanupEntry>> m_cleanupScopes;
    std::vector<PendingTempDrop> m_pendingTempDrops;
    std::vector<std::shared_ptr<IRValue>> m_activeExceptionFrames;
    std::vector<size_t> m_activeTryScopeDepths;
    std::unordered_set<std::string> m_byRefVars;
    std::unordered_set<std::string> m_asyncFunctions;

    struct LoopContext {
        IRBasicBlock* continueBlock;
        IRBasicBlock* breakBlock;
        size_t scopeDepth = 0;
    };
    std::vector<LoopContext> m_loopStack;
};

} // namespace sph

