#include "GVNPass.hpp"
#include "Dominance.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace sph {

namespace {

struct ExprKey {
    IROpcode op;
    const Type* ty;
    uint32_t vn0;
    uint32_t vn1;
    int64_t extra;

    bool operator==(const ExprKey& o) const noexcept {
        if (op != o.op || vn0 != o.vn0 || vn1 != o.vn1 || extra != o.extra) return false;
        if (ty == o.ty) return true;
        if (!ty || !o.ty) return false;
        return ty->isEqual(*o.ty);
    }
};

struct ExprKeyHash {
    size_t operator()(const ExprKey& k) const noexcept {
        size_t h = static_cast<size_t>(k.op) * 1099511628211ULL;
        size_t tk = k.ty ? static_cast<size_t>(k.ty->getKind()) : 999ULL;
        h ^= tk + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= (static_cast<size_t>(k.vn0) << 32) | k.vn1;
        h ^= static_cast<size_t>(k.extra) * 0x517cc1b727220a95ULL;
        return h;
    }
};

bool isCommutativeOp(IROpcode op) noexcept {
    switch (op) {
        case IROpcode::Add:
        case IROpcode::Mul:
        case IROpcode::BitwiseAnd:
        case IROpcode::BitwiseOr:
        case IROpcode::BitwiseXor:
        case IROpcode::Equal:
        case IROpcode::NotEqual:
            return true;
        default:
            return false;
    }
}

class GVNContext {
public:
    explicit GVNContext(IRFunction& fn, const DominatorTree& dt)
        : m_fn(fn), m_dt(dt) {}

    bool run() {
        IRBasicBlock* entry = m_fn.getEntryBlock();
        if (!entry) return false;
        visitBlock(entry);
        return m_changed;
    }

private:
    uint32_t getValueNumber(const IRValue* val) {
        if (!val) return 0;
        auto it = m_valNums.find(val);
        if (it != m_valNums.end()) return it->second;

        if (val->isConstant()) {
            if (const auto* ci = dynamic_cast<const ConstantInt*>(val)) {
                size_t tk = ci->getType() ? static_cast<size_t>(ci->getType()->getKind()) : 999ULL;
                auto key = std::make_pair(tk, ci->getValue());
                auto cit = m_constIntNums.find(key);
                if (cit != m_constIntNums.end()) {
                    m_valNums[val] = cit->second;
                    return cit->second;
                }
                uint32_t vn = m_nextVN++;
                m_constIntNums[key] = vn;
                m_valNums[val] = vn;
                return vn;
            }
            if (const auto* cf = dynamic_cast<const ConstantFloat*>(val)) {
                uint64_t bits = 0;
                double d = cf->getValue();
                std::memcpy(&bits, &d, sizeof(bits));
                size_t tk = cf->getType() ? static_cast<size_t>(cf->getType()->getKind()) : 999ULL;
                auto key = std::make_pair(tk, bits);
                auto cit = m_constFloatNums.find(key);
                if (cit != m_constFloatNums.end()) {
                    m_valNums[val] = cit->second;
                    return cit->second;
                }
                uint32_t vn = m_nextVN++;
                m_constFloatNums[key] = vn;
                m_valNums[val] = vn;
                return vn;
            }
            if (const auto* cb = dynamic_cast<const ConstantBool*>(val)) {
                size_t tk = cb->getType() ? static_cast<size_t>(cb->getType()->getKind()) : 999ULL;
                auto key = std::make_pair(tk, static_cast<int64_t>(cb->getValue() ? 1 : 0));
                auto cit = m_constIntNums.find(key);
                if (cit != m_constIntNums.end()) {
                    m_valNums[val] = cit->second;
                    return cit->second;
                }
                uint32_t vn = m_nextVN++;
                m_constIntNums[key] = vn;
                m_valNums[val] = vn;
                return vn;
            }
        }

        uint32_t vn = m_nextVN++;
        m_valNums[val] = vn;
        return vn;
    }

    static bool hasDynamicOperand(const IRInstruction& inst) {
        for (const IRValue* op : getInstructionOperands(inst)) {
            if (op && op->getType() && op->getType()->isDynamic()) {
                return true;
            }
        }
        return false;
    }

    void visitBlock(IRBasicBlock* bb) {
        if (!bb) return;
        std::vector<ExprKey> pushedKeys;

        auto& insts = bb->getInstructions();
        for (size_t i = 0; i < insts.size(); ++i) {
            auto inst = insts[i];
            if (!inst) continue;
            if ((inst->getType() && inst->getType()->isDynamic()) || hasDynamicOperand(*inst)) {
                getValueNumber(inst.get());
                continue;
            }

            IROpcode op = inst->getOpcode();
            ExprKey key{};
            bool eligible = false;

            if (op >= IROpcode::Add && op <= IROpcode::ShiftRight) {
                const auto& bin = static_cast<const BinaryInst&>(*inst);
                uint32_t lvn = getValueNumber(bin.getLhs().get());
                uint32_t rvn = getValueNumber(bin.getRhs().get());
                if (isCommutativeOp(op) && lvn > rvn) {
                    std::swap(lvn, rvn);
                }
                key = ExprKey{op, inst->getType().get(), lvn, rvn, 0};
                eligible = true;
            } else if (op == IROpcode::Negate || op == IROpcode::LogicalNot || op == IROpcode::BitwiseNot) {
                const auto& un = static_cast<const UnaryInst&>(*inst);
                key = ExprKey{op, inst->getType().get(), getValueNumber(un.getOperand().get()), 0, 0};
                eligible = true;
            } else if (op == IROpcode::Cast) {
                const auto& cast = static_cast<const CastInst&>(*inst);
                key = ExprKey{op, inst->getType().get(), getValueNumber(cast.getOperand().get()), 0, 0};
                eligible = true;
            } else if (op == IROpcode::GetFieldPtr) {
                const auto& gfp = static_cast<const GetFieldPtrInst&>(*inst);
                key = ExprKey{op, inst->getType().get(), getValueNumber(gfp.getBasePtr().get()),
                              static_cast<uint32_t>(gfp.getFieldIndex()),
                              static_cast<int64_t>(gfp.getByteOffset())};
                eligible = true;
            } else if (op == IROpcode::GetElementPtr) {
                const auto& gep = static_cast<const GetElementPtrInst&>(*inst);
                key = ExprKey{op, inst->getType().get(), getValueNumber(gep.getBasePtr().get()),
                              getValueNumber(gep.getIndex().get()),
                              static_cast<int64_t>(gep.getElementSize())};
                eligible = true;
            }

            if (!eligible) {
                getValueNumber(inst.get());
                continue;
            }

            auto eit = m_exprTable.find(key);
            if (eit != m_exprTable.end()) {
                m_valNums[inst.get()] = eit->second.first;
                if (m_fn.replaceAllUsesWith(inst.get(), eit->second.second)) {
                    m_changed = true;
                }
            } else {
                uint32_t vn = getValueNumber(inst.get());
                m_exprTable[key] = {vn, inst};
                pushedKeys.push_back(key);
            }
        }

        for (IRBasicBlock* child : m_dt.getChildren(bb)) {
            visitBlock(child);
        }

        for (const auto& k : pushedKeys) {
            m_exprTable.erase(k);
        }
    }

    IRFunction& m_fn;
    const DominatorTree& m_dt;
    uint32_t m_nextVN = 1;
    bool m_changed = false;
    std::unordered_map<const IRValue*, uint32_t> m_valNums;
    std::unordered_map<ExprKey, std::pair<uint32_t, std::shared_ptr<IRValue>>, ExprKeyHash> m_exprTable;

    struct ConstIntHash {
        size_t operator()(const std::pair<size_t, int64_t>& p) const noexcept {
            return std::hash<size_t>{}(p.first) ^ (std::hash<int64_t>{}(p.second) * 0x9e3779b97f4a7c15ULL);
        }
    };
    struct ConstFloatHash {
        size_t operator()(const std::pair<size_t, uint64_t>& p) const noexcept {
            return std::hash<size_t>{}(p.first) ^ (std::hash<uint64_t>{}(p.second) * 0x517cc1b727220a95ULL);
        }
    };
    std::unordered_map<std::pair<size_t, int64_t>, uint32_t, ConstIntHash> m_constIntNums;
    std::unordered_map<std::pair<size_t, uint64_t>, uint32_t, ConstFloatHash> m_constFloatNums;
};

} // namespace

bool GVNPass::runOnFunction(IRFunction& fn) {
    if (fn.getBlocks().empty()) return false;
    const DominatorTree& dt = getCachedDominatorTree(fn);
    GVNContext ctx(fn, dt);
    bool changed = ctx.run();
    if (changed) {
        fn.invalidateDefUse();
    }
    return changed;
}

} // namespace sph

