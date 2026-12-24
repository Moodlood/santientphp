#pragma once

#include "Pass.hpp"

namespace sph {

// Eliminates locally redundant Rc/Arc retain-release pairs and null retain/release ops.
class ArcRcElisionPass : public FunctionPass {
public:
    [[nodiscard]] std::string_view getName() const noexcept override {
        return "ArcRcElisionPass";
    }

    bool runOnFunction(IRFunction& fn) override;
};

} // namespace sph

