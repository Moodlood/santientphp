#pragma once

#include "Pass.hpp"

namespace sph {

// Optimizes string slice concatenation chains via sph_string_concat_n and converts
// unaliased loop-carried `s = s . suffix` appends into sph_string_append_len.
class StringConcatOptPass : public FunctionPass {
public:
    [[nodiscard]] std::string_view getName() const noexcept override {
        return "StringConcatOptPass";
    }

    bool runOnFunction(IRFunction& fn) override;
};

} // namespace sph

