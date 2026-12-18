#pragma once

#include "Pass.hpp"
#include <string_view>

namespace sph {

/**
 * Scalar Replacement of Aggregates (SROA) pass.
 * Splits non-escaping entry-block struct AllocaInsts whose uses are strictly
 * field loads and stores into independent per-field scalar AllocaInsts so
 * Mem2RegPass can promote them into SSA registers.
 */
class SROAPass : public FunctionPass {
public:
    [[nodiscard]] std::string_view getName() const noexcept override {
        return "SROAPass";
    }

    bool runOnFunction(IRFunction& function) override;
};

} // namespace sph
