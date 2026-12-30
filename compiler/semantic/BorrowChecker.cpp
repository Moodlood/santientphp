#include "compiler/semantic/BorrowChecker.hpp"
#include <algorithm>
#include <queue>

namespace sph {

namespace {

std::string extractRootVarName(const ExprAST& expr) {
    if (const auto* ve = dynamic_cast<const VariableExpr*>(&expr)) {
        return ve->getName();
    }
    if (const auto* ma = dynamic_cast<const MemberAccessExpr*>(&expr)) {
        return extractRootVarName(ma->getBase());
    }
    if (const auto* idx = dynamic_cast<const IndexExpr*>(&expr)) {
        return extractRootVarName(idx->getBase());
    }
    return "";
}

} // namespace

bool BorrowChecker::check(ProgramAST& program) {
    for (auto& fn : program.getFunctions()) {
        if (fn && !fn->isExtern() && !fn->isGeneric()) {
            checkFunction(*fn);
        }
    }
    for (auto& cl : program.getClasses()) {
        if (!cl || cl->isGeneric()) continue;
        for (auto& method : cl->getMethods()) {
            if (method && !method->isExtern() && !method->isGeneric()) {
                checkFunction(*method);
            }
        }
    }
    return !m_emitter.hasErrors();
}

void BorrowChecker::checkFunction(FunctionDecl& fn) {
    std::unordered_map<std::string, LocalVarInfo> locals;
    std::vector<BorrowRecord> allBorrows;
    std::unordered_map<std::string, std::string> refSources;
    size_t nextBorrowId = 1;

    // Register parameters as non-local
    for (const auto& param : fn.getParams()) {
        LocalVarInfo info;
        info.name = param.name;
        info.isLocal = false;
        info.declSpan = fn.getSpan();
        locals[param.name] = info;
    }

    if (!fn.hasBody()) {
        return;
    }

    std::vector<CFGBlock> blocks;
    blocks.emplace_back(); // Entry block 0
    blocks[0].id = 0;

    size_t currentBlockId = 0;
    buildCFG(fn.getBody(), currentBlockId, blocks, locals, allBorrows, nextBorrowId, refSources, false);

    // Compute CFG liveness
    computeLiveness(blocks);

    // Check borrow safety across CFG live ranges
    checkBorrowSafety(blocks, locals, allBorrows);
}

void BorrowChecker::buildCFG(StmtAST& stmt, size_t& currentBlockId, std::vector<CFGBlock>& blocks,
                             std::unordered_map<std::string, LocalVarInfo>& locals,
                             std::vector<BorrowRecord>& allBorrows, size_t& nextBorrowId,
                             std::unordered_map<std::string, std::string>& refSources, bool inUnsafe) {
    if (auto* block = dynamic_cast<BlockStmt*>(&stmt)) {
        for (auto& s : block->getStatements()) {
            if (s) buildCFG(*s, currentBlockId, blocks, locals, allBorrows, nextBorrowId, refSources, inUnsafe);
        }
    } else if (auto* varDecl = dynamic_cast<VarDeclStmt*>(&stmt)) {
        LocalVarInfo info;
        info.name = varDecl->getName();
        info.isLocal = true;
        info.isMut = varDecl->isMut();
        info.declSpan = varDecl->getSpan();
        locals[varDecl->getName()] = info;

        CFGPoint pt;
        pt.kind = PointKind::VarDecl;
        pt.targetVar = varDecl->getName();
        pt.span = varDecl->getSpan();
        pt.inUnsafe = inUnsafe;

        if (!inUnsafe) {
            if (auto* initVar = dynamic_cast<const VariableExpr*>(&varDecl->getInitializer())) {
                auto rsIt = refSources.find(initVar->getName());
                if (rsIt != refSources.end()) {
                    refSources[varDecl->getName()] = rsIt->second;
                }
            }
        }

        extractExpressions(varDecl->getInitializer(), pt, locals, allBorrows, nextBorrowId, refSources, varDecl->getName());
        blocks[currentBlockId].points.push_back(std::move(pt));
    } else if (auto* exprStmt = dynamic_cast<ExprStmt*>(&stmt)) {
        CFGPoint pt;
        pt.kind = PointKind::Read;
        pt.span = exprStmt->getSpan();
        pt.inUnsafe = inUnsafe;

        if (auto* assign = dynamic_cast<AssignExpr*>(&exprStmt->getExpr())) {
            pt.kind = PointKind::Assign;
            std::string targetName = extractRootVarName(assign->getTarget());
            if (!targetName.empty()) {
                pt.targetVar = targetName;
                if (dynamic_cast<const VariableExpr*>(&assign->getTarget())) {
                    refSources.erase(targetName);
                    if (!inUnsafe) {
                        if (auto* valVar = dynamic_cast<const VariableExpr*>(&assign->getValue())) {
                            auto rsIt = refSources.find(valVar->getName());
                            if (rsIt != refSources.end()) {
                                refSources[targetName] = rsIt->second;
                            }
                        }
                    }
                }
            }
            extractExpressions(assign->getValue(), pt, locals, allBorrows, nextBorrowId, refSources, targetName);
            if (!dynamic_cast<const VariableExpr*>(&assign->getTarget())) {
                extractExpressions(assign->getTarget(), pt, locals, allBorrows, nextBorrowId, refSources, "");
            }
        } else {
            extractExpressions(exprStmt->getExpr(), pt, locals, allBorrows, nextBorrowId, refSources, "");
        }
        blocks[currentBlockId].points.push_back(std::move(pt));
    } else if (auto* retStmt = dynamic_cast<ReturnStmt*>(&stmt)) {
        CFGPoint pt;
        pt.kind = PointKind::Return;
        pt.span = retStmt->getSpan();
        pt.isReturn = true;
        pt.inUnsafe = inUnsafe;

        if (retStmt->hasValue() && retStmt->getValue()) {
            if (!inUnsafe) {
                if (auto* un = dynamic_cast<const UnaryExpr*>(retStmt->getValue())) {
                    if (un->getOp() == UnaryOp::AddressOf) {
                        std::string root = extractRootVarName(un->getOperand());
                        if (!root.empty()) {
                            auto it = locals.find(root);
                            if (it != locals.end() && it->second.isLocal) {
                                pt.isLocalRefReturn = true;
                                pt.targetVar = root;
                            }
                        }
                    }
                } else if (auto* ve = dynamic_cast<const VariableExpr*>(retStmt->getValue())) {
                    auto rsIt = refSources.find(ve->getName());
                    if (rsIt != refSources.end()) {
                        auto it = locals.find(rsIt->second);
                        if (it != locals.end() && it->second.isLocal) {
                            pt.isLocalRefReturn = true;
                            pt.targetVar = rsIt->second;
                        }
                    }
                }
            }
            extractExpressions(*retStmt->getValue(), pt, locals, allBorrows, nextBorrowId, refSources, "");
        }
        blocks[currentBlockId].points.push_back(std::move(pt));
        // Return terminates flow in current block
        size_t nextBlockId = blocks.size();
        blocks.emplace_back();
        blocks[nextBlockId].id = nextBlockId;
        currentBlockId = nextBlockId;
    } else if (auto* ifStmt = dynamic_cast<IfStmt*>(&stmt)) {
        CFGPoint condPt;
        condPt.kind = PointKind::Read;
        condPt.span = ifStmt->getCondition().getSpan();
        condPt.inUnsafe = inUnsafe;
        extractExpressions(ifStmt->getCondition(), condPt, locals, allBorrows, nextBorrowId, refSources, "");
        blocks[currentBlockId].points.push_back(std::move(condPt));

        size_t condBlockId = currentBlockId;
        size_t thenBlockId = blocks.size();
        blocks.emplace_back();
        blocks[thenBlockId].id = thenBlockId;

        blocks[condBlockId].successors.push_back(thenBlockId);
        blocks[thenBlockId].predecessors.push_back(condBlockId);

        size_t thenCur = thenBlockId;
        buildCFG(ifStmt->getThenBranch(), thenCur, blocks, locals, allBorrows, nextBorrowId, refSources, inUnsafe);

        size_t joinBlockId = blocks.size();
        blocks.emplace_back();
        blocks[joinBlockId].id = joinBlockId;

        blocks[thenCur].successors.push_back(joinBlockId);
        blocks[joinBlockId].predecessors.push_back(thenCur);

        if (ifStmt->hasElse() && ifStmt->getElseBranch()) {
            size_t elseBlockId = blocks.size();
            blocks.emplace_back();
            blocks[elseBlockId].id = elseBlockId;

            blocks[condBlockId].successors.push_back(elseBlockId);
            blocks[elseBlockId].predecessors.push_back(condBlockId);

            size_t elseCur = elseBlockId;
            buildCFG(*ifStmt->getElseBranch(), elseCur, blocks, locals, allBorrows, nextBorrowId, refSources, inUnsafe);

            blocks[elseCur].successors.push_back(joinBlockId);
            blocks[joinBlockId].predecessors.push_back(elseCur);
        } else {
            blocks[condBlockId].successors.push_back(joinBlockId);
            blocks[joinBlockId].predecessors.push_back(condBlockId);
        }

        currentBlockId = joinBlockId;
    } else if (auto* whileStmt = dynamic_cast<WhileStmt*>(&stmt)) {
        size_t headerBlockId = blocks.size();
        blocks.emplace_back();
        blocks[headerBlockId].id = headerBlockId;

        blocks[currentBlockId].successors.push_back(headerBlockId);
        blocks[headerBlockId].predecessors.push_back(currentBlockId);

        CFGPoint condPt;
        condPt.kind = PointKind::Read;
        condPt.span = whileStmt->getCondition().getSpan();
        condPt.inUnsafe = inUnsafe;
        extractExpressions(whileStmt->getCondition(), condPt, locals, allBorrows, nextBorrowId, refSources, "");
        blocks[headerBlockId].points.push_back(std::move(condPt));

        size_t bodyBlockId = blocks.size();
        blocks.emplace_back();
        blocks[bodyBlockId].id = bodyBlockId;

        blocks[headerBlockId].successors.push_back(bodyBlockId);
        blocks[bodyBlockId].predecessors.push_back(headerBlockId);

        size_t bodyCur = bodyBlockId;
        buildCFG(whileStmt->getBody(), bodyCur, blocks, locals, allBorrows, nextBorrowId, refSources, inUnsafe);

        blocks[bodyCur].successors.push_back(headerBlockId);
        blocks[headerBlockId].predecessors.push_back(bodyCur);

        size_t exitBlockId = blocks.size();
        blocks.emplace_back();
        blocks[exitBlockId].id = exitBlockId;

        blocks[headerBlockId].successors.push_back(exitBlockId);
        blocks[exitBlockId].predecessors.push_back(headerBlockId);

        currentBlockId = exitBlockId;
    } else if (auto* foreachStmt = dynamic_cast<ForeachStmt*>(&stmt)) {
        CFGPoint colPt;
        colPt.kind = PointKind::Read;
        colPt.span = foreachStmt->getCollection().getSpan();
        colPt.inUnsafe = inUnsafe;
        extractExpressions(foreachStmt->getCollection(), colPt, locals, allBorrows, nextBorrowId, refSources, "");
        blocks[currentBlockId].points.push_back(std::move(colPt));

        size_t headerBlockId = blocks.size();
        blocks.emplace_back();
        blocks[headerBlockId].id = headerBlockId;
        blocks[currentBlockId].successors.push_back(headerBlockId);
        blocks[headerBlockId].predecessors.push_back(currentBlockId);

        if (foreachStmt->hasKeyVar()) {
            locals[foreachStmt->getKeyVar()] = LocalVarInfo{foreachStmt->getKeyVar(), true, false, false, foreachStmt->getSpan()};
        }
        locals[foreachStmt->getValVar()] = LocalVarInfo{foreachStmt->getValVar(), true, false, false, foreachStmt->getSpan()};

        size_t bodyBlockId = blocks.size();
        blocks.emplace_back();
        blocks[bodyBlockId].id = bodyBlockId;
        blocks[headerBlockId].successors.push_back(bodyBlockId);
        blocks[bodyBlockId].predecessors.push_back(headerBlockId);

        size_t bodyCur = bodyBlockId;
        buildCFG(foreachStmt->getBody(), bodyCur, blocks, locals, allBorrows, nextBorrowId, refSources, inUnsafe);
        blocks[bodyCur].successors.push_back(headerBlockId);
        blocks[headerBlockId].predecessors.push_back(bodyCur);

        size_t exitBlockId = blocks.size();
        blocks.emplace_back();
        blocks[exitBlockId].id = exitBlockId;
        blocks[headerBlockId].successors.push_back(exitBlockId);
        blocks[exitBlockId].predecessors.push_back(headerBlockId);
        currentBlockId = exitBlockId;
    } else if (auto* tryStmt = dynamic_cast<TryStmt*>(&stmt)) {
        size_t tryStart = currentBlockId;
        buildCFG(tryStmt->getTryBlock(), currentBlockId, blocks, locals, allBorrows, nextBorrowId, refSources, inUnsafe);
        size_t joinBlockId = blocks.size();
        blocks.emplace_back();
        blocks[joinBlockId].id = joinBlockId;
        blocks[currentBlockId].successors.push_back(joinBlockId);
        blocks[joinBlockId].predecessors.push_back(currentBlockId);

        for (const auto& c : tryStmt->getCatchClauses()) {
            if (!c.body) continue;
            size_t catchId = blocks.size();
            blocks.emplace_back();
            blocks[catchId].id = catchId;
            blocks[tryStart].successors.push_back(catchId);
            blocks[catchId].predecessors.push_back(tryStart);
            if (!c.varName.empty()) {
                locals[c.varName] = LocalVarInfo{c.varName, true, false, false, c.span};
            }
            size_t catchCur = catchId;
            buildCFG(*c.body, catchCur, blocks, locals, allBorrows, nextBorrowId, refSources, inUnsafe);
            blocks[catchCur].successors.push_back(joinBlockId);
            blocks[joinBlockId].predecessors.push_back(catchCur);
        }
        currentBlockId = joinBlockId;
        if (tryStmt->hasFinally() && tryStmt->getFinallyBlock()) {
            buildCFG(*tryStmt->getFinallyBlock(), currentBlockId, blocks, locals, allBorrows, nextBorrowId, refSources, inUnsafe);
        }
    } else if (auto* deferStmt = dynamic_cast<DeferStmt*>(&stmt)) {
        buildCFG(deferStmt->getStatement(), currentBlockId, blocks, locals, allBorrows, nextBorrowId, refSources, inUnsafe);
    } else if (auto* echoStmt = dynamic_cast<EchoStmt*>(&stmt)) {
        CFGPoint pt;
        pt.kind = PointKind::Read;
        pt.span = echoStmt->getSpan();
        pt.inUnsafe = inUnsafe;
        for (const auto& e : echoStmt->getExpressions()) {
            if (e) extractExpressions(*e, pt, locals, allBorrows, nextBorrowId, refSources, "");
        }
        blocks[currentBlockId].points.push_back(std::move(pt));
    } else if (auto* throwStmt = dynamic_cast<ThrowStmt*>(&stmt)) {
        CFGPoint pt;
        pt.kind = PointKind::Read;
        pt.span = throwStmt->getSpan();
        pt.inUnsafe = inUnsafe;
        extractExpressions(throwStmt->getExpr(), pt, locals, allBorrows, nextBorrowId, refSources, "");
        blocks[currentBlockId].points.push_back(std::move(pt));
    } else if (auto* ub = dynamic_cast<UnsafeBlockStmt*>(&stmt)) {
        buildCFG(ub->getBlock(), currentBlockId, blocks, locals, allBorrows, nextBorrowId, refSources, true);
    }
}

void BorrowChecker::extractExpressions(ExprAST& expr, CFGPoint& pt,
                                       std::unordered_map<std::string, LocalVarInfo>& locals,
                                       std::vector<BorrowRecord>& allBorrows, size_t& nextBorrowId,
                                       std::unordered_map<std::string, std::string>& refSources,
                                       const std::string& boundRefVar) {
    if (auto* var = dynamic_cast<VariableExpr*>(&expr)) {
        pt.usedVars.push_back(var->getName());
    } else if (auto* un = dynamic_cast<UnaryExpr*>(&expr)) {
        if (un->getOp() == UnaryOp::AddressOf) {
            std::string borrowedName = extractRootVarName(un->getOperand());
            if (!borrowedName.empty()) {
                BorrowRecord record;
                record.id = nextBorrowId++;
                record.borrowedVar = borrowedName;
                record.refVar = boundRefVar;
                record.isMutable = un->isMut();
                auto it = locals.find(borrowedName);
                if (it != locals.end() && it->second.isMut && un->isMut()) {
                    record.isMutable = true;
                }
                record.span = un->getSpan();
                pt.borrows.push_back(record);
                allBorrows.push_back(record);
                if (!boundRefVar.empty() && !pt.inUnsafe) {
                    refSources[boundRefVar] = borrowedName;
                }
            }
        }
        extractExpressions(un->getOperand(), pt, locals, allBorrows, nextBorrowId, refSources, boundRefVar);
    } else if (auto* bin = dynamic_cast<BinaryExpr*>(&expr)) {
        extractExpressions(bin->getLhs(), pt, locals, allBorrows, nextBorrowId, refSources, boundRefVar);
        extractExpressions(bin->getRhs(), pt, locals, allBorrows, nextBorrowId, refSources, boundRefVar);
    } else if (auto* call = dynamic_cast<CallExpr*>(&expr)) {
        for (auto& arg : call->getArgs()) {
            if (arg) extractExpressions(*arg, pt, locals, allBorrows, nextBorrowId, refSources, "");
        }
    } else if (auto* mcall = dynamic_cast<MethodCallExpr*>(&expr)) {
        extractExpressions(mcall->getReceiver(), pt, locals, allBorrows, nextBorrowId, refSources, "");
        for (auto& arg : mcall->getArgs()) {
            if (arg) extractExpressions(*arg, pt, locals, allBorrows, nextBorrowId, refSources, "");
        }
    } else if (auto* ma = dynamic_cast<MemberAccessExpr*>(&expr)) {
        extractExpressions(ma->getBase(), pt, locals, allBorrows, nextBorrowId, refSources, "");
    } else if (auto* idx = dynamic_cast<IndexExpr*>(&expr)) {
        extractExpressions(idx->getBase(), pt, locals, allBorrows, nextBorrowId, refSources, "");
        if (idx->hasIndex()) {
            extractExpressions(idx->getIndex(), pt, locals, allBorrows, nextBorrowId, refSources, "");
        }
    } else if (auto* si = dynamic_cast<StructInitExpr*>(&expr)) {
        for (auto& f : si->getFields()) {
            if (f.second) extractExpressions(*f.second, pt, locals, allBorrows, nextBorrowId, refSources, "");
        }
    } else if (auto* al = dynamic_cast<ArrayLiteralExpr*>(&expr)) {
        for (auto& el : al->getElements()) {
            if (el.key) extractExpressions(*el.key, pt, locals, allBorrows, nextBorrowId, refSources, "");
            if (el.value) extractExpressions(*el.value, pt, locals, allBorrows, nextBorrowId, refSources, "");
        }
    } else if (auto* ce = dynamic_cast<CastExpr*>(&expr)) {
        extractExpressions(ce->getExpr(), pt, locals, allBorrows, nextBorrowId, refSources, boundRefVar);
    } else if (auto* tp = dynamic_cast<TryPropagateExpr*>(&expr)) {
        extractExpressions(tp->getExpr(), pt, locals, allBorrows, nextBorrowId, refSources, "");
    } else if (auto* me = dynamic_cast<MatchExpr*>(&expr)) {
        extractExpressions(me->getCondition(), pt, locals, allBorrows, nextBorrowId, refSources, "");
        for (auto& arm : me->getArms()) {
            if (arm.guard) extractExpressions(*arm.guard, pt, locals, allBorrows, nextBorrowId, refSources, "");
            if (arm.body) extractExpressions(*arm.body, pt, locals, allBorrows, nextBorrowId, refSources, "");
        }
    } else if (auto* assign = dynamic_cast<AssignExpr*>(&expr)) {
        extractExpressions(assign->getTarget(), pt, locals, allBorrows, nextBorrowId, refSources, "");
        extractExpressions(assign->getValue(), pt, locals, allBorrows, nextBorrowId, refSources, "");
    }
}

void BorrowChecker::computeLiveness(std::vector<CFGBlock>& blocks) {
    // 1. Identify defs and uses per block
    for (auto& block : blocks) {
        for (const auto& pt : block.points) {
            for (const auto& u : pt.usedVars) {
                if (block.defs.find(u) == block.defs.end()) {
                    block.uses.insert(u);
                }
            }
            if (!pt.targetVar.empty()) {
                block.defs.insert(pt.targetVar);
            }
        }
    }

    // 2. Iterative backward dataflow analysis
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto it = blocks.rbegin(); it != blocks.rend(); ++it) {
            auto& block = *it;

            std::unordered_set<std::string> newLiveOut;
            for (size_t succId : block.successors) {
                if (succId < blocks.size()) {
                    newLiveOut.insert(blocks[succId].liveIn.begin(), blocks[succId].liveIn.end());
                }
            }

            std::unordered_set<std::string> newLiveIn = block.uses;
            for (const auto& v : newLiveOut) {
                if (block.defs.find(v) == block.defs.end()) {
                    newLiveIn.insert(v);
                }
            }

            if (newLiveIn != block.liveIn || newLiveOut != block.liveOut) {
                block.liveIn = std::move(newLiveIn);
                block.liveOut = std::move(newLiveOut);
                changed = true;
            }
        }
    }
}

void BorrowChecker::checkBorrowSafety(const std::vector<CFGBlock>& blocks,
                                      const std::unordered_map<std::string, LocalVarInfo>& locals,
                                      const std::vector<BorrowRecord>& allBorrows) {
    // Determine downstream usage of each refVar
    std::unordered_map<std::string, bool> refVarHasDownstreamUse;
    for (const auto& block : blocks) {
        for (const auto& pt : block.points) {
            for (const auto& u : pt.usedVars) {
                refVarHasDownstreamUse[u] = true;
            }
        }
    }

    // Process blocks in topological order
    for (const auto& block : blocks) {
        std::unordered_set<std::string> currentLive = block.liveOut;

        // Step backward through points to compute per-point liveness
        std::vector<std::unordered_set<std::string>> liveAfterPoint(block.points.size());
        for (int i = static_cast<int>(block.points.size()) - 1; i >= 0; --i) {
            liveAfterPoint[i] = currentLive;
            const auto& pt = block.points[i];
            if (!pt.targetVar.empty()) {
                currentLive.erase(pt.targetVar);
            }
            for (const auto& u : pt.usedVars) {
                currentLive.insert(u);
            }
        }

        // Now step forward through points checking borrow safety
        for (size_t pIdx = 0; pIdx < block.points.size(); ++pIdx) {
            const auto& pt = block.points[pIdx];

            if (pt.inUnsafe || pt.kind == PointKind::UnsafeEnter || pt.kind == PointKind::UnsafeExit) {
                continue;
            }

            // Check return of reference to local variable
            if (pt.isLocalRefReturn) {
                m_emitter.emit(Diagnostic::makeError(pt.span, "cannot return reference to local variable '" + pt.targetVar + "'", "E0597"));
            }

            // Check new borrows created at this point
            for (const auto& borrow : pt.borrows) {
                auto itLoc = locals.find(borrow.borrowedVar);
                if (itLoc != locals.end() && itLoc->second.isMoved) {
                    m_emitter.emit(Diagnostic::makeError(borrow.span, "borrow of moved value '" + borrow.borrowedVar + "'", "E0382"));
                }

                // Check conflict with other active borrows of this variable
                for (const auto& existing : allBorrows) {
                    if (existing.id >= borrow.id || existing.borrowedVar != borrow.borrowedVar) {
                        continue;
                    }

                    bool existingIsLive = false;
                    if (!existing.refVar.empty()) {
                        existingIsLive = liveAfterPoint[pIdx].count(existing.refVar) > 0;
                    }

                    if (!existingIsLive) {
                        continue;
                    }

                    if (borrow.isMutable) {
                        if (existing.isMutable) {
                            Diagnostic diag = Diagnostic::makeError(borrow.span,
                                "cannot borrow '" + borrow.borrowedVar + "' as mutable more than once at a time", "E0502");
                            diag.addRelatedSpan(existing.span, "first mutable borrow occurs here");
                            m_emitter.emit(diag);
                        } else {
                            Diagnostic diag = Diagnostic::makeError(borrow.span,
                                "cannot borrow '" + borrow.borrowedVar + "' as mutable because it is also borrowed as immutable", "E0502");
                            diag.addRelatedSpan(existing.span, "immutable borrow occurs here");
                            m_emitter.emit(diag);
                        }
                    } else if (existing.isMutable) {
                        Diagnostic diag = Diagnostic::makeError(borrow.span,
                            "cannot borrow '" + borrow.borrowedVar + "' as immutable because it is also borrowed as mutable", "E0502");
                        diag.addRelatedSpan(existing.span, "mutable borrow occurs here");
                        m_emitter.emit(diag);
                    }
                }
            }

            // Check mutation / assignment to a borrowed variable
            if (pt.kind == PointKind::Assign && !pt.targetVar.empty()) {
                for (const auto& existing : allBorrows) {
                    if (existing.borrowedVar != pt.targetVar) {
                        continue;
                    }

                    bool existingIsLive = false;
                    if (!existing.refVar.empty()) {
                        if (refVarHasDownstreamUse[existing.refVar]) {
                            existingIsLive = liveAfterPoint[pIdx].count(existing.refVar) > 0;
                        } else {
                            existingIsLive = true;
                        }
                    }

                    if (existingIsLive) {
                        Diagnostic diag = Diagnostic::makeError(pt.span,
                            "cannot assign to '" + pt.targetVar + "' because it is borrowed", "E0506");
                        diag.addRelatedSpan(existing.span, "borrow of '" + pt.targetVar + "' occurs here");
                        m_emitter.emit(diag);
                        break;
                    }
                }
            }
        }
    }
}

} // namespace sph
