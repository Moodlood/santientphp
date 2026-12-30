#include "IRInterpreter.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include "compiler/ir/IRValue.hpp"
#include "compiler/types/Type.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sph {

namespace {

constexpr uint64_t kMemBase = 8;
constexpr uint64_t kFuncHandleBase = 0xF0000000ULL;
constexpr uint64_t kDynHandleBase  = 0xD0000000ULL;
constexpr uint64_t kVecHandleBase  = 0xB0000000ULL;
constexpr uint64_t kArenaHandleBase = 0xA0000000ULL;
constexpr uint64_t kBufHandleBase  = 0xE0000000ULL;

bool isAggregateIRType(const std::shared_ptr<Type>& type) noexcept {
    return type && (type->isStruct() || type->isClass() || type->isUnion() ||
                    type->isArray() || type->isSlice() || type->isInterface() ||
                    type->isOption() || type->isResult() || type->isClosure() ||
                    type->isString() || type->isStringBuf() || type->isFmtBuf());
}

size_t getAggregateIRByteSize(const std::shared_ptr<Type>& type) noexcept {
    if (!type) return 0;
    if (type->isSlice() || type->isInterface()) {
        return std::max<size_t>(16, type->getSize());
    }
    return type->getSize();
}

uint64_t floatToBits(float f) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return static_cast<uint64_t>(bits);
}

float bitsToFloat(uint64_t raw) noexcept {
    uint32_t bits = static_cast<uint32_t>(raw & 0xFFFFFFFFULL);
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

uint64_t doubleToBits(double d) noexcept {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    return bits;
}

double bitsToDouble(uint64_t raw) noexcept {
    double d = 0.0;
    std::memcpy(&d, &raw, sizeof(d));
    return d;
}

std::string formatFloatPrintf(double val) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%g", val);
    return std::string(buf);
}

struct DynValue {
    enum class Kind { Null, Bool, Int, Float, String, Array, Object };
    Kind kind = Kind::Null;
    bool boolVal = false;
    int64_t intVal = 0;
    double floatVal = 0.0;
    std::string strVal;
    std::vector<std::pair<std::string, uint64_t>> arrayEntries;
    int64_t nextAutoIndex = 0;
    std::string className;
    std::unordered_map<std::string, uint64_t> props;
};

struct VecObject {
    size_t elemSize = 8;
    std::vector<uint8_t> data;
    size_t len = 0;
};

struct ByteBufObject {
    std::vector<uint8_t> data;
};

struct ArenaObject {
    size_t chunkSize = 4096;
    std::vector<uint64_t> allocs;
};

class InterpreterVM {
public:
    explicit InterpreterVM(const IRModule& module, const IRInterpreterOptions& opts)
        : m_module(module), m_opts(opts) {
        // Reserve first 8 bytes as null guard page
        m_memory.resize(kMemBase, 0);
        const auto& fns = m_module.getFunctions();
        for (size_t i = 0; i < fns.size(); ++i) {
            m_funcByName[fns[i]->getName()] = fns[i].get();
            m_funcIndexByName[fns[i]->getName()] = i;
        }
    }

    IRInterpreterResult run() {
        const IRFunction* entry = nullptr;
        auto it = m_funcByName.find(m_opts.entryFunction);
        if (it != m_funcByName.end()) {
            entry = it->second;
        }
        if (!entry || entry->isDeclaration()) {
            m_result.success = false;
            m_result.errorMessage = "entry function '" + m_opts.entryFunction + "' not found";
            return m_result;
        }

        uint64_t retVal = 0;
        if (!executeFunction(*entry, {}, 0, retVal)) {
            if (m_result.errorMessage.empty()) {
                m_result.errorMessage = "execution aborted";
            }
            m_result.success = false;
        } else {
            m_result.success = true;
            m_result.exitCode = static_cast<int64_t>(static_cast<int32_t>(retVal & 0xFFFFFFFFULL));
        }
        m_result.stdoutText = m_stdout.str();
        m_result.stepsExecuted = m_steps;
        return m_result;
    }

private:
    struct Frame {
        const IRFunction* fn = nullptr;
        std::unordered_map<const IRValue*, uint64_t> values;
        uint64_t sretAddr = 0;
    };

    const IRModule& m_module;
    IRInterpreterOptions m_opts;
    IRInterpreterResult m_result;
    std::ostringstream m_stdout;
    uint64_t m_steps = 0;
    size_t m_depth = 0;

    std::vector<uint8_t> m_memory;
    std::unordered_map<std::string, uint64_t> m_internedStrings;
    std::unordered_map<std::string, const IRFunction*> m_funcByName;
    std::unordered_map<std::string, size_t> m_funcIndexByName;
    std::unordered_map<uint64_t, uint64_t> m_rcCounts;

    std::vector<DynValue> m_dynPool;
    std::vector<VecObject> m_vecPool;
    std::vector<ByteBufObject> m_bufPool;
    std::vector<ArenaObject> m_arenaPool;
    uint64_t m_rngState = 0x9E3779B97F4A7C15ULL;

    bool fail(const std::string& msg, bool nativeOnly = false, bool timedOut = false) {
        if (m_result.errorMessage.empty()) {
            m_result.errorMessage = msg;
            m_result.nativeOnly = nativeOnly;
            m_result.timedOut = timedOut;
        }
        return false;
    }

    uint64_t allocMem(size_t bytes) {
        if (bytes == 0) bytes = 8;
        size_t aligned = (m_memory.size() + 7) & ~size_t(7);
        size_t padded = (bytes + 7) & ~size_t(7);
        if (aligned + padded > m_opts.maxMemoryBytes) {
            fail("virtual memory limit exceeded (" + std::to_string(m_opts.maxMemoryBytes) + " bytes)");
            return 0;
        }
        m_memory.resize(aligned + padded, 0);
        return static_cast<uint64_t>(aligned);
    }

    bool checkRange(uint64_t addr, size_t len) const noexcept {
        if (addr < kMemBase) return false;
        if (addr > m_memory.size()) return false;
        return len <= (m_memory.size() - static_cast<size_t>(addr));
    }

    bool readMem(uint64_t addr, void* dst, size_t len) {
        if (!checkRange(addr, len)) {
            return fail(addr == 0 ? "null pointer dereference" : "out-of-bounds memory read");
        }
        std::memcpy(dst, m_memory.data() + addr, len);
        return true;
    }

    bool writeMem(uint64_t addr, const void* src, size_t len) {
        if (!checkRange(addr, len)) {
            return fail(addr == 0 ? "null pointer write" : "out-of-bounds memory write");
        }
        std::memcpy(m_memory.data() + addr, src, len);
        return true;
    }

    std::string readCString(uint64_t addr) {
        if (addr < kMemBase || addr >= m_memory.size()) return "";
        const char* p = reinterpret_cast<const char*>(m_memory.data() + addr);
        size_t maxLen = m_memory.size() - static_cast<size_t>(addr);
        size_t len = strnlen(p, maxLen);
        return std::string(p, len);
    }

    std::string readSliceString(uint64_t ptr, int64_t len) {
        if (ptr == 0 || len <= 0) return "";
        size_t ulen = static_cast<size_t>(len);
        if (!checkRange(ptr, ulen)) return "";
        return std::string(reinterpret_cast<const char*>(m_memory.data() + ptr), ulen);
    }

    uint64_t internString(const std::string& text) {
        auto it = m_internedStrings.find(text);
        if (it != m_internedStrings.end()) return it->second;
        uint64_t addr = allocMem(text.size() + 1);
        if (addr == 0) return 0;
        if (!text.empty()) {
            std::memcpy(m_memory.data() + addr, text.data(), text.size());
        }
        m_memory[addr + text.size()] = '\0';
        m_internedStrings[text] = addr;
        return addr;
    }

    uint64_t allocDyn(DynValue v) {
        m_dynPool.push_back(std::move(v));
        return kDynHandleBase + static_cast<uint64_t>(m_dynPool.size() - 1);
    }

    DynValue* getDyn(uint64_t handle) {
        if (handle < kDynHandleBase) return nullptr;
        size_t idx = static_cast<size_t>(handle - kDynHandleBase);
        if (idx >= m_dynPool.size()) return nullptr;
        return &m_dynPool[idx];
    }

    uint64_t evalValue(const IRValue& val, Frame& frame) {
        if (val.isConstant()) {
            if (const auto* ci = dynamic_cast<const ConstantInt*>(&val)) {
                return static_cast<uint64_t>(ci->getValue());
            }
            if (const auto* cf = dynamic_cast<const ConstantFloat*>(&val)) {
                if (val.getType() && val.getType()->isF32()) {
                    return floatToBits(static_cast<float>(cf->getValue()));
                }
                return doubleToBits(cf->getValue());
            }
            if (const auto* cb = dynamic_cast<const ConstantBool*>(&val)) {
                return cb->getValue() ? 1ULL : 0ULL;
            }
            if (const auto* cs = dynamic_cast<const ConstantString*>(&val)) {
                return internString(cs->getValue());
            }
            if (const auto* cg = dynamic_cast<const ConstantGlobal*>(&val)) {
                auto fnIt = m_funcIndexByName.find(cg->getGlobalName());
                if (fnIt != m_funcIndexByName.end()) {
                    return kFuncHandleBase + static_cast<uint64_t>(fnIt->second);
                }
                return 0;
            }
            return 0;
        }
        auto it = frame.values.find(&val);
        if (it != frame.values.end()) {
            return it->second;
        }
        return 0;
    }

    static bool isPointerLike(const IRValue& val) noexcept {
        const auto& ty = val.getType();
        if (ty && (ty->isPointer() || ty->isRc() || ty->isArc() ||
                   ty->isBox() || ty->isArena() || ty->isVector())) {
            return true;
        }
        if (val.isInstruction()) {
            auto op = static_cast<const IRInstruction&>(val).getOpcode();
            if (op == IROpcode::Alloca || op == IROpcode::GetFieldPtr || op == IROpcode::GetElementPtr) {
                return true;
            }
        }
        return false;
    }

    bool executeFunction(const IRFunction& fn, const std::vector<uint64_t>& args,
                         uint64_t sretAddr, uint64_t& retOut) {
        if (m_depth >= m_opts.maxCallDepth) {
            return fail("maximum call stack depth exceeded (" + std::to_string(m_opts.maxCallDepth) + ")");
        }
        if (fn.getBlocks().empty()) {
            return fail("cannot execute external declaration '" + fn.getName() + "'", true);
        }

        struct DepthGuard {
            size_t& d;
            explicit DepthGuard(size_t& depth) : d(depth) { ++d; }
            ~DepthGuard() { --d; }
        } guard(m_depth);

        Frame frame;
        frame.fn = &fn;
        frame.sretAddr = sretAddr;

        const auto& params = fn.getParameters();
        for (size_t i = 0; i < params.size(); ++i) {
            frame.values[params[i].get()] = (i < args.size()) ? args[i] : 0;
        }

    tail_restart:
        const IRBasicBlock* prevBB = nullptr;
        const IRBasicBlock* curBB = fn.getEntryBlock();

        while (curBB) {
            const auto& insts = curBB->getInstructions();
            // Evaluate Phi nodes simultaneously using incoming edge prevBB
            if (prevBB != nullptr) {
                std::vector<std::pair<const IRValue*, uint64_t>> phiUpdates;
                for (const auto& inst : insts) {
                    if (inst->getOpcode() != IROpcode::Phi) break;
                    const auto& phi = static_cast<const PhiInst&>(*inst);
                    auto incVal = phi.getIncomingValue(prevBB);
                    if (incVal) {
                        phiUpdates.emplace_back(inst.get(), evalValue(*incVal, frame));
                    }
                }
                for (const auto& [dst, val] : phiUpdates) {
                    frame.values[dst] = val;
                }
            }

            const IRBasicBlock* nextBB = nullptr;
            bool jumped = false;

            for (const auto& instPtr : insts) {
                if (++m_steps > m_opts.maxSteps) {
                    return fail("execution step limit exceeded (" + std::to_string(m_opts.maxSteps) + " instructions)",
                                false, true);
                }

                const IRInstruction& inst = *instPtr;
                auto op = inst.getOpcode();
                if (op == IROpcode::Phi) continue;

                switch (op) {
                    case IROpcode::Phi: break;
                    case IROpcode::Alloca: {
                        const auto& allocaInst = static_cast<const AllocaInst&>(inst);
                        const auto& ty = allocaInst.getAllocatedType();
                        size_t sz = ty ? ty->getSize() : 8;
                        if (ty && (ty->isSlice() || ty->isInterface()) && sz < 16) sz = 16;
                        if (sz < 8) sz = 8;
                        uint64_t addr = allocMem(sz);
                        if (addr == 0) return false;
                        frame.values[&inst] = addr;
                        break;
                    }
                    case IROpcode::Store: {
                        const auto& st = static_cast<const StoreInst&>(inst);
                        uint64_t dstAddr = evalValue(*st.getPointer(), frame);
                        const auto& valTy = st.getValue()->getType();
                        std::shared_ptr<Type> dstElemTy;
                        if (st.getPointer()->isInstruction()) {
                            const auto* ptrInst = static_cast<const IRInstruction*>(st.getPointer().get());
                            if (ptrInst->getOpcode() == IROpcode::Alloca) {
                                dstElemTy = static_cast<const AllocaInst*>(ptrInst)->getAllocatedType();
                            } else if (ptrInst->getOpcode() == IROpcode::GetFieldPtr ||
                                       ptrInst->getOpcode() == IROpcode::GetElementPtr) {
                                dstElemTy = ptrInst->getType();
                            }
                        }
                        if (!dstElemTy && st.getPointer()->getType() && st.getPointer()->getType()->isPointer()) {
                            dstElemTy = std::static_pointer_cast<PointerType>(st.getPointer()->getType())->getPointeeType();
                        }

                        if (isAggregateIRType(valTy) && isAggregateIRType(dstElemTy)) {
                            size_t aggSize = getAggregateIRByteSize(valTy);
                            if (aggSize > 0) {
                                uint64_t srcAddr = evalValue(*st.getValue(), frame);
                                std::vector<uint8_t> tmp(aggSize);
                                if (!readMem(srcAddr, tmp.data(), aggSize)) return false;
                                if (!writeMem(dstAddr, tmp.data(), aggSize)) return false;
                                break;
                            }
                        }

                        uint64_t raw = evalValue(*st.getValue(), frame);
                        bool ptrVal = isPointerLike(*st.getValue());
                        size_t writeBytes = 8;
                        if (!ptrVal && valTy) {
                            if (valTy->isBoolean() || valTy->isU8()) writeBytes = 1;
                            else if (valTy->isU16()) writeBytes = 2;
                            else if (valTy->isI32() || valTy->isU32() || valTy->isEnum() || valTy->isF32()) writeBytes = 4;
                        }
                        if (!writeMem(dstAddr, &raw, writeBytes)) return false;
                        break;
                    }
                    case IROpcode::Load: {
                        const auto& ld = static_cast<const LoadInst&>(inst);
                        uint64_t srcAddr = evalValue(*ld.getPointer(), frame);
                        const auto& loadTy = ld.getType();
                        if (isAggregateIRType(loadTy) && getAggregateIRByteSize(loadTy) > 0) {
                            frame.values[&inst] = srcAddr;
                        } else if (loadTy && (loadTy->isBoolean() || loadTy->isU8())) {
                            uint8_t b = 0;
                            if (!readMem(srcAddr, &b, 1)) return false;
                            frame.values[&inst] = static_cast<uint64_t>(b);
                        } else if (loadTy && loadTy->isU16()) {
                            uint16_t v = 0;
                            if (!readMem(srcAddr, &v, 2)) return false;
                            frame.values[&inst] = static_cast<uint64_t>(v);
                        } else if (loadTy && (loadTy->isU32() || loadTy->isF32())) {
                            uint32_t v = 0;
                            if (!readMem(srcAddr, &v, 4)) return false;
                            frame.values[&inst] = static_cast<uint64_t>(v);
                        } else if (loadTy && (loadTy->isI32() || loadTy->isEnum())) {
                            int32_t v = 0;
                            if (!readMem(srcAddr, &v, 4)) return false;
                            frame.values[&inst] = static_cast<uint64_t>(static_cast<int64_t>(v));
                        } else {
                            uint64_t v = 0;
                            if (!readMem(srcAddr, &v, 8)) return false;
                            frame.values[&inst] = v;
                        }
                        break;
                    }
                    case IROpcode::GetFieldPtr: {
                        const auto& gfp = static_cast<const GetFieldPtrInst&>(inst);
                        uint64_t baseAddr = evalValue(*gfp.getBasePtr(), frame);
                        frame.values[&inst] = baseAddr + static_cast<uint64_t>(gfp.getByteOffset());
                        break;
                    }
                    case IROpcode::GetElementPtr: {
                        const auto& gep = static_cast<const GetElementPtrInst&>(inst);
                        uint64_t baseAddr = evalValue(*gep.getBasePtr(), frame);
                        int64_t idx = static_cast<int64_t>(evalValue(*gep.getIndex(), frame));
                        int64_t byteOff = idx * static_cast<int64_t>(gep.getElementSize());
                        frame.values[&inst] = static_cast<uint64_t>(static_cast<int64_t>(baseAddr) + byteOff);
                        break;
                    }
                    case IROpcode::AddressOf: {
                        const auto& addrInst = static_cast<const AddressOfInst&>(inst);
                        frame.values[&inst] = evalValue(*addrInst.getTarget(), frame);
                        break;
                    }
                    case IROpcode::Add:
                    case IROpcode::Sub:
                    case IROpcode::Mul:
                    case IROpcode::Div:
                    case IROpcode::Mod:
                    case IROpcode::Equal:
                    case IROpcode::NotEqual:
                    case IROpcode::Less:
                    case IROpcode::LessEqual:
                    case IROpcode::Greater:
                    case IROpcode::GreaterEqual:
                    case IROpcode::LogicalAnd:
                    case IROpcode::LogicalOr:
                    case IROpcode::BitwiseAnd:
                    case IROpcode::BitwiseOr:
                    case IROpcode::BitwiseXor:
                    case IROpcode::ShiftLeft:
                    case IROpcode::ShiftRight: {
                        const auto& bin = static_cast<const BinaryInst&>(inst);
                        uint64_t lhsRaw = evalValue(*bin.getLhs(), frame);
                        uint64_t rhsRaw = evalValue(*bin.getRhs(), frame);
                        uint64_t res = 0;
                        if (!evalBinaryOp(bin, lhsRaw, rhsRaw, res)) return false;
                        frame.values[&inst] = res;
                        break;
                    }
                    case IROpcode::Negate: {
                        const auto& un = static_cast<const UnaryInst&>(inst);
                        uint64_t raw = evalValue(*un.getOperand(), frame);
                        if (un.getType() && un.getType()->isF32()) {
                            frame.values[&inst] = floatToBits(-bitsToFloat(raw));
                        } else if (un.getType() && un.getType()->isFloatingPoint()) {
                            frame.values[&inst] = doubleToBits(-bitsToDouble(raw));
                        } else {
                            frame.values[&inst] = static_cast<uint64_t>(-static_cast<int64_t>(raw));
                        }
                        break;
                    }
                    case IROpcode::LogicalNot: {
                        const auto& un = static_cast<const UnaryInst&>(inst);
                        uint64_t raw = evalValue(*un.getOperand(), frame);
                        frame.values[&inst] = (raw == 0) ? 1ULL : 0ULL;
                        break;
                    }
                    case IROpcode::BitwiseNot: {
                        const auto& un = static_cast<const UnaryInst&>(inst);
                        uint64_t raw = evalValue(*un.getOperand(), frame);
                        frame.values[&inst] = ~raw;
                        break;
                    }
                    case IROpcode::Cast: {
                        const auto& castInst = static_cast<const CastInst&>(inst);
                        uint64_t raw = evalValue(*castInst.getOperand(), frame);
                        frame.values[&inst] = evalCast(raw, castInst.getOperand()->getType(), castInst.getType());
                        break;
                    }
                    case IROpcode::Ret: {
                        const auto& retInst = static_cast<const RetInst&>(inst);
                        if (retInst.hasValue()) {
                            uint64_t val = evalValue(*retInst.getValue(), frame);
                            if (frame.sretAddr != 0 && isAggregateIRType(fn.getReturnType())) {
                                size_t sz = getAggregateIRByteSize(fn.getReturnType());
                                if (sz > 0) {
                                    std::vector<uint8_t> tmp(sz);
                                    if (!readMem(val, tmp.data(), sz)) return false;
                                    if (!writeMem(frame.sretAddr, tmp.data(), sz)) return false;
                                    retOut = frame.sretAddr;
                                    return true;
                                }
                            }
                            retOut = val;
                        } else {
                            retOut = 0;
                        }
                        return true;
                    }
                    case IROpcode::Br: {
                        const auto& br = static_cast<const BranchInst&>(inst);
                        nextBB = br.getTarget();
                        jumped = true;
                        break;
                    }
                    case IROpcode::CondBr: {
                        const auto& cbr = static_cast<const CondBranchInst&>(inst);
                        uint64_t cond = evalValue(*cbr.getCondition(), frame);
                        nextBB = (cond != 0) ? cbr.getTrueTarget() : cbr.getFalseTarget();
                        jumped = true;
                        break;
                    }
                    case IROpcode::Call: {
                        const auto& callInst = static_cast<const CallInst&>(inst);
                        std::vector<uint64_t> callArgs;
                        callArgs.reserve(callInst.getArgs().size());
                        for (const auto& a : callInst.getArgs()) {
                            callArgs.push_back(evalValue(*a, frame));
                        }

                        if (callInst.isTailCall() && !callInst.isIndirect() && callInst.getCallee() == fn.getName()) {
                            frame.values.clear();
                            for (size_t i = 0; i < params.size(); ++i) {
                                frame.values[params[i].get()] = (i < callArgs.size()) ? callArgs[i] : 0;
                            }
                            goto tail_restart;
                        }

                        uint64_t callRet = 0;
                        uint64_t indirectHandle = callInst.isIndirect() ? evalValue(*callInst.getCalleeValue(), frame) : 0;
                        if (!dispatchCall(callInst, callArgs, indirectHandle, callRet)) return false;
                        if (!callInst.getType() || !callInst.getType()->isVoid()) {
                            frame.values[&inst] = callRet;
                        }
                        break;
                    }
                    case IROpcode::RcAlloc: {
                        const auto& rc = static_cast<const RcAllocInst&>(inst);
                        uint64_t addr = allocMem(rc.getAllocSize());
                        if (addr == 0) return false;
                        m_rcCounts[addr] = 1;
                        frame.values[&inst] = addr;
                        break;
                    }
                    case IROpcode::RcRetain: {
                        const auto& rc = static_cast<const RcRetainInst&>(inst);
                        uint64_t addr = evalValue(*rc.getPtr(), frame);
                        if (addr != 0) m_rcCounts[addr]++;
                        break;
                    }
                    case IROpcode::RcRelease: {
                        const auto& rc = static_cast<const RcReleaseInst&>(inst);
                        uint64_t addr = evalValue(*rc.getPtr(), frame);
                        if (addr != 0 && m_rcCounts[addr] > 0) m_rcCounts[addr]--;
                        break;
                    }
                    case IROpcode::ArcAlloc: {
                        const auto& arc = static_cast<const ArcAllocInst&>(inst);
                        uint64_t addr = allocMem(arc.getAllocSize());
                        if (addr == 0) return false;
                        m_rcCounts[addr] = 1;
                        frame.values[&inst] = addr;
                        break;
                    }
                    case IROpcode::ArcRetain: {
                        const auto& arc = static_cast<const ArcRetainInst&>(inst);
                        uint64_t addr = evalValue(*arc.getPtr(), frame);
                        if (addr != 0) m_rcCounts[addr]++;
                        break;
                    }
                    case IROpcode::ArcRelease: {
                        const auto& arc = static_cast<const ArcReleaseInst&>(inst);
                        uint64_t addr = evalValue(*arc.getPtr(), frame);
                        if (addr != 0 && m_rcCounts[addr] > 0) m_rcCounts[addr]--;
                        break;
                    }
                    case IROpcode::SetJmp: {
                        frame.values[&inst] = 0;
                        break;
                    }
                }
                if (jumped) break;
            }
            prevBB = curBB;
            curBB = nextBB;
        }
        retOut = 0;
        return true;
    }

    bool evalBinaryOp(const BinaryInst& bin, uint64_t lhsRaw, uint64_t rhsRaw, uint64_t& out) {
        auto op = bin.getOpcode();
        const auto& lhsTy = bin.getLhs()->getType();
        const auto& resTy = bin.getType();
        bool isFloat = (op >= IROpcode::Equal && op <= IROpcode::GreaterEqual)
            ? (lhsTy && lhsTy->isFloatingPoint())
            : (resTy && resTy->isFloatingPoint());

        if (isFloat) {
            bool isF32 = (op >= IROpcode::Equal && op <= IROpcode::GreaterEqual)
                ? (lhsTy && lhsTy->isF32())
                : (resTy && resTy->isF32());
            if (isF32) {
                float a = bitsToFloat(lhsRaw);
                float b = bitsToFloat(rhsRaw);
                switch (op) {
                    case IROpcode::Add: out = floatToBits(a + b); return true;
                    case IROpcode::Sub: out = floatToBits(a - b); return true;
                    case IROpcode::Mul: out = floatToBits(a * b); return true;
                    case IROpcode::Div: out = floatToBits(a / b); return true;
                    case IROpcode::Equal: out = (a == b) ? 1 : 0; return true;
                    case IROpcode::NotEqual: out = (a != b) ? 1 : 0; return true;
                    case IROpcode::Less: out = (a < b) ? 1 : 0; return true;
                    case IROpcode::LessEqual: out = (a <= b) ? 1 : 0; return true;
                    case IROpcode::Greater: out = (a > b) ? 1 : 0; return true;
                    case IROpcode::GreaterEqual: out = (a >= b) ? 1 : 0; return true;
                    default: break;
                }
            } else {
                double a = bitsToDouble(lhsRaw);
                double b = bitsToDouble(rhsRaw);
                switch (op) {
                    case IROpcode::Add: out = doubleToBits(a + b); return true;
                    case IROpcode::Sub: out = doubleToBits(a - b); return true;
                    case IROpcode::Mul: out = doubleToBits(a * b); return true;
                    case IROpcode::Div: out = doubleToBits(a / b); return true;
                    case IROpcode::Equal: out = (a == b) ? 1 : 0; return true;
                    case IROpcode::NotEqual: out = (a != b) ? 1 : 0; return true;
                    case IROpcode::Less: out = (a < b) ? 1 : 0; return true;
                    case IROpcode::LessEqual: out = (a <= b) ? 1 : 0; return true;
                    case IROpcode::Greater: out = (a > b) ? 1 : 0; return true;
                    case IROpcode::GreaterEqual: out = (a >= b) ? 1 : 0; return true;
                    default: break;
                }
            }
        }

        int64_t a = static_cast<int64_t>(lhsRaw);
        int64_t b = static_cast<int64_t>(rhsRaw);
        switch (op) {
            case IROpcode::Add: out = static_cast<uint64_t>(a + b); return true;
            case IROpcode::Sub: out = static_cast<uint64_t>(a - b); return true;
            case IROpcode::Mul: out = static_cast<uint64_t>(a * b); return true;
            case IROpcode::Div:
                if (b == 0) return fail("division by zero");
                out = static_cast<uint64_t>(a / b);
                return true;
            case IROpcode::Mod:
                if (b == 0) return fail("modulo by zero");
                out = static_cast<uint64_t>(a % b);
                return true;
            case IROpcode::Equal:
            case IROpcode::NotEqual:
            case IROpcode::Less:
            case IROpcode::LessEqual:
            case IROpcode::Greater:
            case IROpcode::GreaterEqual: {
                bool cmp32 = lhsTy && (lhsTy->isI32() || lhsTy->isU32() || lhsTy->isEnum() ||
                                       lhsTy->isU8() || lhsTy->isU16() || lhsTy->isBoolean());
                if (cmp32) {
                    if (lhsTy->isU8() || lhsTy->isBoolean()) {
                        a = static_cast<int32_t>(lhsRaw & 0xFFULL);
                        b = static_cast<int32_t>(rhsRaw & 0xFFULL);
                    } else if (lhsTy->isU16()) {
                        a = static_cast<int32_t>(lhsRaw & 0xFFFFULL);
                        b = static_cast<int32_t>(rhsRaw & 0xFFFFULL);
                    } else {
                        a = static_cast<int32_t>(lhsRaw & 0xFFFFFFFFULL);
                        b = static_cast<int32_t>(rhsRaw & 0xFFFFFFFFULL);
                    }
                }
                if (op == IROpcode::Equal) out = (a == b) ? 1 : 0;
                else if (op == IROpcode::NotEqual) out = (a != b) ? 1 : 0;
                else if (op == IROpcode::Less) out = (a < b) ? 1 : 0;
                else if (op == IROpcode::LessEqual) out = (a <= b) ? 1 : 0;
                else if (op == IROpcode::Greater) out = (a > b) ? 1 : 0;
                else out = (a >= b) ? 1 : 0;
                return true;
            }
            case IROpcode::LogicalAnd:
            case IROpcode::BitwiseAnd: out = lhsRaw & rhsRaw; return true;
            case IROpcode::LogicalOr:
            case IROpcode::BitwiseOr: out = lhsRaw | rhsRaw; return true;
            case IROpcode::BitwiseXor: out = lhsRaw ^ rhsRaw; return true;
            case IROpcode::ShiftLeft: out = lhsRaw << (rhsRaw & 63ULL); return true;
            case IROpcode::ShiftRight: {
                bool isUnsigned = resTy && (resTy->isU8() || resTy->isU16() || resTy->isU32() || resTy->isU64() || resTy->isBoolean());
                uint64_t sh = rhsRaw & 63ULL;
                if (isUnsigned) {
                    if (resTy->isU8()) out = (lhsRaw & 0xFFULL) >> sh;
                    else if (resTy->isU16()) out = (lhsRaw & 0xFFFFULL) >> sh;
                    else if (resTy->isU32()) out = (lhsRaw & 0xFFFFFFFFULL) >> sh;
                    else out = lhsRaw >> sh;
                } else {
                    out = static_cast<uint64_t>(a >> sh);
                }
                return true;
            }
            default:
                break;
        }
        return fail("unsupported binary opcode in interpreter");
    }

    static uint64_t evalCast(uint64_t raw, const std::shared_ptr<Type>& srcTy, const std::shared_ptr<Type>& dstTy) {
        if (!srcTy || !dstTy) return raw;
        if (srcTy->isF64() && dstTy->isF32()) {
            return floatToBits(static_cast<float>(bitsToDouble(raw)));
        }
        if (srcTy->isF32() && dstTy->isF64()) {
            return doubleToBits(static_cast<double>(bitsToFloat(raw)));
        }
        if (srcTy->isInteger() && dstTy->isF32()) {
            int64_t sv = srcTy->isU8() ? static_cast<int64_t>(raw & 0xFF) :
                         srcTy->isU16() ? static_cast<int64_t>(raw & 0xFFFF) :
                         srcTy->isU32() ? static_cast<int64_t>(raw & 0xFFFFFFFF) :
                         srcTy->isI32() ? static_cast<int64_t>(static_cast<int32_t>(raw)) :
                         static_cast<int64_t>(raw);
            return floatToBits(static_cast<float>(sv));
        }
        if (srcTy->isInteger() && dstTy->isF64()) {
            int64_t sv = srcTy->isU8() ? static_cast<int64_t>(raw & 0xFF) :
                         srcTy->isU16() ? static_cast<int64_t>(raw & 0xFFFF) :
                         srcTy->isU32() ? static_cast<int64_t>(raw & 0xFFFFFFFF) :
                         srcTy->isI32() ? static_cast<int64_t>(static_cast<int32_t>(raw)) :
                         static_cast<int64_t>(raw);
            return doubleToBits(static_cast<double>(sv));
        }
        if (srcTy->isFloatingPoint() && dstTy->isInteger()) {
            double dv = srcTy->isF32() ? static_cast<double>(bitsToFloat(raw)) : bitsToDouble(raw);
            int64_t iv = static_cast<int64_t>(dv);
            if (dstTy->isU8()) return static_cast<uint64_t>(iv & 0xFF);
            if (dstTy->isU16()) return static_cast<uint64_t>(iv & 0xFFFF);
            if (dstTy->isU32()) return static_cast<uint64_t>(iv & 0xFFFFFFFF);
            if (dstTy->isI32()) return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(iv)));
            return static_cast<uint64_t>(iv);
        }
        if (dstTy->isU8()) return raw & 0xFFULL;
        if (dstTy->isU16()) return raw & 0xFFFFULL;
        if (dstTy->isU32()) return raw & 0xFFFFFFFFULL;
        if (dstTy->isI32()) return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(raw & 0xFFFFFFFFULL)));
        if (dstTy->isBoolean() && !srcTy->isBoolean()) return raw != 0 ? 1ULL : 0ULL;
        if (dstTy->isI64() || dstTy->isU64() || dstTy->isUsize()) {
            if (srcTy->isI32()) return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(raw)));
            if (srcTy->isU32()) return raw & 0xFFFFFFFFULL;
            if (srcTy->isU16()) return raw & 0xFFFFULL;
            if (srcTy->isU8() || srcTy->isBoolean()) return raw & 0xFFULL;
        }
        return raw;
    }

    std::string dynToString(uint64_t handle) {
        DynValue* v = getDyn(handle);
        if (!v) return readCString(handle);
        switch (v->kind) {
            case DynValue::Kind::Null: return "";
            case DynValue::Kind::Bool: return v->boolVal ? "1" : "";
            case DynValue::Kind::Int: return std::to_string(v->intVal);
            case DynValue::Kind::Float: return formatFloatPrintf(v->floatVal);
            case DynValue::Kind::String: return v->strVal;
            case DynValue::Kind::Array: return "Array";
            case DynValue::Kind::Object: return "Object(" + v->className + ")";
        }
        return "";
    }

    void dumpDynValue(uint64_t handle, int indent) {
        std::string pad(static_cast<size_t>(indent * 2), ' ');
        DynValue* v = getDyn(handle);
        if (!v) {
            if (handle == 0) {
                m_stdout << pad << "NULL\n";
            } else {
                std::string s = readCString(handle);
                m_stdout << pad << "string(" << s.size() << ") \"" << s << "\"\n";
            }
            return;
        }
        switch (v->kind) {
            case DynValue::Kind::Null: m_stdout << pad << "NULL\n"; break;
            case DynValue::Kind::Bool: m_stdout << pad << "bool(" << (v->boolVal ? "true" : "false") << ")\n"; break;
            case DynValue::Kind::Int: m_stdout << pad << "int(" << v->intVal << ")\n"; break;
            case DynValue::Kind::Float: m_stdout << pad << "float(" << formatFloatPrintf(v->floatVal) << ")\n"; break;
            case DynValue::Kind::String: m_stdout << pad << "string(" << v->strVal.size() << ") \"" << v->strVal << "\"\n"; break;
            case DynValue::Kind::Array: {
                m_stdout << pad << "array(" << v->arrayEntries.size() << ") {\n";
                for (const auto& [k, elem] : v->arrayEntries) {
                    m_stdout << pad << "  [\"" << k << "\"]=>\n";
                    dumpDynValue(elem, indent + 1);
                }
                m_stdout << pad << "}\n";
                break;
            }
            case DynValue::Kind::Object: {
                m_stdout << pad << "object(" << v->className << ")#" << v->props.size() << " {\n";
                for (const auto& [k, prop] : v->props) {
                    m_stdout << pad << "  [\"" << k << "\"]=>\n";
                    dumpDynValue(prop, indent + 1);
                }
                m_stdout << pad << "}\n";
                break;
            }
        }
    }

    bool dispatchCall(const CallInst& callInst, const std::vector<uint64_t>& args, uint64_t indirectHandle, uint64_t& retOut) {
        std::string callee = callInst.getCallee();
        if (callInst.isIndirect()) {
            const auto& fns = m_module.getFunctions();
            if (indirectHandle >= kFuncHandleBase) {
                size_t fnIdx = static_cast<size_t>(indirectHandle - kFuncHandleBase);
                if (fnIdx < fns.size() && !fns[fnIdx]->isDeclaration()) {
                    callee = fns[fnIdx]->getName();
                } else {
                    return fail("indirect call target is an external native function", true);
                }
            } else {
                return fail("indirect function pointer call target is invalid or native-only", true);
            }
        }
        if (callee == "var_dump") callee = "sph_var_dump";
        if (callee == "println" && !callInst.getArgs().empty()) {
            const auto& argType = callInst.getArgs()[0]->getType();
            if (argType->isF32x4()) callee = "sph_println_f32x4";
            else if (argType->isI32x4()) callee = "sph_println_i32x4";
            else if (argType->isF64x2()) callee = "sph_println_f64x2";
            else if (argType->isI64x2()) callee = "sph_println_i64x2";
            else if (argType->isI64() || argType->isU64() || argType->isUsize()) callee = "sph_println_i64";
            else if (argType->isF32()) callee = "sph_println_f32";
            else if (argType->isFloatingPoint()) callee = "sph_println_f64";
            else if (argType->isBoolean()) callee = "sph_println_bool";
            else if (argType->isString()) callee = "sph_println_string";
            else callee = "sph_println_i32";
        }

        // 1. User-defined / stdlib SPHIR functions
        auto fnIt = m_funcByName.find(callee);
        if (fnIt != m_funcByName.end() && !fnIt->second->isDeclaration()) {
            bool isSret = isAggregateIRType(callInst.getType()) &&
                          getAggregateIRByteSize(callInst.getType()) > 0 &&
                          callee.rfind("sph_", 0) != 0;
            uint64_t sretAddr = 0;
            if (isSret) {
                sretAddr = allocMem(getAggregateIRByteSize(callInst.getType()));
                if (sretAddr == 0) return false;
            }
            return executeFunction(*fnIt->second, args, sretAddr, retOut);
        }

        // 2. Built-in runtime intrinsics
        if (dispatchRuntime(callee, args, retOut)) {
            return m_result.errorMessage.empty();
        }

        return fail("'" + callee + "' requires native OS execution (inspect x86_64 Assembly / LLVM IR tabs or run with native sphc)", true);
    }

    uint64_t arg(const std::vector<uint64_t>& args, size_t idx) const noexcept {
        return idx < args.size() ? args[idx] : 0;
    }

    bool dispatchRuntime(const std::string& name, const std::vector<uint64_t>& args, uint64_t& retOut) {
        // --- Printing ---
        if (name == "sph_println_i32") {
            m_stdout << static_cast<int32_t>(arg(args, 0) & 0xFFFFFFFFULL) << '\n';
            return true;
        }
        if (name == "sph_println_i64") {
            m_stdout << static_cast<int64_t>(arg(args, 0)) << '\n';
            return true;
        }
        if (name == "sph_println_f32") {
            m_stdout << formatFloatPrintf(static_cast<double>(bitsToFloat(arg(args, 0)))) << '\n';
            return true;
        }
        if (name == "sph_println_f64") {
            m_stdout << formatFloatPrintf(bitsToDouble(arg(args, 0))) << '\n';
            return true;
        }
        if (name == "sph_println_bool") {
            m_stdout << (arg(args, 0) ? "true" : "false") << '\n';
            return true;
        }
        if (name == "sph_println_string") {
            m_stdout << readCString(arg(args, 0)) << '\n';
            return true;
        }
        if (name == "sph_println_str_slice") {
            m_stdout << readSliceString(arg(args, 0), static_cast<int64_t>(arg(args, 1))) << '\n';
            return true;
        }
        if (name == "sph_println_f32x4") {
            float v[4] = {0, 0, 0, 0};
            readMem(arg(args, 0), v, sizeof(v));
            m_stdout << "f32x4(" << formatFloatPrintf(v[0]) << ", " << formatFloatPrintf(v[1])
                     << ", " << formatFloatPrintf(v[2]) << ", " << formatFloatPrintf(v[3]) << ")\n";
            return true;
        }
        if (name == "sph_println_i32x4") {
            int32_t v[4] = {0, 0, 0, 0};
            readMem(arg(args, 0), v, sizeof(v));
            m_stdout << "i32x4(" << v[0] << ", " << v[1] << ", " << v[2] << ", " << v[3] << ")\n";
            return true;
        }
        if (name == "sph_println_f64x2") {
            double v[2] = {0, 0};
            readMem(arg(args, 0), v, sizeof(v));
            m_stdout << "f64x2(" << formatFloatPrintf(v[0]) << ", " << formatFloatPrintf(v[1]) << ")\n";
            return true;
        }
        if (name == "sph_println_i64x2") {
            int64_t v[2] = {0, 0};
            readMem(arg(args, 0), v, sizeof(v));
            m_stdout << "i64x2(" << v[0] << ", " << v[1] << ")\n";
            return true;
        }

        // --- Allocator / Arena / Result / Panic ---
        if (name == "sph_alloc") {
            retOut = allocMem(static_cast<size_t>(arg(args, 0)));
            return true;
        }
        if (name == "sph_free") {
            return true;
        }
        if (name == "sph_rc_alloc" || name == "sph_arc_alloc") {
            uint64_t p = allocMem(static_cast<size_t>(arg(args, 0)));
            if (p != 0) m_rcCounts[p] = 1;
            retOut = p;
            return true;
        }
        if (name == "sph_rc_retain" || name == "sph_arc_retain") {
            uint64_t p = arg(args, 0);
            if (p != 0) m_rcCounts[p]++;
            return true;
        }
        if (name == "sph_rc_release" || name == "sph_arc_release") {
            uint64_t p = arg(args, 0);
            if (p != 0 && m_rcCounts[p] > 0) m_rcCounts[p]--;
            return true;
        }
        if (name == "sph_rc_count" || name == "sph_arc_count") {
            auto it = m_rcCounts.find(arg(args, 0));
            retOut = (it != m_rcCounts.end()) ? it->second : 0;
            return true;
        }
        if (name == "sph_arena_create") {
            ArenaObject arena;
            arena.chunkSize = static_cast<size_t>(std::max<int64_t>(256, static_cast<int64_t>(arg(args, 0))));
            m_arenaPool.push_back(std::move(arena));
            retOut = kArenaHandleBase + static_cast<uint64_t>(m_arenaPool.size() - 1);
            return true;
        }
        if (name == "sph_arena_alloc") {
            retOut = allocMem(static_cast<size_t>(arg(args, 1)));
            return true;
        }
        if (name == "sph_arena_reset" || name == "sph_arena_destroy" ||
            name == "sph_runtime_configure_limits" || name == "sph_set_memory_limit" ||
            name == "sph_set_arena_default_capacity") {
            return true;
        }
        if (name == "sph_get_memory_limit") {
            retOut = static_cast<uint64_t>(m_opts.maxMemoryBytes);
            return true;
        }
        if (name == "sph_panic") {
            fail("panic: " + readCString(arg(args, 0)));
            return true;
        }
        if (name == "sph_trap_bounds") {
            fail("bounds check failed at " + readCString(arg(args, 0)) + ":" + std::to_string(static_cast<int32_t>(arg(args, 1))));
            return true;
        }
        if (name == "sph_trap_null") {
            fail("null pointer trap at " + readCString(arg(args, 0)) + ":" + std::to_string(static_cast<int32_t>(arg(args, 1))));
            return true;
        }
        if (name == "sph_process_exit") {
            fail("process exited with code " + std::to_string(static_cast<int32_t>(arg(args, 0))));
            return true;
        }
        if (name == "sph_random_u32") {
            m_rngState ^= m_rngState >> 12;
            m_rngState ^= m_rngState << 25;
            m_rngState ^= m_rngState >> 27;
            retOut = static_cast<uint32_t>((m_rngState * 0x2545F4914F6CDD1DULL) >> 32);
            return true;
        }
        if (name == "sph_time_millis") {
            retOut = static_cast<uint64_t>(m_steps / 100);
            return true;
        }
        if (name == "sph_time_micros") {
            retOut = static_cast<uint64_t>(m_steps * 10);
            return true;
        }

        // --- Strings & StringBuf & FmtBuf ---
        if (name == "sph_string_len") {
            retOut = static_cast<uint64_t>(readCString(arg(args, 0)).size());
            return true;
        }
        if (name == "sph_string_concat" || name == "sph_string_append") {
            retOut = internString(readCString(arg(args, 0)) + readCString(arg(args, 1)));
            return true;
        }
        if (name == "sph_string_eq") {
            retOut = (readCString(arg(args, 0)) == readCString(arg(args, 1))) ? 1ULL : 0ULL;
            return true;
        }
        if (name == "sph_string_slice_eq") {
            std::string a = readSliceString(arg(args, 0), static_cast<int64_t>(arg(args, 1)));
            std::string b = readSliceString(arg(args, 2), static_cast<int64_t>(arg(args, 3)));
            retOut = (a == b) ? 1ULL : 0ULL;
            return true;
        }
        if (name == "sph_string_slice_concat" || name == "sph_string_append_len") {
            std::string a = readSliceString(arg(args, 0), static_cast<int64_t>(arg(args, 1)));
            std::string b = readSliceString(arg(args, 2), static_cast<int64_t>(arg(args, 3)));
            retOut = internString(a + b);
            return true;
        }
        if (name == "sph_string_concat_n") {
            int32_t count = static_cast<int32_t>(arg(args, 0));
            uint64_t partsAddr = arg(args, 1);
            uint64_t lensAddr = arg(args, 2);
            std::string out;
            for (int32_t i = 0; i < count; ++i) {
                uint64_t p = 0;
                int64_t l = 0;
                readMem(partsAddr + static_cast<uint64_t>(i) * 8, &p, sizeof(p));
                readMem(lensAddr + static_cast<uint64_t>(i) * 8, &l, sizeof(l));
                out += readSliceString(p, l);
            }
            retOut = internString(out);
            return true;
        }
        if (name == "sph_string_slice") {
            std::string s = readCString(arg(args, 0));
            int64_t start = static_cast<int64_t>(arg(args, 1));
            int64_t len = static_cast<int64_t>(arg(args, 2));
            if (start < 0) start = 0;
            if (len < 0) len = 0;
            size_t ustart = std::min(static_cast<size_t>(start), s.size());
            size_t ulen = std::min(static_cast<size_t>(len), s.size() - ustart);
            retOut = internString(s.substr(ustart, ulen));
            return true;
        }
        if (name == "sph_string_buf_init" || name == "sph_string_buf_init_with_cap" || name == "sph_string_buf_drop") {
            uint64_t bufAddr = arg(args, 0);
            if (bufAddr >= kMemBase) {
                uint64_t zero[3] = {0, 0, 0};
                writeMem(bufAddr, zero, sizeof(zero));
            }
            return true;
        }
        if (name == "sph_string_buf_from_str" || name == "sph_string_buf_push_str") {
            uint64_t bufAddr = arg(args, 0);
            std::string piece = readSliceString(arg(args, 1), static_cast<int64_t>(arg(args, 2)));
            uint64_t ptr = 0;
            int64_t len = 0, cap = 0;
            readMem(bufAddr, &ptr, 8);
            readMem(bufAddr + 8, &len, 8);
            std::string cur = (name == "sph_string_buf_push_str" && ptr != 0) ? readSliceString(ptr, len) : "";
            cur += piece;
            uint64_t newPtr = internString(cur);
            int64_t newLen = static_cast<int64_t>(cur.size());
            cap = newLen + 1;
            writeMem(bufAddr, &newPtr, 8);
            writeMem(bufAddr + 8, &newLen, 8);
            writeMem(bufAddr + 16, &cap, 8);
            return true;
        }
        if (name == "sph_string_buf_push_i32" || name == "sph_string_buf_push_i64" ||
            name == "sph_string_buf_push_f64" || name == "sph_string_buf_push_bool" ||
            name == "sph_string_buf_push_byte" || name == "sph_string_buf_push_char") {
            uint64_t bufAddr = arg(args, 0);
            uint64_t ptr = 0;
            int64_t len = 0, cap = 0;
            readMem(bufAddr, &ptr, 8);
            readMem(bufAddr + 8, &len, 8);
            std::string cur = ptr != 0 ? readSliceString(ptr, len) : "";
            if (name == "sph_string_buf_push_i32") cur += std::to_string(static_cast<int32_t>(arg(args, 1)));
            else if (name == "sph_string_buf_push_i64") cur += std::to_string(static_cast<int64_t>(arg(args, 1)));
            else if (name == "sph_string_buf_push_f64") cur += formatFloatPrintf(bitsToDouble(arg(args, 1)));
            else if (name == "sph_string_buf_push_bool") cur += (arg(args, 1) ? "true" : "false");
            else cur.push_back(static_cast<char>(arg(args, 1) & 0xFF));
            uint64_t newPtr = internString(cur);
            int64_t newLen = static_cast<int64_t>(cur.size());
            cap = newLen + 1;
            writeMem(bufAddr, &newPtr, 8);
            writeMem(bufAddr + 8, &newLen, 8);
            writeMem(bufAddr + 16, &cap, 8);
            return true;
        }
        if (name == "sph_string_buf_cstr") {
            uint64_t bufAddr = arg(args, 0);
            uint64_t ptr = 0;
            readMem(bufAddr, &ptr, 8);
            retOut = ptr ? ptr : internString("");
            return true;
        }
        if (name == "sph_string_buf_clear") {
            uint64_t bufAddr = arg(args, 0);
            int64_t zero = 0;
            writeMem(bufAddr + 8, &zero, 8);
            return true;
        }

        // --- Vec<T> ---
        if (name == "sph_vec_create") {
            VecObject v;
            v.elemSize = static_cast<size_t>(std::max<int64_t>(1, static_cast<int64_t>(arg(args, 0))));
            m_vecPool.push_back(std::move(v));
            retOut = kVecHandleBase + static_cast<uint64_t>(m_vecPool.size() - 1);
            return true;
        }
        if (name == "sph_vec_destroy") return true;
        if (name == "sph_vec_len" || name == "sph_vec_cap") {
            uint64_t h = arg(args, 0);
            if (h >= kVecHandleBase && (h - kVecHandleBase) < m_vecPool.size()) {
                retOut = static_cast<uint64_t>(m_vecPool[h - kVecHandleBase].len);
            } else {
                retOut = 0;
            }
            return true;
        }
        if (name == "sph_vec_push") {
            uint64_t h = arg(args, 0);
            uint64_t elemPtr = arg(args, 1);
            if (h >= kVecHandleBase && (h - kVecHandleBase) < m_vecPool.size()) {
                auto& v = m_vecPool[h - kVecHandleBase];
                size_t oldSz = v.data.size();
                v.data.resize(oldSz + v.elemSize, 0);
                readMem(elemPtr, v.data.data() + oldSz, v.elemSize);
                v.len++;
            }
            return true;
        }
        if (name == "sph_vec_get") {
            uint64_t h = arg(args, 0);
            int64_t idx = static_cast<int64_t>(arg(args, 1));
            if (h >= kVecHandleBase && (h - kVecHandleBase) < m_vecPool.size()) {
                const auto& v = m_vecPool[h - kVecHandleBase];
                if (idx >= 0 && static_cast<size_t>(idx) < v.len) {
                    uint64_t tmp = allocMem(v.elemSize);
                    if (tmp != 0) {
                        writeMem(tmp, v.data.data() + static_cast<size_t>(idx) * v.elemSize, v.elemSize);
                        retOut = tmp;
                        return true;
                    }
                }
            }
            fail("Vec index out of bounds");
            return true;
        }

        // --- Result<T, E> ---
        if (name == "sph_result_create_ok" || name == "sph_result_create_err") {
            int64_t sz = std::max<int64_t>(8, static_cast<int64_t>(arg(args, 0)));
            uint64_t p = allocMem(8 + static_cast<size_t>(sz));
            if (p != 0) {
                int32_t isErr = (name == "sph_result_create_err") ? 1 : 0;
                writeMem(p, &isErr, 4);
                uint64_t valPtr = arg(args, 1);
                if (valPtr >= kMemBase) {
                    std::vector<uint8_t> buf(static_cast<size_t>(sz));
                    readMem(valPtr, buf.data(), buf.size());
                    writeMem(p + 8, buf.data(), buf.size());
                }
            }
            retOut = p;
            return true;
        }
        if (name == "sph_result_is_ok" || name == "sph_result_is_err") {
            int32_t isErr = 0;
            readMem(arg(args, 0), &isErr, 4);
            retOut = (name == "sph_result_is_ok") ? (isErr == 0 ? 1ULL : 0ULL) : (isErr != 0 ? 1ULL : 0ULL);
            return true;
        }
        if (name == "sph_result_unwrap") {
            retOut = arg(args, 0) + 8;
            return true;
        }
        if (name == "sph_result_destroy") return true;

        // --- 128-bit SIMD ---
        if (name.rfind("sph_simd_", 0) == 0) {
            return dispatchSimd(name, args, retOut);
        }

        // --- Dynamic PHP Compat ---
        if (name.rfind("sph_value_", 0) == 0 || name.rfind("sph_array_", 0) == 0 ||
            name.rfind("sph_dynamic_", 0) == 0 || name.rfind("sph_echo_", 0) == 0 ||
            name.rfind("sph_object_", 0) == 0 || name == "sph_var_dump") {
            return dispatchDynamic(name, args, retOut);
        }

        // --- ByteBuffer ---
        if (name == "sph_buffer_alloc") {
            ByteBufObject b;
            b.data.resize(static_cast<size_t>(std::max<int64_t>(0, static_cast<int64_t>(arg(args, 0)))), 0);
            m_bufPool.push_back(std::move(b));
            retOut = kBufHandleBase + static_cast<uint64_t>(m_bufPool.size() - 1);
            return true;
        }
        if (name == "sph_buffer_free") return true;

        return false;
    }

    bool dispatchSimd(const std::string& name, const std::vector<uint64_t>& args, uint64_t& retOut) {
        if (name == "sph_simd_f32x4_construct") {
            float v[4] = { bitsToFloat(arg(args, 1)), bitsToFloat(arg(args, 2)),
                           bitsToFloat(arg(args, 3)), bitsToFloat(arg(args, 4)) };
            writeMem(arg(args, 0), v, sizeof(v));
            return true;
        }
        if (name == "sph_simd_f32x4_splat") {
            float s = bitsToFloat(arg(args, 1));
            float v[4] = {s, s, s, s};
            writeMem(arg(args, 0), v, sizeof(v));
            return true;
        }
        if (name == "sph_simd_f32x4_zero") {
            float v[4] = {0, 0, 0, 0};
            writeMem(arg(args, 0), v, sizeof(v));
            return true;
        }
        if (name == "sph_simd_f32x4_load") {
            float v[4] = {0, 0, 0, 0};
            readMem(arg(args, 1), v, sizeof(v));
            writeMem(arg(args, 0), v, sizeof(v));
            return true;
        }
        if (name == "sph_simd_f32x4_get") {
            float v[4] = {0, 0, 0, 0};
            readMem(arg(args, 0), v, sizeof(v));
            int32_t idx = static_cast<int32_t>(arg(args, 1));
            retOut = (idx >= 0 && idx < 4) ? floatToBits(v[idx]) : 0;
            return true;
        }
        if (name == "sph_simd_f32x4_set") {
            float v[4] = {0, 0, 0, 0};
            readMem(arg(args, 0), v, sizeof(v));
            int32_t idx = static_cast<int32_t>(arg(args, 1));
            if (idx >= 0 && idx < 4) v[idx] = bitsToFloat(arg(args, 2));
            writeMem(arg(args, 0), v, sizeof(v));
            return true;
        }
        if (name == "sph_simd_f32x4_add" || name == "sph_simd_f32x4_sub" ||
            name == "sph_simd_f32x4_mul" || name == "sph_simd_f32x4_div" ||
            name == "sph_simd_f32x4_min" || name == "sph_simd_f32x4_max") {
            float a[4] = {0}, b[4] = {0}, o[4] = {0};
            readMem(arg(args, 1), a, sizeof(a));
            readMem(arg(args, 2), b, sizeof(b));
            for (int i = 0; i < 4; ++i) {
                if (name.ends_with("_add")) o[i] = a[i] + b[i];
                else if (name.ends_with("_sub")) o[i] = a[i] - b[i];
                else if (name.ends_with("_mul")) o[i] = a[i] * b[i];
                else if (name.ends_with("_div")) o[i] = a[i] / b[i];
                else if (name.ends_with("_min")) o[i] = std::min(a[i], b[i]);
                else o[i] = std::max(a[i], b[i]);
            }
            writeMem(arg(args, 0), o, sizeof(o));
            return true;
        }
        if (name == "sph_simd_f32x4_sqrt" || name == "sph_simd_f32x4_abs") {
            float a[4] = {0}, o[4] = {0};
            readMem(arg(args, 1), a, sizeof(a));
            for (int i = 0; i < 4; ++i) {
                o[i] = name.ends_with("_sqrt") ? std::sqrt(a[i]) : std::fabs(a[i]);
            }
            writeMem(arg(args, 0), o, sizeof(o));
            return true;
        }
        if (name == "sph_simd_f32x4_sum") {
            float a[4] = {0};
            readMem(arg(args, 0), a, sizeof(a));
            retOut = floatToBits(a[0] + a[1] + a[2] + a[3]);
            return true;
        }
        if (name == "sph_simd_f32x4_dot") {
            float a[4] = {0}, b[4] = {0};
            readMem(arg(args, 0), a, sizeof(a));
            readMem(arg(args, 1), b, sizeof(b));
            retOut = floatToBits(a[0]*b[0] + a[1]*b[1] + a[2]*b[2] + a[3]*b[3]);
            return true;
        }
        if (name == "sph_simd_i32x4_construct") {
            int32_t v[4] = { static_cast<int32_t>(arg(args, 1)), static_cast<int32_t>(arg(args, 2)),
                             static_cast<int32_t>(arg(args, 3)), static_cast<int32_t>(arg(args, 4)) };
            writeMem(arg(args, 0), v, sizeof(v));
            return true;
        }
        if (name == "sph_simd_i32x4_splat") {
            int32_t s = static_cast<int32_t>(arg(args, 1));
            int32_t v[4] = {s, s, s, s};
            writeMem(arg(args, 0), v, sizeof(v));
            return true;
        }
        if (name == "sph_simd_i32x4_zero") {
            int32_t v[4] = {0, 0, 0, 0};
            writeMem(arg(args, 0), v, sizeof(v));
            return true;
        }
        if (name == "sph_simd_i32x4_load") {
            int32_t v[4] = {0, 0, 0, 0};
            readMem(arg(args, 1), v, sizeof(v));
            writeMem(arg(args, 0), v, sizeof(v));
            return true;
        }
        if (name == "sph_simd_i32x4_add" || name == "sph_simd_i32x4_sub" || name == "sph_simd_i32x4_mul") {
            int32_t a[4] = {0}, b[4] = {0}, o[4] = {0};
            readMem(arg(args, 1), a, sizeof(a));
            readMem(arg(args, 2), b, sizeof(b));
            for (int i = 0; i < 4; ++i) {
                if (name.ends_with("_add")) o[i] = a[i] + b[i];
                else if (name.ends_with("_sub")) o[i] = a[i] - b[i];
                else o[i] = a[i] * b[i];
            }
            writeMem(arg(args, 0), o, sizeof(o));
            return true;
        }
        if (name == "sph_simd_i32x4_sum") {
            int32_t a[4] = {0};
            readMem(arg(args, 0), a, sizeof(a));
            retOut = static_cast<uint64_t>(static_cast<int64_t>(a[0] + a[1] + a[2] + a[3]));
            return true;
        }
        if (name == "sph_simd_i32x4_dot") {
            int32_t a[4] = {0}, b[4] = {0};
            readMem(arg(args, 0), a, sizeof(a));
            readMem(arg(args, 1), b, sizeof(b));
            retOut = static_cast<uint64_t>(static_cast<int64_t>(a[0]*b[0] + a[1]*b[1] + a[2]*b[2] + a[3]*b[3]));
            return true;
        }
        if (name == "sph_simd_f64x2_construct") {
            double v[2] = { bitsToDouble(arg(args, 1)), bitsToDouble(arg(args, 2)) };
            writeMem(arg(args, 0), v, sizeof(v));
            return true;
        }
        if (name == "sph_simd_f64x2_add" || name == "sph_simd_f64x2_sub" || name == "sph_simd_f64x2_mul") {
            double a[2] = {0}, b[2] = {0}, o[2] = {0};
            readMem(arg(args, 1), a, sizeof(a));
            readMem(arg(args, 2), b, sizeof(b));
            for (int i = 0; i < 2; ++i) {
                if (name.ends_with("_add")) o[i] = a[i] + b[i];
                else if (name.ends_with("_sub")) o[i] = a[i] - b[i];
                else o[i] = a[i] * b[i];
            }
            writeMem(arg(args, 0), o, sizeof(o));
            return true;
        }
        if (name == "sph_simd_f64x2_dot") {
            double a[2] = {0}, b[2] = {0};
            readMem(arg(args, 0), a, sizeof(a));
            readMem(arg(args, 1), b, sizeof(b));
            retOut = doubleToBits(a[0]*b[0] + a[1]*b[1]);
            return true;
        }
        return false;
    }

    bool dispatchDynamic(const std::string& name, const std::vector<uint64_t>& args, uint64_t& retOut) {
        if (name == "sph_value_create_null") {
            retOut = allocDyn(DynValue{});
            return true;
        }
        if (name == "sph_value_create_bool") {
            DynValue v; v.kind = DynValue::Kind::Bool; v.boolVal = (arg(args, 0) != 0);
            retOut = allocDyn(std::move(v));
            return true;
        }
        if (name == "sph_value_create_int") {
            DynValue v; v.kind = DynValue::Kind::Int; v.intVal = static_cast<int64_t>(arg(args, 0));
            retOut = allocDyn(std::move(v));
            return true;
        }
        if (name == "sph_value_create_float") {
            DynValue v; v.kind = DynValue::Kind::Float; v.floatVal = bitsToDouble(arg(args, 0));
            retOut = allocDyn(std::move(v));
            return true;
        }
        if (name == "sph_value_create_string") {
            DynValue v; v.kind = DynValue::Kind::String; v.strVal = readCString(arg(args, 0));
            retOut = allocDyn(std::move(v));
            return true;
        }
        if (name == "sph_value_create_string_len") {
            DynValue v; v.kind = DynValue::Kind::String;
            v.strVal = readSliceString(arg(args, 0), static_cast<int64_t>(arg(args, 1)));
            retOut = allocDyn(std::move(v));
            return true;
        }
        if (name == "sph_value_create_array_empty" || name == "sph_array_create") {
            DynValue v; v.kind = DynValue::Kind::Array;
            retOut = allocDyn(std::move(v));
            return true;
        }
        if (name == "sph_value_create_array") {
            retOut = arg(args, 0);
            return true;
        }
        if (name == "sph_value_create_object" || name == "sph_object_create") {
            DynValue v; v.kind = DynValue::Kind::Object; v.className = readCString(arg(args, 0));
            retOut = allocDyn(std::move(v));
            return true;
        }
        if (name == "sph_value_destroy" || name == "sph_array_destroy" || name == "sph_object_destroy") {
            return true;
        }
        if (name == "sph_value_to_int") {
            DynValue* v = getDyn(arg(args, 0));
            if (!v) { retOut = arg(args, 0); return true; }
            if (v->kind == DynValue::Kind::Int) retOut = static_cast<uint64_t>(v->intVal);
            else if (v->kind == DynValue::Kind::Float) retOut = static_cast<uint64_t>(static_cast<int64_t>(v->floatVal));
            else if (v->kind == DynValue::Kind::Bool) retOut = v->boolVal ? 1ULL : 0ULL;
            else if (v->kind == DynValue::Kind::String) {
                try { retOut = static_cast<uint64_t>(std::stoll(v->strVal)); } catch (...) { retOut = 0; }
            } else retOut = 0;
            return true;
        }
        if (name == "sph_value_to_float") {
            DynValue* v = getDyn(arg(args, 0));
            if (!v) { retOut = 0; return true; }
            if (v->kind == DynValue::Kind::Float) retOut = doubleToBits(v->floatVal);
            else if (v->kind == DynValue::Kind::Int) retOut = doubleToBits(static_cast<double>(v->intVal));
            else if (v->kind == DynValue::Kind::Bool) retOut = doubleToBits(v->boolVal ? 1.0 : 0.0);
            else retOut = doubleToBits(0.0);
            return true;
        }
        if (name == "sph_value_to_bool") {
            DynValue* v = getDyn(arg(args, 0));
            if (!v) { retOut = arg(args, 0) ? 1ULL : 0ULL; return true; }
            bool b = false;
            if (v->kind == DynValue::Kind::Bool) b = v->boolVal;
            else if (v->kind == DynValue::Kind::Int) b = (v->intVal != 0);
            else if (v->kind == DynValue::Kind::Float) b = (v->floatVal != 0.0);
            else if (v->kind == DynValue::Kind::String) b = !v->strVal.empty() && v->strVal != "0";
            else if (v->kind == DynValue::Kind::Array) b = !v->arrayEntries.empty();
            retOut = b ? 1ULL : 0ULL;
            return true;
        }
        if (name == "sph_value_to_string") {
            retOut = internString(dynToString(arg(args, 0)));
            return true;
        }
        if (name == "sph_array_set") {
            DynValue* arr = getDyn(arg(args, 0));
            std::string key = dynToString(arg(args, 1));
            uint64_t elem = arg(args, 2);
            if (arr && arr->kind == DynValue::Kind::Array) {
                bool found = false;
                for (auto& kv : arr->arrayEntries) {
                    if (kv.first == key) { kv.second = elem; found = true; break; }
                }
                if (!found) arr->arrayEntries.emplace_back(key, elem);
                DynValue* kv = getDyn(arg(args, 1));
                if (kv && kv->kind == DynValue::Kind::Int && kv->intVal >= arr->nextAutoIndex) {
                    arr->nextAutoIndex = kv->intVal + 1;
                }
            }
            return true;
        }
        if (name == "sph_array_append") {
            DynValue* arr = getDyn(arg(args, 0));
            if (arr && arr->kind == DynValue::Kind::Array) {
                std::string key = std::to_string(arr->nextAutoIndex++);
                arr->arrayEntries.emplace_back(key, arg(args, 1));
            }
            return true;
        }
        if (name == "sph_array_get") {
            DynValue* arr = getDyn(arg(args, 0));
            std::string key = dynToString(arg(args, 1));
            if (arr && arr->kind == DynValue::Kind::Array) {
                for (const auto& kv : arr->arrayEntries) {
                    if (kv.first == key) { retOut = kv.second; return true; }
                }
            }
            retOut = allocDyn(DynValue{});
            return true;
        }
        if (name == "sph_array_count") {
            DynValue* arr = getDyn(arg(args, 0));
            retOut = (arr && arr->kind == DynValue::Kind::Array) ? static_cast<uint64_t>(arr->arrayEntries.size()) : 0;
            return true;
        }
        if (name == "sph_object_set_property") {
            DynValue* obj = getDyn(arg(args, 0));
            if (obj && obj->kind == DynValue::Kind::Object) {
                obj->props[readCString(arg(args, 1))] = arg(args, 2);
            }
            return true;
        }
        if (name == "sph_object_get_property") {
            DynValue* obj = getDyn(arg(args, 0));
            if (obj && obj->kind == DynValue::Kind::Object) {
                auto it = obj->props.find(readCString(arg(args, 1)));
                if (it != obj->props.end()) { retOut = it->second; return true; }
            }
            retOut = allocDyn(DynValue{});
            return true;
        }
        if (name == "sph_dynamic_concat") {
            DynValue v;
            v.kind = DynValue::Kind::String;
            v.strVal = dynToString(arg(args, 0)) + dynToString(arg(args, 1));
            retOut = allocDyn(std::move(v));
            return true;
        }
        if (name == "sph_dynamic_add" || name == "sph_dynamic_sub" || name == "sph_dynamic_mul" || name == "sph_dynamic_div") {
            auto asNum = [&](uint64_t h, double& d, bool& isF) -> int64_t {
                DynValue* v = getDyn(h);
                if (!v) { d = 0; isF = false; return 0; }
                if (v->kind == DynValue::Kind::Float) { isF = true; d = v->floatVal; return static_cast<int64_t>(d); }
                if (v->kind == DynValue::Kind::Int) { d = static_cast<double>(v->intVal); return v->intVal; }
                if (v->kind == DynValue::Kind::Bool) { d = v->boolVal ? 1.0 : 0.0; return v->boolVal ? 1 : 0; }
                return 0;
            };
            double da = 0, db = 0;
            bool fa = false, fb = false;
            int64_t ia = asNum(arg(args, 0), da, fa);
            int64_t ib = asNum(arg(args, 1), db, fb);
            DynValue out;
            if (fa || fb || name == "sph_dynamic_div") {
                out.kind = DynValue::Kind::Float;
                if (name == "sph_dynamic_add") out.floatVal = da + db;
                else if (name == "sph_dynamic_sub") out.floatVal = da - db;
                else if (name == "sph_dynamic_mul") out.floatVal = da * db;
                else out.floatVal = (db != 0.0) ? (da / db) : 0.0;
            } else {
                out.kind = DynValue::Kind::Int;
                if (name == "sph_dynamic_add") out.intVal = ia + ib;
                else if (name == "sph_dynamic_sub") out.intVal = ia - ib;
                else out.intVal = ia * ib;
            }
            retOut = allocDyn(std::move(out));
            return true;
        }
        if (name == "sph_echo_value") {
            m_stdout << dynToString(arg(args, 0));
            return true;
        }
        if (name == "sph_echo_string") {
            m_stdout << readCString(arg(args, 0));
            return true;
        }
        if (name == "sph_echo_str_slice") {
            m_stdout << readSliceString(arg(args, 0), static_cast<int64_t>(arg(args, 1)));
            return true;
        }
        if (name == "sph_echo_i32") {
            m_stdout << static_cast<int32_t>(arg(args, 0));
            return true;
        }
        if (name == "sph_echo_i64") {
            m_stdout << static_cast<int64_t>(arg(args, 0));
            return true;
        }
        if (name == "sph_echo_f64") {
            m_stdout << formatFloatPrintf(bitsToDouble(arg(args, 0)));
            return true;
        }
        if (name == "sph_echo_bool") {
            m_stdout << (arg(args, 0) ? "1" : "");
            return true;
        }
        if (name == "sph_var_dump") {
            dumpDynValue(arg(args, 0), 0);
            return true;
        }
        return false;
    }
};

} // namespace

IRInterpreterResult IRInterpreter::execute(const IRModule& module) {
    InterpreterVM vm(module, m_options);
    return vm.run();
}

} // namespace sph
