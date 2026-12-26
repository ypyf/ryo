#include <ryo/compiler/big_int.hpp>

#include "gmp_raii.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace ryo::compiler {

struct BigInt::Impl {
    detail::Mpz value;
};

BigInt::BigInt()
    : value_(std::make_shared<Impl>())
{
}

BigInt::BigInt(std::int64_t value)
{
    auto stored = std::make_shared<Impl>();
    const auto text = std::to_string(value);
    mpz_set_str(stored->value.get(), text.c_str(), 10);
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
    auto stored = std::make_shared<Impl>();
    if (mpz_set_str(stored->value.get(), text.c_str(), base) != 0)
        return std::nullopt;
    return BigInt(std::move(stored));
}

bool BigInt::is_negative() const { return mpz_sgn(value_->value.get()) < 0; }

bool BigInt::is_zero() const { return mpz_sgn(value_->value.get()) == 0; }

bool BigInt::is_nonnegative() const { return mpz_sgn(value_->value.get()) >= 0; }

std::string BigInt::decimal() const { return detail::mpz_string(value_->value.get()); }

std::size_t BigInt::bit_width() const { return mpz_sizeinbase(value_->value.get(), 2); }

std::optional<unsigned> BigInt::to_unsigned_bounded(unsigned limit) const
{
    if (is_negative() || mpz_cmp_ui(value_->value.get(), limit) > 0)
        return std::nullopt;
    return static_cast<unsigned>(mpz_get_ui(value_->value.get()));
}

std::optional<std::uint64_t> BigInt::to_uint64() const
{
    if (is_negative() || mpz_sizeinbase(value_->value.get(), 2) > 64)
        return std::nullopt;
    std::uint64_t result = 0;
    mpz_export(&result, nullptr, -1, sizeof(result), 0, 0, value_->value.get());
    return result;
}

bool BigInt::fits_signed(unsigned bits) const
{
    if (bits == 0)
        return false;
    detail::Mpz limit;
    detail::Mpz negative_limit;
    mpz_set_ui(limit.get(), 1);
    mpz_mul_2exp(limit.get(), limit.get(), bits - 1);
    mpz_neg(negative_limit.get(), limit.get());
    return mpz_cmp(value_->value.get(), negative_limit.get()) >= 0
        && mpz_cmp(value_->value.get(), limit.get()) < 0;
}

bool BigInt::fits_unsigned(unsigned bits) const
{
    if (bits == 0 || is_negative())
        return false;
    detail::Mpz limit;
    mpz_set_ui(limit.get(), 1);
    mpz_mul_2exp(limit.get(), limit.get(), bits);
    return mpz_cmp(value_->value.get(), limit.get()) < 0;
}

BigInt BigInt::truncate(unsigned bits, bool signed_result) const
{
    if (bits == 0)
        return BigInt(0);
    auto stored = std::make_shared<Impl>();
    mpz_fdiv_r_2exp(stored->value.get(), value_->value.get(), bits);
    if (signed_result && mpz_tstbit(stored->value.get(), bits - 1) != 0) {
        detail::Mpz modulus;
        mpz_set_ui(modulus.get(), 1);
        mpz_mul_2exp(modulus.get(), modulus.get(), bits);
        mpz_sub(stored->value.get(), stored->value.get(), modulus.get());
    }
    return BigInt(std::move(stored));
}

std::vector<std::uint64_t> BigInt::words(unsigned bits) const
{
    if (bits == 0)
        return { };
    detail::Mpz representation;
    mpz_fdiv_r_2exp(representation.get(), value_->value.get(), bits);
    std::vector<std::uint64_t> result((static_cast<std::size_t>(bits) + 63) / 64);
    mpz_export(result.data(), nullptr, -1, sizeof(std::uint64_t), 0, 0, representation.get());
    return result;
}

BigInt BigInt::arithmetic_shift_right(unsigned count) const
{
    auto stored = std::make_shared<Impl>();
    mpz_fdiv_q_2exp(stored->value.get(), value_->value.get(), count);
    return BigInt(std::move(stored));
}

BigInt BigInt::left_shift(unsigned count) const
{
    auto stored = std::make_shared<Impl>();
    mpz_mul_2exp(stored->value.get(), value_->value.get(), count);
    return BigInt(std::move(stored));
}

#define RYO_INTEGER_BINARY_OPERATOR(symbol, operation)                                       \
    BigInt operator symbol(const BigInt &left, const BigInt &right)                          \
    {                                                                                        \
        auto stored = std::make_shared<BigInt::Impl>();                                      \
        operation(stored->value.get(), left.value_->value.get(), right.value_->value.get()); \
        return BigInt(std::move(stored));                                                    \
    }

RYO_INTEGER_BINARY_OPERATOR(+, mpz_add)
RYO_INTEGER_BINARY_OPERATOR(-, mpz_sub)
RYO_INTEGER_BINARY_OPERATOR(*, mpz_mul)
RYO_INTEGER_BINARY_OPERATOR(/, mpz_tdiv_q)
RYO_INTEGER_BINARY_OPERATOR(%, mpz_tdiv_r)
RYO_INTEGER_BINARY_OPERATOR(&, mpz_and)
RYO_INTEGER_BINARY_OPERATOR(|, mpz_ior)
RYO_INTEGER_BINARY_OPERATOR(^, mpz_xor)

#undef RYO_INTEGER_BINARY_OPERATOR

BigInt operator-(const BigInt &value)
{
    auto stored = std::make_shared<BigInt::Impl>();
    mpz_neg(stored->value.get(), value.value_->value.get());
    return BigInt(std::move(stored));
}

BigInt operator~(const BigInt &value)
{
    auto stored = std::make_shared<BigInt::Impl>();
    mpz_com(stored->value.get(), value.value_->value.get());
    return BigInt(std::move(stored));
}

bool operator==(const BigInt &left, const BigInt &right)
{
    return mpz_cmp(left.value_->value.get(), right.value_->value.get()) == 0;
}

bool operator!=(const BigInt &left, const BigInt &right) { return !(left == right); }

bool operator<(const BigInt &left, const BigInt &right)
{
    return mpz_cmp(left.value_->value.get(), right.value_->value.get()) < 0;
}

bool operator<=(const BigInt &left, const BigInt &right) { return !(right < left); }

bool operator>(const BigInt &left, const BigInt &right) { return right < left; }

bool operator>=(const BigInt &left, const BigInt &right) { return !(left < right); }

} // namespace ryo::compiler
