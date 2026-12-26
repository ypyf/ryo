#include <ryo/compiler/big_int.hpp>

#include <gmpxx.h>

#include <algorithm>
#include <limits>
#include <utility>

namespace ryo::compiler {

struct BigInt::Impl {
    mpz_class value;
};

BigInt::BigInt()
    : value_(std::make_shared<Impl>())
{
}

BigInt::BigInt(std::int64_t value)
{
    auto stored = std::make_shared<Impl>();
    const auto text = std::to_string(value);
    stored->value.set_str(text, 10);
    value_ = std::move(stored);
}

BigInt::BigInt(std::shared_ptr<const Impl> value)
    : value_(std::move(value))
{
}

std::optional<BigInt> BigInt::parse(std::string_view literal)
{
    const auto base = literal.starts_with("0x") ? 16 : literal.starts_with("0b") ? 2 : 10;
    const auto digits = literal.substr(base == 10 ? 0 : 2);
    if (digits.empty() || digits.size() > std::numeric_limits<std::size_t>::max() - 1)
        return std::nullopt;
    std::string text { digits };
    text.erase(std::remove(text.begin(), text.end(), '_'), text.end());
    if (text.empty())
        return std::nullopt;
    mpz_class parsed;
    if (parsed.set_str(text, base) != 0)
        return std::nullopt;
    return BigInt(std::make_shared<Impl>(Impl { std::move(parsed) }));
}

bool BigInt::is_negative() const { return value_->value < 0; }

bool BigInt::is_zero() const { return value_->value == 0; }

bool BigInt::is_nonnegative() const { return value_->value >= 0; }

std::string BigInt::decimal() const { return value_->value.get_str(10); }

std::size_t BigInt::bit_width() const { return mpz_sizeinbase(value_->value.get_mpz_t(), 2); }

std::optional<unsigned> BigInt::to_unsigned_bounded(unsigned limit) const
{
    if (is_negative() || value_->value > limit)
        return std::nullopt;
    return value_->value.get_ui();
}

std::optional<std::uint64_t> BigInt::to_uint64() const
{
    if (is_negative() || mpz_sizeinbase(value_->value.get_mpz_t(), 2) > 64)
        return std::nullopt;
    std::uint64_t result = 0;
    mpz_export(&result, nullptr, -1, sizeof(result), 0, 0, value_->value.get_mpz_t());
    return result;
}

bool BigInt::fits_signed(unsigned bits) const
{
    if (bits == 0)
        return false;
    const mpz_class limit = mpz_class(1) << (bits - 1);
    return value_->value >= -limit && value_->value < limit;
}

bool BigInt::fits_unsigned(unsigned bits) const
{
    if (bits == 0 || is_negative())
        return false;
    const mpz_class limit = mpz_class(1) << bits;
    return value_->value < limit;
}

BigInt BigInt::truncate(unsigned bits, bool signed_result) const
{
    if (bits == 0)
        return BigInt(0);
    const mpz_class modulus = mpz_class(1) << bits;
    mpz_class result = value_->value % modulus;
    if (result < 0)
        result += modulus;
    if (signed_result && mpz_tstbit(result.get_mpz_t(), bits - 1) != 0)
        result -= modulus;
    return BigInt(std::make_shared<Impl>(Impl { std::move(result) }));
}

std::vector<std::uint64_t> BigInt::words(unsigned bits) const
{
    if (bits == 0)
        return { };
    const mpz_class modulus = mpz_class(1) << bits;
    mpz_class representation = value_->value % modulus;
    if (representation < 0)
        representation += modulus;
    std::vector<std::uint64_t> result((bits + 63U) / 64U);
    std::size_t written = 0;
    mpz_export(
        result.data(), &written, -1, sizeof(std::uint64_t), 0, 0, representation.get_mpz_t());
    result.resize((bits + 63U) / 64U);
    return result;
}

BigInt BigInt::arithmetic_shift_right(unsigned count) const
{
    return BigInt(std::make_shared<Impl>(Impl { value_->value >> count }));
}

BigInt BigInt::left_shift(unsigned count) const
{
    return BigInt(std::make_shared<Impl>(Impl { value_->value << count }));
}

#define RYO_INTEGER_BINARY_OPERATOR(symbol, operation)                           \
    BigInt operator symbol(const BigInt &left, const BigInt &right)              \
    {                                                                            \
        return BigInt(std::make_shared<BigInt::Impl>(                            \
            BigInt::Impl { left.value_->value operation right.value_->value })); \
    }

RYO_INTEGER_BINARY_OPERATOR(+, +)
RYO_INTEGER_BINARY_OPERATOR(-, -)
RYO_INTEGER_BINARY_OPERATOR(*, *)
RYO_INTEGER_BINARY_OPERATOR(/, /)
RYO_INTEGER_BINARY_OPERATOR(%, %)
RYO_INTEGER_BINARY_OPERATOR(&, &)
RYO_INTEGER_BINARY_OPERATOR(|, |)
RYO_INTEGER_BINARY_OPERATOR(^, ^)

#undef RYO_INTEGER_BINARY_OPERATOR

BigInt operator-(const BigInt &value)
{
    return BigInt(std::make_shared<BigInt::Impl>(BigInt::Impl { -value.value_->value }));
}

BigInt operator~(const BigInt &value)
{
    return BigInt(std::make_shared<BigInt::Impl>(BigInt::Impl { ~value.value_->value }));
}

#define RYO_INTEGER_COMPARISON_OPERATOR(symbol, operation)        \
    bool operator symbol(const BigInt &left, const BigInt &right) \
    {                                                             \
        return left.value_->value operation right.value_->value;  \
    }

RYO_INTEGER_COMPARISON_OPERATOR(==, ==)
RYO_INTEGER_COMPARISON_OPERATOR(!=, !=)
RYO_INTEGER_COMPARISON_OPERATOR(<, <)
RYO_INTEGER_COMPARISON_OPERATOR(<=, <=)
RYO_INTEGER_COMPARISON_OPERATOR(>, >)
RYO_INTEGER_COMPARISON_OPERATOR(>=, >=)

#undef RYO_INTEGER_COMPARISON_OPERATOR

} // namespace ryo::compiler
