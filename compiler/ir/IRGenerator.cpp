#include "IRGenerator.hpp"
#include "compiler/source/SourceManager.hpp"

namespace sph {

namespace {

struct LocGuard {
    IRGenerator& gen;
    SourceLocation prev;
    LocGuard(IRGenerator& g, SourceLocation loc) : gen(g), prev(g.getCurrentLoc()) {
        if (loc.isValid()) gen.setCurrentLoc(loc);
    }
    ~LocGuard() { gen.setCurrentLoc(prev); }
};

} // namespace

IRGenerator::~IRGenerator() {
    for (auto& [name, type] : m_types) {
        if (!type) continue;
        if (type->isClass()) {
            std::static_pointer_cast<ClassType>(type)->clearMethods();
        } else if (type->isInterface()) {
            std::static_pointer_cast<InterfaceType>(type)->clearMethods();
        }
    }
}

void IRGenerator::emitInst(std::shared_ptr<IRInstruction> inst) {
    if (inst && m_currentBlock) {
        if (!inst->getLocation().isValid()) {
            inst->setLocation(m_currentLoc);
        }
        m_currentBlock->addInstruction(std::move(inst));
    }
}

std::string IRGenerator::nextTemp() {
    return "%t" + std::to_string(m_tempCounter++);
}

std::shared_ptr<IRValue> IRGenerator::makeStringSlice(std::shared_ptr<IRValue> ptrVal, std::shared_ptr<IRValue> lenVal) {
    auto sliceSlot = std::make_shared<AllocaInst>(Type::getString(), nextTemp());
    emitInst(sliceSlot);
    auto ptrField = std::make_shared<GetFieldPtrInst>(sliceSlot, 0, 0, PointerType::get(Type::getU8()), nextTemp());
    emitInst(ptrField);
    emitInst(std::make_shared<StoreInst>(ptrVal, ptrField));
    if (lenVal && !lenVal->getType()->isI64()) {
        auto castLen = std::make_shared<CastInst>(lenVal, Type::getI64(), nextTemp());
        emitInst(castLen);
        lenVal = castLen;
    }
    auto lenField = std::make_shared<GetFieldPtrInst>(sliceSlot, 1, 8, Type::getI64(), nextTemp());
    emitInst(lenField);
    emitInst(std::make_shared<StoreInst>(lenVal ? lenVal : ConstantInt::get(0, Type::getI64()), lenField));
    return sliceSlot;
}

std::shared_ptr<IRValue> IRGenerator::makeStringSliceFromLiteral(const std::string& text) {
    auto ptrConst = ConstantString::get(text);
    auto lenConst = ConstantInt::get(static_cast<int64_t>(text.size()), Type::getI64());
    return makeStringSlice(ptrConst, lenConst);
}

std::shared_ptr<IRValue> IRGenerator::extractStringPtr(std::shared_ptr<IRValue> strVal) {
    if (!strVal) return ConstantString::get("");
    if (strVal->getType() && strVal->getType()->isPointer()) return strVal;
    auto ptrField = std::make_shared<GetFieldPtrInst>(strVal, 0, 0, PointerType::get(Type::getU8()), nextTemp());
    emitInst(ptrField);
    auto loaded = std::make_shared<LoadInst>(PointerType::get(Type::getU8()), ptrField, nextTemp());
    emitInst(loaded);
    return loaded;
}

std::shared_ptr<IRValue> IRGenerator::extractStringLen(std::shared_ptr<IRValue> strVal) {
    if (!strVal) return ConstantInt::get(0, Type::getI64());
    if (const auto* cs = dynamic_cast<const ConstantString*>(strVal.get())) {
        return ConstantInt::get(static_cast<int64_t>(cs->getValue().size()), Type::getI64());
    }
    if (strVal->getType() && strVal->getType()->isPointer()) {
        auto callLen = std::make_shared<CallInst>("sph_string_len", std::vector<std::shared_ptr<IRValue>>{strVal}, Type::getI64(), nextTemp());
        emitInst(callLen);
        return callLen;
    }
    auto lenField = std::make_shared<GetFieldPtrInst>(strVal, 1, 8, Type::getI64(), nextTemp());
    emitInst(lenField);
    auto loaded = std::make_shared<LoadInst>(Type::getI64(), lenField, nextTemp());
    emitInst(loaded);
    return loaded;
}

void IRGenerator::emitDropForValue(std::shared_ptr<IRValue> valOrSlot, const std::shared_ptr<Type>& type, bool isSlotPtr) {
    if (!valOrSlot || !type || !type->needsDrop() || !m_currentBlock || m_currentBlock->hasTerminator()) {
        return;
    }
    if (type->isRc()) {
        auto handle = valOrSlot;
        if (isSlotPtr) {
            auto ld = std::make_shared<LoadInst>(handle, nextTemp());
            emitInst(ld);
            handle = ld;
        }
        emitInst(std::make_shared<RcReleaseInst>(handle));
        return;
    }
    if (type->isArc()) {
        auto handle = valOrSlot;
        if (isSlotPtr) {
            auto ld = std::make_shared<LoadInst>(handle, nextTemp());
            emitInst(ld);
            handle = ld;
        }
        emitInst(std::make_shared<ArcReleaseInst>(handle));
        return;
    }
    if (type->isVector()) {
        auto vecType = std::static_pointer_cast<VectorType>(type);
        auto elemType = vecType ? vecType->getElementType() : nullptr;
        auto handle = valOrSlot;
        if (isSlotPtr) {
            auto ld = std::make_shared<LoadInst>(handle, nextTemp());
            emitInst(ld);
            handle = ld;
        }
        if (elemType && elemType->needsDrop() && m_currentFunction && m_currentBlock) {
            auto lenCall = std::make_shared<CallInst>("sph_vec_len", std::vector<std::shared_ptr<IRValue>>{handle}, Type::getI64(), nextTemp());
            emitInst(lenCall);
            auto idxSlot = std::make_shared<AllocaInst>(Type::getI64(), nextTemp());
            emitInst(idxSlot);
            emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getI64()), idxSlot));

            auto* condBb = m_currentFunction->createBlock("vec.drop.cond");
            auto* bodyBb = m_currentFunction->createBlock("vec.drop.body");
            auto* exitBb = m_currentFunction->createBlock("vec.drop.exit");
            emitInst(std::make_shared<BranchInst>(condBb));

            m_currentBlock = condBb;
            auto curIdx = std::make_shared<LoadInst>(Type::getI64(), idxSlot, nextTemp());
            emitInst(curIdx);
            auto hasMore = std::make_shared<BinaryInst>(IROpcode::Less, curIdx, lenCall, Type::getBool(), nextTemp());
            emitInst(hasMore);
            emitInst(std::make_shared<CondBranchInst>(hasMore, bodyBb, exitBb));

            m_currentBlock = bodyBb;
            auto rawElem = std::make_shared<CallInst>("sph_vec_get", std::vector<std::shared_ptr<IRValue>>{handle, curIdx}, PointerType::get(Type::getU8()), nextTemp());
            emitInst(rawElem);
            auto elemPtr = std::make_shared<CastInst>(rawElem, PointerType::get(elemType), nextTemp());
            emitInst(elemPtr);
            emitDropForValue(elemPtr, elemType, true);
            auto nextIdx = std::make_shared<BinaryInst>(IROpcode::Add, curIdx, ConstantInt::get(1, Type::getI64()), Type::getI64(), nextTemp());
            emitInst(nextIdx);
            emitInst(std::make_shared<StoreInst>(nextIdx, idxSlot));
            if (!m_currentBlock->hasTerminator()) {
                emitInst(std::make_shared<BranchInst>(condBb));
            }

            m_currentBlock = exitBb;
        }
        emitInst(std::make_shared<CallInst>("sph_vec_destroy", std::vector<std::shared_ptr<IRValue>>{handle}, Type::getVoid(), nextTemp()));
        return;
    }
    if (type->isBox()) {
        auto boxType = std::static_pointer_cast<BoxType>(type);
        auto innerPtr = valOrSlot;
        if (isSlotPtr) {
            auto ld = std::make_shared<LoadInst>(innerPtr, nextTemp());
            emitInst(ld);
            innerPtr = ld;
        }
        if (boxType->getInnerType() && boxType->getInnerType()->needsDrop()) {
            emitDropForValue(innerPtr, boxType->getInnerType(), true);
        }
        emitInst(std::make_shared<CallInst>("sph_free", std::vector<std::shared_ptr<IRValue>>{innerPtr}, Type::getVoid(), nextTemp()));
        return;
    }
    if (type->isStringBuf()) {
        emitInst(std::make_shared<CallInst>("sph_string_buf_drop", std::vector<std::shared_ptr<IRValue>>{valOrSlot}, Type::getVoid(), nextTemp()));
        return;
    }
    if (type->isClass()) {
        auto ct = std::static_pointer_cast<ClassType>(type);
        if (auto it = m_types.find(ct->getName()); it != m_types.end() && it->second && it->second->isClass()) {
            ct = std::static_pointer_cast<ClassType>(it->second);
        }
        if (ct->findMethod("drop")) {
            emitInst(std::make_shared<CallInst>(ct->getName() + "_drop", std::vector<std::shared_ptr<IRValue>>{valOrSlot}, Type::getVoid(), nextTemp()));
        } else if (ct->findMethod("__destruct")) {
            emitInst(std::make_shared<CallInst>(ct->getName() + "___destruct", std::vector<std::shared_ptr<IRValue>>{valOrSlot}, Type::getVoid(), nextTemp()));
        }
        const auto& members = ct->getMembers();
        for (size_t i = members.size(); i > 0; --i) {
            const auto& m = members[i - 1];
            if (m.type && m.type->needsDrop()) {
                auto fieldPtr = std::make_shared<GetFieldPtrInst>(valOrSlot, static_cast<int>(i - 1), m.offset, m.type, nextTemp());
                emitInst(fieldPtr);
                emitDropForValue(fieldPtr, m.type, true);
            }
        }
        return;
    }
    if (type->isStruct()) {
        auto st = std::static_pointer_cast<StructType>(type);
        const auto& members = st->getMembers();
        for (size_t i = members.size(); i > 0; --i) {
            const auto& m = members[i - 1];
            if (m.type && m.type->needsDrop()) {
                auto fieldPtr = std::make_shared<GetFieldPtrInst>(valOrSlot, static_cast<int>(i - 1), m.offset, m.type, nextTemp());
                emitInst(fieldPtr);
                emitDropForValue(fieldPtr, m.type, true);
            }
        }
        return;
    }
    if (type->isArray()) {
        auto at = std::static_pointer_cast<ArrayType>(type);
        auto elemType = at->getElementType();
        if (elemType && elemType->needsDrop()) {
            size_t elemSize = elemType->getSize();
            for (size_t i = at->getElementCount(); i > 0; --i) {
                auto idxVal = ConstantInt::get(static_cast<int64_t>(i - 1), Type::getI32());
                auto elemPtr = std::make_shared<GetElementPtrInst>(valOrSlot, idxVal, elemSize, elemType, nextTemp());
                emitInst(elemPtr);
                emitDropForValue(elemPtr, elemType, true);
            }
        }
        return;
    }
    if (type->isOption()) {
        auto ot = std::static_pointer_cast<OptionType>(type);
        auto valType = ot->getValueType();
        if (valType && valType->needsDrop()) {
            auto tagPtr = std::make_shared<GetFieldPtrInst>(valOrSlot, 0, 0, Type::getU8(), nextTemp());
            emitInst(tagPtr);
            auto tagVal = std::make_shared<LoadInst>(Type::getU8(), tagPtr, nextTemp());
            emitInst(tagVal);
            auto isSome = std::make_shared<BinaryInst>(IROpcode::Equal, tagVal, ConstantInt::get(1, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(isSome);
            auto* dropBb = m_currentFunction->createBlock("drop.opt.some");
            auto* doneBb = m_currentFunction->createBlock("drop.opt.done");
            emitInst(std::make_shared<CondBranchInst>(isSome, dropBb, doneBb));
            m_currentBlock = dropBb;
            auto payPtr = std::make_shared<GetFieldPtrInst>(valOrSlot, 1, ot->getPayloadOffset(), valType, nextTemp());
            emitInst(payPtr);
            emitDropForValue(payPtr, valType, true);
            if (!m_currentBlock->hasTerminator()) {
                emitInst(std::make_shared<BranchInst>(doneBb));
            }
            m_currentBlock = doneBb;
        }
        return;
    }
    if (type->isResult()) {
        auto rt = std::static_pointer_cast<ResultType>(type);
        auto okType = rt->getOkType();
        auto errType = rt->getErrType();
        bool dropOk = okType && okType->needsDrop();
        bool dropErr = errType && errType->needsDrop();
        if (dropOk || dropErr) {
            auto tagPtr = std::make_shared<GetFieldPtrInst>(valOrSlot, 0, 0, Type::getU8(), nextTemp());
            emitInst(tagPtr);
            auto tagVal = std::make_shared<LoadInst>(Type::getU8(), tagPtr, nextTemp());
            emitInst(tagVal);
            auto isOk = std::make_shared<BinaryInst>(IROpcode::Equal, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(isOk);
            auto* okBb = m_currentFunction->createBlock("drop.res.ok");
            auto* errBb = m_currentFunction->createBlock("drop.res.err");
            auto* doneBb = m_currentFunction->createBlock("drop.res.done");
            emitInst(std::make_shared<CondBranchInst>(isOk, dropOk ? okBb : doneBb, dropErr ? errBb : doneBb));
            if (dropOk) {
                m_currentBlock = okBb;
                auto payPtr = std::make_shared<GetFieldPtrInst>(valOrSlot, 1, rt->getPayloadOffset(), okType, nextTemp());
                emitInst(payPtr);
                emitDropForValue(payPtr, okType, true);
                if (!m_currentBlock->hasTerminator()) emitInst(std::make_shared<BranchInst>(doneBb));
            } else {
                m_currentBlock = okBb;
                emitInst(std::make_shared<BranchInst>(doneBb));
            }
            if (dropErr) {
                m_currentBlock = errBb;
                auto payPtr = std::make_shared<GetFieldPtrInst>(valOrSlot, 1, rt->getPayloadOffset(), errType, nextTemp());
                emitInst(payPtr);
                emitDropForValue(payPtr, errType, true);
                if (!m_currentBlock->hasTerminator()) emitInst(std::make_shared<BranchInst>(doneBb));
            } else {
                m_currentBlock = errBb;
                emitInst(std::make_shared<BranchInst>(doneBb));
            }
            m_currentBlock = doneBb;
        }
        return;
    }
}

void IRGenerator::registerCleanupVar(const std::string& name, std::shared_ptr<IRValue> slot, const std::shared_ptr<Type>& type) {
    if (m_cleanupScopes.empty() || !slot || !type || !type->needsDrop()) return;
    CleanupEntry entry;
    entry.kind = CleanupEntry::Kind::Var;
    entry.varName = name;
    entry.slot = std::move(slot);
    entry.type = type;
    if (type->isMoveOnly()) {
        auto flagSlot = std::make_shared<AllocaInst>(Type::getBool(), "%drop_" + name);
        emitInst(flagSlot);
        emitInst(std::make_shared<StoreInst>(ConstantBool::get(true), flagSlot));
        entry.dropFlag = flagSlot;
    }
    m_cleanupScopes.back().push_back(std::move(entry));
}

void IRGenerator::markVarMoved(const std::string& name) {
    if (name.empty() || !m_currentBlock || m_currentBlock->hasTerminator()) return;
    for (auto sIt = m_cleanupScopes.rbegin(); sIt != m_cleanupScopes.rend(); ++sIt) {
        for (auto eIt = sIt->rbegin(); eIt != sIt->rend(); ++eIt) {
            if (eIt->kind == CleanupEntry::Kind::Var && eIt->varName == name) {
                if (eIt->dropFlag) {
                    emitInst(std::make_shared<StoreInst>(ConstantBool::get(false), eIt->dropFlag));
                }
                return;
            }
        }
    }
}

void IRGenerator::resetVarLive(const std::string& name, bool live) {
    if (name.empty() || !m_currentBlock || m_currentBlock->hasTerminator()) return;
    for (auto sIt = m_cleanupScopes.rbegin(); sIt != m_cleanupScopes.rend(); ++sIt) {
        for (auto eIt = sIt->rbegin(); eIt != sIt->rend(); ++eIt) {
            if (eIt->kind == CleanupEntry::Kind::Var && eIt->varName == name) {
                if (eIt->dropFlag) {
                    emitInst(std::make_shared<StoreInst>(ConstantBool::get(live), eIt->dropFlag));
                }
                return;
            }
        }
    }
}

void IRGenerator::emitDropVarIfLive(const std::string& name) {
    if (name.empty() || !m_currentBlock || m_currentBlock->hasTerminator()) return;
    for (auto sIt = m_cleanupScopes.rbegin(); sIt != m_cleanupScopes.rend(); ++sIt) {
        for (auto eIt = sIt->rbegin(); eIt != sIt->rend(); ++eIt) {
            if (eIt->kind == CleanupEntry::Kind::Var && eIt->varName == name) {
                if (eIt->dropFlag) {
                    auto liveVal = std::make_shared<LoadInst>(Type::getBool(), eIt->dropFlag, nextTemp());
                    emitInst(liveVal);
                    auto* doDropBb = m_currentFunction->createBlock("drop.live");
                    auto* skipDropBb = m_currentFunction->createBlock("drop.skip");
                    emitInst(std::make_shared<CondBranchInst>(liveVal, doDropBb, skipDropBb));
                    m_currentBlock = doDropBb;
                    emitDropForValue(eIt->slot, eIt->type, true);
                    if (!m_currentBlock->hasTerminator()) {
                        emitInst(std::make_shared<BranchInst>(skipDropBb));
                    }
                    m_currentBlock = skipDropBb;
                } else {
                    emitDropForValue(eIt->slot, eIt->type, true);
                }
                return;
            }
        }
    }
}

void IRGenerator::trackTempDrop(std::shared_ptr<IRValue> val, const std::shared_ptr<Type>& type) {
    if (!val || !type || !type->needsDrop()) return;
    for (const auto& t : m_pendingTempDrops) {
        if (t.val.get() == val.get()) return;
    }
    bool slotPtr = isValueAggregate(type) || type->isClass();
    m_pendingTempDrops.push_back(PendingTempDrop{std::move(val), type, slotPtr});
}

void IRGenerator::consumeTempDrop(const std::shared_ptr<IRValue>& val) {
    if (!val) return;
    for (size_t i = m_pendingTempDrops.size(); i > 0; --i) {
        if (m_pendingTempDrops[i - 1].val.get() == val.get()) {
            m_pendingTempDrops.erase(m_pendingTempDrops.begin() + static_cast<ptrdiff_t>(i - 1));
            return;
        }
    }
}

void IRGenerator::flushTempDrops() {
    if (m_pendingTempDrops.empty()) return;
    auto temps = std::move(m_pendingTempDrops);
    m_pendingTempDrops.clear();
    if (!m_currentBlock || m_currentBlock->hasTerminator()) return;
    for (auto it = temps.rbegin(); it != temps.rend(); ++it) {
        if (m_currentBlock && !m_currentBlock->hasTerminator()) {
            emitDropForValue(it->val, it->type, it->isSlotPtr);
        }
    }
}

void IRGenerator::emitCleanupsDownTo(size_t targetDepth) {
    if (!m_currentBlock || m_currentBlock->hasTerminator()) return;
    for (size_t depth = m_cleanupScopes.size(); depth > targetDepth; --depth) {
        auto entries = m_cleanupScopes[depth - 1];
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (!m_currentBlock || m_currentBlock->hasTerminator()) break;
            if (it->kind == CleanupEntry::Kind::Defer) {
                if (it->deferStmt) it->deferStmt->accept(*this);
            } else {
                if (it->dropFlag) {
                    auto liveVal = std::make_shared<LoadInst>(Type::getBool(), it->dropFlag, nextTemp());
                    emitInst(liveVal);
                    auto* doDropBb = m_currentFunction->createBlock("drop.live");
                    auto* skipDropBb = m_currentFunction->createBlock("drop.skip");
                    emitInst(std::make_shared<CondBranchInst>(liveVal, doDropBb, skipDropBb));
                    m_currentBlock = doDropBb;
                    emitDropForValue(it->slot, it->type, true);
                    if (!m_currentBlock->hasTerminator()) {
                        emitInst(std::make_shared<BranchInst>(skipDropBb));
                    }
                    m_currentBlock = skipDropBb;
                } else {
                    emitDropForValue(it->slot, it->type, true);
                }
            }
        }
    }
}

void IRGenerator::pushScope() {
    m_variableScopes.emplace_back();
    m_cleanupScopes.emplace_back();
}

void IRGenerator::executeDeferredInCurrentScope() {
    if (!m_cleanupScopes.empty()) {
        auto entries = std::move(m_cleanupScopes.back());
        m_cleanupScopes.back().clear();
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (!m_currentBlock || m_currentBlock->hasTerminator()) break;
            if (it->kind == CleanupEntry::Kind::Defer) {
                if (it->deferStmt) it->deferStmt->accept(*this);
            } else {
                if (it->dropFlag) {
                    auto liveVal = std::make_shared<LoadInst>(Type::getBool(), it->dropFlag, nextTemp());
                    emitInst(liveVal);
                    auto* doDropBb = m_currentFunction->createBlock("drop.live");
                    auto* skipDropBb = m_currentFunction->createBlock("drop.skip");
                    emitInst(std::make_shared<CondBranchInst>(liveVal, doDropBb, skipDropBb));
                    m_currentBlock = doDropBb;
                    emitDropForValue(it->slot, it->type, true);
                    if (!m_currentBlock->hasTerminator()) {
                        emitInst(std::make_shared<BranchInst>(skipDropBb));
                    }
                    m_currentBlock = skipDropBb;
                } else {
                    emitDropForValue(it->slot, it->type, true);
                }
            }
        }
    }
}

void IRGenerator::executeDeferredAcrossAllScopes() {
    emitCleanupsDownTo(0);
}

void IRGenerator::popScope() {
    if (!m_variableScopes.empty()) {
        if (m_currentBlock && !m_currentBlock->hasTerminator()) {
            executeDeferredInCurrentScope();
        }
        m_variableScopes.pop_back();
        if (!m_cleanupScopes.empty()) {
            m_cleanupScopes.pop_back();
        }
    }
}

void IRGenerator::setVariable(const std::string& name, std::shared_ptr<IRValue> slot) {
    if (!m_variableScopes.empty()) {
        m_variableScopes.back()[name] = std::move(slot);
    }
}

std::shared_ptr<IRValue> IRGenerator::getVariable(const std::string& name) const {
    for (auto it = m_variableScopes.rbegin(); it != m_variableScopes.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            return found->second;
        }
    }
    return nullptr;
}

std::shared_ptr<Type> IRGenerator::resolveType(const std::string& rawName) const {
    std::string name = rawName;
    if (name == "Atomic<i32>") name = "AtomicI32";
    else if (name == "Atomic<i64>") name = "AtomicI64";
    else if (name == "Atomic<bool>") name = "AtomicBool";

    if (name == "Promise") {
        return PromiseType::get(Type::getI64());
    }
    if (name.rfind("Promise<", 0) == 0 && name.back() == '>') {
        std::string innerName = name.substr(8, name.size() - 9);
        auto innerType = resolveType(innerName);
        if (!innerType) innerType = Type::getI64();
        return PromiseType::get(innerType);
    }

    if (auto t = Type::fromString(name)) {
        return t;
    }

    // Check if array type: e.g. [i32; 4]
    if (name.size() >= 5 && name.front() == '[' && name.back() == ']') {
        std::string inner = name.substr(1, name.size() - 2);
        auto semiPos = inner.find(';');
        if (semiPos != std::string::npos) {
            std::string elemStr = inner.substr(0, semiPos);
            std::string countStr = inner.substr(semiPos + 1);

            while (!elemStr.empty() && (elemStr.front() == ' ' || elemStr.front() == '\t')) elemStr.erase(0, 1);
            while (!elemStr.empty() && (elemStr.back() == ' ' || elemStr.back() == '\t')) elemStr.pop_back();
            while (!countStr.empty() && (countStr.front() == ' ' || countStr.front() == '\t')) countStr.erase(0, 1);
            while (!countStr.empty() && (countStr.back() == ' ' || countStr.back() == '\t')) countStr.pop_back();

            auto elemType = resolveType(elemStr);
            if (elemType) {
                try {
                    size_t count = std::stoull(countStr);
                    return ArrayType::get(elemType, count);
                } catch (...) {
                    return Type::getVoid();
                }
            }
        }
    }

    // Check if pointer type: e.g. *i32, *Point, *void, ptr<Point>, Pointer<void>
    if (name.size() >= 2 && name.front() == '*') {
        std::string inner = name.substr(1);
        while (!inner.empty() && (inner.front() == ' ' || inner.front() == '\t')) inner.erase(0, 1);
        while (!inner.empty() && (inner.back() == ' ' || inner.back() == '\t')) inner.pop_back();
        auto elemType = resolveType(inner);
        if (elemType) {
            return PointerType::get(elemType);
        }
        return Type::getVoid();
    }

    if ((name.size() >= 5 && name.substr(0, 4) == "ptr<" && name.back() == '>') ||
        (name.size() >= 9 && name.substr(0, 8) == "Pointer<" && name.back() == '>')) {
        size_t prefixLen = (name.front() == 'p') ? 4 : 8;
        std::string inner = name.substr(prefixLen, name.size() - prefixLen - 1);
        while (!inner.empty() && (inner.front() == ' ' || inner.front() == '\t')) inner.erase(0, 1);
        while (!inner.empty() && (inner.back() == ' ' || inner.back() == '\t')) inner.pop_back();
        auto elemType = resolveType(inner);
        if (elemType) {
            return PointerType::get(elemType);
        }
        return Type::getVoid();
    }

    // Check if slice type: e.g. &[i32]
    if (name.size() >= 4 && name.substr(0, 2) == "&[" && name.back() == ']') {
        std::string inner = name.substr(2, name.size() - 3);
        while (!inner.empty() && (inner.front() == ' ' || inner.front() == '\t')) inner.erase(0, 1);
        while (!inner.empty() && (inner.back() == ' ' || inner.back() == '\t')) inner.pop_back();
        auto elemType = resolveType(inner);
        if (elemType) {
            return SliceType::get(elemType);
        }
        return Type::getVoid();
    }

    // Check if Rc type: e.g. Rc<Point>
    if (name.size() >= 4 && name.substr(0, 3) == "Rc<" && name.back() == '>') {
        std::string inner = name.substr(3, name.size() - 4);
        while (!inner.empty() && (inner.front() == ' ' || inner.front() == '\t')) inner.erase(0, 1);
        while (!inner.empty() && (inner.back() == ' ' || inner.back() == '\t')) inner.pop_back();
        auto innerType = resolveType(inner);
        if (innerType) {
            return RcType::get(innerType);
        }
        return Type::getVoid();
    }

    // Check if Arc type: e.g. Arc<Point>
    if (name.size() >= 5 && name.substr(0, 4) == "Arc<" && name.back() == '>') {
        std::string inner = name.substr(4, name.size() - 5);
        while (!inner.empty() && (inner.front() == ' ' || inner.front() == '\t')) inner.erase(0, 1);
        while (!inner.empty() && (inner.back() == ' ' || inner.back() == '\t')) inner.pop_back();
        auto innerType = resolveType(inner);
        if (innerType) {
            return ArcType::get(innerType);
        }
        return Type::getVoid();
    }

    // Check if Box type: e.g. Box<Point>
    if (name.size() >= 5 && name.substr(0, 4) == "Box<" && name.back() == '>') {
        std::string inner = name.substr(4, name.size() - 5);
        while (!inner.empty() && (inner.front() == ' ' || inner.front() == '\t')) inner.erase(0, 1);
        while (!inner.empty() && (inner.back() == ' ' || inner.back() == '\t')) inner.pop_back();
        auto innerType = resolveType(inner);
        if (innerType) {
            return BoxType::get(innerType);
        }
        return Type::getVoid();
    }

    // Check if Vec type: e.g. Vec<Point>
    if (name.size() >= 5 && name.substr(0, 4) == "Vec<" && name.back() == '>') {
        std::string inner = name.substr(4, name.size() - 5);
        while (!inner.empty() && (inner.front() == ' ' || inner.front() == '\t')) inner.erase(0, 1);
        while (!inner.empty() && (inner.back() == ' ' || inner.back() == '\t')) inner.pop_back();
        auto innerType = resolveType(inner);
        if (innerType) {
            return VectorType::get(innerType);
        }
        return Type::getVoid();
    }

    // Check if Option type: e.g. Option<i32>
    if (name.size() >= 8 && name.substr(0, 7) == "Option<" && name.back() == '>') {
        std::string inner = name.substr(7, name.size() - 8);
        while (!inner.empty() && (inner.front() == ' ' || inner.front() == '\t')) inner.erase(0, 1);
        while (!inner.empty() && (inner.back() == ' ' || inner.back() == '\t')) inner.pop_back();
        auto innerType = resolveType(inner);
        if (innerType) {
            return OptionType::get(innerType);
        }
        return Type::getVoid();
    }

    // Check if Result type: e.g. Result<i32, string>
    if (name.size() >= 8 && name.substr(0, 7) == "Result<" && name.back() == '>') {
        std::string inner = name.substr(7, name.size() - 8);
        int depth = 0;
        size_t commaPos = std::string::npos;
        for (size_t i = 0; i < inner.size(); ++i) {
            if (inner[i] == '<' || inner[i] == '[') depth++;
            else if (inner[i] == '>' || inner[i] == ']') depth--;
            else if (inner[i] == ',' && depth == 0) {
                commaPos = i;
                break;
            }
        }
        if (commaPos != std::string::npos) {
            std::string okStr = inner.substr(0, commaPos);
            std::string errStr = inner.substr(commaPos + 1);
            while (!okStr.empty() && (okStr.front() == ' ' || okStr.front() == '\t')) okStr.erase(0, 1);
            while (!okStr.empty() && (okStr.back() == ' ' || okStr.back() == '\t')) okStr.pop_back();
            while (!errStr.empty() && (errStr.front() == ' ' || errStr.front() == '\t')) errStr.erase(0, 1);
            while (!errStr.empty() && (errStr.back() == ' ' || errStr.back() == '\t')) errStr.pop_back();

            auto okType = resolveType(okStr);
            auto errType = resolveType(errStr);
            if (okType && errType) {
                return ResultType::get(okType, errType);
            }
        }
        return Type::getVoid();
    }

    // Check if function pointer or closure type: e.g. fn(i32, i32): i32 or Fn(i32): i32
    if (name.rfind("fn(", 0) == 0 || name.rfind("Fn(", 0) == 0) {
        bool isClosureTy = (name[0] == 'F');
        int depth = 0;
        size_t closeParen = std::string::npos;
        for (size_t i = 2; i < name.size(); ++i) {
            if (name[i] == '(' || name[i] == '<' || name[i] == '[') depth++;
            else if (name[i] == ')' || name[i] == '>' || name[i] == ']') {
                depth--;
                if (depth == 0 && name[i] == ')') {
                    closeParen = i;
                    break;
                }
            }
        }
        if (closeParen != std::string::npos) {
            std::string paramsStr = name.substr(3, closeParen - 3);
            std::vector<std::shared_ptr<Type>> paramTypes;
            if (!paramsStr.empty()) {
                int pDepth = 0;
                size_t last = 0;
                for (size_t i = 0; i < paramsStr.size(); ++i) {
                    if (paramsStr[i] == '<' || paramsStr[i] == '[' || paramsStr[i] == '(') pDepth++;
                    else if (paramsStr[i] == '>' || paramsStr[i] == ']' || paramsStr[i] == ')') pDepth--;
                    else if (paramsStr[i] == ',' && pDepth == 0) {
                        std::string p = paramsStr.substr(last, i - last);
                        while (!p.empty() && (p.front() == ' ' || p.front() == '\t')) p.erase(0, 1);
                        while (!p.empty() && (p.back() == ' ' || p.back() == '\t')) p.pop_back();
                        paramTypes.push_back(resolveType(p));
                        last = i + 1;
                    }
                }
                std::string lastP = paramsStr.substr(last);
                while (!lastP.empty() && (lastP.front() == ' ' || lastP.front() == '\t')) lastP.erase(0, 1);
                while (!lastP.empty() && (lastP.back() == ' ' || lastP.back() == '\t')) lastP.pop_back();
                if (!lastP.empty()) {
                    paramTypes.push_back(resolveType(lastP));
                }
            }
            std::shared_ptr<Type> retType = Type::getVoid();
            if (closeParen + 1 < name.size()) {
                std::string rest = name.substr(closeParen + 1);
                while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.erase(0, 1);
                if (!rest.empty() && rest[0] == ':') {
                    rest = rest.substr(1);
                    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.erase(0, 1);
                    while (!rest.empty() && (rest.back() == ' ' || rest.back() == '\t')) rest.pop_back();
                    retType = resolveType(rest);
                }
            }
            auto fnT = FunctionType::get(retType, std::move(paramTypes));
            return isClosureTy ? std::shared_ptr<Type>(ClosureType::get(fnT)) : std::shared_ptr<Type>(fnT);
        }
    }

    auto manglePart = [](const std::string& typeName) {
        std::string result;
        for (char c : typeName) {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
                result += c;
            } else if (c == '&') {
                result += "ref_";
            } else if (c == '[' || c == ']' || c == '<' || c == '>' || c == ',' || c == ';' || c == ' ') {
                if (!result.empty() && result.back() != '_') {
                    result += '_';
                }
            }
        }
        while (!result.empty() && result.back() == '_') {
            result.pop_back();
        }
        return result;
    };

    // Check if generic type: e.g. Pair<i32, i32>
    auto anglePos = name.find('<');
    if (anglePos != std::string::npos && name.back() == '>') {
        std::string mangled = name.substr(0, anglePos);
        std::string argsStr = name.substr(anglePos + 1, name.size() - anglePos - 2);
        int depth = 0;
        size_t lastStart = 0;
        for (size_t i = 0; i < argsStr.size(); ++i) {
            if (argsStr[i] == '<' || argsStr[i] == '[' || argsStr[i] == '(') depth++;
            else if (argsStr[i] == '>' || argsStr[i] == ']' || argsStr[i] == ')') depth--;
            else if (argsStr[i] == ',' && depth == 0) {
                std::string arg = argsStr.substr(lastStart, i - lastStart);
                while (!arg.empty() && (arg.front() == ' ' || arg.front() == '\t')) arg.erase(0, 1);
                while (!arg.empty() && (arg.back() == ' ' || arg.back() == '\t')) arg.pop_back();
                if (!arg.empty()) mangled += "_" + manglePart(arg);
                lastStart = i + 1;
            }
        }
        std::string lastArg = argsStr.substr(lastStart);
        while (!lastArg.empty() && (lastArg.front() == ' ' || lastArg.front() == '\t')) lastArg.erase(0, 1);
        while (!lastArg.empty() && (lastArg.back() == ' ' || lastArg.back() == '\t')) lastArg.pop_back();
        if (!lastArg.empty()) mangled += "_" + manglePart(lastArg);

        auto it = m_types.find(mangled);
        if (it != m_types.end()) {
            return it->second;
        }
    }

    auto it = m_types.find(name);
    if (it != m_types.end()) {
        return it->second;
    }
    return Type::getVoid();
}

std::string IRGenerator::getFilenameForLoc(const SourceLocation& loc) const {
    auto it = m_sourceFilenames.find(loc.fileId);
    if (it != m_sourceFilenames.end() && !it->second.empty()) {
        return it->second;
    }
    return "<source>";
}

void IRGenerator::emitNullCheck(const std::shared_ptr<IRValue>& ptrVal, const SourceSpan& span) {
    if (!m_boundsCheck || !ptrVal || !ptrVal->getType() || !ptrVal->getType()->isPointer() || !m_currentFunction || !m_currentBlock) {
        return;
    }
    auto ptrInt = std::make_shared<CastInst>(ptrVal, Type::getI64(), nextTemp());
    emitInst(ptrInt);
    auto isNull = std::make_shared<BinaryInst>(IROpcode::Equal, ptrInt, ConstantInt::get(0, Type::getI64()), Type::getBool(), nextTemp());
    emitInst(isNull);
    auto* trapBb = m_currentFunction->createBlock("null.trap");
    auto* okBb = m_currentFunction->createBlock("null.ok");
    emitInst(std::make_shared<CondBranchInst>(isNull, trapBb, okBb));
    m_currentBlock = trapBb;
    auto fileStr = ConstantString::get(getFilenameForLoc(span.start));
    auto lineVal = ConstantInt::get(static_cast<int64_t>(span.start.line), Type::getI32());
    emitInst(std::make_shared<CallInst>("sph_trap_null", std::vector<std::shared_ptr<IRValue>>{fileStr, lineVal}, Type::getVoid(), nextTemp()));
    emitInst(std::make_shared<BranchInst>(okBb));
    m_currentBlock = okBb;
}

void IRGenerator::emitBoundsCheck(std::shared_ptr<IRValue> idxVal, std::shared_ptr<IRValue> lenVal, const SourceSpan& span) {
    if (!m_boundsCheck || !idxVal || !lenVal || !m_currentFunction || !m_currentBlock) {
        return;
    }
    if (!idxVal->getType()->isI64()) {
        auto c = std::make_shared<CastInst>(idxVal, Type::getI64(), nextTemp());
        emitInst(c);
        idxVal = c;
    }
    if (!lenVal->getType()->isI64()) {
        auto c = std::make_shared<CastInst>(lenVal, Type::getI64(), nextTemp());
        emitInst(c);
        lenVal = c;
    }
    auto zero64 = ConstantInt::get(0, Type::getI64());
    auto lt0 = std::make_shared<BinaryInst>(IROpcode::Less, idxVal, zero64, Type::getBool(), nextTemp());
    emitInst(lt0);
    auto geLen = std::make_shared<BinaryInst>(IROpcode::GreaterEqual, idxVal, lenVal, Type::getBool(), nextTemp());
    emitInst(geLen);
    auto oob = std::make_shared<BinaryInst>(IROpcode::LogicalOr, lt0, geLen, Type::getBool(), nextTemp());
    emitInst(oob);
    auto* trapBb = m_currentFunction->createBlock("oob.trap");
    auto* okBb = m_currentFunction->createBlock("oob.ok");
    emitInst(std::make_shared<CondBranchInst>(oob, trapBb, okBb));
    m_currentBlock = trapBb;
    auto fileStr = ConstantString::get(getFilenameForLoc(span.start));
    auto lineVal = ConstantInt::get(static_cast<int64_t>(span.start.line), Type::getI32());
    emitInst(std::make_shared<CallInst>("sph_trap_bounds", std::vector<std::shared_ptr<IRValue>>{fileStr, lineVal, idxVal, lenVal}, Type::getVoid(), nextTemp()));
    emitInst(std::make_shared<BranchInst>(okBb));
    m_currentBlock = okBb;
}

std::unique_ptr<IRModule> IRGenerator::generate(ProgramAST& program, const std::string& moduleName, const SourceManager* sm) {
    m_module = std::make_unique<IRModule>(moduleName);
    m_thunkCounter = 0;
    m_sourceFilenames.clear();
    if (sm) {
        for (uint32_t i = 1; i <= sm->getFileCount(); ++i) {
            const auto* sf = sm->getFile(i);
            if (sf) {
                m_module->addSourceFile(sf->getId(), sf->getFilename());
                m_sourceFilenames[sf->getId()] = sf->getFilename();
            }
        }
    }
    m_types.clear();
    m_functionParamTypes.clear();
    m_functionParamByRef.clear();
    m_externFunctions.clear();
    m_asyncFunctions.clear();
    m_activeExceptionFrames.clear();
    m_cleanupScopes.clear();
    m_pendingTempDrops.clear();
    m_enumVariants.clear();

    m_types["Promise"] = PromiseType::get(Type::getI64());
    m_types["f32x4"] = Type::getF32x4();
    m_types["i32x4"] = Type::getI32x4();
    m_types["f64x2"] = Type::getF64x2();
    m_types["i64x2"] = Type::getI64x2();

    m_enumVariants["MemoryOrder"]["Relaxed"] = 0;
    m_enumVariants["MemoryOrder"]["Acquire"] = 1;
    m_enumVariants["MemoryOrder"]["Release"] = 2;
    m_enumVariants["MemoryOrder"]["AcqRel"] = 3;
    m_enumVariants["MemoryOrder"]["SeqCst"] = 4;

    {
        std::vector<StructMember> fields = {{"value", Type::getI32(), 0}};
        m_types["AtomicI32"] = ClassType::get("AtomicI32", std::move(fields));
    }
    {
        std::vector<StructMember> fields = {{"value", Type::getI64(), 0}};
        m_types["AtomicI64"] = ClassType::get("AtomicI64", std::move(fields));
    }
    {
        std::vector<StructMember> fields = {{"value", Type::getBool(), 0}};
        m_types["AtomicBool"] = ClassType::get("AtomicBool", std::move(fields));
    }

    for (const auto& en : program.getEnums()) {
        std::vector<EnumVariantInfo> variants;
        int64_t nextVal = 0;
        for (const auto& v : en->getVariants()) {
            int64_t actualVal = v.explicitValue.value_or(nextVal);
            variants.push_back(EnumVariantInfo{v.name, actualVal});
            m_enumVariants[en->getName()][v.name] = actualVal;
            nextVal = actualVal + 1;
        }
        m_types[en->getName()] = EnumType::get(en->getName(), std::move(variants));
    }

    for (const auto& st : program.getStructs()) {
        if (st->isGeneric()) continue;
        if (st->isUnion()) {
            m_types[st->getName()] = UnionType::get(st->getName(), {});
        } else {
            m_types[st->getName()] = StructType::get(st->getName(), {});
        }
    }
    for (const auto& cl : program.getClasses()) {
        if (cl->isGeneric()) continue;
        m_types[cl->getName()] = ClassType::get(cl->getName(), {});
    }

    for (const auto& st : program.getStructs()) {
        if (st->isGeneric()) continue;
        std::vector<StructMember> members;
        for (const auto& f : st->getFields()) {
            auto fType = resolveType(f.type);
            members.push_back(StructMember{f.name, fType, 0});
        }
        if (st->isUnion()) {
            m_types[st->getName()] = UnionType::get(st->getName(), std::move(members));
        } else {
            m_types[st->getName()] = StructType::get(st->getName(), std::move(members), st->isPacked(), st->getAttribute().explicitAlignment);
        }
    }

    for (const auto& iface : program.getInterfaces()) {
        if (iface->isGeneric()) continue;
        std::vector<InterfaceMethodInfo> methods;
        for (const auto& m : iface->getMethods()) {
            auto retType = resolveType(m.returnType);
            std::vector<std::shared_ptr<Type>> paramTypes;
            for (const auto& p : m.params) {
                paramTypes.push_back(resolveType(p.type));
            }
            methods.push_back(InterfaceMethodInfo{m.name, retType, std::move(paramTypes)});
        }
        m_types[iface->getName()] = InterfaceType::get(iface->getName(), std::move(methods));
    }

    for (const auto& cl : program.getClasses()) {
        if (cl->isGeneric()) continue;
        m_types[cl->getName()] = ClassType::get(cl->getName(), {});
    }

    for (int pass = 0; pass < 2; ++pass) {
        for (const auto& cl : program.getClasses()) {
            if (cl->isGeneric()) continue;
            std::vector<StructMember> fields;
            for (const auto& f : cl->getFields()) {
                auto fType = resolveType(f.type);
                fields.push_back(StructMember{f.name, fType, 0});
            }
            auto classType = ClassType::get(cl->getName(), std::move(fields));
            for (const auto& ifaceName : cl->getImplements()) {
                classType->addImplements(ifaceName);
            }
            for (const auto& m : cl->getMethods()) {
                if (m->isGeneric()) continue;
                auto retType = resolveType(m->getReturnType());
                std::vector<std::shared_ptr<Type>> paramTypes;
                for (const auto& p : m->getParams()) {
                    paramTypes.push_back(resolveType(p.type));
                }
                classType->addMethod(m->getName(), retType, paramTypes, false);
            }
            m_types[cl->getName()] = classType;
        }
    }

    // Rebuild struct layouts after classes are populated so struct-containing-class fields have final sizes
    for (const auto& st : program.getStructs()) {
        if (st->isGeneric()) continue;
        std::vector<StructMember> members;
        for (const auto& f : st->getFields()) {
            auto fType = resolveType(f.type);
            members.push_back(StructMember{f.name, fType, 0});
        }
        if (st->isUnion()) {
            m_types[st->getName()] = UnionType::get(st->getName(), std::move(members));
        } else {
            m_types[st->getName()] = StructType::get(st->getName(), std::move(members), st->isPacked(), st->getAttribute().explicitAlignment);
        }
    }

    for (const auto& cl : program.getClasses()) {
        if (cl->isGeneric()) continue;
        for (const auto& ifaceName : cl->getImplements()) {
            auto it = m_types.find(ifaceName);
            if (it != m_types.end() && it->second->isInterface()) {
                auto ifaceType = std::static_pointer_cast<InterfaceType>(it->second);
                IRVTable vt;
                vt.name = cl->getName() + "_" + ifaceName + "_vtable";
                for (const auto& m : ifaceType->getMethods()) {
                    vt.functionNames.push_back(cl->getName() + "_" + m.name);
                }
                m_module->addVTable(std::move(vt));
            }
        }
    }

    for (const auto& fn : program.getFunctions()) {
        if (fn->isGeneric()) continue;
        if (fn->isAsync()) {
            m_asyncFunctions.insert(fn->getName());
        }
        std::vector<std::shared_ptr<Type>> pTypes;
        std::vector<bool> byRefFlags;
        for (const auto& p : fn->getParams()) {
            pTypes.push_back(resolveType(p.type));
            byRefFlags.push_back(p.isByRef);
        }
        m_functionParamTypes[fn->getName()] = std::move(pTypes);
        m_functionParamByRef[fn->getName()] = std::move(byRefFlags);
    }

    program.accept(*this);
    return std::move(m_module);
}

void IRGenerator::visit(ProgramAST& node) {
    for (auto& cl : node.getClasses()) {
        if (cl->isGeneric()) continue;
        cl->accept(*this);
    }
    for (auto& fn : node.getFunctions()) {
        if (fn->isGeneric()) continue;
        fn->accept(*this);
    }
}

void IRGenerator::visit(FunctionDecl& node) {
    if (node.isGeneric()) return;
    m_tempCounter = 0;
    auto returnType = resolveType(node.getReturnType());
    if (!returnType) returnType = Type::getVoid();
    if (node.isAsync()) {
        const auto* pt = dynamic_cast<const PromiseType*>(returnType.get());
        if (pt && pt->getInnerType()) {
            returnType = pt->getInnerType();
        } else {
            returnType = Type::getI64();
        }
    }

    std::vector<std::shared_ptr<IRParameter>> params;
    for (size_t i = 0; i < node.getParams().size(); ++i) {
        const auto& p = node.getParams()[i];
        auto pType = resolveType(p.type);
        if (p.isByRef) {
            pType = PointerType::get(pType);
        }
        params.push_back(std::make_shared<IRParameter>(pType, "%arg_" + p.name, i));
    }

    auto irFn = std::make_unique<IRFunction>(node.getName(), returnType, params);
    irFn->setLocation(node.getSpan().start);
    if (node.isExtern()) {
        m_externFunctions[node.getName()] = returnType;
        m_module->addFunction(std::move(irFn));
        return;
    }
    m_cleanupScopes.clear();
    m_pendingTempDrops.clear();
    m_variableScopes.clear();
    m_currentFunction = irFn.get();
    m_module->addFunction(std::move(irFn));

    m_currentBlock = m_currentFunction->createBlock("entry");

    pushScope();

    // Allocate stack slots for each parameter and copy parameter value into slot
    for (size_t i = 0; i < params.size(); ++i) {
        const auto& param = params[i];
        const std::string& origName = node.getParams()[i].name;

        if (node.getParams()[i].isByRef) {
            m_byRefVars.insert(origName);
            setVariable(origName, param);
        } else if (param->getType()->isRc()) {
            auto allocaInst = std::make_shared<AllocaInst>(param->getType(), "%var_" + origName);
            emitInst(allocaInst);
            emitInst(std::make_shared<RcRetainInst>(param));
            emitInst(std::make_shared<StoreInst>(param, allocaInst));
            setVariable(origName, allocaInst);
            registerCleanupVar(origName, allocaInst, param->getType());
        } else if (param->getType()->isArc()) {
            auto allocaInst = std::make_shared<AllocaInst>(param->getType(), "%var_" + origName);
            emitInst(allocaInst);
            emitInst(std::make_shared<ArcRetainInst>(param));
            emitInst(std::make_shared<StoreInst>(param, allocaInst));
            setVariable(origName, allocaInst);
            registerCleanupVar(origName, allocaInst, param->getType());
        } else if (param->getType()->isBox() || param->getType()->isVector()) {
            auto allocaInst = std::make_shared<AllocaInst>(param->getType(), "%var_" + origName);
            emitInst(allocaInst);
            emitInst(std::make_shared<StoreInst>(param, allocaInst));
            setVariable(origName, allocaInst);
            registerCleanupVar(origName, allocaInst, param->getType());
        } else if (isValueAggregate(param->getType()) || param->getType()->isClass()) {
            setVariable(origName, param);
            if (param->getType()->needsDrop()) {
                registerCleanupVar(origName, param, param->getType());
            }
        } else {
            auto allocaInst = std::make_shared<AllocaInst>(param->getType(), "%var_" + origName);
            emitInst(allocaInst);

            emitInst(std::make_shared<StoreInst>(param, allocaInst));
            setVariable(origName, allocaInst);
        }
    }

    // Generate body
    node.getBody().accept(*this);
    flushTempDrops();

    // If block doesn't terminate, add return void or default
    if (m_currentBlock && !m_currentBlock->hasTerminator()) {
        emitFunctionReturnCleanups("");
        if (returnType->isVoid()) {
            emitInst(std::make_shared<RetInst>());
        } else if (isValueAggregate(returnType) || returnType->isClass()) {
            auto tmp = std::make_shared<AllocaInst>(returnType, nextTemp());
            emitInst(tmp);
            emitInst(std::make_shared<RetInst>(tmp));
        } else if (returnType->isFloatingPoint()) {
            emitInst(std::make_shared<RetInst>(ConstantFloat::get(0.0, returnType)));
        } else {
            emitInst(std::make_shared<RetInst>(ConstantInt::get(0, returnType)));
        }
    }

    popScope();
    for (const auto& p : node.getParams()) {
        if (p.isByRef) {
            m_byRefVars.erase(p.name);
        }
    }
    m_currentFunction = nullptr;
    m_currentBlock = nullptr;
}

void IRGenerator::visit(BlockStmt& node) {
    pushScope();
    for (auto& stmt : node.getStatements()) {
        if (m_currentBlock && m_currentBlock->hasTerminator()) {
            break;
        }
        stmt->accept(*this);
    }
    popScope();
}

void IRGenerator::visit(UnsafeBlockStmt& node) {
    node.getBlock().accept(*this);
}

void IRGenerator::visit(DeferStmt& node) {
    if (!m_cleanupScopes.empty()) {
        CleanupEntry entry;
        entry.kind = CleanupEntry::Kind::Defer;
        entry.deferStmt = &node.getStatement();
        m_cleanupScopes.back().push_back(std::move(entry));
    }
}

std::shared_ptr<IRValue> IRGenerator::coerceToInterface(std::shared_ptr<IRValue> val, const std::shared_ptr<Type>& targetType) {
    if (!targetType || !targetType->isInterface() || !val || !val->getType()->isClass()) {
        return val;
    }

    auto ifaceType = std::static_pointer_cast<InterfaceType>(targetType);
    auto classType = std::static_pointer_cast<ClassType>(val->getType());
    std::string vtableName = classType->getName() + "_" + ifaceType->getName() + "_vtable";

    // Allocate 16-byte interface descriptor: { ptr, ptr }
    auto ifaceSlot = std::make_shared<AllocaInst>(ifaceType, nextTemp());
    emitInst(ifaceSlot);

    // Offset 0: data pointer (pointer to class instance)
    auto dataField = std::make_shared<GetFieldPtrInst>(ifaceSlot, 0, 0, Type::getI64(), nextTemp());
    emitInst(dataField);
    emitInst(std::make_shared<StoreInst>(val, dataField));

    // Offset 8: vtable pointer (pointer to global vtable)
    auto vtableField = std::make_shared<GetFieldPtrInst>(ifaceSlot, 1, 8, Type::getI64(), nextTemp());
    emitInst(vtableField);
    auto vtableSym = ConstantGlobal::get(vtableName, Type::getI64());
    emitInst(std::make_shared<StoreInst>(vtableSym, vtableField));

    return ifaceSlot;
}

std::shared_ptr<IRValue> IRGenerator::emitBaseForMemberOrIndex(ExprAST& baseExpr) {
    if (auto* deref = dynamic_cast<UnaryExpr*>(&baseExpr)) {
        if (deref->getOp() == UnaryOp::Deref) {
            deref->getOperand().accept(*this);
            return m_lastValue;
        }
    }
    if (auto* varExpr = dynamic_cast<VariableExpr*>(&baseExpr)) {
        if (m_byRefVars.count(varExpr->getName())) {
            auto slot = getVariable(varExpr->getName());
            if (slot && slot->getType() && slot->getType()->isPointer()) {
                auto pt = std::static_pointer_cast<PointerType>(slot->getType())->getPointeeType();
                if (pt && (pt->isPointer() || pt->isBox() || pt->isRc() || pt->isArc() || pt->isDynamic() || pt->isVector())) {
                    auto loadInst = std::make_shared<LoadInst>(slot, nextTemp());
                    emitInst(loadInst);
                    return loadInst;
                }
                return slot;
            }
        }
    }
    if (dynamic_cast<VariableExpr*>(&baseExpr) ||
        dynamic_cast<MemberAccessExpr*>(&baseExpr) ||
        dynamic_cast<IndexExpr*>(&baseExpr)) {
        auto addr = emitLValueAddress(baseExpr);
        if (addr && addr->getType()) {
            const auto& t = addr->getType();
            if (t->isPointer() || t->isBox() || t->isRc() || t->isArc() || t->isDynamic() || t->isVector()) {
                auto loadInst = std::make_shared<LoadInst>(addr, nextTemp());
                emitInst(loadInst);
                return loadInst;
            }
        }
        return addr;
    }
    baseExpr.accept(*this);
    return m_lastValue;
}

std::shared_ptr<IRValue> IRGenerator::emitLValueAddress(ExprAST& expr) {
    if (auto* varExpr = dynamic_cast<VariableExpr*>(&expr)) {
        auto slot = getVariable(varExpr->getName());
        if (slot) {
            return slot;
        }
    }
    if (auto* deref = dynamic_cast<UnaryExpr*>(&expr)) {
        if (deref->getOp() == UnaryOp::Deref) {
            deref->getOperand().accept(*this);
            return m_lastValue;
        }
    }
    if (auto* memExpr = dynamic_cast<MemberAccessExpr*>(&expr)) {
        auto basePtr = emitBaseForMemberOrIndex(memExpr->getBase());
        if (!basePtr || basePtr->getType()->isDynamic()) {
            expr.accept(*this);
            return m_lastValue;
        }
        std::shared_ptr<StructType> structType;
        if (basePtr->getType()->isRc()) {
            structType = std::static_pointer_cast<StructType>(std::static_pointer_cast<RcType>(basePtr->getType())->getInnerType());
        } else if (basePtr->getType()->isArc()) {
            structType = std::static_pointer_cast<StructType>(std::static_pointer_cast<ArcType>(basePtr->getType())->getInnerType());
        } else if (basePtr->getType()->isBox()) {
            structType = std::static_pointer_cast<StructType>(std::static_pointer_cast<BoxType>(basePtr->getType())->getInnerType());
        } else if (basePtr->getType()->isPointer()) {
            auto pt = std::static_pointer_cast<PointerType>(basePtr->getType())->getPointeeType();
            if (pt && (pt->isStruct() || pt->isClass() || pt->isUnion())) {
                structType = std::static_pointer_cast<StructType>(pt);
            }
        } else if (basePtr->getType()->isStruct() || basePtr->getType()->isClass() || basePtr->getType()->isUnion()) {
            structType = std::static_pointer_cast<StructType>(basePtr->getType());
        }
        if (structType) {
            const auto* member = structType->findMember(memExpr->getMember());
            int fieldIdx = structType->getMemberIndex(memExpr->getMember());
            if (member && fieldIdx >= 0) {
                auto fieldPtr = std::make_shared<GetFieldPtrInst>(basePtr, fieldIdx, member->offset, member->type, nextTemp());
                emitInst(fieldPtr);
                return fieldPtr;
            }
        }
    }
    if (auto* idxExpr = dynamic_cast<IndexExpr*>(&expr)) {
        auto basePtr = emitBaseForMemberOrIndex(idxExpr->getBase());
        if (basePtr && !basePtr->getType()->isDynamic() && idxExpr->hasIndex()) {
            idxExpr->getIndex().accept(*this);
            auto indexVal = m_lastValue;
            if (basePtr->getType()->isVector()) {
                auto elemType = std::static_pointer_cast<VectorType>(basePtr->getType())->getElementType();
                auto getCall = std::make_shared<CallInst>("sph_vec_get", std::vector<std::shared_ptr<IRValue>>{basePtr, indexVal}, PointerType::get(elemType), nextTemp());
                emitInst(getCall);
                return getCall;
            } else if (basePtr->getType()->isSlice()) {
                auto sliceType = std::static_pointer_cast<SliceType>(basePtr->getType());
                size_t elemSize = sliceType->getElementType()->getSize();
                auto ptrField = std::make_shared<GetFieldPtrInst>(basePtr, 0, 0, Type::getI64(), nextTemp());
                emitInst(ptrField);
                auto dataPtr = std::make_shared<LoadInst>(ptrField, nextTemp());
                emitInst(dataPtr);
                auto elemPtr = std::make_shared<GetElementPtrInst>(dataPtr, indexVal, elemSize, sliceType->getElementType(), nextTemp());
                emitInst(elemPtr);
                return elemPtr;
            } else if (basePtr->getType()->isArray()) {
                auto arrType = std::static_pointer_cast<ArrayType>(basePtr->getType());
                size_t elemSize = arrType->getElementType()->getSize();
                auto elemPtr = std::make_shared<GetElementPtrInst>(basePtr, indexVal, elemSize, arrType->getElementType(), nextTemp());
                emitInst(elemPtr);
                return elemPtr;
            }
        }
    }
    expr.accept(*this);
    return m_lastValue;
}

bool IRGenerator::isValueAggregate(const std::shared_ptr<Type>& type) noexcept {
    return type && (type->isStruct() || type->isUnion() || type->isArray() ||
                    type->isSlice() || type->isInterface() ||
                    type->isOption() || type->isResult() || type->isClosure() ||
                    type->isString() || type->isStringBuf() || type->isFmtBuf());
}

std::shared_ptr<IRValue> IRGenerator::coerceToClosure(std::shared_ptr<IRValue> fnVal, const std::shared_ptr<ClosureType>& closureType) {
    if (!fnVal || !closureType || !closureType->getFunctionType()) return fnVal;
    if (fnVal->getType()->isClosure()) return fnVal;

    std::string thunkName = "__closure_thunk_" + std::to_string(m_thunkCounter++);
    const auto& fnTy = closureType->getFunctionType();
    auto retType = fnTy->getReturnType() ? fnTy->getReturnType() : Type::getVoid();

    std::vector<std::shared_ptr<IRParameter>> tParams;
    tParams.push_back(std::make_shared<IRParameter>(PointerType::get(Type::getVoid()), "%__env", 0));
    std::vector<std::shared_ptr<IRValue>> fwdArgs;
    for (size_t i = 0; i < fnTy->getParamTypes().size(); ++i) {
        auto p = std::make_shared<IRParameter>(fnTy->getParamTypes()[i], "%arg_" + std::to_string(i), i + 1);
        tParams.push_back(p);
        fwdArgs.push_back(p);
    }

    auto savedFn = m_currentFunction;
    auto savedBb = m_currentBlock;
    auto savedCounter = m_tempCounter;

    auto irThunk = std::make_unique<IRFunction>(thunkName, retType, std::move(tParams));
    m_currentFunction = irThunk.get();
    m_currentBlock = m_currentFunction->createBlock("entry");
    m_tempCounter = 0;

    std::shared_ptr<IRValue> targetFn = fnVal;
    std::shared_ptr<CallInst> fwdCall;
    if (auto* cg = dynamic_cast<const ConstantGlobal*>(fnVal.get())) {
        fwdCall = std::make_shared<CallInst>(cg->getGlobalName(), std::move(fwdArgs), retType, retType->isVoid() ? "" : nextTemp());
    } else {
        // Store fnVal in env? If fnVal is a non-constant fn pointer, pass it as env_ptr!
        auto envParam = m_currentFunction->getParameters()[0];
        fwdCall = std::make_shared<CallInst>(envParam, std::move(fwdArgs), retType, retType->isVoid() ? "" : nextTemp());
    }
    emitInst(fwdCall);
    if (retType->isVoid()) {
        emitInst(std::make_shared<RetInst>());
    } else {
        emitInst(std::make_shared<RetInst>(fwdCall));
    }

    m_module->addFunction(std::move(irThunk));
    m_currentFunction = savedFn;
    m_currentBlock = savedBb;
    m_tempCounter = savedCounter;

    auto closureSlot = std::make_shared<AllocaInst>(closureType, nextTemp());
    emitInst(closureSlot);
    auto fnField = std::make_shared<GetFieldPtrInst>(closureSlot, 0, 0, Type::getI64(), nextTemp());
    emitInst(fnField);
    emitInst(std::make_shared<StoreInst>(ConstantGlobal::get(thunkName, PointerType::get(Type::getVoid())), fnField));

    auto envField = std::make_shared<GetFieldPtrInst>(closureSlot, 1, 8, Type::getI64(), nextTemp());
    emitInst(envField);
    if (dynamic_cast<const ConstantGlobal*>(fnVal.get())) {
        emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getI64()), envField));
    } else {
        emitInst(std::make_shared<StoreInst>(fnVal, envField));
    }
    return closureSlot;
}

void IRGenerator::emitAggregateCopy(std::shared_ptr<IRValue> dstPtr, std::shared_ptr<IRValue> srcPtr, const std::shared_ptr<Type>& type) {
    if (!dstPtr || !srcPtr || !type) return;
    if (type->isOption()) {
        auto dstOpt = std::static_pointer_cast<OptionType>(type);
        auto srcTag = std::make_shared<GetFieldPtrInst>(srcPtr, 0, 0, Type::getU8(), nextTemp());
        emitInst(srcTag);
        auto tagVal = std::make_shared<LoadInst>(srcTag, nextTemp());
        emitInst(tagVal);
        auto dstTag = std::make_shared<GetFieldPtrInst>(dstPtr, 0, 0, Type::getU8(), nextTemp());
        emitInst(dstTag);
        emitInst(std::make_shared<StoreInst>(tagVal, dstTag));

        if (srcPtr->getType() && srcPtr->getType()->isOption() &&
            dstOpt->getValueType() && !dstOpt->getValueType()->isVoid()) {
            auto srcOpt = std::static_pointer_cast<OptionType>(srcPtr->getType());
            if (srcOpt->getValueType() && !srcOpt->getValueType()->isVoid()) {
                auto sPay = std::make_shared<GetFieldPtrInst>(srcPtr, 1, srcOpt->getPayloadOffset(), srcOpt->getValueType(), nextTemp());
                emitInst(sPay);
                auto dPay = std::make_shared<GetFieldPtrInst>(dstPtr, 1, dstOpt->getPayloadOffset(), dstOpt->getValueType(), nextTemp());
                emitInst(dPay);
                if (isValueAggregate(dstOpt->getValueType()) || dstOpt->getValueType()->isClass()) {
                    emitAggregateCopy(dPay, sPay, dstOpt->getValueType());
                } else {
                    std::shared_ptr<IRValue> lVal = std::make_shared<LoadInst>(sPay, nextTemp());
                    emitInst(std::static_pointer_cast<IRInstruction>(lVal));
                    if (dstOpt->getValueType()->isI64() && lVal->getType()->isI32()) {
                        auto cast = std::make_shared<CastInst>(lVal, Type::getI64(), nextTemp());
                        emitInst(cast);
                        lVal = cast;
                    }
                    emitInst(std::make_shared<StoreInst>(lVal, dPay));
                }
            }
        }
        return;
    }
    if (type->isResult()) {
        auto dstRes = std::static_pointer_cast<ResultType>(type);
        auto srcTag = std::make_shared<GetFieldPtrInst>(srcPtr, 0, 0, Type::getU8(), nextTemp());
        emitInst(srcTag);
        auto tagVal = std::make_shared<LoadInst>(srcTag, nextTemp());
        emitInst(tagVal);
        auto dstTag = std::make_shared<GetFieldPtrInst>(dstPtr, 0, 0, Type::getU8(), nextTemp());
        emitInst(dstTag);
        emitInst(std::make_shared<StoreInst>(tagVal, dstTag));

        size_t dstOff = dstRes->getPayloadOffset();
        size_t dstPayBytes = dstRes->getSize() > dstOff ? (dstRes->getSize() - dstOff) : 0;
        size_t srcOff = dstOff;
        size_t srcPayBytes = dstPayBytes;
        if (srcPtr->getType() && srcPtr->getType()->isResult()) {
            auto srcRes = std::static_pointer_cast<ResultType>(srcPtr->getType());
            srcOff = srcRes->getPayloadOffset();
            srcPayBytes = srcRes->getSize() > srcOff ? (srcRes->getSize() - srcOff) : 0;
        }
        size_t copyBytes = std::min(srcPayBytes, dstPayBytes);
        size_t off = 0;
        auto copyChunk = [&](size_t chunkSize, const std::shared_ptr<Type>& chunkTy) {
            auto sP = std::make_shared<GetFieldPtrInst>(srcPtr, 1, srcOff + off, chunkTy, nextTemp());
            emitInst(sP);
            auto v = std::make_shared<LoadInst>(sP, nextTemp());
            emitInst(v);
            auto dP = std::make_shared<GetFieldPtrInst>(dstPtr, 1, dstOff + off, chunkTy, nextTemp());
            emitInst(dP);
            emitInst(std::make_shared<StoreInst>(v, dP));
            off += chunkSize;
        };
        while (off + 8 <= copyBytes) copyChunk(8, Type::getI64());
        if (off + 4 <= copyBytes) copyChunk(4, Type::getU32());
        if (off + 2 <= copyBytes) copyChunk(2, Type::getU16());
        if (off < copyBytes) copyChunk(1, Type::getU8());
        return;
    }
    if (type->isString() || type->isStringBuf() || type->isFmtBuf()) {
        size_t totalBytes = type->getSize();
        size_t off = 0;
        auto copyChunk = [&](size_t chunkSize, const std::shared_ptr<Type>& chunkTy) {
            auto sP = std::make_shared<GetFieldPtrInst>(srcPtr, 0, off, chunkTy, nextTemp());
            emitInst(sP);
            auto v = std::make_shared<LoadInst>(sP, nextTemp());
            emitInst(v);
            auto dP = std::make_shared<GetFieldPtrInst>(dstPtr, 0, off, chunkTy, nextTemp());
            emitInst(dP);
            emitInst(std::make_shared<StoreInst>(v, dP));
            off += chunkSize;
        };
        while (off + 8 <= totalBytes) copyChunk(8, Type::getI64());
        if (off + 4 <= totalBytes) copyChunk(4, Type::getU32());
        if (off + 2 <= totalBytes) copyChunk(2, Type::getU16());
        if (off < totalBytes) copyChunk(1, Type::getU8());
        return;
    }
    if (type->isUnion()) {
        size_t totalBytes = type->getSize();
        size_t off = 0;
        auto copyChunk = [&](size_t chunkSize, const std::shared_ptr<Type>& chunkTy) {
            auto sP = std::make_shared<GetFieldPtrInst>(srcPtr, 0, off, chunkTy, nextTemp());
            emitInst(sP);
            auto v = std::make_shared<LoadInst>(sP, nextTemp());
            emitInst(v);
            auto dP = std::make_shared<GetFieldPtrInst>(dstPtr, 0, off, chunkTy, nextTemp());
            emitInst(dP);
            emitInst(std::make_shared<StoreInst>(v, dP));
            off += chunkSize;
        };
        while (off + 8 <= totalBytes) copyChunk(8, Type::getI64());
        if (off + 4 <= totalBytes) copyChunk(4, Type::getU32());
        if (off + 2 <= totalBytes) copyChunk(2, Type::getU16());
        if (off < totalBytes) copyChunk(1, Type::getU8());
        return;
    }
    if (type->isInterface() || type->isClosure()) {
        auto srcData = std::make_shared<GetFieldPtrInst>(srcPtr, 0, 0, Type::getI64(), nextTemp());
        emitInst(srcData);
        auto dataVal = std::make_shared<LoadInst>(srcData, nextTemp());
        emitInst(dataVal);
        auto dstData = std::make_shared<GetFieldPtrInst>(dstPtr, 0, 0, Type::getI64(), nextTemp());
        emitInst(dstData);
        emitInst(std::make_shared<StoreInst>(dataVal, dstData));

        auto srcVt = std::make_shared<GetFieldPtrInst>(srcPtr, 1, 8, Type::getI64(), nextTemp());
        emitInst(srcVt);
        auto vtVal = std::make_shared<LoadInst>(srcVt, nextTemp());
        emitInst(vtVal);
        auto dstVt = std::make_shared<GetFieldPtrInst>(dstPtr, 1, 8, Type::getI64(), nextTemp());
        emitInst(dstVt);
        emitInst(std::make_shared<StoreInst>(vtVal, dstVt));
        return;
    }
    if (type->isSlice()) {
        auto srcP = std::make_shared<GetFieldPtrInst>(srcPtr, 0, 0, Type::getI64(), nextTemp());
        emitInst(srcP);
        auto pVal = std::make_shared<LoadInst>(srcP, nextTemp());
        emitInst(pVal);
        auto dstP = std::make_shared<GetFieldPtrInst>(dstPtr, 0, 0, Type::getI64(), nextTemp());
        emitInst(dstP);
        emitInst(std::make_shared<StoreInst>(pVal, dstP));

        auto srcL = std::make_shared<GetFieldPtrInst>(srcPtr, 1, 8, Type::getI32(), nextTemp());
        emitInst(srcL);
        auto lVal = std::make_shared<LoadInst>(srcL, nextTemp());
        emitInst(lVal);
        auto dstL = std::make_shared<GetFieldPtrInst>(dstPtr, 1, 8, Type::getI32(), nextTemp());
        emitInst(dstL);
        emitInst(std::make_shared<StoreInst>(lVal, dstL));
        return;
    }
    if (type->isArray()) {
        auto arrType = std::static_pointer_cast<ArrayType>(type);
        size_t elemSize = arrType->getElementType()->getSize();
        for (size_t i = 0; i < arrType->getElementCount(); ++i) {
            auto idxVal = ConstantInt::get(static_cast<int64_t>(i), Type::getI32());
            auto sPtr = std::make_shared<GetElementPtrInst>(srcPtr, idxVal, elemSize, arrType->getElementType(), nextTemp());
            emitInst(sPtr);
            auto dPtr = std::make_shared<GetElementPtrInst>(dstPtr, idxVal, elemSize, arrType->getElementType(), nextTemp());
            emitInst(dPtr);
            if (isValueAggregate(arrType->getElementType()) || arrType->getElementType()->isClass()) {
                emitAggregateCopy(dPtr, sPtr, arrType->getElementType());
            } else {
                auto lVal = std::make_shared<LoadInst>(sPtr, nextTemp());
                emitInst(lVal);
                emitInst(std::make_shared<StoreInst>(lVal, dPtr));
            }
        }
        return;
    }
    if (type->isStruct() || type->isClass()) {
        auto structType = std::static_pointer_cast<StructType>(type);
        for (size_t i = 0; i < structType->getMembers().size(); ++i) {
            const auto& m = structType->getMembers()[i];
            auto sPtr = std::make_shared<GetFieldPtrInst>(srcPtr, i, m.offset, m.type, nextTemp());
            emitInst(sPtr);
            auto dPtr = std::make_shared<GetFieldPtrInst>(dstPtr, i, m.offset, m.type, nextTemp());
            emitInst(dPtr);
            if (isValueAggregate(m.type) || m.type->isClass()) {
                emitAggregateCopy(dPtr, sPtr, m.type);
            } else {
                auto lVal = std::make_shared<LoadInst>(sPtr, nextTemp());
                emitInst(lVal);
                emitInst(std::make_shared<StoreInst>(lVal, dPtr));
            }
        }
        return;
    }
    emitInst(std::make_shared<StoreInst>(srcPtr, dstPtr));
}

std::shared_ptr<IRValue> IRGenerator::boxToDynamic(std::shared_ptr<IRValue> val) {
    if (!val) {
        auto call = std::make_shared<CallInst>("sph_value_create_null",
                                              std::vector<std::shared_ptr<IRValue>>{},
                                              Type::getDynamic(), nextTemp());
        emitInst(call);
        return call;
    }
    if (val->getType()->isDynamic()) {
        return val;
    }
    if (val->getType()->isI32()) {
        auto ext = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
        emitInst(ext);
        auto call = std::make_shared<CallInst>("sph_value_create_int",
                                              std::vector<std::shared_ptr<IRValue>>{ext},
                                              Type::getDynamic(), nextTemp());
        emitInst(call);
        return call;
    }
    if (val->getType()->isI64()) {
        auto call = std::make_shared<CallInst>("sph_value_create_int",
                                              std::vector<std::shared_ptr<IRValue>>{val},
                                              Type::getDynamic(), nextTemp());
        emitInst(call);
        return call;
    }
    if (val->getType()->isF32()) {
        auto ext = std::make_shared<CastInst>(val, Type::getF64(), nextTemp());
        emitInst(ext);
        auto call = std::make_shared<CallInst>("sph_value_create_float",
                                              std::vector<std::shared_ptr<IRValue>>{ext},
                                              Type::getDynamic(), nextTemp());
        emitInst(call);
        return call;
    }
    if (val->getType()->isF64()) {
        auto call = std::make_shared<CallInst>("sph_value_create_float",
                                              std::vector<std::shared_ptr<IRValue>>{val},
                                              Type::getDynamic(), nextTemp());
        emitInst(call);
        return call;
    }
    if (val->getType()->isBoolean()) {
        auto call = std::make_shared<CallInst>("sph_value_create_bool",
                                              std::vector<std::shared_ptr<IRValue>>{val},
                                              Type::getDynamic(), nextTemp());
        emitInst(call);
        return call;
    }
    if (val->getType()->isString()) {
        auto ptrVal = extractStringPtr(val);
        auto lenVal = extractStringLen(val);
        auto call = std::make_shared<CallInst>("sph_value_create_string_len",
                                              std::vector<std::shared_ptr<IRValue>>{ptrVal, lenVal},
                                              Type::getDynamic(), nextTemp());
        emitInst(call);
        return call;
    }
    if (val->getType()->isClass()) {
        auto classType = std::static_pointer_cast<ClassType>(val->getType());
        auto clsName = ConstantString::get(classType->getName());
        auto call = std::make_shared<CallInst>("sph_value_create_object",
                                              std::vector<std::shared_ptr<IRValue>>{clsName, val},
                                              Type::getDynamic(), nextTemp());
        emitInst(call);

        for (size_t i = 0; i < classType->getMembers().size(); ++i) {
            const auto& m = classType->getMembers()[i];
            auto fieldPtr = std::make_shared<GetFieldPtrInst>(val, static_cast<int>(i), m.offset, m.type, nextTemp());
            emitInst(fieldPtr);
            auto loadVal = std::make_shared<LoadInst>(fieldPtr, nextTemp());
            emitInst(loadVal);
            auto boxedProp = boxToDynamic(loadVal);
            auto propName = ConstantString::get(m.name);
            auto setCall = std::make_shared<CallInst>("sph_object_set_property",
                                                      std::vector<std::shared_ptr<IRValue>>{call, propName, boxedProp},
                                                      Type::getVoid(), nextTemp());
            emitInst(setCall);
        }
        return call;
    }
    if (val->getType()->isArray()) {
        auto arrCall = std::make_shared<CallInst>("sph_value_create_array_empty",
                                                 std::vector<std::shared_ptr<IRValue>>{},
                                                 Type::getDynamic(), nextTemp());
        emitInst(arrCall);
        auto arrTy = std::static_pointer_cast<ArrayType>(val->getType());
        auto elemTy = arrTy->getElementType();
        if (elemTy && !elemTy->isVoid()) {
            size_t elemSize = elemTy->getSize();
            for (size_t i = 0; i < arrTy->getElementCount(); ++i) {
                auto idxVal = ConstantInt::get(static_cast<int64_t>(i), Type::getI32());
                auto gep = std::make_shared<GetElementPtrInst>(val, idxVal, elemSize, elemTy, nextTemp());
                emitInst(gep);
                std::shared_ptr<IRValue> loaded;
                if (isValueAggregate(elemTy)) {
                    loaded = gep;
                } else {
                    auto ld = std::make_shared<LoadInst>(gep, nextTemp());
                    emitInst(ld);
                    loaded = ld;
                }
                auto boxed = boxToDynamic(loaded);
                emitInst(std::make_shared<CallInst>("sph_array_append",
                                                    std::vector<std::shared_ptr<IRValue>>{arrCall, boxed},
                                                    Type::getVoid(), nextTemp()));
            }
        }
        return arrCall;
    }
    auto call = std::make_shared<CallInst>("sph_value_create_null",
                                          std::vector<std::shared_ptr<IRValue>>{},
                                          Type::getDynamic(), nextTemp());
    emitInst(call);
    return call;
}

std::shared_ptr<IRValue> IRGenerator::unboxFromDynamic(std::shared_ptr<IRValue> val, const std::shared_ptr<Type>& targetType) {
    if (!val || !val->getType()->isDynamic() || !targetType || targetType->isDynamic()) {
        return val;
    }

    if (targetType->isI64()) {
        auto unbox = std::make_shared<CallInst>("sph_value_to_int", std::vector<std::shared_ptr<IRValue>>{val}, Type::getI64(), nextTemp());
        emitInst(unbox);
        return unbox;
    }
    if (targetType->isI32()) {
        auto unbox = std::make_shared<CallInst>("sph_value_to_int", std::vector<std::shared_ptr<IRValue>>{val}, Type::getI64(), nextTemp());
        emitInst(unbox);
        auto cast = std::make_shared<CastInst>(unbox, Type::getI32(), nextTemp());
        emitInst(cast);
        return cast;
    }
    if (targetType->isF64()) {
        auto unbox = std::make_shared<CallInst>("sph_value_to_float", std::vector<std::shared_ptr<IRValue>>{val}, Type::getF64(), nextTemp());
        emitInst(unbox);
        return unbox;
    }
    if (targetType->isF32()) {
        auto unbox = std::make_shared<CallInst>("sph_value_to_float", std::vector<std::shared_ptr<IRValue>>{val}, Type::getF64(), nextTemp());
        emitInst(unbox);
        auto cast = std::make_shared<CastInst>(unbox, Type::getF32(), nextTemp());
        emitInst(cast);
        return cast;
    }
    if (targetType->isBoolean()) {
        auto unbox = std::make_shared<CallInst>("sph_value_to_bool", std::vector<std::shared_ptr<IRValue>>{val}, Type::getBool(), nextTemp());
        emitInst(unbox);
        return unbox;
    }
    if (targetType->isString()) {
        auto unbox = std::make_shared<CallInst>("sph_value_to_string", std::vector<std::shared_ptr<IRValue>>{val}, PointerType::get(Type::getU8()), nextTemp());
        emitInst(unbox);
        auto lenCall = std::make_shared<CallInst>("sph_string_len", std::vector<std::shared_ptr<IRValue>>{unbox}, Type::getI64(), nextTemp());
        emitInst(lenCall);
        return makeStringSlice(unbox, lenCall);
    }
    return val;
}

void IRGenerator::visit(VarDeclStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    node.getInitializer().accept(*this);
    auto initVal = m_lastValue;
    consumeTempDrop(initVal);

    std::shared_ptr<Type> annotType = nullptr;
    if (node.getTypeAnnotation().has_value()) {
        annotType = resolveType(*node.getTypeAnnotation());
    }

    if (annotType && !annotType->isDynamic() && initVal && initVal->getType()->isDynamic()) {
        initVal = unboxFromDynamic(initVal, annotType);
    }

    if (annotType && annotType->isInterface() && initVal->getType()->isClass()) {
        initVal = coerceToInterface(initVal, annotType);
    }

    if (annotType && annotType->isDynamic()) {
        if (!initVal->getType()->isDynamic()) {
            initVal = boxToDynamic(initVal);
        }
        auto allocaInst = std::make_shared<AllocaInst>(Type::getDynamic(), "%var_" + node.getName());
        emitInst(allocaInst);
        emitInst(std::make_shared<StoreInst>(initVal, allocaInst));
        setVariable(node.getName(), allocaInst);
        flushTempDrops();
        return;
    }

    if (annotType && annotType->isClosure() && initVal && initVal->getType()->isFunction()) {
        initVal = coerceToClosure(initVal, std::static_pointer_cast<ClosureType>(annotType));
    }

    auto varExprSrc = dynamic_cast<VariableExpr*>(&node.getInitializer());
    auto finishMoveAndDrop = [&](std::shared_ptr<IRValue> slot, const std::shared_ptr<Type>& finalType) {
        if (varExprSrc && finalType && finalType->isMoveOnly()) {
            markVarMoved(varExprSrc->getName());
        }
        if (finalType && finalType->needsDrop()) {
            registerCleanupVar(node.getName(), slot, finalType);
        }
        flushTempDrops();
    };

    if (initVal->getType()->isInterface() || initVal->getType()->isClosure()) {
        std::shared_ptr<IRValue> slot = initVal;
        if (varExprSrc) {
            auto ifaceType = initVal->getType();
            auto newAlloca = std::make_shared<AllocaInst>(ifaceType, "%var_" + node.getName());
            emitInst(newAlloca);
            emitAggregateCopy(newAlloca, initVal, ifaceType);
            setVariable(node.getName(), newAlloca);
            slot = newAlloca;
        } else {
            initVal->setName("%var_" + node.getName());
            setVariable(node.getName(), initVal);
        }
        finishMoveAndDrop(slot, slot->getType());
        return;
    }

    if ((initVal->getType()->isStruct() && !initVal->getType()->isClass()) ||
        initVal->getType()->isUnion() || initVal->getType()->isOption() ||
        initVal->getType()->isResult() || initVal->getType()->isString() ||
        initVal->getType()->isStringBuf() || initVal->getType()->isFmtBuf()) {
        auto dstType = annotType ? annotType : initVal->getType();
        bool isAlloca = initVal->isInstruction() &&
            static_cast<const IRInstruction*>(initVal.get())->getOpcode() == IROpcode::Alloca;

        std::shared_ptr<IRValue> slot = initVal;
        if (varExprSrc || !isAlloca || !dstType->isEqual(*initVal->getType())) {
            auto newAlloca = std::make_shared<AllocaInst>(dstType, "%var_" + node.getName());
            emitInst(newAlloca);
            emitAggregateCopy(newAlloca, initVal, dstType);
            setVariable(node.getName(), newAlloca);
            slot = newAlloca;
        } else {
            initVal->setName("%var_" + node.getName());
            setVariable(node.getName(), initVal);
        }
        finishMoveAndDrop(slot, dstType);
        return;
    }

    if (initVal->getType()->isClass()) {
        if (initVal->getType()->isPromise()) {
            initVal->setName("%var_" + node.getName());
            setVariable(node.getName(), initVal);
            return;
        }
        std::shared_ptr<IRValue> slot = initVal;
        if (initVal->getType()->getSize() > 0) {
            bool isAlloca = initVal->isInstruction() &&
                static_cast<const IRInstruction*>(initVal.get())->getOpcode() == IROpcode::Alloca;
            if (varExprSrc || !isAlloca || (annotType && !annotType->isEqual(*initVal->getType()))) {
                auto dstType = annotType ? annotType : initVal->getType();
                auto newAlloca = std::make_shared<AllocaInst>(dstType, "%var_" + node.getName());
                emitInst(newAlloca);
                emitAggregateCopy(newAlloca, initVal, dstType);
                setVariable(node.getName(), newAlloca);
                slot = newAlloca;
            } else {
                initVal->setName("%var_" + node.getName());
                setVariable(node.getName(), initVal);
            }
        } else {
            initVal->setName("%var_" + node.getName());
            setVariable(node.getName(), initVal);
        }
        finishMoveAndDrop(slot, initVal->getType());
        return;
    }

    if (initVal->getType()->isArray()) {
        bool isAlloca = initVal->isInstruction() &&
            static_cast<const IRInstruction*>(initVal.get())->getOpcode() == IROpcode::Alloca;

        std::shared_ptr<IRValue> slot = initVal;
        if (varExprSrc || !isAlloca) {
            auto arrType = std::static_pointer_cast<ArrayType>(initVal->getType());
            auto newAlloca = std::make_shared<AllocaInst>(arrType, "%var_" + node.getName());
            emitInst(newAlloca);
            emitAggregateCopy(newAlloca, initVal, arrType);
            setVariable(node.getName(), newAlloca);
            slot = newAlloca;
        } else {
            initVal->setName("%var_" + node.getName());
            setVariable(node.getName(), initVal);
        }
        finishMoveAndDrop(slot, initVal->getType());
        return;
    }

    if (initVal->getType()->isSlice()) {
        if (varExprSrc) {
            auto sliceType = std::static_pointer_cast<SliceType>(initVal->getType());
            auto newAlloca = std::make_shared<AllocaInst>(sliceType, "%var_" + node.getName());
            emitInst(newAlloca);
            emitAggregateCopy(newAlloca, initVal, sliceType);
            setVariable(node.getName(), newAlloca);
        } else {
            initVal->setName("%var_" + node.getName());
            setVariable(node.getName(), initVal);
        }
        flushTempDrops();
        return;
    }

    auto varType = annotType ? annotType : (node.getInitializer().getInferredType() ? node.getInitializer().getInferredType() : initVal->getType());
    auto allocaInst = std::make_shared<AllocaInst>(varType, "%var_" + node.getName());
    emitInst(allocaInst);

    if (varType->isRc()) {
        if (varExprSrc) {
            emitInst(std::make_shared<RcRetainInst>(initVal));
        }
    } else if (varType->isArc()) {
        if (varExprSrc) {
            emitInst(std::make_shared<ArcRetainInst>(initVal));
        }
    }

    if (varType->isI64() && initVal && initVal->getType()->isI32()) {
        auto cast = std::make_shared<CastInst>(initVal, Type::getI64(), nextTemp());
        emitInst(cast);
        initVal = cast;
    }

    emitInst(std::make_shared<StoreInst>(initVal, allocaInst));
    setVariable(node.getName(), allocaInst);
    finishMoveAndDrop(allocaInst, varType);
}

void IRGenerator::visit(StructDecl& /*node*/) {
    // Struct declarations are type metadata; no IR instructions emitted
}

void IRGenerator::visit(EnumDecl& /*node*/) {
    // Enum declarations are type metadata; no IR instructions emitted
}

void IRGenerator::visit(ImportDecl& /*node*/) {
    // Import declarations are handled during AST parsing/merging
}

void IRGenerator::emitFunctionReturnCleanups(const std::string& returnedVarName) {
    if (!returnedVarName.empty()) {
        for (size_t depth = m_cleanupScopes.size(); depth > 0; --depth) {
            for (size_t idx = m_cleanupScopes[depth - 1].size(); idx > 0; --idx) {
                const auto& e = m_cleanupScopes[depth - 1][idx - 1];
                if (e.kind == CleanupEntry::Kind::Var && e.varName == returnedVarName) {
                    if (e.dropFlag) {
                        emitInst(std::make_shared<StoreInst>(ConstantBool::get(false), e.dropFlag));
                    }
                    break;
                }
            }
        }
    }

    // Execute deferred statements and variable destructors across all active scopes in LIFO order
    for (size_t depth = m_cleanupScopes.size(); depth > 0; --depth) {
        auto entries = m_cleanupScopes[depth - 1];
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (!m_currentBlock || m_currentBlock->hasTerminator()) break;
            if (it->kind == CleanupEntry::Kind::Defer) {
                if (it->deferStmt) it->deferStmt->accept(*this);
            } else {
                if (!returnedVarName.empty() && it->varName == returnedVarName && !it->dropFlag) {
                    continue; // Returned Rc/Arc skips release without needing a flag
                }
                if (it->dropFlag) {
                    auto liveVal = std::make_shared<LoadInst>(Type::getBool(), it->dropFlag, nextTemp());
                    emitInst(liveVal);
                    auto* doDropBb = m_currentFunction->createBlock("drop.live");
                    auto* skipDropBb = m_currentFunction->createBlock("drop.skip");
                    emitInst(std::make_shared<CondBranchInst>(liveVal, doDropBb, skipDropBb));
                    m_currentBlock = doDropBb;
                    emitDropForValue(it->slot, it->type, true);
                    if (!m_currentBlock->hasTerminator()) {
                        emitInst(std::make_shared<BranchInst>(skipDropBb));
                    }
                    m_currentBlock = skipDropBb;
                } else {
                    emitDropForValue(it->slot, it->type, true);
                }
            }
        }
    }

    // Pop active exception frames before returning
    for (size_t i = 0; i < m_activeExceptionFrames.size(); ++i) {
        emitInst(std::make_shared<CallInst>("sph_exception_pop_frame", std::vector<std::shared_ptr<IRValue>>{}, Type::getVoid(), nextTemp()));
    }
}

void IRGenerator::visit(ReturnStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    std::shared_ptr<IRValue> retVal = nullptr;
    std::string returnedVarName;
    if (node.hasValue()) {
        if (auto* varExpr = dynamic_cast<VariableExpr*>(node.getValue())) {
            returnedVarName = varExpr->getName();
        }
        node.getValue()->accept(*this);
        retVal = m_lastValue;
        consumeTempDrop(retVal);
    }

    flushTempDrops();

    // If returning an aggregate value computed from a local/parameter before cleanups run, copy to sret/temp BEFORE dropping locals
    if (retVal && (isValueAggregate(retVal->getType()) || retVal->getType()->isClass()) && returnedVarName.empty()) {
        // Already in its own Alloca/Call slot, unless return type coercion needed below
    } else if (retVal && !returnedVarName.empty() && retVal->getType()->needsDrop() &&
               (isValueAggregate(retVal->getType()) || retVal->getType()->isClass())) {
        // Copy moved aggregate out before cleanups run (returnedVarName's dropFlag is cleared below)
        auto outCopy = std::make_shared<AllocaInst>(retVal->getType(), nextTemp());
        emitInst(outCopy);
        emitAggregateCopy(outCopy, retVal, retVal->getType());
        retVal = outCopy;
    }

    emitFunctionReturnCleanups(returnedVarName);

    if (retVal) {
        if (m_currentFunction) {
            auto expectedRet = m_currentFunction->getReturnType();
            if (expectedRet && !expectedRet->isEqual(*retVal->getType())) {
                if ((expectedRet->isOption() && retVal->getType()->isOption()) ||
                    (expectedRet->isResult() && retVal->getType()->isResult())) {
                    auto coercedSlot = std::make_shared<AllocaInst>(expectedRet, nextTemp());
                    emitInst(coercedSlot);
                    emitAggregateCopy(coercedSlot, retVal, expectedRet);
                    retVal = coercedSlot;
                } else if (expectedRet->isInterface() && retVal->getType()->isClass()) {
                    retVal = coerceToInterface(retVal, expectedRet);
                } else if (expectedRet->isClosure() && retVal->getType()->isFunction()) {
                    retVal = coerceToClosure(retVal, std::static_pointer_cast<ClosureType>(expectedRet));
                } else if (retVal->getType()->isDynamic()) {
                    if (expectedRet->isI32() || expectedRet->isI64()) {
                        auto unbox = std::make_shared<CallInst>("sph_value_to_int", std::vector<std::shared_ptr<IRValue>>{retVal}, Type::getI64(), nextTemp());
                        emitInst(unbox);
                        if (expectedRet->isI32()) {
                            auto cast = std::make_shared<CastInst>(unbox, Type::getI32(), nextTemp());
                            emitInst(cast);
                            retVal = cast;
                        } else {
                            retVal = unbox;
                        }
                    } else if (expectedRet->isString()) {
                        retVal = unboxFromDynamic(retVal, expectedRet);
                    } else if (expectedRet->isBoolean()) {
                        auto unbox = std::make_shared<CallInst>("sph_value_to_bool", std::vector<std::shared_ptr<IRValue>>{retVal}, Type::getBool(), nextTemp());
                        emitInst(unbox);
                        retVal = unbox;
                    } else if (expectedRet->isF64()) {
                        auto unbox = std::make_shared<CallInst>("sph_value_to_float", std::vector<std::shared_ptr<IRValue>>{retVal}, Type::getF64(), nextTemp());
                        emitInst(unbox);
                        retVal = unbox;
                    }
                } else if (expectedRet->isDynamic()) {
                    retVal = boxToDynamic(retVal);
                } else if (expectedRet->isI64() && retVal->getType()->isI32()) {
                    auto cast = std::make_shared<CastInst>(retVal, Type::getI64(), nextTemp());
                    emitInst(cast);
                    retVal = cast;
                }
            }
        }
        emitInst(std::make_shared<RetInst>(retVal));
    } else {
        emitInst(std::make_shared<RetInst>());
    }
}

void IRGenerator::visit(IfStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    node.getCondition().accept(*this);
    auto cond = m_lastValue;
    flushTempDrops();

    auto* thenBlock = m_currentFunction->createBlock("if.then");
    auto* elseBlock = node.hasElse() ? m_currentFunction->createBlock("if.else") : nullptr;
    auto* mergeBlock = m_currentFunction->createBlock("if.merge");

    emitInst(std::make_shared<CondBranchInst>(
        cond, thenBlock, elseBlock ? elseBlock : mergeBlock));

    // Then block
    m_currentBlock = thenBlock;
    node.getThenBranch().accept(*this);
    if (!m_currentBlock->hasTerminator()) {
        emitInst(std::make_shared<BranchInst>(mergeBlock));
    }

    // Else block
    if (elseBlock) {
        m_currentBlock = elseBlock;
        node.getElseBranch()->accept(*this);
        if (!m_currentBlock->hasTerminator()) {
            emitInst(std::make_shared<BranchInst>(mergeBlock));
        }
    }

    m_currentBlock = mergeBlock;
}

void IRGenerator::visit(WhileStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    auto* condBlock = m_currentFunction->createBlock("while.cond");
    auto* bodyBlock = m_currentFunction->createBlock("while.body");
    auto* exitBlock = m_currentFunction->createBlock("while.exit");

    emitInst(std::make_shared<BranchInst>(condBlock));
    m_loopStack.push_back({condBlock, exitBlock, m_cleanupScopes.size()});

    // Cond block
    m_currentBlock = condBlock;
    node.getCondition().accept(*this);
    auto cond = m_lastValue;
    flushTempDrops();
    if (cond && cond->getType()->isDynamic()) {
        auto boolCall = std::make_shared<CallInst>("sph_value_to_bool",
                                                   std::vector<std::shared_ptr<IRValue>>{cond},
                                                   Type::getBool(), nextTemp());
        emitInst(boolCall);
        cond = boolCall;
    }
    emitInst(std::make_shared<CondBranchInst>(cond, bodyBlock, exitBlock));

    // Body block
    m_currentBlock = bodyBlock;
    node.getBody().accept(*this);
    if (!m_currentBlock->hasTerminator()) {
        emitInst(std::make_shared<BranchInst>(condBlock));
    }

    m_loopStack.pop_back();
    m_currentBlock = exitBlock;
}

void IRGenerator::visit(ForeachStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    node.getCollection().accept(*this);
    auto collVal = m_lastValue;
    if (!collVal) return;

    if (collVal->getType()->isDynamic()) {
        auto iterSlot = std::make_shared<AllocaInst>(Type::getI64(), nextTemp());
        emitInst(iterSlot);
        auto initIter = std::make_shared<CallInst>("sph_array_iter_create",
                                                   std::vector<std::shared_ptr<IRValue>>{collVal},
                                                   Type::getI64(), nextTemp());
        emitInst(initIter);
        emitInst(std::make_shared<StoreInst>(initIter, iterSlot));

        auto* condBlock = m_currentFunction->createBlock("foreach.cond");
        auto* bodyBlock = m_currentFunction->createBlock("foreach.body");
        auto* stepBlock = m_currentFunction->createBlock("foreach.step");
        auto* exitBlock = m_currentFunction->createBlock("foreach.exit");

        emitInst(std::make_shared<BranchInst>(condBlock));
        m_loopStack.push_back({stepBlock, exitBlock, m_cleanupScopes.size()});

        // Condition
        m_currentBlock = condBlock;
        auto curIter = std::make_shared<LoadInst>(Type::getI64(), iterSlot, nextTemp());
        emitInst(curIter);
        auto isValid = std::make_shared<CallInst>("sph_array_iter_valid",
                                                  std::vector<std::shared_ptr<IRValue>>{curIter},
                                                  Type::getBool(), nextTemp());
        emitInst(isValid);
        emitInst(std::make_shared<CondBranchInst>(isValid, bodyBlock, exitBlock));

        // Body
        m_currentBlock = bodyBlock;
        pushScope();

        if (node.hasKeyVar()) {
            auto keyVal = std::make_shared<CallInst>("sph_array_iter_get_key",
                                                     std::vector<std::shared_ptr<IRValue>>{curIter},
                                                     Type::getDynamic(), nextTemp());
            emitInst(keyVal);
            auto keySlot = std::make_shared<AllocaInst>(Type::getDynamic(), "%var_" + node.getKeyVar());
            emitInst(keySlot);
            emitInst(std::make_shared<StoreInst>(keyVal, keySlot));
            setVariable(node.getKeyVar(), keySlot);
        }

        auto valVal = std::make_shared<CallInst>("sph_array_iter_get_val",
                                                 std::vector<std::shared_ptr<IRValue>>{curIter},
                                                 Type::getDynamic(), nextTemp());
        emitInst(valVal);
        auto valSlot = std::make_shared<AllocaInst>(Type::getDynamic(), "%var_" + node.getValVar());
        emitInst(valSlot);
        emitInst(std::make_shared<StoreInst>(valVal, valSlot));
        setVariable(node.getValVar(), valSlot);

        for (auto& stmt : node.getBody().getStatements()) {
            if (m_currentBlock && m_currentBlock->hasTerminator()) break;
            stmt->accept(*this);
        }
        popScope();

        if (m_currentBlock && !m_currentBlock->hasTerminator()) {
            emitInst(std::make_shared<BranchInst>(stepBlock));
        }

        // Step
        m_currentBlock = stepBlock;
        auto stepIter = std::make_shared<LoadInst>(Type::getI64(), iterSlot, nextTemp());
        emitInst(stepIter);
        auto nextIter = std::make_shared<CallInst>("sph_array_iter_next",
                                                   std::vector<std::shared_ptr<IRValue>>{stepIter},
                                                   Type::getI64(), nextTemp());
        emitInst(nextIter);
        emitInst(std::make_shared<StoreInst>(nextIter, iterSlot));
        emitInst(std::make_shared<BranchInst>(condBlock));

        m_loopStack.pop_back();
        m_currentBlock = exitBlock;
        return;
    }

    if (collVal->getType()->isArray()) {
        auto arrType = std::static_pointer_cast<ArrayType>(collVal->getType());
        uint64_t arrLen = arrType->getElementCount();
        auto elemType = arrType->getElementType();

        auto idxSlot = std::make_shared<AllocaInst>(Type::getI32(), nextTemp());
        emitInst(idxSlot);
        emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getI32()), idxSlot));

        auto* condBlock = m_currentFunction->createBlock("foreach.cond");
        auto* bodyBlock = m_currentFunction->createBlock("foreach.body");
        auto* stepBlock = m_currentFunction->createBlock("foreach.step");
        auto* exitBlock = m_currentFunction->createBlock("foreach.exit");

        emitInst(std::make_shared<BranchInst>(condBlock));
        m_loopStack.push_back({stepBlock, exitBlock, m_cleanupScopes.size()});

        // Condition
        m_currentBlock = condBlock;
        auto curIdx = std::make_shared<LoadInst>(Type::getI32(), idxSlot, nextTemp());
        emitInst(curIdx);
        auto limitVal = ConstantInt::get(arrLen, Type::getI32());
        auto cmp = std::make_shared<BinaryInst>(IROpcode::Less, curIdx, limitVal, Type::getBool(), nextTemp());
        emitInst(cmp);
        emitInst(std::make_shared<CondBranchInst>(cmp, bodyBlock, exitBlock));

        // Body
        m_currentBlock = bodyBlock;
        pushScope();

        if (node.hasKeyVar()) {
            auto keySlot = std::make_shared<AllocaInst>(Type::getI32(), "%var_" + node.getKeyVar());
            emitInst(keySlot);
            emitInst(std::make_shared<StoreInst>(curIdx, keySlot));
            setVariable(node.getKeyVar(), keySlot);
        }

        auto gep = std::make_shared<GetElementPtrInst>(collVal, curIdx, elemType->getSize(), elemType, nextTemp());
        emitInst(gep);
        auto elemVal = std::make_shared<LoadInst>(elemType, gep, nextTemp());
        emitInst(elemVal);

        auto valSlot = std::make_shared<AllocaInst>(elemType, "%var_" + node.getValVar());
        emitInst(valSlot);
        emitInst(std::make_shared<StoreInst>(elemVal, valSlot));
        setVariable(node.getValVar(), valSlot);

        for (auto& stmt : node.getBody().getStatements()) {
            if (m_currentBlock && m_currentBlock->hasTerminator()) break;
            stmt->accept(*this);
        }
        popScope();

        if (m_currentBlock && !m_currentBlock->hasTerminator()) {
            emitInst(std::make_shared<BranchInst>(stepBlock));
        }

        // Step
        m_currentBlock = stepBlock;
        auto sIdx = std::make_shared<LoadInst>(Type::getI32(), idxSlot, nextTemp());
        emitInst(sIdx);
        auto inc = std::make_shared<BinaryInst>(IROpcode::Add, sIdx, ConstantInt::get(1, Type::getI32()), Type::getI32(), nextTemp());
        emitInst(inc);
        emitInst(std::make_shared<StoreInst>(inc, idxSlot));
        emitInst(std::make_shared<BranchInst>(condBlock));

        m_loopStack.pop_back();
        m_currentBlock = exitBlock;
        return;
    }

    if (collVal->getType()->isSlice()) {
        auto sliceType = std::static_pointer_cast<SliceType>(collVal->getType());
        auto elemType = sliceType->getElementType();

        auto lenField = std::make_shared<GetFieldPtrInst>(collVal, 1, 8, Type::getI32(), nextTemp());
        emitInst(lenField);
        auto lenVal = std::make_shared<LoadInst>(Type::getI32(), lenField, nextTemp());
        emitInst(lenVal);

        auto idxSlot = std::make_shared<AllocaInst>(Type::getI32(), nextTemp());
        emitInst(idxSlot);
        emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getI32()), idxSlot));

        auto* condBlock = m_currentFunction->createBlock("foreach.cond");
        auto* bodyBlock = m_currentFunction->createBlock("foreach.body");
        auto* stepBlock = m_currentFunction->createBlock("foreach.step");
        auto* exitBlock = m_currentFunction->createBlock("foreach.exit");

        emitInst(std::make_shared<BranchInst>(condBlock));
        m_loopStack.push_back({stepBlock, exitBlock, m_cleanupScopes.size()});

        // Condition
        m_currentBlock = condBlock;
        auto curIdx = std::make_shared<LoadInst>(Type::getI32(), idxSlot, nextTemp());
        emitInst(curIdx);
        auto cmp = std::make_shared<BinaryInst>(IROpcode::Less, curIdx, lenVal, Type::getBool(), nextTemp());
        emitInst(cmp);
        emitInst(std::make_shared<CondBranchInst>(cmp, bodyBlock, exitBlock));

        // Body
        m_currentBlock = bodyBlock;
        pushScope();

        if (node.hasKeyVar()) {
            auto keySlot = std::make_shared<AllocaInst>(Type::getI32(), "%var_" + node.getKeyVar());
            emitInst(keySlot);
            emitInst(std::make_shared<StoreInst>(curIdx, keySlot));
            setVariable(node.getKeyVar(), keySlot);
        }

        auto basePtrField = std::make_shared<GetFieldPtrInst>(collVal, 0, 0, Type::getI64(), nextTemp());
        emitInst(basePtrField);
        auto basePtr = std::make_shared<LoadInst>(Type::getI64(), basePtrField, nextTemp());
        emitInst(basePtr);
        auto gep = std::make_shared<GetElementPtrInst>(basePtr, curIdx, elemType->getSize(), elemType, nextTemp());
        emitInst(gep);
        auto elemVal = std::make_shared<LoadInst>(elemType, gep, nextTemp());
        emitInst(elemVal);

        auto valSlot = std::make_shared<AllocaInst>(elemType, "%var_" + node.getValVar());
        emitInst(valSlot);
        emitInst(std::make_shared<StoreInst>(elemVal, valSlot));
        setVariable(node.getValVar(), valSlot);

        for (auto& stmt : node.getBody().getStatements()) {
            if (m_currentBlock && m_currentBlock->hasTerminator()) break;
            stmt->accept(*this);
        }
        popScope();

        if (m_currentBlock && !m_currentBlock->hasTerminator()) {
            emitInst(std::make_shared<BranchInst>(stepBlock));
        }

        // Step
        m_currentBlock = stepBlock;
        auto sIdx = std::make_shared<LoadInst>(Type::getI32(), idxSlot, nextTemp());
        emitInst(sIdx);
        auto inc = std::make_shared<BinaryInst>(IROpcode::Add, sIdx, ConstantInt::get(1, Type::getI32()), Type::getI32(), nextTemp());
        emitInst(inc);
        emitInst(std::make_shared<StoreInst>(inc, idxSlot));
        emitInst(std::make_shared<BranchInst>(condBlock));

        m_loopStack.pop_back();
        m_currentBlock = exitBlock;
        return;
    }
}

void IRGenerator::visit(BreakStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    (void)node;
    if (!m_loopStack.empty() && m_currentBlock && !m_currentBlock->hasTerminator()) {
        flushTempDrops();
        emitCleanupsDownTo(m_loopStack.back().scopeDepth);
        if (m_currentBlock && !m_currentBlock->hasTerminator()) {
            emitInst(std::make_shared<BranchInst>(m_loopStack.back().breakBlock));
        }
    }
}

void IRGenerator::visit(ContinueStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    (void)node;
    if (!m_loopStack.empty() && m_currentBlock && !m_currentBlock->hasTerminator()) {
        flushTempDrops();
        emitCleanupsDownTo(m_loopStack.back().scopeDepth);
        if (m_currentBlock && !m_currentBlock->hasTerminator()) {
            emitInst(std::make_shared<BranchInst>(m_loopStack.back().continueBlock));
        }
    }
}

void IRGenerator::visit(ExprStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    node.getExpr().accept(*this);
    flushTempDrops();
}

void IRGenerator::visit(EchoStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    for (auto& expr : node.getExpressions()) {
        expr->accept(*this);
        auto val = m_lastValue;
        if (!val) continue;

        if (val->getType()->isDynamic()) {
            auto call = std::make_shared<CallInst>("sph_echo_value",
                                                  std::vector<std::shared_ptr<IRValue>>{val},
                                                  Type::getVoid(), nextTemp());
            emitInst(call);
        } else if (val->getType()->isString()) {
            auto ptrVal = extractStringPtr(val);
            auto lenVal = extractStringLen(val);
            auto call = std::make_shared<CallInst>("sph_echo_str_slice",
                                                  std::vector<std::shared_ptr<IRValue>>{ptrVal, lenVal},
                                                  Type::getVoid(), nextTemp());
            emitInst(call);
        } else if (val->getType()->isI32()) {
            auto call = std::make_shared<CallInst>("sph_echo_i32",
                                                  std::vector<std::shared_ptr<IRValue>>{val},
                                                  Type::getVoid(), nextTemp());
            emitInst(call);
        } else if (val->getType()->isI64()) {
            auto call = std::make_shared<CallInst>("sph_echo_i64",
                                                  std::vector<std::shared_ptr<IRValue>>{val},
                                                  Type::getVoid(), nextTemp());
            emitInst(call);
        } else if (val->getType()->isF64()) {
            auto call = std::make_shared<CallInst>("sph_echo_f64",
                                                  std::vector<std::shared_ptr<IRValue>>{val},
                                                  Type::getVoid(), nextTemp());
            emitInst(call);
        } else if (val->getType()->isBoolean()) {
            auto call = std::make_shared<CallInst>("sph_echo_bool",
                                                  std::vector<std::shared_ptr<IRValue>>{val},
                                                  Type::getVoid(), nextTemp());
            emitInst(call);
        } else {
            auto dynVal = boxToDynamic(val);
            auto call = std::make_shared<CallInst>("sph_echo_value",
                                                  std::vector<std::shared_ptr<IRValue>>{dynVal},
                                                  Type::getVoid(), nextTemp());
            emitInst(call);
        }
    }
    flushTempDrops();
}

void IRGenerator::visit(ThrowStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    node.getExpr().accept(*this);
    auto thrownVal = m_lastValue;

    std::shared_ptr<IRValue> exObj = thrownVal;
    if (thrownVal && thrownVal->getType()->isClass()) {
        auto classType = std::static_pointer_cast<ClassType>(thrownVal->getType());
        auto classConst = ConstantString::get(classType->getName());
        int64_t classSize = static_cast<int64_t>(classType->getSize());
        if (classSize <= 0) classSize = 8;
        auto allocInst = std::make_shared<CallInst>("sph_alloc",
                                                    std::vector<std::shared_ptr<IRValue>>{ConstantInt::get(classSize, Type::getI64())},
                                                    classType, nextTemp());
        emitInst(allocInst);

        auto createObj = std::make_shared<CallInst>("sph_value_create_object",
                                                    std::vector<std::shared_ptr<IRValue>>{classConst, allocInst},
                                                    Type::getDynamic(), nextTemp());
        emitInst(createObj);

        // Copy all fields into the dynamic object properties and heap-allocated native instance
        for (size_t i = 0; i < classType->getMembers().size(); ++i) {
            const auto& m = classType->getMembers()[i];
            auto fieldPtr = std::make_shared<GetFieldPtrInst>(thrownVal, static_cast<int>(i), m.offset, m.type, nextTemp());
            emitInst(fieldPtr);
            auto fieldVal = std::make_shared<LoadInst>(fieldPtr, nextTemp());
            emitInst(fieldVal);

            auto heapFieldPtr = std::make_shared<GetFieldPtrInst>(allocInst, static_cast<int>(i), m.offset, m.type, nextTemp());
            emitInst(heapFieldPtr);
            emitInst(std::make_shared<StoreInst>(fieldVal, heapFieldPtr));

            std::shared_ptr<IRValue> dynVal = fieldVal;
            if (!fieldVal->getType()->isDynamic()) {
                dynVal = boxToDynamic(fieldVal);
            }
            std::string propName = m.name;
            if (!propName.empty() && propName[0] == '$') {
                propName = propName.substr(1);
            }
            auto propNameConst = ConstantString::get(propName);
            emitInst(std::make_shared<CallInst>("sph_object_set_property",
                                                                      std::vector<std::shared_ptr<IRValue>>{createObj, propNameConst, dynVal},
                                                                      Type::getVoid(), nextTemp()));
        }
        exObj = createObj;
    } else if (thrownVal && !thrownVal->getType()->isDynamic() && !thrownVal->getType()->isPointer()) {
        exObj = boxToDynamic(thrownVal);
    }

    flushTempDrops();
    emitCleanupsDownTo(m_activeTryScopeDepths.empty() ? 0 : m_activeTryScopeDepths.back());

    auto callThrow = std::make_shared<CallInst>("sph_exception_throw",
                                                std::vector<std::shared_ptr<IRValue>>{exObj},
                                                Type::getVoid(), nextTemp());
    emitInst(callThrow);
}

void IRGenerator::visit(TryStmt& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    // 1. Allocate frame on stack (352 bytes >= 336-byte sph_exception_frame across x86_64 and AArch64)
    std::vector<StructMember> frameMembers;
    frameMembers.push_back(StructMember{"raw", std::make_shared<ArrayType>(Type::getI64(), 44), 0});
    auto frameType = StructType::get("sph_exception_frame", std::move(frameMembers), false, 16);
    auto frameSlot = std::make_shared<AllocaInst>(frameType, nextTemp());
    emitInst(frameSlot);

    // 2. Call SetJmpInst(frameSlot)
    auto setJmpInst = std::make_shared<SetJmpInst>(frameSlot, nextTemp());
    emitInst(setJmpInst);

    // 3. Compare setjmp result == 0
    auto zeroVal = ConstantInt::get(0, Type::getI32());
    auto cmpInst = std::make_shared<BinaryInst>(IROpcode::Equal, setJmpInst, zeroVal, Type::getBool(), nextTemp());
    emitInst(cmpInst);

    auto tryEntryBlock = m_currentFunction->createBlock("try_entry");
    auto catchDispatcherBlock = m_currentFunction->createBlock("catch_dispatch");
    auto finallyBlock = node.hasFinally() ? m_currentFunction->createBlock("finally_block") : nullptr;
    auto endBlock = m_currentFunction->createBlock("try_end");

    auto targetFinallyOrEnd = finallyBlock ? finallyBlock : endBlock;

    emitInst(std::make_shared<CondBranchInst>(cmpInst, tryEntryBlock, catchDispatcherBlock));

    // Try block
    m_currentBlock = tryEntryBlock;
    m_activeExceptionFrames.push_back(frameSlot);
    m_activeTryScopeDepths.push_back(m_cleanupScopes.size());
    emitInst(std::make_shared<CallInst>("sph_exception_push_frame",
                                                              std::vector<std::shared_ptr<IRValue>>{frameSlot},
                                                              Type::getVoid(), nextTemp()));
    pushScope();
    node.getTryBlock().accept(*this);
    popScope();

    if (!m_currentBlock->hasTerminator()) {
        emitInst(std::make_shared<CallInst>("sph_exception_pop_frame",
                                            std::vector<std::shared_ptr<IRValue>>{},
                                            Type::getVoid(), nextTemp()));
        emitInst(std::make_shared<BranchInst>(targetFinallyOrEnd));
    }
    m_activeTryScopeDepths.pop_back();
    m_activeExceptionFrames.pop_back();

    // Catch Dispatcher block (arrived via longjmp)
    m_currentBlock = catchDispatcherBlock;
    emitInst(std::make_shared<CallInst>("sph_exception_pop_frame",
                                                              std::vector<std::shared_ptr<IRValue>>{},
                                                              Type::getVoid(), nextTemp()));
    auto exVal = std::make_shared<CallInst>("sph_exception_get_current",
                                            std::vector<std::shared_ptr<IRValue>>{},
                                            Type::getDynamic(), nextTemp());
    emitInst(exVal);

    if (node.getCatchClauses().empty()) {
        if (!m_currentBlock->hasTerminator()) {
            emitInst(std::make_shared<BranchInst>(targetFinallyOrEnd));
        }
    } else {
        for (size_t i = 0; i < node.getCatchClauses().size(); ++i) {
            const auto& clause = node.getCatchClauses()[i];
            auto catchBodyBlock = m_currentFunction->createBlock("catch_body_" + std::to_string(i));
            IRBasicBlock* nextCatchBlock = (i + 1 < node.getCatchClauses().size())
                ? m_currentFunction->createBlock("catch_next_" + std::to_string(i))
                : targetFinallyOrEnd;

            if (!clause.type.empty()) {
                auto clsCall = std::make_shared<CallInst>("sph_object_get_class",
                                                          std::vector<std::shared_ptr<IRValue>>{exVal},
                                                          PointerType::get(Type::getU8()), nextTemp());
                emitInst(clsCall);
                auto typeStrConst = ConstantString::get(clause.type);
                auto eqCall = std::make_shared<CallInst>("sph_string_eq",
                                                         std::vector<std::shared_ptr<IRValue>>{clsCall, typeStrConst},
                                                         Type::getI32(), nextTemp());
                emitInst(eqCall);
                auto oneVal = ConstantInt::get(1, Type::getI32());
                auto cmpMatch = std::make_shared<BinaryInst>(IROpcode::Equal, eqCall, oneVal, Type::getBool(), nextTemp());
                emitInst(cmpMatch);
                emitInst(std::make_shared<CondBranchInst>(cmpMatch, catchBodyBlock, nextCatchBlock));
            } else {
                emitInst(std::make_shared<BranchInst>(catchBodyBlock));
            }

            m_currentBlock = catchBodyBlock;
            pushScope();
            if (!clause.varName.empty()) {
                auto catchVarSlot = std::make_shared<AllocaInst>(Type::getDynamic(), "%var_" + clause.varName);
                emitInst(catchVarSlot);
                emitInst(std::make_shared<StoreInst>(exVal, catchVarSlot));
                setVariable(clause.varName, catchVarSlot);
            }
            clause.body->accept(*this);
            popScope();

            if (!m_currentBlock->hasTerminator()) {
                emitInst(std::make_shared<BranchInst>(targetFinallyOrEnd));
            }

            if (i + 1 < node.getCatchClauses().size()) {
                m_currentBlock = nextCatchBlock;
            }
        }
    }

    // Finally block
    if (finallyBlock) {
        m_currentBlock = finallyBlock;
        pushScope();
        node.getFinallyBlock()->accept(*this);
        popScope();
        if (!m_currentBlock->hasTerminator()) {
            emitInst(std::make_shared<BranchInst>(endBlock));
        }
    }

    m_currentBlock = endBlock;
}

void IRGenerator::visit(IntegerLiteralExpr& node) {
    int64_t val = node.getValue();
    auto ty = (val < -2147483648LL || val > 2147483647LL) ? Type::getI64() : Type::getI32();
    m_lastValue = ConstantInt::get(val, ty);
}

void IRGenerator::visit(FloatLiteralExpr& node) {
    m_lastValue = ConstantFloat::get(node.getValue(), Type::getF64());
}

void IRGenerator::visit(StringLiteralExpr& node) {
    m_lastValue = makeStringSliceFromLiteral(node.getValue());
}

void IRGenerator::visit(BoolLiteralExpr& node) {
    m_lastValue = ConstantBool::get(node.getValue());
}

void IRGenerator::visit(VariableExpr& node) {
    if (node.getName() == "None") {
        auto optType = (node.getInferredType() && node.getInferredType()->isOption())
            ? node.getInferredType() : OptionType::get(Type::getVoid());
        auto allocaInst = std::make_shared<AllocaInst>(optType, nextTemp());
        emitInst(allocaInst);
        auto tagPtr = std::make_shared<GetFieldPtrInst>(allocaInst, 0, 0, Type::getU8(), nextTemp());
        emitInst(tagPtr);
        emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getU8()), tagPtr));
        m_lastValue = allocaInst;
        return;
    }
    if (node.getName() == "CURLOPT_URL") { m_lastValue = ConstantInt::get(10002, Type::getI32()); return; }
    if (node.getName() == "CURLOPT_RETURNTRANSFER") { m_lastValue = ConstantInt::get(19913, Type::getI32()); return; }
    if (node.getName() == "CURLOPT_POST") { m_lastValue = ConstantInt::get(47, Type::getI32()); return; }
    if (node.getName() == "CURLOPT_POSTFIELDS") { m_lastValue = ConstantInt::get(10015, Type::getI32()); return; }
    if (node.getName() == "CURLOPT_HTTPHEADER") { m_lastValue = ConstantInt::get(10023, Type::getI32()); return; }
    if (node.getName() == "CURLOPT_TIMEOUT") { m_lastValue = ConstantInt::get(13, Type::getI32()); return; }
    if (node.getName() == "CURLOPT_CUSTOMREQUEST") { m_lastValue = ConstantInt::get(10036, Type::getI32()); return; }
    if (node.getName() == "CURLINFO_HTTP_CODE") { m_lastValue = ConstantInt::get(2097154, Type::getI32()); return; }

    auto slot = getVariable(node.getName());
    if (!slot) {
        if (!node.getName().empty() && node.getName()[0] == '$') {
            auto allocaInst = std::make_shared<AllocaInst>(Type::getDynamic(), "%var_" + node.getName());
            emitInst(allocaInst);
            auto nullVal = boxToDynamic(nullptr);
            emitInst(std::make_shared<StoreInst>(nullVal, allocaInst));
            setVariable(node.getName(), allocaInst);
            slot = allocaInst;
        } else {
            if (m_functionParamTypes.count(node.getName()) || (m_module && m_module->getFunction(node.getName()))) {
                auto fnRefType = (node.getInferredType() && node.getInferredType()->isFunction())
                    ? node.getInferredType() : PointerType::get(Type::getVoid());
                m_lastValue = ConstantGlobal::get(node.getName(), fnRefType);
                return;
            }
            return;
        }
    }

    if (isValueAggregate(slot->getType()) || slot->getType()->isClass()) {
        m_lastValue = slot;
        return;
    }

    if (m_byRefVars.count(node.getName()) && slot->getType()->isPointer()) {
        auto ptrType = std::static_pointer_cast<PointerType>(slot->getType());
        auto baseType = ptrType->getPointeeType();
        auto loadInst = std::make_shared<LoadInst>(baseType, slot, nextTemp());
        emitInst(loadInst);
        m_lastValue = loadInst;
        return;
    }

    auto loadInst = std::make_shared<LoadInst>(slot, nextTemp());
    emitInst(loadInst);
    m_lastValue = loadInst;
}

void IRGenerator::visit(AssignExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    if (auto* derefExpr = dynamic_cast<UnaryExpr*>(&node.getTarget())) {
        if (derefExpr->getOp() == UnaryOp::Deref) {
            derefExpr->getOperand().accept(*this);
            auto ptrVal = m_lastValue;

            node.getValue().accept(*this);
            auto val = m_lastValue;

            if (isValueAggregate(val->getType()) || val->getType()->isClass()) {
                auto dstType = (ptrVal->getType() && ptrVal->getType()->isPointer())
                    ? std::static_pointer_cast<PointerType>(ptrVal->getType())->getPointeeType()
                    : val->getType();
                emitAggregateCopy(ptrVal, val, dstType ? dstType : val->getType());
            } else {
                emitInst(std::make_shared<StoreInst>(val, ptrVal));
            }

            m_lastValue = val;
            return;
        }
    }

    if (auto* varExpr = dynamic_cast<VariableExpr*>(&node.getTarget())) {
        if (!m_byRefVars.count(varExpr->getName())) {
            if (auto* binExpr = dynamic_cast<BinaryExpr*>(&node.getValue())) {
                if (binExpr->getOp() == BinaryOp::Concat || binExpr->getOp() == BinaryOp::Add) {
                    if (auto* lhsVar = dynamic_cast<VariableExpr*>(&binExpr->getLhs())) {
                        if (lhsVar->getName() == varExpr->getName()) {
                            auto slot = getVariable(varExpr->getName());
                            if (slot && slot->getType()->isString() &&
                                (!binExpr->getRhs().getInferredType() || binExpr->getRhs().getInferredType()->isString())) {
                                auto lPtr = extractStringPtr(slot);
                                auto lLen = extractStringLen(slot);
                                binExpr->getRhs().accept(*this);
                                auto rhsVal = m_lastValue;
                                if (rhsVal && rhsVal->getType()->isString()) {
                                    auto rPtr = extractStringPtr(rhsVal);
                                    auto rLen = extractStringLen(rhsVal);
                                    auto newPtr = std::make_shared<CallInst>("sph_string_append_len",
                                        std::vector<std::shared_ptr<IRValue>>{lPtr, lLen, rPtr, rLen},
                                        PointerType::get(Type::getU8()), nextTemp());
                                    emitInst(newPtr);
                                    auto newLen = std::make_shared<BinaryInst>(IROpcode::Add, lLen, rLen, Type::getI64(), nextTemp());
                                    emitInst(newLen);
                                    auto ptrField = std::make_shared<GetFieldPtrInst>(slot, 0, 0, PointerType::get(Type::getU8()), nextTemp());
                                    emitInst(ptrField);
                                    emitInst(std::make_shared<StoreInst>(newPtr, ptrField));
                                    auto lenField = std::make_shared<GetFieldPtrInst>(slot, 1, 8, Type::getI64(), nextTemp());
                                    emitInst(lenField);
                                    emitInst(std::make_shared<StoreInst>(newLen, lenField));
                                    flushTempDrops();
                                    m_lastValue = slot;
                                    return;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    node.getValue().accept(*this);
    auto val = m_lastValue;

    if (auto* varExpr = dynamic_cast<VariableExpr*>(&node.getTarget())) {
        if (m_byRefVars.count(varExpr->getName())) {
            auto slot = getVariable(varExpr->getName());
            if (slot && slot->getType()->isPointer()) {
                auto ptrType = std::static_pointer_cast<PointerType>(slot->getType());
                auto baseType = ptrType->getPointeeType();
                if (baseType->isDynamic() && !val->getType()->isDynamic()) {
                    val = boxToDynamic(val);
                }
                emitInst(std::make_shared<StoreInst>(val, slot));
                m_lastValue = val;
                return;
            }
        }

        auto slot = getVariable(varExpr->getName());
        if (!slot) {
            auto allocaInst = std::make_shared<AllocaInst>(Type::getDynamic(), "%var_" + varExpr->getName());
            emitInst(allocaInst);
            setVariable(varExpr->getName(), allocaInst);
            slot = allocaInst;
        }

        if (slot->getType()->isDynamic()) {
            if (!val->getType()->isDynamic()) {
                val = boxToDynamic(val);
            }
            emitInst(std::make_shared<StoreInst>(val, slot));
            m_lastValue = val;
            return;
        }

        if (slot) {
            auto* rhsVar = dynamic_cast<VariableExpr*>(&node.getValue());
            bool selfReassign = (rhsVar && rhsVar->getName() == varExpr->getName());
            consumeTempDrop(val);
            if (!selfReassign && slot->getType()->needsDrop()) {
                emitDropVarIfLive(varExpr->getName());
            }
            if (!selfReassign && rhsVar && val && val->getType()->isMoveOnly()) {
                markVarMoved(rhsVar->getName());
            }
            if (slot->getType()->isClosure() && val && val->getType()->isFunction()) {
                val = coerceToClosure(val, std::static_pointer_cast<ClosureType>(slot->getType()));
            }
            if (slot->getType()->isInterface()) {
                if (val->getType()->isClass()) {
                    val = coerceToInterface(val, slot->getType());
                }
                auto srcDataField = std::make_shared<GetFieldPtrInst>(val, 0, 0, Type::getI64(), nextTemp());
                emitInst(srcDataField);
                auto dataVal = std::make_shared<LoadInst>(srcDataField, nextTemp());
                emitInst(dataVal);
                auto dstDataField = std::make_shared<GetFieldPtrInst>(slot, 0, 0, Type::getI64(), nextTemp());
                emitInst(dstDataField);
                emitInst(std::make_shared<StoreInst>(dataVal, dstDataField));

                auto srcVtField = std::make_shared<GetFieldPtrInst>(val, 1, 8, Type::getI64(), nextTemp());
                emitInst(srcVtField);
                auto vtVal = std::make_shared<LoadInst>(srcVtField, nextTemp());
                emitInst(vtVal);
                auto dstVtField = std::make_shared<GetFieldPtrInst>(slot, 1, 8, Type::getI64(), nextTemp());
                emitInst(dstVtField);
                emitInst(std::make_shared<StoreInst>(vtVal, dstVtField));
            } else if (isValueAggregate(slot->getType()) || (slot->getType()->isClass() && !slot->getType()->isPromise())) {
                emitAggregateCopy(slot, val, slot->getType());
            } else if (slot->getType()->isRc()) {
                if (rhsVar) {
                    emitInst(std::make_shared<RcRetainInst>(val));
                }
                auto oldVal = std::make_shared<LoadInst>(slot, nextTemp());
                emitInst(oldVal);
                emitInst(std::make_shared<RcReleaseInst>(oldVal));
                emitInst(std::make_shared<StoreInst>(val, slot));
            } else if (slot->getType()->isArc()) {
                if (rhsVar) {
                    emitInst(std::make_shared<ArcRetainInst>(val));
                }
                auto oldVal = std::make_shared<LoadInst>(slot, nextTemp());
                emitInst(oldVal);
                emitInst(std::make_shared<ArcReleaseInst>(oldVal));
                emitInst(std::make_shared<StoreInst>(val, slot));
            } else if (slot->getType()->isBox()) {
                emitInst(std::make_shared<StoreInst>(val, slot));
            } else {
                if (slot->getType()->isDynamic() && !val->getType()->isDynamic()) {
                    val = boxToDynamic(val);
                } else if (!slot->getType()->isDynamic() && val->getType()->isDynamic()) {
                    val = unboxFromDynamic(val, slot->getType());
                } else if (slot->getType()->isI64() && val && val->getType()->isI32()) {
                    auto cast = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                    emitInst(cast);
                    val = cast;
                }
                emitInst(std::make_shared<StoreInst>(val, slot));
            }
            if (slot->getType()->needsDrop()) {
                resetVarLive(varExpr->getName(), true);
            }
        }
        flushTempDrops();
        m_lastValue = val;
        return;
    }

    if (auto* memExpr = dynamic_cast<MemberAccessExpr*>(&node.getTarget())) {
        auto basePtr = emitBaseForMemberOrIndex(memExpr->getBase());
        if (basePtr && basePtr->getType()->isDynamic()) {
            if (!val->getType()->isDynamic()) {
                val = boxToDynamic(val);
            }
            auto propName = ConstantString::get(memExpr->getMember());
            auto setCall = std::make_shared<CallInst>("sph_object_set_property",
                                                      std::vector<std::shared_ptr<IRValue>>{basePtr, propName, val},
                                                      Type::getVoid(), nextTemp());
            emitInst(setCall);
            flushTempDrops();
            m_lastValue = val;
            return;
        }

        std::shared_ptr<StructType> structType;
        if (basePtr->getType()->isRc()) {
            auto rcType = std::static_pointer_cast<RcType>(basePtr->getType());
            structType = std::static_pointer_cast<StructType>(rcType->getInnerType());
        } else if (basePtr->getType()->isArc()) {
            auto arcType = std::static_pointer_cast<ArcType>(basePtr->getType());
            structType = std::static_pointer_cast<StructType>(arcType->getInnerType());
        } else if (basePtr->getType()->isBox()) {
            auto boxType = std::static_pointer_cast<BoxType>(basePtr->getType());
            structType = std::static_pointer_cast<StructType>(boxType->getInnerType());
        } else if (basePtr->getType()->isPointer()) {
            emitNullCheck(basePtr, memExpr->getSpan());
            auto ptrType = std::static_pointer_cast<PointerType>(basePtr->getType());
            structType = std::static_pointer_cast<StructType>(ptrType->getPointeeType());
        } else {
            structType = std::static_pointer_cast<StructType>(basePtr->getType());
        }

        const auto* member = structType->findMember(memExpr->getMember());
        int fieldIdx = structType->getMemberIndex(memExpr->getMember());

        if (member->type->isDynamic() && !val->getType()->isDynamic()) {
            val = boxToDynamic(val);
        } else if (member->type->isInterface() && val->getType()->isClass()) {
            val = coerceToInterface(val, member->type);
        } else if (member->type->isClosure() && val && val->getType()->isFunction()) {
            val = coerceToClosure(val, std::static_pointer_cast<ClosureType>(member->type));
        }

        consumeTempDrop(val);
        if (auto* rhsVar = dynamic_cast<VariableExpr*>(&node.getValue())) {
            if (member->type->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                markVarMoved(rhsVar->getName());
            }
        }

        auto fieldPtr = std::make_shared<GetFieldPtrInst>(basePtr, fieldIdx, member->offset, member->type, nextTemp());
        emitInst(fieldPtr);
        if (isValueAggregate(member->type) || member->type->isClass()) {
            emitAggregateCopy(fieldPtr, val, member->type);
        } else {
            emitInst(std::make_shared<StoreInst>(val, fieldPtr));
        }

        flushTempDrops();
        m_lastValue = val;
        return;
    }

    if (auto* idxExpr = dynamic_cast<IndexExpr*>(&node.getTarget())) {
        idxExpr->getBase().accept(*this);
        auto baseVal = m_lastValue;

        if (baseVal->getType()->isDynamic()) {
            if (!val->getType()->isDynamic()) {
                val = boxToDynamic(val);
            }

            if (!idxExpr->hasIndex()) {
                // $arr[] = $val (append)
                auto appCall = std::make_shared<CallInst>("sph_array_append",
                                                          std::vector<std::shared_ptr<IRValue>>{baseVal, val},
                                                          Type::getVoid(), nextTemp());
                emitInst(appCall);
            } else {
                // $arr[$key] = $val
                idxExpr->getIndex().accept(*this);
                auto indexVal = m_lastValue;
                if (!indexVal->getType()->isDynamic()) {
                    indexVal = boxToDynamic(indexVal);
                }
                auto setCall = std::make_shared<CallInst>("sph_array_set",
                                                          std::vector<std::shared_ptr<IRValue>>{baseVal, indexVal, val},
                                                          Type::getVoid(), nextTemp());
                emitInst(setCall);
            }

            m_lastValue = val;
            return;
        }

        idxExpr->getIndex().accept(*this);
        auto indexVal = m_lastValue;

        if (baseVal->getType()->isVector()) {
            auto vecType = std::static_pointer_cast<VectorType>(baseVal->getType());
            auto elemType = vecType->getElementType();
            if (m_boundsCheck) {
                auto lenCall = std::make_shared<CallInst>("sph_vec_len", std::vector<std::shared_ptr<IRValue>>{baseVal}, Type::getI64(), nextTemp());
                emitInst(lenCall);
                emitBoundsCheck(indexVal, lenCall, idxExpr->getSpan());
            }
            auto getCall = std::make_shared<CallInst>("sph_vec_get", std::vector<std::shared_ptr<IRValue>>{baseVal, indexVal}, PointerType::get(elemType), nextTemp());
            emitInst(getCall);
            if (isValueAggregate(elemType) || elemType->isClass()) {
                emitAggregateCopy(getCall, val, elemType);
            } else {
                emitInst(std::make_shared<StoreInst>(val, getCall));
            }
            m_lastValue = val;
            return;
        }

        if (baseVal->getType()->isSimd()) {
            std::string typeName = baseVal->getType()->toString();
            if (typeName == "f32x4" && val->getType() != Type::getF32()) {
                if (val->isConstant()) val = ConstantFloat::get(std::stof(val->getName()), Type::getF32());
                else {
                    auto c = std::make_shared<CastInst>(val, Type::getF32(), nextTemp());
                    emitInst(c);
                    val = c;
                }
            } else if (typeName == "f64x2" && val->getType() != Type::getF64()) {
                if (val->isConstant()) val = ConstantFloat::get(std::stod(val->getName()), Type::getF64());
                else {
                    auto c = std::make_shared<CastInst>(val, Type::getF64(), nextTemp());
                    emitInst(c);
                    val = c;
                }
            } else if (typeName == "i32x4" && val->getType() != Type::getI32()) {
                if (val->isConstant()) val = ConstantInt::get(std::stoi(val->getName()), Type::getI32());
                else {
                    auto c = std::make_shared<CastInst>(val, Type::getI32(), nextTemp());
                    emitInst(c);
                    val = c;
                }
            } else if (typeName == "i64x2" && val->getType() != Type::getI64()) {
                if (val->isConstant()) val = ConstantInt::get(std::stoll(val->getName()), Type::getI64());
                else {
                    auto c = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                    emitInst(c);
                    val = c;
                }
            }
            auto callInst = std::make_shared<CallInst>("sph_simd_" + typeName + "_set",
                std::vector<std::shared_ptr<IRValue>>{baseVal, indexVal, val}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = val;
            return;
        }

        if (baseVal->getType()->isSlice()) {
            auto sliceType = std::static_pointer_cast<SliceType>(baseVal->getType());
            size_t elemSize = sliceType->getElementType()->getSize();
            if (m_boundsCheck) {
                auto lenField = std::make_shared<GetFieldPtrInst>(baseVal, 1, 8, Type::getI32(), nextTemp());
                emitInst(lenField);
                auto sliceLen = std::make_shared<LoadInst>(Type::getI32(), lenField, nextTemp());
                emitInst(sliceLen);
                emitBoundsCheck(indexVal, sliceLen, idxExpr->getSpan());
            }

            auto ptrField = std::make_shared<GetFieldPtrInst>(baseVal, 0, 0, Type::getI64(), nextTemp());
            emitInst(ptrField);
            auto dataPtr = std::make_shared<LoadInst>(ptrField, nextTemp());
            emitInst(dataPtr);

            auto elemPtr = std::make_shared<GetElementPtrInst>(dataPtr, indexVal, elemSize, sliceType->getElementType(), nextTemp());
            emitInst(elemPtr);
            if (isValueAggregate(sliceType->getElementType()) || sliceType->getElementType()->isClass()) {
                emitAggregateCopy(elemPtr, val, sliceType->getElementType());
            } else {
                emitInst(std::make_shared<StoreInst>(val, elemPtr));
            }

            consumeTempDrop(val);
            if (auto* rhsVar = dynamic_cast<VariableExpr*>(&node.getValue())) {
                if (sliceType->getElementType()->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                    markVarMoved(rhsVar->getName());
                }
            }
            flushTempDrops();
            m_lastValue = val;
            return;
        }

        auto arrType = std::static_pointer_cast<ArrayType>(baseVal->getType());
        size_t elemSize = arrType->getElementType()->getSize();
        if (m_boundsCheck) {
            auto arrLen = ConstantInt::get(static_cast<int64_t>(arrType->getElementCount()), Type::getI64());
            emitBoundsCheck(indexVal, arrLen, idxExpr->getSpan());
        }

        auto elemPtr = std::make_shared<GetElementPtrInst>(baseVal, indexVal, elemSize, arrType->getElementType(), nextTemp());
        emitInst(elemPtr);
        if (isValueAggregate(arrType->getElementType()) || arrType->getElementType()->isClass()) {
            emitAggregateCopy(elemPtr, val, arrType->getElementType());
        } else {
            emitInst(std::make_shared<StoreInst>(val, elemPtr));
        }

        consumeTempDrop(val);
        if (auto* rhsVar = dynamic_cast<VariableExpr*>(&node.getValue())) {
            if (arrType->getElementType()->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                markVarMoved(rhsVar->getName());
            }
        }
        flushTempDrops();
        m_lastValue = val;
        return;
    }
    flushTempDrops();
}

void IRGenerator::visit(StructInitExpr& node) {
    auto structType = std::static_pointer_cast<StructType>(node.getInferredType());
    auto allocaInst = std::make_shared<AllocaInst>(structType, nextTemp());
    emitInst(allocaInst);

    for (auto& f : node.getFields()) {
        const auto* member = structType->findMember(f.first);
        int fieldIdx = structType->getMemberIndex(f.first);
        f.second->accept(*this);
        auto val = m_lastValue;

        if (member->type->isI64() && val && val->getType()->isI32()) {
            auto cast = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
            emitInst(cast);
            val = cast;
        } else if (member->type->isInterface() && val && val->getType()->isClass()) {
            val = coerceToInterface(val, member->type);
        }

        consumeTempDrop(val);
        if (auto* rhsVar = dynamic_cast<VariableExpr*>(f.second.get())) {
            if (member->type->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                markVarMoved(rhsVar->getName());
            }
        }

        auto fieldPtr = std::make_shared<GetFieldPtrInst>(allocaInst, fieldIdx, member->offset, member->type, nextTemp());
        emitInst(fieldPtr);
        if (isValueAggregate(member->type) || member->type->isClass()) {
            emitAggregateCopy(fieldPtr, val, member->type);
        } else {
            emitInst(std::make_shared<StoreInst>(val, fieldPtr));
        }
    }

    if (structType->needsDrop()) {
        trackTempDrop(allocaInst, structType);
    }
    m_lastValue = allocaInst;
}

void IRGenerator::visit(MemberAccessExpr& node) {
    auto baseVal = emitBaseForMemberOrIndex(node.getBase());

    if (baseVal->getType()->isDynamic()) {
        auto propName = ConstantString::get(node.getMember());
        auto getCall = std::make_shared<CallInst>("sph_object_get_property",
                                                  std::vector<std::shared_ptr<IRValue>>{baseVal, propName},
                                                  Type::getDynamic(), nextTemp());
        emitInst(getCall);
        m_lastValue = getCall;
        return;
    }

    if (baseVal->getType()->isSlice()) {
        if (node.getMember() == "len" || node.getMember() == "length") {
            auto lenField = std::make_shared<GetFieldPtrInst>(baseVal, 1, 8, Type::getI32(), nextTemp());
            emitInst(lenField);
            auto loadInst = std::make_shared<LoadInst>(lenField, nextTemp());
            emitInst(loadInst);
            m_lastValue = loadInst;
            return;
        }
    }

    if (baseVal->getType()->isString()) {
        if (node.getMember() == "len" || node.getMember() == "length") {
            m_lastValue = extractStringLen(baseVal);
            return;
        }
    }
    if (baseVal->getType()->isStringBuf()) {
        if (node.getMember() == "len" || node.getMember() == "length") {
            auto lenField = std::make_shared<GetFieldPtrInst>(baseVal, 1, 8, Type::getI64(), nextTemp());
            emitInst(lenField);
            auto loadInst = std::make_shared<LoadInst>(lenField, nextTemp());
            emitInst(loadInst);
            m_lastValue = loadInst;
            return;
        }
    }
    if (baseVal->getType()->isFmtBuf()) {
        if (node.getMember() == "len" || node.getMember() == "length") {
            auto lenField = std::make_shared<GetFieldPtrInst>(baseVal, 1, 512, Type::getI64(), nextTemp());
            emitInst(lenField);
            auto loadInst = std::make_shared<LoadInst>(lenField, nextTemp());
            emitInst(loadInst);
            m_lastValue = loadInst;
            return;
        }
    }

    std::shared_ptr<StructType> structType;
    if (baseVal->getType()->isRc()) {
        auto rcType = std::static_pointer_cast<RcType>(baseVal->getType());
        structType = std::static_pointer_cast<StructType>(rcType->getInnerType());
    } else if (baseVal->getType()->isArc()) {
        auto arcType = std::static_pointer_cast<ArcType>(baseVal->getType());
        structType = std::static_pointer_cast<StructType>(arcType->getInnerType());
    } else if (baseVal->getType()->isBox()) {
        auto boxType = std::static_pointer_cast<BoxType>(baseVal->getType());
        structType = std::static_pointer_cast<StructType>(boxType->getInnerType());
    } else if (baseVal->getType()->isPointer()) {
        emitNullCheck(baseVal, node.getSpan());
        auto ptrType = std::static_pointer_cast<PointerType>(baseVal->getType());
        structType = std::static_pointer_cast<StructType>(ptrType->getPointeeType());
    } else {
        structType = std::static_pointer_cast<StructType>(baseVal->getType());
    }

    const auto* member = structType->findMember(node.getMember());
    int fieldIdx = structType->getMemberIndex(node.getMember());

    auto fieldPtr = std::make_shared<GetFieldPtrInst>(baseVal, fieldIdx, member->offset, member->type, nextTemp());
    emitInst(fieldPtr);

    if (isValueAggregate(member->type) || (member->type->isClass() && member->type->getSize() > 0)) {
        m_lastValue = fieldPtr;
        return;
    }

    auto loadInst = std::make_shared<LoadInst>(fieldPtr, nextTemp());
    emitInst(loadInst);
    m_lastValue = loadInst;
}

void IRGenerator::visit(ArrayLiteralExpr& node) {
    if (node.getInferredType()->isDynamic()) {
        auto arrVal = std::make_shared<CallInst>("sph_value_create_array_empty",
                                                 std::vector<std::shared_ptr<IRValue>>{},
                                                 Type::getDynamic(), nextTemp());
        emitInst(arrVal);

        for (auto& elem : node.getElements()) {
            elem.value->accept(*this);
            auto val = m_lastValue;
            if (!val->getType()->isDynamic()) {
                val = boxToDynamic(val);
            }

            if (elem.key) {
                elem.key->accept(*this);
                auto key = m_lastValue;
                if (!key->getType()->isDynamic()) {
                    key = boxToDynamic(key);
                }
                auto setCall = std::make_shared<CallInst>("sph_array_set",
                                                          std::vector<std::shared_ptr<IRValue>>{arrVal, key, val},
                                                          Type::getVoid(), nextTemp());
                emitInst(setCall);
            } else {
                auto appCall = std::make_shared<CallInst>("sph_array_append",
                                                          std::vector<std::shared_ptr<IRValue>>{arrVal, val},
                                                          Type::getVoid(), nextTemp());
                emitInst(appCall);
            }
        }

        m_lastValue = arrVal;
        return;
    }

    auto arrType = std::static_pointer_cast<ArrayType>(node.getInferredType());
    auto allocaInst = std::make_shared<AllocaInst>(arrType, nextTemp());
    emitInst(allocaInst);

    size_t elemSize = arrType->getElementType()->getSize();
    if (node.hasRepeatCount()) {
        if (!node.getElements().empty() && node.getRepeatCount() > 0) {
            node.getElements()[0].value->accept(*this);
            auto val = m_lastValue;
            consumeTempDrop(val);
            if (auto* elemVar = dynamic_cast<VariableExpr*>(node.getElements()[0].value.get())) {
                if (arrType->getElementType()->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                    markVarMoved(elemVar->getName());
                }
            }
            for (size_t i = 0; i < node.getRepeatCount(); ++i) {
                auto idxVal = ConstantInt::get(static_cast<int64_t>(i), Type::getI32());
                auto elemPtr = std::make_shared<GetElementPtrInst>(allocaInst, idxVal, elemSize, arrType->getElementType(), nextTemp());
                emitInst(elemPtr);
                if (isValueAggregate(arrType->getElementType()) || arrType->getElementType()->isClass()) {
                    emitAggregateCopy(elemPtr, val, arrType->getElementType());
                } else {
                    emitInst(std::make_shared<StoreInst>(val, elemPtr));
                }
            }
        }
        if (arrType->needsDrop()) trackTempDrop(allocaInst, arrType);
        m_lastValue = allocaInst;
        return;
    }

    for (size_t i = 0; i < node.getElements().size(); ++i) {
        node.getElements()[i].value->accept(*this);
        auto val = m_lastValue;
        consumeTempDrop(val);
        if (auto* elemVar = dynamic_cast<VariableExpr*>(node.getElements()[i].value.get())) {
            if (arrType->getElementType()->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                markVarMoved(elemVar->getName());
            }
        }

        auto idxVal = ConstantInt::get(static_cast<int64_t>(i), Type::getI32());
        auto elemPtr = std::make_shared<GetElementPtrInst>(allocaInst, idxVal, elemSize, arrType->getElementType(), nextTemp());
        emitInst(elemPtr);
        if (isValueAggregate(arrType->getElementType()) || arrType->getElementType()->isClass()) {
            emitAggregateCopy(elemPtr, val, arrType->getElementType());
        } else {
            emitInst(std::make_shared<StoreInst>(val, elemPtr));
        }
    }

    if (arrType->needsDrop()) trackTempDrop(allocaInst, arrType);
    m_lastValue = allocaInst;
}

void IRGenerator::visit(IndexExpr& node) {
    node.getBase().accept(*this);
    auto baseVal = m_lastValue;

    if (baseVal->getType()->isDynamic()) {
        std::shared_ptr<IRValue> indexVal = nullptr;
        if (node.hasIndex()) {
            node.getIndex().accept(*this);
            indexVal = m_lastValue;
            if (!indexVal->getType()->isDynamic()) {
                indexVal = boxToDynamic(indexVal);
            }
        } else {
            indexVal = boxToDynamic(nullptr);
        }

        auto getCall = std::make_shared<CallInst>("sph_array_get",
                                                  std::vector<std::shared_ptr<IRValue>>{baseVal, indexVal},
                                                  Type::getDynamic(), nextTemp());
        emitInst(getCall);
        m_lastValue = getCall;
        return;
    }

    node.getIndex().accept(*this);
    auto indexVal = m_lastValue;

    if (baseVal->getType()->isString()) {
        auto ptrVal = extractStringPtr(baseVal);
        auto lenVal = extractStringLen(baseVal);
        emitBoundsCheck(indexVal, lenVal, node.getSpan());
        auto elemPtr = std::make_shared<GetElementPtrInst>(ptrVal, indexVal, 1, Type::getU8(), nextTemp());
        emitInst(elemPtr);
        auto ld = std::make_shared<LoadInst>(Type::getU8(), elemPtr, nextTemp());
        emitInst(ld);
        m_lastValue = ld;
        return;
    }
    if (baseVal->getType()->isStringBuf()) {
        auto ptrField = std::make_shared<GetFieldPtrInst>(baseVal, 0, 0, PointerType::get(Type::getU8()), nextTemp());
        emitInst(ptrField);
        auto ptrVal = std::make_shared<LoadInst>(PointerType::get(Type::getU8()), ptrField, nextTemp());
        emitInst(ptrVal);
        if (m_boundsCheck) {
            auto lf = std::make_shared<GetFieldPtrInst>(baseVal, 1, 8, Type::getI64(), nextTemp());
            emitInst(lf);
            auto lenVal = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(lenVal);
            emitBoundsCheck(indexVal, lenVal, node.getSpan());
        }
        auto elemPtr = std::make_shared<GetElementPtrInst>(ptrVal, indexVal, 1, Type::getU8(), nextTemp());
        emitInst(elemPtr);
        auto ld = std::make_shared<LoadInst>(Type::getU8(), elemPtr, nextTemp());
        emitInst(ld);
        m_lastValue = ld;
        return;
    }
    if (baseVal->getType()->isFmtBuf()) {
        if (m_boundsCheck) {
            auto lf = std::make_shared<GetFieldPtrInst>(baseVal, 1, 512, Type::getI64(), nextTemp());
            emitInst(lf);
            auto lenVal = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(lenVal);
            emitBoundsCheck(indexVal, lenVal, node.getSpan());
        }
        auto bufArrType = ArrayType::get(Type::getU8(), 512);
        auto bufField = std::make_shared<GetFieldPtrInst>(baseVal, 0, 0, bufArrType, nextTemp());
        emitInst(bufField);
        auto elemPtr = std::make_shared<GetElementPtrInst>(bufField, indexVal, 1, Type::getU8(), nextTemp());
        emitInst(elemPtr);
        auto ld = std::make_shared<LoadInst>(Type::getU8(), elemPtr, nextTemp());
        emitInst(ld);
        m_lastValue = ld;
        return;
    }

    if (baseVal->getType()->isVector()) {
        auto vecType = std::static_pointer_cast<VectorType>(baseVal->getType());
        auto elemType = vecType->getElementType();
        if (m_boundsCheck) {
            auto lenCall = std::make_shared<CallInst>("sph_vec_len", std::vector<std::shared_ptr<IRValue>>{baseVal}, Type::getI64(), nextTemp());
            emitInst(lenCall);
            emitBoundsCheck(indexVal, lenCall, node.getSpan());
        }
        auto getCall = std::make_shared<CallInst>("sph_vec_get", std::vector<std::shared_ptr<IRValue>>{baseVal, indexVal}, PointerType::get(elemType), nextTemp());
        emitInst(getCall);
        if (isValueAggregate(elemType) || (elemType->isClass() && elemType->getSize() > 0)) {
            auto copySlot = std::make_shared<AllocaInst>(elemType, nextTemp());
            emitInst(copySlot);
            emitAggregateCopy(copySlot, getCall, elemType);
            m_lastValue = copySlot;
            return;
        }
        auto loadInst = std::make_shared<LoadInst>(elemType, getCall, nextTemp());
        emitInst(loadInst);
        m_lastValue = loadInst;
        return;
    }

    if (baseVal->getType()->isSimd()) {
        std::string typeName = baseVal->getType()->toString();
        auto retType = (typeName == "f32x4") ? Type::getF32() :
                       (typeName == "i32x4") ? Type::getI32() :
                       (typeName == "f64x2") ? Type::getF64() : Type::getI64();
        auto getCall = std::make_shared<CallInst>("sph_simd_" + typeName + "_get",
            std::vector<std::shared_ptr<IRValue>>{baseVal, indexVal}, retType, nextTemp());
        emitInst(getCall);
        m_lastValue = getCall;
        return;
    }

    if (baseVal->getType()->isSlice()) {
        auto sliceType = std::static_pointer_cast<SliceType>(baseVal->getType());
        size_t elemSize = sliceType->getElementType()->getSize();

        if (m_boundsCheck) {
            auto lenField = std::make_shared<GetFieldPtrInst>(baseVal, 1, 8, Type::getI32(), nextTemp());
            emitInst(lenField);
            auto sliceLen = std::make_shared<LoadInst>(Type::getI32(), lenField, nextTemp());
            emitInst(sliceLen);
            emitBoundsCheck(indexVal, sliceLen, node.getSpan());
        }

        auto ptrField = std::make_shared<GetFieldPtrInst>(baseVal, 0, 0, Type::getI64(), nextTemp());
        emitInst(ptrField);
        auto dataPtr = std::make_shared<LoadInst>(ptrField, nextTemp());
        emitInst(dataPtr);

        auto elemPtr = std::make_shared<GetElementPtrInst>(dataPtr, indexVal, elemSize, sliceType->getElementType(), nextTemp());
        emitInst(elemPtr);

        if (isValueAggregate(sliceType->getElementType()) || (sliceType->getElementType()->isClass() && sliceType->getElementType()->getSize() > 0)) {
            m_lastValue = elemPtr;
            return;
        }

        auto loadInst = std::make_shared<LoadInst>(elemPtr, nextTemp());
        emitInst(loadInst);
        m_lastValue = loadInst;
        return;
    }

    auto arrType = std::static_pointer_cast<ArrayType>(baseVal->getType());
    size_t elemSize = arrType->getElementType()->getSize();
    if (m_boundsCheck) {
        auto arrLen = ConstantInt::get(static_cast<int64_t>(arrType->getElementCount()), Type::getI64());
        emitBoundsCheck(indexVal, arrLen, node.getSpan());
    }

    auto elemPtr = std::make_shared<GetElementPtrInst>(baseVal, indexVal, elemSize, arrType->getElementType(), nextTemp());
    emitInst(elemPtr);

    if (isValueAggregate(arrType->getElementType()) || (arrType->getElementType()->isClass() && arrType->getElementType()->getSize() > 0)) {
        m_lastValue = elemPtr;
        return;
    }

    auto loadInst = std::make_shared<LoadInst>(elemPtr, nextTemp());
    emitInst(loadInst);
    m_lastValue = loadInst;
}

void IRGenerator::visit(RangeExpr& /*node*/) {
    // RangeExpr is evaluated inside visit(SliceExpr&)
}

void IRGenerator::visit(SliceExpr& node) {
    node.getBase().accept(*this);
    auto baseVal = m_lastValue;

    if (node.getInferredType() && node.getInferredType()->isString()) {
        std::shared_ptr<IRValue> basePtr;
        std::shared_ptr<IRValue> baseLen;
        if (baseVal->getType()->isString()) {
            basePtr = extractStringPtr(baseVal);
            baseLen = extractStringLen(baseVal);
        } else if (baseVal->getType()->isStringBuf()) {
            auto pf = std::make_shared<GetFieldPtrInst>(baseVal, 0, 0, PointerType::get(Type::getU8()), nextTemp());
            emitInst(pf);
            auto ldPtr = std::make_shared<LoadInst>(PointerType::get(Type::getU8()), pf, nextTemp());
            emitInst(ldPtr);
            basePtr = ldPtr;
            auto lf = std::make_shared<GetFieldPtrInst>(baseVal, 1, 8, Type::getI64(), nextTemp());
            emitInst(lf);
            auto ldLen = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(ldLen);
            baseLen = ldLen;
        } else if (baseVal->getType()->isFmtBuf()) {
            auto bufArrType = ArrayType::get(Type::getU8(), 512);
            auto pf = std::make_shared<GetFieldPtrInst>(baseVal, 0, 0, bufArrType, nextTemp());
            emitInst(pf);
            auto castPtr = std::make_shared<CastInst>(pf, PointerType::get(Type::getU8()), nextTemp());
            emitInst(castPtr);
            basePtr = castPtr;
            auto lf = std::make_shared<GetFieldPtrInst>(baseVal, 1, 512, Type::getI64(), nextTemp());
            emitInst(lf);
            auto ldLen = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(ldLen);
            baseLen = ldLen;
        } else {
            auto castPtr = std::make_shared<CastInst>(baseVal, PointerType::get(Type::getU8()), nextTemp());
            emitInst(castPtr);
            basePtr = castPtr;
            baseLen = ConstantInt::get(0, Type::getI64());
        }

        std::shared_ptr<IRValue> startVal;
        if (node.getRange().hasStart()) {
            const_cast<ExprAST*>(node.getRange().getStart())->accept(*this);
            startVal = m_lastValue;
            if (startVal && startVal->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(startVal, Type::getI64(), nextTemp());
                emitInst(c);
                startVal = c;
            }
        } else {
            startVal = ConstantInt::get(0, Type::getI64());
        }

        std::shared_ptr<IRValue> endVal;
        if (node.getRange().hasEnd()) {
            const_cast<ExprAST*>(node.getRange().getEnd())->accept(*this);
            endVal = m_lastValue;
            if (endVal && endVal->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(endVal, Type::getI64(), nextTemp());
                emitInst(c);
                endVal = c;
            }
        } else {
            endVal = baseLen;
        }

        if (m_boundsCheck) {
            auto lenPlusOne = std::make_shared<BinaryInst>(IROpcode::Add, baseLen, ConstantInt::get(1, Type::getI64()), Type::getI64(), nextTemp());
            emitInst(lenPlusOne);
            emitBoundsCheck(endVal, lenPlusOne, node.getSpan());
            auto endPlusOne = std::make_shared<BinaryInst>(IROpcode::Add, endVal, ConstantInt::get(1, Type::getI64()), Type::getI64(), nextTemp());
            emitInst(endPlusOne);
            emitBoundsCheck(startVal, endPlusOne, node.getSpan());
        }
        auto lenVal = std::make_shared<BinaryInst>(IROpcode::Sub, endVal, startVal, Type::getI64(), nextTemp());
        emitInst(lenVal);
        auto subPtr = std::make_shared<GetElementPtrInst>(basePtr, startVal, 1, Type::getU8(), nextTemp());
        emitInst(subPtr);
        m_lastValue = makeStringSlice(subPtr, lenVal);
        return;
    }

    auto sliceType = std::static_pointer_cast<SliceType>(node.getInferredType());
    size_t elemSize = sliceType->getElementType()->getSize();

    auto sliceAlloca = std::make_shared<AllocaInst>(sliceType, nextTemp());
    emitInst(sliceAlloca);

    std::shared_ptr<IRValue> startVal;
    if (node.getRange().hasStart()) {
        const_cast<ExprAST*>(node.getRange().getStart())->accept(*this);
        startVal = m_lastValue;
    } else {
        startVal = ConstantInt::get(0, Type::getI32());
    }

    std::shared_ptr<IRValue> endVal;
    if (node.getRange().hasEnd()) {
        const_cast<ExprAST*>(node.getRange().getEnd())->accept(*this);
        endVal = m_lastValue;
    } else {
        if (baseVal->getType()->isArray()) {
            auto arrType = std::static_pointer_cast<ArrayType>(baseVal->getType());
            endVal = ConstantInt::get(static_cast<int64_t>(arrType->getElementCount()), Type::getI32());
        } else if (baseVal->getType()->isSlice()) {
            auto lenField = std::make_shared<GetFieldPtrInst>(baseVal, 1, 8, Type::getI32(), nextTemp());
            emitInst(lenField);
            auto loadLen = std::make_shared<LoadInst>(lenField, nextTemp());
            emitInst(loadLen);
            endVal = loadLen;
        } else if (baseVal->getType()->isString()) {
            auto len64 = extractStringLen(baseVal);
            auto len32 = std::make_shared<CastInst>(len64, Type::getI32(), nextTemp());
            emitInst(len32);
            endVal = len32;
        } else if (baseVal->getType()->isStringBuf()) {
            auto lf = std::make_shared<GetFieldPtrInst>(baseVal, 1, 8, Type::getI64(), nextTemp());
            emitInst(lf);
            auto len64 = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(len64);
            auto len32 = std::make_shared<CastInst>(len64, Type::getI32(), nextTemp());
            emitInst(len32);
            endVal = len32;
        } else if (baseVal->getType()->isFmtBuf()) {
            auto lf = std::make_shared<GetFieldPtrInst>(baseVal, 1, 512, Type::getI64(), nextTemp());
            emitInst(lf);
            auto len64 = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(len64);
            auto len32 = std::make_shared<CastInst>(len64, Type::getI32(), nextTemp());
            emitInst(len32);
            endVal = len32;
        } else {
            endVal = startVal;
        }
    }

    auto lenVal = std::make_shared<BinaryInst>(IROpcode::Sub, endVal, startVal, Type::getI32(), nextTemp());
    emitInst(lenVal);

    std::shared_ptr<GetElementPtrInst> dataPtr;
    if (baseVal->getType()->isSlice()) {
        auto ptrField = std::make_shared<GetFieldPtrInst>(baseVal, 0, 0, Type::getI64(), nextTemp());
        emitInst(ptrField);
        auto baseDataPtr = std::make_shared<LoadInst>(ptrField, nextTemp());
        emitInst(baseDataPtr);
        dataPtr = std::make_shared<GetElementPtrInst>(baseDataPtr, startVal, elemSize, sliceType->getElementType(), nextTemp());
        emitInst(dataPtr);
    } else if (baseVal->getType()->isString()) {
        auto baseDataPtr = extractStringPtr(baseVal);
        dataPtr = std::make_shared<GetElementPtrInst>(baseDataPtr, startVal, elemSize, sliceType->getElementType(), nextTemp());
        emitInst(dataPtr);
    } else if (baseVal->getType()->isStringBuf()) {
        auto pf = std::make_shared<GetFieldPtrInst>(baseVal, 0, 0, PointerType::get(Type::getU8()), nextTemp());
        emitInst(pf);
        auto baseDataPtr = std::make_shared<LoadInst>(PointerType::get(Type::getU8()), pf, nextTemp());
        emitInst(baseDataPtr);
        dataPtr = std::make_shared<GetElementPtrInst>(baseDataPtr, startVal, elemSize, sliceType->getElementType(), nextTemp());
        emitInst(dataPtr);
    } else if (baseVal->getType()->isFmtBuf()) {
        auto bufArrType = ArrayType::get(Type::getU8(), 512);
        auto pf = std::make_shared<GetFieldPtrInst>(baseVal, 0, 0, bufArrType, nextTemp());
        emitInst(pf);
        dataPtr = std::make_shared<GetElementPtrInst>(pf, startVal, elemSize, sliceType->getElementType(), nextTemp());
        emitInst(dataPtr);
    } else {
        dataPtr = std::make_shared<GetElementPtrInst>(baseVal, startVal, elemSize, sliceType->getElementType(), nextTemp());
        emitInst(dataPtr);
    }

    auto ptrFieldSlot = std::make_shared<GetFieldPtrInst>(sliceAlloca, 0, 0, Type::getI64(), nextTemp());
    emitInst(ptrFieldSlot);
    emitInst(std::make_shared<StoreInst>(dataPtr, ptrFieldSlot));

    auto lenFieldSlot = std::make_shared<GetFieldPtrInst>(sliceAlloca, 1, 8, Type::getI32(), nextTemp());
    emitInst(lenFieldSlot);
    emitInst(std::make_shared<StoreInst>(lenVal, lenFieldSlot));

    m_lastValue = sliceAlloca;
}

void IRGenerator::visit(ScopedAccessExpr& node) {
    if (node.getScopeName() == "Option" && (node.getMemberName() == "None" || node.getMemberName() == "none")) {
        auto optType = (node.getInferredType() && node.getInferredType()->isOption())
            ? node.getInferredType() : OptionType::get(Type::getVoid());
        auto allocaInst = std::make_shared<AllocaInst>(optType, nextTemp());
        emitInst(allocaInst);
        auto tagPtr = std::make_shared<GetFieldPtrInst>(allocaInst, 0, 0, Type::getU8(), nextTemp());
        emitInst(tagPtr);
        emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getU8()), tagPtr));
        m_lastValue = allocaInst;
        return;
    }
    if (node.getScopeName() == "PDO") {
        int64_t val = 2; // SPH_PDO_FETCH_ASSOC
        if (node.getMemberName() == "FETCH_ASSOC") val = 2;
        else if (node.getMemberName() == "FETCH_NUM") val = 3;
        else if (node.getMemberName() == "FETCH_BOTH") val = 4;
        m_lastValue = ConstantInt::get(val, Type::getI32());
        return;
    }
    if (node.getScopeName() == "MemoryOrder") {
        int64_t val = 4; // SeqCst
        if (node.getMemberName() == "Relaxed") val = 0;
        else if (node.getMemberName() == "Acquire") val = 1;
        else if (node.getMemberName() == "Release") val = 2;
        else if (node.getMemberName() == "AcqRel") val = 3;
        else if (node.getMemberName() == "SeqCst") val = 4;
        m_lastValue = ConstantInt::get(val, Type::getI32());
        return;
    }

    int64_t val = 0;
    auto scopeIt = m_enumVariants.find(node.getScopeName());
    if (scopeIt != m_enumVariants.end()) {
        auto varIt = scopeIt->second.find(node.getMemberName());
        if (varIt != scopeIt->second.end()) {
            val = varIt->second;
        }
    }
    auto enumType = resolveType(node.getScopeName());
    m_lastValue = ConstantInt::get(val, enumType ? enumType : Type::getI32());
}

void IRGenerator::visit(BinaryExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    node.getLhs().accept(*this);
    auto lhs = m_lastValue;

    node.getRhs().accept(*this);
    auto rhs = m_lastValue;

    if (node.getOp() == BinaryOp::Concat) {
        if (lhs->getType()->isString() && rhs->getType()->isString()) {
            auto lPtr = extractStringPtr(lhs);
            auto lLen = extractStringLen(lhs);
            auto rPtr = extractStringPtr(rhs);
            auto rLen = extractStringLen(rhs);
            auto concatCall = std::make_shared<CallInst>("sph_string_slice_concat",
                                                         std::vector<std::shared_ptr<IRValue>>{lPtr, lLen, rPtr, rLen},
                                                         PointerType::get(Type::getU8()), nextTemp());
            emitInst(concatCall);
            auto newLen = std::make_shared<BinaryInst>(IROpcode::Add, lLen, rLen, Type::getI64(), nextTemp());
            emitInst(newLen);
            m_lastValue = makeStringSlice(concatCall, newLen);
            return;
        }
        auto dynLhs = boxToDynamic(lhs);
        auto dynRhs = boxToDynamic(rhs);
        auto concatCall = std::make_shared<CallInst>("sph_dynamic_concat",
                                                     std::vector<std::shared_ptr<IRValue>>{dynLhs, dynRhs},
                                                     Type::getDynamic(), nextTemp());
        emitInst(concatCall);
        if (node.getInferredType() && node.getInferredType()->isString()) {
            auto toStrCall = std::make_shared<CallInst>("sph_value_to_string",
                                                        std::vector<std::shared_ptr<IRValue>>{concatCall},
                                                        PointerType::get(Type::getU8()), nextTemp());
            emitInst(toStrCall);
            auto strLenCall = std::make_shared<CallInst>("sph_string_len",
                                                         std::vector<std::shared_ptr<IRValue>>{toStrCall},
                                                         Type::getI64(), nextTemp());
            emitInst(strLenCall);
            m_lastValue = makeStringSlice(toStrCall, strLenCall);
        } else {
            m_lastValue = concatCall;
        }
        return;
    }

    if (lhs->getType()->isDynamic() || rhs->getType()->isDynamic()) {
        auto dynLhs = boxToDynamic(lhs);
        auto dynRhs = boxToDynamic(rhs);

        std::string callee;
        std::shared_ptr<Type> retType = Type::getDynamic();

        switch (node.getOp()) {
            case BinaryOp::Add: callee = "sph_dynamic_add"; break;
            case BinaryOp::Sub: callee = "sph_dynamic_sub"; break;
            case BinaryOp::Mul: callee = "sph_dynamic_mul"; break;
            case BinaryOp::Div: callee = "sph_dynamic_div"; break;
            case BinaryOp::Mod: callee = "sph_dynamic_mod"; break;
            case BinaryOp::Equal: callee = "sph_dynamic_eq"; retType = Type::getBool(); break;
            case BinaryOp::NotEqual: callee = "sph_dynamic_ne"; retType = Type::getBool(); break;
            case BinaryOp::Less: callee = "sph_dynamic_lt"; retType = Type::getBool(); break;
            case BinaryOp::LessEqual: callee = "sph_dynamic_le"; retType = Type::getBool(); break;
            case BinaryOp::Greater: callee = "sph_dynamic_gt"; retType = Type::getBool(); break;
            case BinaryOp::GreaterEqual: callee = "sph_dynamic_ge"; retType = Type::getBool(); break;
            default: callee = "sph_dynamic_add"; break;
        }

        auto call = std::make_shared<CallInst>(callee,
                                              std::vector<std::shared_ptr<IRValue>>{dynLhs, dynRhs},
                                              retType, nextTemp());
        emitInst(call);
        m_lastValue = call;
        return;
    }

    if (lhs && lhs->getType()->isSimd() && rhs && rhs->getType()->isSimd()) {
        std::string typeName = lhs->getType()->toString();
        std::string opName;
        switch (node.getOp()) {
            case BinaryOp::Add: opName = "add"; break;
            case BinaryOp::Sub: opName = "sub"; break;
            case BinaryOp::Mul: opName = "mul"; break;
            case BinaryOp::Div: opName = "div"; break;
            default: break;
        }
        if (!opName.empty()) {
            auto resAlloc = std::make_shared<AllocaInst>(lhs->getType(), nextTemp());
            emitInst(resAlloc);
            auto call = std::make_shared<CallInst>("sph_simd_" + typeName + "_" + opName,
                std::vector<std::shared_ptr<IRValue>>{resAlloc, lhs, rhs}, Type::getVoid(), nextTemp());
            emitInst(call);
            m_lastValue = resAlloc;
            return;
        }
    }

    // Pointer arithmetic & string operations
    if (node.getOp() == BinaryOp::Add) {
        if (lhs->getType()->isString() && rhs->getType()->isString()) {
            auto lPtr = extractStringPtr(lhs);
            auto lLen = extractStringLen(lhs);
            auto rPtr = extractStringPtr(rhs);
            auto rLen = extractStringLen(rhs);
            auto concatCall = std::make_shared<CallInst>("sph_string_slice_concat",
                                                         std::vector<std::shared_ptr<IRValue>>{lPtr, lLen, rPtr, rLen},
                                                         PointerType::get(Type::getU8()), nextTemp());
            emitInst(concatCall);
            auto newLen = std::make_shared<BinaryInst>(IROpcode::Add, lLen, rLen, Type::getI64(), nextTemp());
            emitInst(newLen);
            m_lastValue = makeStringSlice(concatCall, newLen);
            return;
        }
        if (lhs->getType()->isPointer() && rhs->getType()->isInteger()) {
            size_t elemSize = std::static_pointer_cast<PointerType>(lhs->getType())->getPointeeType()->getSize();
            if (elemSize == 0) elemSize = 1;
            auto gep = std::make_shared<GetElementPtrInst>(lhs, rhs, elemSize, lhs->getType(), nextTemp());
            emitInst(gep);
            m_lastValue = gep;
            return;
        }
        if (lhs->getType()->isInteger() && rhs->getType()->isPointer()) {
            size_t elemSize = std::static_pointer_cast<PointerType>(rhs->getType())->getPointeeType()->getSize();
            if (elemSize == 0) elemSize = 1;
            auto gep = std::make_shared<GetElementPtrInst>(rhs, lhs, elemSize, rhs->getType(), nextTemp());
            emitInst(gep);
            m_lastValue = gep;
            return;
        }
    } else if (node.getOp() == BinaryOp::Sub) {
        if (lhs->getType()->isPointer() && rhs->getType()->isInteger()) {
            auto negRhs = std::make_shared<UnaryInst>(IROpcode::Negate, rhs, rhs->getType(), nextTemp());
            emitInst(negRhs);
            size_t elemSize = std::static_pointer_cast<PointerType>(lhs->getType())->getPointeeType()->getSize();
            if (elemSize == 0) elemSize = 1;
            auto gep = std::make_shared<GetElementPtrInst>(lhs, negRhs, elemSize, lhs->getType(), nextTemp());
            emitInst(gep);
            m_lastValue = gep;
            return;
        }
        if (lhs->getType()->isPointer() && rhs->getType()->isPointer()) {
            auto diffBytes = std::make_shared<BinaryInst>(IROpcode::Sub, lhs, rhs, Type::getI64(), nextTemp());
            emitInst(diffBytes);
            size_t elemSize = std::static_pointer_cast<PointerType>(lhs->getType())->getPointeeType()->getSize();
            if (elemSize <= 1) {
                m_lastValue = diffBytes;
                return;
            }
            auto elemSizeConst = ConstantInt::get(static_cast<int64_t>(elemSize), Type::getI64());
            auto diffElems = std::make_shared<BinaryInst>(IROpcode::Div, diffBytes, elemSizeConst, Type::getI64(), nextTemp());
            emitInst(diffElems);
            m_lastValue = diffElems;
            return;
        }
    } else if (node.getOp() == BinaryOp::Equal || node.getOp() == BinaryOp::NotEqual) {
        if (lhs->getType()->isString() && rhs->getType()->isString()) {
            auto lPtr = extractStringPtr(lhs);
            auto lLen = extractStringLen(lhs);
            auto rPtr = extractStringPtr(rhs);
            auto rLen = extractStringLen(rhs);
            auto eqCall = std::make_shared<CallInst>("sph_string_slice_eq",
                                                     std::vector<std::shared_ptr<IRValue>>{lPtr, lLen, rPtr, rLen},
                                                     Type::getI32(), nextTemp());
            emitInst(eqCall);
            auto one = ConstantInt::get(1, Type::getI32());
            IROpcode compOp = (node.getOp() == BinaryOp::Equal) ? IROpcode::Equal : IROpcode::NotEqual;
            auto cmpInst = std::make_shared<BinaryInst>(compOp, eqCall, one, Type::getBool(), nextTemp());
            emitInst(cmpInst);
            m_lastValue = cmpInst;
            return;
        }
    }

    if (lhs->getType()->isInteger() && rhs->getType()->isInteger() && lhs->getType()->getSize() != rhs->getType()->getSize()) {
        if (lhs->getType()->getSize() < rhs->getType()->getSize()) {
            auto castInst = std::make_shared<CastInst>(lhs, rhs->getType(), nextTemp());
            emitInst(castInst);
            lhs = castInst;
        } else {
            auto castInst = std::make_shared<CastInst>(rhs, lhs->getType(), nextTemp());
            emitInst(castInst);
            rhs = castInst;
        }
    }

    IROpcode op;
    std::shared_ptr<Type> resultType;

    switch (node.getOp()) {
        case BinaryOp::Add:          op = IROpcode::Add;          resultType = lhs->getType(); break;
        case BinaryOp::Sub:          op = IROpcode::Sub;          resultType = lhs->getType(); break;
        case BinaryOp::Mul:          op = IROpcode::Mul;          resultType = lhs->getType(); break;
        case BinaryOp::Div:          op = IROpcode::Div;          resultType = lhs->getType(); break;
        case BinaryOp::Mod:          op = IROpcode::Mod;          resultType = lhs->getType(); break;
        case BinaryOp::BitwiseAnd:   op = IROpcode::BitwiseAnd;   resultType = lhs->getType(); break;
        case BinaryOp::BitwiseOr:    op = IROpcode::BitwiseOr;    resultType = lhs->getType(); break;
        case BinaryOp::BitwiseXor:   op = IROpcode::BitwiseXor;   resultType = lhs->getType(); break;
        case BinaryOp::ShiftLeft:    op = IROpcode::ShiftLeft;    resultType = lhs->getType(); break;
        case BinaryOp::ShiftRight:   op = IROpcode::ShiftRight;   resultType = lhs->getType(); break;
        case BinaryOp::Equal:        op = IROpcode::Equal;        resultType = Type::getBool(); break;
        case BinaryOp::NotEqual:     op = IROpcode::NotEqual;     resultType = Type::getBool(); break;
        case BinaryOp::Less:         op = IROpcode::Less;         resultType = Type::getBool(); break;
        case BinaryOp::LessEqual:    op = IROpcode::LessEqual;    resultType = Type::getBool(); break;
        case BinaryOp::Greater:      op = IROpcode::Greater;      resultType = Type::getBool(); break;
        case BinaryOp::GreaterEqual: op = IROpcode::GreaterEqual; resultType = Type::getBool(); break;
        case BinaryOp::LogicalAnd:   op = IROpcode::LogicalAnd;   resultType = Type::getBool(); break;
        case BinaryOp::LogicalOr:    op = IROpcode::LogicalOr;    resultType = Type::getBool(); break;
        case BinaryOp::Concat:       op = IROpcode::Add;          resultType = lhs->getType(); break;
    }

    auto binInst = std::make_shared<BinaryInst>(op, lhs, rhs, resultType, nextTemp());
    emitInst(binInst);
    m_lastValue = binInst;
}

void IRGenerator::visit(UnaryExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    if (node.getOp() == UnaryOp::AddressOf) {
        auto ptrType = node.getInferredType();
        if (!ptrType) {
            ptrType = PointerType::get(Type::getI32());
        }

        if (auto* varExpr = dynamic_cast<VariableExpr*>(&node.getOperand())) {
            auto slot = getVariable(varExpr->getName());
            if (slot) {
                auto addrInst = std::make_shared<AddressOfInst>(slot, ptrType, nextTemp());
                emitInst(addrInst);
                m_lastValue = addrInst;
                return;
            } else if (m_functionParamTypes.count(varExpr->getName()) || (m_module && m_module->getFunction(varExpr->getName()))) {
                m_lastValue = ConstantGlobal::get(varExpr->getName(), ptrType ? ptrType : PointerType::get(Type::getVoid()));
                return;
            }
        } else if (auto* memExpr = dynamic_cast<MemberAccessExpr*>(&node.getOperand())) {
            auto fieldPtr = emitLValueAddress(*memExpr);
            auto addrInst = std::make_shared<AddressOfInst>(fieldPtr, ptrType, nextTemp());
            emitInst(addrInst);
            m_lastValue = addrInst;
            return;
        } else if (auto* idxExpr = dynamic_cast<IndexExpr*>(&node.getOperand())) {
            idxExpr->getBase().accept(*this);
            auto baseVal = m_lastValue;
            idxExpr->getIndex().accept(*this);
            auto indexVal = m_lastValue;

            if (baseVal->getType()->isVector()) {
                auto vecType = std::static_pointer_cast<VectorType>(baseVal->getType());
                auto elemType = vecType->getElementType();
                auto getCall = std::make_shared<CallInst>("sph_vec_get", std::vector<std::shared_ptr<IRValue>>{baseVal, indexVal}, PointerType::get(elemType), nextTemp());
                emitInst(getCall);
                m_lastValue = getCall;
                return;
            } else if (baseVal->getType()->isSlice()) {
                auto sliceType = std::static_pointer_cast<SliceType>(baseVal->getType());
                size_t elemSize = sliceType->getElementType()->getSize();
                auto ptrField = std::make_shared<GetFieldPtrInst>(baseVal, 0, 0, Type::getI64(), nextTemp());
                emitInst(ptrField);
                auto dataPtr = std::make_shared<LoadInst>(ptrField, nextTemp());
                emitInst(dataPtr);
                auto elemPtr = std::make_shared<GetElementPtrInst>(dataPtr, indexVal, elemSize, sliceType->getElementType(), nextTemp());
                emitInst(elemPtr);
                auto addrInst = std::make_shared<AddressOfInst>(elemPtr, ptrType, nextTemp());
                emitInst(addrInst);
                m_lastValue = addrInst;
                return;
            } else if (baseVal->getType()->isArray()) {
                auto arrType = std::static_pointer_cast<ArrayType>(baseVal->getType());
                size_t elemSize = arrType->getElementType()->getSize();
                auto elemPtr = std::make_shared<GetElementPtrInst>(baseVal, indexVal, elemSize, arrType->getElementType(), nextTemp());
                emitInst(elemPtr);
                auto addrInst = std::make_shared<AddressOfInst>(elemPtr, ptrType, nextTemp());
                emitInst(addrInst);
                m_lastValue = addrInst;
                return;
            }
        } else if (auto* innerUnary = dynamic_cast<UnaryExpr*>(&node.getOperand())) {
            if (innerUnary->getOp() == UnaryOp::Deref) {
                innerUnary->getOperand().accept(*this);
                return;
            }
        }
    } else if (node.getOp() == UnaryOp::Deref) {
        node.getOperand().accept(*this);
        auto ptrVal = m_lastValue;
        emitNullCheck(ptrVal, node.getSpan());
        auto derefType = node.getInferredType();
        if (!derefType && ptrVal->getType()->isPointer()) {
            derefType = std::static_pointer_cast<PointerType>(ptrVal->getType())->getPointeeType();
        }
        if (!derefType) derefType = Type::getI32();

        if (isValueAggregate(derefType) || (derefType->isClass() && derefType->getSize() > 0)) {
            emitNullCheck(ptrVal, node.getSpan());
            auto copyAlloca = std::make_shared<AllocaInst>(derefType, nextTemp());
            emitInst(copyAlloca);
            emitAggregateCopy(copyAlloca, ptrVal, derefType);
            m_lastValue = copyAlloca;
            return;
        }

        auto loadInst = std::make_shared<LoadInst>(derefType, ptrVal, nextTemp());
        emitInst(loadInst);
        m_lastValue = loadInst;
        return;
    } else {
        node.getOperand().accept(*this);
        auto operand = m_lastValue;

        IROpcode op;
        std::shared_ptr<Type> resType;
        if (node.getOp() == UnaryOp::Negate) {
            op = IROpcode::Negate;
            resType = operand->getType();
        } else if (node.getOp() == UnaryOp::BitwiseNot) {
            op = IROpcode::BitwiseNot;
            resType = operand->getType();
        } else {
            op = IROpcode::LogicalNot;
            resType = Type::getBool();
        }

        auto unInst = std::make_shared<UnaryInst>(op, operand, resType, nextTemp());
        emitInst(unInst);
        m_lastValue = unInst;
    }
}

void IRGenerator::visit(CastExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    node.getExpr().accept(*this);
    auto operand = m_lastValue;
    auto targetType = node.getInferredType();
    if (!targetType) {
        targetType = Type::getI32();
    }

    if (operand && operand->getType()->isDynamic() && !targetType->isDynamic()) {
        m_lastValue = unboxFromDynamic(operand, targetType);
        return;
    }
    if (operand && !operand->getType()->isDynamic() && targetType->isDynamic()) {
        m_lastValue = boxToDynamic(operand);
        return;
    }

    if (operand && operand->getType()->isString() && targetType->isPointer()) {
        auto ptrVal = extractStringPtr(operand);
        auto pointee = std::static_pointer_cast<PointerType>(targetType)->getPointeeType();
        if (pointee && pointee->isU8()) {
            m_lastValue = ptrVal;
        } else {
            auto castInst = std::make_shared<CastInst>(ptrVal, targetType, nextTemp());
            emitInst(castInst);
            m_lastValue = castInst;
        }
        return;
    }
    if (operand && operand->getType()->isStringBuf() && targetType->isPointer()) {
        auto pf = std::make_shared<GetFieldPtrInst>(operand, 0, 0, PointerType::get(Type::getU8()), nextTemp());
        emitInst(pf);
        auto ptrVal = std::make_shared<LoadInst>(PointerType::get(Type::getU8()), pf, nextTemp());
        emitInst(ptrVal);
        auto pointee = std::static_pointer_cast<PointerType>(targetType)->getPointeeType();
        if (pointee && pointee->isU8()) {
            m_lastValue = ptrVal;
        } else {
            auto castInst = std::make_shared<CastInst>(ptrVal, targetType, nextTemp());
            emitInst(castInst);
            m_lastValue = castInst;
        }
        return;
    }

    auto castInst = std::make_shared<CastInst>(operand, targetType, nextTemp());
    emitInst(castInst);
    m_lastValue = castInst;
}

void IRGenerator::emitFormatCall(CallExpr& node) {
    auto outSlot = std::make_shared<AllocaInst>(Type::getStringBuf(), nextTemp());
    emitInst(outSlot);
    emitInst(std::make_shared<CallInst>("sph_string_buf_init", std::vector<std::shared_ptr<IRValue>>{outSlot}, Type::getVoid(), nextTemp()));

    auto appendArg = [&](std::shared_ptr<IRValue> argVal) {
        if (!argVal) return;
        auto t = argVal->getType();
        if (t->isString()) {
            auto p = extractStringPtr(argVal);
            auto l = extractStringLen(argVal);
            emitInst(std::make_shared<CallInst>("sph_string_buf_push_str", std::vector<std::shared_ptr<IRValue>>{outSlot, p, l}, Type::getVoid(), nextTemp()));
        } else if (t->isStringBuf()) {
            auto pf = std::make_shared<GetFieldPtrInst>(argVal, 0, 0, PointerType::get(Type::getU8()), nextTemp());
            emitInst(pf);
            auto p = std::make_shared<LoadInst>(PointerType::get(Type::getU8()), pf, nextTemp());
            emitInst(p);
            auto lf = std::make_shared<GetFieldPtrInst>(argVal, 1, 8, Type::getI64(), nextTemp());
            emitInst(lf);
            auto l = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(l);
            emitInst(std::make_shared<CallInst>("sph_string_buf_push_str", std::vector<std::shared_ptr<IRValue>>{outSlot, p, l}, Type::getVoid(), nextTemp()));
        } else if (t->isFmtBuf()) {
            auto bufArrType = ArrayType::get(Type::getU8(), 512);
            auto bf = std::make_shared<GetFieldPtrInst>(argVal, 0, 0, bufArrType, nextTemp());
            emitInst(bf);
            auto p = std::make_shared<CastInst>(bf, PointerType::get(Type::getU8()), nextTemp());
            emitInst(p);
            auto lf = std::make_shared<GetFieldPtrInst>(argVal, 1, 512, Type::getI64(), nextTemp());
            emitInst(lf);
            auto l = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(l);
            emitInst(std::make_shared<CallInst>("sph_string_buf_push_str", std::vector<std::shared_ptr<IRValue>>{outSlot, p, l}, Type::getVoid(), nextTemp()));
        } else if (t->isBoolean()) {
            auto b32 = std::make_shared<CastInst>(argVal, Type::getI32(), nextTemp());
            emitInst(b32);
            emitInst(std::make_shared<CallInst>("sph_string_buf_push_bool", std::vector<std::shared_ptr<IRValue>>{outSlot, b32}, Type::getVoid(), nextTemp()));
        } else if (t->isI64() || t->isU64()) {
            emitInst(std::make_shared<CallInst>("sph_string_buf_push_i64", std::vector<std::shared_ptr<IRValue>>{outSlot, argVal}, Type::getVoid(), nextTemp()));
        } else if (t->isInteger()) {
            std::shared_ptr<IRValue> i32Val = argVal;
            if (!t->isI32()) {
                auto c = std::make_shared<CastInst>(argVal, Type::getI32(), nextTemp());
                emitInst(c);
                i32Val = c;
            }
            emitInst(std::make_shared<CallInst>("sph_string_buf_push_i32", std::vector<std::shared_ptr<IRValue>>{outSlot, i32Val}, Type::getVoid(), nextTemp()));
        } else if (t->isFloatingPoint()) {
            std::shared_ptr<IRValue> f64Val = argVal;
            if (!t->isF64()) {
                auto c = std::make_shared<CastInst>(argVal, Type::getF64(), nextTemp());
                emitInst(c);
                f64Val = c;
            }
            emitInst(std::make_shared<CallInst>("sph_string_buf_push_f64", std::vector<std::shared_ptr<IRValue>>{outSlot, f64Val}, Type::getVoid(), nextTemp()));
        } else if (t->isPointer()) {
            auto cstr = argVal;
            if (!std::static_pointer_cast<PointerType>(t)->getPointeeType()->isU8()) {
                auto c = std::make_shared<CastInst>(argVal, PointerType::get(Type::getU8()), nextTemp());
                emitInst(c);
                cstr = c;
            }
            auto lenCall = std::make_shared<CallInst>("sph_string_len", std::vector<std::shared_ptr<IRValue>>{cstr}, Type::getI64(), nextTemp());
            emitInst(lenCall);
            emitInst(std::make_shared<CallInst>("sph_string_buf_push_str", std::vector<std::shared_ptr<IRValue>>{outSlot, cstr, lenCall}, Type::getVoid(), nextTemp()));
        } else if (t->isDynamic()) {
            auto sPtr = std::make_shared<CallInst>("sph_value_to_string", std::vector<std::shared_ptr<IRValue>>{argVal}, PointerType::get(Type::getU8()), nextTemp());
            emitInst(sPtr);
            auto lenCall = std::make_shared<CallInst>("sph_string_len", std::vector<std::shared_ptr<IRValue>>{sPtr}, Type::getI64(), nextTemp());
            emitInst(lenCall);
            emitInst(std::make_shared<CallInst>("sph_string_buf_push_str", std::vector<std::shared_ptr<IRValue>>{outSlot, sPtr, lenCall}, Type::getVoid(), nextTemp()));
        }
    };

    auto pushLiteralChunk = [&](const std::string& chunk) {
        if (chunk.empty()) return;
        auto c = ConstantString::get(chunk);
        auto l = ConstantInt::get(static_cast<int64_t>(chunk.size()), Type::getI64());
        emitInst(std::make_shared<CallInst>("sph_string_buf_push_str", std::vector<std::shared_ptr<IRValue>>{outSlot, c, l}, Type::getVoid(), nextTemp()));
    };

    if (!node.getArgs().empty()) {
        if (auto* fmtLit = dynamic_cast<StringLiteralExpr*>(node.getArgs()[0].get())) {
            const std::string& fmt = fmtLit->getValue();
            size_t argIdx = 1;
            std::string curChunk;
            for (size_t i = 0; i < fmt.size(); ++i) {
                if (fmt[i] == '{' && i + 1 < fmt.size() && fmt[i + 1] == '{') {
                    curChunk.push_back('{');
                    ++i;
                } else if (fmt[i] == '}' && i + 1 < fmt.size() && fmt[i + 1] == '}') {
                    curChunk.push_back('}');
                    ++i;
                } else if (fmt[i] == '{' && i + 1 < fmt.size() && fmt[i + 1] == '}') {
                    pushLiteralChunk(curChunk);
                    curChunk.clear();
                    if (argIdx < node.getArgs().size()) {
                        node.getArgs()[argIdx++]->accept(*this);
                        appendArg(m_lastValue);
                    }
                    ++i;
                } else {
                    curChunk.push_back(fmt[i]);
                }
            }
            pushLiteralChunk(curChunk);
        } else {
            node.getArgs()[0]->accept(*this);
            appendArg(m_lastValue);
            for (size_t i = 1; i < node.getArgs().size(); ++i) {
                node.getArgs()[i]->accept(*this);
                appendArg(m_lastValue);
            }
        }
    }

    trackTempDrop(outSlot, Type::getStringBuf());
    m_lastValue = outSlot;
}

void IRGenerator::visit(CallExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    std::string callee = node.getCallee();

    auto wrapCStrToSlice = [&](std::shared_ptr<IRValue> cstrPtr) -> std::shared_ptr<IRValue> {
        auto lenCall = std::make_shared<CallInst>("sph_string_len", std::vector<std::shared_ptr<IRValue>>{cstrPtr}, Type::getI64(), nextTemp());
        emitInst(lenCall);
        return makeStringSlice(cstrPtr, lenCall);
    };

    if (callee == "format") {
        emitFormatCall(node);
        return;
    }
    if (callee == "StringBuf::new") {
        auto outSlot = std::make_shared<AllocaInst>(Type::getStringBuf(), nextTemp());
        emitInst(outSlot);
        emitInst(std::make_shared<CallInst>("sph_string_buf_init", std::vector<std::shared_ptr<IRValue>>{outSlot}, Type::getVoid(), nextTemp()));
        trackTempDrop(outSlot, Type::getStringBuf());
        m_lastValue = outSlot;
        return;
    }
    if (callee == "StringBuf::with_capacity") {
        node.getArgs()[0]->accept(*this);
        auto capVal = m_lastValue;
        if (capVal && !capVal->getType()->isI64()) {
            auto c = std::make_shared<CastInst>(capVal, Type::getI64(), nextTemp());
            emitInst(c);
            capVal = c;
        }
        auto outSlot = std::make_shared<AllocaInst>(Type::getStringBuf(), nextTemp());
        emitInst(outSlot);
        emitInst(std::make_shared<CallInst>("sph_string_buf_init_with_cap", std::vector<std::shared_ptr<IRValue>>{outSlot, capVal}, Type::getVoid(), nextTemp()));
        trackTempDrop(outSlot, Type::getStringBuf());
        m_lastValue = outSlot;
        return;
    }
    if (callee == "StringBuf::from") {
        node.getArgs()[0]->accept(*this);
        auto sVal = m_lastValue;
        auto p = extractStringPtr(sVal);
        auto l = extractStringLen(sVal);
        auto outSlot = std::make_shared<AllocaInst>(Type::getStringBuf(), nextTemp());
        emitInst(outSlot);
        emitInst(std::make_shared<CallInst>("sph_string_buf_from_str", std::vector<std::shared_ptr<IRValue>>{outSlot, p, l}, Type::getVoid(), nextTemp()));
        trackTempDrop(outSlot, Type::getStringBuf());
        m_lastValue = outSlot;
        return;
    }
    if (callee == "FmtBuf::new" || callee == "fmt_buf") {
        auto outSlot = std::make_shared<AllocaInst>(Type::getFmtBuf(), nextTemp());
        emitInst(outSlot);
        auto lenField = std::make_shared<GetFieldPtrInst>(outSlot, 1, 512, Type::getI64(), nextTemp());
        emitInst(lenField);
        emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getI64()), lenField));
        auto bufArrType = ArrayType::get(Type::getU8(), 512);
        auto bufField = std::make_shared<GetFieldPtrInst>(outSlot, 0, 0, bufArrType, nextTemp());
        emitInst(bufField);
        auto firstByte = std::make_shared<GetElementPtrInst>(bufField, ConstantInt::get(0, Type::getI32()), 1, Type::getU8(), nextTemp());
        emitInst(firstByte);
        emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getU8()), firstByte));
        m_lastValue = outSlot;
        return;
    }
    if (callee == "str_as_ptr") {
        node.getArgs()[0]->accept(*this);
        auto arg = m_lastValue;
        if (arg->getType()->isString()) {
            m_lastValue = extractStringPtr(arg);
        } else if (arg->getType()->isStringBuf()) {
            auto c = std::make_shared<CallInst>("sph_string_buf_cstr", std::vector<std::shared_ptr<IRValue>>{arg}, PointerType::get(Type::getU8()), nextTemp());
            emitInst(c);
            m_lastValue = c;
        } else if (arg->getType()->isFmtBuf()) {
            auto bf = std::make_shared<GetFieldPtrInst>(arg, 0, 0, ArrayType::get(Type::getU8(), 512), nextTemp());
            emitInst(bf);
            auto p = std::make_shared<CastInst>(bf, PointerType::get(Type::getU8()), nextTemp());
            emitInst(p);
            m_lastValue = p;
        } else {
            m_lastValue = arg;
        }
        return;
    }
    if (callee == "str_as_bytes") {
        node.getArgs()[0]->accept(*this);
        auto arg = m_lastValue;
        std::shared_ptr<IRValue> ptrVal;
        std::shared_ptr<IRValue> lenVal;
        if (arg->getType()->isString()) {
            ptrVal = extractStringPtr(arg);
            lenVal = extractStringLen(arg);
        } else if (arg->getType()->isStringBuf()) {
            auto pf = std::make_shared<GetFieldPtrInst>(arg, 0, 0, PointerType::get(Type::getU8()), nextTemp());
            emitInst(pf);
            auto ldPtr = std::make_shared<LoadInst>(PointerType::get(Type::getU8()), pf, nextTemp());
            emitInst(ldPtr);
            ptrVal = ldPtr;
            auto lf = std::make_shared<GetFieldPtrInst>(arg, 1, 8, Type::getI64(), nextTemp());
            emitInst(lf);
            auto ldLen = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(ldLen);
            lenVal = ldLen;
        } else {
            auto bf = std::make_shared<GetFieldPtrInst>(arg, 0, 0, ArrayType::get(Type::getU8(), 512), nextTemp());
            emitInst(bf);
            auto castPtr = std::make_shared<CastInst>(bf, PointerType::get(Type::getU8()), nextTemp());
            emitInst(castPtr);
            ptrVal = castPtr;
            auto lf = std::make_shared<GetFieldPtrInst>(arg, 1, 512, Type::getI64(), nextTemp());
            emitInst(lf);
            auto ldLen = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(ldLen);
            lenVal = ldLen;
        }
        auto len32 = std::make_shared<CastInst>(lenVal, Type::getI32(), nextTemp());
        emitInst(len32);
        auto sliceType = SliceType::get(Type::getU8());
        auto sliceSlot = std::make_shared<AllocaInst>(sliceType, nextTemp());
        emitInst(sliceSlot);
        auto pField = std::make_shared<GetFieldPtrInst>(sliceSlot, 0, 0, PointerType::get(Type::getU8()), nextTemp());
        emitInst(pField);
        emitInst(std::make_shared<StoreInst>(ptrVal, pField));
        auto lField = std::make_shared<GetFieldPtrInst>(sliceSlot, 1, 8, Type::getI32(), nextTemp());
        emitInst(lField);
        emitInst(std::make_shared<StoreInst>(len32, lField));
        m_lastValue = sliceSlot;
        return;
    }
    if (callee == "str_from_cstr" || callee == "String::from_cstr") {
        node.getArgs()[0]->accept(*this);
        auto cstrPtr = m_lastValue;
        m_lastValue = wrapCStrToSlice(cstrPtr);
        return;
    }
    if (callee == "str_from_bytes" || callee == "String::from_bytes") {
        node.getArgs()[0]->accept(*this);
        auto sliceVal = m_lastValue;
        auto pField = std::make_shared<GetFieldPtrInst>(sliceVal, 0, 0, PointerType::get(Type::getU8()), nextTemp());
        emitInst(pField);
        auto ptrVal = std::make_shared<LoadInst>(PointerType::get(Type::getU8()), pField, nextTemp());
        emitInst(ptrVal);
        auto lField = std::make_shared<GetFieldPtrInst>(sliceVal, 1, 8, Type::getI32(), nextTemp());
        emitInst(lField);
        auto len32 = std::make_shared<LoadInst>(Type::getI32(), lField, nextTemp());
        emitInst(len32);
        auto len64 = std::make_shared<CastInst>(len32, Type::getI64(), nextTemp());
        emitInst(len64);
        m_lastValue = makeStringSlice(ptrVal, len64);
        return;
    }
    if (callee == "str_from_raw" || callee == "String::from_raw") {
        node.getArgs()[0]->accept(*this);
        auto ptrVal = m_lastValue;
        node.getArgs()[1]->accept(*this);
        auto lenVal = m_lastValue;
        if (lenVal && !lenVal->getType()->isI64()) {
            auto c = std::make_shared<CastInst>(lenVal, Type::getI64(), nextTemp());
            emitInst(c);
            lenVal = c;
        }
        m_lastValue = makeStringSlice(ptrVal, lenVal);
        return;
    }

    if (callee == "var_dump") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (!val->getType()->isDynamic()) {
                val = boxToDynamic(val);
            }
            auto callInst = std::make_shared<CallInst>("sph_var_dump",
                                                       std::vector<std::shared_ptr<IRValue>>{val},
                                                       Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "intval" || callee == "as_i32") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (val->getType()->isDynamic()) {
                val = unboxFromDynamic(val, Type::getI32());
            } else if (!val->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(val, Type::getI32(), nextTemp());
                emitInst(c);
                val = c;
            }
            m_lastValue = val;
            return;
        }
    }

    if (callee == "as_i64") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (val->getType()->isDynamic()) {
                val = unboxFromDynamic(val, Type::getI64());
            } else if (!val->getType()->isI64()) {
                auto c = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                emitInst(c);
                val = c;
            }
            m_lastValue = val;
            return;
        }
    }

    if (callee == "floatval" || callee == "as_f64") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (val->getType()->isDynamic()) {
                val = unboxFromDynamic(val, Type::getF64());
            } else if (!val->getType()->isF64()) {
                auto c = std::make_shared<CastInst>(val, Type::getF64(), nextTemp());
                emitInst(c);
                val = c;
            }
            m_lastValue = val;
            return;
        }
    }

    if (callee == "as_f32") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (val->getType()->isDynamic()) {
                val = unboxFromDynamic(val, Type::getF32());
            } else if (!val->getType()->isF32()) {
                auto c = std::make_shared<CastInst>(val, Type::getF32(), nextTemp());
                emitInst(c);
                val = c;
            }
            m_lastValue = val;
            return;
        }
    }

    if (callee == "strval" || callee == "as_string") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (val->getType()->isDynamic()) {
                val = unboxFromDynamic(val, Type::getString());
            }
            m_lastValue = val;
            return;
        }
    }

    if (callee == "boolval" || callee == "as_bool") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (val->getType()->isDynamic()) {
                val = unboxFromDynamic(val, Type::getBool());
            }
            m_lastValue = val;
            return;
        }
    }

    if (callee == "count") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (val->getType()->isArray()) {
                auto arrType = std::static_pointer_cast<ArrayType>(val->getType());
                m_lastValue = ConstantInt::get(static_cast<int64_t>(arrType->getSize()), Type::getI64());
                return;
            }
            if (val->getType()->isSlice()) {
                auto lenField = std::make_shared<GetFieldPtrInst>(val, 1, 8, Type::getI32(), nextTemp());
                emitInst(lenField);
                auto lenVal = std::make_shared<LoadInst>(Type::getI32(), lenField, nextTemp());
                emitInst(lenVal);
                auto castInst = std::make_shared<CastInst>(lenVal, Type::getI64(), nextTemp());
                emitInst(castInst);
                m_lastValue = castInst;
                return;
            }
            if (!val->getType()->isDynamic()) {
                val = boxToDynamic(val);
            }
            auto callInst = std::make_shared<CallInst>("sph_array_count",
                                                       std::vector<std::shared_ptr<IRValue>>{val},
                                                       Type::getI64(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "is_array" || callee == "is_string" || callee == "is_int" ||
        callee == "is_float" || callee == "is_bool" || callee == "is_null" ||
        callee == "is_object") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (!val->getType()->isDynamic()) {
                val = boxToDynamic(val);
            }
            std::string c_fn = "sph_" + callee;
            auto callInst = std::make_shared<CallInst>(c_fn,
                                                       std::vector<std::shared_ptr<IRValue>>{val},
                                                       Type::getBool(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "get_class") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (!val->getType()->isDynamic()) {
                val = boxToDynamic(val);
            }
            auto callInst = std::make_shared<CallInst>("sph_object_get_class",
                                                       std::vector<std::shared_ptr<IRValue>>{val},
                                                       PointerType::get(Type::getU8()), nextTemp());
            emitInst(callInst);
            m_lastValue = wrapCStrToSlice(callInst);
            return;
        }
    }

    if (callee == "property_exists") {
        if (node.getArgs().size() == 2) {
            node.getArgs()[0]->accept(*this);
            auto objVal = m_lastValue;
            if (!objVal->getType()->isDynamic()) {
                objVal = boxToDynamic(objVal);
            }
            node.getArgs()[1]->accept(*this);
            auto propVal = m_lastValue;
            if (propVal && propVal->getType()->isString()) {
                propVal = extractStringPtr(propVal);
            }
            auto callInst = std::make_shared<CallInst>("sph_property_exists",
                                                       std::vector<std::shared_ptr<IRValue>>{objVal, propVal},
                                                       Type::getBool(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "array_push") {
        if (node.getArgs().size() == 2) {
            node.getArgs()[0]->accept(*this);
            auto arrVal = m_lastValue;
            if (!arrVal->getType()->isDynamic()) {
                arrVal = boxToDynamic(arrVal);
            }
            node.getArgs()[1]->accept(*this);
            auto elemVal = m_lastValue;
            if (!elemVal->getType()->isDynamic()) {
                elemVal = boxToDynamic(elemVal);
            }
            auto callInst = std::make_shared<CallInst>("sph_array_push",
                                                       std::vector<std::shared_ptr<IRValue>>{arrVal, elemVal},
                                                       Type::getI64(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "array_pop" || callee == "array_shift" ||
        callee == "array_keys" || callee == "array_values") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto arrVal = m_lastValue;
            if (!arrVal->getType()->isDynamic()) {
                arrVal = boxToDynamic(arrVal);
            }
            std::string c_fn = "sph_" + callee;
            auto callInst = std::make_shared<CallInst>(c_fn,
                                                       std::vector<std::shared_ptr<IRValue>>{arrVal},
                                                       Type::getDynamic(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "in_array") {
        if (node.getArgs().size() == 2) {
            node.getArgs()[0]->accept(*this);
            auto needleVal = m_lastValue;
            if (!needleVal->getType()->isDynamic()) {
                needleVal = boxToDynamic(needleVal);
            }
            node.getArgs()[1]->accept(*this);
            auto haystackVal = m_lastValue;
            if (!haystackVal->getType()->isDynamic()) {
                haystackVal = boxToDynamic(haystackVal);
            }
            auto callInst = std::make_shared<CallInst>("sph_in_array",
                                                       std::vector<std::shared_ptr<IRValue>>{needleVal, haystackVal},
                                                       Type::getBool(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "array_key_exists") {
        if (node.getArgs().size() == 2) {
            node.getArgs()[0]->accept(*this);
            auto kVal = m_lastValue;
            if (!kVal->getType()->isDynamic()) {
                kVal = boxToDynamic(kVal);
            }
            node.getArgs()[1]->accept(*this);
            auto aVal = m_lastValue;
            if (!aVal->getType()->isDynamic()) {
                aVal = boxToDynamic(aVal);
            }
            auto callInst = std::make_shared<CallInst>("sph_array_key_exists",
                                                       std::vector<std::shared_ptr<IRValue>>{kVal, aVal},
                                                       Type::getBool(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "strlen") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto strVal = m_lastValue;
            if (strVal->getType()->isString()) {
                m_lastValue = extractStringLen(strVal);
                return;
            }
            if (strVal->getType()->isStringBuf()) {
                auto lf = std::make_shared<GetFieldPtrInst>(strVal, 1, 8, Type::getI64(), nextTemp());
                emitInst(lf);
                auto ld = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
                emitInst(ld);
                m_lastValue = ld;
                return;
            }
            if (strVal->getType()->isFmtBuf()) {
                auto lf = std::make_shared<GetFieldPtrInst>(strVal, 1, 512, Type::getI64(), nextTemp());
                emitInst(lf);
                auto ld = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
                emitInst(ld);
                m_lastValue = ld;
                return;
            }
            if (!strVal->getType()->isDynamic()) {
                strVal = boxToDynamic(strVal);
            }
            auto callInst = std::make_shared<CallInst>("sph_php_strlen",
                                                       std::vector<std::shared_ptr<IRValue>>{strVal},
                                                       Type::getI64(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "substr") {
        if (node.getArgs().size() >= 2) {
            node.getArgs()[0]->accept(*this);
            auto strVal = m_lastValue;
            if (!strVal->getType()->isDynamic()) {
                strVal = boxToDynamic(strVal);
            }
            node.getArgs()[1]->accept(*this);
            auto startVal = m_lastValue;
            if (startVal->getType()->isDynamic()) {
                startVal = unboxFromDynamic(startVal, Type::getI64());
            } else if (startVal->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(startVal, Type::getI64(), nextTemp());
                emitInst(c);
                startVal = c;
            }
            std::shared_ptr<IRValue> lenVal;
            if (node.getArgs().size() >= 3) {
                node.getArgs()[2]->accept(*this);
                lenVal = m_lastValue;
                if (lenVal->getType()->isDynamic()) {
                    lenVal = unboxFromDynamic(lenVal, Type::getI64());
                } else if (lenVal->getType()->isI32()) {
                    auto c = std::make_shared<CastInst>(lenVal, Type::getI64(), nextTemp());
                    emitInst(c);
                    lenVal = c;
                }
            } else {
                lenVal = ConstantInt::get(999999999, Type::getI64());
            }
            auto callInst = std::make_shared<CallInst>("sph_php_substr",
                                                       std::vector<std::shared_ptr<IRValue>>{strVal, startVal, lenVal},
                                                       PointerType::get(Type::getU8()), nextTemp());
            emitInst(callInst);
            m_lastValue = wrapCStrToSlice(callInst);
            return;
        }
    }

    if (callee == "strpos") {
        if (node.getArgs().size() == 2) {
            node.getArgs()[0]->accept(*this);
            auto hVal = m_lastValue;
            if (!hVal->getType()->isDynamic()) {
                hVal = boxToDynamic(hVal);
            }
            node.getArgs()[1]->accept(*this);
            auto nVal = m_lastValue;
            if (!nVal->getType()->isDynamic()) {
                nVal = boxToDynamic(nVal);
            }
            auto callInst = std::make_shared<CallInst>("sph_php_strpos",
                                                       std::vector<std::shared_ptr<IRValue>>{hVal, nVal},
                                                       Type::getI64(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "explode") {
        if (node.getArgs().size() == 2) {
            node.getArgs()[0]->accept(*this);
            auto dVal = m_lastValue;
            if (!dVal->getType()->isDynamic()) {
                dVal = boxToDynamic(dVal);
            }
            node.getArgs()[1]->accept(*this);
            auto sVal = m_lastValue;
            if (!sVal->getType()->isDynamic()) {
                sVal = boxToDynamic(sVal);
            }
            auto callInst = std::make_shared<CallInst>("sph_php_explode",
                                                       std::vector<std::shared_ptr<IRValue>>{dVal, sVal},
                                                       Type::getDynamic(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "implode") {
        if (node.getArgs().size() == 2) {
            node.getArgs()[0]->accept(*this);
            auto gVal = m_lastValue;
            if (!gVal->getType()->isDynamic()) {
                gVal = boxToDynamic(gVal);
            }
            node.getArgs()[1]->accept(*this);
            auto aVal = m_lastValue;
            if (!aVal->getType()->isDynamic()) {
                aVal = boxToDynamic(aVal);
            }
            auto callInst = std::make_shared<CallInst>("sph_php_implode",
                                                       std::vector<std::shared_ptr<IRValue>>{gVal, aVal},
                                                       PointerType::get(Type::getU8()), nextTemp());
            emitInst(callInst);
            m_lastValue = wrapCStrToSlice(callInst);
            return;
        }
    }

    if (callee == "curl_init") {
        std::shared_ptr<IRValue> urlVal = ConstantInt::get(0, Type::getI64());
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            urlVal = m_lastValue;
            if (urlVal && urlVal->getType()->isString()) {
                urlVal = extractStringPtr(urlVal);
            }
        }
        auto callInst = std::make_shared<CallInst>("sph_curl_init",
                                                   std::vector<std::shared_ptr<IRValue>>{urlVal},
                                                   Type::getDynamic(), nextTemp());
        emitInst(callInst);
        m_lastValue = callInst;
        return;
    }

    if (callee == "curl_setopt") {
        if (node.getArgs().size() == 3) {
            node.getArgs()[0]->accept(*this);
            auto chVal = m_lastValue;
            node.getArgs()[1]->accept(*this);
            auto optVal = m_lastValue;
            node.getArgs()[2]->accept(*this);
            auto valVal = m_lastValue;
            if (!valVal->getType()->isDynamic()) {
                valVal = boxToDynamic(valVal);
            }
            auto callInst = std::make_shared<CallInst>("sph_curl_setopt",
                                                       std::vector<std::shared_ptr<IRValue>>{chVal, optVal, valVal},
                                                       Type::getBool(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "curl_exec") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto chVal = m_lastValue;
            auto callInst = std::make_shared<CallInst>("sph_curl_exec",
                                                       std::vector<std::shared_ptr<IRValue>>{chVal},
                                                       Type::getDynamic(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "curl_getinfo") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto chVal = m_lastValue;
            std::shared_ptr<IRValue> optVal = ConstantInt::get(0, Type::getI32());
            if (node.getArgs().size() >= 2) {
                node.getArgs()[1]->accept(*this);
                optVal = m_lastValue;
            }
            auto callInst = std::make_shared<CallInst>("sph_curl_getinfo",
                                                       std::vector<std::shared_ptr<IRValue>>{chVal, optVal},
                                                       Type::getDynamic(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "curl_close") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto chVal = m_lastValue;
            auto callInst = std::make_shared<CallInst>("sph_curl_close",
                                                       std::vector<std::shared_ptr<IRValue>>{chVal},
                                                       Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "file_get_contents") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto pathVal = m_lastValue;
            if (pathVal && pathVal->getType()->isString()) {
                pathVal = extractStringPtr(pathVal);
            }
            auto callInst = std::make_shared<CallInst>("sph_file_read",
                                                       std::vector<std::shared_ptr<IRValue>>{pathVal},
                                                       PointerType::get(Type::getU8()), nextTemp());
            emitInst(callInst);
            m_lastValue = wrapCStrToSlice(callInst);
            return;
        }
    }

    if (callee == "Some" || callee == "Option::some") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            consumeTempDrop(val);
            if (auto* argVar = dynamic_cast<VariableExpr*>(node.getArgs()[0].get())) {
                if (val && val->getType()->isMoveOnly()) {
                    markVarMoved(argVar->getName());
                }
            }
            auto optType = (node.getInferredType() && node.getInferredType()->isOption())
                ? std::static_pointer_cast<OptionType>(node.getInferredType())
                : OptionType::get(val ? val->getType() : Type::getVoid());
            auto allocaInst = std::make_shared<AllocaInst>(optType, nextTemp());
            emitInst(allocaInst);
            auto tagPtr = std::make_shared<GetFieldPtrInst>(allocaInst, 0, 0, Type::getU8(), nextTemp());
            emitInst(tagPtr);
            emitInst(std::make_shared<StoreInst>(ConstantInt::get(1, Type::getU8()), tagPtr));
            if (optType->getValueType() && !optType->getValueType()->isVoid() && val) {
                auto payPtr = std::make_shared<GetFieldPtrInst>(allocaInst, 1, optType->getPayloadOffset(), optType->getValueType(), nextTemp());
                emitInst(payPtr);
                if (isValueAggregate(optType->getValueType()) || optType->getValueType()->isClass()) {
                    emitAggregateCopy(payPtr, val, optType->getValueType());
                } else {
                    if (optType->getValueType()->isI64() && val->getType()->isI32()) {
                        auto cast = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                        emitInst(cast);
                        val = cast;
                    }
                    emitInst(std::make_shared<StoreInst>(val, payPtr));
                }
            }
            if (optType->needsDrop()) trackTempDrop(allocaInst, optType);
            m_lastValue = allocaInst;
            return;
        }
    }
    if (callee == "None" || callee == "Option::none") {
        auto optType = (node.getInferredType() && node.getInferredType()->isOption())
            ? node.getInferredType() : OptionType::get(Type::getVoid());
        auto allocaInst = std::make_shared<AllocaInst>(optType, nextTemp());
        emitInst(allocaInst);
        auto tagPtr = std::make_shared<GetFieldPtrInst>(allocaInst, 0, 0, Type::getU8(), nextTemp());
        emitInst(tagPtr);
        emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getU8()), tagPtr));
        m_lastValue = allocaInst;
        return;
    }
    if (callee == "Ok" || callee == "Result::ok") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            consumeTempDrop(val);
            if (auto* argVar = dynamic_cast<VariableExpr*>(node.getArgs()[0].get())) {
                if (val && val->getType()->isMoveOnly()) {
                    markVarMoved(argVar->getName());
                }
            }
            auto resType = (node.getInferredType() && node.getInferredType()->isResult())
                ? std::static_pointer_cast<ResultType>(node.getInferredType())
                : ResultType::get(val ? val->getType() : Type::getVoid(), Type::getString());
            auto allocaInst = std::make_shared<AllocaInst>(resType, nextTemp());
            emitInst(allocaInst);
            auto tagPtr = std::make_shared<GetFieldPtrInst>(allocaInst, 0, 0, Type::getU8(), nextTemp());
            emitInst(tagPtr);
            emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getU8()), tagPtr));
            auto okType = (resType->getOkType() && !resType->getOkType()->isVoid())
                ? resType->getOkType() : (val ? val->getType() : Type::getVoid());
            if (okType && !okType->isVoid() && val) {
                auto payPtr = std::make_shared<GetFieldPtrInst>(allocaInst, 1, resType->getPayloadOffset(), okType, nextTemp());
                emitInst(payPtr);
                if (isValueAggregate(okType) || okType->isClass()) {
                    emitAggregateCopy(payPtr, val, okType);
                } else {
                    if (okType->isI64() && val->getType()->isI32()) {
                        auto cast = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                        emitInst(cast);
                        val = cast;
                    }
                    emitInst(std::make_shared<StoreInst>(val, payPtr));
                }
            }
            if (resType->needsDrop()) trackTempDrop(allocaInst, resType);
            m_lastValue = allocaInst;
            return;
        }
    }
    if (callee == "Err" || callee == "Result::err") {
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            consumeTempDrop(val);
            if (auto* argVar = dynamic_cast<VariableExpr*>(node.getArgs()[0].get())) {
                if (val && val->getType()->isMoveOnly()) {
                    markVarMoved(argVar->getName());
                }
            }
            auto resType = (node.getInferredType() && node.getInferredType()->isResult())
                ? std::static_pointer_cast<ResultType>(node.getInferredType())
                : ResultType::get(Type::getVoid(), val ? val->getType() : Type::getString());
            auto allocaInst = std::make_shared<AllocaInst>(resType, nextTemp());
            emitInst(allocaInst);
            auto tagPtr = std::make_shared<GetFieldPtrInst>(allocaInst, 0, 0, Type::getU8(), nextTemp());
            emitInst(tagPtr);
            emitInst(std::make_shared<StoreInst>(ConstantInt::get(1, Type::getU8()), tagPtr));
            auto errType = (resType->getErrType() && !resType->getErrType()->isVoid())
                ? resType->getErrType() : (val ? val->getType() : Type::getVoid());
            if (errType && !errType->isVoid() && val) {
                auto payPtr = std::make_shared<GetFieldPtrInst>(allocaInst, 1, resType->getPayloadOffset(), errType, nextTemp());
                emitInst(payPtr);
                if (isValueAggregate(errType) || errType->isClass()) {
                    emitAggregateCopy(payPtr, val, errType);
                } else {
                    if (errType->isI64() && val->getType()->isI32()) {
                        auto cast = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                        emitInst(cast);
                        val = cast;
                    }
                    emitInst(std::make_shared<StoreInst>(val, payPtr));
                }
            }
            if (resType->needsDrop()) trackTempDrop(allocaInst, resType);
            m_lastValue = allocaInst;
            return;
        }
    }

    if (callee == "println" && node.getArgs().size() == 1) {
        node.getArgs()[0]->accept(*this);
        auto arg0 = m_lastValue;
        if (arg0 && arg0->getType()->isString()) {
            auto p = extractStringPtr(arg0);
            auto l = extractStringLen(arg0);
            auto callInst = std::make_shared<CallInst>("sph_println_str_slice",
                std::vector<std::shared_ptr<IRValue>>{p, l}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (arg0 && arg0->getType()->isStringBuf()) {
            auto pf = std::make_shared<GetFieldPtrInst>(arg0, 0, 0, PointerType::get(Type::getU8()), nextTemp());
            emitInst(pf);
            auto p = std::make_shared<LoadInst>(PointerType::get(Type::getU8()), pf, nextTemp());
            emitInst(p);
            auto lf = std::make_shared<GetFieldPtrInst>(arg0, 1, 8, Type::getI64(), nextTemp());
            emitInst(lf);
            auto l = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(l);
            auto callInst = std::make_shared<CallInst>("sph_println_str_slice",
                std::vector<std::shared_ptr<IRValue>>{p, l}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (arg0 && arg0->getType()->isFmtBuf()) {
            auto bf = std::make_shared<GetFieldPtrInst>(arg0, 0, 0, ArrayType::get(Type::getU8(), 512), nextTemp());
            emitInst(bf);
            auto p = std::make_shared<CastInst>(bf, PointerType::get(Type::getU8()), nextTemp());
            emitInst(p);
            auto lf = std::make_shared<GetFieldPtrInst>(arg0, 1, 512, Type::getI64(), nextTemp());
            emitInst(lf);
            auto l = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(l);
            auto callInst = std::make_shared<CallInst>("sph_println_str_slice",
                std::vector<std::shared_ptr<IRValue>>{p, l}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        auto retType = node.getInferredType() ? node.getInferredType() : Type::getVoid();
        auto callInst = std::make_shared<CallInst>(callee, std::vector<std::shared_ptr<IRValue>>{arg0}, retType, nextTemp());
        emitInst(callInst);
        m_lastValue = callInst;
        return;
    }

    auto it = m_functionParamTypes.find(node.getCallee());
    auto byRefIt = m_functionParamByRef.find(node.getCallee());
    std::vector<std::shared_ptr<IRValue>> args;
    for (size_t i = 0; i < node.getArgs().size(); ++i) {
        bool isByRef = (byRefIt != m_functionParamByRef.end() && i < byRefIt->second.size() && byRefIt->second[i]);
        if (isByRef) {
            if (auto* varExpr = dynamic_cast<VariableExpr*>(node.getArgs()[i].get())) {
                auto slot = getVariable(varExpr->getName());
                if (!slot) {
                    auto allocaInst = std::make_shared<AllocaInst>(Type::getDynamic(), "%var_" + varExpr->getName());
                    emitInst(allocaInst);
                    setVariable(varExpr->getName(), allocaInst);
                    slot = allocaInst;
                }
                if (slot->isInstruction() && static_cast<const IRInstruction*>(slot.get())->getOpcode() == IROpcode::Alloca) {
                    auto addrInst = std::make_shared<AddressOfInst>(slot, PointerType::get(slot->getType()), nextTemp());
                    emitInst(addrInst);
                    args.push_back(addrInst);
                } else {
                    args.push_back(slot);
                }
                continue;
            } else if (dynamic_cast<MemberAccessExpr*>(node.getArgs()[i].get()) ||
                       dynamic_cast<IndexExpr*>(node.getArgs()[i].get()) ||
                       (dynamic_cast<UnaryExpr*>(node.getArgs()[i].get()) &&
                        static_cast<UnaryExpr*>(node.getArgs()[i].get())->getOp() == UnaryOp::Deref)) {
                args.push_back(emitLValueAddress(*node.getArgs()[i]));
                continue;
            }
        }
        node.getArgs()[i]->accept(*this);
        auto argVal = m_lastValue;
        if (it != m_functionParamTypes.end() && i < it->second.size()) {
            const auto& paramType = it->second[i];
            if (paramType && paramType->isInterface() && argVal && argVal->getType()->isClass()) {
                argVal = coerceToInterface(argVal, paramType);
            } else if (paramType && paramType->isClosure() && argVal && argVal->getType()->isFunction()) {
                argVal = coerceToClosure(argVal, std::static_pointer_cast<ClosureType>(paramType));
            } else if (paramType && argVal && !paramType->isEqual(*argVal->getType()) &&
                       ((paramType->isOption() && argVal->getType()->isOption()) ||
                        (paramType->isResult() && argVal->getType()->isResult()))) {
                auto coercedSlot = std::make_shared<AllocaInst>(paramType, nextTemp());
                emitInst(coercedSlot);
                emitAggregateCopy(coercedSlot, argVal, paramType);
                argVal = coercedSlot;
            } else if (paramType && paramType->isDynamic() && argVal && !argVal->getType()->isDynamic()) {
                argVal = boxToDynamic(argVal);
            } else if (paramType && !paramType->isDynamic() && argVal && argVal->getType()->isDynamic()) {
                argVal = unboxFromDynamic(argVal, paramType);
            } else if (paramType && paramType->isI64() && argVal && argVal->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(argVal, Type::getI64(), nextTemp());
                emitInst(c);
                argVal = c;
            } else if (paramType && paramType->isF64() && argVal && (argVal->getType()->isI32() || argVal->getType()->isI64())) {
                auto c = std::make_shared<CastInst>(argVal, Type::getF64(), nextTemp());
                emitInst(c);
                argVal = c;
            }
        }
        consumeTempDrop(argVal);
        if (auto* varExpr = dynamic_cast<VariableExpr*>(node.getArgs()[i].get())) {
            bool isMoveParam = (it != m_functionParamTypes.end() && i < it->second.size() &&
                                it->second[i] && it->second[i]->isMoveOnly());
            if ((argVal && argVal->getType()->isMoveOnly()) || isMoveParam) {
                markVarMoved(varExpr->getName());
            }
        }
        args.push_back(argVal);
    }

    std::shared_ptr<Type> retType = node.getInferredType();
    if (!retType) retType = Type::getVoid();

    if (callee == "f32x4" || callee == "i32x4" || callee == "f64x2" || callee == "i64x2") {
        auto vecType = (callee == "f32x4") ? Type::getF32x4() :
                       (callee == "i32x4") ? Type::getI32x4() :
                       (callee == "f64x2") ? Type::getF64x2() : Type::getI64x2();
        auto allocaInst = std::make_shared<AllocaInst>(vecType, nextTemp());
        emitInst(allocaInst);
        size_t count = vecType->getMembers().size();
        for (size_t i = 0; i < count; ++i) {
            const auto& m = vecType->getMembers()[i];
            auto fieldPtr = std::make_shared<GetFieldPtrInst>(allocaInst, static_cast<int>(i), m.offset, m.type, nextTemp());
            emitInst(fieldPtr);
            std::shared_ptr<IRValue> val = nullptr;
            if (args.size() == count) val = args[i];
            else if (args.size() == 1) val = args[0];
            else {
                if (m.type->isFloatingPoint()) val = ConstantFloat::get(0.0, m.type);
                else val = ConstantInt::get(0, m.type);
            }
            if (val) {
                if (m.type->isF32() && val->getType() != Type::getF32()) {
                    if (val->isConstant()) {
                        val = ConstantFloat::get(std::stof(val->getName()), Type::getF32());
                    } else {
                        auto c = std::make_shared<CastInst>(val, Type::getF32(), nextTemp());
                        emitInst(c);
                        val = c;
                    }
                } else if (m.type->isF64() && val->getType() != Type::getF64()) {
                    if (val->isConstant()) {
                        val = ConstantFloat::get(std::stod(val->getName()), Type::getF64());
                    } else {
                        auto c = std::make_shared<CastInst>(val, Type::getF64(), nextTemp());
                        emitInst(c);
                        val = c;
                    }
                } else if (m.type->isI32() && val->getType() != Type::getI32()) {
                    if (val->isConstant()) {
                        val = ConstantInt::get(std::stoi(val->getName()), Type::getI32());
                    } else {
                        auto c = std::make_shared<CastInst>(val, Type::getI32(), nextTemp());
                        emitInst(c);
                        val = c;
                    }
                } else if (m.type->isI64() && val->getType() != Type::getI64()) {
                    if (val->isConstant()) {
                        val = ConstantInt::get(std::stoll(val->getName()), Type::getI64());
                    } else {
                        auto c = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                        emitInst(c);
                        val = c;
                    }
                }
            }
            emitInst(std::make_shared<StoreInst>(val, fieldPtr));
        }
        m_lastValue = allocaInst;
        return;
    }

    if (callee == "f32x4::zero" || callee == "i32x4::zero" || callee == "f64x2::zero" || callee == "i64x2::zero") {
        std::string typeName = callee.substr(0, 5);
        auto vecType = (typeName == "f32x4") ? Type::getF32x4() :
                       (typeName == "i32x4") ? Type::getI32x4() :
                       (typeName == "f64x2") ? Type::getF64x2() : Type::getI64x2();
        auto allocaInst = std::make_shared<AllocaInst>(vecType, nextTemp());
        emitInst(allocaInst);
        auto call = std::make_shared<CallInst>("sph_simd_" + typeName + "_zero",
            std::vector<std::shared_ptr<IRValue>>{allocaInst}, Type::getVoid(), nextTemp());
        emitInst(call);
        m_lastValue = allocaInst;
        return;
    }

    if (callee == "f32x4::splat" || callee == "i32x4::splat" || callee == "f64x2::splat" || callee == "i64x2::splat") {
        std::string typeName = callee.substr(0, 5);
        auto vecType = (typeName == "f32x4") ? Type::getF32x4() :
                       (typeName == "i32x4") ? Type::getI32x4() :
                       (typeName == "f64x2") ? Type::getF64x2() : Type::getI64x2();
        auto splatVal = args[0];
        if (typeName == "f32x4" && splatVal->getType() != Type::getF32()) {
            if (splatVal->isConstant()) splatVal = ConstantFloat::get(std::stof(splatVal->getName()), Type::getF32());
            else {
                auto c = std::make_shared<CastInst>(splatVal, Type::getF32(), nextTemp());
                emitInst(c);
                splatVal = c;
            }
        } else if (typeName == "f64x2" && splatVal->getType() != Type::getF64()) {
            if (splatVal->isConstant()) splatVal = ConstantFloat::get(std::stod(splatVal->getName()), Type::getF64());
            else {
                auto c = std::make_shared<CastInst>(splatVal, Type::getF64(), nextTemp());
                emitInst(c);
                splatVal = c;
            }
        } else if (typeName == "i32x4" && splatVal->getType() != Type::getI32()) {
            if (splatVal->isConstant()) splatVal = ConstantInt::get(std::stoi(splatVal->getName()), Type::getI32());
            else {
                auto c = std::make_shared<CastInst>(splatVal, Type::getI32(), nextTemp());
                emitInst(c);
                splatVal = c;
            }
        } else if (typeName == "i64x2" && splatVal->getType() != Type::getI64()) {
            if (splatVal->isConstant()) splatVal = ConstantInt::get(std::stoll(splatVal->getName()), Type::getI64());
            else {
                auto c = std::make_shared<CastInst>(splatVal, Type::getI64(), nextTemp());
                emitInst(c);
                splatVal = c;
            }
        }
        auto allocaInst = std::make_shared<AllocaInst>(vecType, nextTemp());
        emitInst(allocaInst);
        auto call = std::make_shared<CallInst>("sph_simd_" + typeName + "_splat",
            std::vector<std::shared_ptr<IRValue>>{allocaInst, splatVal}, Type::getVoid(), nextTemp());
        emitInst(call);
        m_lastValue = allocaInst;
        return;
    }

    if (callee == "f32x4::load" || callee == "i32x4::load" || callee == "f64x2::load" || callee == "i64x2::load") {
        std::string typeName = callee.substr(0, 5);
        auto vecType = (typeName == "f32x4") ? Type::getF32x4() :
                       (typeName == "i32x4") ? Type::getI32x4() :
                       (typeName == "f64x2") ? Type::getF64x2() : Type::getI64x2();
        auto allocaInst = std::make_shared<AllocaInst>(vecType, nextTemp());
        emitInst(allocaInst);
        auto call = std::make_shared<CallInst>("sph_simd_" + typeName + "_load",
            std::vector<std::shared_ptr<IRValue>>{allocaInst, args[0]}, Type::getVoid(), nextTemp());
        emitInst(call);
        m_lastValue = allocaInst;
        return;
    }

    if (callee == "f32x4::store" || callee == "i32x4::store" || callee == "f64x2::store" || callee == "i64x2::store") {
        std::string typeName = callee.substr(0, 5);
        auto call = std::make_shared<CallInst>("sph_simd_" + typeName + "_store",
            std::vector<std::shared_ptr<IRValue>>{args[0], args[1]}, Type::getVoid(), nextTemp());
        emitInst(call);
        m_lastValue = nullptr;
        return;
    }

    if (callee == "File::read") callee = "sph_file_read";
    else if (callee == "File::write") callee = "sph_file_write";
    else if (callee == "File::append") callee = "sph_file_append";
    else if (callee == "File::exists") callee = "sph_file_exists";
    else if (callee == "File::delete") callee = "sph_file_delete";
    else if (callee == "Process::exit") callee = "sph_process_exit";
    else if (callee == "Env::get") callee = "sph_env_get";
    else if (callee == "Env::set") callee = "sph_env_set";
    else if (callee == "panic") callee = "sph_panic";
    else if (callee == "Thread::spawn") callee = "sph_thread_spawn";
    else if (callee == "Thread::join") callee = "sph_thread_join";
    else if (callee == "Thread::sleep_ms") callee = "sph_thread_sleep_ms";
    else if (callee == "EventLoop::run") callee = "sph_event_loop_run";
    else if (callee == "EventLoop::yield_now") callee = "sph_event_loop_yield";
    else if (callee == "EventLoop::spawn") callee = "sph_event_loop_spawn";
    else if (callee == "Simd::has_sse") callee = "sph_simd_has_sse";
    else if (callee == "Simd::has_sse2") callee = "sph_simd_has_sse2";
    else if (callee == "Simd::has_sse3") callee = "sph_simd_has_sse3";
    else if (callee == "Simd::has_sse41") callee = "sph_simd_has_sse41";
    else if (callee == "Simd::has_avx") callee = "sph_simd_has_avx";
    else if (callee == "Simd::has_avx2") callee = "sph_simd_has_avx2";
    else if (callee == "Simd::has_neon") callee = "sph_simd_has_neon";

    if (m_asyncFunctions.count(callee)) {
        std::shared_ptr<IRValue> argVal = nullptr;
        if (!args.empty()) {
            argVal = args[0];
            if (argVal && !argVal->getType()->isI64()) {
                auto c = std::make_shared<CastInst>(argVal, Type::getI64(), nextTemp());
                emitInst(c);
                argVal = c;
            }
        } else {
            argVal = ConstantInt::get(0, Type::getI64());
        }
        auto fnPtr = ConstantGlobal::get(callee, PointerType::get(Type::getVoid()));
        auto spawnCall = std::make_shared<CallInst>("sph_event_loop_spawn", std::vector<std::shared_ptr<IRValue>>{fnPtr, argVal}, retType, nextTemp());
        emitInst(spawnCall);
        m_lastValue = spawnCall;
        return;
    }

    if (auto callableSlot = getVariable(callee); callableSlot && m_functionParamTypes.find(callee) == m_functionParamTypes.end()) {
        if (callableSlot->getType()->isClosure()) {
            auto fnPtrField = std::make_shared<GetFieldPtrInst>(callableSlot, 0, 0, PointerType::get(Type::getVoid()), nextTemp());
            emitInst(fnPtrField);
            auto fnPtrVal = std::make_shared<LoadInst>(fnPtrField, nextTemp());
            emitInst(fnPtrVal);

            auto envPtrField = std::make_shared<GetFieldPtrInst>(callableSlot, 1, 8, PointerType::get(Type::getVoid()), nextTemp());
            emitInst(envPtrField);
            auto envPtrVal = std::make_shared<LoadInst>(envPtrField, nextTemp());
            emitInst(envPtrVal);

            std::vector<std::shared_ptr<IRValue>> closureArgs;
            closureArgs.reserve(args.size() + 1);
            closureArgs.push_back(envPtrVal);
            for (auto& a : args) closureArgs.push_back(std::move(a));

            auto callInst = std::make_shared<CallInst>(fnPtrVal, std::move(closureArgs), retType, nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        } else if (callableSlot->getType()->isFunction()) {
            auto fnPtrVal = std::make_shared<LoadInst>(callableSlot, nextTemp());
            emitInst(fnPtrVal);
            auto callInst = std::make_shared<CallInst>(fnPtrVal, std::move(args), retType, nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (callee == "sph_file_read" || callee == "sph_file_write" || callee == "sph_file_append" ||
        callee == "sph_file_exists" || callee == "sph_file_delete" || callee == "sph_env_get" ||
        callee == "sph_env_set" || callee == "sph_panic") {
        for (auto& a : args) {
            if (a && a->getType()->isString()) {
                a = extractStringPtr(a);
            }
        }
        if (callee == "sph_file_read" || callee == "sph_env_get") {
            auto cstrCall = std::make_shared<CallInst>(callee, std::move(args), PointerType::get(Type::getU8()), nextTemp());
            emitInst(cstrCall);
            m_lastValue = wrapCStrToSlice(cstrCall);
            return;
        }
    }

    if (m_externFunctions.count(callee)) {
        for (auto& a : args) {
            if (a && a->getType()->isString()) {
                a = extractStringPtr(a);
            }
        }
        if (retType->isString()) {
            auto cstrCall = std::make_shared<CallInst>(callee, std::move(args), PointerType::get(Type::getU8()), nextTemp());
            emitInst(cstrCall);
            m_lastValue = wrapCStrToSlice(cstrCall);
            return;
        }
    }

    auto callInst = std::make_shared<CallInst>(callee, std::move(args), retType, nextTemp());
    emitInst(callInst);
    if (retType && retType->needsDrop()) {
        trackTempDrop(callInst, retType);
    }
    m_lastValue = callInst;
}

void IRGenerator::visit(ClassDecl& node) {
    if (node.isGeneric()) return;
    auto classType = std::static_pointer_cast<ClassType>(m_types[node.getName()]);
    for (auto& method : node.getMethods()) {
        if (method->isGeneric()) continue;
        m_tempCounter = 0;
        auto returnType = resolveType(method->getReturnType());
        std::vector<std::shared_ptr<IRParameter>> params;

        // First parameter is 'this'
        params.push_back(std::make_shared<IRParameter>(classType, "%this", 0));

        // Method parameters
        for (size_t i = 0; i < method->getParams().size(); ++i) {
            const auto& p = method->getParams()[i];
            auto pType = resolveType(p.type);
            params.push_back(std::make_shared<IRParameter>(pType, "%arg_" + p.name, i + 1));
        }

        std::string mangledName = node.getName() + "_" + method->getName();
        auto irFn = std::make_unique<IRFunction>(mangledName, returnType, params);
        irFn->setLocation(method->getSpan().start);
        m_currentFunction = irFn.get();
        m_module->addFunction(std::move(irFn));

        m_currentBlock = m_currentFunction->createBlock("entry");
        m_cleanupScopes.clear();
        m_pendingTempDrops.clear();
        pushScope();

        // 'this' and '$this' are stored as the parameter pointer
        setVariable("this", params[0]);
        setVariable("$this", params[0]);

        for (size_t i = 0; i < method->getParams().size(); ++i) {
            const auto& param = params[i + 1];
            const std::string& origName = method->getParams()[i].name;

            if (param->getType()->isRc()) {
                auto allocaInst = std::make_shared<AllocaInst>(param->getType(), "%var_" + origName);
                emitInst(allocaInst);
                emitInst(std::make_shared<RcRetainInst>(param));
                emitInst(std::make_shared<StoreInst>(param, allocaInst));
                setVariable(origName, allocaInst);
                registerCleanupVar(origName, allocaInst, param->getType());
            } else if (param->getType()->isArc()) {
                auto allocaInst = std::make_shared<AllocaInst>(param->getType(), "%var_" + origName);
                emitInst(allocaInst);
                emitInst(std::make_shared<ArcRetainInst>(param));
                emitInst(std::make_shared<StoreInst>(param, allocaInst));
                setVariable(origName, allocaInst);
                registerCleanupVar(origName, allocaInst, param->getType());
            } else if (param->getType()->isBox()) {
                auto allocaInst = std::make_shared<AllocaInst>(param->getType(), "%var_" + origName);
                emitInst(allocaInst);
                emitInst(std::make_shared<StoreInst>(param, allocaInst));
                setVariable(origName, allocaInst);
                registerCleanupVar(origName, allocaInst, param->getType());
            } else if (isValueAggregate(param->getType()) || param->getType()->isClass()) {
                setVariable(origName, param);
                if (param->getType()->needsDrop()) {
                    registerCleanupVar(origName, param, param->getType());
                }
            } else {
                auto allocaInst = std::make_shared<AllocaInst>(param->getType(), "%var_" + origName);
                emitInst(allocaInst);
                emitInst(std::make_shared<StoreInst>(param, allocaInst));
                setVariable(origName, allocaInst);
            }
        }

        method->getBody().accept(*this);

        if (m_currentBlock && !m_currentBlock->hasTerminator()) {
            flushTempDrops();
            emitFunctionReturnCleanups("");
            if (returnType->isVoid()) {
                emitInst(std::make_shared<RetInst>());
            } else if (isValueAggregate(returnType) || returnType->isClass()) {
                auto tmp = std::make_shared<AllocaInst>(returnType, nextTemp());
                emitInst(tmp);
                emitInst(std::make_shared<RetInst>(tmp));
            } else if (returnType->isFloatingPoint()) {
                emitInst(std::make_shared<RetInst>(ConstantFloat::get(0.0, returnType)));
            } else {
                emitInst(std::make_shared<RetInst>(ConstantInt::get(0, returnType)));
            }
        }

        popScope();
        m_cleanupScopes.clear();
        m_pendingTempDrops.clear();
        m_currentFunction = nullptr;
        m_currentBlock = nullptr;
    }
}

void IRGenerator::visit(ThisExpr& /*node*/) {
    m_lastValue = getVariable("this");
}

void IRGenerator::visit(MethodCallExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    std::shared_ptr<IRValue> recvVal = nullptr;
    if (auto* deref = dynamic_cast<UnaryExpr*>(&node.getReceiver())) {
        if (deref->getOp() == UnaryOp::Deref) {
            auto derefTy = deref->getInferredType();
            if (!derefTy && deref->getOperand().getInferredType() && deref->getOperand().getInferredType()->isPointer()) {
                derefTy = std::static_pointer_cast<PointerType>(deref->getOperand().getInferredType())->getPointeeType();
            }
            if (derefTy && (derefTy->isClass() || derefTy->isStruct() || derefTy->isStringBuf() || derefTy->isFmtBuf())) {
                deref->getOperand().accept(*this);
                recvVal = m_lastValue;
                emitNullCheck(recvVal, deref->getSpan());
            }
        }
    }
    if (!recvVal) {
        node.getReceiver().accept(*this);
        recvVal = m_lastValue;
    }

    if (recvVal->getType()->isSimd()) {
        std::string typeName = recvVal->getType()->toString();
        const std::string& mName = node.getMethodName();
        if (mName == "get") {
            node.getArgs()[0]->accept(*this);
            auto idxVal = m_lastValue;
            auto retType = (typeName == "f32x4") ? Type::getF32() :
                           (typeName == "i32x4") ? Type::getI32() :
                           (typeName == "f64x2") ? Type::getF64() : Type::getI64();
            auto callInst = std::make_shared<CallInst>("sph_simd_" + typeName + "_get",
                std::vector<std::shared_ptr<IRValue>>{recvVal, idxVal}, retType, nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "set") {
            node.getArgs()[0]->accept(*this);
            auto idxVal = m_lastValue;
            node.getArgs()[1]->accept(*this);
            auto setVal = m_lastValue;
            if (typeName == "f32x4" && setVal->getType() != Type::getF32()) {
                if (setVal->isConstant()) setVal = ConstantFloat::get(std::stof(setVal->getName()), Type::getF32());
                else {
                    auto c = std::make_shared<CastInst>(setVal, Type::getF32(), nextTemp());
                    emitInst(c);
                    setVal = c;
                }
            } else if (typeName == "f64x2" && setVal->getType() != Type::getF64()) {
                if (setVal->isConstant()) setVal = ConstantFloat::get(std::stod(setVal->getName()), Type::getF64());
                else {
                    auto c = std::make_shared<CastInst>(setVal, Type::getF64(), nextTemp());
                    emitInst(c);
                    setVal = c;
                }
            } else if (typeName == "i32x4" && setVal->getType() != Type::getI32()) {
                if (setVal->isConstant()) setVal = ConstantInt::get(std::stoi(setVal->getName()), Type::getI32());
                else {
                    auto c = std::make_shared<CastInst>(setVal, Type::getI32(), nextTemp());
                    emitInst(c);
                    setVal = c;
                }
            } else if (typeName == "i64x2" && setVal->getType() != Type::getI64()) {
                if (setVal->isConstant()) setVal = ConstantInt::get(std::stoll(setVal->getName()), Type::getI64());
                else {
                    auto c = std::make_shared<CastInst>(setVal, Type::getI64(), nextTemp());
                    emitInst(c);
                    setVal = c;
                }
            }
            auto callInst = std::make_shared<CallInst>("sph_simd_" + typeName + "_set",
                std::vector<std::shared_ptr<IRValue>>{recvVal, idxVal, setVal}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "add" || mName == "sub" || mName == "mul" || mName == "div" || mName == "min" || mName == "max") {
            node.getArgs()[0]->accept(*this);
            auto otherVal = m_lastValue;
            auto resAlloc = std::make_shared<AllocaInst>(recvVal->getType(), nextTemp());
            emitInst(resAlloc);
            auto callInst = std::make_shared<CallInst>("sph_simd_" + typeName + "_" + mName,
                std::vector<std::shared_ptr<IRValue>>{resAlloc, recvVal, otherVal}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = resAlloc;
            return;
        }
        if (mName == "sqrt" || mName == "abs") {
            auto resAlloc = std::make_shared<AllocaInst>(recvVal->getType(), nextTemp());
            emitInst(resAlloc);
            auto callInst = std::make_shared<CallInst>("sph_simd_" + typeName + "_" + mName,
                std::vector<std::shared_ptr<IRValue>>{resAlloc, recvVal}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = resAlloc;
            return;
        }
        if (mName == "sum") {
            auto retType = (typeName == "f32x4") ? Type::getF32() :
                           (typeName == "i32x4") ? Type::getI32() :
                           (typeName == "f64x2") ? Type::getF64() : Type::getI64();
            auto callInst = std::make_shared<CallInst>("sph_simd_" + typeName + "_sum",
                std::vector<std::shared_ptr<IRValue>>{recvVal}, retType, nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "dot") {
            node.getArgs()[0]->accept(*this);
            auto otherVal = m_lastValue;
            auto retType = (typeName == "f32x4") ? Type::getF32() :
                           (typeName == "i32x4") ? Type::getI32() :
                           (typeName == "f64x2") ? Type::getF64() : Type::getI64();
            auto callInst = std::make_shared<CallInst>("sph_simd_" + typeName + "_dot",
                std::vector<std::shared_ptr<IRValue>>{recvVal, otherVal}, retType, nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "store") {
            node.getArgs()[0]->accept(*this);
            auto ptrVal = m_lastValue;
            auto callInst = std::make_shared<CallInst>("sph_simd_" + typeName + "_store",
                std::vector<std::shared_ptr<IRValue>>{ptrVal, recvVal}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "to_string") {
            auto callInst = std::make_shared<CallInst>("sph_simd_" + typeName + "_to_string",
                std::vector<std::shared_ptr<IRValue>>{recvVal}, PointerType::get(Type::getU8()), nextTemp());
            emitInst(callInst);
            auto lenCall = std::make_shared<CallInst>("sph_string_len",
                std::vector<std::shared_ptr<IRValue>>{callInst}, Type::getI64(), nextTemp());
            emitInst(lenCall);
            m_lastValue = makeStringSlice(callInst, lenCall);
            return;
        }
    }

    if (recvVal->getType()->isArena()) {
        if (node.getMethodName() == "reset") {
            auto callInst = std::make_shared<CallInst>("sph_arena_reset", std::vector<std::shared_ptr<IRValue>>{recvVal}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (node.getMethodName() == "destroy") {
            if (auto* recvVar = dynamic_cast<VariableExpr*>(&node.getReceiver())) {
                markVarMoved(recvVar->getName());
            }
            auto callInst = std::make_shared<CallInst>("sph_arena_destroy", std::vector<std::shared_ptr<IRValue>>{recvVal}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (node.getMethodName() == "alloc") {
            if (!node.getArgs().empty()) {
                m_lastValue = emitArenaAlloc(recvVal, *node.getArgs()[0]);
                return;
            }
        }
    }

    if (recvVal->getType()->isString()) {
        const std::string& m = node.getMethodName();
        if (m == "len") {
            m_lastValue = extractStringLen(recvVal);
            return;
        }
        if (m == "is_empty") {
            auto l = extractStringLen(recvVal);
            auto cmp = std::make_shared<BinaryInst>(IROpcode::Equal, l, ConstantInt::get(0, Type::getI64()), Type::getBool(), nextTemp());
            emitInst(cmp);
            m_lastValue = cmp;
            return;
        }
        if (m == "as_ptr") {
            m_lastValue = extractStringPtr(recvVal);
            return;
        }
        if (m == "as_bytes") {
            auto p = extractStringPtr(recvVal);
            auto l = extractStringLen(recvVal);
            auto len32 = std::make_shared<CastInst>(l, Type::getI32(), nextTemp());
            emitInst(len32);
            auto sliceType = SliceType::get(Type::getU8());
            auto sliceSlot = std::make_shared<AllocaInst>(sliceType, nextTemp());
            emitInst(sliceSlot);
            auto pf = std::make_shared<GetFieldPtrInst>(sliceSlot, 0, 0, PointerType::get(Type::getU8()), nextTemp());
            emitInst(pf);
            emitInst(std::make_shared<StoreInst>(p, pf));
            auto lf = std::make_shared<GetFieldPtrInst>(sliceSlot, 1, 8, Type::getI32(), nextTemp());
            emitInst(lf);
            emitInst(std::make_shared<StoreInst>(len32, lf));
            m_lastValue = sliceSlot;
            return;
        }
    }

    bool isStringBufRecv = recvVal->getType()->isStringBuf() ||
        (recvVal->getType()->isPointer() &&
         std::static_pointer_cast<PointerType>(recvVal->getType())->getPointeeType() &&
         std::static_pointer_cast<PointerType>(recvVal->getType())->getPointeeType()->isStringBuf());
    if (isStringBufRecv) {
        const std::string& m = node.getMethodName();
        if (m == "as_ptr") {
            auto c = std::make_shared<CallInst>("sph_string_buf_cstr", std::vector<std::shared_ptr<IRValue>>{recvVal}, PointerType::get(Type::getU8()), nextTemp());
            emitInst(c);
            m_lastValue = c;
            return;
        }
        if (m == "len") {
            auto lf = std::make_shared<GetFieldPtrInst>(recvVal, 1, 8, Type::getI64(), nextTemp());
            emitInst(lf);
            auto ld = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(ld);
            m_lastValue = ld;
            return;
        }
        if (m == "cap") {
            auto cf = std::make_shared<GetFieldPtrInst>(recvVal, 2, 16, Type::getI64(), nextTemp());
            emitInst(cf);
            auto ld = std::make_shared<LoadInst>(Type::getI64(), cf, nextTemp());
            emitInst(ld);
            m_lastValue = ld;
            return;
        }
        if (m == "is_empty") {
            auto lf = std::make_shared<GetFieldPtrInst>(recvVal, 1, 8, Type::getI64(), nextTemp());
            emitInst(lf);
            auto ld = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(ld);
            auto cmp = std::make_shared<BinaryInst>(IROpcode::Equal, ld, ConstantInt::get(0, Type::getI64()), Type::getBool(), nextTemp());
            emitInst(cmp);
            m_lastValue = cmp;
            return;
        }
        if (m == "as_str") {
            auto p = std::make_shared<CallInst>("sph_string_buf_cstr", std::vector<std::shared_ptr<IRValue>>{recvVal}, PointerType::get(Type::getU8()), nextTemp());
            emitInst(p);
            auto lf = std::make_shared<GetFieldPtrInst>(recvVal, 1, 8, Type::getI64(), nextTemp());
            emitInst(lf);
            auto l = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(l);
            m_lastValue = makeStringSlice(p, l);
            return;
        }
        if (m == "as_bytes") {
            auto p = std::make_shared<CallInst>("sph_string_buf_cstr", std::vector<std::shared_ptr<IRValue>>{recvVal}, PointerType::get(Type::getU8()), nextTemp());
            emitInst(p);
            auto lf = std::make_shared<GetFieldPtrInst>(recvVal, 1, 8, Type::getI64(), nextTemp());
            emitInst(lf);
            auto l = std::make_shared<LoadInst>(Type::getI64(), lf, nextTemp());
            emitInst(l);
            auto len32 = std::make_shared<CastInst>(l, Type::getI32(), nextTemp());
            emitInst(len32);
            auto sliceType = SliceType::get(Type::getU8());
            auto sliceSlot = std::make_shared<AllocaInst>(sliceType, nextTemp());
            emitInst(sliceSlot);
            auto pf = std::make_shared<GetFieldPtrInst>(sliceSlot, 0, 0, PointerType::get(Type::getU8()), nextTemp());
            emitInst(pf);
            emitInst(std::make_shared<StoreInst>(p, pf));
            auto lField = std::make_shared<GetFieldPtrInst>(sliceSlot, 1, 8, Type::getI32(), nextTemp());
            emitInst(lField);
            emitInst(std::make_shared<StoreInst>(len32, lField));
            m_lastValue = sliceSlot;
            return;
        }
        if (m == "clear") {
            auto call = std::make_shared<CallInst>("sph_string_buf_clear", std::vector<std::shared_ptr<IRValue>>{recvVal}, Type::getVoid(), nextTemp());
            emitInst(call);
            m_lastValue = call;
            return;
        }
        if (m == "clone") {
            auto outSlot = std::make_shared<AllocaInst>(Type::getStringBuf(), nextTemp());
            emitInst(outSlot);
            emitInst(std::make_shared<CallInst>("sph_string_buf_clone", std::vector<std::shared_ptr<IRValue>>{outSlot, recvVal}, Type::getVoid(), nextTemp()));
            trackTempDrop(outSlot, Type::getStringBuf());
            m_lastValue = outSlot;
            return;
        }
        if (m == "destroy") {
            if (auto* recvVar = dynamic_cast<VariableExpr*>(&node.getReceiver())) {
                emitDropVarIfLive(recvVar->getName());
                markVarMoved(recvVar->getName());
            } else {
                emitInst(std::make_shared<CallInst>("sph_string_buf_drop", std::vector<std::shared_ptr<IRValue>>{recvVal}, Type::getVoid(), nextTemp()));
            }
            m_lastValue = nullptr;
            return;
        }
        if (m == "push_str") {
            node.getArgs()[0]->accept(*this);
            auto s = m_lastValue;
            auto p = extractStringPtr(s);
            auto l = extractStringLen(s);
            auto call = std::make_shared<CallInst>("sph_string_buf_push_str", std::vector<std::shared_ptr<IRValue>>{recvVal, p, l}, Type::getVoid(), nextTemp());
            emitInst(call);
            m_lastValue = call;
            return;
        }
        if (m == "push_byte") {
            node.getArgs()[0]->accept(*this);
            auto v = m_lastValue;
            if (v && !v->getType()->isU8()) {
                auto c = std::make_shared<CastInst>(v, Type::getU8(), nextTemp());
                emitInst(c);
                v = c;
            }
            auto call = std::make_shared<CallInst>("sph_string_buf_push_byte", std::vector<std::shared_ptr<IRValue>>{recvVal, v}, Type::getVoid(), nextTemp());
            emitInst(call);
            m_lastValue = call;
            return;
        }
        if (m == "push_char" || m == "push_i32") {
            node.getArgs()[0]->accept(*this);
            auto v = m_lastValue;
            if (v && !v->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(v, Type::getI32(), nextTemp());
                emitInst(c);
                v = c;
            }
            std::string fn = (m == "push_char") ? "sph_string_buf_push_char" : "sph_string_buf_push_i32";
            auto call = std::make_shared<CallInst>(fn, std::vector<std::shared_ptr<IRValue>>{recvVal, v}, Type::getVoid(), nextTemp());
            emitInst(call);
            m_lastValue = call;
            return;
        }
        if (m == "push_i64") {
            node.getArgs()[0]->accept(*this);
            auto v = m_lastValue;
            if (v && !v->getType()->isI64()) {
                auto c = std::make_shared<CastInst>(v, Type::getI64(), nextTemp());
                emitInst(c);
                v = c;
            }
            auto call = std::make_shared<CallInst>("sph_string_buf_push_i64", std::vector<std::shared_ptr<IRValue>>{recvVal, v}, Type::getVoid(), nextTemp());
            emitInst(call);
            m_lastValue = call;
            return;
        }
        if (m == "push_f64") {
            node.getArgs()[0]->accept(*this);
            auto v = m_lastValue;
            if (v && !v->getType()->isF64()) {
                auto c = std::make_shared<CastInst>(v, Type::getF64(), nextTemp());
                emitInst(c);
                v = c;
            }
            auto call = std::make_shared<CallInst>("sph_string_buf_push_f64", std::vector<std::shared_ptr<IRValue>>{recvVal, v}, Type::getVoid(), nextTemp());
            emitInst(call);
            m_lastValue = call;
            return;
        }
        if (m == "push_bool") {
            node.getArgs()[0]->accept(*this);
            auto v = m_lastValue;
            if (v && !v->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(v, Type::getI32(), nextTemp());
                emitInst(c);
                v = c;
            }
            auto call = std::make_shared<CallInst>("sph_string_buf_push_bool", std::vector<std::shared_ptr<IRValue>>{recvVal, v}, Type::getVoid(), nextTemp());
            emitInst(call);
            m_lastValue = call;
            return;
        }
    }

    if (recvVal->getType()->isFmtBuf()) {
        const std::string& m = node.getMethodName();
        auto bufArrType = ArrayType::get(Type::getU8(), 512);
        auto getBufPtr = [&]() -> std::shared_ptr<IRValue> {
            auto bf = std::make_shared<GetFieldPtrInst>(recvVal, 0, 0, bufArrType, nextTemp());
            emitInst(bf);
            auto p = std::make_shared<CastInst>(bf, PointerType::get(Type::getU8()), nextTemp());
            emitInst(p);
            return p;
        };
        auto lenField = std::make_shared<GetFieldPtrInst>(recvVal, 1, 512, Type::getI64(), nextTemp());
        emitInst(lenField);
        if (m == "as_ptr") {
            m_lastValue = getBufPtr();
            return;
        }
        if (m == "len") {
            auto ld = std::make_shared<LoadInst>(Type::getI64(), lenField, nextTemp());
            emitInst(ld);
            m_lastValue = ld;
            return;
        }
        if (m == "cap") {
            m_lastValue = ConstantInt::get(512, Type::getI64());
            return;
        }
        if (m == "is_empty") {
            auto ld = std::make_shared<LoadInst>(Type::getI64(), lenField, nextTemp());
            emitInst(ld);
            auto cmp = std::make_shared<BinaryInst>(IROpcode::Equal, ld, ConstantInt::get(0, Type::getI64()), Type::getBool(), nextTemp());
            emitInst(cmp);
            m_lastValue = cmp;
            return;
        }
        if (m == "as_str") {
            auto p = getBufPtr();
            auto l = std::make_shared<LoadInst>(Type::getI64(), lenField, nextTemp());
            emitInst(l);
            m_lastValue = makeStringSlice(p, l);
            return;
        }
        if (m == "as_bytes") {
            auto p = getBufPtr();
            auto l = std::make_shared<LoadInst>(Type::getI64(), lenField, nextTemp());
            emitInst(l);
            auto len32 = std::make_shared<CastInst>(l, Type::getI32(), nextTemp());
            emitInst(len32);
            auto sliceType = SliceType::get(Type::getU8());
            auto sliceSlot = std::make_shared<AllocaInst>(sliceType, nextTemp());
            emitInst(sliceSlot);
            auto pf = std::make_shared<GetFieldPtrInst>(sliceSlot, 0, 0, PointerType::get(Type::getU8()), nextTemp());
            emitInst(pf);
            emitInst(std::make_shared<StoreInst>(p, pf));
            auto lField = std::make_shared<GetFieldPtrInst>(sliceSlot, 1, 8, Type::getI32(), nextTemp());
            emitInst(lField);
            emitInst(std::make_shared<StoreInst>(len32, lField));
            m_lastValue = sliceSlot;
            return;
        }
        if (m == "clear") {
            emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getI64()), lenField));
            auto p = getBufPtr();
            emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getU8()), p));
            m_lastValue = nullptr;
            return;
        }
        auto p = getBufPtr();
        auto curLen = std::make_shared<LoadInst>(Type::getI64(), lenField, nextTemp());
        emitInst(curLen);
        auto capVal = ConstantInt::get(512, Type::getI64());
        node.getArgs()[0]->accept(*this);
        auto argVal = m_lastValue;
        std::shared_ptr<IRValue> newLen = nullptr;
        if (m == "push_str") {
            auto sp = extractStringPtr(argVal);
            auto sl = extractStringLen(argVal);
            newLen = std::make_shared<CallInst>("sph_fmt_append_bytes", std::vector<std::shared_ptr<IRValue>>{p, capVal, curLen, sp, sl}, Type::getI64(), nextTemp());
        } else if (m == "push_cstr") {
            newLen = std::make_shared<CallInst>("sph_fmt_append_cstr", std::vector<std::shared_ptr<IRValue>>{p, capVal, curLen, argVal}, Type::getI64(), nextTemp());
        } else if (m == "push_byte") {
            if (argVal && !argVal->getType()->isU8()) {
                auto c = std::make_shared<CastInst>(argVal, Type::getU8(), nextTemp());
                emitInst(c);
                argVal = c;
            }
            newLen = std::make_shared<CallInst>("sph_fmt_append_byte", std::vector<std::shared_ptr<IRValue>>{p, capVal, curLen, argVal}, Type::getI64(), nextTemp());
        } else if (m == "push_i32") {
            if (argVal && !argVal->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(argVal, Type::getI32(), nextTemp());
                emitInst(c);
                argVal = c;
            }
            newLen = std::make_shared<CallInst>("sph_fmt_append_i32", std::vector<std::shared_ptr<IRValue>>{p, capVal, curLen, argVal}, Type::getI64(), nextTemp());
        } else if (m == "push_i64") {
            if (argVal && !argVal->getType()->isI64()) {
                auto c = std::make_shared<CastInst>(argVal, Type::getI64(), nextTemp());
                emitInst(c);
                argVal = c;
            }
            newLen = std::make_shared<CallInst>("sph_fmt_append_i64", std::vector<std::shared_ptr<IRValue>>{p, capVal, curLen, argVal}, Type::getI64(), nextTemp());
        } else if (m == "push_f64") {
            if (argVal && !argVal->getType()->isF64()) {
                auto c = std::make_shared<CastInst>(argVal, Type::getF64(), nextTemp());
                emitInst(c);
                argVal = c;
            }
            newLen = std::make_shared<CallInst>("sph_fmt_append_f64", std::vector<std::shared_ptr<IRValue>>{p, capVal, curLen, argVal}, Type::getI64(), nextTemp());
        } else if (m == "push_bool") {
            if (argVal && !argVal->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(argVal, Type::getI32(), nextTemp());
                emitInst(c);
                argVal = c;
            }
            newLen = std::make_shared<CallInst>("sph_fmt_append_bool", std::vector<std::shared_ptr<IRValue>>{p, capVal, curLen, argVal}, Type::getI64(), nextTemp());
        }
        if (newLen) {
            emitInst(std::static_pointer_cast<IRInstruction>(newLen));
            emitInst(std::make_shared<StoreInst>(newLen, lenField));
        }
        m_lastValue = newLen;
        return;
    }

    if (recvVal->getType()->isVector()) {
        auto vecType = std::static_pointer_cast<VectorType>(recvVal->getType());
        auto elemType = vecType->getElementType();

        if (node.getMethodName() == "len") {
            auto callInst = std::make_shared<CallInst>("sph_vec_len", std::vector<std::shared_ptr<IRValue>>{recvVal}, Type::getI64(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (node.getMethodName() == "capacity") {
            auto callInst = std::make_shared<CallInst>("sph_vec_cap", std::vector<std::shared_ptr<IRValue>>{recvVal}, Type::getI64(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (node.getMethodName() == "destroy") {
            if (auto* recvVar = dynamic_cast<VariableExpr*>(&node.getReceiver())) {
                markVarMoved(recvVar->getName());
            }
            auto callInst = std::make_shared<CallInst>("sph_vec_destroy", std::vector<std::shared_ptr<IRValue>>{recvVal}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (node.getMethodName() == "pop") {
            auto outSlot = std::make_shared<AllocaInst>(elemType, nextTemp());
            emitInst(outSlot);
            auto callInst = std::make_shared<CallInst>("sph_vec_pop", std::vector<std::shared_ptr<IRValue>>{recvVal, outSlot}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            if (isValueAggregate(elemType) || (elemType->isClass() && elemType->getSize() > 0)) {
                if (elemType->needsDrop()) trackTempDrop(outSlot, elemType);
                m_lastValue = outSlot;
            } else {
                auto loadInst = std::make_shared<LoadInst>(outSlot, nextTemp());
                emitInst(loadInst);
                if (elemType->needsDrop()) trackTempDrop(loadInst, elemType);
                m_lastValue = loadInst;
            }
            return;
        }
        if (node.getMethodName() == "push") {
            if (!node.getArgs().empty()) {
                node.getArgs()[0]->accept(*this);
                auto argVal = m_lastValue;
                consumeTempDrop(argVal);
                if (auto* argVar = dynamic_cast<VariableExpr*>(node.getArgs()[0].get())) {
                    if (elemType->isMoveOnly() || (argVal && argVal->getType()->isMoveOnly())) {
                        markVarMoved(argVar->getName());
                    }
                }
                auto tempSlot = std::make_shared<AllocaInst>(elemType, nextTemp());
                emitInst(tempSlot);
                if (isValueAggregate(elemType) || (elemType->isClass() && elemType->getSize() > 0)) {
                    emitAggregateCopy(tempSlot, argVal, elemType);
                } else {
                    emitInst(std::make_shared<StoreInst>(argVal, tempSlot));
                }
                auto callInst = std::make_shared<CallInst>("sph_vec_push", std::vector<std::shared_ptr<IRValue>>{recvVal, tempSlot}, Type::getVoid(), nextTemp());
                emitInst(callInst);
                m_lastValue = callInst;
                return;
            }
        }
    }

    if (recvVal->getType()->isOption()) {
        auto optType = std::static_pointer_cast<OptionType>(recvVal->getType());
        auto valType = optType->getValueType();
        auto tagPtr = std::make_shared<GetFieldPtrInst>(recvVal, 0, 0, Type::getU8(), nextTemp());
        emitInst(tagPtr);
        auto tagVal = std::make_shared<LoadInst>(tagPtr, nextTemp());
        emitInst(tagVal);

        if (node.getMethodName() == "is_some") {
            auto cmp = std::make_shared<BinaryInst>(IROpcode::NotEqual, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(cmp);
            m_lastValue = cmp;
            return;
        }
        if (node.getMethodName() == "is_none") {
            auto cmp = std::make_shared<BinaryInst>(IROpcode::Equal, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(cmp);
            m_lastValue = cmp;
            return;
        }
        if (node.getMethodName() == "unwrap") {
            consumeTempDrop(recvVal);
            if (auto* rv = dynamic_cast<VariableExpr*>(&node.getReceiver())) {
                if (recvVal->getType()->isMoveOnly()) markVarMoved(rv->getName());
            }
            auto isNone = std::make_shared<BinaryInst>(IROpcode::Equal, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(isNone);
            auto* panicBb = m_currentFunction->createBlock("opt.unwrap.panic");
            auto* okBb = m_currentFunction->createBlock("opt.unwrap.ok");
            emitInst(std::make_shared<CondBranchInst>(isNone, panicBb, okBb));

            m_currentBlock = panicBb;
            auto msg = ConstantString::get("called Option::unwrap() on a None value");
            emitInst(std::make_shared<CallInst>("sph_panic", std::vector<std::shared_ptr<IRValue>>{msg}, Type::getVoid(), nextTemp()));
            emitInst(std::make_shared<BranchInst>(okBb));

            m_currentBlock = okBb;
            if (!valType || valType->isVoid()) {
                m_lastValue = nullptr;
                return;
            }
            auto payPtr = std::make_shared<GetFieldPtrInst>(recvVal, 1, optType->getPayloadOffset(), valType, nextTemp());
            emitInst(payPtr);
            if (isValueAggregate(valType) || (valType->isClass() && valType->getSize() > 0)) {
                auto outSlot = std::make_shared<AllocaInst>(valType, nextTemp());
                emitInst(outSlot);
                emitAggregateCopy(outSlot, payPtr, valType);
                if (valType->needsDrop()) trackTempDrop(outSlot, valType);
                m_lastValue = outSlot;
            } else {
                auto loadVal = std::make_shared<LoadInst>(payPtr, nextTemp());
                emitInst(loadVal);
                m_lastValue = loadVal;
            }
            return;
        }
        if (node.getMethodName() == "unwrap_or") {
            consumeTempDrop(recvVal);
            if (auto* rv = dynamic_cast<VariableExpr*>(&node.getReceiver())) {
                if (recvVal->getType()->isMoveOnly()) markVarMoved(rv->getName());
            }
            auto isSome = std::make_shared<BinaryInst>(IROpcode::NotEqual, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(isSome);
            auto outSlot = std::make_shared<AllocaInst>(valType, nextTemp());
            emitInst(outSlot);
            auto* someBb = m_currentFunction->createBlock("opt.some");
            auto* noneBb = m_currentFunction->createBlock("opt.none");
            auto* mergeBb = m_currentFunction->createBlock("opt.merge");
            emitInst(std::make_shared<CondBranchInst>(isSome, someBb, noneBb));

            m_currentBlock = someBb;
            auto payPtr = std::make_shared<GetFieldPtrInst>(recvVal, 1, optType->getPayloadOffset(), valType, nextTemp());
            emitInst(payPtr);
            if (isValueAggregate(valType) || (valType->isClass() && valType->getSize() > 0)) {
                emitAggregateCopy(outSlot, payPtr, valType);
            } else {
                auto loadVal = std::make_shared<LoadInst>(payPtr, nextTemp());
                emitInst(loadVal);
                emitInst(std::make_shared<StoreInst>(loadVal, outSlot));
            }
            emitInst(std::make_shared<BranchInst>(mergeBb));

            m_currentBlock = noneBb;
            if (!node.getArgs().empty()) {
                node.getArgs()[0]->accept(*this);
                auto defVal = m_lastValue;
                consumeTempDrop(defVal);
                if (isValueAggregate(valType) || (valType->isClass() && valType->getSize() > 0)) {
                    emitAggregateCopy(outSlot, defVal, valType);
                } else {
                    emitInst(std::make_shared<StoreInst>(defVal, outSlot));
                }
            }
            if (!m_currentBlock->hasTerminator()) {
                emitInst(std::make_shared<BranchInst>(mergeBb));
            }

            m_currentBlock = mergeBb;
            if (isValueAggregate(valType) || (valType->isClass() && valType->getSize() > 0)) {
                if (valType->needsDrop()) trackTempDrop(outSlot, valType);
                m_lastValue = outSlot;
            } else {
                auto resVal = std::make_shared<LoadInst>(outSlot, nextTemp());
                emitInst(resVal);
                m_lastValue = resVal;
            }
            return;
        }
    }

    if (recvVal->getType()->isResult()) {
        auto resType = std::static_pointer_cast<ResultType>(recvVal->getType());
        auto okType = resType->getOkType();
        auto errType = resType->getErrType();
        auto tagPtr = std::make_shared<GetFieldPtrInst>(recvVal, 0, 0, Type::getU8(), nextTemp());
        emitInst(tagPtr);
        auto tagVal = std::make_shared<LoadInst>(tagPtr, nextTemp());
        emitInst(tagVal);

        if (node.getMethodName() == "is_ok") {
            auto cmp = std::make_shared<BinaryInst>(IROpcode::Equal, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(cmp);
            m_lastValue = cmp;
            return;
        }
        if (node.getMethodName() == "is_err") {
            auto cmp = std::make_shared<BinaryInst>(IROpcode::NotEqual, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(cmp);
            m_lastValue = cmp;
            return;
        }
        if (node.getMethodName() == "unwrap") {
            consumeTempDrop(recvVal);
            if (auto* rv = dynamic_cast<VariableExpr*>(&node.getReceiver())) {
                if (recvVal->getType()->isMoveOnly()) markVarMoved(rv->getName());
            }
            auto isErr = std::make_shared<BinaryInst>(IROpcode::NotEqual, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(isErr);
            auto* panicBb = m_currentFunction->createBlock("res.unwrap.panic");
            auto* okBb = m_currentFunction->createBlock("res.unwrap.ok");
            emitInst(std::make_shared<CondBranchInst>(isErr, panicBb, okBb));

            m_currentBlock = panicBb;
            auto msg = ConstantString::get("called Result::unwrap() on an Err value");
            emitInst(std::make_shared<CallInst>("sph_panic", std::vector<std::shared_ptr<IRValue>>{msg}, Type::getVoid(), nextTemp()));
            emitInst(std::make_shared<BranchInst>(okBb));

            m_currentBlock = okBb;
            if (!okType || okType->isVoid()) {
                m_lastValue = nullptr;
                return;
            }
            auto payPtr = std::make_shared<GetFieldPtrInst>(recvVal, 1, resType->getPayloadOffset(), okType, nextTemp());
            emitInst(payPtr);
            if (isValueAggregate(okType) || (okType->isClass() && okType->getSize() > 0)) {
                auto outSlot = std::make_shared<AllocaInst>(okType, nextTemp());
                emitInst(outSlot);
                emitAggregateCopy(outSlot, payPtr, okType);
                if (okType->needsDrop()) trackTempDrop(outSlot, okType);
                m_lastValue = outSlot;
            } else {
                auto loadInst = std::make_shared<LoadInst>(payPtr, nextTemp());
                emitInst(loadInst);
                m_lastValue = loadInst;
            }
            return;
        }
        if (node.getMethodName() == "unwrap_err") {
            consumeTempDrop(recvVal);
            if (auto* rv = dynamic_cast<VariableExpr*>(&node.getReceiver())) {
                if (recvVal->getType()->isMoveOnly()) markVarMoved(rv->getName());
            }
            auto isOk = std::make_shared<BinaryInst>(IROpcode::Equal, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(isOk);
            auto* panicBb = m_currentFunction->createBlock("res.unwrap_err.panic");
            auto* errBb = m_currentFunction->createBlock("res.unwrap_err.ok");
            emitInst(std::make_shared<CondBranchInst>(isOk, panicBb, errBb));

            m_currentBlock = panicBb;
            auto msg = ConstantString::get("called Result::unwrap_err() on an Ok value");
            emitInst(std::make_shared<CallInst>("sph_panic", std::vector<std::shared_ptr<IRValue>>{msg}, Type::getVoid(), nextTemp()));
            emitInst(std::make_shared<BranchInst>(errBb));

            m_currentBlock = errBb;
            if (!errType || errType->isVoid()) {
                m_lastValue = nullptr;
                return;
            }
            auto payPtr = std::make_shared<GetFieldPtrInst>(recvVal, 1, resType->getPayloadOffset(), errType, nextTemp());
            emitInst(payPtr);
            if (isValueAggregate(errType) || (errType->isClass() && errType->getSize() > 0)) {
                auto outSlot = std::make_shared<AllocaInst>(errType, nextTemp());
                emitInst(outSlot);
                emitAggregateCopy(outSlot, payPtr, errType);
                if (errType->needsDrop()) trackTempDrop(outSlot, errType);
                m_lastValue = outSlot;
            } else {
                auto loadInst = std::make_shared<LoadInst>(payPtr, nextTemp());
                emitInst(loadInst);
                m_lastValue = loadInst;
            }
            return;
        }
        if (node.getMethodName() == "unwrap_or") {
            consumeTempDrop(recvVal);
            if (auto* rv = dynamic_cast<VariableExpr*>(&node.getReceiver())) {
                if (recvVal->getType()->isMoveOnly()) markVarMoved(rv->getName());
            }
            auto isOk = std::make_shared<BinaryInst>(IROpcode::Equal, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
            emitInst(isOk);
            auto outSlot = std::make_shared<AllocaInst>(okType, nextTemp());
            emitInst(outSlot);
            auto* okBb = m_currentFunction->createBlock("res.ok");
            auto* errBb = m_currentFunction->createBlock("res.err");
            auto* mergeBb = m_currentFunction->createBlock("res.merge");
            emitInst(std::make_shared<CondBranchInst>(isOk, okBb, errBb));

            m_currentBlock = okBb;
            auto payPtr = std::make_shared<GetFieldPtrInst>(recvVal, 1, resType->getPayloadOffset(), okType, nextTemp());
            emitInst(payPtr);
            if (isValueAggregate(okType) || (okType->isClass() && okType->getSize() > 0)) {
                emitAggregateCopy(outSlot, payPtr, okType);
            } else {
                auto loadVal = std::make_shared<LoadInst>(payPtr, nextTemp());
                emitInst(loadVal);
                emitInst(std::make_shared<StoreInst>(loadVal, outSlot));
            }
            emitInst(std::make_shared<BranchInst>(mergeBb));

            m_currentBlock = errBb;
            if (!node.getArgs().empty()) {
                node.getArgs()[0]->accept(*this);
                auto defVal = m_lastValue;
                consumeTempDrop(defVal);
                if (isValueAggregate(okType) || (okType->isClass() && okType->getSize() > 0)) {
                    emitAggregateCopy(outSlot, defVal, okType);
                } else {
                    emitInst(std::make_shared<StoreInst>(defVal, outSlot));
                }
            }
            if (!m_currentBlock->hasTerminator()) {
                emitInst(std::make_shared<BranchInst>(mergeBb));
            }

            m_currentBlock = mergeBb;
            if (isValueAggregate(okType) || (okType->isClass() && okType->getSize() > 0)) {
                if (okType->needsDrop()) trackTempDrop(outSlot, okType);
                m_lastValue = outSlot;
            } else {
                auto resVal = std::make_shared<LoadInst>(outSlot, nextTemp());
                emitInst(resVal);
                m_lastValue = resVal;
            }
            return;
        }
        if (node.getMethodName() == "destroy") {
            m_lastValue = nullptr;
            return;
        }
    }

    if (!recvVal->getType()->isInterface() && !recvVal->getType()->isSimd() &&
        recvVal->getType()->toString() != "PDO" && recvVal->getType()->toString() != "PDOStatement") {
        std::shared_ptr<StructType> st = nullptr;
        if (recvVal->getType()->isStruct() || recvVal->getType()->isClass()) {
            st = std::static_pointer_cast<StructType>(recvVal->getType());
        } else if (recvVal->getType()->isPointer()) {
            auto pt = std::static_pointer_cast<PointerType>(recvVal->getType())->getPointeeType();
            if (pt && (pt->isStruct() || pt->isClass())) {
                st = std::static_pointer_cast<StructType>(pt);
            }
        }
        bool hasMethod = false;
        if (st && st->isClass()) {
            auto ct = std::static_pointer_cast<ClassType>(st);
            if (auto it = m_types.find(ct->getName()); it != m_types.end() && it->second && it->second->isClass()) {
                ct = std::static_pointer_cast<ClassType>(it->second);
            }
            hasMethod = ct->findMethod(node.getMethodName()) != nullptr;
        }
        if (st && !hasMethod) {
            if (const auto* member = st->findMember(node.getMethodName())) {
                int fieldIdx = st->getMemberIndex(node.getMethodName());
                auto fieldPtr = std::make_shared<GetFieldPtrInst>(recvVal, fieldIdx, member->offset, member->type, nextTemp());
                emitInst(fieldPtr);

                std::vector<std::shared_ptr<IRValue>> callArgs;
                for (auto& a : node.getArgs()) {
                    a->accept(*this);
                    callArgs.push_back(m_lastValue);
                }
                auto retType = node.getInferredType() ? node.getInferredType() : Type::getVoid();

                if (member->type && member->type->isClosure()) {
                    auto fnField = std::make_shared<GetFieldPtrInst>(fieldPtr, 0, 0, PointerType::get(Type::getVoid()), nextTemp());
                    emitInst(fnField);
                    auto fnPtrVal = std::make_shared<LoadInst>(fnField, nextTemp());
                    emitInst(fnPtrVal);

                    auto envField = std::make_shared<GetFieldPtrInst>(fieldPtr, 1, 8, PointerType::get(Type::getVoid()), nextTemp());
                    emitInst(envField);
                    auto envPtrVal = std::make_shared<LoadInst>(envField, nextTemp());
                    emitInst(envPtrVal);

                    std::vector<std::shared_ptr<IRValue>> closureArgs;
                    closureArgs.push_back(envPtrVal);
                    for (auto& a : callArgs) closureArgs.push_back(std::move(a));
                    auto callInst = std::make_shared<CallInst>(fnPtrVal, std::move(closureArgs), retType, nextTemp());
                    emitInst(callInst);
                    m_lastValue = callInst;
                    return;
                } else if (member->type && member->type->isFunction()) {
                    auto fnPtrVal = std::make_shared<LoadInst>(fieldPtr, nextTemp());
                    emitInst(fnPtrVal);
                    auto callInst = std::make_shared<CallInst>(fnPtrVal, std::move(callArgs), retType, nextTemp());
                    emitInst(callInst);
                    m_lastValue = callInst;
                    return;
                }
            }
        }
    }

    bool isUserMethod = false;
    std::string atomicClassName = "";
    bool isPromise = false;
    auto resolveCanonicalClass = [&](const std::shared_ptr<ClassType>& ct) -> std::shared_ptr<ClassType> {
        if (!ct) return nullptr;
        if (auto it = m_types.find(ct->getName()); it != m_types.end() && it->second && it->second->isClass()) {
            return std::static_pointer_cast<ClassType>(it->second);
        }
        return ct;
    };
    if (recvVal->getType()->isClass()) {
        auto ct = resolveCanonicalClass(std::static_pointer_cast<ClassType>(recvVal->getType()));
        if (ct->getName() == "AtomicI32" || ct->getName() == "AtomicI64" || ct->getName() == "AtomicBool") {
            atomicClassName = ct->getName();
        } else if (ct->getName() == "Promise") {
            isPromise = true;
        } else if (ct->getName() != "PDO" && ct->getName() != "PDOStatement" && ct->findMethod(node.getMethodName())) {
            isUserMethod = true;
        }
    } else if (recvVal->getType()->isPointer()) {
        auto pt = std::static_pointer_cast<PointerType>(recvVal->getType());
        if (pt->getPointeeType() && pt->getPointeeType()->isClass()) {
            auto ct = resolveCanonicalClass(std::static_pointer_cast<ClassType>(pt->getPointeeType()));
            if (ct->getName() == "AtomicI32" || ct->getName() == "AtomicI64" || ct->getName() == "AtomicBool") {
                atomicClassName = ct->getName();
            } else if (ct->getName() == "Promise") {
                isPromise = true;
            } else if (ct->getName() != "PDO" && ct->getName() != "PDOStatement" && ct->findMethod(node.getMethodName())) {
                isUserMethod = true;
            }
        }
    }

    if (!atomicClassName.empty()) {
        std::shared_ptr<IRValue> ptrVal = recvVal;
        if (!recvVal->getType()->isPointer()) {
            auto addrInst = std::make_shared<AddressOfInst>(recvVal, PointerType::get(Type::getVoid()), nextTemp());
            emitInst(addrInst);
            ptrVal = addrInst;
        }

        const std::string& mName = node.getMethodName();
        if (mName == "load") {
            std::shared_ptr<IRValue> orderVal = ConstantInt::get(4, Type::getI32());
            if (!node.getArgs().empty()) {
                node.getArgs()[0]->accept(*this);
                orderVal = m_lastValue;
            }
            std::string cFn = (atomicClassName == "AtomicI32") ? "sph_atomic_load_i32" :
                              (atomicClassName == "AtomicI64") ? "sph_atomic_load_i64" : "sph_atomic_load_bool";
            auto retType = (atomicClassName == "AtomicI32") ? Type::getI32() :
                           (atomicClassName == "AtomicI64") ? Type::getI64() : Type::getBool();
            auto callInst = std::make_shared<CallInst>(cFn, std::vector<std::shared_ptr<IRValue>>{ptrVal, orderVal}, retType, nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "store") {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (atomicClassName == "AtomicI64" && val && val->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                emitInst(c);
                val = c;
            }
            std::shared_ptr<IRValue> orderVal = ConstantInt::get(4, Type::getI32());
            if (node.getArgs().size() > 1) {
                node.getArgs()[1]->accept(*this);
                orderVal = m_lastValue;
            }
            std::string cFn = (atomicClassName == "AtomicI32") ? "sph_atomic_store_i32" :
                              (atomicClassName == "AtomicI64") ? "sph_atomic_store_i64" : "sph_atomic_store_bool";
            auto callInst = std::make_shared<CallInst>(cFn, std::vector<std::shared_ptr<IRValue>>{ptrVal, val, orderVal}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "fetch_add" || mName == "fetch_sub") {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (atomicClassName == "AtomicI64" && val && val->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                emitInst(c);
                val = c;
            }
            std::shared_ptr<IRValue> orderVal = ConstantInt::get(4, Type::getI32());
            if (node.getArgs().size() > 1) {
                node.getArgs()[1]->accept(*this);
                orderVal = m_lastValue;
            }
            std::string cFn = (mName == "fetch_add") ?
                              ((atomicClassName == "AtomicI32") ? "sph_atomic_fetch_add_i32" : "sph_atomic_fetch_add_i64") :
                              ((atomicClassName == "AtomicI32") ? "sph_atomic_fetch_sub_i32" : "sph_atomic_fetch_sub_i64");
            auto retType = (atomicClassName == "AtomicI32") ? Type::getI32() : Type::getI64();
            auto callInst = std::make_shared<CallInst>(cFn, std::vector<std::shared_ptr<IRValue>>{ptrVal, val, orderVal}, retType, nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "exchange") {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (atomicClassName == "AtomicI64" && val && val->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                emitInst(c);
                val = c;
            }
            std::shared_ptr<IRValue> orderVal = ConstantInt::get(4, Type::getI32());
            if (node.getArgs().size() > 1) {
                node.getArgs()[1]->accept(*this);
                orderVal = m_lastValue;
            }
            std::string cFn = (atomicClassName == "AtomicI32") ? "sph_atomic_exchange_i32" :
                              (atomicClassName == "AtomicI64") ? "sph_atomic_exchange_i64" : "sph_atomic_exchange_bool";
            auto retType = (atomicClassName == "AtomicI32") ? Type::getI32() :
                           (atomicClassName == "AtomicI64") ? Type::getI64() : Type::getBool();
            auto callInst = std::make_shared<CallInst>(cFn, std::vector<std::shared_ptr<IRValue>>{ptrVal, val, orderVal}, retType, nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "compare_exchange") {
            node.getArgs()[0]->accept(*this);
            auto expVal = m_lastValue;
            if (atomicClassName == "AtomicI64" && expVal && expVal->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(expVal, Type::getI64(), nextTemp());
                emitInst(c);
                expVal = c;
            }
            node.getArgs()[1]->accept(*this);
            auto desVal = m_lastValue;
            if (atomicClassName == "AtomicI64" && desVal && desVal->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(desVal, Type::getI64(), nextTemp());
                emitInst(c);
                desVal = c;
            }
            std::shared_ptr<IRValue> succOrder = ConstantInt::get(4, Type::getI32());
            std::shared_ptr<IRValue> failOrder = ConstantInt::get(4, Type::getI32());
            if (node.getArgs().size() > 2) {
                node.getArgs()[2]->accept(*this);
                succOrder = m_lastValue;
            }
            if (node.getArgs().size() > 3) {
                node.getArgs()[3]->accept(*this);
                failOrder = m_lastValue;
            } else {
                failOrder = succOrder;
            }
            std::string cFn = (atomicClassName == "AtomicI32") ? "sph_atomic_compare_exchange_i32" :
                              (atomicClassName == "AtomicI64") ? "sph_atomic_compare_exchange_i64" : "sph_atomic_compare_exchange_bool";
            auto callInst = std::make_shared<CallInst>(cFn, std::vector<std::shared_ptr<IRValue>>{ptrVal, expVal, desVal, succOrder, failOrder}, Type::getBool(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
    }

    if (isPromise) {
        std::shared_ptr<IRValue> promiseVal = recvVal;
        const std::string& mName = node.getMethodName();
        if (mName == "resolve" || mName == "reject") {
            node.getArgs()[0]->accept(*this);
            auto val = m_lastValue;
            if (val && !val->getType()->isI64()) {
                auto c = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                emitInst(c);
                val = c;
            }
            std::string cFn = (mName == "resolve") ? "sph_promise_resolve" : "sph_promise_reject";
            auto callInst = std::make_shared<CallInst>(cFn, std::vector<std::shared_ptr<IRValue>>{promiseVal, val}, Type::getVoid(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "is_ready") {
            auto callInst = std::make_shared<CallInst>("sph_promise_is_ready", std::vector<std::shared_ptr<IRValue>>{promiseVal}, Type::getBool(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "release") {
            auto callInst = std::make_shared<CallInst>("sph_promise_release", std::vector<std::shared_ptr<IRValue>>{promiseVal}, Type::getVoid(), "");
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (mName == "get_value") {
            auto retType = node.getInferredType() ? node.getInferredType() : Type::getI64();
            auto callInst = std::make_shared<CallInst>("sph_promise_get_value", std::vector<std::shared_ptr<IRValue>>{promiseVal}, Type::getI64(), nextTemp());
            emitInst(callInst);
            if (retType->isI32()) {
                auto c = std::make_shared<CastInst>(callInst, Type::getI32(), nextTemp());
                emitInst(c);
                m_lastValue = c;
            } else {
                m_lastValue = callInst;
            }
            return;
        }
        if (mName == "await") {
            auto retType = node.getInferredType() ? node.getInferredType() : Type::getI64();
            auto callInst = std::make_shared<CallInst>("sph_promise_await", std::vector<std::shared_ptr<IRValue>>{promiseVal}, Type::getI64(), nextTemp());
            emitInst(callInst);
            if (retType->isI32()) {
                auto c = std::make_shared<CastInst>(callInst, Type::getI32(), nextTemp());
                emitInst(c);
                m_lastValue = c;
            } else {
                m_lastValue = callInst;
            }
            return;
        }
    }

    if (!isUserMethod) {
        if (node.getMethodName() == "exec") {
            std::vector<std::shared_ptr<IRValue>> args;
            args.push_back(recvVal);
            if (!node.getArgs().empty()) {
                node.getArgs()[0]->accept(*this);
                auto sqlVal = m_lastValue;
                if (sqlVal && sqlVal->getType()->isString()) sqlVal = extractStringPtr(sqlVal);
                args.push_back(sqlVal);
            } else {
                args.push_back(ConstantString::get(""));
            }
            auto callInst = std::make_shared<CallInst>("sph_pdo_exec", std::move(args), Type::getI64(), nextTemp());
            emitInst(callInst);
            m_lastValue = boxToDynamic(callInst);
            return;
        }
        if (node.getMethodName() == "query") {
            std::vector<std::shared_ptr<IRValue>> args;
            args.push_back(recvVal);
            if (!node.getArgs().empty()) {
                node.getArgs()[0]->accept(*this);
                auto sqlVal = m_lastValue;
                if (sqlVal && sqlVal->getType()->isString()) sqlVal = extractStringPtr(sqlVal);
                args.push_back(sqlVal);
            } else {
                args.push_back(ConstantString::get(""));
            }
            auto callInst = std::make_shared<CallInst>("sph_pdo_query", std::move(args), Type::getDynamic(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (node.getMethodName() == "prepare") {
            std::vector<std::shared_ptr<IRValue>> args;
            args.push_back(recvVal);
            if (!node.getArgs().empty()) {
                node.getArgs()[0]->accept(*this);
                auto sqlVal = m_lastValue;
                if (sqlVal && sqlVal->getType()->isString()) sqlVal = extractStringPtr(sqlVal);
                args.push_back(sqlVal);
            } else {
                args.push_back(ConstantString::get(""));
            }
            auto callInst = std::make_shared<CallInst>("sph_pdo_prepare", std::move(args), Type::getDynamic(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (node.getMethodName() == "lastInsertId") {
            auto callInst = std::make_shared<CallInst>("sph_pdo_last_insert_id",
                                                       std::vector<std::shared_ptr<IRValue>>{recvVal},
                                                       Type::getI64(), nextTemp());
            emitInst(callInst);
            m_lastValue = boxToDynamic(callInst);
            return;
        }
        if (node.getMethodName() == "execute") {
            std::vector<std::shared_ptr<IRValue>> args;
            args.push_back(recvVal);
            if (!node.getArgs().empty()) {
                node.getArgs()[0]->accept(*this);
                auto pVal = m_lastValue;
                if (!pVal->getType()->isDynamic()) {
                    pVal = boxToDynamic(pVal);
                }
                args.push_back(pVal);
            } else {
                args.push_back(ConstantInt::get(0, Type::getI64()));
            }
            auto callInst = std::make_shared<CallInst>("sph_pdostatement_execute", std::move(args), Type::getBool(), nextTemp());
            emitInst(callInst);
            m_lastValue = boxToDynamic(callInst);
            return;
        }
        if (node.getMethodName() == "fetch") {
            std::vector<std::shared_ptr<IRValue>> args;
            args.push_back(recvVal);
            if (!node.getArgs().empty()) {
                node.getArgs()[0]->accept(*this);
                args.push_back(m_lastValue);
            } else {
                args.push_back(ConstantInt::get(2, Type::getI32())); // PDO::FETCH_ASSOC
            }
            auto callInst = std::make_shared<CallInst>("sph_pdostatement_fetch", std::move(args), Type::getDynamic(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (node.getMethodName() == "fetchAll") {
            std::vector<std::shared_ptr<IRValue>> args;
            args.push_back(recvVal);
            if (!node.getArgs().empty()) {
                node.getArgs()[0]->accept(*this);
                args.push_back(m_lastValue);
            } else {
                args.push_back(ConstantInt::get(2, Type::getI32())); // PDO::FETCH_ASSOC
            }
            auto callInst = std::make_shared<CallInst>("sph_pdostatement_fetch_all", std::move(args), Type::getDynamic(), nextTemp());
            emitInst(callInst);
            m_lastValue = callInst;
            return;
        }
        if (node.getMethodName() == "rowCount") {
            auto callInst = std::make_shared<CallInst>("sph_pdostatement_row_count",
                                                       std::vector<std::shared_ptr<IRValue>>{recvVal},
                                                       Type::getI64(), nextTemp());
            emitInst(callInst);
            m_lastValue = boxToDynamic(callInst);
            return;
        }
        if (node.getMethodName() == "columnCount") {
            auto callInst = std::make_shared<CallInst>("sph_pdostatement_column_count",
                                                       std::vector<std::shared_ptr<IRValue>>{recvVal},
                                                       Type::getI32(), nextTemp());
            emitInst(callInst);
            m_lastValue = boxToDynamic(callInst);
            return;
        }
    }

    if (recvVal->getType()->isInterface()) {
        auto ifaceType = std::static_pointer_cast<InterfaceType>(recvVal->getType());
        int methodIdx = ifaceType->getMethodIndex(node.getMethodName());
        const auto* methodInfo = ifaceType->findMethod(node.getMethodName());
        auto returnType = methodInfo ? methodInfo->returnType : Type::getVoid();

        // 1. Load data pointer from offset 0
        auto dataField = std::make_shared<GetFieldPtrInst>(recvVal, 0, 0, Type::getI64(), nextTemp());
        emitInst(dataField);
        auto dataPtr = std::make_shared<LoadInst>(dataField, nextTemp());
        emitInst(dataPtr);

        // 2. Load vtable pointer from offset 8
        auto vtField = std::make_shared<GetFieldPtrInst>(recvVal, 1, 8, Type::getI64(), nextTemp());
        emitInst(vtField);
        auto vtPtr = std::make_shared<LoadInst>(vtField, nextTemp());
        emitInst(vtPtr);

        // 3. Index into vtable at methodIdx
        auto fnSlot = std::make_shared<GetElementPtrInst>(vtPtr, ConstantInt::get(methodIdx, Type::getI64()), 8, Type::getI64(), nextTemp());
        emitInst(fnSlot);
        auto fnPtr = std::make_shared<LoadInst>(fnSlot, nextTemp());
        emitInst(fnPtr);

        // 4. Arguments: receiver (%this) is dataPtr
        std::vector<std::shared_ptr<IRValue>> args;
        args.push_back(dataPtr);

        for (size_t i = 0; i < node.getArgs().size(); ++i) {
            node.getArgs()[i]->accept(*this);
            auto argVal = m_lastValue;
            if (methodInfo && i < methodInfo->paramTypes.size()) {
                if (methodInfo->paramTypes[i]->isInterface() && argVal->getType()->isClass()) {
                    argVal = coerceToInterface(argVal, methodInfo->paramTypes[i]);
                }
            }
            args.push_back(argVal);
        }

        // 5. Indirect call
        auto callInst = std::make_shared<CallInst>(fnPtr, std::move(args), returnType, nextTemp());
        emitInst(callInst);
        m_lastValue = callInst;
        return;
    }

    if (recvVal->getType()->isDynamic()) {
        // Find which class implements this method
        std::shared_ptr<ClassType> foundClass = nullptr;
        for (const auto& [typeName, typePtr] : m_types) {
            if (typePtr && typePtr->isClass()) {
                auto ct = std::static_pointer_cast<ClassType>(typePtr);
                if (ct->findMethod(node.getMethodName())) {
                    foundClass = ct;
                    break;
                }
            }
        }

        std::shared_ptr<Type> nativeType = foundClass ? std::static_pointer_cast<Type>(foundClass) : Type::getI64();
        auto getNative = std::make_shared<CallInst>("sph_object_get_native",
                                                     std::vector<std::shared_ptr<IRValue>>{recvVal},
                                                     nativeType, nextTemp());
        emitInst(getNative);

        std::string mangledName;
        std::shared_ptr<Type> returnType = Type::getVoid();
        const ClassMethodInfo* methodInfo = nullptr;

        if (foundClass) {
            mangledName = foundClass->getName() + "_" + node.getMethodName();
            methodInfo = foundClass->findMethod(node.getMethodName());
            if (methodInfo) returnType = methodInfo->returnType;
        } else {
            mangledName = node.getMethodName();
        }

        std::vector<std::shared_ptr<IRValue>> args;
        args.push_back(getNative);

        for (size_t i = 0; i < node.getArgs().size(); ++i) {
            node.getArgs()[i]->accept(*this);
            auto argVal = m_lastValue;
            if (methodInfo && i < methodInfo->paramTypes.size()) {
                if (methodInfo->paramTypes[i]->isInterface() && argVal->getType()->isClass()) {
                    argVal = coerceToInterface(argVal, methodInfo->paramTypes[i]);
                } else if (methodInfo->paramTypes[i]->isDynamic() && !argVal->getType()->isDynamic()) {
                    argVal = boxToDynamic(argVal);
                }
            }
            args.push_back(argVal);
        }

        auto callInst = std::make_shared<CallInst>(mangledName, std::move(args), returnType, nextTemp());
        emitInst(callInst);

        if (!returnType->isVoid() && !returnType->isDynamic()) {
            m_lastValue = boxToDynamic(callInst);
        } else {
            m_lastValue = callInst;
        }
        return;
    }

    std::shared_ptr<ClassType> classType;
    if (recvVal->getType()->isPointer()) {
        auto ptrType = std::static_pointer_cast<PointerType>(recvVal->getType());
        if (ptrType->getPointeeType() && ptrType->getPointeeType()->isClass()) {
            classType = std::static_pointer_cast<ClassType>(ptrType->getPointeeType());
        }
    } else if (recvVal->getType()->isClass()) {
        classType = std::static_pointer_cast<ClassType>(recvVal->getType());
    }
    if (!classType) {
        m_lastValue = ConstantInt::get(0, node.getInferredType() ? node.getInferredType() : Type::getVoid());
        return;
    }
    std::string mangledName = classType->getName() + "_" + node.getMethodName();

    std::vector<std::shared_ptr<IRValue>> args;
    args.push_back(recvVal);

    auto canonicalClass = resolveCanonicalClass(classType);
    const ClassMethodInfo* methodInfo = canonicalClass ? canonicalClass->findMethod(node.getMethodName()) : nullptr;
    if (!methodInfo && classType) {
        methodInfo = classType->findMethod(node.getMethodName());
    }
    std::shared_ptr<Type> returnType = methodInfo ? methodInfo->returnType : nullptr;
    if (!returnType && m_module) {
        if (auto* irFn = m_module->getFunction(mangledName)) {
            returnType = irFn->getReturnType();
        }
    }
    if (!returnType && node.getInferredType()) {
        returnType = node.getInferredType();
    }
    if (!returnType) {
        returnType = Type::getVoid();
    }

    for (size_t i = 0; i < node.getArgs().size(); ++i) {
        node.getArgs()[i]->accept(*this);
        auto argVal = m_lastValue;
        consumeTempDrop(argVal);
        if (auto* argVar = dynamic_cast<VariableExpr*>(node.getArgs()[i].get())) {
            bool isMoveParam = (methodInfo && i < methodInfo->paramTypes.size() &&
                                methodInfo->paramTypes[i] && methodInfo->paramTypes[i]->isMoveOnly());
            if ((argVal && argVal->getType()->isMoveOnly()) || isMoveParam) {
                markVarMoved(argVar->getName());
            }
        }
        if (methodInfo && i < methodInfo->paramTypes.size()) {
            if (methodInfo->paramTypes[i]->isInterface() && argVal->getType()->isClass()) {
                argVal = coerceToInterface(argVal, methodInfo->paramTypes[i]);
            } else if (methodInfo->paramTypes[i]->isDynamic() && !argVal->getType()->isDynamic()) {
                argVal = boxToDynamic(argVal);
            } else if (methodInfo->paramTypes[i]->isI64() && argVal->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(argVal, Type::getI64(), nextTemp());
                emitInst(c);
                argVal = c;
            } else if (methodInfo->paramTypes[i]->isF64() && (argVal->getType()->isI32() || argVal->getType()->isI64())) {
                auto c = std::make_shared<CastInst>(argVal, Type::getF64(), nextTemp());
                emitInst(c);
                argVal = c;
            }
        }
        args.push_back(argVal);
    }

    auto callInst = std::make_shared<CallInst>(mangledName, std::move(args), returnType, nextTemp());
    emitInst(callInst);
    if (returnType && returnType->needsDrop()) {
        trackTempDrop(callInst, returnType);
    }
    m_lastValue = callInst;
}

void IRGenerator::visit(InterfaceDecl& /*node*/) {
    // Processed during pre-registration in generate()
}

void IRGenerator::visit(RcNewExpr& node) {
    auto innerType = node.getValue().getInferredType();
    if (!innerType) {
        innerType = Type::getVoid();
    }
    size_t allocSize = innerType->getSize();
    if (allocSize == 0) allocSize = 1;

    auto rcPtr = std::make_shared<RcAllocInst>(innerType, allocSize, nextTemp());
    emitInst(rcPtr);

    if (auto* structInit = dynamic_cast<StructInitExpr*>(&node.getValue())) {
        auto structType = std::static_pointer_cast<StructType>(innerType);
        for (auto& f : structInit->getFields()) {
            const auto* member = structType->findMember(f.first);
            int fieldIdx = structType->getMemberIndex(f.first);
            f.second->accept(*this);
            auto val = m_lastValue;
            consumeTempDrop(val);
            if (auto* rv = dynamic_cast<VariableExpr*>(f.second.get())) {
                if (member->type->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                    markVarMoved(rv->getName());
                }
            }

            auto fieldPtr = std::make_shared<GetFieldPtrInst>(rcPtr, fieldIdx, member->offset, member->type, nextTemp());
            emitInst(fieldPtr);
            if (isValueAggregate(member->type) || member->type->isClass()) {
                emitAggregateCopy(fieldPtr, val, member->type);
            } else {
                emitInst(std::make_shared<StoreInst>(val, fieldPtr));
            }
        }
    } else {
        node.getValue().accept(*this);
        auto val = m_lastValue;
        consumeTempDrop(val);
        if (auto* rv = dynamic_cast<VariableExpr*>(&node.getValue())) {
            if (innerType->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                markVarMoved(rv->getName());
            }
        }
        if (isValueAggregate(innerType) || innerType->isClass()) {
            emitAggregateCopy(rcPtr, val, innerType);
        } else {
            emitInst(std::make_shared<StoreInst>(val, rcPtr));
        }
    }

    trackTempDrop(rcPtr, RcType::get(innerType));
    m_lastValue = rcPtr;
}

void IRGenerator::visit(RcCountExpr& node) {
    node.getPointer().accept(*this);
    auto ptrVal = m_lastValue;
    auto callInst = std::make_shared<CallInst>("sph_rc_count", std::vector<std::shared_ptr<IRValue>>{ptrVal}, Type::getI64(), nextTemp());
    emitInst(callInst);
    m_lastValue = callInst;
}

void IRGenerator::visit(ArcNewExpr& node) {
    auto innerType = node.getValue().getInferredType();
    if (!innerType) {
        innerType = Type::getVoid();
    }
    size_t allocSize = innerType->getSize();
    if (allocSize == 0) allocSize = 1;

    auto arcPtr = std::make_shared<ArcAllocInst>(innerType, allocSize, nextTemp());
    emitInst(arcPtr);

    if (auto* structInit = dynamic_cast<StructInitExpr*>(&node.getValue())) {
        auto structType = std::static_pointer_cast<StructType>(innerType);
        for (auto& f : structInit->getFields()) {
            const auto* member = structType->findMember(f.first);
            int fieldIdx = structType->getMemberIndex(f.first);
            f.second->accept(*this);
            auto val = m_lastValue;
            consumeTempDrop(val);
            if (auto* rv = dynamic_cast<VariableExpr*>(f.second.get())) {
                if (member->type->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                    markVarMoved(rv->getName());
                }
            }

            auto fieldPtr = std::make_shared<GetFieldPtrInst>(arcPtr, fieldIdx, member->offset, member->type, nextTemp());
            emitInst(fieldPtr);
            if (isValueAggregate(member->type) || member->type->isClass()) {
                emitAggregateCopy(fieldPtr, val, member->type);
            } else {
                emitInst(std::make_shared<StoreInst>(val, fieldPtr));
            }
        }
    } else {
        node.getValue().accept(*this);
        auto val = m_lastValue;
        consumeTempDrop(val);
        if (auto* rv = dynamic_cast<VariableExpr*>(&node.getValue())) {
            if (innerType->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                markVarMoved(rv->getName());
            }
        }
        if (isValueAggregate(innerType) || innerType->isClass()) {
            emitAggregateCopy(arcPtr, val, innerType);
        } else {
            emitInst(std::make_shared<StoreInst>(val, arcPtr));
        }
    }

    trackTempDrop(arcPtr, ArcType::get(innerType));
    m_lastValue = arcPtr;
}

void IRGenerator::visit(ArcCountExpr& node) {
    node.getPointer().accept(*this);
    auto ptrVal = m_lastValue;
    auto callInst = std::make_shared<CallInst>("sph_arc_count", std::vector<std::shared_ptr<IRValue>>{ptrVal}, Type::getI64(), nextTemp());
    emitInst(callInst);
    m_lastValue = callInst;
}

void IRGenerator::visit(ArcCloneExpr& node) {
    node.getPointer().accept(*this);
    auto ptrVal = m_lastValue;
    emitInst(std::make_shared<ArcRetainInst>(ptrVal));
    m_lastValue = ptrVal;
}

void IRGenerator::visit(BoxNewExpr& node) {
    auto innerType = node.getValue().getInferredType();
    if (!innerType) {
        innerType = Type::getVoid();
    }
    size_t allocSize = innerType->getSize();
    if (allocSize == 0) allocSize = 1;

    auto allocSizeVal = ConstantInt::get(static_cast<int64_t>(allocSize), Type::getI64());
    auto boxPtr = std::make_shared<CallInst>("sph_alloc", std::vector<std::shared_ptr<IRValue>>{allocSizeVal}, BoxType::get(innerType), nextTemp());
    emitInst(boxPtr);

    if (auto* structInit = dynamic_cast<StructInitExpr*>(&node.getValue())) {
        auto structType = std::static_pointer_cast<StructType>(innerType);
        for (auto& f : structInit->getFields()) {
            const auto* member = structType->findMember(f.first);
            int fieldIdx = structType->getMemberIndex(f.first);
            f.second->accept(*this);
            auto val = m_lastValue;
            consumeTempDrop(val);
            if (auto* rv = dynamic_cast<VariableExpr*>(f.second.get())) {
                if (member->type->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                    markVarMoved(rv->getName());
                }
            }

            auto fieldPtr = std::make_shared<GetFieldPtrInst>(boxPtr, fieldIdx, member->offset, member->type, nextTemp());
            emitInst(fieldPtr);
            if (isValueAggregate(member->type) || member->type->isClass()) {
                emitAggregateCopy(fieldPtr, val, member->type);
            } else {
                emitInst(std::make_shared<StoreInst>(val, fieldPtr));
            }
        }
    } else {
        node.getValue().accept(*this);
        auto val = m_lastValue;
        consumeTempDrop(val);
        if (auto* rv = dynamic_cast<VariableExpr*>(&node.getValue())) {
            if (innerType->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                markVarMoved(rv->getName());
            }
        }
        if (isValueAggregate(innerType) || innerType->isClass()) {
            emitAggregateCopy(boxPtr, val, innerType);
        } else {
            emitInst(std::make_shared<StoreInst>(val, boxPtr));
        }
    }

    trackTempDrop(boxPtr, BoxType::get(innerType));
    m_lastValue = boxPtr;
}

std::shared_ptr<IRValue> IRGenerator::emitArenaAlloc(std::shared_ptr<IRValue> arenaVal, ExprAST& valueExpr) {
    auto innerType = valueExpr.getInferredType();
    if (!innerType) {
        innerType = Type::getVoid();
    }
    size_t allocSize = innerType->getSize();
    if (allocSize == 0) allocSize = 1;
    size_t align = innerType->getAlignment();
    if (align == 0) align = 8;

    auto allocSizeVal = ConstantInt::get(static_cast<int64_t>(allocSize), Type::getI64());
    auto alignVal = ConstantInt::get(static_cast<int64_t>(align), Type::getI64());

    auto arenaAlloc = std::make_shared<CallInst>(
        "sph_arena_alloc",
        std::vector<std::shared_ptr<IRValue>>{arenaVal, allocSizeVal, alignVal},
        PointerType::get(innerType),
        nextTemp()
    );
    emitInst(arenaAlloc);

    if (auto* structInit = dynamic_cast<StructInitExpr*>(&valueExpr)) {
        auto structType = std::static_pointer_cast<StructType>(innerType);
        for (auto& f : structInit->getFields()) {
            const auto* member = structType->findMember(f.first);
            int fieldIdx = structType->getMemberIndex(f.first);
            f.second->accept(*this);
            auto val = m_lastValue;
            consumeTempDrop(val);
            if (auto* rv = dynamic_cast<VariableExpr*>(f.second.get())) {
                if (member->type->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                    markVarMoved(rv->getName());
                }
            }

            auto fieldPtr = std::make_shared<GetFieldPtrInst>(arenaAlloc, fieldIdx, member->offset, member->type, nextTemp());
            emitInst(fieldPtr);
            if (isValueAggregate(member->type) || member->type->isClass()) {
                emitAggregateCopy(fieldPtr, val, member->type);
            } else {
                emitInst(std::make_shared<StoreInst>(val, fieldPtr));
            }
        }
    } else {
        valueExpr.accept(*this);
        auto val = m_lastValue;
        consumeTempDrop(val);
        if (auto* rv = dynamic_cast<VariableExpr*>(&valueExpr)) {
            if (innerType->isMoveOnly() || (val && val->getType()->isMoveOnly())) {
                markVarMoved(rv->getName());
            }
        }
        if (isValueAggregate(innerType) || innerType->isClass()) {
            emitAggregateCopy(arenaAlloc, val, innerType);
        } else {
            emitInst(std::make_shared<StoreInst>(val, arenaAlloc));
        }
    }

    return arenaAlloc;
}

void IRGenerator::visit(ArenaNewExpr& node) {
    std::shared_ptr<IRValue> capVal;
    if (node.hasCapacity()) {
        node.getCapacity().accept(*this);
        capVal = m_lastValue;
        if (auto* cInt = dynamic_cast<ConstantInt*>(capVal.get())) {
            capVal = ConstantInt::get(cInt->getValue(), Type::getI64());
        } else if (capVal->getType()->getSize() < 8) {
            auto castInst = std::make_shared<CastInst>(capVal, Type::getI64(), nextTemp());
            emitInst(castInst);
            capVal = castInst;
        }
    } else {
        capVal = ConstantInt::get(0, Type::getI64());
    }
    auto callInst = std::make_shared<CallInst>("sph_arena_create", std::vector<std::shared_ptr<IRValue>>{capVal}, ArenaType::get(), nextTemp());
    emitInst(callInst);
    m_lastValue = callInst;
}

void IRGenerator::visit(ArenaAllocExpr& node) {
    node.getArena().accept(*this);
    auto arenaVal = m_lastValue;
    m_lastValue = emitArenaAlloc(arenaVal, node.getValue());
}

void IRGenerator::visit(ArenaResetExpr& node) {
    node.getArena().accept(*this);
    auto arenaVal = m_lastValue;
    auto callInst = std::make_shared<CallInst>("sph_arena_reset", std::vector<std::shared_ptr<IRValue>>{arenaVal}, Type::getVoid(), nextTemp());
    emitInst(callInst);
    m_lastValue = callInst;
}

void IRGenerator::visit(ArenaDestroyExpr& node) {
    node.getArena().accept(*this);
    auto arenaVal = m_lastValue;
    auto callInst = std::make_shared<CallInst>("sph_arena_destroy", std::vector<std::shared_ptr<IRValue>>{arenaVal}, Type::getVoid(), nextTemp());
    emitInst(callInst);
    m_lastValue = callInst;
}

void IRGenerator::visit(VecNewExpr& node) {
    auto vecType = std::static_pointer_cast<VectorType>(node.getInferredType());
    auto elemType = vecType ? vecType->getElementType() : Type::getI32();
    size_t elemSize = elemType ? elemType->getSize() : 8;
    if (elemSize == 0) elemSize = 1;

    std::shared_ptr<IRValue> capVal;
    if (node.hasCapacity()) {
        node.getCapacity().accept(*this);
        capVal = m_lastValue;
        if (auto* cInt = dynamic_cast<ConstantInt*>(capVal.get())) {
            capVal = ConstantInt::get(cInt->getValue(), Type::getI64());
        } else if (capVal->getType()->getSize() < 8) {
            auto castInst = std::make_shared<CastInst>(capVal, Type::getI64(), nextTemp());
            emitInst(castInst);
            capVal = castInst;
        }
    } else {
        capVal = ConstantInt::get(4, Type::getI64());
    }

    auto elemSizeVal = ConstantInt::get(static_cast<int64_t>(elemSize), Type::getI64());
    auto callInst = std::make_shared<CallInst>("sph_vec_create", std::vector<std::shared_ptr<IRValue>>{elemSizeVal, capVal}, node.getInferredType(), nextTemp());
    emitInst(callInst);
    m_lastValue = callInst;
}

void IRGenerator::visit(NewExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    std::string className = node.getClassName();
    if (className == "Atomic<i32>") className = "AtomicI32";
    else if (className == "Atomic<i64>") className = "AtomicI64";
    else if (className == "Atomic<bool>") className = "AtomicBool";

    if (className == "Promise" || (className.rfind("Promise<", 0) == 0 && className.back() == '>')) {
        auto callInst = std::make_shared<CallInst>("sph_promise_create", std::vector<std::shared_ptr<IRValue>>{}, node.getInferredType() ? node.getInferredType() : Type::getI64(), nextTemp());
        emitInst(callInst);
        m_lastValue = callInst;
        return;
    }

    if (className == "AtomicI32" || className == "AtomicI64" || className == "AtomicBool") {
        auto it = m_types.find(className);
        auto classType = (it != m_types.end()) ? std::static_pointer_cast<ClassType>(it->second) : nullptr;
        if (!classType) return;

        auto elemType = classType->getMembers()[0].type;
        auto allocaInst = std::make_shared<AllocaInst>(classType, nextTemp());
        emitInst(allocaInst);

        auto fieldPtr = std::make_shared<GetFieldPtrInst>(allocaInst, 0, 0, elemType, nextTemp());
        emitInst(fieldPtr);

        std::shared_ptr<IRValue> initVal = nullptr;
        if (!node.getArgs().empty()) {
            node.getArgs()[0]->accept(*this);
            initVal = m_lastValue;
            if (elemType->isI64() && initVal && initVal->getType()->isI32()) {
                auto c = std::make_shared<CastInst>(initVal, Type::getI64(), nextTemp());
                emitInst(c);
                initVal = c;
            }
        } else {
            if (elemType->isBoolean()) initVal = ConstantBool::get(false);
            else initVal = ConstantInt::get(0, elemType);
        }
        emitInst(std::make_shared<StoreInst>(initVal, fieldPtr));
        m_lastValue = allocaInst;
        return;
    }

    if (node.getClassName() == "PDO") {
        std::vector<std::shared_ptr<IRValue>> args;
        for (auto& arg : node.getArgs()) {
            arg->accept(*this);
            auto a = m_lastValue;
            if (a && a->getType()->isString()) {
                a = extractStringPtr(a);
            }
            args.push_back(a);
        }
        while (args.size() < 3) {
            args.push_back(ConstantInt::get(0, Type::getI64()));
        }
        auto callInst = std::make_shared<CallInst>("sph_pdo_open", std::move(args), Type::getDynamic(), nextTemp());
        emitInst(callInst);
        m_lastValue = callInst;
        return;
    }

    if (className == "f32x4" || className == "i32x4" || className == "f64x2" || className == "i64x2") {
        auto vecType = (className == "f32x4") ? Type::getF32x4() :
                       (className == "i32x4") ? Type::getI32x4() :
                       (className == "f64x2") ? Type::getF64x2() : Type::getI64x2();
        auto allocaInst = std::make_shared<AllocaInst>(vecType, nextTemp());
        emitInst(allocaInst);

        std::vector<std::shared_ptr<IRValue>> argVals;
        for (auto& arg : node.getArgs()) {
            arg->accept(*this);
            argVals.push_back(m_lastValue);
        }

        size_t count = vecType->getMembers().size();
        for (size_t i = 0; i < count; ++i) {
            const auto& m = vecType->getMembers()[i];
            auto fieldPtr = std::make_shared<GetFieldPtrInst>(allocaInst, static_cast<int>(i), m.offset, m.type, nextTemp());
            emitInst(fieldPtr);
            std::shared_ptr<IRValue> val = nullptr;
            if (argVals.size() == count) val = argVals[i];
            else if (argVals.size() == 1) val = argVals[0];
            else {
                if (m.type->isFloatingPoint()) val = ConstantFloat::get(0.0, m.type);
                else val = ConstantInt::get(0, m.type);
            }
            if (val) {
                if (m.type->isF32() && val->getType() != Type::getF32()) {
                    if (val->isConstant()) {
                        val = ConstantFloat::get(std::stof(val->getName()), Type::getF32());
                    } else {
                        auto c = std::make_shared<CastInst>(val, Type::getF32(), nextTemp());
                        emitInst(c);
                        val = c;
                    }
                } else if (m.type->isF64() && val->getType() != Type::getF64()) {
                    if (val->isConstant()) {
                        val = ConstantFloat::get(std::stod(val->getName()), Type::getF64());
                    } else {
                        auto c = std::make_shared<CastInst>(val, Type::getF64(), nextTemp());
                        emitInst(c);
                        val = c;
                    }
                } else if (m.type->isI32() && val->getType() != Type::getI32()) {
                    if (val->isConstant()) {
                        val = ConstantInt::get(std::stoi(val->getName()), Type::getI32());
                    } else {
                        auto c = std::make_shared<CastInst>(val, Type::getI32(), nextTemp());
                        emitInst(c);
                        val = c;
                    }
                } else if (m.type->isI64() && val->getType() != Type::getI64()) {
                    if (val->isConstant()) {
                        val = ConstantInt::get(std::stoll(val->getName()), Type::getI64());
                    } else {
                        auto c = std::make_shared<CastInst>(val, Type::getI64(), nextTemp());
                        emitInst(c);
                        val = c;
                    }
                }
            }
            emitInst(std::make_shared<StoreInst>(val, fieldPtr));
        }
        m_lastValue = allocaInst;
        return;
    }

    auto classType = std::static_pointer_cast<ClassType>(node.getInferredType());
    if (!classType) {
        auto it = m_types.find(node.getClassName());
        if (it != m_types.end() && it->second && it->second->isClass()) {
            classType = std::static_pointer_cast<ClassType>(it->second);
        }
    }
    if (!classType) return;

    auto allocaInst = std::make_shared<AllocaInst>(classType, nextTemp());
    emitInst(allocaInst);

    // Initialize all fields to default / null / zero
    for (size_t i = 0; i < classType->getMembers().size(); ++i) {
        const auto& m = classType->getMembers()[i];
        auto fieldPtr = std::make_shared<GetFieldPtrInst>(allocaInst, static_cast<int>(i), m.offset, m.type, nextTemp());
        emitInst(fieldPtr);

        std::shared_ptr<IRValue> defaultVal = nullptr;
        if (m.type->isDynamic()) {
            defaultVal = boxToDynamic(nullptr);
        } else if (m.type->isNumeric()) {
            defaultVal = ConstantInt::get(0, m.type);
        } else if (m.type->isBoolean()) {
            defaultVal = ConstantBool::get(false);
        } else if (m.type->isString()) {
            auto emptySlice = makeStringSliceFromLiteral("");
            emitAggregateCopy(fieldPtr, emptySlice, m.type);
        } else if (m.type->isStringBuf()) {
            emitInst(std::make_shared<CallInst>("sph_string_buf_init", std::vector<std::shared_ptr<IRValue>>{fieldPtr}, Type::getVoid(), nextTemp()));
        }
        if (defaultVal) {
            emitInst(std::make_shared<StoreInst>(defaultVal, fieldPtr));
        }
    }

    // Check for constructor (__construct or ClassName)
    const ClassMethodInfo* ctor = classType->findMethod("__construct");
    std::string ctorName = classType->getName() + "___construct";
    if (!ctor) {
        ctor = classType->findMethod(node.getClassName());
        ctorName = classType->getName() + "_" + node.getClassName();
    }

    if (ctor) {
        std::vector<std::shared_ptr<IRValue>> args;
        args.push_back(allocaInst);

        for (size_t i = 0; i < node.getArgs().size(); ++i) {
            node.getArgs()[i]->accept(*this);
            auto argVal = m_lastValue;
            consumeTempDrop(argVal);
            if (auto* rv = dynamic_cast<VariableExpr*>(node.getArgs()[i].get())) {
                bool isMoveParam = (i < ctor->paramTypes.size() && ctor->paramTypes[i] && ctor->paramTypes[i]->isMoveOnly());
                if ((argVal && argVal->getType()->isMoveOnly()) || isMoveParam) {
                    markVarMoved(rv->getName());
                }
            }
            if (i < ctor->paramTypes.size()) {
                if (ctor->paramTypes[i]->isInterface() && argVal->getType()->isClass()) {
                    argVal = coerceToInterface(argVal, ctor->paramTypes[i]);
                } else if (ctor->paramTypes[i]->isDynamic() && !argVal->getType()->isDynamic()) {
                    argVal = boxToDynamic(argVal);
                }
            }
            args.push_back(argVal);
        }

        auto ctorCall = std::make_shared<CallInst>(ctorName, std::move(args), ctor->returnType, nextTemp());
        emitInst(ctorCall);
    }

    if (classType->needsDrop()) {
        trackTempDrop(allocaInst, classType);
    }
    m_lastValue = allocaInst;
}

void IRGenerator::visit(AwaitExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    node.getExpr().accept(*this);
    auto promiseVal = m_lastValue;
    if (!promiseVal) return;

    auto retType = node.getInferredType() ? node.getInferredType() : Type::getI64();
    auto callInst = std::make_shared<CallInst>("sph_promise_await", std::vector<std::shared_ptr<IRValue>>{promiseVal}, Type::getI64(), nextTemp());
    emitInst(callInst);

    if (retType->isI32()) {
        auto c = std::make_shared<CastInst>(callInst, Type::getI32(), nextTemp());
        emitInst(c);
        m_lastValue = c;
    } else {
        m_lastValue = callInst;
    }
}

void IRGenerator::visit(TryPropagateExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    node.getExpr().accept(*this);
    auto innerVal = m_lastValue;
    if (!innerVal || !m_currentFunction) return;

    consumeTempDrop(innerVal);
    if (auto* innerVar = dynamic_cast<VariableExpr*>(&node.getExpr())) {
        if (innerVal->getType()->isMoveOnly()) {
            markVarMoved(innerVar->getName());
        }
    }

    if (innerVal->getType()->isResult()) {
        auto innerRes = std::static_pointer_cast<ResultType>(innerVal->getType());
        auto tagPtr = std::make_shared<GetFieldPtrInst>(innerVal, 0, 0, Type::getU8(), nextTemp());
        emitInst(tagPtr);
        auto tagVal = std::make_shared<LoadInst>(tagPtr, nextTemp());
        emitInst(tagVal);
        auto isErr = std::make_shared<BinaryInst>(IROpcode::NotEqual, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
        emitInst(isErr);

        auto* errBlock = m_currentFunction->createBlock("try.err");
        auto* okBlock = m_currentFunction->createBlock("try.ok");
        emitInst(std::make_shared<CondBranchInst>(isErr, errBlock, okBlock));

        auto savedTempDrops = m_pendingTempDrops;
        m_currentBlock = errBlock;
        auto outerRetType = m_currentFunction->getReturnType();
        auto retSlot = std::make_shared<AllocaInst>(outerRetType, nextTemp());
        emitInst(retSlot);
        auto retTagPtr = std::make_shared<GetFieldPtrInst>(retSlot, 0, 0, Type::getU8(), nextTemp());
        emitInst(retTagPtr);
        emitInst(std::make_shared<StoreInst>(ConstantInt::get(1, Type::getU8()), retTagPtr));
        if (outerRetType && outerRetType->isResult()) {
            auto outerRes = std::static_pointer_cast<ResultType>(outerRetType);
            auto errType = outerRes->getErrType();
            if (errType && !errType->isVoid() && innerRes->getErrType() && !innerRes->getErrType()->isVoid()) {
                auto srcErrPtr = std::make_shared<GetFieldPtrInst>(innerVal, 1, innerRes->getPayloadOffset(), innerRes->getErrType(), nextTemp());
                emitInst(srcErrPtr);
                auto dstErrPtr = std::make_shared<GetFieldPtrInst>(retSlot, 1, outerRes->getPayloadOffset(), errType, nextTemp());
                emitInst(dstErrPtr);
                if (isValueAggregate(errType) || (errType->isClass() && errType->getSize() > 0)) {
                    emitAggregateCopy(dstErrPtr, srcErrPtr, errType);
                } else {
                    std::shared_ptr<IRValue> eVal = std::make_shared<LoadInst>(srcErrPtr, nextTemp());
                    emitInst(std::static_pointer_cast<IRInstruction>(eVal));
                    if (errType->isI64() && eVal->getType()->isI32()) {
                        auto cast = std::make_shared<CastInst>(eVal, Type::getI64(), nextTemp());
                        emitInst(cast);
                        eVal = cast;
                    }
                    emitInst(std::make_shared<StoreInst>(eVal, dstErrPtr));
                }
            }
        }
        flushTempDrops();
        emitFunctionReturnCleanups("");
        emitInst(std::make_shared<RetInst>(retSlot));

        m_pendingTempDrops = std::move(savedTempDrops);
        m_currentBlock = okBlock;
        auto okType = innerRes->getOkType();
        if (!okType || okType->isVoid()) {
            m_lastValue = nullptr;
            return;
        }
        auto okPtr = std::make_shared<GetFieldPtrInst>(innerVal, 1, innerRes->getPayloadOffset(), okType, nextTemp());
        emitInst(okPtr);
        if (isValueAggregate(okType) || (okType->isClass() && okType->getSize() > 0)) {
            auto outSlot = std::make_shared<AllocaInst>(okType, nextTemp());
            emitInst(outSlot);
            emitAggregateCopy(outSlot, okPtr, okType);
            if (okType->needsDrop()) trackTempDrop(outSlot, okType);
            m_lastValue = outSlot;
        } else {
            auto okVal = std::make_shared<LoadInst>(okPtr, nextTemp());
            emitInst(okVal);
            if (okType->needsDrop()) trackTempDrop(okVal, okType);
            m_lastValue = okVal;
        }
        return;
    }

    if (innerVal->getType()->isOption()) {
        auto innerOpt = std::static_pointer_cast<OptionType>(innerVal->getType());
        auto tagPtr = std::make_shared<GetFieldPtrInst>(innerVal, 0, 0, Type::getU8(), nextTemp());
        emitInst(tagPtr);
        auto tagVal = std::make_shared<LoadInst>(tagPtr, nextTemp());
        emitInst(tagVal);
        auto isNone = std::make_shared<BinaryInst>(IROpcode::Equal, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
        emitInst(isNone);

        auto* noneBlock = m_currentFunction->createBlock("try.none");
        auto* someBlock = m_currentFunction->createBlock("try.some");
        emitInst(std::make_shared<CondBranchInst>(isNone, noneBlock, someBlock));

        auto savedTempDrops = m_pendingTempDrops;
        m_currentBlock = noneBlock;
        auto outerRetType = m_currentFunction->getReturnType();
        auto retSlot = std::make_shared<AllocaInst>(outerRetType, nextTemp());
        emitInst(retSlot);
        auto retTagPtr = std::make_shared<GetFieldPtrInst>(retSlot, 0, 0, Type::getU8(), nextTemp());
        emitInst(retTagPtr);
        emitInst(std::make_shared<StoreInst>(ConstantInt::get(0, Type::getU8()), retTagPtr));
        flushTempDrops();
        emitFunctionReturnCleanups("");
        emitInst(std::make_shared<RetInst>(retSlot));

        m_pendingTempDrops = std::move(savedTempDrops);
        m_currentBlock = someBlock;
        auto valType = innerOpt->getValueType();
        if (!valType || valType->isVoid()) {
            m_lastValue = nullptr;
            return;
        }
        auto payPtr = std::make_shared<GetFieldPtrInst>(innerVal, 1, innerOpt->getPayloadOffset(), valType, nextTemp());
        emitInst(payPtr);
        if (isValueAggregate(valType) || (valType->isClass() && valType->getSize() > 0)) {
            auto outSlot = std::make_shared<AllocaInst>(valType, nextTemp());
            emitInst(outSlot);
            emitAggregateCopy(outSlot, payPtr, valType);
            if (valType->needsDrop()) trackTempDrop(outSlot, valType);
            m_lastValue = outSlot;
        } else {
            auto someVal = std::make_shared<LoadInst>(payPtr, nextTemp());
            emitInst(someVal);
            if (valType->needsDrop()) trackTempDrop(someVal, valType);
            m_lastValue = someVal;
        }
        return;
    }
}

void IRGenerator::visit(SizeofExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    auto t = resolveType(node.getTypeName());
    size_t size = t ? t->getSize() : 0;
    m_lastValue = ConstantInt::get(static_cast<int64_t>(size), Type::getI64());
}

void IRGenerator::visit(ClosureExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    static size_t closureCounter = 0;
    std::string closureName = "__closure_" + std::to_string(closureCounter++);

    const auto& captures = node.getCaptures();
    bool hasCaptures = !captures.empty();

    std::vector<StructMember> envMembers;
    std::shared_ptr<StructType> envStructType = nullptr;
    std::shared_ptr<IRValue> envPtrVal = nullptr;

    if (hasCaptures) {
        for (const auto& cap : captures) {
            envMembers.push_back(StructMember{cap.name, cap.type, 0});
        }
        envStructType = StructType::get(closureName + "_env", envMembers);
        size_t envSize = std::max<size_t>(8, envStructType->getSize());
        envPtrVal = std::make_shared<CallInst>(
            "sph_alloc",
            std::vector<std::shared_ptr<IRValue>>{ConstantInt::get(static_cast<int64_t>(envSize), Type::getI64())},
            PointerType::get(envStructType), nextTemp());
        emitInst(std::static_pointer_cast<IRInstruction>(envPtrVal));

        for (size_t i = 0; i < captures.size(); ++i) {
            const auto& cap = captures[i];
            const auto& m = envStructType->getMembers()[i];
            auto outerSlot = getVariable(cap.name);
            if (!outerSlot) continue;
            std::shared_ptr<IRValue> capVal = outerSlot;
            if (!isValueAggregate(cap.type) && !(cap.type->isClass() && cap.type->getSize() > 0)) {
                auto loaded = std::make_shared<LoadInst>(outerSlot, nextTemp());
                emitInst(loaded);
                capVal = loaded;
            }
            auto dstPtr = std::make_shared<GetFieldPtrInst>(envPtrVal, static_cast<int>(i), m.offset, m.type, nextTemp());
            emitInst(dstPtr);
            if (isValueAggregate(m.type) || (m.type->isClass() && m.type->getSize() > 0)) {
                emitAggregateCopy(dstPtr, capVal, m.type);
            } else {
                emitInst(std::make_shared<StoreInst>(capVal, dstPtr));
            }
        }
    }

    auto retType = resolveType(node.getReturnType());
    if (!retType) retType = Type::getVoid();

    std::vector<std::shared_ptr<IRParameter>> params;
    size_t paramIdx = 0;
    if (hasCaptures) {
        params.push_back(std::make_shared<IRParameter>(PointerType::get(envStructType), "%__env", paramIdx++));
    }
    for (const auto& p : node.getParams()) {
        auto pt = resolveType(p.type);
        if (!pt) pt = Type::getI64();
        if (p.isByRef) pt = PointerType::get(pt);
        params.push_back(std::make_shared<IRParameter>(pt, "%arg_" + p.name, paramIdx++));
    }

    // Save outer generator state
    auto* savedFn = m_currentFunction;
    auto* savedBb = m_currentBlock;
    auto savedCounter = m_tempCounter;
    auto savedScopes = std::move(m_variableScopes);
    auto savedCleanups = std::move(m_cleanupScopes);
    auto savedTempDrops = std::move(m_pendingTempDrops);
    auto savedByRef = std::move(m_byRefVars);
    auto savedLoops = std::move(m_loopStack);

    m_variableScopes.clear();
    m_cleanupScopes.clear();
    m_pendingTempDrops.clear();
    m_byRefVars.clear();
    m_loopStack.clear();
    m_tempCounter = 0;

    auto irFn = std::make_unique<IRFunction>(closureName, retType, params);
    irFn->setLocation(node.getSpan().start);
    m_currentFunction = irFn.get();
    m_module->addFunction(std::move(irFn));
    m_currentBlock = m_currentFunction->createBlock("entry");

    pushScope();
    if (hasCaptures) {
        auto envParam = params[0];
        for (size_t i = 0; i < captures.size(); ++i) {
            const auto& cap = captures[i];
            const auto& m = envStructType->getMembers()[i];
            auto fieldPtr = std::make_shared<GetFieldPtrInst>(envParam, static_cast<int>(i), m.offset, m.type, nextTemp());
            emitInst(fieldPtr);
            if (isValueAggregate(m.type) || (m.type->isClass() && m.type->getSize() > 0)) {
                auto capSlot = std::make_shared<AllocaInst>(m.type, "%cap_" + cap.name);
                emitInst(capSlot);
                emitAggregateCopy(capSlot, fieldPtr, m.type);
                setVariable(cap.name, capSlot);
            } else {
                auto lVal = std::make_shared<LoadInst>(fieldPtr, nextTemp());
                emitInst(lVal);
                auto capSlot = std::make_shared<AllocaInst>(m.type, "%cap_" + cap.name);
                emitInst(capSlot);
                emitInst(std::make_shared<StoreInst>(lVal, capSlot));
                setVariable(cap.name, capSlot);
            }
        }
    }

    size_t pOffset = hasCaptures ? 1 : 0;
    for (size_t i = 0; i < node.getParams().size(); ++i) {
        const auto& param = params[i + pOffset];
        const std::string& origName = node.getParams()[i].name;
        if (node.getParams()[i].isByRef) {
            m_byRefVars.insert(origName);
            setVariable(origName, param);
        } else if (isValueAggregate(param->getType()) || param->getType()->isClass()) {
            setVariable(origName, param);
        } else {
            auto allocaInst = std::make_shared<AllocaInst>(param->getType(), "%var_" + origName);
            emitInst(allocaInst);
            emitInst(std::make_shared<StoreInst>(param, allocaInst));
            setVariable(origName, allocaInst);
        }
    }

    node.getBody().accept(*this);

    if (m_currentBlock && !m_currentBlock->hasTerminator()) {
        flushTempDrops();
        emitFunctionReturnCleanups("");
        if (retType->isVoid()) {
            emitInst(std::make_shared<RetInst>());
        } else if (isValueAggregate(retType) || retType->isClass()) {
            auto tmp = std::make_shared<AllocaInst>(retType, nextTemp());
            emitInst(tmp);
            emitInst(std::make_shared<RetInst>(tmp));
        } else {
            emitInst(std::make_shared<RetInst>(ConstantInt::get(0, retType)));
        }
    }
    popScope();

    // Restore outer generator state
    m_currentFunction = savedFn;
    m_currentBlock = savedBb;
    m_tempCounter = savedCounter;
    m_variableScopes = std::move(savedScopes);
    m_cleanupScopes = std::move(savedCleanups);
    m_pendingTempDrops = std::move(savedTempDrops);
    m_byRefVars = std::move(savedByRef);
    m_loopStack = std::move(savedLoops);

    if (!hasCaptures) {
        m_lastValue = ConstantGlobal::get(closureName, node.getInferredType());
    } else {
        auto closureSlot = std::make_shared<AllocaInst>(node.getInferredType(), nextTemp());
        emitInst(closureSlot);
        auto fnField = std::make_shared<GetFieldPtrInst>(closureSlot, 0, 0, Type::getI64(), nextTemp());
        emitInst(fnField);
        emitInst(std::make_shared<StoreInst>(ConstantGlobal::get(closureName, PointerType::get(Type::getVoid())), fnField));
        auto envField = std::make_shared<GetFieldPtrInst>(closureSlot, 1, 8, Type::getI64(), nextTemp());
        emitInst(envField);
        emitInst(std::make_shared<StoreInst>(envPtrVal, envField));
        m_lastValue = closureSlot;
    }
}

void IRGenerator::visit(MatchExpr& node) {
    LocGuard locGuard(*this, node.getSpan().start);
    node.getCondition().accept(*this);
    auto condVal = m_lastValue;
    if (!condVal) return;
    auto condType = condVal->getType();

    auto resType = node.getInferredType() ? node.getInferredType() : Type::getVoid();
    std::shared_ptr<AllocaInst> resultSlot = nullptr;
    if (!resType->isVoid()) {
        resultSlot = std::make_shared<AllocaInst>(resType, nextTemp());
        emitInst(resultSlot);
    }

    auto* mergeBlock = m_currentFunction->createBlock("match.merge");

    for (size_t i = 0; i < node.getArms().size(); ++i) {
        auto& arm = node.getArms()[i];
        auto* armBindBlock = m_currentFunction->createBlock("match.bind." + std::to_string(i));
        auto* armBodyBlock = arm.guard
            ? m_currentFunction->createBlock("match.arm." + std::to_string(i))
            : armBindBlock;
        auto* nextArmBlock = (i + 1 < node.getArms().size()) ?
            m_currentFunction->createBlock("match.check." + std::to_string(i + 1)) : mergeBlock;

        bool isWildcard = false;
        std::shared_ptr<IRValue> combinedCond = nullptr;
        auto addOrCond = [&](std::shared_ptr<IRValue> c) {
            if (!c) return;
            if (!combinedCond) {
                combinedCond = c;
            } else {
                auto orInst = std::make_shared<BinaryInst>(
                    IROpcode::LogicalOr, combinedCond, c, Type::getBool(), nextTemp());
                emitInst(orInst);
                combinedCond = orInst;
            }
        };

        struct PendingBinding {
            std::string name;
            std::shared_ptr<Type> type;
            size_t payloadOffset = 0;
            bool isDirectCond = false;
        };
        std::vector<PendingBinding> bindings;

        for (auto& pat : arm.patterns) {
            if (pat->kind == PatternKind::Wildcard) {
                isWildcard = true;
                break;
            }
            if (pat->kind == PatternKind::Variable) {
                if (pat->name != "_") {
                    bindings.push_back({pat->name, condType, 0, true});
                }
                isWildcard = true;
                break;
            }
            if (pat->kind == PatternKind::Literal && pat->literal) {
                pat->literal->accept(*this);
                auto litVal = m_lastValue;
                if (litVal) {
                    if (condType && condType->isString() && litVal->getType()->isString()) {
                        auto cPtr = extractStringPtr(condVal);
                        auto cLen = extractStringLen(condVal);
                        auto lPtr = extractStringPtr(litVal);
                        auto lLen = extractStringLen(litVal);
                        auto eqCall = std::make_shared<CallInst>("sph_string_slice_eq",
                            std::vector<std::shared_ptr<IRValue>>{cPtr, cLen, lPtr, lLen}, Type::getI32(), nextTemp());
                        emitInst(eqCall);
                        auto isEq = std::make_shared<BinaryInst>(
                            IROpcode::Equal, eqCall, ConstantInt::get(1, Type::getI32()), Type::getBool(), nextTemp());
                        emitInst(isEq);
                        addOrCond(isEq);
                    } else {
                        if (condType && condType->isI64() && litVal->getType()->isI32()) {
                            auto cast = std::make_shared<CastInst>(litVal, Type::getI64(), nextTemp());
                            emitInst(cast);
                            litVal = cast;
                        }
                        auto eqInst = std::make_shared<BinaryInst>(
                            IROpcode::Equal, condVal, litVal, Type::getBool(), nextTemp());
                        emitInst(eqInst);
                        addOrCond(eqInst);
                    }
                }
            } else if (pat->kind == PatternKind::Range) {
                auto boundTy = (condType && condType->isInteger()) ? condType : Type::getI64();
                auto startVal = ConstantInt::get(pat->rangeStart, boundTy);
                auto endVal = ConstantInt::get(pat->rangeEnd, boundTy);
                auto geInst = std::make_shared<BinaryInst>(
                    IROpcode::GreaterEqual, condVal, startVal, Type::getBool(), nextTemp());
                emitInst(geInst);
                auto leInst = std::make_shared<BinaryInst>(
                    IROpcode::LessEqual, condVal, endVal, Type::getBool(), nextTemp());
                emitInst(leInst);
                auto inRange = std::make_shared<BinaryInst>(
                    IROpcode::LogicalAnd, geInst, leInst, Type::getBool(), nextTemp());
                emitInst(inRange);
                addOrCond(inRange);
            } else if (pat->kind == PatternKind::Variant) {
                if (condType && condType->isOption()) {
                    auto optType = std::static_pointer_cast<OptionType>(condType);
                    auto tagPtr = std::make_shared<GetFieldPtrInst>(condVal, 0, 0, Type::getU8(), nextTemp());
                    emitInst(tagPtr);
                    auto tagVal = std::make_shared<LoadInst>(tagPtr, nextTemp());
                    emitInst(tagVal);
                    if (pat->name == "Some" || pat->name == "Option::Some") {
                        auto cmp = std::make_shared<BinaryInst>(
                            IROpcode::NotEqual, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
                        emitInst(cmp);
                        addOrCond(cmp);
                        if (!pat->subPatterns.empty() && pat->subPatterns[0]->name != "_" && !pat->subPatterns[0]->name.empty()) {
                            bindings.push_back({pat->subPatterns[0]->name, optType->getValueType(), optType->getPayloadOffset(), false});
                        }
                    } else if (pat->name == "None" || pat->name == "Option::None") {
                        auto cmp = std::make_shared<BinaryInst>(
                            IROpcode::Equal, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
                        emitInst(cmp);
                        addOrCond(cmp);
                    }
                } else if (condType && condType->isResult()) {
                    auto resT = std::static_pointer_cast<ResultType>(condType);
                    auto tagPtr = std::make_shared<GetFieldPtrInst>(condVal, 0, 0, Type::getU8(), nextTemp());
                    emitInst(tagPtr);
                    auto tagVal = std::make_shared<LoadInst>(tagPtr, nextTemp());
                    emitInst(tagVal);
                    if (pat->name == "Ok" || pat->name == "Result::Ok") {
                        auto cmp = std::make_shared<BinaryInst>(
                            IROpcode::Equal, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
                        emitInst(cmp);
                        addOrCond(cmp);
                        if (!pat->subPatterns.empty() && pat->subPatterns[0]->name != "_" && !pat->subPatterns[0]->name.empty()) {
                            bindings.push_back({pat->subPatterns[0]->name, resT->getOkType(), resT->getPayloadOffset(), false});
                        }
                    } else if (pat->name == "Err" || pat->name == "Result::Err") {
                        auto cmp = std::make_shared<BinaryInst>(
                            IROpcode::NotEqual, tagVal, ConstantInt::get(0, Type::getU8()), Type::getBool(), nextTemp());
                        emitInst(cmp);
                        addOrCond(cmp);
                        if (!pat->subPatterns.empty() && pat->subPatterns[0]->name != "_" && !pat->subPatterns[0]->name.empty()) {
                            bindings.push_back({pat->subPatterns[0]->name, resT->getErrType(), resT->getPayloadOffset(), false});
                        }
                    }
                } else if (condType && condType->isEnum()) {
                    auto enumType = std::static_pointer_cast<EnumType>(condType);
                    std::string varName = pat->name;
                    auto sep = varName.find("::");
                    if (sep != std::string::npos) varName = varName.substr(sep + 2);
                    int64_t evVal = 0;
                    if (const auto* vi = enumType->findVariant(varName)) {
                        evVal = vi->value;
                    }
                    auto eqInst = std::make_shared<BinaryInst>(
                        IROpcode::Equal, condVal, ConstantInt::get(evVal, condType), Type::getBool(), nextTemp());
                    emitInst(eqInst);
                    addOrCond(eqInst);
                } else if (pat->name == "true" || pat->name == "false") {
                    auto eqInst = std::make_shared<BinaryInst>(
                        IROpcode::Equal, condVal, ConstantBool::get(pat->name == "true"), Type::getBool(), nextTemp());
                    emitInst(eqInst);
                    addOrCond(eqInst);
                } else {
                    isWildcard = true;
                    break;
                }
            } else {
                isWildcard = true;
                break;
            }
        }

        if (isWildcard || !combinedCond) {
            emitInst(std::make_shared<BranchInst>(armBindBlock));
        } else {
            emitInst(std::make_shared<CondBranchInst>(combinedCond, armBindBlock, nextArmBlock));
        }

        m_currentBlock = armBindBlock;
        pushScope();
        for (const auto& b : bindings) {
            if (!b.type || b.type->isVoid()) continue;
            if (b.isDirectCond) {
                if (isValueAggregate(b.type) || (b.type->isClass() && b.type->getSize() > 0)) {
                    setVariable(b.name, condVal);
                } else {
                    auto slot = std::make_shared<AllocaInst>(b.type, "%var_" + b.name);
                    emitInst(slot);
                    emitInst(std::make_shared<StoreInst>(condVal, slot));
                    setVariable(b.name, slot);
                }
            } else {
                auto payPtr = std::make_shared<GetFieldPtrInst>(condVal, 1, b.payloadOffset, b.type, nextTemp());
                emitInst(payPtr);
                if (isValueAggregate(b.type) || (b.type->isClass() && b.type->getSize() > 0)) {
                    setVariable(b.name, payPtr);
                } else {
                    auto slot = std::make_shared<AllocaInst>(b.type, "%var_" + b.name);
                    emitInst(slot);
                    auto lVal = std::make_shared<LoadInst>(payPtr, nextTemp());
                    emitInst(lVal);
                    emitInst(std::make_shared<StoreInst>(lVal, slot));
                    setVariable(b.name, slot);
                }
            }
        }

        if (arm.guard) {
            arm.guard->accept(*this);
            auto guardVal = m_lastValue;
            if (guardVal) {
                emitInst(std::make_shared<CondBranchInst>(guardVal, armBodyBlock, nextArmBlock));
            } else {
                emitInst(std::make_shared<BranchInst>(armBodyBlock));
            }
            m_currentBlock = armBodyBlock;
        }

        if (arm.body) {
            arm.body->accept(*this);
            auto bodyVal = m_lastValue;
            if (resultSlot && bodyVal) {
                if (isValueAggregate(resType) || (resType->isClass() && resType->getSize() > 0)) {
                    emitAggregateCopy(resultSlot, bodyVal, resType);
                } else {
                    if (resType->isI64() && bodyVal->getType()->isI32()) {
                        auto cast = std::make_shared<CastInst>(bodyVal, Type::getI64(), nextTemp());
                        emitInst(cast);
                        bodyVal = cast;
                    }
                    emitInst(std::make_shared<StoreInst>(bodyVal, resultSlot));
                }
            }
        }
        popScope();
        if (!m_currentBlock->hasTerminator()) {
            emitInst(std::make_shared<BranchInst>(mergeBlock));
        }

        if (nextArmBlock != mergeBlock) {
            m_currentBlock = nextArmBlock;
        }
    }

    m_currentBlock = mergeBlock;
    if (resultSlot) {
        if (isValueAggregate(resType) || (resType->isClass() && resType->getSize() > 0)) {
            m_lastValue = resultSlot;
        } else {
            auto loadInst = std::make_shared<LoadInst>(resultSlot, nextTemp());
            emitInst(loadInst);
            m_lastValue = loadInst;
        }
    } else {
        m_lastValue = nullptr;
    }
}

} // namespace sph
