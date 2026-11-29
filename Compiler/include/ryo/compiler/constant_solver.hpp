#pragma once

#include <ryo/compiler/constant_expression.hpp>
#include <vector>

namespace ryo::compiler {

struct ConstantEquation {
    ConstantExpression left;
    ConstantExpression right;
    std::size_t origin = 0;
};

class ConstantSolver {
public:
    ConstantExpression variable();
    void equate(ConstantExpression left, ConstantExpression right, std::size_t origin);
    [[nodiscard]] ConstantExpression resolve(const ConstantExpression &expression) const;
    void solve();
    std::vector<ConstantEquation> unresolved;
    std::vector<std::size_t> conflicts;

private:
    std::uint32_t next_ = 0;
    ConstantBindings bindings_;
    std::vector<ConstantEquation> equations_;
};

} // namespace ryo::compiler
