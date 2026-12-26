#include <algorithm>
#include <charconv>
#include <gmpxx.h>
#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APSInt.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/Support/Error.h>
#include <ryo/compiler/big_float.hpp>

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
mpz_class integer_value(const BigInt &n) { return mpz_class(n.decimal()); }
}

struct BigFloat::Impl {
    mpq_class exact;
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
    value->exact = integer_value(n);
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
    mpz_class significand;
    if (mpz_set_str(significand.get_mpz_t(), digits.c_str(), hex ? 16 : 10))
        return std::nullopt;
    mpz_class scale;
    mpz_ui_pow_ui(scale.get_mpz_t(), hex ? 2 : 10, static_cast<unsigned>(std::abs(exponent)));
    auto value = std::make_shared<Impl>();
    value->exact = exponent < 0 ? mpq_class(significand, scale) : mpq_class(significand * scale);
    value->exact.canonicalize();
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
    const auto &q = value_->exact;
    const bool negative = q < 0 || (q == 0 && value_->negative_zero);
    mpz_class n = abs(q.get_num()), d = q.get_den();
    int exponent = n == 0 ? 0
                          : static_cast<int>(mpz_sizeinbase(n.get_mpz_t(), 2))
            - static_cast<int>(mpz_sizeinbase(d.get_mpz_t(), 2));
    if (n != 0 && (exponent >= 0 ? n < (d << exponent) : (n << -exponent) < d))
        --exponent;
    const int precision = bits == 32 ? 24 : bits == 64 ? 53 : 113;
    const int minimum = bits == 32 ? -126 : bits == 64 ? -1022 : -16382;
    const int shift = precision - 1 - std::max(exponent, minimum);
    if (shift >= 0)
        n <<= shift;
    else
        d <<= -shift;
    mpz_class mantissa, remainder;
    mpz_tdiv_qr(mantissa.get_mpz_t(), remainder.get_mpz_t(), n.get_mpz_t(), d.get_mpz_t());
    if (remainder * 2 > d || (remainder * 2 == d && mpz_odd_p(mantissa.get_mpz_t())))
        ++mantissa;
    const auto spelling
        = (negative ? "-0x" : "0x") + mantissa.get_str(16) + "p" + std::to_string(-shift);
    result->ieee = llvm::APFloat(semantics(bits));
    llvm::cantFail(result->ieee.convertFromString(spelling, rounding));
    result->exact = 0;
    return BigFloat(std::move(result));
}

std::optional<BigInt> BigFloat::integer() const
{
    if (!format())
        return BigInt::parse(
            mpz_class(value_->exact.get_num() / value_->exact.get_den()).get_str());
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
        result->exact = -result->exact;
        if (result->exact == 0)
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
    const auto &a = value_->exact, &b = rhs.value_->exact;
    if (op == ScalarOperator::Divide && b == 0)
        return std::nullopt;
    auto result = std::make_shared<Impl>();
    if (op == ScalarOperator::Add)
        result->exact = a + b;
    if (op == ScalarOperator::Subtract)
        result->exact = a - b;
    if (op == ScalarOperator::Multiply)
        result->exact = a * b;
    if (op == ScalarOperator::Divide)
        result->exact = a / b;
    if (op == ScalarOperator::Remainder) {
        if (b == 0)
            return std::nullopt;
        mpz_class quotient;
        const mpz_class numerator = a.get_num() * b.get_den();
        const mpz_class denominator = a.get_den() * b.get_num();
        mpz_tdiv_q(quotient.get_mpz_t(), numerator.get_mpz_t(), denominator.get_mpz_t());
        result->exact = a - mpq_class(quotient) * b;
    }
    if (result->exact == 0) {
        const bool sign_a = a < 0 || (a == 0 && value_->negative_zero);
        const bool sign_b = b < 0 || (b == 0 && rhs.value_->negative_zero);
        result->negative_zero = op == ScalarOperator::Multiply || op == ScalarOperator::Divide
            ? sign_a != sign_b
            : op == ScalarOperator::Remainder
            ? sign_a
            : a == 0 && b == 0 && sign_a && (op == ScalarOperator::Add ? sign_b : !sign_b);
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
    return cmp(value_->exact, rhs.value_->exact);
}

std::vector<std::uint64_t> BigFloat::words() const
{
    const auto bits = value_->ieee.bitcastToAPInt();
    return { bits.getRawData(), bits.getRawData() + bits.getNumWords() };
}
std::string BigFloat::canonical() const
{
    if (!format())
        return value_->exact.get_str() + (value_->negative_zero ? "-zero" : "");
    llvm::SmallString<40> text;
    value_->ieee.bitcastToAPInt().toString(text, 16, false);
    return std::to_string(format()) + ":" + std::string(text);
}
bool BigFloat::operator==(const BigFloat &rhs) const { return canonical() == rhs.canonical(); }
} // namespace ryo::compiler
