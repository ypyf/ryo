#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ryo::compiler {

class BigInt {
public:
    BigInt();
    explicit BigInt(std::int64_t value);

    static std::optional<BigInt> parse(std::string_view literal);

    [[nodiscard]] bool is_negative() const;
    [[nodiscard]] bool is_zero() const;
    [[nodiscard]] bool is_nonnegative() const;
    [[nodiscard]] std::string decimal() const;
    [[nodiscard]] std::size_t bit_width() const;
    [[nodiscard]] std::optional<unsigned> to_unsigned_bounded(unsigned limit) const;
    [[nodiscard]] std::optional<std::uint64_t> to_uint64() const;
    [[nodiscard]] bool fits_signed(unsigned bits) const;
    [[nodiscard]] bool fits_unsigned(unsigned bits) const;
    [[nodiscard]] BigInt truncate(unsigned bits, bool signed_result = false) const;
    [[nodiscard]] std::vector<std::uint64_t> words(unsigned bits) const;
    [[nodiscard]] BigInt arithmetic_shift_right(unsigned count) const;
    [[nodiscard]] BigInt left_shift(unsigned count) const;

    friend BigInt operator+(const BigInt &, const BigInt &);
    friend BigInt operator-(const BigInt &, const BigInt &);
    friend BigInt operator*(const BigInt &, const BigInt &);
    friend BigInt operator/(const BigInt &, const BigInt &);
    friend BigInt operator%(const BigInt &, const BigInt &);
    friend BigInt operator&(const BigInt &, const BigInt &);
    friend BigInt operator|(const BigInt &, const BigInt &);
    friend BigInt operator^(const BigInt &, const BigInt &);
    friend BigInt operator-(const BigInt &);
    friend BigInt operator~(const BigInt &);
    friend bool operator==(const BigInt &, const BigInt &);
    friend bool operator!=(const BigInt &, const BigInt &);
    friend bool operator<(const BigInt &, const BigInt &);
    friend bool operator<=(const BigInt &, const BigInt &);
    friend bool operator>(const BigInt &, const BigInt &);
    friend bool operator>=(const BigInt &, const BigInt &);

private:
    struct Impl;
    explicit BigInt(std::shared_ptr<const Impl> value);
    std::shared_ptr<const Impl> value_;
};

} // namespace ryo::compiler
