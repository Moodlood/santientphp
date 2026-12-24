#pragma once

#include "Pass.hpp"

namespace sph {

// Dominator-tree scoped Global Value Numbering (GVN) across basic blocks.
class GVNPass : public FunctionPass {
public:
    [[nodiscard]] std::string_view getName() const noexcept override {
        return "GVNPass";
    }

    bool runOnFunction(IRFunction& fn) override;
};

} // namespace sph

