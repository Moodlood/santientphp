#include "X86_64CodeGen.hpp"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <sstream>
#include <vector>

#define m_out (*m_pOut)

namespace sph {

namespace {

std::string peepholeOptimizeFunctionAsm(const std::string& rawAsm) {
    std::vector<std::string> lines;
    {
        std::istringstream iss(rawAsm);
        std::string ln;
        while (std::getline(iss, ln)) {
            lines.push_back(std::move(ln));
        }
    }

    auto trimLine = [](std::string_view sv) -> std::string_view {
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) sv.remove_suffix(1);
        return sv;
    };

    auto parseMovPair = [&](std::string_view trimmed, std::string_view& outMnemonic,
                            std::string_view& outDst, std::string_view& outSrc) -> bool {
        size_t sp = trimmed.find(' ');
        if (sp == std::string_view::npos) return false;
        outMnemonic = trimmed.substr(0, sp);
        if (outMnemonic != "mov" && outMnemonic != "movaps" && outMnemonic != "movups" &&
            outMnemonic != "movapd" && outMnemonic != "movupd" &&
            outMnemonic != "movss" && outMnemonic != "movsd") {
            return false;
        }
        std::string_view rest = trimLine(trimmed.substr(sp + 1));
        size_t comma = rest.find(',');
        if (comma == std::string_view::npos) return false;
        outDst = trimLine(rest.substr(0, comma));
        outSrc = trimLine(rest.substr(comma + 1));
        return !outDst.empty() && !outSrc.empty();
    };

    std::ostringstream out;
    for (size_t i = 0; i < lines.size(); ++i) {
        std::string_view cur = trimLine(lines[i]);

        // 1. Eliminate self-moves: mov reg, reg (note: keep 32-bit `mov eax, eax` zero-extension if ever emitted? Wait: `mov eax, eax` has dst==src and zero-extends upper 32 bits; only drop 64-bit GPR or XMM self-moves!)
        std::string_view mn, dst, src;
        if (parseMovPair(cur, mn, dst, src)) {
            if (dst == src && dst.front() != '[') {
                bool isReg64OrXmm = (dst.rfind("xmm", 0) == 0) ||
                                    (dst.size() >= 2 && dst.front() == 'r' && dst.back() != 'd' && dst.back() != 'w' && dst.back() != 'b');
                if (isReg64OrXmm) {
                    continue;
                }
            }
        }

        // 2. Eliminate fallthrough `jmp .LBL` immediately preceding `.LBL:`
        if (cur.rfind("jmp ", 0) == 0 && i + 1 < lines.size()) {
            std::string_view target = trimLine(cur.substr(4));
            std::string_view nextTrim = trimLine(lines[i + 1]);
            if (!target.empty() && nextTrim.size() == target.size() + 1 &&
                nextTrim.back() == ':' && nextTrim.substr(0, target.size()) == target) {
                continue;
            }
        }

        // 3. Eliminate redundant immediate reload of just-stored stack slot:
        //    mov [rbp - K], rX  (or qword ptr [rbp - K], rX)
        //    mov rX, [rbp - K]  (same 64-bit GPR or XMM register and exact memory operand)
        out << lines[i] << "\n";
        if (parseMovPair(cur, mn, dst, src) && i + 1 < lines.size()) {
            bool dstIsMem = (dst.find('[') != std::string_view::npos);
            bool srcIsReg64OrXmm = (src.rfind("xmm", 0) == 0) ||
                                   (src.size() >= 2 && src.front() == 'r' && src.back() != 'd' && src.back() != 'w' && src.back() != 'b');
            if (dstIsMem && srcIsReg64OrXmm) {
                std::string_view mn2, dst2, src2;
                if (parseMovPair(trimLine(lines[i + 1]), mn2, dst2, src2)) {
                    if (mn2 == mn && dst2 == src && src2 == dst) {
                        ++i; // Skip redundant reload
                    }
                }
            }
        }
    }
    return out.str();
}

} // namespace

bool X86_64CodeGen::isAggregateType(const std::shared_ptr<Type>& type) noexcept {
    return type && (type->isStruct() || type->isClass() || type->isUnion() ||
                    type->isArray() || type->isSlice() || type->isInterface() ||
                    type->isOption() || type->isResult() || type->isClosure() ||
                    type->isString() || type->isStringBuf() || type->isFmtBuf());
}

int32_t X86_64CodeGen::getAggregateByteSize(const std::shared_ptr<Type>& type) noexcept {
    if (!type) return 0;
    if (type->isSlice() || type->isInterface()) {
        return std::max<int32_t>(16, static_cast<int32_t>(type->getSize()));
    }
    return static_cast<int32_t>(type->getSize());
}

const char* X86_64CodeGen::getParamReg(size_t index) const noexcept {
    if (isSysV()) {
        static const char* sysvRegs[] = {"rdi", "rsi", "rdx", "rcx", "r8", "r9"};
        if (index < 6) return sysvRegs[index];
    } else {
        static const char* winRegs[] = {"rcx", "rdx", "r8", "r9"};
        if (index < 4) return winRegs[index];
    }
    return "";
}

const char* X86_64CodeGen::getFastCCParamReg(size_t index, bool fastCC) const noexcept {
    if (isSysV()) {
        return getParamReg(index);
    }
    if (fastCC) {
        static const char* winFastRegs[] = {"rcx", "rdx", "r8", "r9", "r10", "r11"};
        if (index < 6) return winFastRegs[index];
        return "";
    }
    return getParamReg(index);
}

std::string X86_64CodeGen::getReg32(const std::string& reg64) const {
    if (reg64 == "rdi") return "edi";
    if (reg64 == "rsi") return "esi";
    if (reg64 == "rdx") return "edx";
    if (reg64 == "rcx") return "ecx";
    if (reg64 == "rbx") return "ebx";
    if (reg64 == "r8")  return "r8d";
    if (reg64 == "r9")  return "r9d";
    if (reg64 == "r10") return "r10d";
    if (reg64 == "r11") return "r11d";
    if (reg64 == "r12") return "r12d";
    if (reg64 == "r13") return "r13d";
    if (reg64 == "r14") return "r14d";
    if (reg64 == "r15") return "r15d";
    if (reg64 == "rax") return "eax";
    return reg64;
}

std::string X86_64CodeGen::memRef(int32_t localOffset) const {
    if (m_useFramePointer) {
        return "[rbp - " + std::to_string(localOffset) + "]";
    }
    return "[rsp + " + std::to_string(m_rspAllocSize - localOffset) + "]";
}

std::string X86_64CodeGen::argStackRef(int32_t rbpPlusOffset) const {
    if (m_useFramePointer) {
        return "[rbp + " + std::to_string(rbpPlusOffset) + "]";
    }
    int32_t rspOff = m_rspAllocSize + static_cast<int32_t>(m_calleePushCount * 8) + (rbpPlusOffset - 8);
    return "[rsp + " + std::to_string(rspOff) + "]";
}

int32_t X86_64CodeGen::getSlotOffset(const IRValue& val) {
    auto it = m_slots.find(&val);
    if (it != m_slots.end()) {
        return it->second;
    }
    m_currentOffset += 8;
    m_slots[&val] = m_currentOffset;
    return m_currentOffset;
}

void X86_64CodeGen::loadValueToReg(const IRValue& val, const std::string& reg) {
    if (val.isConstant()) {
        if (const auto* global = dynamic_cast<const ConstantGlobal*>(&val)) {
            m_out << "  lea " << reg << ", [rip + " << global->getGlobalName() << "]\n";
            return;
        }
        if (val.getType()->isBoolean()) {
            int num = (val.getName() == "true") ? 1 : 0;
            m_out << "  mov " << reg << ", " << num << "\n";
        } else if (const auto* str = dynamic_cast<const ConstantString*>(&val)) {
            auto it = m_stringLabels.find(str->getValue());
            if (it != m_stringLabels.end()) {
                m_out << "  lea " << reg << ", [rip + " << it->second << "]\n";
                return;
            }
            m_out << "  mov " << reg << ", 0\n";
        } else if (val.getType()->isString()) {
            m_out << "  mov " << reg << ", 0\n";
        } else if (val.getType()->isFloatingPoint()) {
            if (val.getType()->isF32()) {
                float f = 0.0f;
                try { f = std::stof(val.getName()); } catch (...) {}
                uint32_t rawBits = 0;
                std::memcpy(&rawBits, &f, sizeof(f));
                m_out << "  mov " << reg << ", " << rawBits << "\n";
            } else {
                double d = 0.0;
                try { d = std::stod(val.getName()); } catch (...) {}
                uint64_t rawBits = 0;
                std::memcpy(&rawBits, &d, sizeof(d));
                m_out << "  mov " << reg << ", " << rawBits << "\n";
            }
        } else {
            m_out << "  mov " << reg << ", " << val.getName() << "\n";
        }
        return;
    }

    bool isAllocaOrBigStructCall = val.isInstruction() &&
        (static_cast<const IRInstruction&>(val).getOpcode() == IROpcode::Alloca ||
         (static_cast<const IRInstruction&>(val).getOpcode() == IROpcode::Call &&
          isAggregateType(val.getType()) &&
          getAggregateByteSize(val.getType()) > 0 &&
          static_cast<const CallInst&>(val).getCallee().rfind("sph_", 0) != 0));
    if (isAllocaOrBigStructCall) {
        int32_t offset = getSlotOffset(val);
        m_out << "  lea " << reg << ", " << memRef(offset) << "\n";
        return;
    }

    if (m_lsra && m_lsra->hasRegister(&val)) {
        const auto& physReg = m_lsra->getRegister(&val);
        if (physReg != reg) {
            m_out << "  mov " << reg << ", " << physReg << "\n";
        }
        return;
    }

    if (m_lsra && m_lsra->hasFloatRegister(&val)) {
        const auto& xmm = m_lsra->getFloatRegister(&val);
        if (val.getType()->isF32()) {
            m_out << "  movd " << getReg32(reg) << ", " << xmm << "\n";
        } else {
            m_out << "  movq " << reg << ", " << xmm << "\n";
        }
        return;
    }

    int32_t offset = getSlotOffset(val);
    m_out << "  mov " << reg << ", " << memRef(offset) << "\n";
}

void X86_64CodeGen::loadFloatToXmm(const IRValue& val, const std::string& xmmReg) {
    if (val.isConstant()) {
        loadValueToReg(val, "rax");
        if (val.getType()->isF32()) {
            m_out << "  movd " << xmmReg << ", eax\n";
        } else {
            m_out << "  movq " << xmmReg << ", rax\n";
        }
        return;
    }
    if (m_lsra && m_lsra->hasFloatRegister(&val)) {
        const auto& physXmm = m_lsra->getFloatRegister(&val);
        if (physXmm != xmmReg) {
            m_out << (val.getType()->isF32() ? "  movss " : "  movsd ")
                  << xmmReg << ", " << physXmm << "\n";
        }
        return;
    }
    int32_t offset = getSlotOffset(val);
    if (val.getType()->isF32()) {
        m_out << "  movss " << xmmReg << ", dword ptr " << memRef(offset) << "\n";
    } else {
        m_out << "  movsd " << xmmReg << ", qword ptr " << memRef(offset) << "\n";
    }
}

void X86_64CodeGen::storeXmmToFloat(const std::string& xmmReg, const IRValue& val) {
    if (m_lsra && m_lsra->hasFloatRegister(&val)) {
        const auto& physXmm = m_lsra->getFloatRegister(&val);
        if (physXmm != xmmReg) {
            m_out << (val.getType()->isF32() ? "  movss " : "  movsd ")
                  << physXmm << ", " << xmmReg << "\n";
        }
        return;
    }
    int32_t offset = getSlotOffset(val);
    if (val.getType()->isF32()) {
        m_out << "  movss dword ptr " << memRef(offset) << ", " << xmmReg << "\n";
    } else {
        m_out << "  movsd qword ptr " << memRef(offset) << ", " << xmmReg << "\n";
    }
}

void X86_64CodeGen::emitMemoryCopy(const std::string& dstReg, const std::string& srcReg, int32_t byteSize) {
    int32_t off = 0;
    while (off + 8 <= byteSize) {
        m_out << "  mov r10, [" << srcReg << " + " << off << "]\n";
        m_out << "  mov [" << dstReg << " + " << off << "], r10\n";
        off += 8;
    }
    if (off + 4 <= byteSize) {
        m_out << "  mov r10d, dword ptr [" << srcReg << " + " << off << "]\n";
        m_out << "  mov dword ptr [" << dstReg << " + " << off << "], r10d\n";
        off += 4;
    }
    if (off + 2 <= byteSize) {
        m_out << "  mov r10w, word ptr [" << srcReg << " + " << off << "]\n";
        m_out << "  mov word ptr [" << dstReg << " + " << off << "], r10w\n";
        off += 2;
    }
    if (off < byteSize) {
        m_out << "  mov r10b, byte ptr [" << srcReg << " + " << off << "]\n";
        m_out << "  mov byte ptr [" << dstReg << " + " << off << "], r10b\n";
    }
}

void X86_64CodeGen::emitCallArgs(const CallInst& callInst, bool isSret, int32_t dstOffset, bool calleeIsFastCC) {
    const auto& args = callInst.getArgs();
    size_t maxRegs = (!isSysV() && calleeIsFastCC) ? 6 : getMaxRegisterParams();

    struct RegMove {
        std::string dst;
        std::string src;
    };
    struct NonRegLoad {
        std::string dst;
        const IRValue* val; // nullptr => sret hidden buffer
    };
    struct WinFloatMove {
        size_t xmmIdx;
        std::string gprReg;
        bool isF32;
    };

    std::vector<RegMove> regMoves;
    std::vector<NonRegLoad> nonRegLoads;
    std::vector<WinFloatMove> winFloatMoves;

    auto isLsraGpr = [&](const IRValue* v) -> bool {
        if (!v || v->isConstant() || !m_lsra || !m_lsra->hasRegister(v)) return false;
        if (v->isInstruction()) {
            auto op = static_cast<const IRInstruction*>(v)->getOpcode();
            if (op == IROpcode::Alloca) return false;
            if (op == IROpcode::Call && isAggregateType(v->getType()) &&
                getAggregateByteSize(v->getType()) > 0 &&
                static_cast<const CallInst*>(v)->getCallee().rfind("sph_", 0) != 0) {
                return false;
            }
        }
        return true;
    };

    if (isSysV()) {
        size_t intIdx = isSret ? 1 : 0;
        size_t floatIdx = 0;
        size_t stackIdx = 0;
        for (size_t i = 0; i < args.size(); ++i) {
            bool isFloat = args[i]->getType()->isFloatingPoint();
            if ((isFloat && floatIdx >= 8) || (!isFloat && intIdx >= 6)) {
                loadValueToReg(*args[i], "rax");
                int32_t stackOffset = static_cast<int32_t>(stackIdx++ * 8);
                m_out << "  mov [rsp + " << stackOffset << "], rax\n";
            } else if (isFloat) {
                floatIdx++;
            } else {
                intIdx++;
            }
        }

        if (isSret) {
            nonRegLoads.push_back({getParamReg(0), nullptr});
        }
        intIdx = isSret ? 1 : 0;
        for (size_t i = 0; i < args.size(); ++i) {
            if (!args[i]->getType()->isFloatingPoint() && intIdx < 6) {
                const char* regName = getParamReg(intIdx++);
                if (isLsraGpr(args[i].get())) {
                    regMoves.push_back({regName, m_lsra->getRegister(args[i].get())});
                } else {
                    nonRegLoads.push_back({regName, args[i].get()});
                }
            }
        }
    } else {
        size_t regOffset = isSret ? 1 : 0;
        size_t totalArgs = args.size() + regOffset;
        int32_t stackBase = calleeIsFastCC ? 0 : 32;
        for (size_t i = maxRegs; i < totalArgs; ++i) {
            size_t userArgIdx = i - regOffset;
            loadValueToReg(*args[userArgIdx], "rax");
            int32_t stackOffset = stackBase + static_cast<int32_t>((i - maxRegs) * 8);
            m_out << "  mov [rsp + " << stackOffset << "], rax\n";
        }

        if (isSret) {
            nonRegLoads.push_back({getFastCCParamReg(0, calleeIsFastCC), nullptr});
        }
        for (size_t i = 0; i < args.size() && (i + regOffset) < maxRegs; ++i) {
            const char* regName = getFastCCParamReg(i + regOffset, calleeIsFastCC);
            if (isLsraGpr(args[i].get())) {
                regMoves.push_back({regName, m_lsra->getRegister(args[i].get())});
            } else {
                nonRegLoads.push_back({regName, args[i].get()});
            }
            if (args[i]->getType()->isFloatingPoint() && (i + regOffset) < 4) {
                winFloatMoves.push_back({i + regOffset, regName, args[i]->getType()->isF32()});
            }
        }
    }

    if (callInst.isIndirect()) {
        const IRValue* calleeVal = callInst.getCalleeValue().get();
        if (isLsraGpr(calleeVal)) {
            regMoves.push_back({"r10", m_lsra->getRegister(calleeVal)});
        } else {
            nonRegLoads.push_back({"r10", calleeVal});
        }
    }

    // Resolve register-to-register moves without clobbering (e.g. r8 <-> r9)
    while (!regMoves.empty()) {
        auto it = std::find_if(regMoves.begin(), regMoves.end(), [&](const RegMove& m) {
            for (const auto& other : regMoves) {
                if (&other != &m && other.src == m.dst) return false;
            }
            return true;
        });
        if (it != regMoves.end()) {
            if (it->dst != it->src) {
                m_out << "  mov " << it->dst << ", " << it->src << "\n";
            }
            regMoves.erase(it);
        } else {
            std::string cycleSrc = regMoves[0].src;
            std::string cycleDst = regMoves[0].dst;
            const char* scratch = (!isSysV() && calleeIsFastCC) ? "rax" : "r11";
            m_out << "  mov " << scratch << ", " << cycleDst << "\n";
            m_out << "  mov " << cycleDst << ", " << cycleSrc << "\n";
            for (auto& rem : regMoves) {
                if (rem.src == cycleDst) rem.src = scratch;
            }
            regMoves.erase(regMoves.begin());
        }
    }

    // Materialize non-register values (constants, stack slots, allocas, sret buffer)
    for (const auto& nl : nonRegLoads) {
        if (nl.val == nullptr) {
            m_out << "  lea " << nl.dst << ", " << memRef(dstOffset) << "\n";
        } else {
            loadValueToReg(*nl.val, nl.dst);
        }
    }

    if (isSysV()) {
        size_t floatIdx = 0;
        for (size_t i = 0; i < args.size(); ++i) {
            if (args[i]->getType()->isFloatingPoint() && floatIdx < 8) {
                loadFloatToXmm(*args[i], "xmm" + std::to_string(floatIdx++));
            }
        }
        m_out << "  mov al, " << floatIdx << "\n";
    } else {
        for (const auto& wf : winFloatMoves) {
            if (wf.isF32) {
                m_out << "  movd xmm" << wf.xmmIdx << ", " << getReg32(wf.gprReg) << "\n";
            } else {
                m_out << "  movq xmm" << wf.xmmIdx << ", " << wf.gprReg << "\n";
            }
        }
    }
}

void X86_64CodeGen::storeRegToSlot(const std::string& reg, int32_t offset) {
    m_out << "  mov " << memRef(offset) << ", " << reg << "\n";
}

void X86_64CodeGen::storeRegToValue(const std::string& reg, const IRValue& val) {
    if (m_lsra && m_lsra->hasRegister(&val)) {
        const auto& physReg = m_lsra->getRegister(&val);
        if (physReg != reg) {
            m_out << "  mov " << physReg << ", " << reg << "\n";
        }
        return;
    }
    if (m_lsra && m_lsra->hasFloatRegister(&val)) {
        const auto& xmm = m_lsra->getFloatRegister(&val);
        if (val.getType()->isF32()) {
            m_out << "  movd " << xmm << ", " << getReg32(reg) << "\n";
        } else {
            m_out << "  movq " << xmm << ", " << reg << "\n";
        }
        return;
    }
    int32_t offset = getSlotOffset(val);
    storeRegToSlot(reg, offset);
}

void X86_64CodeGen::emitEpilogue(const IRFunction& /*fn*/) {
    for (const auto& xreg : m_usedCalleeSavedXmm) {
        auto it = m_calleeSavedXmmSlots.find(xreg);
        if (it != m_calleeSavedXmmSlots.end()) {
            m_out << "  movups " << xreg << ", " << memRef(it->second) << "\n";
        }
    }
    if (m_useFramePointer) {
        for (const auto& [reg, offset] : m_calleeSavedSlots) {
            m_out << "  mov " << reg << ", [rbp - " << offset << "]\n";
        }
        m_out << "  mov rsp, rbp\n";
        m_out << "  pop rbp\n";
        m_out << "  ret\n";
    } else {
        if (m_rspAllocSize > 0) {
            m_out << "  add rsp, " << m_rspAllocSize << "\n";
        }
        for (auto it = m_usedCalleeSaved.rbegin(); it != m_usedCalleeSaved.rend(); ++it) {
            m_out << "  pop " << *it << "\n";
        }
        m_out << "  ret\n";
    }
}

std::string X86_64CodeGen::getLabel(const IRBasicBlock& bb, const IRFunction& fn) const {
    return "." + fn.getName() + "_" + bb.getName();
}

void X86_64CodeGen::generate(const IRModule& module) {
    m_out << ".intel_syntax noprefix\n";
    m_emittedAnyLoc = false;
    m_condEdgeCounter = 0;
    m_castLabelCounter = 0;
    m_debugFunctions.clear();
    m_lastEmittedLoc = SourceLocation{};

    if (m_debugInfo) {
        for (const auto& [fileId, path] : module.getSourceFiles()) {
            std::string normPath = path;
            for (char& c : normPath) {
                if (c == '\\') c = '/';
            }
            m_out << "  .file " << fileId << " \"" << normPath << "\"\n";
        }
    }

    m_fastccFunctions.clear();
    if (m_optLevel >= OptimizationLevel::O1) {
        std::unordered_set<std::string> addressTaken;
        for (const auto& vt : module.getVTables()) {
            for (const auto& fnName : vt.functionNames) {
                addressTaken.insert(fnName);
            }
        }
        for (const auto& fn : module.getFunctions()) {
            for (const auto& bb : fn->getBlocks()) {
                for (const auto& inst : bb->getInstructions()) {
                    for (const auto* op : getInstructionOperands(*inst)) {
                        if (const auto* cg = dynamic_cast<const ConstantGlobal*>(op)) {
                            addressTaken.insert(cg->getGlobalName());
                        }
                    }
                }
            }
        }
        for (const auto& fn : module.getFunctions()) {
            if (!fn->isDeclaration() &&
                fn->getName() != "main" &&
                fn->getName().rfind("sph_", 0) != 0 &&
                !addressTaken.count(fn->getName())) {
                m_fastccFunctions.insert(fn->getName());
            }
        }
    }

    m_stringLabels.clear();
    int strCounter = 0;
    auto recordString = [&](const IRValue* val) {
        if (!val) return;
        if (const auto* str = dynamic_cast<const ConstantString*>(val)) {
            if (m_stringLabels.find(str->getValue()) == m_stringLabels.end()) {
                m_stringLabels[str->getValue()] = ".Lstr_" + std::to_string(strCounter++);
            }
        }
    };

    for (const auto& fn : module.getFunctions()) {
        for (const auto& bb : fn->getBlocks()) {
            for (const auto& inst : bb->getInstructions()) {
                for (const auto* op : getInstructionOperands(*inst)) {
                    recordString(op);
                }
            }
        }
    }

    if (!module.getVTables().empty() || !m_stringLabels.empty()) {
        m_out << m_target.getRoDataSectionDirective() << "\n";
        for (const auto& vt : module.getVTables()) {
            m_out << vt.name << ":\n";
            for (const auto& fnName : vt.functionNames) {
                m_out << "  .quad " << fnName << "\n";
            }
        }
        for (const auto& [strVal, lbl] : m_stringLabels) {
            m_out << lbl << ":\n";
            m_out << "  .asciz \"";
            for (char c : strVal) {
                if (c == '"') m_out << "\\\"";
                else if (c == '\\') m_out << "\\\\";
                else if (c == '\n') m_out << "\\n";
                else if (c == '\t') m_out << "\\t";
                else if (c == '\r') m_out << "\\r";
                else m_out << c;
            }
            m_out << "\"\n";
        }
        m_out << "\n";
    }

    m_out << ".text\n\n";
    if (m_debugInfo) {
        m_out << ".Ldebug_text_begin:\n";
    }

    for (const auto& fn : module.getFunctions()) {
        if (!fn->isDeclaration()) {
            m_out << ".globl " << fn->getName() << "\n";
            std::string typeDir = m_target.getFunctionTypeDirective(fn->getName());
            if (!typeDir.empty()) {
                m_out << typeDir << "\n";
            }
        }
    }
    m_out << "\n";

    for (const auto& fn : module.getFunctions()) {
        if (!fn->isDeclaration()) {
            if (m_optLevel >= OptimizationLevel::O1 && !m_debugInfo) {
                std::ostringstream fnStream;
                std::ostream* prevOut = m_pOut;
                m_pOut = &fnStream;
                generateFunction(*fn);
                m_pOut = prevOut;
                m_out << peepholeOptimizeFunctionAsm(fnStream.str());
            } else {
                generateFunction(*fn);
            }
            m_out << "\n";
        }
    }

    if (m_debugInfo) {
        m_out << ".Ldebug_text_end:\n";
        emitDwarfDebugInfo(module);
    }

    if (m_target.isLinux()) {
        m_out << ".section .note.GNU-stack,\"\",@progbits\n";
    }
}

void X86_64CodeGen::generateFunction(const IRFunction& fn) {
    m_slots.clear();
    m_currentOffset = 0;
    m_useFramePointer = (m_optLevel == OptimizationLevel::O0) || m_debugInfo;
    m_rspAllocSize = 0;
    m_calleePushCount = 0;

    m_lsra = std::make_unique<LinearScanAllocator>(fn, isSysV());
    m_lsra->allocate();
    m_usedCalleeSaved = m_lsra->getUsedCalleeSavedRegs();
    m_calleeSavedSlots.clear();
    if (m_useFramePointer) {
        for (const auto& reg : m_usedCalleeSaved) {
            m_currentOffset += 8;
            m_calleeSavedSlots[reg] = m_currentOffset;
        }
    }
    m_usedCalleeSavedXmm = m_lsra->getUsedCalleeSavedXmmRegs();
    m_calleeSavedXmmSlots.clear();
    for (const auto& xreg : m_usedCalleeSavedXmm) {
        m_currentOffset += 16;
        m_calleeSavedXmmSlots[xreg] = m_currentOffset;
    }

    m_currentFnReturnsSret = false;
    m_currentFnSretSlot = 0;
    m_currentFnSretSize = 0;
    if (isAggregateType(fn.getReturnType())) {
        int32_t retSize = getAggregateByteSize(fn.getReturnType());
        if (retSize > 0) {
            m_currentFnReturnsSret = true;
            m_currentFnSretSize = retSize;
            m_currentOffset += 8;
            m_currentFnSretSlot = m_currentOffset;
        }
    }

    // Reserve stack slots only for parameters not permanently assigned a register
    const auto& params = fn.getParameters();
    for (const auto& param : params) {
        bool hasReg = param->getType()->isFloatingPoint()
            ? (m_lsra && m_lsra->hasFloatRegister(param.get()))
            : (m_lsra && m_lsra->hasRegister(param.get()));
        if (!hasReg) {
            getSlotOffset(*param);
        }
    }

    bool hasCalls = false;
    bool hasExternalCalls = false;
    bool hasTco = false;
    int32_t maxStackOutgoingArgsBytes = 0;
    size_t maxPhiCopies = 0;
    for (const auto& bb : fn.getBlocks()) {
        size_t bbPhiCount = 0;
        for (const auto& inst : bb->getInstructions()) {
            auto op = inst->getOpcode();
            if (op == IROpcode::Phi) {
                bbPhiCount++;
                bool hasReg = inst->getType()->isFloatingPoint()
                    ? (m_lsra && m_lsra->hasFloatRegister(inst.get()))
                    : (m_lsra && m_lsra->hasRegister(inst.get()));
                if (!hasReg) {
                    getSlotOffset(*inst);
                }
                continue;
            }
            if (op == IROpcode::Call) {
                const auto& callInst = static_cast<const CallInst&>(*inst);
                if (callInst.isTailCall() && !callInst.isIndirect() && callInst.getCallee() == fn.getName()) {
                    hasTco = true;
                } else {
                    hasCalls = true;
                    bool calleeFastCC = !callInst.isIndirect() && m_fastccFunctions.count(callInst.getCallee()) > 0;
                    if (!calleeFastCC) {
                        hasExternalCalls = true;
                    }
                    bool isSret = isAggregateType(callInst.getType()) &&
                        getAggregateByteSize(callInst.getType()) > 0 &&
                        callInst.getCallee().rfind("sph_", 0) != 0;
                    size_t callArgCount = callInst.getArgs().size() + (isSret ? 1 : 0);
                    size_t calleeMaxRegs = (!isSysV() && calleeFastCC) ? 6 : getMaxRegisterParams();
                    int32_t callOutgoing = 0;
                    if (!isSysV() && !calleeFastCC) {
                        callOutgoing = 32;
                    }
                    if (callArgCount > calleeMaxRegs) {
                        callOutgoing += static_cast<int32_t>((callArgCount - calleeMaxRegs) * 8);
                    }
                    if (callOutgoing > maxStackOutgoingArgsBytes) {
                        maxStackOutgoingArgsBytes = callOutgoing;
                    }
                }
            } else if (op == IROpcode::RcAlloc || op == IROpcode::RcRetain ||
                       op == IROpcode::RcRelease || op == IROpcode::ArcAlloc ||
                       op == IROpcode::ArcRetain || op == IROpcode::ArcRelease ||
                       op == IROpcode::SetJmp) {
                hasCalls = true;
                hasExternalCalls = true;
                if (!isSysV() && maxStackOutgoingArgsBytes < 32) {
                    maxStackOutgoingArgsBytes = 32;
                }
            }
            if (op == IROpcode::Alloca) {
                const auto& allocaInst = static_cast<const AllocaInst&>(*inst);
                const auto& allocTy = allocaInst.getAllocatedType();
                int32_t size = allocTy ? static_cast<int32_t>(allocTy->getSize()) : 8;
                if (allocTy && (allocTy->isSlice() || allocTy->isInterface()) && size < 16) {
                    size = 16;
                }
                if (size < 8) size = 8;
                size = (size + 7) & ~7;
                m_currentOffset += size;
                m_slots[inst.get()] = m_currentOffset;
            } else if (op == IROpcode::Call) {
                const auto& callInst = static_cast<const CallInst&>(*inst);
                bool isSret = isAggregateType(callInst.getType()) &&
                    getAggregateByteSize(callInst.getType()) > 0 &&
                    callInst.getCallee().rfind("sph_", 0) != 0;
                if (isSret) {
                    int32_t size = getAggregateByteSize(callInst.getType());
                    if (size < 8) size = 8;
                    size = (size + 7) & ~7;
                    m_currentOffset += size;
                    m_slots[inst.get()] = m_currentOffset;
                } else if (!inst->getType()->isVoid()) {
                    bool hasReg = inst->getType()->isFloatingPoint()
                        ? (m_lsra && m_lsra->hasFloatRegister(inst.get()))
                        : (m_lsra && m_lsra->hasRegister(inst.get()));
                    if (!hasReg) getSlotOffset(*inst);
                }
            } else if (op == IROpcode::Load || op == IROpcode::GetFieldPtr ||
                       op == IROpcode::GetElementPtr || op == IROpcode::AddressOf ||
                       op == IROpcode::SetJmp || op == IROpcode::RcAlloc ||
                       op == IROpcode::ArcAlloc ||
                       (op >= IROpcode::Add && op <= IROpcode::Cast)) {
                bool hasReg = inst->getType()->isFloatingPoint()
                    ? (m_lsra && m_lsra->hasFloatRegister(inst.get()))
                    : (m_lsra && m_lsra->hasRegister(inst.get()));
                if (!hasReg) getSlotOffset(*inst);
            }
        }
        if (bbPhiCount > maxPhiCopies) {
            maxPhiCopies = bbPhiCount;
        }
    }

    m_tcoScratchOffset = m_currentOffset;
    size_t scratchSlots = 0;
    if (hasTco) {
        scratchSlots = std::max<size_t>(std::max<size_t>(6, params.size()), maxPhiCopies);
    } else if (maxPhiCopies > 1) {
        scratchSlots = maxPhiCopies;
    }
    m_currentOffset += static_cast<int32_t>(scratchSlots * 8);

    int32_t outgoingSpace = hasCalls ? maxStackOutgoingArgsBytes : 0;
    (void)hasExternalCalls;

    m_out << fn.getName() << ":\n";
    if (m_debugInfo && fn.getLocation().isValid()) {
        m_out << "  .loc " << fn.getLocation().fileId << " "
              << fn.getLocation().line << " "
              << fn.getLocation().column << "\n";
        m_lastEmittedLoc = fn.getLocation();
        m_emittedAnyLoc = true;
    }
    if (m_debugInfo) {
        m_out << "  .cfi_startproc\n";
    }

    const IRBasicBlock* shrinkSkippedEarlyBb = nullptr;
    const IRBasicBlock* shrinkSlowTargetBb = nullptr;
    bool didShrinkWrap = false;
    if (!m_useFramePointer && !m_currentFnReturnsSret && !hasTco && !m_debugInfo &&
        m_usedCalleeSavedXmm.empty() &&
        (hasCalls || !m_usedCalleeSaved.empty()) && params.size() <= 4) {
        didShrinkWrap = tryEmitShrinkWrappedEntry(fn, shrinkSkippedEarlyBb, shrinkSlowTargetBb);
    }

    auto emitCalleeSavedXmmPrologueSaves = [&]() {
        for (const auto& xreg : m_usedCalleeSavedXmm) {
            auto it = m_calleeSavedXmmSlots.find(xreg);
            if (it != m_calleeSavedXmmSlots.end()) {
                m_out << "  movups " << memRef(it->second) << ", " << xreg << "\n";
            }
        }
    };

    if (m_useFramePointer) {
        m_frameSize = m_currentOffset + outgoingSpace;
        if (m_frameSize % 16 != 0) {
            m_frameSize += 16 - (m_frameSize % 16);
        }
        m_out << "  push rbp\n";
        if (m_debugInfo) {
            m_out << "  .cfi_def_cfa_offset 16\n";
            m_out << "  .cfi_offset rbp, -16\n";
        }
        m_out << "  mov rbp, rsp\n";
        if (m_debugInfo) {
            m_out << "  .cfi_def_cfa_register rbp\n";
        }
        auto emitStackAlloc = [&](int32_t bytes) {
            if (m_target.isWindows() && bytes >= 4096) {
                std::string lblLoop = "." + fn.getName() + "_chkstk";
                std::string lblDone = "." + fn.getName() + "_chkstk_done";
                m_out << "  mov r10, " << bytes << "\n";
                m_out << lblLoop << ":\n";
                m_out << "  cmp r10, 4096\n";
                m_out << "  jle " << lblDone << "\n";
                m_out << "  sub rsp, 4096\n";
                m_out << "  or dword ptr [rsp], 0\n";
                m_out << "  sub r10, 4096\n";
                m_out << "  jmp " << lblLoop << "\n";
                m_out << lblDone << ":\n";
                m_out << "  sub rsp, r10\n";
                m_out << "  or dword ptr [rsp], 0\n";
            } else {
                m_out << "  sub rsp, " << bytes << "\n";
            }
        };
        emitStackAlloc(m_frameSize);

        for (const auto& [reg, offset] : m_calleeSavedSlots) {
            m_out << "  mov [rbp - " << offset << "], " << reg << "\n";
            if (m_debugInfo) {
                m_out << "  .cfi_offset " << reg << ", -" << (16 + offset) << "\n";
            }
        }
        emitCalleeSavedXmmPrologueSaves();
    } else {
        m_calleePushCount = m_usedCalleeSaved.size();
        for (const auto& reg : m_usedCalleeSaved) {
            m_out << "  push " << reg << "\n";
            if (m_debugInfo) {
                m_out << "  .cfi_adjust_cfa_offset 8\n";
            }
        }
        m_rspAllocSize = m_currentOffset + outgoingSpace;
        if (hasCalls || m_rspAllocSize > 0) {
            size_t totalDepth = 8 + m_calleePushCount * 8 + static_cast<size_t>(m_rspAllocSize);
            if (totalDepth % 16 != 0) {
                m_rspAllocSize += static_cast<int32_t>(16 - (totalDepth % 16));
            }
        }
        if (m_rspAllocSize > 0) {
            if (m_target.isWindows() && m_rspAllocSize >= 4096) {
                std::string lblLoop = "." + fn.getName() + "_chkstk";
                std::string lblDone = "." + fn.getName() + "_chkstk_done";
                m_out << "  mov r10, " << m_rspAllocSize << "\n";
                m_out << lblLoop << ":\n";
                m_out << "  cmp r10, 4096\n";
                m_out << "  jle " << lblDone << "\n";
                m_out << "  sub rsp, 4096\n";
                m_out << "  or dword ptr [rsp], 0\n";
                m_out << "  sub r10, 4096\n";
                m_out << "  jmp " << lblLoop << "\n";
                m_out << lblDone << ":\n";
                m_out << "  sub rsp, r10\n";
                m_out << "  or dword ptr [rsp], 0\n";
            } else {
                m_out << "  sub rsp, " << m_rspAllocSize << "\n";
            }
            if (m_debugInfo) {
                m_out << "  .cfi_adjust_cfa_offset " << m_rspAllocSize << "\n";
            }
        }
        emitCalleeSavedXmmPrologueSaves();
    }

    // Copy incoming parameters into slots or directly into LSRA registers (conflict-free order)
    if (m_currentFnReturnsSret) {
        storeRegToSlot(getParamReg(0), m_currentFnSretSlot);
    }
    struct RegMove {
        std::string dst;
        std::string src;
    };
    std::vector<RegMove> pendingParamMoves;
    auto resolveParamMoves = [&]() {
        while (!pendingParamMoves.empty()) {
            auto it = std::find_if(pendingParamMoves.begin(), pendingParamMoves.end(), [&](const RegMove& m) {
                for (const auto& other : pendingParamMoves) {
                    if (&other != &m && other.src == m.dst) return false;
                }
                return true;
            });
            if (it != pendingParamMoves.end()) {
                if (it->dst != it->src) {
                    m_out << "  mov " << it->dst << ", " << it->src << "\n";
                }
                pendingParamMoves.erase(it);
            } else {
                // Break permutation cycle (e.g. r8 <-> r9) via rax
                std::string cycleSrc = pendingParamMoves[0].src;
                std::string cycleDst = pendingParamMoves[0].dst;
                m_out << "  mov rax, " << cycleDst << "\n";
                m_out << "  mov " << cycleDst << ", " << cycleSrc << "\n";
                for (auto& rem : pendingParamMoves) {
                    if (rem.src == cycleDst) rem.src = "rax";
                }
                pendingParamMoves.erase(pendingParamMoves.begin());
            }
        }
    };

    struct XmmMove {
        std::string dst;
        std::string src;
        bool isF32;
    };
    std::vector<XmmMove> pendingXmmParamMoves;
    auto resolveXmmParamMoves = [&]() {
        while (!pendingXmmParamMoves.empty()) {
            auto it = std::find_if(pendingXmmParamMoves.begin(), pendingXmmParamMoves.end(), [&](const XmmMove& m) {
                for (const auto& other : pendingXmmParamMoves) {
                    if (&other != &m && other.src == m.dst) return false;
                }
                return true;
            });
            if (it != pendingXmmParamMoves.end()) {
                if (it->dst != it->src) {
                    m_out << (it->isF32 ? "  movss " : "  movsd ") << it->dst << ", " << it->src << "\n";
                }
                pendingXmmParamMoves.erase(it);
            } else {
                std::string cycleSrc = pendingXmmParamMoves[0].src;
                std::string cycleDst = pendingXmmParamMoves[0].dst;
                bool isF32 = pendingXmmParamMoves[0].isF32;
                m_out << (isF32 ? "  movd eax, " : "  movq rax, ") << cycleDst << "\n";
                m_out << (isF32 ? "  movss " : "  movsd ") << cycleDst << ", " << cycleSrc << "\n";
                pendingXmmParamMoves.erase(pendingXmmParamMoves.begin());
                for (auto& rem : pendingXmmParamMoves) {
                    if (rem.src == cycleDst) {
                        m_out << (rem.isF32 ? "  movd " : "  movq ") << rem.dst << ", " << (rem.isF32 ? "eax" : "rax") << "\n";
                        rem.src = rem.dst;
                    }
                }
            }
        }
    };

    if (isSysV()) {
        struct PendingStackParam {
            const IRValue* val;
            int32_t stackOffset;
            bool isFloat;
        };
        std::vector<PendingStackParam> pendingStackParams;
        size_t intRegIdx = m_currentFnReturnsSret ? 1 : 0;
        size_t floatRegIdx = 0;
        size_t stackParamIdx = 0;
        for (size_t i = 0; i < params.size(); ++i) {
            bool isFloat = params[i]->getType()->isFloatingPoint();
            if (isFloat && floatRegIdx < 8) {
                std::string srcXmm = "xmm" + std::to_string(floatRegIdx++);
                if (m_lsra && m_lsra->hasFloatRegister(params[i].get())) {
                    pendingXmmParamMoves.push_back({m_lsra->getFloatRegister(params[i].get()), srcXmm, params[i]->getType()->isF32()});
                } else {
                    int32_t offset = getSlotOffset(*params[i]);
                    std::string destMem = memRef(offset);
                    if (params[i]->getType()->isF32()) {
                        m_out << "  movss dword ptr " << destMem << ", " << srcXmm << "\n";
                    } else {
                        m_out << "  movsd qword ptr " << destMem << ", " << srcXmm << "\n";
                    }
                }
            } else if (!isFloat && intRegIdx < 6) {
                const char* srcReg = getParamReg(intRegIdx++);
                if (m_lsra && m_lsra->hasRegister(params[i].get())) {
                    pendingParamMoves.push_back({m_lsra->getRegister(params[i].get()), srcReg});
                } else {
                    storeRegToSlot(srcReg, getSlotOffset(*params[i]));
                }
            } else {
                int32_t stackOffset = 16 + static_cast<int32_t>(stackParamIdx++ * 8);
                pendingStackParams.push_back({params[i].get(), stackOffset, isFloat});
            }
        }
        resolveParamMoves();
        resolveXmmParamMoves();
        // Load stack arguments only after incoming register params are moved
        // to their allocated destinations so stack-param register assignments don't clobber them.
        for (const auto& sp : pendingStackParams) {
            if (m_lsra && !sp.isFloat && m_lsra->hasRegister(sp.val)) {
                m_out << "  mov " << m_lsra->getRegister(sp.val) << ", " << argStackRef(sp.stackOffset) << "\n";
            } else if (m_lsra && sp.isFloat && m_lsra->hasFloatRegister(sp.val)) {
                const auto& dstXmm = m_lsra->getFloatRegister(sp.val);
                if (sp.val->getType()->isF32()) {
                    m_out << "  movss " << dstXmm << ", dword ptr " << argStackRef(sp.stackOffset) << "\n";
                } else {
                    m_out << "  movsd " << dstXmm << ", qword ptr " << argStackRef(sp.stackOffset) << "\n";
                }
            } else {
                m_out << "  mov rax, " << argStackRef(sp.stackOffset) << "\n";
                storeRegToSlot("rax", getSlotOffset(*sp.val));
            }
        }
    } else {
        size_t fnMaxRegs = isInternalFastCC(fn) ? 6 : getMaxRegisterParams();
        size_t regOffset = m_currentFnReturnsSret ? 1 : 0;
        for (size_t i = 0; i < params.size() && (i + regOffset) < fnMaxRegs; ++i) {
            bool isFloat = params[i]->getType()->isFloatingPoint();
            if (isFloat && (i + regOffset) < 4) {
                std::string srcXmm = "xmm" + std::to_string(i + regOffset);
                if (m_lsra && m_lsra->hasFloatRegister(params[i].get())) {
                    pendingXmmParamMoves.push_back({m_lsra->getFloatRegister(params[i].get()), srcXmm, params[i]->getType()->isF32()});
                } else {
                    int32_t offset = getSlotOffset(*params[i]);
                    std::string destMem = memRef(offset);
                    if (params[i]->getType()->isF32()) {
                        m_out << "  movss dword ptr " << destMem << ", " << srcXmm << "\n";
                    } else {
                        m_out << "  movsd qword ptr " << destMem << ", " << srcXmm << "\n";
                    }
                }
            } else {
                const char* srcReg = getFastCCParamReg(i + regOffset, isInternalFastCC(fn));
                if (m_lsra && m_lsra->hasRegister(params[i].get())) {
                    pendingParamMoves.push_back({m_lsra->getRegister(params[i].get()), srcReg});
                } else if (m_lsra && isFloat && m_lsra->hasFloatRegister(params[i].get())) {
                    const auto& dstXmm = m_lsra->getFloatRegister(params[i].get());
                    m_out << (params[i]->getType()->isF32() ? "  movd " : "  movq ")
                          << dstXmm << ", " << (params[i]->getType()->isF32() ? getReg32(srcReg) : std::string(srcReg)) << "\n";
                } else {
                    storeRegToSlot(srcReg, getSlotOffset(*params[i]));
                }
            }
        }
        resolveParamMoves();
        resolveXmmParamMoves();
        int32_t winStackBase = isInternalFastCC(fn) ? 16 : 48;
        for (size_t i = (fnMaxRegs > regOffset ? fnMaxRegs - regOffset : 0); i < params.size(); ++i) {
            int32_t stackOffset = winStackBase + static_cast<int32_t>((i + regOffset - fnMaxRegs) * 8);
            if (m_lsra && !params[i]->getType()->isFloatingPoint() && m_lsra->hasRegister(params[i].get())) {
                m_out << "  mov " << m_lsra->getRegister(params[i].get()) << ", " << argStackRef(stackOffset) << "\n";
            } else if (m_lsra && params[i]->getType()->isFloatingPoint() && m_lsra->hasFloatRegister(params[i].get())) {
                const auto& dstXmm = m_lsra->getFloatRegister(params[i].get());
                if (params[i]->getType()->isF32()) {
                    m_out << "  movss " << dstXmm << ", dword ptr " << argStackRef(stackOffset) << "\n";
                } else {
                    m_out << "  movsd " << dstXmm << ", qword ptr " << argStackRef(stackOffset) << "\n";
                }
            } else {
                m_out << "  mov rax, " << argStackRef(stackOffset) << "\n";
                storeRegToSlot("rax", getSlotOffset(*params[i]));
            }
        }
    }

    // Entry loop label for self-recursion TCO
    m_out << "." << fn.getName() << "_entry_loop:\n";

    const auto& blocks = fn.getBlocks();
    if (didShrinkWrap && shrinkSlowTargetBb) {
        size_t firstEmittedIdx = blocks.size();
        for (size_t k = 1; k < blocks.size(); ++k) {
            if (blocks[k].get() != shrinkSkippedEarlyBb) {
                firstEmittedIdx = k;
                break;
            }
        }
        if (firstEmittedIdx >= blocks.size() || blocks[firstEmittedIdx].get() != shrinkSlowTargetBb) {
            m_out << "  jmp " << getLabel(*shrinkSlowTargetBb, fn) << "\n";
        }
    }
    for (size_t bIdx = 0; bIdx < blocks.size(); ++bIdx) {
        if (didShrinkWrap && (bIdx == 0 || blocks[bIdx].get() == shrinkSkippedEarlyBb)) {
            continue;
        }
        const IRBasicBlock* nextBlock = nullptr;
        for (size_t nb = bIdx + 1; nb < blocks.size(); ++nb) {
            if (didShrinkWrap && blocks[nb].get() == shrinkSkippedEarlyBb) continue;
            nextBlock = blocks[nb].get();
            break;
        }
        generateBasicBlock(*blocks[bIdx], fn, nextBlock);
    }

    if (m_debugInfo) {
        std::string endLabel = ".Ldebug_end_" + std::to_string(m_debugFunctions.size());
        m_out << endLabel << ":\n";
        m_out << "  .cfi_endproc\n";

        DebugFunctionInfo dfInfo;
        dfInfo.name = fn.getName();
        dfInfo.endLabel = endLabel;
        dfInfo.declFile = fn.getLocation().isValid() ? fn.getLocation().fileId : 1;
        dfInfo.declLine = fn.getLocation().isValid() ? fn.getLocation().line : 0;
        dfInfo.returnType = fn.getReturnType();

        auto mapRegToDwarf = [](const std::string& reg) -> int {
            if (reg == "rax") return 0;
            if (reg == "rdx") return 1;
            if (reg == "rcx") return 2;
            if (reg == "rbx") return 3;
            if (reg == "rsi") return 4;
            if (reg == "rdi") return 5;
            if (reg == "rbp") return 6;
            if (reg == "rsp") return 7;
            if (reg == "r8")  return 8;
            if (reg == "r9")  return 9;
            if (reg == "r10") return 10;
            if (reg == "r11") return 11;
            if (reg == "r12") return 12;
            if (reg == "r13") return 13;
            if (reg == "r14") return 14;
            if (reg == "r15") return 15;
            return -1;
        };

        std::unordered_map<std::string, std::pair<const AllocaInst*, int32_t>> namedAllocas;
        std::vector<std::pair<std::string, const AllocaInst*>> orderedAllocas;
        for (const auto& bb : fn.getBlocks()) {
            for (const auto& inst : bb->getInstructions()) {
                if (inst->getOpcode() == IROpcode::Alloca) {
                    const auto* allocaInst = static_cast<const AllocaInst*>(inst.get());
                    const std::string& raw = inst->getName();
                    if (raw.rfind("%var_", 0) == 0 && raw.size() > 5) {
                        std::string vname = raw.substr(5);
                        if (vname.rfind("__", 0) == 0) continue;
                        auto slotIt = m_slots.find(inst.get());
                        if (slotIt != m_slots.end() && namedAllocas.find(vname) == namedAllocas.end()) {
                            namedAllocas[vname] = {allocaInst, slotIt->second};
                            orderedAllocas.push_back({vname, allocaInst});
                        }
                    }
                }
            }
        }

        std::unordered_set<std::string> emittedNames;
        for (const auto& param : params) {
            std::string pName = param->getName();
            if (pName.rfind("%arg_", 0) == 0 && pName.size() > 5) {
                pName = pName.substr(5);
            }
            if (emittedNames.count(pName)) continue;

            DebugVarInfo dvi;
            dvi.name = pName;
            dvi.type = param->getType();
            dvi.isParam = true;
            dvi.declFile = dfInfo.declFile;
            dvi.declLine = dfInfo.declLine;

            auto allocIt = namedAllocas.find(pName);
            if (allocIt != namedAllocas.end()) {
                dvi.inReg = false;
                dvi.frameOffset = allocIt->second.second;
                dfInfo.vars.push_back(std::move(dvi));
                emittedNames.insert(pName);
            } else {
                auto slotIt = m_slots.find(param.get());
                if (slotIt != m_slots.end()) {
                    dvi.inReg = false;
                    dvi.frameOffset = slotIt->second;
                    dfInfo.vars.push_back(std::move(dvi));
                    emittedNames.insert(pName);
                } else if (m_lsra && m_lsra->hasRegister(param.get())) {
                    int dr = mapRegToDwarf(m_lsra->getRegister(param.get()));
                    if (dr >= 0) {
                        dvi.inReg = true;
                        dvi.dwarfReg = dr;
                        dfInfo.vars.push_back(std::move(dvi));
                        emittedNames.insert(pName);
                    }
                }
            }
        }

        for (const auto& [vname, allocaInst] : orderedAllocas) {
            if (emittedNames.count(vname)) continue;
            auto allocTy = allocaInst->getAllocatedType();
            if (!allocTy || allocTy->isVoid()) continue;
            auto slotIt = namedAllocas.find(vname);
            if (slotIt == namedAllocas.end()) continue;

            DebugVarInfo dvi;
            dvi.name = vname;
            dvi.type = allocTy;
            dvi.isParam = false;
            dvi.inReg = false;
            dvi.frameOffset = slotIt->second.second;
            dvi.declFile = allocaInst->getLocation().isValid() ? allocaInst->getLocation().fileId : dfInfo.declFile;
            dvi.declLine = allocaInst->getLocation().isValid() ? allocaInst->getLocation().line : dfInfo.declLine;
            dfInfo.vars.push_back(std::move(dvi));
            emittedNames.insert(vname);
        }

        m_debugFunctions.push_back(std::move(dfInfo));
    }
}

static std::vector<std::string> applyPeephole(const std::vector<std::string>& lines) {
    std::vector<std::string> out;
    for (const auto& rawLine : lines) {
        std::string line = rawLine;
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.pop_back();
        }

        // Drop redundant 64-bit self-moves: e.g. "  mov rax, rax"
        if (line == "  mov rax, rax" || line == "  mov rcx, rcx" || line == "  mov rdx, rdx" ||
            line == "  mov rbx, rbx" || line == "  mov r12, r12" || line == "  mov r13, r13" ||
            line == "  mov r14, r14" || line == "  mov r15, r15" ||
            line == "  mov rsi, rsi" || line == "  mov rdi, rdi" || line == "  mov r8, r8" ||
            line == "  mov r9, r9" || line == "  mov r10, r10" || line == "  mov r11, r11") {
            continue;
        }

        if (!out.empty()) {
            const std::string& prev = out.back();
            // Pattern: prev is "  mov [rbp - X], reg" or "  mov [rsp + X], reg"
            //          line is "  mov reg, [rbp - X]" or "  mov reg, [rsp + X]"
            if ((prev.rfind("  mov [rbp - ", 0) == 0 || prev.rfind("  mov [rsp + ", 0) == 0) &&
                line.rfind("  mov ", 0) == 0) {
                size_t commaPrev = prev.find("], ");
                size_t commaLine = line.find(", [");
                if (commaPrev != std::string::npos && commaLine != std::string::npos) {
                    std::string slotPrev = prev.substr(6, commaPrev - 6 + 1);
                    std::string regPrev = prev.substr(commaPrev + 3);
                    std::string regLine = line.substr(6, commaLine - 6);
                    std::string slotLine = line.substr(commaLine + 2);

                    if (slotPrev == slotLine && regPrev == regLine &&
                        (regPrev == "rax" || regPrev == "rcx" || regPrev == "rdx" ||
                         regPrev == "r8" || regPrev == "r9" || regPrev == "r10" || regPrev == "r11")) {
                        continue;
                    }
                }
            }
        }
        out.push_back(line);
    }
    return out;
}

static bool isImm32Value(const IRValue* val, int64_t& outImm) {
    if (!val || !val->isConstant()) return false;
    if (const auto* ci = dynamic_cast<const ConstantInt*>(val)) {
        int64_t v = ci->getValue();
        if (v >= -2147483648LL && v <= 2147483647LL) {
            outImm = v;
            return true;
        }
    } else if (val->getType()->isBoolean()) {
        outImm = (val->getName() == "true") ? 1 : 0;
        return true;
    }
    return false;
}

void X86_64CodeGen::generateBasicBlock(const IRBasicBlock& bb, const IRFunction& fn, const IRBasicBlock* nextBlock) {
    *m_pOut << getLabel(bb, fn) << ":\n";

    std::ostringstream bbStream;
    std::ostream* savedOut = m_pOut;
    m_pOut = &bbStream;

    auto edgeHasNoPhiMoves = [&](const IRBasicBlock* target) -> bool {
        if (!target) return true;
        for (const auto& tInst : target->getInstructions()) {
            if (tInst->getOpcode() != IROpcode::Phi) break;
            const auto& phi = static_cast<const PhiInst&>(*tInst);
            auto val = phi.getIncomingValue(&bb);
            if (!val || val.get() == &phi) continue;
            if (m_lsra && m_lsra->hasRegister(&phi) && m_lsra->hasRegister(val.get()) &&
                m_lsra->getRegister(&phi) == m_lsra->getRegister(val.get())) {
                continue;
            }
            return false;
        }
        return true;
    };

    m_foldedPtrs.clear();
    const auto& insts = bb.getInstructions();
    for (size_t k = 0; k + 1 < insts.size(); ++k) {
        const auto* ptrCand = insts[k].get();
        const auto* nextOp = insts[k + 1].get();
        if (!ptrCand || !nextOp || !fn.hasSingleUse(ptrCand)) continue;

        bool canFoldPtr = false;
        if (ptrCand->getOpcode() == IROpcode::GetElementPtr) {
            const auto& gep = static_cast<const GetElementPtrInst&>(*ptrCand);
            bool isAlloca = gep.getBasePtr()->isInstruction() &&
                static_cast<const IRInstruction*>(gep.getBasePtr().get())->getOpcode() == IROpcode::Alloca &&
                isAggregateType(static_cast<const AllocaInst*>(gep.getBasePtr().get())->getAllocatedType());
            size_t es = gep.getElementSize();
            if (!isAlloca && (es == 1 || es == 2 || es == 4 || es == 8) &&
                gep.getBasePtr().get() != gep.getIndex().get()) {
                canFoldPtr = true;
            }
        } else if (ptrCand->getOpcode() == IROpcode::GetFieldPtr) {
            const auto& gfp = static_cast<const GetFieldPtrInst&>(*ptrCand);
            bool isAlloca = gfp.getBasePtr()->isInstruction() &&
                static_cast<const IRInstruction*>(gfp.getBasePtr().get())->getOpcode() == IROpcode::Alloca &&
                isAggregateType(static_cast<const AllocaInst*>(gfp.getBasePtr().get())->getAllocatedType());
            bool isCall = gfp.getBasePtr()->isInstruction() &&
                static_cast<const IRInstruction*>(gfp.getBasePtr().get())->getOpcode() == IROpcode::Call &&
                isAggregateType(gfp.getBasePtr()->getType()) &&
                getAggregateByteSize(gfp.getBasePtr()->getType()) > 0 &&
                static_cast<const CallInst*>(gfp.getBasePtr().get())->getCallee().rfind("sph_", 0) != 0;
            if (!isAlloca && !isCall && gfp.getByteOffset() <= 2147483647ULL) {
                canFoldPtr = true;
            }
        }
        if (!canFoldPtr) continue;

        if (nextOp->getOpcode() == IROpcode::Load) {
            const auto& ld = static_cast<const LoadInst&>(*nextOp);
            if (ld.getPointer().get() == ptrCand && !isAggregateType(ld.getType())) {
                m_foldedPtrs.insert(ptrCand);
            }
        } else if (nextOp->getOpcode() == IROpcode::Store) {
            const auto& st = static_cast<const StoreInst&>(*nextOp);
            if (st.getPointer().get() == ptrCand && !isAggregateType(st.getValue()->getType())) {
                m_foldedPtrs.insert(ptrCand);
            }
        }
    }

    for (size_t i = 0; i < insts.size(); ++i) {
        // Compare-Branch Fusion (safe when target edges require no materialized Phi copies and cmp has no other uses)
        if (i + 1 < insts.size() && insts[i+1]->getOpcode() == IROpcode::CondBr) {
            const auto& condBr = static_cast<const CondBranchInst&>(*insts[i+1]);
            if (condBr.getCondition().get() == insts[i].get() &&
                fn.hasSingleUse(insts[i].get()) &&
                edgeHasNoPhiMoves(condBr.getTrueTarget()) &&
                edgeHasNoPhiMoves(condBr.getFalseTarget())) {
                auto op = insts[i]->getOpcode();
                if (op == IROpcode::Equal || op == IROpcode::NotEqual ||
                    op == IROpcode::Less || op == IROpcode::LessEqual ||
                    op == IROpcode::Greater || op == IROpcode::GreaterEqual) {

                    const auto& binInst = static_cast<const BinaryInst&>(*insts[i]);

                    if (binInst.getLhs()->getType()->isFloatingPoint()) {
                        loadFloatToXmm(*binInst.getLhs(), "xmm0");
                        loadFloatToXmm(*binInst.getRhs(), "xmm1");
                        if (binInst.getLhs()->getType()->isF32()) {
                            if (op == IROpcode::Less || op == IROpcode::LessEqual) {
                                *m_pOut << "  ucomiss xmm1, xmm0\n";
                            } else {
                                *m_pOut << "  ucomiss xmm0, xmm1\n";
                            }
                        } else {
                            if (op == IROpcode::Less || op == IROpcode::LessEqual) {
                                *m_pOut << "  ucomisd xmm1, xmm0\n";
                            } else {
                                *m_pOut << "  ucomisd xmm0, xmm1\n";
                            }
                        }
                        if (op == IROpcode::Equal) {
                            *m_pOut << "  jp " << getLabel(*condBr.getFalseTarget(), fn) << "\n";
                            *m_pOut << "  jne " << getLabel(*condBr.getFalseTarget(), fn) << "\n";
                            if (condBr.getTrueTarget() != nextBlock) {
                                *m_pOut << "  jmp " << getLabel(*condBr.getTrueTarget(), fn) << "\n";
                            }
                        } else if (op == IROpcode::NotEqual) {
                            *m_pOut << "  jp " << getLabel(*condBr.getTrueTarget(), fn) << "\n";
                            *m_pOut << "  jne " << getLabel(*condBr.getTrueTarget(), fn) << "\n";
                            if (condBr.getFalseTarget() != nextBlock) {
                                *m_pOut << "  jmp " << getLabel(*condBr.getFalseTarget(), fn) << "\n";
                            }
                        } else if (op == IROpcode::Less || op == IROpcode::Greater) {
                            *m_pOut << "  ja " << getLabel(*condBr.getTrueTarget(), fn) << "\n";
                            if (condBr.getFalseTarget() != nextBlock) {
                                *m_pOut << "  jmp " << getLabel(*condBr.getFalseTarget(), fn) << "\n";
                            }
                        } else if (op == IROpcode::LessEqual || op == IROpcode::GreaterEqual) {
                            *m_pOut << "  jae " << getLabel(*condBr.getTrueTarget(), fn) << "\n";
                            if (condBr.getFalseTarget() != nextBlock) {
                                *m_pOut << "  jmp " << getLabel(*condBr.getFalseTarget(), fn) << "\n";
                            }
                        }
                    } else {
                        const IRValue* lhs = binInst.getLhs().get();
                        const IRValue* rhs = binInst.getRhs().get();
                        std::string lhsOp = "rax";
                        if (m_lsra && m_lsra->hasRegister(lhs)) {
                            lhsOp = m_lsra->getRegister(lhs);
                        } else {
                            loadValueToReg(*lhs, "rax");
                        }

                        const auto& lhsTy = lhs->getType();
                        bool isUnsignedCmp = lhsTy && (lhsTy->isUnsignedInteger() || lhsTy->isPointer() || lhsTy->isBoolean());
                        bool cmp32 = lhsTy && (lhsTy->isI32() || lhsTy->isU32() || lhsTy->isEnum() ||
                                      lhsTy->isU8() || lhsTy->isU16() || lhsTy->isBoolean());
                        if (cmp32) {
                            if (lhsTy->isU8() || lhsTy->isBoolean() || lhsTy->isU16()) {
                                if (lhsOp != "rax") {
                                    *m_pOut << "  mov eax, " << getReg32(lhsOp) << "\n";
                                }
                                *m_pOut << "  and eax, " << (lhsTy->isU16() ? 65535 : 255) << "\n";
                                lhsOp = "rax";
                            }
                            std::string lhs32 = getReg32(lhsOp);
                            int64_t rhsImm = 0;
                            if (isImm32Value(rhs, rhsImm)) {
                                *m_pOut << "  cmp " << lhs32 << ", " << rhsImm << "\n";
                            } else if (m_lsra && m_lsra->hasRegister(rhs)) {
                                *m_pOut << "  cmp " << lhs32 << ", " << getReg32(m_lsra->getRegister(rhs)) << "\n";
                            } else {
                                loadValueToReg(*rhs, "rcx");
                                *m_pOut << "  cmp " << lhs32 << ", ecx\n";
                            }
                        } else {
                            int64_t rhsImm = 0;
                            if (isImm32Value(rhs, rhsImm)) {
                                *m_pOut << "  cmp " << lhsOp << ", " << rhsImm << "\n";
                            } else if (m_lsra && m_lsra->hasRegister(rhs)) {
                                *m_pOut << "  cmp " << lhsOp << ", " << m_lsra->getRegister(rhs) << "\n";
                            } else {
                                loadValueToReg(*rhs, "rcx");
                                *m_pOut << "  cmp " << lhsOp << ", rcx\n";
                            }
                        }

                        auto invertCc = [isUnsignedCmp](IROpcode c) {
                            if (isUnsignedCmp) {
                                switch (c) {
                                    case IROpcode::Equal:        return "jne";
                                    case IROpcode::NotEqual:     return "je";
                                    case IROpcode::Less:         return "jae";
                                    case IROpcode::LessEqual:    return "ja";
                                    case IROpcode::Greater:      return "jbe";
                                    case IROpcode::GreaterEqual: return "jb";
                                    default:                     return "je";
                                }
                            }
                            switch (c) {
                                case IROpcode::Equal:        return "jne";
                                case IROpcode::NotEqual:     return "je";
                                case IROpcode::Less:         return "jge";
                                case IROpcode::LessEqual:    return "jg";
                                case IROpcode::Greater:      return "jle";
                                case IROpcode::GreaterEqual: return "jl";
                                default:                     return "je";
                            }
                        };
                        auto directCc = [isUnsignedCmp](IROpcode c) {
                            if (isUnsignedCmp) {
                                switch (c) {
                                    case IROpcode::Equal:        return "je";
                                    case IROpcode::NotEqual:     return "jne";
                                    case IROpcode::Less:         return "jb";
                                    case IROpcode::LessEqual:    return "jbe";
                                    case IROpcode::Greater:      return "ja";
                                    case IROpcode::GreaterEqual: return "jae";
                                    default:                     return "jne";
                                }
                            }
                            switch (c) {
                                case IROpcode::Equal:        return "je";
                                case IROpcode::NotEqual:     return "jne";
                                case IROpcode::Less:         return "jl";
                                case IROpcode::LessEqual:    return "jle";
                                case IROpcode::Greater:      return "jg";
                                case IROpcode::GreaterEqual: return "jge";
                                default:                     return "jne";
                            }
                        };

                        if (condBr.getTrueTarget() == nextBlock && condBr.getFalseTarget() != nextBlock) {
                            *m_pOut << "  " << invertCc(op) << " " << getLabel(*condBr.getFalseTarget(), fn) << "\n";
                        } else {
                            *m_pOut << "  " << directCc(op) << " " << getLabel(*condBr.getTrueTarget(), fn) << "\n";
                            if (condBr.getFalseTarget() != nextBlock) {
                                *m_pOut << "  jmp " << getLabel(*condBr.getFalseTarget(), fn) << "\n";
                            }
                        }
                    }
                    ++i;
                    continue;
                }
            }
        }
        generateInstruction(*insts[i], fn, nextBlock);
    }

    m_pOut = savedOut;

    // Apply peephole pass
    std::istringstream iss(bbStream.str());
    std::string line;
    std::vector<std::string> lines;
    while (std::getline(iss, line)) {
        lines.push_back(line);
    }

    auto optLines = applyPeephole(lines);
    optLines = applyPeephole(optLines);

    for (const auto& l : optLines) {
        *m_pOut << l << "\n";
    }
}

void X86_64CodeGen::emitParallelPhiCopies(const IRBasicBlock& target, const IRBasicBlock& fromBlock) {
    auto valueLocKey = [&](const IRValue* v) -> std::string {
        if (!v) return "";
        if (m_lsra && m_lsra->hasRegister(v)) {
            return "reg:" + m_lsra->getRegister(v);
        }
        if (m_lsra && m_lsra->hasFloatRegister(v)) {
            return "xmm:" + m_lsra->getFloatRegister(v);
        }
        if (v->isConstant()) return "";
        return "val:" + std::to_string(reinterpret_cast<uintptr_t>(v));
    };

    struct CopyItem {
        const PhiInst* dst;
        const IRValue* src;
        std::string dstLoc;
        std::string srcLoc;
    };
    std::vector<CopyItem> pending;

    for (const auto& inst : target.getInstructions()) {
        if (inst->getOpcode() == IROpcode::Phi) {
            const auto& phi = static_cast<const PhiInst&>(*inst);
            auto val = phi.getIncomingValue(&fromBlock);
            if (val && val.get() != &phi) {
                std::string dLoc = valueLocKey(&phi);
                std::string sLoc = valueLocKey(val.get());
                // Skip no-op copies when coalesced to the exact same physical location
                if (!dLoc.empty() && dLoc == sLoc) continue;
                pending.push_back({&phi, val.get(), std::move(dLoc), std::move(sLoc)});
            }
        } else {
            break;
        }
    }

    if (pending.empty()) return;

    auto emitDirectCopy = [&](const IRValue* src, const PhiInst* dst) {
        if (dst->getType()->isFloatingPoint()) {
            if (m_lsra && m_lsra->hasFloatRegister(dst)) {
                loadFloatToXmm(*src, m_lsra->getFloatRegister(dst));
            } else {
                loadFloatToXmm(*src, "xmm0");
                storeXmmToFloat("xmm0", *dst);
            }
            return;
        }
        if (m_lsra && m_lsra->hasRegister(dst)) {
            loadValueToReg(*src, m_lsra->getRegister(dst));
        } else {
            loadValueToReg(*src, "rax");
            storeRegToValue("rax", *dst);
        }
    };

    if (pending.size() == 1) {
        emitDirectCopy(pending[0].src, pending[0].dst);
        return;
    }

    // Parallel copy resolution with cycle breaking keyed by physical location
    std::unordered_map<std::string, int32_t> scratchMap;
    int32_t scratchCounter = 0;

    while (!pending.empty()) {
        auto it = std::find_if(pending.begin(), pending.end(), [&](const CopyItem& item) {
            for (const auto& other : pending) {
                if (&other != &item && !other.srcLoc.empty() && other.srcLoc == item.dstLoc) {
                    return false;
                }
            }
            return true;
        });

        if (it != pending.end()) {
            const auto* srcVal = it->src;
            auto scIt = !it->srcLoc.empty() ? scratchMap.find(it->srcLoc) : scratchMap.end();
            if (scIt != scratchMap.end()) {
                if (it->dst->getType()->isFloatingPoint()) {
                    std::string tmpXmm = (m_lsra && m_lsra->hasFloatRegister(it->dst))
                        ? m_lsra->getFloatRegister(it->dst) : "xmm0";
                    m_out << (it->dst->getType()->isF32() ? "  movss " : "  movsd ")
                          << tmpXmm << ", " << (it->dst->getType()->isF32() ? "dword ptr " : "qword ptr ")
                          << memRef(scIt->second) << "\n";
                    if (tmpXmm == "xmm0") storeXmmToFloat("xmm0", *it->dst);
                } else if (m_lsra && m_lsra->hasRegister(it->dst)) {
                    m_out << "  mov " << m_lsra->getRegister(it->dst) << ", " << memRef(scIt->second) << "\n";
                } else {
                    m_out << "  mov rax, " << memRef(scIt->second) << "\n";
                    storeRegToValue("rax", *it->dst);
                }
            } else {
                emitDirectCopy(srcVal, it->dst);
            }
            pending.erase(it);
        } else {
            // Cycle detected! Stage cycleDst's pre-overwrite value by physical location
            const auto* cycleDst = pending[0].dst;
            const std::string cycleDstLoc = pending[0].dstLoc;
            scratchCounter++;
            int32_t scratchSlot = m_tcoScratchOffset + scratchCounter * 8;

            if (cycleDst->getType()->isFloatingPoint()) {
                loadFloatToXmm(*cycleDst, "xmm0");
                m_out << (cycleDst->getType()->isF32() ? "  movss dword ptr " : "  movsd qword ptr ")
                      << memRef(scratchSlot) << ", xmm0\n";
            } else {
                loadValueToReg(*cycleDst, "rax");
                storeRegToSlot("rax", scratchSlot);
            }
            if (!cycleDstLoc.empty()) {
                scratchMap[cycleDstLoc] = scratchSlot;
            }

            const auto* cycleSrc = pending[0].src;
            auto scIt = !pending[0].srcLoc.empty() ? scratchMap.find(pending[0].srcLoc) : scratchMap.end();
            if (scIt != scratchMap.end()) {
                if (cycleDst->getType()->isFloatingPoint()) {
                    std::string tmpXmm = (m_lsra && m_lsra->hasFloatRegister(cycleDst))
                        ? m_lsra->getFloatRegister(cycleDst) : "xmm0";
                    m_out << (cycleDst->getType()->isF32() ? "  movss " : "  movsd ")
                          << tmpXmm << ", " << (cycleDst->getType()->isF32() ? "dword ptr " : "qword ptr ")
                          << memRef(scIt->second) << "\n";
                    if (tmpXmm == "xmm0") storeXmmToFloat("xmm0", *cycleDst);
                } else if (m_lsra && m_lsra->hasRegister(cycleDst)) {
                    m_out << "  mov " << m_lsra->getRegister(cycleDst) << ", " << memRef(scIt->second) << "\n";
                } else {
                    m_out << "  mov rax, " << memRef(scIt->second) << "\n";
                    storeRegToValue("rax", *cycleDst);
                }
            } else {
                emitDirectCopy(cycleSrc, cycleDst);
            }
            pending.erase(pending.begin());
        }
    }
}

bool X86_64CodeGen::tryEmitSimdIntrinsic(const CallInst& callInst) {
    const std::string& simdName = callInst.getCallee();
    const auto& args = callInst.getArgs();

    if ((simdName == "sph_simd_i32x4_zero" || simdName == "sph_simd_f32x4_zero" ||
         simdName == "sph_simd_f64x2_zero" || simdName == "sph_simd_i64x2_zero") && args.size() == 1) {
        loadValueToReg(*args[0], "rax");
        m_out << "  pxor xmm0, xmm0\n";
        m_out << "  movdqu [rax], xmm0\n";
        return true;
    }

    if ((simdName == "sph_simd_i32x4_load" || simdName == "sph_simd_f32x4_load" ||
         simdName == "sph_simd_f64x2_load" || simdName == "sph_simd_i64x2_load" ||
         simdName == "sph_simd_i32x4_store" || simdName == "sph_simd_f32x4_store" ||
         simdName == "sph_simd_f64x2_store" || simdName == "sph_simd_i64x2_store") && args.size() == 2) {
        loadValueToReg(*args[0], "rax");
        loadValueToReg(*args[1], "rcx");
        m_out << "  movdqu xmm0, [rcx]\n";
        m_out << "  movdqu [rax], xmm0\n";
        return true;
    }

    if (simdName == "sph_simd_f32x4_splat" && args.size() == 2) {
        loadFloatToXmm(*args[1], "xmm0");
        loadValueToReg(*args[0], "rcx");
        m_out << "  shufps xmm0, xmm0, 0\n";
        m_out << "  movups [rcx], xmm0\n";
        return true;
    }
    if (simdName == "sph_simd_i32x4_splat" && args.size() == 2) {
        loadValueToReg(*args[0], "rax");
        loadValueToReg(*args[1], "rcx");
        m_out << "  movd xmm0, ecx\n";
        m_out << "  pshufd xmm0, xmm0, 0\n";
        m_out << "  movdqu [rax], xmm0\n";
        return true;
    }
    if (simdName == "sph_simd_f64x2_splat" && args.size() == 2) {
        loadFloatToXmm(*args[1], "xmm0");
        loadValueToReg(*args[0], "rcx");
        m_out << "  shufpd xmm0, xmm0, 0\n";
        m_out << "  movupd [rcx], xmm0\n";
        return true;
    }

    if (simdName == "sph_simd_i64x2_splat" && args.size() == 2) {
        loadValueToReg(*args[0], "rax");
        loadValueToReg(*args[1], "rcx");
        m_out << "  movq xmm0, rcx\n";
        m_out << "  punpcklqdq xmm0, xmm0\n";
        m_out << "  movdqu [rax], xmm0\n";
        return true;
    }

    struct BinSseSpec {
        const char* name;
        const char* opcode;
    };
    static const BinSseSpec binSpecs[] = {
        {"sph_simd_i32x4_add", "paddd"}, {"sph_simd_i32x4_sub", "psubd"},
        {"sph_simd_i64x2_add", "paddq"}, {"sph_simd_i64x2_sub", "psubq"},
        {"sph_simd_f32x4_add", "addps"}, {"sph_simd_f32x4_sub", "subps"},
        {"sph_simd_f32x4_mul", "mulps"}, {"sph_simd_f32x4_div", "divps"},
        {"sph_simd_f32x4_min", "minps"}, {"sph_simd_f32x4_max", "maxps"},
        {"sph_simd_f64x2_add", "addpd"}, {"sph_simd_f64x2_sub", "subpd"},
        {"sph_simd_f64x2_mul", "mulpd"}, {"sph_simd_f64x2_div", "divpd"},
        {"sph_simd_f64x2_min", "minpd"}, {"sph_simd_f64x2_max", "maxpd"},
    };
    if (args.size() == 3) {
        for (const auto& spec : binSpecs) {
            if (simdName == spec.name) {
                loadValueToReg(*args[0], "rax");
                loadValueToReg(*args[1], "rcx");
                loadValueToReg(*args[2], "rdx");
                m_out << "  movups xmm0, [rcx]\n";
                m_out << "  movups xmm1, [rdx]\n";
                m_out << "  " << spec.opcode << " xmm0, xmm1\n";
                m_out << "  movups [rax], xmm0\n";
                return true;
            }
        }
    }

    if (args.size() == 2 && (simdName == "sph_simd_f32x4_sqrt" || simdName == "sph_simd_f64x2_sqrt")) {
        loadValueToReg(*args[0], "rax");
        loadValueToReg(*args[1], "rcx");
        m_out << "  movups xmm0, [rcx]\n";
        m_out << (simdName == "sph_simd_f32x4_sqrt" ? "  sqrtps xmm0, xmm0\n" : "  sqrtpd xmm0, xmm0\n");
        m_out << "  movups [rax], xmm0\n";
        return true;
    }

    if (args.size() == 2 && (simdName == "sph_simd_f32x4_abs" || simdName == "sph_simd_f64x2_abs")) {
        loadValueToReg(*args[0], "rax");
        loadValueToReg(*args[1], "rcx");
        m_out << "  movups xmm0, [rcx]\n";
        m_out << "  pcmpeqd xmm1, xmm1\n";
        m_out << (simdName == "sph_simd_f32x4_abs" ? "  psrld xmm1, 1\n  andps xmm0, xmm1\n"
                                                    : "  psrlq xmm1, 1\n  andpd xmm0, xmm1\n");
        m_out << "  movups [rax], xmm0\n";
        return true;
    }

    if (simdName == "sph_simd_i64x2_sum" && args.size() == 1) {
        loadValueToReg(*args[0], "rcx");
        m_out << "  movdqu xmm0, [rcx]\n";
        m_out << "  pshufd xmm1, xmm0, 78\n";
        m_out << "  paddq xmm0, xmm1\n";
        m_out << "  movq rax, xmm0\n";
        storeRegToValue("rax", callInst);
        return true;
    }

    if (simdName == "sph_simd_i32x4_sum" && args.size() == 1) {
        loadValueToReg(*args[0], "rcx");
        m_out << "  movdqu xmm0, [rcx]\n";
        m_out << "  pshufd xmm1, xmm0, 78\n";
        m_out << "  paddd xmm0, xmm1\n";
        m_out << "  pshufd xmm1, xmm0, 177\n";
        m_out << "  paddd xmm0, xmm1\n";
        m_out << "  movd eax, xmm0\n";
        m_out << "  cdqe\n";
        storeRegToValue("rax", callInst);
        return true;
    }

    if ((simdName == "sph_simd_f32x4_sum" && args.size() == 1) ||
        (simdName == "sph_simd_f32x4_dot" && args.size() == 2)) {
        if (args.size() == 1) {
            loadValueToReg(*args[0], "rcx");
            m_out << "  movups xmm0, [rcx]\n";
        } else {
            loadValueToReg(*args[0], "rcx");
            loadValueToReg(*args[1], "rdx");
            m_out << "  movups xmm0, [rcx]\n";
            m_out << "  movups xmm1, [rdx]\n";
            m_out << "  mulps xmm0, xmm1\n";
        }
        m_out << "  movaps xmm1, xmm0\n";
        m_out << "  shufps xmm1, xmm1, 78\n";
        m_out << "  addps xmm0, xmm1\n";
        m_out << "  movaps xmm1, xmm0\n";
        m_out << "  shufps xmm1, xmm1, 177\n";
        m_out << "  addss xmm0, xmm1\n";
        storeXmmToFloat("xmm0", callInst);
        return true;
    }

    if ((simdName == "sph_simd_f64x2_sum" && args.size() == 1) ||
        (simdName == "sph_simd_f64x2_dot" && args.size() == 2)) {
        if (args.size() == 1) {
            loadValueToReg(*args[0], "rcx");
            m_out << "  movupd xmm0, [rcx]\n";
        } else {
            loadValueToReg(*args[0], "rcx");
            loadValueToReg(*args[1], "rdx");
            m_out << "  movupd xmm0, [rcx]\n";
            m_out << "  movupd xmm1, [rdx]\n";
            m_out << "  mulpd xmm0, xmm1\n";
        }
        m_out << "  unpckhpd xmm1, xmm0\n";
        m_out << "  addsd xmm0, xmm1\n";
        storeXmmToFloat("xmm0", callInst);
        return true;
    }

    return false;
}

bool X86_64CodeGen::tryDirectRegisterFloatBinaryOp(const BinaryInst& binInst) {
    if (!binInst.getType() || !binInst.getType()->isFloatingPoint()) return false;
    if (!m_lsra || !m_lsra->hasFloatRegister(&binInst)) return false;

    auto op = binInst.getOpcode();
    if (op != IROpcode::Add && op != IROpcode::Sub && op != IROpcode::Mul && op != IROpcode::Div) {
        return false;
    }

    const bool isF32 = binInst.getType()->isF32();
    const std::string dstXmm = m_lsra->getFloatRegister(&binInst);
    const IRValue* lhs = binInst.getLhs().get();
    const IRValue* rhs = binInst.getRhs().get();

    bool rhsInDst = (m_lsra->hasFloatRegister(rhs) && m_lsra->getFloatRegister(rhs) == dstXmm);
    bool lhsInDst = (m_lsra->hasFloatRegister(lhs) && m_lsra->getFloatRegister(lhs) == dstXmm);

    if (rhsInDst && !lhsInDst) {
        if (op == IROpcode::Add || op == IROpcode::Mul) {
            std::swap(lhs, rhs);
            lhsInDst = true;
            rhsInDst = false;
        } else {
            return false;
        }
    }

    const char* mnemonic = nullptr;
    switch (op) {
        case IROpcode::Add: mnemonic = isF32 ? "addss" : "addsd"; break;
        case IROpcode::Sub: mnemonic = isF32 ? "subss" : "subsd"; break;
        case IROpcode::Mul: mnemonic = isF32 ? "mulss" : "mulsd"; break;
        case IROpcode::Div: mnemonic = isF32 ? "divss" : "divsd"; break;
        default: return false;
    }

    if (!lhsInDst) {
        loadFloatToXmm(*lhs, dstXmm);
    }

    if (rhs == lhs && lhsInDst) {
        m_out << "  " << mnemonic << " " << dstXmm << ", " << dstXmm << "\n";
        return true;
    }
    if (m_lsra->hasFloatRegister(rhs)) {
        m_out << "  " << mnemonic << " " << dstXmm << ", " << m_lsra->getFloatRegister(rhs) << "\n";
        return true;
    }
    if (!rhs->isConstant()) {
        m_out << "  " << mnemonic << " " << dstXmm << ", "
              << (isF32 ? "dword ptr " : "qword ptr ") << memRef(getSlotOffset(*rhs)) << "\n";
        return true;
    }
    loadFloatToXmm(*rhs, "xmm1");
    m_out << "  " << mnemonic << " " << dstXmm << ", xmm1\n";
    return true;
}

bool X86_64CodeGen::tryDirectRegisterBinaryOp(const BinaryInst& binInst) {
    if (binInst.getType()->isFloatingPoint()) return false;
    if (!m_lsra || !m_lsra->hasRegister(&binInst)) return false;

    auto op = binInst.getOpcode();
    if (op != IROpcode::Add && op != IROpcode::Sub && op != IROpcode::Mul &&
        op != IROpcode::BitwiseAnd && op != IROpcode::BitwiseOr && op != IROpcode::BitwiseXor) {
        return false;
    }

    std::string dstReg = m_lsra->getRegister(&binInst);
    const auto* lhs = binInst.getLhs().get();
    const auto* rhs = binInst.getRhs().get();

    bool rhsInDst = (m_lsra->hasRegister(rhs) && m_lsra->getRegister(rhs) == dstReg);
    bool lhsInDst = (m_lsra->hasRegister(lhs) && m_lsra->getRegister(lhs) == dstReg);

    // Non-destructive 3-operand lea lowering when enabled (-O1+)
    if (m_optLevel >= OptimizationLevel::O1 && !lhsInDst && !rhsInDst) {
        if ((op == IROpcode::Add || op == IROpcode::Sub) && m_lsra->hasRegister(lhs)) {
            const std::string& lhsReg = m_lsra->getRegister(lhs);
            int64_t immVal = 0;
            if (isImm32Value(rhs, immVal)) {
                if (op == IROpcode::Add || immVal > -2147483648LL) {
                    int64_t adj = (op == IROpcode::Add) ? immVal : -immVal;
                    if (adj == 0) {
                        m_out << "  mov " << dstReg << ", " << lhsReg << "\n";
                    } else if (adj > 0) {
                        m_out << "  lea " << dstReg << ", [" << lhsReg << " + " << adj << "]\n";
                    } else {
                        m_out << "  lea " << dstReg << ", [" << lhsReg << " - " << (-adj) << "]\n";
                    }
                    return true;
                }
            }
            if (op == IROpcode::Add && m_lsra->hasRegister(rhs)) {
                const std::string& rhsReg = m_lsra->getRegister(rhs);
                m_out << "  lea " << dstReg << ", [" << lhsReg << " + " << rhsReg << "]\n";
                return true;
            }
        }
    }

    if (rhs->isConstant()) {
        int64_t val = 0;
        if (!isImm32Value(rhs, val)) {
            return false;
        }
    }

    if (rhsInDst && !lhsInDst) {
        if (op == IROpcode::Add || op == IROpcode::Mul ||
            op == IROpcode::BitwiseAnd || op == IROpcode::BitwiseOr || op == IROpcode::BitwiseXor) {
            std::swap(lhs, rhs);
            lhsInDst = true;
        } else {
            return false;
        }
    }

    if (!lhsInDst) {
        loadValueToReg(*lhs, dstReg);
    }

    std::string opName;
    switch (op) {
        case IROpcode::Add: opName = "add"; break;
        case IROpcode::Sub: opName = "sub"; break;
        case IROpcode::Mul: opName = "imul"; break;
        case IROpcode::BitwiseAnd: opName = "and"; break;
        case IROpcode::BitwiseOr: opName = "or"; break;
        case IROpcode::BitwiseXor: opName = "xor"; break;
        default: return false;
    }

    if (rhs->isConstant()) {
        if (auto ci = dynamic_cast<const ConstantInt*>(rhs)) {
            int64_t val = ci->getValue();
            if (val >= -2147483648LL && val <= 2147483647LL) {
                if (op == IROpcode::Mul) {
                    m_out << "  imul " << dstReg << ", " << dstReg << ", " << val << "\n";
                } else {
                    m_out << "  " << opName << " " << dstReg << ", " << val << "\n";
                }
                return true;
            }
        }
        return false;
    }

    if (m_lsra->hasRegister(rhs)) {
        std::string rhsReg = m_lsra->getRegister(rhs);
        m_out << "  " << opName << " " << dstReg << ", " << rhsReg << "\n";
        return true;
    }

    int32_t offset = getSlotOffset(*rhs);
    m_out << "  " << opName << " " << dstReg << ", " << memRef(offset) << "\n";
    return true;
}

void X86_64CodeGen::generateInstruction(const IRInstruction& inst, const IRFunction& fn, const IRBasicBlock* nextBlock) {
    if (m_debugInfo && inst.getLocation().isValid()) {
        if (inst.getLocation() != m_lastEmittedLoc) {
            m_out << "  .loc " << inst.getLocation().fileId << " "
                  << inst.getLocation().line << " "
                  << inst.getLocation().column << "\n";
            m_lastEmittedLoc = inst.getLocation();
            m_emittedAnyLoc = true;
        }
    }
    switch (inst.getOpcode()) {
        case IROpcode::Phi: {
            break;
        }
        case IROpcode::Alloca: {
            // Already allocated a stack slot in m_slots
            break;
        }
        case IROpcode::Store: {
            const auto& storeInst = static_cast<const StoreInst&>(inst);
            loadValueToReg(*storeInst.getValue(), "rax");
            bool isAlloca = storeInst.getPointer()->isInstruction() &&
                static_cast<const IRInstruction*>(storeInst.getPointer().get())->getOpcode() == IROpcode::Alloca;
            const auto& valTy = storeInst.getValue()->getType();
            std::shared_ptr<Type> dstElemTy = nullptr;
            if (storeInst.getPointer()->isInstruction()) {
                const auto* ptrInst = static_cast<const IRInstruction*>(storeInst.getPointer().get());
                if (ptrInst->getOpcode() == IROpcode::Alloca) {
                    dstElemTy = static_cast<const AllocaInst*>(ptrInst)->getAllocatedType();
                } else if (ptrInst->getOpcode() == IROpcode::GetFieldPtr ||
                           ptrInst->getOpcode() == IROpcode::GetElementPtr) {
                    dstElemTy = ptrInst->getType();
                }
            }
            if (!dstElemTy && storeInst.getPointer()->getType() && storeInst.getPointer()->getType()->isPointer()) {
                dstElemTy = std::static_pointer_cast<PointerType>(storeInst.getPointer()->getType())->getPointeeType();
            }
            if (isAggregateType(valTy) && isAggregateType(dstElemTy)) {
                int32_t aggSize = getAggregateByteSize(valTy);
                if (aggSize > 0) {
                    if (isAlloca) {
                        int32_t ptrOffset = getSlotOffset(*storeInst.getPointer());
                        m_out << "  lea rdx, " << memRef(ptrOffset) << "\n";
                    } else {
                        loadValueToReg(*storeInst.getPointer(), "rdx");
                    }
                    emitMemoryCopy("rdx", "rax", aggSize);
                    break;
                }
            }
            if (isAlloca) {
                int32_t ptrOffset = getSlotOffset(*storeInst.getPointer());
                storeRegToSlot("rax", ptrOffset);
            } else {
                std::string memOp;
                if (m_foldedPtrs.count(storeInst.getPointer().get())) {
                    const auto* ptrInst = static_cast<const IRInstruction*>(storeInst.getPointer().get());
                    memOp = materializeFoldedPtrOperand(*ptrInst, "rdx", "rcx");
                } else {
                    loadValueToReg(*storeInst.getPointer(), "rdx");
                    memOp = "[rdx]";
                }
                bool isPtrVal = valTy->isPointer() ||
                    valTy->isRc() ||
                    valTy->isArc() ||
                    valTy->isBox() ||
                    valTy->isArena() ||
                    valTy->isVector() ||
                    (storeInst.getValue()->isInstruction() &&
                    (static_cast<const IRInstruction*>(storeInst.getValue().get())->getOpcode() == IROpcode::Alloca ||
                     static_cast<const IRInstruction*>(storeInst.getValue().get())->getOpcode() == IROpcode::GetFieldPtr ||
                     static_cast<const IRInstruction*>(storeInst.getValue().get())->getOpcode() == IROpcode::GetElementPtr));

            if (!isPtrVal && (valTy->isBoolean() || valTy->isU8())) {
                m_out << "  mov byte ptr " << memOp << ", al\n";
            } else if (!isPtrVal && valTy->isU16()) {
                m_out << "  mov word ptr " << memOp << ", ax\n";
            } else if (!isPtrVal && valTy->isF32() && m_lsra && m_lsra->hasFloatRegister(storeInst.getValue().get())) {
                m_out << "  movss dword ptr " << memOp << ", " << m_lsra->getFloatRegister(storeInst.getValue().get()) << "\n";
            } else if (!isPtrVal && valTy->isFloatingPoint() && m_lsra && m_lsra->hasFloatRegister(storeInst.getValue().get())) {
                m_out << "  movsd qword ptr " << memOp << ", " << m_lsra->getFloatRegister(storeInst.getValue().get()) << "\n";
            } else if (!isPtrVal && (valTy->isI32() || valTy->isU32() || valTy->isEnum() || valTy->isF32())) {
                m_out << "  mov dword ptr " << memOp << ", eax\n";
            } else {
                m_out << "  mov qword ptr " << memOp << ", rax\n";
            }
            }
            break;
        }
        case IROpcode::Load: {
            const auto& loadInst = static_cast<const LoadInst&>(inst);
            bool isAlloca = loadInst.getPointer()->isInstruction() &&
                static_cast<const IRInstruction*>(loadInst.getPointer().get())->getOpcode() == IROpcode::Alloca;
            const auto& loadTy = loadInst.getType();
            if (!isAlloca && !isAggregateType(loadTy) && loadTy->isFloatingPoint() &&
                m_lsra && m_lsra->hasFloatRegister(&loadInst)) {
                std::string memOp;
                if (m_foldedPtrs.count(loadInst.getPointer().get())) {
                    const auto* ptrInst = static_cast<const IRInstruction*>(loadInst.getPointer().get());
                    memOp = materializeFoldedPtrOperand(*ptrInst, "rdx", "rcx");
                } else {
                    loadValueToReg(*loadInst.getPointer(), "rdx");
                    memOp = "[rdx]";
                }
                const auto& dstXmm = m_lsra->getFloatRegister(&loadInst);
                if (loadTy->isF32()) {
                    m_out << "  movss " << dstXmm << ", dword ptr " << memOp << "\n";
                } else {
                    m_out << "  movsd " << dstXmm << ", qword ptr " << memOp << "\n";
                }
                break;
            }
            if (isAggregateType(loadTy) && getAggregateByteSize(loadTy) > 0) {
                if (isAlloca) {
                    int32_t ptrOffset = getSlotOffset(*loadInst.getPointer());
                    m_out << "  lea rax, " << memRef(ptrOffset) << "\n";
                } else {
                    loadValueToReg(*loadInst.getPointer(), "rax");
                }
            } else if (isAlloca) {
                int32_t ptrOffset = getSlotOffset(*loadInst.getPointer());
                m_out << "  mov rax, " << memRef(ptrOffset) << "\n";
            } else {
                std::string memOp;
                if (m_foldedPtrs.count(loadInst.getPointer().get())) {
                    const auto* ptrInst = static_cast<const IRInstruction*>(loadInst.getPointer().get());
                    memOp = materializeFoldedPtrOperand(*ptrInst, "rdx", "rcx");
                } else {
                    loadValueToReg(*loadInst.getPointer(), "rdx");
                    memOp = "[rdx]";
                }
                if (loadTy->isBoolean() || loadTy->isU8()) {
                    m_out << "  movzx rax, byte ptr " << memOp << "\n";
                } else if (loadTy->isU16()) {
                    m_out << "  movzx rax, word ptr " << memOp << "\n";
                } else if (loadTy->isU32() || loadTy->isF32()) {
                    m_out << "  mov eax, dword ptr " << memOp << "\n";
                } else if (loadTy->isI32() || loadTy->isEnum()) {
                    m_out << "  movsxd rax, dword ptr " << memOp << "\n";
                } else {
                    m_out << "  mov rax, qword ptr " << memOp << "\n";
                }
            }
            storeRegToValue("rax", loadInst);
            break;
        }
        case IROpcode::GetFieldPtr: {
            const auto& gfp = static_cast<const GetFieldPtrInst&>(inst);
            if (m_foldedPtrs.count(&gfp)) {
                break;
            }
            bool isAlloca = gfp.getBasePtr()->isInstruction() &&
                static_cast<const IRInstruction*>(gfp.getBasePtr().get())->getOpcode() == IROpcode::Alloca &&
                isAggregateType(static_cast<const AllocaInst*>(gfp.getBasePtr().get())->getAllocatedType());
            bool isCall = gfp.getBasePtr()->isInstruction() &&
                static_cast<const IRInstruction*>(gfp.getBasePtr().get())->getOpcode() == IROpcode::Call &&
                isAggregateType(gfp.getBasePtr()->getType()) &&
                getAggregateByteSize(gfp.getBasePtr()->getType()) > 0 &&
                static_cast<const CallInst*>(gfp.getBasePtr().get())->getCallee().rfind("sph_", 0) != 0;
            if (isAlloca || isCall) {
                int32_t baseOffset = getSlotOffset(*gfp.getBasePtr());
                int32_t fieldStackOffset = baseOffset - static_cast<int32_t>(gfp.getByteOffset());
                m_out << "  lea rax, " << memRef(fieldStackOffset) << "\n";
            } else {
                loadValueToReg(*gfp.getBasePtr(), "rax");
                if (gfp.getByteOffset() != 0) {
                    m_out << "  add rax, " << gfp.getByteOffset() << "\n";
                }
            }
            storeRegToValue("rax", gfp);
            break;
        }
        case IROpcode::GetElementPtr: {
            const auto& gep = static_cast<const GetElementPtrInst&>(inst);
            if (m_foldedPtrs.count(&gep)) {
                break;
            }
            bool isAlloca = gep.getBasePtr()->isInstruction() &&
                static_cast<const IRInstruction*>(gep.getBasePtr().get())->getOpcode() == IROpcode::Alloca &&
                isAggregateType(static_cast<const AllocaInst*>(gep.getBasePtr().get())->getAllocatedType());
            size_t elemSize = gep.getElementSize();
            bool validScale = (elemSize == 1 || elemSize == 2 || elemSize == 4 || elemSize == 8);

            if (!isAlloca && validScale) {
                std::string bReg = (m_lsra && m_lsra->hasRegister(gep.getBasePtr().get()))
                    ? m_lsra->getRegister(gep.getBasePtr().get()) : "rdx";
                if (bReg == "rdx") {
                    loadValueToReg(*gep.getBasePtr(), "rdx");
                }
                int64_t constIdx = 0;
                if (isImm32Value(gep.getIndex().get(), constIdx)) {
                    int64_t byteOff = constIdx * static_cast<int64_t>(elemSize);
                    std::string dstReg = (m_lsra && m_lsra->hasRegister(&gep))
                        ? m_lsra->getRegister(&gep) : "rdx";
                    if (byteOff == 0) {
                        if (dstReg != bReg) m_out << "  mov " << dstReg << ", " << bReg << "\n";
                    } else if (byteOff > 0 && byteOff <= 2147483647LL) {
                        m_out << "  lea " << dstReg << ", [" << bReg << " + " << byteOff << "]\n";
                    } else if (byteOff < 0 && -byteOff <= 2147483647LL) {
                        m_out << "  lea " << dstReg << ", [" << bReg << " - " << (-byteOff) << "]\n";
                    } else {
                        loadValueToReg(*gep.getIndex(), "rax");
                        if (elemSize > 1) m_out << "  imul rax, " << elemSize << "\n";
                        m_out << "  lea " << dstReg << ", [" << bReg << " + rax]\n";
                    }
                    if (!m_lsra || !m_lsra->hasRegister(&gep)) {
                        storeRegToValue(dstReg, gep);
                    }
                    break;
                }
                std::string iReg = (m_lsra && m_lsra->hasRegister(gep.getIndex().get()) &&
                                    m_lsra->getRegister(gep.getIndex().get()) != bReg)
                    ? m_lsra->getRegister(gep.getIndex().get()) : "rax";
                if (iReg == "rax") {
                    loadValueToReg(*gep.getIndex(), "rax");
                }
                std::string dstReg = (m_lsra && m_lsra->hasRegister(&gep))
                    ? m_lsra->getRegister(&gep) : "rdx";
                if (elemSize == 1) {
                    m_out << "  lea " << dstReg << ", [" << bReg << " + " << iReg << "]\n";
                } else {
                    m_out << "  lea " << dstReg << ", [" << bReg << " + " << iReg << " * " << elemSize << "]\n";
                }
                if (!m_lsra || !m_lsra->hasRegister(&gep)) {
                    storeRegToValue(dstReg, gep);
                }
                break;
            }

            loadValueToReg(*gep.getIndex(), "rax");
            if (elemSize != 1) {
                m_out << "  imul rax, " << elemSize << "\n";
            }
            if (isAlloca) {
                int32_t baseOffset = getSlotOffset(*gep.getBasePtr());
                m_out << "  lea rdx, " << memRef(baseOffset) << "\n";
                m_out << "  add rdx, rax\n";
            } else {
                loadValueToReg(*gep.getBasePtr(), "rdx");
                m_out << "  add rdx, rax\n";
            }
            storeRegToValue("rdx", gep);
            break;
        }
        case IROpcode::AddressOf: {
            const auto& addrInst = static_cast<const AddressOfInst&>(inst);
            loadValueToReg(*addrInst.getTarget(), "rax");
            storeRegToValue("rax", addrInst);
            break;
        }
        case IROpcode::Add:
        case IROpcode::Sub:
        case IROpcode::Mul:
        case IROpcode::Div:
        case IROpcode::Mod: {
            const auto& binInst = static_cast<const BinaryInst&>(inst);
            if (binInst.getType()->isFloatingPoint()) {
                if (tryDirectRegisterFloatBinaryOp(binInst)) {
                    break;
                }
                loadFloatToXmm(*binInst.getLhs(), "xmm0");
                loadFloatToXmm(*binInst.getRhs(), "xmm1");
                if (binInst.getType()->isF32()) {
                    switch (binInst.getOpcode()) {
                        case IROpcode::Add: m_out << "  addss xmm0, xmm1\n"; break;
                        case IROpcode::Sub: m_out << "  subss xmm0, xmm1\n"; break;
                        case IROpcode::Mul: m_out << "  mulss xmm0, xmm1\n"; break;
                        case IROpcode::Div: m_out << "  divss xmm0, xmm1\n"; break;
                        default: break;
                    }
                } else {
                    switch (binInst.getOpcode()) {
                        case IROpcode::Add: m_out << "  addsd xmm0, xmm1\n"; break;
                        case IROpcode::Sub: m_out << "  subsd xmm0, xmm1\n"; break;
                        case IROpcode::Mul: m_out << "  mulsd xmm0, xmm1\n"; break;
                        case IROpcode::Div: m_out << "  divsd xmm0, xmm1\n"; break;
                        default: break;
                    }
                }
                storeXmmToFloat("xmm0", binInst);
                break;
            }

            if (tryDirectRegisterBinaryOp(binInst)) {
                break;
            }
            loadValueToReg(*binInst.getLhs(), "rax");
            loadValueToReg(*binInst.getRhs(), "rcx");

            switch (binInst.getOpcode()) {
                case IROpcode::Add:
                    m_out << "  add rax, rcx\n";
                    break;
                case IROpcode::Sub:
                    m_out << "  sub rax, rcx\n";
                    break;
                case IROpcode::Mul:
                    m_out << "  imul rax, rcx\n";
                    break;
                case IROpcode::Div:
                case IROpcode::Mod: {
                    const auto& divTy = binInst.getType();
                    bool isUnsignedDiv = divTy && divTy->isUnsignedInteger();
                    if (isUnsignedDiv) {
                        if (divTy->isU8()) {
                            m_out << "  and eax, 255\n";
                            m_out << "  and ecx, 255\n";
                        } else if (divTy->isU16()) {
                            m_out << "  and eax, 65535\n";
                            m_out << "  and ecx, 65535\n";
                        } else if (divTy->isU32()) {
                            m_out << "  mov eax, eax\n";
                            m_out << "  mov ecx, ecx\n";
                        }
                        m_out << "  xor edx, edx\n";
                        m_out << "  div rcx\n";
                    } else {
                        if (divTy && (divTy->isI32() || divTy->isEnum())) {
                            m_out << "  movsxd rax, eax\n";
                            m_out << "  movsxd rcx, ecx\n";
                        }
                        m_out << "  cqo\n";
                        m_out << "  idiv rcx\n";
                    }
                    if (binInst.getOpcode() == IROpcode::Mod) {
                        m_out << "  mov rax, rdx\n";
                    }
                    break;
                }
                default:
                    break;
            }

            storeRegToValue("rax", binInst);
            break;
        }
        case IROpcode::Equal:
        case IROpcode::NotEqual:
        case IROpcode::Less:
        case IROpcode::LessEqual:
        case IROpcode::Greater:
        case IROpcode::GreaterEqual: {
            const auto& binInst = static_cast<const BinaryInst&>(inst);

            if (binInst.getLhs()->getType()->isFloatingPoint()) {
                loadFloatToXmm(*binInst.getLhs(), "xmm0");
                loadFloatToXmm(*binInst.getRhs(), "xmm1");
                if (binInst.getLhs()->getType()->isF32()) {
                    if (binInst.getOpcode() == IROpcode::Less || binInst.getOpcode() == IROpcode::LessEqual) {
                        m_out << "  ucomiss xmm1, xmm0\n";
                    } else {
                        m_out << "  ucomiss xmm0, xmm1\n";
                    }
                } else {
                    if (binInst.getOpcode() == IROpcode::Less || binInst.getOpcode() == IROpcode::LessEqual) {
                        m_out << "  ucomisd xmm1, xmm0\n";
                    } else {
                        m_out << "  ucomisd xmm0, xmm1\n";
                    }
                }
                switch (binInst.getOpcode()) {
                    case IROpcode::Equal:
                        m_out << "  sete al\n";
                        m_out << "  setnp dl\n";
                        m_out << "  and al, dl\n";
                        break;
                    case IROpcode::NotEqual:
                        m_out << "  setne al\n";
                        m_out << "  setp dl\n";
                        m_out << "  or al, dl\n";
                        break;
                    case IROpcode::Less:
                    case IROpcode::Greater:
                        m_out << "  seta al\n";
                        break;
                    case IROpcode::LessEqual:
                    case IROpcode::GreaterEqual:
                        m_out << "  setae al\n";
                        break;
                    default:
                        m_out << "  sete al\n";
                        break;
                }
            } else {
                const IRValue* lhs = binInst.getLhs().get();
                const IRValue* rhs = binInst.getRhs().get();
                std::string lhsOp = "rax";
                if (m_lsra && m_lsra->hasRegister(lhs)) {
                    lhsOp = m_lsra->getRegister(lhs);
                } else {
                    loadValueToReg(*lhs, "rax");
                }
                const auto& lhsTy = lhs->getType();
                bool cmp32 = (lhsTy->isI32() || lhsTy->isU32() || lhsTy->isEnum() ||
                              lhsTy->isU8() || lhsTy->isU16() || lhsTy->isBoolean());
                if (cmp32) {
                    if (lhsTy->isU8() || lhsTy->isBoolean() || lhsTy->isU16()) {
                        if (lhsOp != "rax") {
                            m_out << "  mov eax, " << getReg32(lhsOp) << "\n";
                        }
                        m_out << "  and eax, " << (lhsTy->isU16() ? 65535 : 255) << "\n";
                        lhsOp = "rax";
                    }
                    std::string lhs32 = getReg32(lhsOp);
                    int64_t rhsImm = 0;
                    if (isImm32Value(rhs, rhsImm)) {
                        m_out << "  cmp " << lhs32 << ", " << rhsImm << "\n";
                    } else if (m_lsra && m_lsra->hasRegister(rhs)) {
                        m_out << "  cmp " << lhs32 << ", " << getReg32(m_lsra->getRegister(rhs)) << "\n";
                    } else {
                        loadValueToReg(*rhs, "rcx");
                        m_out << "  cmp " << lhs32 << ", ecx\n";
                    }
                } else {
                    int64_t rhsImm = 0;
                    if (isImm32Value(rhs, rhsImm)) {
                        m_out << "  cmp " << lhsOp << ", " << rhsImm << "\n";
                    } else if (m_lsra && m_lsra->hasRegister(rhs)) {
                        m_out << "  cmp " << lhsOp << ", " << m_lsra->getRegister(rhs) << "\n";
                    } else {
                        loadValueToReg(*rhs, "rcx");
                        m_out << "  cmp " << lhsOp << ", rcx\n";
                    }
                }
                bool isUnsignedCmp = lhsTy && (lhsTy->isUnsignedInteger() || lhsTy->isPointer() || lhsTy->isBoolean());
                std::string setInst;
                if (isUnsignedCmp) {
                    switch (binInst.getOpcode()) {
                        case IROpcode::Equal:        setInst = "sete"; break;
                        case IROpcode::NotEqual:     setInst = "setne"; break;
                        case IROpcode::Less:         setInst = "setb"; break;
                        case IROpcode::LessEqual:    setInst = "setbe"; break;
                        case IROpcode::Greater:      setInst = "seta"; break;
                        case IROpcode::GreaterEqual: setInst = "setae"; break;
                        default:                     setInst = "sete"; break;
                    }
                } else {
                    switch (binInst.getOpcode()) {
                        case IROpcode::Equal:        setInst = "sete"; break;
                        case IROpcode::NotEqual:     setInst = "setne"; break;
                        case IROpcode::Less:         setInst = "setl"; break;
                        case IROpcode::LessEqual:    setInst = "setle"; break;
                        case IROpcode::Greater:      setInst = "setg"; break;
                        case IROpcode::GreaterEqual: setInst = "setge"; break;
                        default:                     setInst = "sete"; break;
                    }
                }
                m_out << "  " << setInst << " al\n";
            }
            m_out << "  movzx rax, al\n";

            storeRegToValue("rax", binInst);
            break;
        }
        case IROpcode::LogicalAnd:
        case IROpcode::LogicalOr:
        case IROpcode::BitwiseAnd:
        case IROpcode::BitwiseOr:
        case IROpcode::BitwiseXor: {
            const auto& binInst = static_cast<const BinaryInst&>(inst);
            if (tryDirectRegisterBinaryOp(binInst)) {
                break;
            }
            loadValueToReg(*binInst.getLhs(), "rax");
            loadValueToReg(*binInst.getRhs(), "rcx");

            if (binInst.getOpcode() == IROpcode::LogicalAnd || binInst.getOpcode() == IROpcode::BitwiseAnd) {
                m_out << "  and rax, rcx\n";
            } else if (binInst.getOpcode() == IROpcode::LogicalOr || binInst.getOpcode() == IROpcode::BitwiseOr) {
                m_out << "  or rax, rcx\n";
            } else if (binInst.getOpcode() == IROpcode::BitwiseXor) {
                m_out << "  xor rax, rcx\n";
            }

            storeRegToValue("rax", binInst);
            break;
        }
        case IROpcode::ShiftLeft:
        case IROpcode::ShiftRight: {
            const auto& binInst = static_cast<const BinaryInst&>(inst);
            const auto& ty = binInst.getType();
            bool isUnsigned = ty && (ty->isUnsignedInteger() || ty->isBoolean());
            bool isSub32 = ty && (ty->isU8() || ty->isU16() || ty->isU32());
            int64_t shiftImm = 0;
            if (isImm32Value(binInst.getRhs().get(), shiftImm) && shiftImm >= 0 && shiftImm < 64) {
                const char* shiftOp = (binInst.getOpcode() == IROpcode::ShiftLeft) ? "shl" : (isUnsigned ? "shr" : "sar");
                if (m_lsra && m_lsra->hasRegister(&binInst)) {
                    std::string dstReg = m_lsra->getRegister(&binInst);
                    loadValueToReg(*binInst.getLhs(), dstReg);
                    if (binInst.getOpcode() == IROpcode::ShiftRight && isSub32) {
                        std::string dst32 = getReg32(dstReg);
                        if (ty->isU8()) m_out << "  and " << dst32 << ", 255\n";
                        else if (ty->isU16()) m_out << "  and " << dst32 << ", 65535\n";
                        m_out << "  " << shiftOp << " " << dst32 << ", " << shiftImm << "\n";
                    } else {
                        m_out << "  " << shiftOp << " " << dstReg << ", " << shiftImm << "\n";
                    }
                } else {
                    loadValueToReg(*binInst.getLhs(), "rax");
                    if (binInst.getOpcode() == IROpcode::ShiftRight && isSub32) {
                        if (ty->isU8()) m_out << "  and eax, 255\n";
                        else if (ty->isU16()) m_out << "  and eax, 65535\n";
                        m_out << "  " << shiftOp << " eax, " << shiftImm << "\n";
                    } else {
                        m_out << "  " << shiftOp << " rax, " << shiftImm << "\n";
                    }
                    storeRegToValue("rax", binInst);
                }
                break;
            }
            loadValueToReg(*binInst.getRhs(), "rcx");
            loadValueToReg(*binInst.getLhs(), "rax");

            if (binInst.getOpcode() == IROpcode::ShiftLeft) {
                m_out << "  shl rax, cl\n";
            } else if (isUnsigned) {
                if (isSub32) {
                    if (ty->isU8()) m_out << "  and eax, 255\n";
                    else if (ty->isU16()) m_out << "  and eax, 65535\n";
                    m_out << "  shr eax, cl\n";
                } else {
                    m_out << "  shr rax, cl\n";
                }
            } else {
                m_out << "  sar rax, cl\n";
            }

            storeRegToValue("rax", binInst);
            break;
        }
        case IROpcode::Negate: {
            const auto& unInst = static_cast<const UnaryInst&>(inst);
            loadValueToReg(*unInst.getOperand(), "rax");
            if (unInst.getType()->isF32()) {
                m_out << "  btc eax, 31\n";
            } else if (unInst.getType()->isFloatingPoint()) {
                m_out << "  btc rax, 63\n";
            } else {
                m_out << "  neg rax\n";
            }
            storeRegToValue("rax", unInst);
            break;
        }
        case IROpcode::LogicalNot: {
            const auto& unInst = static_cast<const UnaryInst&>(inst);
            loadValueToReg(*unInst.getOperand(), "rax");
            m_out << "  xor rax, 1\n";
            storeRegToValue("rax", unInst);
            break;
        }
        case IROpcode::BitwiseNot: {
            const auto& unInst = static_cast<const UnaryInst&>(inst);
            loadValueToReg(*unInst.getOperand(), "rax");
            m_out << "  not rax\n";
            storeRegToValue("rax", unInst);
            break;
        }
        case IROpcode::Cast: {
            const auto& castInst = static_cast<const CastInst&>(inst);
            const auto& srcTy = castInst.getOperand()->getType();
            const auto& dstTy = castInst.getType();
            loadValueToReg(*castInst.getOperand(), "rax");
            if (srcTy->isF64() && dstTy->isF32()) {
                m_out << "  movq xmm0, rax\n";
                m_out << "  cvtsd2ss xmm0, xmm0\n";
                m_out << "  movd eax, xmm0\n";
            } else if (srcTy->isF32() && dstTy->isF64()) {
                m_out << "  movd xmm0, eax\n";
                m_out << "  cvtss2sd xmm0, xmm0\n";
                m_out << "  movq rax, xmm0\n";
            } else if (srcTy->isInteger() && dstTy->isF32()) {
                if (srcTy->isU8()) {
                    m_out << "  movzx eax, al\n";
                    m_out << "  cvtsi2ss xmm0, rax\n";
                } else if (srcTy->isU16()) {
                    m_out << "  movzx eax, ax\n";
                    m_out << "  cvtsi2ss xmm0, rax\n";
                } else if (srcTy->isU32()) {
                    m_out << "  mov eax, eax\n";
                    m_out << "  cvtsi2ss xmm0, rax\n";
                } else if (srcTy->isI32()) {
                    m_out << "  movsxd rax, eax\n";
                    m_out << "  cvtsi2ss xmm0, rax\n";
                } else if (srcTy->isU64() || srcTy->isUsize()) {
                    std::string tag = std::to_string(m_castLabelCounter++);
                    m_out << "  test rax, rax\n";
                    m_out << "  js .Lcast_u64_hi_" << tag << "\n";
                    m_out << "  cvtsi2ss xmm0, rax\n";
                    m_out << "  jmp .Lcast_u64_done_" << tag << "\n";
                    m_out << ".Lcast_u64_hi_" << tag << ":\n";
                    m_out << "  mov rdx, rax\n";
                    m_out << "  shr rdx, 1\n";
                    m_out << "  and eax, 1\n";
                    m_out << "  or rdx, rax\n";
                    m_out << "  cvtsi2ss xmm0, rdx\n";
                    m_out << "  addss xmm0, xmm0\n";
                    m_out << ".Lcast_u64_done_" << tag << ":\n";
                } else {
                    m_out << "  cvtsi2ss xmm0, rax\n";
                }
                m_out << "  movd eax, xmm0\n";
            } else if (srcTy->isInteger() && dstTy->isF64()) {
                if (srcTy->isI32()) {
                    m_out << "  movsxd rax, eax\n";
                    m_out << "  cvtsi2sd xmm0, rax\n";
                } else if (srcTy->isU32()) {
                    m_out << "  mov eax, eax\n";
                    m_out << "  cvtsi2sd xmm0, rax\n";
                } else if (srcTy->isU16()) {
                    m_out << "  movzx rax, ax\n";
                    m_out << "  cvtsi2sd xmm0, rax\n";
                } else if (srcTy->isU8()) {
                    m_out << "  movzx rax, al\n";
                    m_out << "  cvtsi2sd xmm0, rax\n";
                } else if (srcTy->isU64() || srcTy->isUsize()) {
                    std::string tag = std::to_string(m_castLabelCounter++);
                    m_out << "  test rax, rax\n";
                    m_out << "  js .Lcast_u64_hi_" << tag << "\n";
                    m_out << "  cvtsi2sd xmm0, rax\n";
                    m_out << "  jmp .Lcast_u64_done_" << tag << "\n";
                    m_out << ".Lcast_u64_hi_" << tag << ":\n";
                    m_out << "  mov rdx, rax\n";
                    m_out << "  shr rdx, 1\n";
                    m_out << "  and eax, 1\n";
                    m_out << "  or rdx, rax\n";
                    m_out << "  cvtsi2sd xmm0, rdx\n";
                    m_out << "  addsd xmm0, xmm0\n";
                    m_out << ".Lcast_u64_done_" << tag << ":\n";
                } else {
                    m_out << "  cvtsi2sd xmm0, rax\n";
                }
                m_out << "  movq rax, xmm0\n";
            } else if (srcTy->isF32() && dstTy->isInteger()) {
                m_out << "  movd xmm0, eax\n";
                if (dstTy->isU64() || dstTy->isUsize()) {
                    std::string tag = std::to_string(m_castLabelCounter++);
                    m_out << "  mov rcx, 0x5F000000\n"; // 2^63 as IEEE754 float32
                    m_out << "  movd xmm1, ecx\n";
                    m_out << "  ucomiss xmm0, xmm1\n";
                    m_out << "  jae .Lcast_f32_hi_" << tag << "\n";
                    m_out << "  cvttss2si rax, xmm0\n";
                    m_out << "  jmp .Lcast_f32_done_" << tag << "\n";
                    m_out << ".Lcast_f32_hi_" << tag << ":\n";
                    m_out << "  subss xmm0, xmm1\n";
                    m_out << "  cvttss2si rax, xmm0\n";
                    m_out << "  bts rax, 63\n";
                    m_out << ".Lcast_f32_done_" << tag << ":\n";
                } else {
                    m_out << "  cvttss2si rax, xmm0\n";
                    if (dstTy->isU8()) m_out << "  movzx rax, al\n";
                    else if (dstTy->isU16()) m_out << "  movzx rax, ax\n";
                    else if (dstTy->isU32()) m_out << "  mov eax, eax\n";
                    else if (dstTy->isI32()) m_out << "  movsxd rax, eax\n";
                }
            } else if (srcTy->isF64() && dstTy->isInteger()) {
                m_out << "  movq xmm0, rax\n";
                if (dstTy->isU64() || dstTy->isUsize()) {
                    std::string tag = std::to_string(m_castLabelCounter++);
                    m_out << "  mov rcx, 0x43E0000000000000\n"; // 2^63 as IEEE754 float64
                    m_out << "  movq xmm1, rcx\n";
                    m_out << "  ucomisd xmm0, xmm1\n";
                    m_out << "  jae .Lcast_f64_hi_" << tag << "\n";
                    m_out << "  cvttsd2si rax, xmm0\n";
                    m_out << "  jmp .Lcast_f64_done_" << tag << "\n";
                    m_out << ".Lcast_f64_hi_" << tag << ":\n";
                    m_out << "  subsd xmm0, xmm1\n";
                    m_out << "  cvttsd2si rax, xmm0\n";
                    m_out << "  bts rax, 63\n";
                    m_out << ".Lcast_f64_done_" << tag << ":\n";
                } else {
                    m_out << "  cvttsd2si rax, xmm0\n";
                    if (dstTy->isU8()) m_out << "  movzx rax, al\n";
                    else if (dstTy->isU16()) m_out << "  movzx rax, ax\n";
                    else if (dstTy->isI32()) m_out << "  movsxd rax, eax\n";
                    else if (dstTy->isU32()) m_out << "  mov eax, eax\n";
                }
            } else if (dstTy->isU8()) {
                m_out << "  movzx rax, al\n";
            } else if (dstTy->isU16()) {
                m_out << "  movzx rax, ax\n";
            } else if (dstTy->isU32()) {
                m_out << "  mov eax, eax\n";
            } else if (dstTy->isI32()) {
                m_out << "  movsxd rax, eax\n";
            } else if (dstTy->isBoolean() && !srcTy->isBoolean()) {
                if (srcTy->isF32()) {
                    m_out << "  shl eax, 1\n";
                } else if (srcTy->isF64()) {
                    m_out << "  shl rax, 1\n";
                }
                m_out << "  test rax, rax\n";
                m_out << "  setne al\n";
                m_out << "  movzx rax, al\n";
            } else if (dstTy->isI64() || dstTy->isU64() || dstTy->isUsize()) {
                if (srcTy->isI32()) m_out << "  movsxd rax, eax\n";
                else if (srcTy->isU32()) m_out << "  mov eax, eax\n";
                else if (srcTy->isU16()) m_out << "  movzx rax, ax\n";
                else if (srcTy->isU8() || srcTy->isBoolean()) m_out << "  movzx rax, al\n";
            }
            storeRegToValue("rax", castInst);
            break;
        }
        case IROpcode::Ret: {
            const auto& retInst = static_cast<const RetInst&>(inst);
            if (retInst.hasValue()) {
                if (!m_currentFnReturnsSret && retInst.getValue()->getType()->isFloatingPoint()) {
                    loadFloatToXmm(*retInst.getValue(), "xmm0");
                } else {
                    loadValueToReg(*retInst.getValue(), "rax");
                    if (m_currentFnReturnsSret) {
                        m_out << "  mov r11, " << memRef(m_currentFnSretSlot) << "\n";
                        emitMemoryCopy("r11", "rax", m_currentFnSretSize);
                        m_out << "  mov rax, r11\n";
                    }
                }
            }
            emitEpilogue(fn);
            break;
        }
        case IROpcode::Br: {
            const auto& brInst = static_cast<const BranchInst&>(inst);
            if (brInst.getTarget()) {
                emitParallelPhiCopies(*brInst.getTarget(), *inst.getParent());
            }
            if (brInst.getTarget() != nextBlock) {
                m_out << "  jmp " << getLabel(*brInst.getTarget(), fn) << "\n";
            }
            break;
        }
        case IROpcode::CondBr: {
            const auto& condBr = static_cast<const CondBranchInst&>(inst);
            if (m_lsra && m_lsra->hasRegister(condBr.getCondition().get())) {
                const std::string& condReg = m_lsra->getRegister(condBr.getCondition().get());
                m_out << "  test " << condReg << ", " << condReg << "\n";
            } else {
                loadValueToReg(*condBr.getCondition(), "rax");
                m_out << "  cmp rax, 0\n";
            }
            bool trueHasPhis = false;
            if (condBr.getTrueTarget()) {
                for (const auto& tInst : condBr.getTrueTarget()->getInstructions()) {
                    if (tInst->getOpcode() == IROpcode::Phi) { trueHasPhis = true; break; }
                }
            }
            bool falseHasPhis = false;
            if (condBr.getFalseTarget()) {
                for (const auto& fInst : condBr.getFalseTarget()->getInstructions()) {
                    if (fInst->getOpcode() == IROpcode::Phi) { falseHasPhis = true; break; }
                }
            }

            if (!trueHasPhis && !falseHasPhis) {
                if (condBr.getTrueTarget() == nextBlock && condBr.getFalseTarget() != nextBlock) {
                    m_out << "  je " << getLabel(*condBr.getFalseTarget(), fn) << "\n";
                } else {
                    m_out << "  jne " << getLabel(*condBr.getTrueTarget(), fn) << "\n";
                    if (condBr.getFalseTarget() != nextBlock) {
                        m_out << "  jmp " << getLabel(*condBr.getFalseTarget(), fn) << "\n";
                    }
                }
            } else {
                std::string falseEdge = ".L_edge_f_" + std::to_string(m_condEdgeCounter++);
                m_out << "  je " << falseEdge << "\n";
                if (condBr.getTrueTarget()) {
                    emitParallelPhiCopies(*condBr.getTrueTarget(), *inst.getParent());
                }
                m_out << "  jmp " << getLabel(*condBr.getTrueTarget(), fn) << "\n";
                m_out << falseEdge << ":\n";
                if (condBr.getFalseTarget()) {
                    emitParallelPhiCopies(*condBr.getFalseTarget(), *inst.getParent());
                }
                if (condBr.getFalseTarget() != nextBlock) {
                    m_out << "  jmp " << getLabel(*condBr.getFalseTarget(), fn) << "\n";
                }
            }
            break;
        }
        case IROpcode::Call: {
            const auto& callInst = static_cast<const CallInst&>(inst);
            const auto& args = callInst.getArgs();
            if (callInst.isTailCall() && !callInst.isIndirect()) {
                const std::string& tCallee = callInst.getCallee();
                if (tCallee == fn.getName()) {
                    const auto& fnParams = fn.getParameters();
                    size_t count = std::min(args.size(), fnParams.size());
                    // Phase 1: Evaluate all arguments into temporary frame scratch slots
                    // to prevent cyclic parameter clobbering (e.g. a, b -> b, a or cyclic permutations)
                    for (size_t aIdx = 0; aIdx < count; ++aIdx) {
                        loadValueToReg(*args[aIdx], "rax");
                        int32_t slotOff = m_tcoScratchOffset + static_cast<int32_t>((aIdx + 1) * 8);
                        storeRegToSlot("rax", slotOff);
                    }
                    // Phase 2: Copy from scratch slots into destination parameter registers/slots
                    for (size_t aIdx = 0; aIdx < count; ++aIdx) {
                        int32_t slotOff = m_tcoScratchOffset + static_cast<int32_t>((aIdx + 1) * 8);
                        m_out << "  mov rax, " << memRef(slotOff) << "\n";
                        storeRegToValue("rax", *fnParams[aIdx]);
                    }
                    m_out << "  jmp ." << fn.getName() << "_entry_loop\n";
                    break;
                }
                bool isSpecialBuiltin = (tCallee == "var_dump" || tCallee == "println" || tCallee.rfind("sph_", 0) == 0);
                bool sibIsSret = isAggregateType(callInst.getType()) &&
                    getAggregateByteSize(callInst.getType()) > 0 && !isSpecialBuiltin;
                bool sibFastCC = m_fastccFunctions.count(tCallee) > 0;
                size_t regLimit = (!isSysV() && sibFastCC) ? 6 : getMaxRegisterParams();
                bool hasLocalAllocaArg = false;
                for (const auto& a : args) {
                    if (a && a->isInstruction()) {
                        IROpcode aop = static_cast<const IRInstruction&>(*a).getOpcode();
                        if (aop == IROpcode::Alloca || aop == IROpcode::AddressOf) {
                            hasLocalAllocaArg = true;
                            break;
                        }
                    }
                }
                if (!m_useFramePointer && !isSpecialBuiltin && !sibIsSret &&
                    !hasLocalAllocaArg && args.size() <= regLimit) {
                    emitCallArgs(callInst, false, 0, sibFastCC);
                    for (const auto& xreg : m_usedCalleeSavedXmm) {
                        auto xIt = m_calleeSavedXmmSlots.find(xreg);
                        if (xIt != m_calleeSavedXmmSlots.end()) {
                            m_out << "  movups " << xreg << ", " << memRef(xIt->second) << "\n";
                        }
                    }
                    if (m_rspAllocSize > 0) {
                        m_out << "  add rsp, " << m_rspAllocSize << "\n";
                    }
                    for (auto it = m_usedCalleeSaved.rbegin(); it != m_usedCalleeSaved.rend(); ++it) {
                        m_out << "  pop " << *it << "\n";
                    }
                    m_out << "  jmp " << tCallee << "\n";
                    break;
                }
            }

            if (m_optLevel >= OptimizationLevel::O1 && !callInst.isIndirect() &&
                tryEmitSimdIntrinsic(callInst)) {
                break;
            }

            bool isSret = isAggregateType(callInst.getType()) &&
                getAggregateByteSize(callInst.getType()) > 0 &&
                callInst.getCallee().rfind("sph_", 0) != 0;
            int32_t dstOffset = isSret ? getSlotOffset(callInst) : 0;

            bool calleeIsFastCC = !callInst.isIndirect() && m_fastccFunctions.count(callInst.getCallee()) > 0;
            emitCallArgs(callInst, isSret, dstOffset, calleeIsFastCC);

            if (callInst.isIndirect()) {
                m_out << "  call r10\n";
            } else {
                std::string callee = callInst.getCallee();

                // Built-in var_dump dispatch
                if (callee == "var_dump") {
                    callee = "sph_var_dump";
                }

                // Built-in println dispatch
                if (callee == "println" && !callInst.getArgs().empty()) {
                    auto argType = callInst.getArgs()[0]->getType();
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

                m_out << "  call " << callee << "\n";
            }

            if (!callInst.getType()->isVoid() && !isSret) {
                if (callInst.getType()->isFloatingPoint()) {
                    storeXmmToFloat("xmm0", callInst);
                } else {
                    storeRegToValue("rax", callInst);
                }
            }
            break;
        }
        case IROpcode::RcAlloc: {
            const auto& rcAlloc = static_cast<const RcAllocInst&>(inst);
            m_out << "  mov " << getParamReg(0) << ", " << rcAlloc.getAllocSize() << "\n";
            m_out << "  call sph_rc_alloc\n";
            storeRegToValue("rax", rcAlloc);
            break;
        }
        case IROpcode::RcRetain: {
            const auto& rcRetain = static_cast<const RcRetainInst&>(inst);
            loadValueToReg(*rcRetain.getPtr(), getParamReg(0));
            m_out << "  call sph_rc_retain\n";
            break;
        }
        case IROpcode::RcRelease: {
            const auto& rcRelease = static_cast<const RcReleaseInst&>(inst);
            loadValueToReg(*rcRelease.getPtr(), getParamReg(0));
            m_out << "  call sph_rc_release\n";
            break;
        }
        case IROpcode::ArcAlloc: {
            const auto& arcAlloc = static_cast<const ArcAllocInst&>(inst);
            m_out << "  mov " << getParamReg(0) << ", " << arcAlloc.getAllocSize() << "\n";
            m_out << "  call sph_arc_alloc\n";
            storeRegToValue("rax", arcAlloc);
            break;
        }
        case IROpcode::ArcRetain: {
            const auto& arcRetain = static_cast<const ArcRetainInst&>(inst);
            loadValueToReg(*arcRetain.getPtr(), getParamReg(0));
            m_out << "  call sph_arc_retain\n";
            break;
        }
        case IROpcode::ArcRelease: {
            const auto& arcRelease = static_cast<const ArcReleaseInst&>(inst);
            loadValueToReg(*arcRelease.getPtr(), getParamReg(0));
            m_out << "  call sph_arc_release\n";
            break;
        }
        case IROpcode::SetJmp: {
            const auto& sj = static_cast<const SetJmpInst&>(inst);
            loadValueToReg(*sj.getFramePtr(), getParamReg(0));
            m_out << "  call sph_setjmp\n";
            storeRegToValue("rax", sj);
            break;
        }
    }
}

std::string X86_64CodeGen::materializeFoldedPtrOperand(const IRInstruction& ptrInst,
                                                       const std::string& scratchBase,
                                                       const std::string& scratchIdx) {
    if (ptrInst.getOpcode() == IROpcode::GetFieldPtr) {
        const auto& gfp = static_cast<const GetFieldPtrInst&>(ptrInst);
        std::string bReg = (m_lsra && m_lsra->hasRegister(gfp.getBasePtr().get()))
            ? m_lsra->getRegister(gfp.getBasePtr().get()) : scratchBase;
        if (bReg == scratchBase) {
            loadValueToReg(*gfp.getBasePtr(), scratchBase);
        }
        if (gfp.getByteOffset() == 0) {
            return "[" + bReg + "]";
        }
        return "[" + bReg + " + " + std::to_string(gfp.getByteOffset()) + "]";
    }

    const auto& gep = static_cast<const GetElementPtrInst&>(ptrInst);
    std::string bReg = (m_lsra && m_lsra->hasRegister(gep.getBasePtr().get()))
        ? m_lsra->getRegister(gep.getBasePtr().get()) : scratchBase;
    if (bReg == scratchBase) {
        loadValueToReg(*gep.getBasePtr(), scratchBase);
    }
    size_t elemSize = gep.getElementSize();
    int64_t constIdx = 0;
    if (isImm32Value(gep.getIndex().get(), constIdx)) {
        int64_t byteOff = constIdx * static_cast<int64_t>(elemSize);
        if (byteOff == 0) return "[" + bReg + "]";
        if (byteOff > 0 && byteOff <= 2147483647LL) {
            return "[" + bReg + " + " + std::to_string(byteOff) + "]";
        }
        if (byteOff < 0 && -byteOff <= 2147483647LL) {
            return "[" + bReg + " - " + std::to_string(-byteOff) + "]";
        }
    }

    std::string iReg = (m_lsra && m_lsra->hasRegister(gep.getIndex().get()) &&
                        m_lsra->getRegister(gep.getIndex().get()) != bReg &&
                        m_lsra->getRegister(gep.getIndex().get()) != "rax")
        ? m_lsra->getRegister(gep.getIndex().get()) : scratchIdx;
    if (iReg == scratchIdx) {
        loadValueToReg(*gep.getIndex(), scratchIdx);
    }
    if (elemSize == 1) {
        return "[" + bReg + " + " + iReg + "]";
    }
    return "[" + bReg + " + " + iReg + " * " + std::to_string(elemSize) + "]";
}

bool X86_64CodeGen::tryEmitShrinkWrappedEntry(const IRFunction& fn,
                                              const IRBasicBlock*& outSkippedEarlyBb,
                                              const IRBasicBlock*& outSlowTargetBb) {
    const auto& blocks = fn.getBlocks();
    if (blocks.size() < 2 || !blocks[0]) return false;

    const IRBasicBlock* entry = blocks[0].get();
    const auto& entryInsts = entry->getInstructions();
    if (entryInsts.size() != 2) return false;
    if (entryInsts[1]->getOpcode() != IROpcode::CondBr) return false;

    IROpcode cmpOp = entryInsts[0]->getOpcode();
    if (cmpOp != IROpcode::Equal && cmpOp != IROpcode::NotEqual &&
        cmpOp != IROpcode::Less && cmpOp != IROpcode::LessEqual &&
        cmpOp != IROpcode::Greater && cmpOp != IROpcode::GreaterEqual) {
        return false;
    }

    const auto& cmp = static_cast<const BinaryInst&>(*entryInsts[0]);
    const auto& condBr = static_cast<const CondBranchInst&>(*entryInsts[1]);
    if (condBr.getCondition().get() != &cmp || !fn.hasSingleUse(&cmp)) return false;

    const auto& params = fn.getParameters();
    auto getRegForParam = [&](const IRValue* v) -> const char* {
        for (size_t i = 0; i < params.size() && i < 4; ++i) {
            if (params[i].get() == v && !params[i]->getType()->isFloatingPoint()) {
                return getFastCCParamReg(i, isInternalFastCC(fn));
            }
        }
        return nullptr;
    };

    const char* lhsReg = getRegForParam(cmp.getLhs().get());
    if (!lhsReg) return false;
    int64_t rhsImm = 0;
    const char* rhsReg = nullptr;
    if (!isImm32Value(cmp.getRhs().get(), rhsImm)) {
        rhsReg = getRegForParam(cmp.getRhs().get());
        if (!rhsReg) return false;
    }

    auto hasNoPredsOutsideEntry = [&](const IRBasicBlock* target) -> bool {
        if (!target || target == entry) return false;
        size_t edges = 0;
        for (const auto& b : blocks) {
            if (!b || !b->hasTerminator()) continue;
            const auto* term = b->getTerminator();
            if (term->getOpcode() == IROpcode::Br) {
                if (static_cast<const BranchInst*>(term)->getTarget() == target) ++edges;
            } else if (term->getOpcode() == IROpcode::CondBr) {
                const auto* cb = static_cast<const CondBranchInst*>(term);
                if (cb->getTrueTarget() == target) ++edges;
                if (cb->getFalseTarget() == target) ++edges;
            }
        }
        return edges == 1;
    };

    auto isLeafSingleRet = [&](const IRBasicBlock* cand, const IRValue*& outRetVal, int64_t& outRetImm, const char*& outRetReg) -> bool {
        if (!cand || cand->getInstructions().size() != 1) return false;
        if (cand->getInstructions()[0]->getOpcode() != IROpcode::Ret) return false;
        const auto& r = static_cast<const RetInst&>(*cand->getInstructions()[0]);
        if (!r.hasValue()) {
            outRetVal = nullptr;
            return true;
        }
        const IRValue* rv = r.getValue().get();
        if (!rv || rv->getType()->isFloatingPoint() || isAggregateType(rv->getType())) return false;
        outRetVal = rv;
        if (isImm32Value(rv, outRetImm)) {
            outRetReg = nullptr;
            return true;
        }
        outRetReg = getRegForParam(rv);
        return outRetReg != nullptr;
    };

    // Ensure no block jumps back to entry
    for (const auto& b : blocks) {
        if (!b || !b->hasTerminator()) continue;
        const auto* term = b->getTerminator();
        if (term->getOpcode() == IROpcode::Br && static_cast<const BranchInst*>(term)->getTarget() == entry) return false;
        if (term->getOpcode() == IROpcode::CondBr) {
            const auto* cb = static_cast<const CondBranchInst*>(term);
            if (cb->getTrueTarget() == entry || cb->getFalseTarget() == entry) return false;
        }
    }

    const IRValue* retVal = nullptr;
    int64_t retImm = 0;
    const char* retReg = nullptr;
    bool earlyOnTrue = false;
    const IRBasicBlock* earlyBb = nullptr;
    const IRBasicBlock* slowBb = nullptr;

    if (hasNoPredsOutsideEntry(condBr.getTrueTarget()) &&
        isLeafSingleRet(condBr.getTrueTarget(), retVal, retImm, retReg)) {
        earlyBb = condBr.getTrueTarget();
        slowBb = condBr.getFalseTarget();
        earlyOnTrue = true;
    } else if (hasNoPredsOutsideEntry(condBr.getFalseTarget()) &&
               isLeafSingleRet(condBr.getFalseTarget(), retVal, retImm, retReg)) {
        earlyBb = condBr.getFalseTarget();
        slowBb = condBr.getTrueTarget();
        earlyOnTrue = false;
    } else {
        return false;
    }

    if (!slowBb || earlyBb == slowBb) return false;

    const auto& lhsTy = cmp.getLhs()->getType();
    bool cmp32 = lhsTy && (lhsTy->isI32() || lhsTy->isU32() || lhsTy->isEnum() ||
                           lhsTy->isU8() || lhsTy->isU16() || lhsTy->isBoolean());
    if (cmp32 && (lhsTy->isU8() || lhsTy->isBoolean() || lhsTy->isU16())) {
        return false;
    }

    std::string slowLbl = "." + fn.getName() + "_slow_prologue";
    if (cmp32) {
        std::string l32 = getReg32(lhsReg);
        if (rhsReg) m_out << "  cmp " << l32 << ", " << getReg32(rhsReg) << "\n";
        else m_out << "  cmp " << l32 << ", " << rhsImm << "\n";
    } else {
        if (rhsReg) m_out << "  cmp " << lhsReg << ", " << rhsReg << "\n";
        else m_out << "  cmp " << lhsReg << ", " << rhsImm << "\n";
    }

    bool isUnsignedCmp = lhsTy && (lhsTy->isUnsignedInteger() || lhsTy->isPointer() || lhsTy->isBoolean());
    // Jump to slow prologue if condition does NOT select earlyBb
    std::string jumpToSlow;
    if (earlyOnTrue) {
        if (isUnsignedCmp) {
            switch (cmpOp) {
                case IROpcode::Equal:        jumpToSlow = "jne"; break;
                case IROpcode::NotEqual:     jumpToSlow = "je"; break;
                case IROpcode::Less:         jumpToSlow = "jae"; break;
                case IROpcode::LessEqual:    jumpToSlow = "ja"; break;
                case IROpcode::Greater:      jumpToSlow = "jbe"; break;
                case IROpcode::GreaterEqual: jumpToSlow = "jb"; break;
                default:                     jumpToSlow = "jne"; break;
            }
        } else {
            switch (cmpOp) {
                case IROpcode::Equal:        jumpToSlow = "jne"; break;
                case IROpcode::NotEqual:     jumpToSlow = "je"; break;
                case IROpcode::Less:         jumpToSlow = "jge"; break;
                case IROpcode::LessEqual:    jumpToSlow = "jg"; break;
                case IROpcode::Greater:      jumpToSlow = "jle"; break;
                case IROpcode::GreaterEqual: jumpToSlow = "jl"; break;
                default:                     jumpToSlow = "jne"; break;
            }
        }
    } else {
        if (isUnsignedCmp) {
            switch (cmpOp) {
                case IROpcode::Equal:        jumpToSlow = "je"; break;
                case IROpcode::NotEqual:     jumpToSlow = "jne"; break;
                case IROpcode::Less:         jumpToSlow = "jb"; break;
                case IROpcode::LessEqual:    jumpToSlow = "jbe"; break;
                case IROpcode::Greater:      jumpToSlow = "ja"; break;
                case IROpcode::GreaterEqual: jumpToSlow = "jae"; break;
                default:                     jumpToSlow = "je"; break;
            }
        } else {
            switch (cmpOp) {
                case IROpcode::Equal:        jumpToSlow = "je"; break;
                case IROpcode::NotEqual:     jumpToSlow = "jne"; break;
                case IROpcode::Less:         jumpToSlow = "jl"; break;
                case IROpcode::LessEqual:    jumpToSlow = "jle"; break;
                case IROpcode::Greater:      jumpToSlow = "jg"; break;
                case IROpcode::GreaterEqual: jumpToSlow = "jge"; break;
                default:                     jumpToSlow = "je"; break;
            }
        }
    }

    m_out << "  " << jumpToSlow << " " << slowLbl << "\n";
    if (retVal) {
        if (retReg) {
            const auto& rTy = retVal->getType();
            if (rTy && (rTy->isI32() || rTy->isEnum())) {
                m_out << "  movsxd rax, " << getReg32(retReg) << "\n";
            } else if (rTy && (rTy->isU32() || rTy->isBoolean() || rTy->isU8() || rTy->isU16())) {
                m_out << "  mov eax, " << getReg32(retReg) << "\n";
            } else {
                m_out << "  mov rax, " << retReg << "\n";
            }
        } else {
            m_out << "  mov rax, " << retImm << "\n";
        }
    }
    m_out << "  ret\n";
    m_out << slowLbl << ":\n";

    outSkippedEarlyBb = earlyBb;
    outSlowTargetBb = slowBb;
    return true;
}

void X86_64CodeGen::emitDwarfDebugInfo(const IRModule& module) {
    auto emitEscapedAsciz = [&](const std::string& s) {
        m_out << "  .asciz \"";
        for (char c : s) {
            if (c == '"') m_out << "\\\"";
            else if (c == '\\') m_out << "\\\\";
            else if (c == '\n') m_out << "\\n";
            else if (c == '\t') m_out << "\\t";
            else if (c == '\r') m_out << "\\r";
            else m_out << c;
        }
        m_out << "\"\n";
    };
    auto emitSecOffset = [&](const std::string& sym) {
        if (m_target.isWindows()) {
            m_out << "  .secrel32 " << sym << "\n";
        } else {
            m_out << "  .long " << sym << "\n";
        }
    };
    auto emitSlebExprBytes = [&](int64_t val, std::vector<uint8_t>& out) {
        bool more = true;
        while (more) {
            uint8_t b = static_cast<uint8_t>(val & 0x7f);
            val >>= 7;
            bool signBit = (b & 0x40) != 0;
            if ((val == 0 && !signBit) || (val == -1 && signBit)) {
                more = false;
            } else {
                b |= 0x80;
            }
            out.push_back(b);
        }
    };
    auto getDwarfTypeLabel = [](const std::shared_ptr<Type>& ty) -> const char* {
        if (!ty) return ".Ldt_i64";
        if (ty->isBoolean()) return ".Ldt_bool";
        if (ty->isF32()) return ".Ldt_f32";
        if (ty->isF64()) return ".Ldt_f64";
        if (ty->isU8()) return ".Ldt_u8";
        if (ty->isU16()) return ".Ldt_u16";
        if (ty->isI32()) return ".Ldt_i32";
        if (ty->isU32()) return ".Ldt_u32";
        if (ty->isU64()) return ".Ldt_u64";
        if (ty->isString()) return ".Ldt_cstr";
        if (ty->isPointer() || ty->isRc() || ty->isArc() || ty->isBox() || ty->isArena()) {
            return ".Ldt_ptr";
        }
        return ".Ldt_i64";
    };

    std::string mainSource = "unknown.sph";
    if (!module.getSourceFiles().empty()) {
        auto it1 = module.getSourceFiles().find(1);
        mainSource = (it1 != module.getSourceFiles().end())
            ? it1->second
            : module.getSourceFiles().begin()->second;
        for (char& c : mainSource) {
            if (c == '\\') c = '/';
        }
    }

    if (m_target.isWindows()) {
        m_out << ".section .debug_abbrev,\"dr\"\n";
    } else if (m_target.isMacOS()) {
        m_out << ".section __DWARF,__debug_abbrev,regular,debug\n";
    } else {
        m_out << ".section .debug_abbrev,\"\",@progbits\n";
    }
    m_out << ".Ldebug_abbrev0:\n";
    // Abbrev 1: DW_TAG_compile_unit (with optional DW_AT_stmt_list)
    m_out << "  .uleb128 1\n  .uleb128 0x11\n  .byte 1\n";
    m_out << "  .uleb128 0x13\n  .uleb128 0x05\n"; // DW_AT_language, DW_FORM_data2
    m_out << "  .uleb128 0x25\n  .uleb128 0x08\n"; // DW_AT_producer, DW_FORM_string
    m_out << "  .uleb128 0x03\n  .uleb128 0x08\n"; // DW_AT_name, DW_FORM_string
    m_out << "  .uleb128 0x11\n  .uleb128 0x01\n"; // DW_AT_low_pc, DW_FORM_addr
    m_out << "  .uleb128 0x12\n  .uleb128 0x07\n"; // DW_AT_high_pc, DW_FORM_data8
    if (m_emittedAnyLoc) {
        m_out << "  .uleb128 0x10\n  .uleb128 0x17\n"; // DW_AT_stmt_list, DW_FORM_sec_offset
    }
    m_out << "  .byte 0, 0\n";

    // Abbrev 2: DW_TAG_base_type
    m_out << "  .uleb128 2\n  .uleb128 0x24\n  .byte 0\n";
    m_out << "  .uleb128 0x03\n  .uleb128 0x08\n"; // DW_AT_name
    m_out << "  .uleb128 0x3e\n  .uleb128 0x0b\n"; // DW_AT_encoding, DW_FORM_data1
    m_out << "  .uleb128 0x0b\n  .uleb128 0x0b\n"; // DW_AT_byte_size, DW_FORM_data1
    m_out << "  .byte 0, 0\n";

    // Abbrev 3: DW_TAG_pointer_type (void*)
    m_out << "  .uleb128 3\n  .uleb128 0x0f\n  .byte 0\n";
    m_out << "  .uleb128 0x0b\n  .uleb128 0x0b\n"; // DW_AT_byte_size
    m_out << "  .byte 0, 0\n";

    // Abbrev 4: DW_TAG_pointer_type (typed, e.g. char*)
    m_out << "  .uleb128 4\n  .uleb128 0x0f\n  .byte 0\n";
    m_out << "  .uleb128 0x0b\n  .uleb128 0x0b\n"; // DW_AT_byte_size
    m_out << "  .uleb128 0x49\n  .uleb128 0x13\n"; // DW_AT_type, DW_FORM_ref4
    m_out << "  .byte 0, 0\n";

    // Abbrev 5: DW_TAG_subprogram (has return type + children)
    m_out << "  .uleb128 5\n  .uleb128 0x2e\n  .byte 1\n";
    m_out << "  .uleb128 0x03\n  .uleb128 0x08\n"; // DW_AT_name
    m_out << "  .uleb128 0x3a\n  .uleb128 0x06\n"; // DW_AT_decl_file, DW_FORM_data4
    m_out << "  .uleb128 0x3b\n  .uleb128 0x06\n"; // DW_AT_decl_line, DW_FORM_data4
    m_out << "  .uleb128 0x49\n  .uleb128 0x13\n"; // DW_AT_type, DW_FORM_ref4
    m_out << "  .uleb128 0x11\n  .uleb128 0x01\n"; // DW_AT_low_pc, DW_FORM_addr
    m_out << "  .uleb128 0x12\n  .uleb128 0x07\n"; // DW_AT_high_pc, DW_FORM_data8
    m_out << "  .uleb128 0x40\n  .uleb128 0x18\n"; // DW_AT_frame_base, DW_FORM_exprloc
    m_out << "  .uleb128 0x3f\n  .uleb128 0x0c\n"; // DW_AT_external, DW_FORM_flag
    m_out << "  .byte 0, 0\n";

    // Abbrev 6: DW_TAG_subprogram (void + children)
    m_out << "  .uleb128 6\n  .uleb128 0x2e\n  .byte 1\n";
    m_out << "  .uleb128 0x03\n  .uleb128 0x08\n"; // DW_AT_name
    m_out << "  .uleb128 0x3a\n  .uleb128 0x06\n"; // DW_AT_decl_file
    m_out << "  .uleb128 0x3b\n  .uleb128 0x06\n"; // DW_AT_decl_line
    m_out << "  .uleb128 0x11\n  .uleb128 0x01\n"; // DW_AT_low_pc
    m_out << "  .uleb128 0x12\n  .uleb128 0x07\n"; // DW_AT_high_pc
    m_out << "  .uleb128 0x40\n  .uleb128 0x18\n"; // DW_AT_frame_base
    m_out << "  .uleb128 0x3f\n  .uleb128 0x0c\n"; // DW_AT_external
    m_out << "  .byte 0, 0\n";

    // Abbrev 7: DW_TAG_formal_parameter
    m_out << "  .uleb128 7\n  .uleb128 0x05\n  .byte 0\n";
    m_out << "  .uleb128 0x03\n  .uleb128 0x08\n"; // DW_AT_name
    m_out << "  .uleb128 0x3a\n  .uleb128 0x06\n"; // DW_AT_decl_file
    m_out << "  .uleb128 0x3b\n  .uleb128 0x06\n"; // DW_AT_decl_line
    m_out << "  .uleb128 0x49\n  .uleb128 0x13\n"; // DW_AT_type
    m_out << "  .uleb128 0x02\n  .uleb128 0x18\n"; // DW_AT_location, DW_FORM_exprloc
    m_out << "  .byte 0, 0\n";

    // Abbrev 8: DW_TAG_variable
    m_out << "  .uleb128 8\n  .uleb128 0x34\n  .byte 0\n";
    m_out << "  .uleb128 0x03\n  .uleb128 0x08\n"; // DW_AT_name
    m_out << "  .uleb128 0x3a\n  .uleb128 0x06\n"; // DW_AT_decl_file
    m_out << "  .uleb128 0x3b\n  .uleb128 0x06\n"; // DW_AT_decl_line
    m_out << "  .uleb128 0x49\n  .uleb128 0x13\n"; // DW_AT_type
    m_out << "  .uleb128 0x02\n  .uleb128 0x18\n"; // DW_AT_location, DW_FORM_exprloc
    m_out << "  .byte 0, 0\n";
    m_out << "  .byte 0\n";

    if (m_target.isWindows()) {
        m_out << ".section .debug_info,\"dr\"\n";
    } else if (m_target.isMacOS()) {
        m_out << ".section __DWARF,__debug_info,regular,debug\n";
    } else {
        m_out << ".section .debug_info,\"\",@progbits\n";
    }
    m_out << ".Ldebug_info0:\n";
    m_out << "  .long .Ldebug_info_end - .Ldebug_info_start\n";
    m_out << ".Ldebug_info_start:\n";
    m_out << "  .short 4\n";
    emitSecOffset(".Ldebug_abbrev0");
    m_out << "  .byte 8\n";

    // CU DIE
    m_out << "  .uleb128 1\n";
    m_out << "  .short 0x000c\n";
    emitEscapedAsciz("SantientPHP Compiler (sphc)");
    emitEscapedAsciz(mainSource);
    m_out << "  .quad .Ldebug_text_begin\n";
    m_out << "  .quad .Ldebug_text_end - .Ldebug_text_begin\n";
    if (m_emittedAnyLoc) {
        emitSecOffset(".debug_line");
    }

    auto emitBaseType = [&](const char* lbl, const char* name, int encoding, int size) {
        m_out << lbl << ":\n  .uleb128 2\n";
        emitEscapedAsciz(name);
        m_out << "  .byte " << encoding << "\n  .byte " << size << "\n";
    };
    emitBaseType(".Ldt_i64", "i64", 5, 8);
    emitBaseType(".Ldt_i32", "i32", 5, 4);
    emitBaseType(".Ldt_i16", "i16", 5, 2);
    emitBaseType(".Ldt_i8",  "i8",  5, 1);
    emitBaseType(".Ldt_u64", "u64", 7, 8);
    emitBaseType(".Ldt_u32", "u32", 7, 4);
    emitBaseType(".Ldt_u16", "u16", 7, 2);
    emitBaseType(".Ldt_u8",  "u8",  7, 1);
    emitBaseType(".Ldt_bool", "bool", 2, 1);
    emitBaseType(".Ldt_f64", "f64", 4, 8);
    emitBaseType(".Ldt_f32", "f32", 4, 4);
    emitBaseType(".Ldt_char", "char", 6, 1);
    m_out << ".Ldt_ptr:\n  .uleb128 3\n  .byte 8\n";
    m_out << ".Ldt_cstr:\n  .uleb128 4\n  .byte 8\n  .long .Ldt_char - .Ldebug_info0\n";

    for (const auto& df : m_debugFunctions) {
        bool hasRet = df.returnType && !df.returnType->isVoid();
        m_out << "  .uleb128 " << (hasRet ? 5 : 6) << "\n";
        emitEscapedAsciz(df.name);
        m_out << "  .long " << df.declFile << "\n";
        m_out << "  .long " << df.declLine << "\n";
        if (hasRet) {
            m_out << "  .long " << getDwarfTypeLabel(df.returnType) << " - .Ldebug_info0\n";
        }
        m_out << "  .quad " << df.name << "\n";
        m_out << "  .quad " << df.endLabel << " - " << df.name << "\n";
        // DW_AT_frame_base: DW_OP_reg6 (rbp)
        m_out << "  .uleb128 1\n  .byte 0x56\n";
        m_out << "  .byte 1\n";

        for (const auto& dv : df.vars) {
            m_out << "  .uleb128 " << (dv.isParam ? 7 : 8) << "\n";
            emitEscapedAsciz(dv.name);
            m_out << "  .long " << dv.declFile << "\n";
            m_out << "  .long " << dv.declLine << "\n";
            m_out << "  .long " << getDwarfTypeLabel(dv.type) << " - .Ldebug_info0\n";

            std::vector<uint8_t> locExpr;
            if (dv.inReg && dv.dwarfReg >= 0 && dv.dwarfReg < 32) {
                locExpr.push_back(static_cast<uint8_t>(0x50 + dv.dwarfReg));
            } else {
                locExpr.push_back(0x76); // DW_OP_breg6 (rbp + sleb128)
                emitSlebExprBytes(-static_cast<int64_t>(dv.frameOffset), locExpr);
            }
            m_out << "  .uleb128 " << locExpr.size() << "\n";
            for (uint8_t b : locExpr) {
                m_out << "  .byte " << static_cast<int>(b) << "\n";
            }
        }
        m_out << "  .byte 0\n"; // end subprogram children
    }

    m_out << "  .byte 0\n"; // end CU children
    m_out << ".Ldebug_info_end:\n";
}

} // namespace sph

