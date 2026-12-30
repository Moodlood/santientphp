#include "ConstantFoldingPass.hpp"
#include <cmath>
#include <cstdint>
#include <limits>

namespace sph {

namespace {

int64_t wrapIntResult(uint64_t raw, const std::shared_ptr<Type>& ty) {
    if (ty) {
        if (ty->isU8()) return static_cast<int64_t>(static_cast<uint8_t>(raw));
        if (ty->isU16()) return static_cast<int64_t>(static_cast<uint16_t>(raw));
        if (ty->isU32()) return static_cast<int64_t>(static_cast<uint32_t>(raw));
        if (ty->isI32() || ty->isEnum()) {
            return static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(raw)));
        }
    }
    return static_cast<int64_t>(raw);
}

uint64_t maskUnsignedOperand(uint64_t raw, const std::shared_ptr<Type>& ty) {
    if (ty) {
        if (ty->isU8()) return raw & 0xFFULL;
        if (ty->isU16()) return raw & 0xFFFFULL;
        if (ty->isU32()) return raw & 0xFFFFFFFFULL;
    }
    return raw;
}

} // namespace

std::shared_ptr<IRValue> ConstantFoldingPass::foldBinary(const BinaryInst& bin) {
    auto lhs = bin.getLhs();
    auto rhs = bin.getRhs();
    if (!lhs || !rhs) return nullptr;

    // Integer constant folding (overflow-safe unsigned arithmetic + INT_MIN/-1 guard)
    if (auto cLhs = dynamic_cast<const ConstantInt*>(lhs.get())) {
        if (auto cRhs = dynamic_cast<const ConstantInt*>(rhs.get())) {
            int64_t a = cLhs->getValue();
            int64_t b = cRhs->getValue();
            uint64_t ua = static_cast<uint64_t>(a);
            uint64_t ub = static_cast<uint64_t>(b);
            const auto& resTy = bin.getType();
            const auto& lhsTy = lhs->getType();
            bool isUnsignedOp = (lhsTy && lhsTy->isUnsignedInteger()) ||
                                (resTy && resTy->isUnsignedInteger());
            uint64_t uMaskedA = maskUnsignedOperand(ua, lhsTy ? lhsTy : resTy);
            uint64_t uMaskedB = maskUnsignedOperand(ub, lhsTy ? lhsTy : resTy);

            switch (bin.getOpcode()) {
                case IROpcode::Add: return ConstantInt::get(wrapIntResult(ua + ub, resTy), resTy);
                case IROpcode::Sub: return ConstantInt::get(wrapIntResult(ua - ub, resTy), resTy);
                case IROpcode::Mul: return ConstantInt::get(wrapIntResult(ua * ub, resTy), resTy);
                case IROpcode::Div:
                    if (isUnsignedOp) {
                        if (uMaskedB == 0) break;
                        return ConstantInt::get(wrapIntResult(uMaskedA / uMaskedB, resTy), resTy);
                    }
                    if (b == 0) break;
                    if (resTy && resTy->isI32()) {
                        int32_t a32 = static_cast<int32_t>(a);
                        int32_t b32 = static_cast<int32_t>(b);
                        if (a32 == std::numeric_limits<int32_t>::min() && b32 == -1) break;
                        return ConstantInt::get(static_cast<int64_t>(a32 / b32), resTy);
                    }
                    if (a == std::numeric_limits<int64_t>::min() && b == -1) break;
                    return ConstantInt::get(a / b, resTy);
                case IROpcode::Mod:
                    if (isUnsignedOp) {
                        if (uMaskedB == 0) break;
                        return ConstantInt::get(wrapIntResult(uMaskedA % uMaskedB, resTy), resTy);
                    }
                    if (b == 0) break;
                    if (resTy && resTy->isI32()) {
                        int32_t a32 = static_cast<int32_t>(a);
                        int32_t b32 = static_cast<int32_t>(b);
                        if (a32 == std::numeric_limits<int32_t>::min() && b32 == -1) break;
                        return ConstantInt::get(static_cast<int64_t>(a32 % b32), resTy);
                    }
                    if (a == std::numeric_limits<int64_t>::min() && b == -1) break;
                    return ConstantInt::get(a % b, resTy);
                case IROpcode::BitwiseAnd: return ConstantInt::get(wrapIntResult(ua & ub, resTy), resTy);
                case IROpcode::BitwiseOr:  return ConstantInt::get(wrapIntResult(ua | ub, resTy), resTy);
                case IROpcode::BitwiseXor: return ConstantInt::get(wrapIntResult(ua ^ ub, resTy), resTy);
                case IROpcode::ShiftLeft: {
                    unsigned sh = (resTy && (resTy->isI32() || resTy->isU32() || resTy->isU16() || resTy->isU8()))
                        ? (static_cast<unsigned>(b) & 31U) : (static_cast<unsigned>(b) & 63U);
                    return ConstantInt::get(wrapIntResult(ua << sh, resTy), resTy);
                }
                case IROpcode::ShiftRight: {
                    if (isUnsignedOp) {
                        unsigned sh = (resTy && (resTy->isU32() || resTy->isU16() || resTy->isU8()))
                            ? (static_cast<unsigned>(b) & 31U) : (static_cast<unsigned>(b) & 63U);
                        return ConstantInt::get(wrapIntResult(uMaskedA >> sh, resTy), resTy);
                    }
                    if (resTy && resTy->isI32()) {
                        unsigned sh = static_cast<unsigned>(b) & 31U;
                        return ConstantInt::get(static_cast<int64_t>(static_cast<int32_t>(a) >> sh), resTy);
                    }
                    return ConstantInt::get(a >> (b & 63), resTy);
                }

                case IROpcode::Equal:
                    if (lhsTy && lhsTy->isUnsignedInteger()) return ConstantBool::get(uMaskedA == uMaskedB);
                    if (lhsTy && (lhsTy->isI32() || lhsTy->isEnum())) return ConstantBool::get(static_cast<int32_t>(a) == static_cast<int32_t>(b));
                    return ConstantBool::get(a == b);
                case IROpcode::NotEqual:
                    if (lhsTy && lhsTy->isUnsignedInteger()) return ConstantBool::get(uMaskedA != uMaskedB);
                    if (lhsTy && (lhsTy->isI32() || lhsTy->isEnum())) return ConstantBool::get(static_cast<int32_t>(a) != static_cast<int32_t>(b));
                    return ConstantBool::get(a != b);
                case IROpcode::Less:
                    if (lhsTy && lhsTy->isUnsignedInteger()) return ConstantBool::get(uMaskedA < uMaskedB);
                    if (lhsTy && (lhsTy->isI32() || lhsTy->isEnum())) return ConstantBool::get(static_cast<int32_t>(a) < static_cast<int32_t>(b));
                    return ConstantBool::get(a < b);
                case IROpcode::LessEqual:
                    if (lhsTy && lhsTy->isUnsignedInteger()) return ConstantBool::get(uMaskedA <= uMaskedB);
                    if (lhsTy && (lhsTy->isI32() || lhsTy->isEnum())) return ConstantBool::get(static_cast<int32_t>(a) <= static_cast<int32_t>(b));
                    return ConstantBool::get(a <= b);
                case IROpcode::Greater:
                    if (lhsTy && lhsTy->isUnsignedInteger()) return ConstantBool::get(uMaskedA > uMaskedB);
                    if (lhsTy && (lhsTy->isI32() || lhsTy->isEnum())) return ConstantBool::get(static_cast<int32_t>(a) > static_cast<int32_t>(b));
                    return ConstantBool::get(a > b);
                case IROpcode::GreaterEqual:
                    if (lhsTy && lhsTy->isUnsignedInteger()) return ConstantBool::get(uMaskedA >= uMaskedB);
                    if (lhsTy && (lhsTy->isI32() || lhsTy->isEnum())) return ConstantBool::get(static_cast<int32_t>(a) >= static_cast<int32_t>(b));
                    return ConstantBool::get(a >= b);

                case IROpcode::LogicalAnd:   return ConstantBool::get((a != 0) && (b != 0));
                case IROpcode::LogicalOr:    return ConstantBool::get((a != 0) || (b != 0));

                default:
                    break;
            }
        }
    }

    // Floating point constant folding
    if (auto cLhs = dynamic_cast<const ConstantFloat*>(lhs.get())) {
        if (auto cRhs = dynamic_cast<const ConstantFloat*>(rhs.get())) {
            double a = cLhs->getValue();
            double b = cRhs->getValue();

            switch (bin.getOpcode()) {
                case IROpcode::Add: return ConstantFloat::get(a + b, bin.getType());
                case IROpcode::Sub: return ConstantFloat::get(a - b, bin.getType());
                case IROpcode::Mul: return ConstantFloat::get(a * b, bin.getType());
                case IROpcode::Div:
                    if (b != 0.0) return ConstantFloat::get(a / b, bin.getType());
                    break;

                case IROpcode::Equal:        return ConstantBool::get(a == b);
                case IROpcode::NotEqual:     return ConstantBool::get(a != b);
                case IROpcode::Less:         return ConstantBool::get(a < b);
                case IROpcode::LessEqual:    return ConstantBool::get(a <= b);
                case IROpcode::Greater:      return ConstantBool::get(a > b);
                case IROpcode::GreaterEqual: return ConstantBool::get(a >= b);

                default:
                    break;
            }
        }
    }

    // Boolean constant folding
    if (auto cLhs = dynamic_cast<const ConstantBool*>(lhs.get())) {
        if (auto cRhs = dynamic_cast<const ConstantBool*>(rhs.get())) {
            bool a = cLhs->getValue();
            bool b = cRhs->getValue();

            switch (bin.getOpcode()) {
                case IROpcode::Equal:        return ConstantBool::get(a == b);
                case IROpcode::NotEqual:     return ConstantBool::get(a != b);
                case IROpcode::LogicalAnd:   return ConstantBool::get(a && b);
                case IROpcode::LogicalOr:    return ConstantBool::get(a || b);
                default:
                    break;
            }
        }
    }

    return nullptr;
}

std::shared_ptr<IRValue> ConstantFoldingPass::foldUnary(const UnaryInst& un) {
    auto op = un.getOperand();
    if (!op) return nullptr;

    if (auto cInt = dynamic_cast<const ConstantInt*>(op.get())) {
        int64_t val = cInt->getValue();
        switch (un.getOpcode()) {
            case IROpcode::Negate:
                return ConstantInt::get(wrapIntResult(0ULL - static_cast<uint64_t>(val), un.getType()), un.getType());
            case IROpcode::LogicalNot: return ConstantBool::get(val == 0);
            case IROpcode::BitwiseNot:
                return ConstantInt::get(wrapIntResult(~static_cast<uint64_t>(val), un.getType()), un.getType());
            default: break;
        }
    } else if (auto cFloat = dynamic_cast<const ConstantFloat*>(op.get())) {
        double val = cFloat->getValue();
        if (un.getOpcode() == IROpcode::Negate) {
            return ConstantFloat::get(-val, un.getType());
        }
    } else if (auto cBool = dynamic_cast<const ConstantBool*>(op.get())) {
        bool val = cBool->getValue();
        if (un.getOpcode() == IROpcode::LogicalNot) {
            return ConstantBool::get(!val);
        }
    }

    return nullptr;
}

std::shared_ptr<IRValue> ConstantFoldingPass::foldCast(const CastInst& cast) {
    auto op = cast.getOperand();
    if (!op) return nullptr;

    if (auto cInt = dynamic_cast<const ConstantInt*>(op.get())) {
        int64_t val = cInt->getValue();
        if (cast.getType()->isInteger()) {
            return ConstantInt::get(wrapIntResult(static_cast<uint64_t>(val), cast.getType()), cast.getType());
        }
        if (cast.getType()->isFloatingPoint()) {
            if (op->getType() && op->getType()->isUnsignedInteger()) {
                uint64_t uval = maskUnsignedOperand(static_cast<uint64_t>(val), op->getType());
                return ConstantFloat::get(static_cast<double>(uval), cast.getType());
            }
            return ConstantFloat::get(static_cast<double>(val), cast.getType());
        }
        if (cast.getType()->isBoolean()) {
            return ConstantBool::get(val != 0);
        }
    } else if (auto cFloat = dynamic_cast<const ConstantFloat*>(op.get())) {
        double val = cFloat->getValue();
        if (cast.getType()->isInteger()) {
            if (!std::isfinite(val)) return nullptr;
            if (cast.getType()->isUnsignedInteger()) {
                if (val < 0.0 || val >= 18446744073709551616.0) return nullptr;
                return ConstantInt::get(wrapIntResult(static_cast<uint64_t>(val), cast.getType()), cast.getType());
            }
            if (val < -9223372036854775808.0 || val >= 9223372036854775808.0) return nullptr;
            return ConstantInt::get(wrapIntResult(static_cast<uint64_t>(static_cast<int64_t>(val)), cast.getType()), cast.getType());
        }
        if (cast.getType()->isFloatingPoint()) {
            return ConstantFloat::get(val, cast.getType());
        }
    } else if (auto cBool = dynamic_cast<const ConstantBool*>(op.get())) {
        bool val = cBool->getValue();
        if (cast.getType()->isInteger()) {
            return ConstantInt::get(val ? 1 : 0, cast.getType());
        }
        if (cast.getType()->isBoolean()) {
            return ConstantBool::get(val);
        }
    }

    return nullptr;
}

bool ConstantFoldingPass::runOnFunction(IRFunction& fn) {
    bool changed = false;

    for (auto& bb : fn.getBlocks()) {
        auto& instructions = bb->getInstructions();
        for (size_t i = 0; i < instructions.size(); ++i) {
            auto& inst = instructions[i];
            std::shared_ptr<IRValue> folded = nullptr;

            if (inst->getOpcode() == IROpcode::CondBr) {
                auto condBr = std::static_pointer_cast<CondBranchInst>(inst);
                IRBasicBlock* taken = nullptr;
                IRBasicBlock* untaken = nullptr;
                if (auto cBool = dynamic_cast<const ConstantBool*>(condBr->getCondition().get())) {
                    taken = cBool->getValue() ? condBr->getTrueTarget() : condBr->getFalseTarget();
                    untaken = cBool->getValue() ? condBr->getFalseTarget() : condBr->getTrueTarget();
                } else if (auto cInt = dynamic_cast<const ConstantInt*>(condBr->getCondition().get())) {
                    taken = (cInt->getValue() != 0) ? condBr->getTrueTarget() : condBr->getFalseTarget();
                    untaken = (cInt->getValue() != 0) ? condBr->getFalseTarget() : condBr->getTrueTarget();
                }
                if (taken) {
                    if (untaken && untaken != taken) {
                        for (auto& uInst : untaken->getInstructions()) {
                            if (uInst && uInst->getOpcode() == IROpcode::Phi) {
                                static_cast<PhiInst*>(uInst.get())->removeIncoming(bb.get());
                            } else {
                                break;
                            }
                        }
                    }
                    bb->replaceInstruction(i, std::make_shared<BranchInst>(taken));
                    changed = true;
                    continue;
                }
            } else if (inst->getOpcode() == IROpcode::Cast) {
                folded = foldCast(*std::static_pointer_cast<CastInst>(inst));
            } else if (inst->getOpcode() == IROpcode::Negate ||
                       inst->getOpcode() == IROpcode::LogicalNot ||
                       inst->getOpcode() == IROpcode::BitwiseNot) {
                folded = foldUnary(*std::static_pointer_cast<UnaryInst>(inst));
            } else if (inst->getOpcode() >= IROpcode::Add && inst->getOpcode() <= IROpcode::ShiftRight) {
                folded = foldBinary(*std::static_pointer_cast<BinaryInst>(inst));
            }

            if (folded) {
                const IRValue* targetValue = inst.get();
                // Replace all uses across all basic blocks in the function
                for (auto& otherBb : fn.getBlocks()) {
                    for (auto& otherInst : otherBb->getInstructions()) {
                        if (otherInst.get() != targetValue) {
                            replaceOperandInInstruction(*otherInst, targetValue, folded);
                        }
                    }
                }
                changed = true;
            }
        }
    }

    return changed;
}

} // namespace sph

