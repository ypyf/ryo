#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APSInt.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/Support/Error.h>
#include <ryo/compiler/big_float.hpp>

#include "gmp_raii.hpp"

namespace ryo::compiler {
namespace {
const llvm::fltSemantics &semantics(unsigned bits)
{
    if (bits == 32)
        return llvm::APFloat::IEEEsingle();
    if (bits == 64)
        return llvm::APFloat::IEEEdouble();
    return llvm::APFloat::IEEEquad();
}
constexpr auto rounding = llvm::APFloat::rmNearestTiesToEven;
}

struct BigFloat::Impl {
    detail::Mpq exact;
    bool negative_zero = false;
    unsigned bits = 0;
    llvm::APFloat ieee { llvm::APFloat::IEEEsingle() };
};

BigFloat::BigFloat()
    : value_(std::make_shared<Impl>())
{
}
BigFloat::BigFloat(std::shared_ptr<const Impl> value)
    : value_(std::move(value))
{
}
BigFloat::BigFloat(const BigInt &n)
{
    auto value = std::make_shared<Impl>();
    const auto text = n.decimal();
    mpz_set_str(mpq_numref(value->exact.get()), text.c_str(), 10);
    value_ = std::move(value);
}
unsigned BigFloat::format() const { return value_->bits; }
bool BigFloat::infinite() const { return format() && value_->ieee.isInfinity(); }

bool BigFloat::integer_is_exactly_representable(const BigInt &value, unsigned bits)
{
    const auto rounded = BigFloat(value).rounded(bits);
    if (rounded.infinite())
        return false;
    const auto converted = rounded.integer();
    return converted && *converted == value;
}

std::optional<BigFloat> BigFloat::parse(std::string_view spelling)
{
    std::string normalized;
    if (spelling.find('_') != std::string_view::npos) {
        normalized.reserve(spelling.size());
        for (const auto character : spelling)
            if (character != '_')
                normalized.push_back(character);
        spelling = normalized;
    }
    const bool hex = spelling.starts_with("0x");
    if (hex)
        spelling.remove_prefix(2);
    const auto exponent_pos = spelling.find_first_of(hex ? "pP" : "eE");
    auto digits = std::string(spelling.substr(0, exponent_pos));
    int exponent = 0;
    if (exponent_pos != std::string_view::npos) {
        auto text = spelling.substr(exponent_pos + 1);
        if (text.starts_with('+'))
            text.remove_prefix(1);
        const auto result = std::from_chars(text.data(), text.data() + text.size(), exponent);
        if (result.ec != std::errc { } || result.ptr != text.data() + text.size())
            return std::nullopt;
    }
    if (const auto point = digits.find('.'); point != std::string::npos) {
        exponent -= static_cast<int>(digits.size() - point - 1) * (hex ? 4 : 1);
        digits.erase(point, 1);
    }
    // Bound exact evaluation resources, never silently bound precision.
    if (exponent < -1000000 || exponent > 1000000)
        return std::nullopt;
    detail::Mpz significand;
    if (mpz_set_str(significand.get(), digits.c_str(), hex ? 16 : 10))
        return std::nullopt;
    detail::Mpz scale;
    mpz_ui_pow_ui(scale.get(), hex ? 2 : 10, static_cast<unsigned>(std::abs(exponent)));
    auto value = std::make_shared<Impl>();
    if (exponent < 0) {
        mpq_set_num(value->exact.get(), significand.get());
        mpq_set_den(value->exact.get(), scale.get());
        mpq_canonicalize(value->exact.get());
    } else {
        mpz_mul(significand.get(), significand.get(), scale.get());
        mpq_set_z(value->exact.get(), significand.get());
    }
    return BigFloat(std::move(value));
}

BigFloat BigFloat::rounded(unsigned bits) const
{
    auto result = std::make_shared<Impl>(*value_);
    result->bits = bits;
    if (format()) {
        bool loses = false;
        result->ieee.convert(semantics(bits), rounding, &loses);
        return BigFloat(std::move(result));
    }
    const auto *q = value_->exact.get();
    const bool negative = mpq_sgn(q) < 0 || (mpq_sgn(q) == 0 && value_->negative_zero);
    detail::Mpz n, d, shifted;
    mpz_abs(n.get(), mpq_numref(q));
    mpz_set(d.get(), mpq_denref(q));
    int exponent = mpz_sgn(n.get()) == 0 ? 0
                                         : static_cast<int>(mpz_sizeinbase(n.get(), 2))
            - static_cast<int>(mpz_sizeinbase(d.get(), 2));
    if (mpz_sgn(n.get()) != 0) {
        if (exponent >= 0) {
            mpz_mul_2exp(shifted.get(), d.get(), exponent);
            if (mpz_cmp(n.get(), shifted.get()) < 0)
                --exponent;
        } else {
            mpz_mul_2exp(shifted.get(), n.get(), -exponent);
            if (mpz_cmp(shifted.get(), d.get()) < 0)
                --exponent;
        }
    }
    const int precision = bits == 32 ? 24 : bits == 64 ? 53 : 113;
    const int minimum = bits == 32 ? -126 : bits == 64 ? -1022 : -16382;
    const int shift = precision - 1 - std::max(exponent, minimum);
    if (shift >= 0)
        mpz_mul_2exp(n.get(), n.get(), shift);
    else
        mpz_mul_2exp(d.get(), d.get(), -shift);
    detail::Mpz mantissa, remainder;
    mpz_tdiv_qr(mantissa.get(), remainder.get(), n.get(), d.get());
    mpz_mul_2exp(remainder.get(), remainder.get(), 1);
    const auto halfway = mpz_cmp(remainder.get(), d.get());
    if (halfway > 0 || (halfway == 0 && mpz_odd_p(mantissa.get())))
        mpz_add_ui(mantissa.get(), mantissa.get(), 1);
    const auto spelling = (negative ? "-0x" : "0x") + detail::mpz_string(mantissa.get(), 16) + "p"
        + std::to_string(-shift);
    result->ieee = llvm::APFloat(semantics(bits));
    llvm::cantFail(result->ieee.convertFromString(spelling, rounding));
    mpq_set_ui(result->exact.get(), 0, 1);
    return BigFloat(std::move(result));
}

std::optional<BigInt> BigFloat::integer() const
{
    if (!format()) {
        detail::Mpz integer;
        mpz_tdiv_q(integer.get(), mpq_numref(value_->exact.get()), mpq_denref(value_->exact.get()));
        return BigInt::parse(detail::mpz_string(integer.get()));
    }
    if (!value_->ieee.isFinite())
        return std::nullopt;
    llvm::APSInt integer(16496, false);
    bool exact;
    value_->ieee.convertToInteger(integer, llvm::APFloat::rmTowardZero, &exact);
    llvm::SmallString<64> text;
    integer.toString(text, 10);
    return BigInt::parse(std::string_view(text.data(), text.size()));
}

BigFloat BigFloat::negated() const
{
    auto result = std::make_shared<Impl>(*value_);
    if (format())
        result->ieee.changeSign();
    else {
        mpq_neg(result->exact.get(), result->exact.get());
        if (mpq_sgn(result->exact.get()) == 0)
            result->negative_zero = !result->negative_zero;
    }
    return BigFloat(std::move(result));
}

std::optional<BigFloat> BigFloat::arithmetic(ScalarOperator op, const BigFloat &rhs) const
{
    if (op < ScalarOperator::Add || op > ScalarOperator::Remainder)
        return std::nullopt;
    if (format() || rhs.format()) {
        const auto bits = std::max(format(), rhs.format());
        auto a = rounded(bits), b = rhs.rounded(bits);
        auto result = std::make_shared<Impl>(*a.value_);
        if (op == ScalarOperator::Add)
            result->ieee.add(b.value_->ieee, rounding);
        if (op == ScalarOperator::Subtract)
            result->ieee.subtract(b.value_->ieee, rounding);
        if (op == ScalarOperator::Multiply)
            result->ieee.multiply(b.value_->ieee, rounding);
        if (op == ScalarOperator::Divide)
            result->ieee.divide(b.value_->ieee, rounding);
        if (op == ScalarOperator::Remainder)
            result->ieee.mod(b.value_->ieee);
        return BigFloat(std::move(result));
    }
    const auto *a = value_->exact.get();
    const auto *b = rhs.value_->exact.get();
    if (op == ScalarOperator::Divide && mpq_sgn(b) == 0)
        return std::nullopt;
    auto result = std::make_shared<Impl>();
    if (op == ScalarOperator::Add)
        mpq_add(result->exact.get(), a, b);
    if (op == ScalarOperator::Subtract)
        mpq_sub(result->exact.get(), a, b);
    if (op == ScalarOperator::Multiply)
        mpq_mul(result->exact.get(), a, b);
    if (op == ScalarOperator::Divide)
        mpq_div(result->exact.get(), a, b);
    if (op == ScalarOperator::Remainder) {
        if (mpq_sgn(b) == 0)
            return std::nullopt;
        detail::Mpz quotient, numerator, denominator;
        mpz_mul(numerator.get(), mpq_numref(a), mpq_denref(b));
        mpz_mul(denominator.get(), mpq_denref(a), mpq_numref(b));
        mpz_tdiv_q(quotient.get(), numerator.get(), denominator.get());
        mpq_set_z(result->exact.get(), quotient.get());
        mpq_mul(result->exact.get(), result->exact.get(), b);
        mpq_sub(result->exact.get(), a, result->exact.get());
    }
    if (mpq_sgn(result->exact.get()) == 0) {
        const bool sign_a = mpq_sgn(a) < 0 || (mpq_sgn(a) == 0 && value_->negative_zero);
        const bool sign_b = mpq_sgn(b) < 0 || (mpq_sgn(b) == 0 && rhs.value_->negative_zero);
        result->negative_zero = op == ScalarOperator::Multiply || op == ScalarOperator::Divide
            ? sign_a != sign_b
            : op == ScalarOperator::Remainder ? sign_a
                                              : mpq_sgn(a) == 0 && mpq_sgn(b) == 0 && sign_a
                && (op == ScalarOperator::Add ? sign_b : !sign_b);
    }
    return BigFloat(std::move(result));
}

std::optional<int> BigFloat::compare(const BigFloat &rhs) const
{
    if (format() || rhs.format()) {
        const auto bits = std::max(format(), rhs.format());
        const auto c = rounded(bits).value_->ieee.compare(rhs.rounded(bits).value_->ieee);
        if (c == llvm::APFloat::cmpUnordered)
            return std::nullopt;
        return c == llvm::APFloat::cmpLessThan ? -1 : c == llvm::APFloat::cmpGreaterThan ? 1 : 0;
    }
    return mpq_cmp(value_->exact.get(), rhs.value_->exact.get());
}

std::vector<std::uint64_t> BigFloat::words() const
{
    const auto bits = value_->ieee.bitcastToAPInt();
    return { bits.getRawData(), bits.getRawData() + bits.getNumWords() };
}
std::string BigFloat::canonical() const
{
    if (!format())
        return detail::mpq_string(value_->exact.get()) + (value_->negative_zero ? "-zero" : "");
    llvm::SmallString<40> text;
    value_->ieee.bitcastToAPInt().toString(text, 16, false);
    return std::to_string(format()) + ":" + std::string(text);
}
bool BigFloat::operator==(const BigFloat &rhs) const { return canonical() == rhs.canonical(); }
} // namespace ryo::compiler
