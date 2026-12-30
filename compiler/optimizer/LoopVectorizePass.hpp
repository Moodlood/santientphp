#pragma once

#include "Pass.hpp"

namespace sph {

// Loop Vectorization pass (-O3): rewrites eligible contiguous 4-wide i32/f32
// reduction loops to use SIMD 128-bit vector lanes with scalar remainder cleanup.
class LoopVectorizePass : public FunctionPass {
public:
    [[nodiscard]] std::string_view getName() const noexcept override {
        return "LoopVectorizePass";
    }

    bool runOnFunction(IRFunction& fn) override;

private:
    size_t m_afId = 0;
    size_t m_vecId = 0;
};

} // namespace sph

