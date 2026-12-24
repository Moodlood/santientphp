#pragma once

#include "Pass.hpp"

namespace sph {

// Eliminates redundant runtime array/slice bounds checks proven safe by constant
// folding, dominating checks, or canonical positive induction variable guards.
class BoundsCheckEliminationPass : public FunctionPass {
public:
    [[nodiscard]] std::string_view getName() const noexcept override {
        return "BoundsCheckEliminationPass";
    }

    bool runOnFunction(IRFunction& fn) override;
};

} // namespace sph

