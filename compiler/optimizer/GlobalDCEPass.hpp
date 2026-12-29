#pragma once

#include "Pass.hpp"

namespace sph {

/**
 * Global dead-code elimination for executable IRModules.
 * Prunes unreachable internal/imported functions once `main` is present,
 * preserving functions reachable via direct calls, ConstantGlobal address-taken
 * operands, or module vtables.
 */
class GlobalDCEPass : public ModulePass {
public:
    [[nodiscard]] std::string_view getName() const noexcept override { return "GlobalDCE"; }
    bool runOnModule(IRModule& module) override;
};

} // namespace sph

