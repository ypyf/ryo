#pragma once

#include <cstring>
#include <gmp.h>
#include <string>

namespace ryo::compiler::detail {

class Mpz {
public:
    Mpz()
        : value_ { }
    {
        mpz_init(value_);
    }
    Mpz(const Mpz &other)
        : Mpz()
    {
        mpz_set(value_, other.value_);
    }
    Mpz(Mpz &&other) noexcept
        : Mpz()
    {
        mpz_swap(value_, other.value_);
    }
    Mpz &operator=(const Mpz &other)
    {
        if (this != &other)
            mpz_set(value_, other.value_);
        return *this;
    }
    Mpz &operator=(Mpz &&other) noexcept
    {
        if (this != &other)
            mpz_swap(value_, other.value_);
        return *this;
    }
    ~Mpz() { mpz_clear(value_); }

    [[nodiscard]] mpz_ptr get() { return value_; }
    [[nodiscard]] mpz_srcptr get() const { return value_; }

private:
    mpz_t value_;
};

class Mpq {
public:
    Mpq()
        : value_ { }
    {
        mpq_init(value_);
    }
    Mpq(const Mpq &other)
        : Mpq()
    {
        mpq_set(value_, other.value_);
    }
    Mpq(Mpq &&other) noexcept
        : Mpq()
    {
        mpq_swap(value_, other.value_);
    }
    Mpq &operator=(const Mpq &other)
    {
        if (this != &other)
            mpq_set(value_, other.value_);
        return *this;
    }
    Mpq &operator=(Mpq &&other) noexcept
    {
        if (this != &other)
            mpq_swap(value_, other.value_);
        return *this;
    }
    ~Mpq() { mpq_clear(value_); }

    [[nodiscard]] mpq_ptr get() { return value_; }
    [[nodiscard]] mpq_srcptr get() const { return value_; }

private:
    mpq_t value_;
};

inline std::string mpz_string(mpz_srcptr value, int base = 10)
{
    std::string result(mpz_sizeinbase(value, base) + 2, '\0');
    mpz_get_str(result.data(), base, value);
    result.resize(std::strlen(result.c_str()));
    return result;
}

inline std::string mpq_string(mpq_srcptr value)
{
    std::string result(
        mpz_sizeinbase(mpq_numref(value), 10) + mpz_sizeinbase(mpq_denref(value), 10) + 3, '\0');
    mpq_get_str(result.data(), 10, value);
    result.resize(std::strlen(result.c_str()));
    return result;
}

} // namespace ryo::compiler::detail
