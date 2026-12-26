#pragma once
#include "core/integer_literal.hpp"
#include "frontend/token.hpp"
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringRef.h>
#include <stdexcept>
#include <optional>
#include <limits>

namespace frontend {

// A meta numeric value is an exact signed numerator over a positive denominator.
// Widen before operating; no concrete integer width participates in evaluation.
struct NumericLiteral {
    unsigned width;
    llvm::APInt numerator;
    llvm::APInt denominator;
    bool boolean {};

    static NumericLiteral integer(unsigned width, llvm::APInt value) {
        return {width, value, llvm::APInt(width, 1)};
    }
    static NumericLiteral parse(std::string digits) {
        std::erase(digits, '\'');
        bool negative = !digits.empty() && digits.front() == '-';
        if (negative || (!digits.empty() && digits.front() == '+')) digits.erase(0, 1);
        auto radix = core::normalize_integer_digits(digits);
        int exponent = 0;
        auto e = digits.find_first_of(radix == 16 ? "pP" : "eE");
        if (radix != 2 && radix != 8 && e != std::string::npos) {
            size_t consumed = 0;
            exponent = std::stoi(digits.substr(e + 1), &consumed);
            if (consumed != digits.size() - e - 1) throw std::invalid_argument("invalid exponent");
            digits.resize(e);
        }
        auto point = digits.find('.');
        int fractional = 0;
        if (point != std::string::npos) {
            fractional = static_cast<int>(digits.size() - point - 1);
            digits.erase(point, 1);
        }
        const long long power = static_cast<long long>(exponent) - (radix == 16 ? 4LL : 1LL) * fractional;
        if (power < -1000000 || power > 1000000 || digits.size() > 1000000)
            throw std::out_of_range("numeric literal exceeds implementation resource limit");
        llvm::APInt magnitude;
        if (digits.empty() || llvm::StringRef(digits).getAsInteger(radix, magnitude))
            throw std::invalid_argument("invalid numeric literal");
        const unsigned width = magnitude.getActiveBits() + 4 * static_cast<unsigned>(power < 0 ? -power : power) + 2;
        auto result = integer(width, magnitude.zextOrTrunc(width));
        if (negative) result.numerator = -result.numerator;
        auto& scaled = power < 0 ? result.denominator : result.numerator;
        if (radix == 16) scaled = scaled.shl(static_cast<unsigned>(power < 0 ? -power : power));
        else for (long long i = 0; i < (power < 0 ? -power : power); ++i) scaled *= llvm::APInt(width, 10);
        return result;
    }
    llvm::APInt integral(bool truncate = false) const {
        if (boolean || (!truncate && !numerator.srem(denominator).isZero()))
            throw std::invalid_argument("numeric value is not integral");
        return numerator.sdiv(denominator);
    }
    std::string converted_integer(unsigned bits, bool signed_type, bool explicit_conversion = false) const {
        auto v = integral(explicit_conversion);
        unsigned w = std::max(width, bits + 2);
        v = v.sext(w);
        auto min = signed_type ? llvm::APInt::getSignedMinValue(bits).sext(w) : llvm::APInt(w, 0);
        auto max = signed_type ? llvm::APInt::getSignedMaxValue(bits).sext(w) : llvm::APInt::getMaxValue(bits).zext(w);
        if (explicit_conversion && !signed_type) v = v.trunc(bits).zext(w);
        else if (v.slt(min) || v.sgt(max)) throw std::out_of_range("numeric value is outside destination range");
        llvm::SmallString<64> text;
        v.toString(text, 10, true);
        return text.str().str();
    }
    std::string decimal() const {
        if (boolean) throw std::invalid_argument("boolean is not a numeric value");
        // Supply enough decimal places to distinguish this rational from any
        // binary64 rounding boundary (whose denominator is at most 2^1075).
        unsigned digits = width + 1100;
        unsigned w = width + 4 * digits + 2;
        auto n = numerator.sext(w), d = denominator.zext(w);
        bool negative = n.isNegative();
        if (negative) n = -n;
        auto whole = n.sdiv(d), remainder = n.srem(d);
        llvm::SmallString<64> text;
        whole.toString(text, 10, false);
        std::string out = (negative ? "-" : "") + text.str().str() + ".";
        if (remainder.isZero()) return out + "0";
        const auto ten = llvm::APInt(w, 10);
        for (unsigned i = 0; i < digits && !remainder.isZero(); ++i) {
            remainder *= ten;
            out.push_back(static_cast<char>('0' + remainder.sdiv(d).getZExtValue()));
            remainder = remainder.srem(d);
        }
        return out;
    }
    NumericLiteral unary(Token::Kind op) const {
        using K = Token::Kind;
        if (boolean) throw std::invalid_argument("numeric operand required");
        if (op == K::punc_plus) return *this;
        if (op == K::punc_minus) return {width + 1, -numerator.sext(width + 1), denominator.zext(width + 1)};
        if (op == K::punc_tilde) return integer(width, ~integral());
        throw std::invalid_argument("not a meta numeric operator");
    }
    NumericLiteral binary(Token::Kind op, const NumericLiteral& other) const {
        using K = Token::Kind;
        if (boolean || other.boolean) throw std::invalid_argument("numeric operands required");
        unsigned w = width + other.width + 2;
        if (w > 8000000) throw std::out_of_range("meta expression exceeds implementation resource limit");
        auto n = numerator.sext(w), d = denominator.zext(w);
        auto m = other.numerator.sext(w), e = other.denominator.zext(w);
        auto product = [](llvm::APInt a, const llvm::APInt& b) { a *= b; return a; };
        switch (op) {
        case K::punc_plus: return {w, product(n,e) + product(m,d), product(d,e)};
        case K::punc_minus: n = product(n,e); n -= product(m,d); return {w,n,product(d,e)};
        case K::punc_star: return {w,product(n,m),product(d,e)};
        case K::punc_slash:
            if (m.isZero()) throw std::invalid_argument("division by zero");
            if (m.isNegative()) { m = -m; n = -n; }
            return {w,product(n,e),product(d,m)};
        case K::punc_equalequal: case K::punc_exclamationequal: case K::punc_lchevron:
        case K::punc_rchevron: case K::punc_lchevron_equal: case K::punc_rchevron_equal: {
            n = product(n,e); m = product(m,d);
            bool value = op == K::punc_equalequal ? n == m : op == K::punc_exclamationequal ? n != m :
                op == K::punc_lchevron ? n.slt(m) : op == K::punc_rchevron ? n.sgt(m) :
                op == K::punc_lchevron_equal ? n.sle(m) : n.sge(m);
            auto r = integer(w, llvm::APInt(w, value)); r.boolean = true; return r;
        }
        default: break;
        }
        n = integral().sext(w); m = other.integral().sext(w);
        switch (op) {
        case K::punc_percent:
            if (m.isZero()) throw std::invalid_argument("division by zero");
            return integer(w,n.srem(m));
        case K::punc_ampersand: return integer(w,n & m);
        case K::punc_pipe: return integer(w,n | m);
        case K::punc_caret: return integer(w,n ^ m);
        case K::punc_lchevron_lchevron: case K::punc_rchevron_rchevron: {
            if (m.isNegative() || m.getLimitedValue(1000001) > 1000000) throw std::out_of_range("invalid meta shift count or resource limit");
            auto shift = static_cast<unsigned>(m.getZExtValue());
            if (op == K::punc_rchevron_rchevron) return integer(w,n.ashr(std::min(shift,w-1)));
            return integer(w+shift,n.sext(w+shift).shl(shift));
        }
        default: throw std::invalid_argument("not a meta numeric operator");
        }
    }
};

inline bool numeric_unary(Token::Kind op) {
    using K = Token::Kind;
    return op == K::punc_plus || op == K::punc_minus || op == K::punc_tilde;
}
inline bool numeric_binary(Token::Kind op) {
    using K = Token::Kind;
    switch (op) {
    case K::punc_plus: case K::punc_minus: case K::punc_star: case K::punc_slash: case K::punc_percent:
    case K::punc_ampersand: case K::punc_pipe: case K::punc_caret: case K::punc_lchevron_lchevron: case K::punc_rchevron_rchevron:
    case K::punc_equalequal: case K::punc_exclamationequal: case K::punc_lchevron: case K::punc_rchevron:
    case K::punc_lchevron_equal: case K::punc_rchevron_equal: return true;
    default: return false;
    }
}
inline std::pair<unsigned,bool> numeric_integer_kind(Token::Kind k) {
    using K = Token::Kind;
    switch (k) {
    case K::kw_i08: return {8,true}; case K::kw_u08: case K::kw_char: return {8,false};
    case K::kw_i16: return {16,true}; case K::kw_u16: case K::kw_wchar: return {16,false};
    case K::kw_i32: return {32,true}; case K::kw_u32: case K::kw_dchar: return {32,false};
    case K::kw_i64: return {64,true}; case K::kw_u64: return {64,false};
    case K::kw_i128: return {128,true}; case K::kw_u128: return {128,false};
    case K::kw_ptrdiff: return {sizeof(void*)*8,true}; case K::kw_usize: return {sizeof(void*)*8,false};
    default: return {0,false};
    }
}
}
