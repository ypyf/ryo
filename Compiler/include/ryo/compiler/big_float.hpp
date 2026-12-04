#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <ryo/compiler/big_int.hpp>
#include <ryo/compiler/scalar_operator.hpp>

namespace ryo::compiler {

// Exact rational values until materialization; thereafter an IEEE encoding.
// Host floating-point arithmetic never participates in source evaluation.
class BigFloat {
public:
    BigFloat();
    explicit BigFloat(const BigInt &integer);
    static std::optional<BigFloat> parse(std::string_view spelling);
    [[nodiscard]] unsigned format() const;
    [[nodiscard]] BigFloat rounded(unsigned bits) const;
    [[nodiscard]] bool infinite() const;
    [[nodiscard]] static bool integer_is_exactly_representable(const BigInt &value, unsigned bits);
    [[nodiscard]] std::optional<BigInt> integer() const;
    [[nodiscard]] BigFloat negated() const;
    [[nodiscard]] std::optional<BigFloat> arithmetic(ScalarOperator op, const BigFloat &rhs) const;
    [[nodiscard]] std::optional<int> compare(const BigFloat &rhs) const;
    [[nodiscard]] std::vector<std::uint64_t> words() const;
    [[nodiscard]] std::string canonical() const;
    bool operator==(const BigFloat &rhs) const;
private:
    struct Impl;
    explicit BigFloat(std::shared_ptr<const Impl> value);
    std::shared_ptr<const Impl> value_;
};

} // namespace ryo::compiler
