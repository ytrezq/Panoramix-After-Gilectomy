// Value ranges: see ranges.hpp.
//
// The bounds are XInt: integers of magnitude below 2^320 on six limbs (two's
// complement), or past it (inf: +1 "at least 2^320", -1 "at most -2^320",
// the magnitude unknown) - no GMP on the hot path. A range's lo is finite or
// -inf, its hi finite or +inf: the arithmetic rounds outwards, what it can't
// count becomes a weaker bound, never a wrong one. A word's range is two
// finite XInts in [0, 2^256).
//
// A linear reading (Lin) of an expression is an integer E = c + sum(k_i *
// a_i) over atoms - a term's word, or the bits a mask clears - congruent to
// the expression's word mod 2^256 for every value (Mode::Word), or equal to
// python's integer of it (Mode::Int: the masks read only where that is
// exact). Its range, when it lies within one window [j * 2^256, (j + 1) *
// 2^256), gives the word's: E - j * 2^256.
#include "algebra/ranges.hpp"

#include <gmp.h>
#include <gmpxx.h>

#include <algorithm>
#include <array>
#include <memory>
#include <memory_resource>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "algebra/facts.hpp"
#include "algebra/masks.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/errors.hpp"
#include "core/intops.hpp"
#include "core/memo.hpp"
#include "core/node.hpp"

namespace pan::alg {

namespace {

using u128 = unsigned __int128;
using i128 = __int128;

// ================================================================ XInt

constexpr u32 kLimbs = 6;     // 384 bits of two's complement
constexpr u32 kSatLimbs = 5;  // finite values: |x| < 2^320
constexpr u32 kSatBits = 320;

struct XInt {
    u64 l[kLimbs];
    i8 inf;  // 0 finite; +1 at least 2^320; -1 at most -2^320

    bool finite() const noexcept { return inf == 0; }
    bool neg() const noexcept { return inf ? inf < 0 : (l[5] >> 63) != 0; }
    bool zero() const noexcept { return !inf && !(l[0] | l[1] | l[2] | l[3] | l[4] | l[5]); }
    int sign() const noexcept { return inf ? inf : neg() ? -1 : zero() ? 0 : 1; }
};

constexpr XInt xi(i64 v) noexcept {
    XInt x{};
    x.l[0] = u64(v);
    const u64 fill = v < 0 ? ~u64(0) : 0;
    for (u32 i = 1; i < kLimbs; ++i) x.l[i] = fill;
    return x;
}
constexpr XInt xi_inf(int s) noexcept {
    XInt x{};
    x.inf = i8(s > 0 ? 1 : -1);
    return x;
}
XInt xi_word(const Word256& w) noexcept {
    XInt x{};
    for (u32 i = 0; i < 4; ++i) x.l[i] = w.limb[i];
    return x;
}
// 2^k (k >= 320: +inf)
constexpr XInt xi_pow2(u32 k) noexcept {
    if (k >= kSatBits) return xi_inf(1);
    XInt x{};
    x.l[k / 64] = u64(1) << (k % 64);
    return x;
}
// 2^k - 1 (k <= 320)
constexpr XInt xi_ones(u32 k) noexcept {
    XInt x{};
    for (u32 i = 0; i < k / 64; ++i) x.l[i] = ~u64(0);
    if (k % 64) x.l[k / 64] = (u64(1) << (k % 64)) - 1;
    return x;
}
constexpr XInt kZero = xi(0);
constexpr XInt kOne = xi(1);
constexpr XInt kWordMax = xi_ones(256);   // 2^256 - 1
constexpr XInt kSatMax = xi_ones(kSatBits);  // 2^320 - 1: the largest finite
constexpr XInt kSatMin = {{1, 0, 0, 0, 0, ~u64(0)}, 0};  // -(2^320 - 1): the smallest
constexpr XInt kTwo255 = xi_pow2(255);
constexpr XInt kTwo254 = xi_pow2(254);
constexpr XInt kTwo256 = xi_pow2(256);

// (the compiler's own carries, a chain of adc / sbb: sums of 128 bits took
// twice as long; r may be an operand)
inline void raw_add(XInt& r, const XInt& a, const XInt& b) noexcept {
    u64 c = 0;
    for (u32 i = 0; i < kLimbs; ++i) r.l[i] = __builtin_addcl(a.l[i], b.l[i], c, &c);
    r.inf = 0;
}
inline void raw_sub(XInt& r, const XInt& a, const XInt& b) noexcept {
    u64 c = 0;
    for (u32 i = 0; i < kLimbs; ++i) r.l[i] = __builtin_subcl(a.l[i], b.l[i], c, &c);
    r.inf = 0;
}
inline void raw_neg(XInt& r, const XInt& a) noexcept {
    u64 c = 0;
    for (u32 i = 0; i < kLimbs; ++i) r.l[i] = __builtin_subcl(0, a.l[i], c, &c);
    r.inf = 0;
}
// a finite result kept when |x| < 2^320, else the inf of its sign
void saturate(XInt& x) noexcept {
    if (x.inf) return;
    if (!(x.l[5] >> 63)) {
        if (x.l[5]) x = xi_inf(1);
    } else if (x.l[5] != ~u64(0) || !(x.l[0] | x.l[1] | x.l[2] | x.l[3] | x.l[4])) {
        x = xi_inf(-1);
    }
}

XInt xneg(const XInt& a) noexcept {
    if (a.inf) return xi_inf(-a.inf);
    XInt r;
    raw_neg(r, a);
    return r;
}

int xcmp(const XInt& a, const XInt& b) noexcept {
    if (a.inf || b.inf) {
        if (a.inf == b.inf) return 0;
        if (a.inf > 0 || b.inf < 0) return 1;
        return -1;
    }
    const i64 ha = i64(a.l[5]), hb = i64(b.l[5]);
    if (ha != hb) return ha < hb ? -1 : 1;
    for (int i = 4; i >= 0; --i)
        if (a.l[i] != b.l[i]) return a.l[i] < b.l[i] ? -1 : 1;
    return 0;
}
bool operator<(const XInt& a, const XInt& b) noexcept { return xcmp(a, b) < 0; }
bool operator<=(const XInt& a, const XInt& b) noexcept { return xcmp(a, b) <= 0; }
bool operator==(const XInt& a, const XInt& b) noexcept { return xcmp(a, b) == 0; }
const XInt& xmin(const XInt& a, const XInt& b) noexcept { return b < a ? b : a; }
const XInt& xmax(const XInt& a, const XInt& b) noexcept { return a < b ? b : a; }

// a + b, exact: false when past 2^320 (or an operand is infinite)
bool add_exact(XInt& r, const XInt& a, const XInt& b) noexcept {
    if (a.inf || b.inf) return false;
    raw_add(r, a, b);
    saturate(r);
    return r.inf == 0;
}

// a bound past the other side made the weaker finite one: a lower bound of
// +inf is 2^320 - 1, an upper bound of -inf is -(2^320 - 1)
XInt as_lo(const XInt& x) noexcept { return x.inf > 0 ? kSatMax : x; }
XInt as_hi(const XInt& x) noexcept { return x.inf < 0 ? kSatMin : x; }

// (as_lo of each operand - a +inf one made finite - then -inf when one is;
// written without copying the operands)
XInt add_lo(const XInt& a0, const XInt& b0) noexcept {
    if (a0.inf < 0 || b0.inf < 0) return xi_inf(-1);
    XInt r;
    raw_add(r, a0.inf > 0 ? kSatMax : a0, b0.inf > 0 ? kSatMax : b0);
    saturate(r);
    return r.inf > 0 ? kSatMax : r;
}
XInt add_hi(const XInt& a0, const XInt& b0) noexcept {
    if (a0.inf > 0 || b0.inf > 0) return xi_inf(1);
    XInt r;
    raw_add(r, a0.inf < 0 ? kSatMin : a0, b0.inf < 0 ? kSatMin : b0);
    saturate(r);
    return r.inf < 0 ? kSatMin : r;
}

// x = add_lo(x, b), add_hi(x, b), add_lo(x, -b), add_hi(x, -b), in place: the
// ends of a range moved by those of another, or of its opposite (lin_range's
// coefficients are 1 and -1 for most)
void move_lo(XInt& x, const XInt& b) noexcept {
    if (x.inf < 0 || b.inf < 0) {
        x = xi_inf(-1);
        return;
    }
    raw_add(x, x.inf > 0 ? kSatMax : x, b.inf > 0 ? kSatMax : b);
    saturate(x);
    if (x.inf > 0) x = kSatMax;
}
void move_hi(XInt& x, const XInt& b) noexcept {
    if (x.inf > 0 || b.inf > 0) {
        x = xi_inf(1);
        return;
    }
    raw_add(x, x.inf < 0 ? kSatMin : x, b.inf < 0 ? kSatMin : b);
    saturate(x);
    if (x.inf < 0) x = kSatMin;
}
void back_lo(XInt& x, const XInt& b) noexcept {
    if (x.inf < 0 || b.inf > 0) {
        x = xi_inf(-1);
        return;
    }
    raw_sub(x, x.inf > 0 ? kSatMax : x, b.inf < 0 ? kSatMin : b);
    saturate(x);
    if (x.inf > 0) x = kSatMax;
}
void back_hi(XInt& x, const XInt& b) noexcept {
    if (x.inf > 0 || b.inf < 0) {
        x = xi_inf(1);
        return;
    }
    raw_sub(x, x.inf < 0 ? kSatMin : x, b.inf > 0 ? kSatMax : b);
    saturate(x);
    if (x.inf < 0) x = kSatMin;
}

// |a| on five limbs (a finite)
void magnitude(const XInt& a, u64 m[kSatLimbs]) noexcept {
    XInt t = a;
    if (a.neg()) raw_neg(t, a);
    for (u32 i = 0; i < kSatLimbs; ++i) m[i] = t.l[i];
}

// 1 when a is 1, -1 when it is -1, else 0
int unit(const XInt& a) noexcept {
    if (a.inf) return 0;
    if (a.l[0] == 1 && !(a.l[1] | a.l[2] | a.l[3] | a.l[4] | a.l[5])) return 1;
    if ((a.l[0] & a.l[1] & a.l[2] & a.l[3] & a.l[4] & a.l[5]) == ~u64(0)) return -1;
    return 0;
}
// a (finite) is below 2^320 in magnitude: its five low limbs are |a|'s
bool fits5(const XInt& a) noexcept {
    if (a.l[5] == 0) return true;
    return a.l[5] == ~u64(0) && (a.l[0] | a.l[1] | a.l[2] | a.l[3] | a.l[4]);
}

// a * b: exact when below 2^320 in magnitude, else the inf of its sign
// (0 times anything is 0: an infinite end stands for a finite value)
XInt xmul(const XInt& a, const XInt& b) noexcept {
    const int sa = a.sign(), sb = b.sign();
    if (sa == 0 || sb == 0) return kZero;
    if (a.inf || b.inf) return xi_inf(sa * sb);
    // (a factor 1 or -1: the other or its negation - what the product of the
    // magnitudes below makes of an operand of five limbs, the common case of
    // a linear reading's coefficients)
    if (const int u = unit(a); u && fits5(b)) return u > 0 ? b : xneg(b);
    if (const int u = unit(b); u && fits5(a)) return u > 0 ? a : xneg(a);
    u64 A[kSatLimbs], B[kSatLimbs];
    magnitude(a, A);
    magnitude(b, B);
    u32 nb = kSatLimbs;  // (B's limbs: most operands are short)
    while (nb > 1 && !B[nb - 1]) --nb;
    u64 P[2 * kSatLimbs] = {};
    for (u32 i = 0; i < kSatLimbs; ++i) {
        if (!A[i]) continue;
        u64 carry = 0;
        for (u32 j = 0; j < nb; ++j) {
            u128 t = u128(A[i]) * B[j] + P[i + j] + carry;
            P[i + j] = u64(t);
            carry = u64(t >> 64);
        }
        P[i + nb] = carry;
    }
    for (u32 k = kSatLimbs; k < 2 * kSatLimbs; ++k)
        if (P[k]) return xi_inf(sa * sb);
    XInt r{};
    for (u32 i = 0; i < kSatLimbs; ++i) r.l[i] = P[i];
    return sa * sb < 0 ? xneg(r) : r;
}
bool mul_exact(XInt& r, const XInt& a, const XInt& b) noexcept {
    if (a.inf || b.inf) return false;
    r = xmul(a, b);
    return r.inf == 0;
}

// c / d where d divides c: d 1 or -1, or both in an i64; 0 otherwise
XInt quotient(const XInt& c, const XInt& d) noexcept {
    if (c.inf || d.inf || d.zero()) return kZero;
    auto small = [](const XInt& x) {
        const u64 fill = i64(x.l[0]) < 0 ? ~u64(0) : 0;
        return x.l[1] == fill && x.l[2] == fill && x.l[3] == fill && x.l[4] == fill && x.l[5] == fill;
    };
    if (!small(d)) return kZero;
    const i64 b = i64(d.l[0]);
    if (b == 1) return c;
    if (b == -1) return xneg(c);
    if (!small(c) || i64(c.l[0]) % b) return kZero;
    return xi(i64(c.l[0]) / b);
}

// the bit length of a finite x >= 0
u32 bitlen(const XInt& x) noexcept {
    for (int i = kLimbs - 1; i >= 0; --i)
        if (x.l[i]) return u32(i) * 64 + 64 - u32(__builtin_clzll(x.l[i]));
    return 0;
}

// a finite x in [0, 2^256) as a word, and back
Word256 to_w(const XInt& x) noexcept { return Word256{{x.l[0], x.l[1], x.l[2], x.l[3]}}; }

// floor(x / 2^256) (x finite: |x| < 2^320, so it fits)
i128 window(const XInt& x) noexcept { return i128((u128(x.l[5]) << 64) | x.l[4]); }
// x mod 2^256 (floor)
XInt low_word(const XInt& x) noexcept {
    XInt r{};
    for (u32 i = 0; i < 4; ++i) r.l[i] = x.l[i];
    return r;
}
// j * 2^256 (|j| < 2^64)
XInt times_two256(i128 j) noexcept {
    XInt r{};
    const u128 u = u128(j);
    r.l[4] = u64(u);
    r.l[5] = u64(u >> 64);
    return r;
}

// an int Value (any size), True / False
XInt xi_value(Value v) noexcept {
    if (v.is_small()) return xi(v.small_val());
    if (v.is_bool()) return xi(v.is_true() ? 1 : 0);
    if (!v.is_big()) return xi_inf(1);  // (not an int: never asked)
    const NodeHeader* n = v.node();
    const bool negative = n->op != 0;
    if (n->size > kSatLimbs) return xi_inf(negative ? -1 : 1);
    static_assert(sizeof(mp_limb_t) == 8);
    const mp_limb_t* limbs = node_limbs(n);
    XInt x{};
    for (u32 i = 0; i < n->size; ++i) x.l[i] = limbs[i];  // (at most 5 limbs: below 2^320)
    return negative ? xneg(x) : x;
}

// an int Value as lot 2's linear forms read it: its word in [-2^255, 2^255)
XInt xi_signed(Value v) noexcept {
    if (v.is_small()) return xi(v.small_val());
    if (v.is_bool()) return xi(v.is_true() ? 1 : 0);
    XInt x = xi_word(word_of(v));
    if (x.l[3] >> 63) {
        for (u32 i = 4; i < kLimbs; ++i) x.l[i] = ~u64(0);
    }
    return x;
}

// the public side: infinities reported as +-2^600
EvmInt to_evmint(const XInt& x) {
    if (x.inf) {
        EvmInt big = EvmInt::pow2(600);
        return x.inf > 0 ? big : -big;
    }
    const bool negative = x.neg();
    u64 m[kSatLimbs];
    magnitude(x, m);
    if (!(m[1] | m[2] | m[3] | m[4]) && m[0] < (u64(1) << 63)) {
        const i64 s = i64(m[0]);
        return negative ? EvmInt(-s) : EvmInt(s);
    }
    mpz_class z;
    mpz_import(z.get_mpz_t(), kSatLimbs, -1, sizeof(u64), 0, 0, m);
    if (negative) mpz_neg(z.get_mpz_t(), z.get_mpz_t());
    return EvmInt(std::move(z));
}

// x ** e with x >= 0 finite, rounded up (+inf past 2^320)
XInt xpow_hi(const XInt& x, const XInt& e) noexcept {
    if (e.zero()) return kOne;
    if (x.zero()) return kZero;
    if (x == kOne) return kOne;
    // x >= 2: past 320 bits for any e >= 320
    if (!(e < xi(kSatBits))) return xi_inf(1);
    u64 n = e.l[0];
    XInt r = kOne, b = x;
    while (n) {
        if (n & 1) r = xmul(r, b);
        n >>= 1;
        if (n) b = xmul(b, b);
        if (r.inf) return r;
    }
    return r;
}
// rounded down: exact when finite (the only caller compares it with a word)
XInt xpow_lo(const XInt& x, const XInt& e) noexcept {
    XInt r = xpow_hi(x, e);
    return as_lo(r);
}

// ================================================================ XRange

struct XRange {
    XInt lo, hi;
};

constexpr XRange xr_point(const XInt& x) noexcept { return XRange{x, x}; }
constexpr XRange xr_word() noexcept { return XRange{kZero, kWordMax}; }
constexpr XRange xr_all() noexcept { return XRange{xi_inf(-1), xi_inf(1)}; }
XRange xr_bits(u32 n) noexcept { return XRange{kZero, n >= 256 ? kWordMax : xi_ones(n)}; }
XRange xr_of(i64 lo, i64 hi) noexcept { return XRange{xi(lo), xi(hi)}; }

bool xr_is_word(const XRange& r) noexcept { return r.lo.finite() && r.hi.finite() && !r.lo.neg() && r.hi <= kWordMax; }

// the intersection; nullopt when empty
std::optional<XRange> xr_meet(const XRange& a, const XRange& b) noexcept {
    XRange r{xmax(a.lo, b.lo), xmin(a.hi, b.hi)};
    if (r.hi < r.lo) return std::nullopt;
    return r;
}
// the intersection, or a when they don't meet (contradictory facts: the path
// is infeasible, any answer holds there - a stays the honest one)
XRange xr_narrow(const XRange& a, const XRange& b) noexcept {
    const XInt& lo = xmax(a.lo, b.lo);
    const XInt& hi = xmin(a.hi, b.hi);
    if (hi < lo) return a;
    return XRange{lo, hi};
}
XRange xr_hull(const XRange& a, const XRange& b) noexcept { return XRange{xmin(a.lo, b.lo), xmax(a.hi, b.hi)}; }
XRange xr_add(const XRange& a, const XRange& b) noexcept { return XRange{add_lo(a.lo, b.lo), add_hi(a.hi, b.hi)}; }
XRange xr_neg(const XRange& a) noexcept { return XRange{xneg(a.hi), xneg(a.lo)}; }
XRange xr_sub(const XRange& a, const XRange& b) noexcept { return xr_add(a, xr_neg(b)); }
XRange xr_shift(const XRange& a, const XInt& d) noexcept { return xr_add(a, xr_point(d)); }
// k times r, k finite
XRange xr_scale(const XRange& r, const XInt& k) noexcept {
    const int s = k.sign();
    if (s == 0) return xr_point(kZero);
    if (s > 0) return XRange{as_lo(xmul(k, r.lo)), as_hi(xmul(k, r.hi))};
    return XRange{as_lo(xmul(k, r.hi)), as_hi(xmul(k, r.lo))};
}
XRange xr_mul(const XRange& a, const XRange& b) noexcept {
    const XInt p[4] = {xmul(a.lo, b.lo), xmul(a.lo, b.hi), xmul(a.hi, b.lo), xmul(a.hi, b.hi)};
    XInt lo = p[0], hi = p[0];
    for (const XInt& x : p) {
        lo = xmin(lo, x);
        hi = xmax(hi, x);
    }
    return XRange{as_lo(lo), as_hi(hi)};
}
// the word an integer in r is: r moved into [0, 2^256) when it lies within
// one window, else any word
XRange xr_as_word(const XRange& r) noexcept {
    if (r.lo.inf || r.hi.inf) return xr_word();
    const i128 j = window(r.lo);
    if (window(r.hi) != j) return xr_word();
    return XRange{low_word(r.lo), low_word(r.hi)};
}
// the single window of r, when it has one
std::optional<i128> xr_window(const XRange& r) noexcept {
    if (r.lo.inf || r.hi.inf) return std::nullopt;
    const i128 j = window(r.lo);
    if (window(r.hi) != j) return std::nullopt;
    return j;
}
// a word range read as signed (two's complement)
XRange xr_signed(const XRange& w) noexcept {
    if (w.hi < kTwo255) return w;
    if (!(w.lo < kTwo255)) return XRange{add_lo(w.lo, xneg(kTwo256)), add_hi(w.hi, xneg(kTwo256))};
    return XRange{xneg(kTwo255), add_hi(kTwo255, xi(-1))};
}

SignRange sign_of(const XRange& r) noexcept { return SignRange{i8(r.lo.sign()), i8(r.hi.sign())}; }

Range to_range(const XRange& r) { return Range{to_evmint(r.lo), to_evmint(r.hi)}; }

// ================================================================ the context's state

// (r12) What a value is made of - its names (with what the variables set to a
// value that means the same everywhere are made of), its leaves, its reads -, each
// as one bit in either of two sets. A value has the bits of each value in it: what
// lacks some of x's has no x in it, and nothing a test says of x is about it.
struct Bits {
    u64 a = 0, b = 0;
    void add(u64 x) noexcept {
        x = map_hash(x);
        a |= u64(1) << (x >> 58);
        b |= u64(1) << ((x >> 52) & 63);
    }
    void add(const Bits& o) noexcept {
        a |= o.a;
        b |= o.b;
    }
    bool has(const Bits& o) const noexcept { return !(o.a & ~a) && !(o.b & ~b); }
};

// what the ranges assume of the trace (python set_variables, variants), and
// their memo tables (per top; without facts)
struct RangeState final : ModuleState {
    Memo<Key2, XRange> word_memo, int_memo;
    Memo<Value, Bits> bits_memo;
    Memo<Key2, u8> unchecked_memo;  // (a word, the state words too): 1: no, 2: yes
    // the variables: name -> (start << 32 | count) in var_values
    Memo<Value, u64> var_index;
    std::pmr::vector<Value> var_values;
    MemoSet<Value> cyclic, small;
    // the variables set to one value that means the same wherever it's read
    // (set_variables): what a sum may be read through, the facts applied in
    MemoSet<Value> stable;
    Memo<Value, u8> stable_memo;  // a value: 1 its meaning may change, 2 it can't
    bool vars_flagged = true;  // every variable has F_VAR (walks below them prune by it)
    std::vector<std::pair<i64, i64>> fixed_results;  // (set_fixed_results)
    // the variables whose values are being looked at (python _VISITING)
    SmallVec<Value, 8> visiting;

    // a compaction's imports
    std::pmr::vector<std::pair<Value, u64>> new_index;
    std::pmr::vector<Value> new_values, new_cyclic, new_small, new_stable;

    RangeState()
        : var_values(cx().budget.resource()),
          new_index(cx().budget.resource()),
          new_values(cx().budget.resource()),
          new_cyclic(cx().budget.resource()),
          new_small(cx().budget.resource()),
          new_stable(cx().budget.resource()) {}

    void clear_caches() override {
        word_memo.clear();
        int_memo.clear();
        unchecked_memo.clear();
        stable_memo.clear();
        bits_memo.clear();
        for (FactsBounds& l : lists) l = FactsBounds{};
    }

    Bits bits_of(Value v) {
        Bits r;
        if (v.nil() || v.is_int() || v.is_bool()) return r;
        if (const Bits* m = bits_memo.find(v)) return *m;
        check_stack();
        if (v.is_name()) {
            r.add(v.raw());
            if (!cyclic.contains(v))
                for (Value x : values_of(v))
                    if (stable_value(x)) r.add(bits_of(x));
        } else {
            if (!v.is_list() && !(v.is_expr() && is_pure(v.op()))) r.add(v.raw());
            if (v.is_expr() || v.is_list())
                for (Value x : v.children()) r.add(bits_of(x));
        }
        bits_memo.put(v, r);
        return r;
    }

    // (r12) What a list of facts bounds, made once for the questions asked with
    // that list - at one line, of many pairs of places (floored: each as it reads
    // with the facts' floors in place too, RangeQuery's). The newest first.
    struct Bounded {
        Value x;
        XRange r;
        Bits bits;
    };
    struct FactsBounds {
        u64 facts = 0;  // (Facts::identity)
        bool floored = false;
        std::vector<Bounded> all;
    };
    std::array<FactsBounds, 8> lists;
    u32 next_list = 0;
    const std::vector<Bounded>& bounds_of(const Facts& facts, bool floored) {
        for (const FactsBounds& l : lists)
            if (l.facts == facts.identity() && l.floored == floored) return l.all;
        FactsBounds l{facts.identity(), floored, {}};
        facts.each_bound([&](Value x, Value lo, Value hi) {
            const XRange r{xi_value(lo), xi_value(hi)};
            l.all.push_back(Bounded{x, r, bits_of(x)});
            if (!floored) return;
            if (const Value y = alg::floored(x, facts); y != x) l.all.push_back(Bounded{y, r, bits_of(y)});
        });
        FactsBounds& at = lists[next_list++ % lists.size()];
        at = std::move(l);
        return at.all;
    }

    // whether x means the same wherever it's read, as a variable's value: it
    // reads no state (F_VOLATILE) and every variable it mentions is stable
    // (a loop's variable, a name set_variables wasn't given: it may change)
    bool stable_value(Value x) {
        if (x.has_flags(F_VOLATILE)) return false;
        if (!x.has_flags(F_VAR)) return true;
        if (x.is_name()) return stable.contains(x);
        if (!x.is_expr() && !x.is_list()) return true;
        if (const u8* m = stable_memo.find(x)) return *m == 2;
        check_stack();
        bool ok = true;
        for (Value a : x.children())
            if (!stable_value(a)) {
                ok = false;
                break;
            }
        stable_memo.put(x, ok ? 2 : 1);
        return ok;
    }

    std::span<const Value> values_of(Value name) const noexcept {
        const u64* p = var_index.find(name);
        if (!p) return {};
        return std::span<const Value>(var_values.data() + (*p >> 32), usize(*p & 0xffffffffu));
    }
    bool is_var(Value name) const noexcept { return var_index.contains(name); }
    bool any_vars() const noexcept { return !var_index.empty(); }

    bool compact_prepare(Importer& imp) override {
        // (nothing to keep: the state is made again)
        if (var_index.empty() && small.empty()) return false;
        new_index.clear();
        new_values.clear();
        new_cyclic.clear();
        new_small.clear();
        new_stable.clear();
        for (Value v : var_values) new_values.push_back(imp(v));
        var_index.each([&](const Value& k, const u64& p) { new_index.emplace_back(imp(k), p); });
        cyclic.each([&](const Value& k) { new_cyclic.push_back(imp(k)); });
        small.each([&](const Value& k) { new_small.push_back(imp(k)); });
        stable.each([&](const Value& k) { new_stable.push_back(imp(k)); });
        return true;
    }
    void compact_commit() noexcept override {
        clear_caches();
        var_index.clear();
        cyclic.clear();
        small.clear();
        stable.clear();
        var_values.swap(new_values);
        // (the tables were just emptied: the inserts below reuse nothing that
        // can fail but the allocation, which a compaction's commit can't
        // report - the memo of a few names is small)
        try {
            for (auto& [k, p] : new_index) var_index.put(k, p);
            for (Value k : new_cyclic) cyclic.add(k);
            for (Value k : new_small) small.add(k);
            for (Value k : new_stable) stable.add(k);
        } catch (...) {
            // what's left: fewer facts about the variables, which is sound
            var_index.clear();
            var_values.clear();
            cyclic.clear();
            small.clear();
            stable.clear();
        }
        new_index.clear();
        new_values.clear();
        new_cyclic.clear();
        new_small.clear();
        new_stable.clear();
    }
    void compact_abort() noexcept override {
        new_index.clear();
        new_values.clear();
        new_cyclic.clear();
        new_small.clear();
        new_stable.clear();
    }
};

inline RangeState& rst() { return cx().state<RangeState>(); }

// a variable being looked at, for a scope
class Visiting {
public:
    Visiting(RangeState& s, Value name) : s_(s) { s_.visiting.push_back(name); }
    ~Visiting() { s_.visiting.pop_back(); }
    Visiting(const Visiting&) = delete;
    Visiting& operator=(const Visiting&) = delete;

private:
    RangeState& s_;
};

bool visiting(const RangeState& s, Value name) noexcept {
    for (Value v : s.visiting)
        if (v == name) return true;
    return false;
}

// ================================================================ readings

enum class Rd : u8 { Masks, Exact, Plain };  // python's masks=True, "exact", False
enum class Md : u8 { Word, Int };             // congruent to the word / python's integer
constexpr Rd kReadings[3] = {Rd::Masks, Rd::Exact, Rd::Plain};

constexpr i32 kSum = -2;
struct LinItem {
    u64 key;     // the atom's raw word; the bits a mask clears: its raw word | 8
    Value atom;  // the term, or the mask whose cleared bits these are
    i32 off;     // -1: the term's word; >= 0: the cleared bits, in [0, 2^off - 1]; kSum: the word of a sum a test bounds
    XInt k;      // the coefficient (exact)
};

struct Lin {
    XInt c = kZero;
    SmallVec<LinItem, 6> items;
    bool overflow = false;  // a coefficient past 2^320: the reading says nothing
    u32 masks = 0;          // masks read (the readings differ only then)

    void add_c(const XInt& x) noexcept {
        if (!add_exact(c, c, x)) overflow = true;
    }
    void add(u64 key, Value atom, i32 off, const XInt& k) {
        if (k.zero()) return;
        for (LinItem& it : items)
            if (it.key == key) {
                if (!add_exact(it.k, it.k, k)) overflow = true;
                return;
            }
        items.push_back(LinItem{key, atom, off, k});
    }
};

// python BOUNDED_SYMBOLS: what gas pays for, below 2^64 in any execution
bool bounded_leaf(Op op) noexcept {
    switch (op) {
        case Op::CALLDATASIZE:
        case Op::RETURNDATASIZE:
        case Op::CODESIZE:
        case Op::MSIZE:
        case Op::GAS:
            return true;
        default:
            return false;
    }
}

// a word the contract is given (python INPUTS)
bool is_input(Value v) noexcept {
    if (v.is_name(NameKind::PARAM)) return true;
    switch (v.op()) {
        case Op::CALLDATALOAD:
        case Op::CALLDATA_BYTES:
        case Op::RETURNDATA_BYTES:
            return v.is_expr();
        default:
            return false;
    }
}

// a word of the contract's state read whole - a storage slot (an array's
// length), a transient one: any word, 2^256 - 1 included
bool state_word(Value v) noexcept {
    if (v.is(Op::STORAGE, 3)) return v[0].is_small() && v[0].small_val() == 256 && v[1].is_small() && v[1].small_val() == 0;
    return v.is(Op::TLOAD, 1);
}

// what a word is computed from (python algebra.COMPUTED)
bool is_computed(Op op) noexcept {
    switch (op) {
        case Op::ADD: case Op::MUL: case Op::DIV: case Op::SDIV: case Op::MOD: case Op::SMOD:
        case Op::EXP: case Op::ADDMOD: case Op::MULMOD: case Op::SIGNEXTEND: case Op::AND:
        case Op::OR: case Op::XOR: case Op::NOT: case Op::MASK_SHL: case Op::SHL: case Op::SHR:
        case Op::SAR: case Op::BYTE: case Op::CLZ: case Op::MIN: case Op::MAX: case Op::SIZED:
        case Op::DATA:
            return true;
        default:
            return false;
    }
}

// a sum (python's add, and mul by a number): its terms are read, not it
bool is_sum(Value v) noexcept { return v.is(Op::ADD) || (v.is(Op::MUL) && v.size() >= 2 && v[0].is_int()); }

i64 clamp4096(i64 x) noexcept { return std::max<i64>(-4096, std::min<i64>(4096, x)); }

// The linear readings diff compares, by (value, reading, top), without facts:
// expand's Lin of the value and the window of its range - what they are made
// of is the context's (the variables set_variables installed, the words'
// ranges without facts, memoized: the same whenever asked, a variable's
// value read only where no cycle makes its reading depend on the order),
// cleared with the caches; a compaction drops the state. The pairs of
// positions the memory model compares are made of a few thousand values: a
// value is read once, not once per pair.
struct Side {
    XInt c;
    u32 first = 0, count = 0;  // its items: side_items[first, first + count)
    u32 masks = 0;
    bool overflow = false;
    bool windowed = false;  // its range lies within one window
    i128 window = 0;
};
struct SideState final : ModuleState {
    Memo<Key2, u32> index;  // (value, reading | top << 8) -> 1 + its place in sides
    std::pmr::vector<Side> sides;
    std::pmr::vector<LinItem> side_items;
    SideState() : sides(cx().budget.resource()), side_items(cx().budget.resource()) {}
    void clear_caches() override {
        index.clear();
        sides.clear();
        side_items.clear();
    }
};

}  // namespace

// ================================================================ the walk

struct RangeQuery::Impl {
    RangeState& st;
    // the facts' bounds (none: the context's memo tables are used)
    struct FB {
        Value x;
        XRange r;
        Bits bits;
    };
    SmallVec<FB, 8> fb;
    Memo<Value, u32> fb_index;  // x -> its place in fb + 1 (when fb is long)
    // what was asked with the facts: few words, most times
    class Asked {
    public:
        const XRange* find(const Key2& k) const noexcept {
            for (const Entry& e : few_)
                if (e.k == k) return &e.r;
            return few_.size() < kFew ? nullptr : many_.find(k);
        }
        void put(const Key2& k, const XRange& r) {
            for (Entry& e : few_)
                if (e.k == k) {
                    e.r = r;
                    return;
                }
            if (few_.size() < kFew)
                few_.push_back(Entry{k, r});
            else
                many_.put(k, r);
        }
        void clear() {
            few_.clear();
            many_.clear();
        }

    private:
        static constexpr usize kFew = 16;
        struct Entry {
            Key2 k;
            XRange r;
        };
        SmallVec<Entry, 8> few_;
        Memo<Key2, XRange> many_;
    };
    Asked word_local, int_local;
    u32 visits = 0;
    Impl* plain = nullptr;  // without the facts (past the budget)

    static constexpr u32 kFactsBudget = 4096;
    static constexpr u32 kAboutBudget = 2048;  // the nodes of `about` looked at
    static constexpr usize kLinearBounds = 16;  // past it, fb_index

    explicit Impl(const Facts* facts, std::span<const Value> about = {}, bool floored = false) : st(rst()) {
        // (the conditions' bounds and the variables' bits)
        if (!facts || !facts->any_bound()) return;
        Bits asked;
        for (Value v : about) asked.add(st.bits_of(v));
        MemoSet<Value> nodes;
        bool all = about.empty(), looked = all;
        for (const RangeState::Bounded& b : st.bounds_of(*facts, floored)) {
            if (!all && !asked.has(b.bits)) continue;
            if (!looked) {
                looked = true;
                all = !collect(about, nodes);
            }
            const Value x = b.x;
            if (all || nodes.contains(x)) add_bound(x, b.r, b.bits);
            if ((x.is(Op::ADD) || base_of(x) != x) && (all || terms_in(x, nodes))) add_sum(x, b.r, b.bits);
        }
        relate_sums();
    }
    // what the facts say is about v, or something in it (else its range is the
    // one it has without them, which the context remembers)
    bool concern(Value v) {
        const Bits w = st.bits_of(v);
        for (const FB& b : fb)
            if (w.has(b.bits)) return true;
        for (const FB& b : sums)
            if (w.has(b.bits)) return true;
        return false;
    }
    ~Impl() { delete plain; }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    // the nodes of what the questions are about (and the values of their
    // variables): false past kAboutBudget
    bool collect(std::span<const Value> about, MemoSet<Value>& nodes) {
        SmallVec<Value, 32> work(about);
        u32 budget = kAboutBudget;
        while (!work.empty()) {
            Value v = work.back();
            work.pop_back();
            if (!v.is_expr() && !v.is_leaf() && !v.is_name()) continue;
            if (!nodes.add(v)) continue;
            if (budget-- == 0) return false;
            if (v.is_name()) {
                // (a value whose meaning may change is ranged without the facts)
                for (Value x : st.values_of(v))
                    if (st.stable_value(x)) work.push_back(x);
            } else {
                for (Value a : v.children()) work.push_back(a);
                // (r12: a field moved, `(x & 7) << 5`, is read as so many times
                // the field where it is - expand -: what a test says of that one)
                if (v.is(Op::MASK_SHL, 4) && v[0].is_small() && v[1].is_small() && v[2].is_small() && v[2].small_val() != 0)
                    work.push_back(mk(Op::MASK_SHL, v[0], v[1], Value::small(0), v[3]));
            }
        }
        return true;
    }

    void add_bound(Value x, const XRange& r, const Bits& bits) {
        if (fb.size() < kLinearBounds) {
            for (FB& b : fb)
                if (b.x == x) {
                    b.r = xr_narrow(b.r, r);
                    return;
                }
            fb.push_back(FB{x, r, bits});
            if (fb.size() == kLinearBounds)
                for (usize i = 0; i < fb.size(); ++i) fb_index.put(fb[i].x, u32(i + 1));
            return;
        }
        u32& at = fb_index[x];
        if (at) {
            fb[at - 1].r = xr_narrow(fb[at - 1].r, r);
            return;
        }
        at = u32(fb.size() + 1);
        fb.push_back(FB{x, r, bits});
    }
    const XRange* bound_of(Value v) const noexcept {
        if (fb.size() >= kLinearBounds) {
            const u32* at = fb_index.find(v);
            return at ? &fb[*at - 1].r : nullptr;
        }
        for (const FB& b : fb)
            if (b.x == v) return &b.r;
        return nullptr;
    }
    // (r12) The sums the facts bound - a difference a test checked, `end -
    // start <= 2^64 - 1`; a place that was written, `p + ceil32(n) + 32` below
    // 2^64 -, and the multiples - `2 * n <= 2^64 - 1`, the words of an array of
    // pairs -: a reading that has k times one of them among its terms (`p + 32
    // * end - 32 * start + 504`, the end of the array; `p + ceil32(n) + 96`; `p
    // + 64 * n + 32`) has k times that sum's word there, mod 2^256: a word in
    // the sum's bounds, which the terms' own (any words) don't give.
    static constexpr usize kMaxSums = 12;
    SmallVec<FB, 2> sums;
    static Value base_of(Value t) { return t.is(Op::MUL, 2) && t[0].is_int() ? t[1] : t; }
    static bool terms_in(Value x, const MemoSet<Value>& nodes) {
        if (!x.is(Op::ADD)) return nodes.contains(base_of(x));
        u32 n = 0;
        for (Value t : x.args()) {
            if (t.is_int()) continue;
            if (!nodes.contains(base_of(t))) return false;
            ++n;
        }
        return n >= 1;
    }
    void add_sum(Value x, const XRange& r, const Bits& bits) {
        for (FB& b : sums)
            if (b.x == x) {
                b.r = xr_narrow(b.r, r);
                return;
            }
        if (sums.size() < kMaxSums) sums.push_back(FB{x, r, bits});
    }
    // Sums of the same terms, a constant apart - the end of what a line reads,
    // `32 * n + 32` below 2^64, and the length of what one before wrote, `32 * n
    // - 32` -: each within the other's bounds moved by that constant, mod 2^256,
    // where one window of theirs meets its own. (A reading takes one of them for
    // its terms: what it says is then what both say.)
    void relate_sums() {
        const auto terms = [](const Value& x) {
            if (!x.is(Op::ADD)) return std::span<const Value>(&x, 1);
            return x.args().subspan(x[0].is_int() ? 1 : 0);
        };
        const auto constant = [](Value x) { return x.is(Op::ADD) && x[0].is_int() ? xi_value(x[0]) : kZero; };
        for (usize round = 0; round < 2 && sums.size() > 1; ++round)
            for (const FB& a : sums)
                for (FB& b : sums) {
                    if (&a == &b || !std::ranges::equal(terms(a.x), terms(b.x))) continue;
                    const XRange r = xr_sub(xr_shift(a.r, constant(b.x)), xr_point(constant(a.x)));
                    std::optional<XRange> one;
                    u32 found = 0;
                    for (int j = -1; j <= 1; ++j)
                        if (const auto m = xr_meet(b.r, xr_shift(r, times_two256(j)))) {
                            one = m;
                            ++found;
                        }
                    if (found == 1) b.r = *one;
                }
    }
    const XRange* sum_bound(Value x) const noexcept {
        for (const FB& b : sums)
            if (b.x == x) return &b.r;
        return nullptr;
    }
    // the terms of each of them in a reading, once: what a mask in one reads is
    // a word, asked in turn - and that word's reading would fold the same sums
    // again, without an end. Read as if there were none, the words asked then
    // forgotten: those the question asks have them.
    struct SumForms {
        Rd rd;
        Top top;
        std::vector<Lin> x;
    };
    std::vector<std::unique_ptr<SumForms>> forms_;
    bool reading_sums = false;
    const std::vector<Lin>& sum_forms(Rd rd, Top top) {
        for (const auto& f : forms_)
            if (f->rd == rd && f->top == top) return f->x;
        auto f = std::make_unique<SumForms>(SumForms{rd, top, {}});
        f->x.resize(sums.size());
        reading_sums = true;
        for (usize i = 0; i < sums.size(); ++i) expand(sums[i].x, kOne, rd, Md::Word, top, f->x[i]);
        reading_sums = false;
        word_local.clear();
        int_local.clear();
        forms_.push_back(std::move(f));
        return forms_.back()->x;
    }
    // acc (a word's reading) with those parts as the sums' words; false when
    // it has none. For the decisions about positions alone: a test decided by
    // it on one path and not on the others of the same code would split what
    // the paths share (a float's exponent, `x + 16383 < 16496` past another
    // test of that sum: the rest of the routine written once for each path)
    // parts: the sums of the fewest terms first, else those of the most: of 576
    // + 32 * n below 2^64 (the place of a write that ran) and 32 * n below 2^64
    // (the length of another), the first says nothing of the least it is, the
    // second that it is 576 at least - each order alone loses what the other
    // gives, both are asked
    bool fold_sums(Lin& acc, Rd rd, Top top, bool parts) {
        if (!is_memory(top) || sums.empty() || reading_sums || acc.overflow || acc.items.empty()) return false;
        const std::vector<Lin>& forms = sum_forms(rd, top);
        SmallVec<u32, 16> order;
        for (u32 i = 0; i < sums.size(); ++i) order.push_back(i);
        const auto terms = [&](u32 i) { return sums[i].x.is(Op::ADD) ? sums[i].x.size() : 1u; };
        std::stable_sort(order.begin(), order.end(),
                         [&](u32 a, u32 b) { return parts ? terms(a) < terms(b) : terms(a) > terms(b); });
        auto coeff = [&](u64 key) -> const XInt* {
            for (const LinItem& it : acc.items)
                if (it.key == key) return &it.k;
            return nullptr;
        };
        bool any = false;
        for (const u32 i : order) {
            const FB& b = sums[i];
            const Lin& x = forms[i];
            if (x.overflow || x.items.empty()) continue;
            // (k: by its first term - 64 * n + 64 * m has 32 times the sum 2 * n
            // + 2 * m a test bounds, the length of the array of pairs it is)
            const XInt* c0 = coeff(x.items[0].key);
            const XInt k = c0 ? quotient(*c0, x.items[0].k) : kZero;
            if (k.zero()) continue;
            bool holds = true;
            XInt t;
            for (const LinItem& it : x.items) {
                const XInt* c = coeff(it.key);
                holds = holds && c && mul_exact(t, k, it.k) && *c == t;
            }
            if (!holds || !mul_exact(t, k, xneg(x.c))) continue;
            acc.add_c(t);
            for (const LinItem& it : x.items) acc.add(it.key, it.atom, it.off, xneg(xmul(k, it.k)));
            acc.add(b.x.raw(), b.x, kSum, k);
            any = true;
        }
        return any && !acc.overflow;
    }

    bool with_facts() const noexcept { return !fb.empty() || !sums.empty(); }
    Impl& no_facts() {
        if (!plain) plain = new Impl(nullptr);
        return *plain;
    }

    // ---- words ----

    XRange word(Value v, Top top) {
        if (v.is_int()) return xr_point(xi_word(word_of(v)));
        if (v.is_bool()) return xr_point(xi(v.is_true() ? 1 : 0));
        if (!v.is_expr() && !v.is_leaf() && !v.is_name()) return xr_word();
        const Key2 key{v.raw(), u64(top)};
        if (const XRange* r = with_facts() ? word_local.find(key) : st.word_memo.find(key)) return *r;
        if (with_facts() && (!concern(v) || ++visits > kFactsBudget)) return no_facts().word(v, top);
        check_stack();
        XRange r = compute_word(v, top);
        if (with_facts())
            word_local.put(key, r);
        else
            st.word_memo.put(key, r);
        return r;
    }

    XRange compute_word(Value v, Top top) {
        XRange r = xr_word();
        if (v.is_leaf()) {
            const Op op = v.op();
            if (bounded_leaf(op)) {
                r = xr_bits(64);
            } else if (info(op).sort == Sort::Bool) {
                r = xr_bits(1);
            } else {
                switch (op) {
                    case Op::ADDRESS: case Op::CALLER: case Op::ORIGIN: case Op::COINBASE:
                    case Op::CREATE_ADDRESS:
                        r = xr_bits(160);  // an address: 20 bytes
                        break;
                    default:
                        break;
                }
            }
        } else if (v.is_name()) {
            if (v.is_name(NameKind::MSIZE_VAR)) {
                r = xr_bits(64);
            } else if (st.is_var(v)) {
                r = var_range(v, top);
            }
        } else {
            r = structural(v, top);
            if (is_sum(v) || (v.is(Op::MASK_SHL, 4) && v[0].is_small() && v[1].is_small() && v[2].is_small()))
                r = xr_narrow(r, readings_word(v, top));
            const u32 b = max_bits(v);
            if (b < 256) r = xr_narrow(r, xr_bits(b));
        }
        if (with_facts()) {
            if (const XRange* b = bound_of(v)) r = xr_narrow(r, *b);
            // (r12: a field moved up whole, `(x & 7) << 5`: 32 times what is said of
            // the field where it is)
            if (v.is(Op::MASK_SHL, 4) && v[0].is_small() && v[1].is_small() && v[2].is_small() && v[2].small_val() > 0 && v[1].small_val() >= 0 &&
                v[0].small_val() + v[1].small_val() + v[2].small_val() <= 256)
                if (const XRange* b = bound_of(mk(Op::MASK_SHL, v[0], v[1], Value::small(0), v[3])); b && !b->lo.neg() && b->hi.finite() && b->hi <= kWordMax) {
                    const XInt f = xi_pow2(u32(v[2].small_val()));
                    if (const XInt hi = xmul(b->hi, f); hi.finite() && hi <= kWordMax) r = xr_narrow(r, XRange{xmul(b->lo, f), hi});
                }
        }
        if (is_memory(top) && !is_sum(v)) r = clamp_memory(v, r, top == Top::MemoryState);
        return r;
    }

    // python _term_range_of: with MEMORY_TOP, a term of an address or a size
    // is below it - unless it's made of what may not be a word, or of what
    // the contract is given unchecked, but for the words known to be small
    XRange clamp_memory(Value t, const XRange& r, bool state) {
        static constexpr XInt kMemTop = xi_ones(64);
        if (!(r.lo <= kMemTop)) return r;
        if (!r.hi.inf && r.hi <= kMemTop) return r;
        if (!st.small.contains(t) && (of_wrapped(t) || unchecked_of(t, state))) return r;
        return XRange{r.lo, kMemTop};
    }

    // python _of_wrapped: t is a word made of what may not be one (a mask
    // of -x...): an operand whose integer isn't a word
    bool of_wrapped(Value t) {
        auto wrapped = [&](Value a) {
            if (a.is_int()) {
                const XInt x = xi_value(a);
                return x.neg() || kWordMax < x;
            }
            return !xr_is_word(intv(a, Top::Word));
        };
        if (t.is(Op::MASK_SHL, 4)) return wrapped(t[3]);
        switch (t.op()) {
            case Op::DIV: case Op::MOD: case Op::AND: case Op::OR: case Op::XOR: case Op::MIN: case Op::MAX:
                if (!t.is_expr()) return false;
                for (Value a : t.args())
                    if (wrapped(a)) return true;
                return false;
            default:
                return false;
        }
    }

    bool unchecked_of(Value t, bool state = false);

    // python's: the union of the ranges of the values it's set to. A value
    // that reads state is read where the variable is set: the facts (of
    // here) say nothing of it - its range without them
    XRange var_range(Value name, Top top) {
        if (st.cyclic.contains(name) || visiting(st, name)) return xr_word();
        std::span<const Value> vals = st.values_of(name);
        if (vals.empty()) return xr_word();
        Visiting guard(st, name);
        auto value_range = [&](Value x) {
            return with_facts() && !st.stable_value(x) ? no_facts().word(x, top) : word(x, top);
        };
        XRange r = value_range(vals[0]);
        for (usize i = 1; i < vals.size(); ++i) {
            poll();
            r = xr_hull(r, value_range(vals[i]));
        }
        return r;
    }

    XRange structural(Value v, Top top);
    XRange mask_range(Value v);

    // the linear readings of a sum or a mask, as words
    XRange readings_word(Value v, Top top) {
        XRange best = xr_word();
        for (Rd rd : kReadings) {
            if (v.is(Op::MASK_SHL) && !mask_readable(v, rd, Md::Word, top)) continue;
            Lin acc;
            expand(v, kOne, rd, Md::Word, top, acc);
            if (!acc.overflow) best = xr_narrow(best, xr_as_word(lin_range(acc, top)));
            const u32 masks = acc.masks;
            for (const bool parts : {false, true}) {
                Lin folded = acc;
                if (fold_sums(folded, rd, top, parts)) best = xr_narrow(best, xr_as_word(lin_range(folded, top)));
                if (sums.size() < 2) break;
            }
            if (masks == 0) break;  // the other readings read no more
        }
        return best;
    }

    // ---- python's integers ----

    XRange intv(Value v, Top top) {
        if (v.is_int()) return xr_point(xi_signed(v));
        if (v.is_bool()) return xr_point(xi(v.is_true() ? 1 : 0));
        if (!is_sum(v) && !v.is(Op::MASK_SHL, 4)) return word(v, top);
        const Key2 key{v.raw(), u64(top)};
        if (const XRange* r = with_facts() ? int_local.find(key) : st.int_memo.find(key)) return *r;
        if (with_facts() && (!concern(v) || ++visits > kFactsBudget)) return no_facts().intv(v, top);
        check_stack();
        XRange best = v.is(Op::MASK_SHL) ? word(v, top) : xr_all();
        for (Rd rd : kReadings) {
            if (v.is(Op::MASK_SHL) && !mask_readable(v, rd, Md::Int, top)) continue;
            Lin acc;
            expand(v, kOne, rd, Md::Int, top, acc);
            if (!acc.overflow) best = xr_narrow(best, lin_range(acc, top));
            if (acc.masks == 0) break;
        }
        if (with_facts())
            int_local.put(key, best);
        else
            st.int_memo.put(key, best);
        return best;
    }

    XRange int_linear(const Linear& l, Top top) {
        XRange best = xr_all();
        for (Rd rd : kReadings) {
            Lin acc;
            acc.add_c(xi_value(l.constant));
            for (const LinTerm& t : l.terms) expand(t.term, xi_value(t.coeff), rd, Md::Int, top, acc);
            if (!acc.overflow) best = xr_narrow(best, lin_range(acc, top));
            if (acc.masks == 0) break;
        }
        return best;
    }

    // ---- the readings ----

    // MASK_SHL(size, off, shl, y) read as 2^shl * (y - d) (rd: which masks;
    // Md::Word: y below 2^(off + size) as a word - a congruence; Md::Int:
    // python's, y's integer a word below 2^(off + size), the result below
    // 2^256 - the integer exactly)
    bool mask_readable(Value v, Rd rd, Md md, Top top) {
        if (rd == Rd::Plain) return false;
        auto m = as_mask(v);
        if (!m || !m->concrete()) return false;
        const i64 size = m->isize(), off = m->ioff(), shl = m->ishl();
        if (size <= 0 || off < 0 || shl < 0 || off > 16) return false;
        if (rd == Rd::Exact && off != 0) return false;
        if (off + size > 256 || shl > 256) return false;
        if (may_be_wide(m->x)) return false;
        if (md == Md::Word) {
            if (off + size >= 256) return true;
            return word(m->x, top).hi < xi_pow2(u32(off + size));
        }
        const XRange y = intv(m->x, top);
        if (y.lo.inf || y.hi.inf || y.lo.neg()) return false;
        if (!(y.hi < xi_pow2(u32(off + size)))) return false;
        const XInt top_bits = xmul(y.hi, xi_pow2(u32(shl)));
        return top_bits.finite() && top_bits <= kWordMax;
    }

    // the key of the bits below off that the masks of y at off clear: the
    // raw word of the widest of them, in place, | 8
    static u64 cleared_key(Value y, i64 off) {
        return mk(Op::MASK_SHL, Value::small(256 - off), Value::small(off), Value::small(0), y).raw() | 8;
    }
    // m, a concrete field of y moved down to bit 0 (MASK_SHL(size, off,
    // -off, y), 0 < off <= 16), as the field in place (shl 0); nil otherwise
    static Value field_in_place(Value m) {
        if (!(m[0].is_small() && m[1].is_small() && m[2].is_small())) return Value();
        const i64 off = m[1].small_val();
        if (off <= 0 || off > 16 || m[2].small_val() != -off) return Value();
        return mk(Op::MASK_SHL, m[0], m[1], Value::small(0), m[3]);
    }

    // (r12) m, a concrete field of y moved to bit k (MASK_SHL(size, off, k -
    // off, y), 0 < k: 2^k times the field, a word far below 2^255), as the
    // field moved down to bit 0; nil otherwise, and for a field left in place
    static Value field_at_zero(Value m, i64& k) {
        if (!(m[0].is_small() && m[1].is_small() && m[2].is_small())) return Value();
        const i64 size = m[0].small_val(), off = m[1].small_val(), shl = m[2].small_val();
        k = off + shl;
        if (size <= 0 || off < 0 || shl == 0 || k <= 0 || off + size > 256 || size + k > 128) return Value();
        return mk(Op::MASK_SHL, m[0], m[1], Value::small(-off), m[3]);
    }

    // acc += mult * (v's reading)
    void expand(Value v, const XInt& mult, Rd rd, Md md, Top top, Lin& acc) {
        check_stack();
        if (acc.overflow) return;
        if (v.is_int() || v.is_bool()) {
            // (python's integers: lot 2's, a word in [-2^255, 2^255); a word
            // reading takes any representative)
            XInt t;
            if (!mul_exact(t, mult, md == Md::Int ? xi_signed(v) : xi_value(v)))
                acc.overflow = true;
            else
                acc.add_c(t);
            return;
        }
        if (v.is_name() && st.is_var(v) && !st.cyclic.contains(v) && !visiting(st, v)) {
            // a variable set to one value is that value (python's
            // cleanup_vars replaces it) - when that value is stable: it is
            // read where the variable is set, the same expression here may
            // mean something else since (tmp8 = mem[64] before the free
            // memory pointer moves is no mem[64] after; tmp5 = loop7 + 1 is
            // no loop7 + 1 once loop7 moved); its integer only when that's a
            // word
            std::span<const Value> vals = st.values_of(v);
            if (vals.size() == 1 && st.stable.contains(v) && (md == Md::Word || xr_is_word(intv(vals[0], top)))) {
                Visiting guard(st, v);
                expand(vals[0], mult, rd, md, top, acc);
                return;
            }
        }
        if (v.is_expr()) {
            switch (v.op()) {
                case Op::ADD:
                    for (Value t : v.args()) {
                        expand(t, mult, rd, md, top, acc);
                        if (acc.overflow) return;
                    }
                    return;
                case Op::MUL:
                    // k times a field moved down to bit 0, k a multiple of
                    // 2^off (the sums' normal form of an odd multiple of a
                    // field: 96 * (x + 31 >> 5) is 3 * ceil32(x)): k / 2^off
                    // times the field in place, read as the masks are
                    if (v.size() == 2 && v[0].is_small() && v[1].is(Op::MASK_SHL, 4)) {
                        if (const Value m0 = field_in_place(v[1]); !m0.nil()) {
                            const i64 off = m0[1].small_val(), kk = v[0].small_val();
                            if ((kk & ((i64(1) << off) - 1)) == 0 && mask_readable(m0, rd, md, top)) {
                                XInt k;
                                if (!mul_exact(k, mult, xi(kk >> off))) {
                                    acc.overflow = true;
                                    return;
                                }
                                expand(m0, k, rd, md, top, acc);
                                return;
                            }
                        }
                    }
                    if (v.size() >= 2 && v[0].is_int()) {
                        XInt k;
                        if (!mul_exact(k, mult, md == Md::Int ? xi_signed(v[0]) : xi_value(v[0]))) {
                            acc.overflow = true;
                            return;
                        }
                        if (v.size() == 2) {
                            expand(v[1], k, rd, md, top, acc);
                            return;
                        }
                        // k times a product of several factors: lot 2's base
                        Linear l = linear(v);
                        XInt c;
                        if (!mul_exact(c, mult, xi_value(l.constant))) {
                            acc.overflow = true;
                            return;
                        }
                        acc.add_c(c);
                        for (const LinTerm& t : l.terms) {
                            XInt kt;
                            if (!mul_exact(kt, mult, xi_value(t.coeff))) {
                                acc.overflow = true;
                                return;
                            }
                            if (t.term == v) {
                                acc.add(v.raw(), v, -1, kt);
                            } else {
                                expand(t.term, kt, rd, md, top, acc);
                            }
                        }
                        return;
                    }
                    break;
                case Op::MASK_SHL:
                    if (mask_readable(v, rd, md, top)) {
                        const i64 off = v[1].small_val(), shl = v[2].small_val();
                        XInt k;
                        if (!mul_exact(k, mult, xi_pow2(u32(shl)))) {
                            acc.overflow = true;
                            return;
                        }
                        ++acc.masks;
                        expand(v[3], k, rd, md, top, acc);
                        // (d, the bits below off of y: one atom for every
                        // mask of y at this offset, whatever its size and
                        // its shift - 2 * ceil32(x), cut to 250 bits, less
                        // ceil32(x) twice is 0)
                        if (off > 0) acc.add(cleared_key(v[3], off), v, i32(off), xneg(k));
                        return;
                    }
                    // (r12) a field of a word moved to bit k, not to bit 0
                    // nor left in place - 32 * (x >> 248), 64 * (x >> 248)
                    // each one mask, `uint32(x) << 7` how 128 * uint32(x) is
                    // written -: 2^k times the field at bit 0, the same integer:
                    // the first at most the second, every multiple of a field
                    // one atom (an array of n words, 32 * n, and what n
                    // iterations allocated)
                    if (rd != Rd::Plain) {
                        i64 at = 0;
                        if (const Value f0 = field_at_zero(v, at); !f0.nil()) {
                            XInt k;
                            if (!mul_exact(k, mult, xi_pow2(u32(at)))) {
                                acc.overflow = true;
                                return;
                            }
                            ++acc.masks;
                            expand(f0, k, rd, md, top, acc);
                            return;
                        }
                    }
                    break;
                default:
                    break;
            }
        }
        acc.add(v.raw(), v, -1, mult);
    }

    XRange atom_range(const LinItem& it, Top top) {
        if (it.off >= 0) return XRange{kZero, xi_ones(u32(it.off))};
        if (it.off == kSum)
            if (const XRange* b = sum_bound(it.atom)) return *b;
        return word(it.atom, top);
    }

    XRange lin_range(const Lin& acc, Top top) {
        if (acc.overflow) return xr_all();
        XRange r = xr_point(acc.c);
        for (const LinItem& it : acc.items) {
            const XRange a = atom_range(it, top);
            // (xr_add(r, xr_scale(a, it.k)): a coefficient 1 or -1 needs no
            // product, nor the copies)
            if (const int u = unit(it.k); u > 0) {
                move_lo(r.lo, a.lo);
                move_hi(r.hi, a.hi);
            } else if (u < 0) {
                back_lo(r.lo, a.hi);
                back_hi(r.hi, a.lo);
            } else {
                const XRange k = xr_scale(a, it.k);
                move_lo(r.lo, k.lo);
                move_hi(r.hi, k.hi);
            }
        }
        return r;
    }

    // ---- differences ----

    // v's reading rd, without facts (SideState): its place in the state's sides
    u32 side(Value v, Rd rd, Top top) {
        const Key2 key{v.raw(), u64(rd) | (u64(top) << 8)};
        if (const u32* k = cx().state<SideState>().index.find(key)) return *k - 1;
        Lin acc;
        expand(v, kOne, rd, Md::Word, top, acc);
        Side s;
        s.c = acc.c;
        s.masks = acc.masks;
        s.overflow = acc.overflow;
        if (!acc.overflow)
            if (const auto j = xr_window(lin_range(acc, top))) {
                s.windowed = true;
                s.window = *j;
            }
        SideState& ss = cx().state<SideState>();
        s.first = u32(ss.side_items.size());
        s.count = u32(acc.items.size());
        for (const LinItem& it : acc.items) ss.side_items.push_back(it);
        ss.sides.push_back(s);
        ss.index.put(key, u32(ss.sides.size()));
        return u32(ss.sides.size() - 1);
    }

    // word(b) - word(a), an integer
    XRange diff(Value a, Value b, Top top) {
        if (a == b) return xr_point(kZero);
        const XRange ra = word(a, top), rb = word(b, top);
        XRange best = xr_sub(rb, ra);
        if (!with_facts() && !a.nil() && !b.nil()) {
            // (each reading of a and b made once - SideState - and combined
            // as below: ld = lb - la, lb's items first, in their order)
            for (Rd rd : kReadings) {
                const u32 ia = side(a, rd, top), ib = side(b, rd, top);
                const SideState& ss = cx().state<SideState>();
                const Side &sa = ss.sides[ia], &sb = ss.sides[ib];
                const u32 masks = sa.masks + sb.masks;
                if (!sa.overflow && !sb.overflow && sa.windowed && sb.windowed) {
                    Lin ld;
                    ld.c = sb.c;
                    ld.masks = sb.masks;
                    for (u32 i = 0; i < sb.count; ++i) ld.items.push_back(ss.side_items[sb.first + i]);
                    ld.add_c(xneg(sa.c));
                    for (u32 i = 0; i < sa.count; ++i) {
                        const LinItem& it = ss.side_items[sa.first + i];
                        ld.add(it.key, it.atom, it.off, xneg(it.k));
                    }
                    if (!ld.overflow) {
                        XRange d = lin_range(ld, top);
                        if (const i128 w = sb.window - sa.window) d = xr_shift(d, xneg(times_two256(w)));
                        best = xr_narrow(best, d);
                    }
                }
                if (masks == 0) break;
            }
            return best;
        }
        for (Rd rd : kReadings) {
            Lin la, lb;
            expand(a, kOne, rd, Md::Word, top, la);
            expand(b, kOne, rd, Md::Word, top, lb);
            const u32 masks = la.masks + lb.masks;
            auto narrow = [&](const Lin& x, const Lin& y) {
                if (x.overflow || y.overflow) return;
                const auto jx = xr_window(lin_range(x, top)), jy = xr_window(lin_range(y, top));
                if (!jx || !jy) return;
                Lin ld = y;
                ld.add_c(xneg(x.c));
                for (const LinItem& it : x.items) ld.add(it.key, it.atom, it.off, xneg(it.k));
                if (ld.overflow) return;
                XRange d = lin_range(ld, top);
                if (const i128 w = *jy - *jx) d = xr_shift(d, xneg(times_two256(w)));
                best = xr_narrow(best, d);
            };
            narrow(la, lb);
            // (the sums the facts bound: in one of the two, or in both)
            for (const bool parts : {false, true}) {
                if (sums.empty() || (parts && sums.size() < 2)) break;
                Lin fa = la, fb = lb;
                const bool a_has = fold_sums(fa, rd, top, parts), b_has = fold_sums(fb, rd, top, parts);
                if (a_has || b_has) narrow(fa, fb);
            }
            // (or in their difference: `p + 96 * n + 224` less `p + 64 * n + 256`
            // is the 32 * n - 32 bytes a copy wrote, whatever bounds the two
            // places have of their own - each a sum of its own in the readings
            // above. It is the difference mod 2^256: taken where the bounds
            // found so far leave one number for it)
            if (!sums.empty() && !la.overflow && !lb.overflow) {
                Lin ld = lb;
                ld.add_c(xneg(la.c));
                for (const LinItem& it : la.items) ld.add(it.key, it.atom, it.off, xneg(it.k));
                if (!ld.overflow && fold_sums(ld, rd, top, true)) {
                    const XRange r = lin_range(ld, top);
                    std::optional<XRange> one;
                    // (within one word of 0, less than one wide: every
                    // number that far from it is one of these)
                    const bool near = r.lo.finite() && r.hi.finite() && xneg(kTwo256) <= r.lo && r.hi <= kTwo256 &&
                                      xr_sub(xr_point(r.hi), xr_point(r.lo)).hi < kTwo256;
                    u32 found = near ? 0 : 2;
                    for (int j = -2; j <= 2 && found < 2; ++j)
                        if (const auto m = xr_meet(best, xr_shift(r, times_two256(j)))) {
                            one = m;
                            ++found;
                        }
                    if (found == 1) best = *one;
                }
            }
            if (masks == 0) break;
        }
        return best;
    }

    // I(b) - I(a), python's integers
    XRange int_diff(Value a, Value b, Top top) {
        if (a == b) return xr_point(kZero);
        XRange best = xr_sub(intv(b, top), intv(a, top));
        for (Rd rd : kReadings) {
            Lin ld;
            expand(b, kOne, rd, Md::Int, top, ld);
            expand(a, xi(-1), rd, Md::Int, top, ld);
            if (!ld.overflow) best = xr_narrow(best, lin_range(ld, top));
            if (ld.masks == 0) break;
        }
        return best;
    }

    // ---- the decisions ----

    Tri lt(Value a, Value b, Top top) {
        const SignRange s = sign_of(diff(a, b, top));
        if (s.pos()) return Tri::True;
        if (s.nonpos()) return Tri::False;
        return Tri::None;
    }
    Tri le(Value a, Value b, Top top) {
        const SignRange s = sign_of(diff(a, b, top));
        if (s.nonneg()) return Tri::True;
        if (s.neg()) return Tri::False;
        return Tri::None;
    }
    Tri eq(Value a, Value b, Top top) {
        if (a == b) return Tri::True;
        if (auto c = const_diff(a, b)) return tri(int_sign(*c) == 0);
        const SignRange s = sign_of(diff(a, b, top));
        if (s.zero()) return Tri::True;
        if (s.nonzero()) return Tri::False;
        return Tri::None;
    }
    // signed: both in the same half, the unsigned order; else the signed ranges
    Tri slt(Value a, Value b, Top top, bool strict) {
        const XRange wa = word(a, top), wb = word(b, top);
        const bool la = wa.hi < kTwo255, lb = wb.hi < kTwo255;
        const bool ha = !(wa.lo < kTwo255), hb = !(wb.lo < kTwo255);
        if ((la && lb) || (ha && hb)) return strict ? lt(a, b, top) : le(a, b, top);
        const XRange sa = xr_signed(wa), sb = xr_signed(wb);
        if (strict) {
            if (sa.hi < sb.lo) return Tri::True;
            if (sb.hi <= sa.lo) return Tri::False;
        } else {
            if (sa.hi <= sb.lo) return Tri::True;
            if (sb.hi < sa.lo) return Tri::False;
        }
        return Tri::None;
    }
    Tri nonzero(Value v, Top top) {
        const XRange r = word(v, top);
        if (r.lo.sign() > 0) return Tri::True;
        if (r.hi.zero()) return Tri::False;
        return Tri::None;
    }
    // (the readings diff compares: each at 0 or more, far from the window's end)
    bool steady(Value v, Top top) {
        for (Rd rd : kReadings) {
            Lin acc;
            expand(v, kOne, rd, Md::Word, top, acc);
            if (acc.overflow) return false;
            const XRange r = lin_range(acc, top);
            if (r.lo.inf || r.lo.neg() || r.hi.inf || !(r.hi < kTwo254)) return false;
            if (acc.masks == 0) break;
        }
        return true;
    }
    std::vector<LooseTerms> loose_terms(Value a, Value b, Top top) {
        static constexpr XInt kFar = xi_pow2(41), kLoose = xi_pow2(63);
        std::vector<LooseTerms> all;
        for (Rd rd : kReadings) {
            Lin la, lb;
            expand(a, kOne, rd, Md::Word, top, la);
            expand(b, kOne, rd, Md::Word, top, lb);
            const u32 masks = la.masks + lb.masks;
            lb.add_c(xneg(la.c));
            for (const LinItem& it : la.items) lb.add(it.key, it.atom, it.off, xneg(it.k));
            if (la.overflow || lb.overflow) return {};
            const XRange d = lin_range(lb, top);
            if (!(d.lo.inf || d.lo < xneg(kFar)) || !(d.hi.inf || kFar < d.hi)) return {};
            LooseTerms t;
            for (const LinItem& it : lb.items) {
                if (it.k.zero() || it.off >= 0) continue;
                const XRange r = atom_range(it, top);
                if (r.hi.inf || !(r.hi < kLoose)) (it.k.neg() ? t.down : t.up).push_back(it.atom);
            }
            if (t.up.empty() || t.down.empty()) return {};
            all.push_back(t);
            if (masks == 0) break;
        }
        return all;
    }
};

// python unchecked(t, _VARIABLES, _SMALL), remembered (only what holds
// whatever the variables being looked at: a yes, or a no found with none)
bool RangeQuery::Impl::unchecked_of(Value t, bool state) {
    struct Walk {
        RangeState& st;
        SmallVec<Value, 8> seen;
        bool hit = false;  // a variable already seen was met: a no isn't final
        bool state = false;  // the words of the contract's state are unchecked too
        Impl& words;       // (the ranges of what they compute, no facts)
        bool run(Value e) {
            check_stack();
            if (!e.is_expr() && !e.is_name()) return false;
            if (st.small.contains(e)) return false;
            if (const u8* m = st.unchecked_memo.find(Key2{e.raw(), u64(state)})) return *m == 2;
            if (is_input(e) || (state && state_word(e))) return true;
            bool r = false;
            if (e.is_name()) {
                if (!st.is_var(e)) return false;
                for (Value s : seen)
                    if (s == e) {
                        hit = true;
                        return false;
                    }
                seen.push_back(e);
                for (Value v : st.values_of(e))
                    if (run(v)) {
                        r = true;
                        break;
                    }
            } else if (is_computed(e.op())) {
                // (nothing below that reads calldata, a call's result or a variable)
                if (st.vars_flagged && !e.has_flags(F_CALLDATA | F_STATE | F_VAR | (state ? F_STORAGE : 0u))) return false;
                // (r12: what it is computed to is below 2^64 whoever gives
                // the words - a field of 64 bits or less, a number of such
                // -: a loop that counts from it is as one that counts from a
                // number)
                if (words.word(e, Top::Word).hi < xi_pow2(64)) {
                    st.unchecked_memo.put(Key2{e.raw(), u64(state)}, 1);
                    return false;
                }
                for (Value x : e.args())
                    if (run(x)) {
                        r = true;
                        break;
                    }
            }
            if (r || !hit) st.unchecked_memo.put(Key2{e.raw(), u64(state)}, r ? 2 : 1);
            return r;
        }
    } w{st, {}, false, state, with_facts() ? no_facts() : *this};
    return w.run(t);
}

XRange RangeQuery::Impl::mask_range(Value v) {
    auto m = as_mask(v);
    if (!m || !m->concrete()) return xr_word();
    const i64 size = clamp4096(m->isize()), off = clamp4096(m->ioff()), shl = clamp4096(m->ishl());
    const bool wide = may_be_wide(m->x);
    XRange rx = wide ? xr_word() : word(m->x, Top::Word);
    i64 high_bit = clamp4096(off + size);
    if (!wide) high_bit = std::min<i64>(high_bit, i64(bitlen(rx.hi)));
    const i64 bottom = std::max<i64>(off, 0);
    if (high_bit <= bottom) return xr_point(kZero);
    // python: (2^high_bit - 2^bottom) moved by shl, at most a word
    XRange r = xr_word();
    if (high_bit <= i64(kSatBits)) {
        XInt high;
        raw_add(high, xi_pow2(u32(high_bit)), xneg(xi_pow2(u32(bottom))));
        if (shl >= 0) {
            high = shl < i64(kSatBits) ? xmul(high, xi_pow2(u32(shl))) : xi_inf(1);
        } else {
            // high >> -shl: the bits [bottom, high_bit) moved down
            const i64 nb = std::max<i64>(bottom + shl, 0), nh = high_bit + shl;
            high = nh <= nb ? kZero : (nh <= 0 ? kZero : [&] {
                XInt h;
                raw_add(h, xi_pow2(u32(nh)), xneg(xi_pow2(u32(nb))));
                return h;
            }());
        }
        r = XRange{kZero, high.inf || kWordMax < high ? kWordMax : high};
    }
    // all of x's bits within the field: the mask is monotone in x,
    // (x >> off) << (off + shl), when nothing goes past the word
    if (!wide && off >= 0 && size > 0 && off + size <= 256 && off + shl >= 0 && rx.hi < xi_pow2(u32(off + size))) {
        const Word256 lo = shr(Word256::of(u64(off)), to_w(rx.lo)), hi = shr(Word256::of(u64(off)), to_w(rx.hi));
        const XInt f = xi_pow2(u32(off + shl));
        const XInt flo = xmul(xi_word(lo), f), fhi = xmul(xi_word(hi), f);
        if (fhi.finite() && fhi <= kWordMax) r = xr_narrow(r, XRange{flo, fhi});
    }
    return r;
}

XRange RangeQuery::Impl::structural(Value v, Top top) {
    const Op op = v.op();
    if (info(op).sort == Sort::Bool) return xr_bits(1);
    auto args = v.args();
    switch (op) {
        case Op::ADD:
            return xr_word();  // (the readings)
        case Op::MUL: {
            if (v.size() >= 2 && v[0].is_int()) return xr_word();  // (the readings)
            // a product of words, mod 2^256: their product, when it's one word
            XRange r = word(args[0], Top::Word);
            for (usize i = 1; i < args.size(); ++i) r = xr_mul(r, word(args[i], Top::Word));
            return xr_as_word(r);
        }
        case Op::CLZ:
            return xr_of(0, 256);
        case Op::BYTE:
            return xr_bits(8);
        case Op::DIV:
        case Op::SDIV: {
            const XRange x = word(args[0], Top::Word), y = word(args[1], Top::Word);
            if (op == Op::SDIV && !(x.hi < kTwo255 && y.hi < kTwo255)) return xr_word();
            // x / 0 = 0; x / y <= x
            if (y.lo.sign() <= 0) return XRange{kZero, x.hi};
            return XRange{xi_word(div(to_w(x.lo), to_w(y.hi))), xi_word(div(to_w(x.hi), to_w(y.lo)))};
        }
        case Op::MOD:
        case Op::SMOD: {
            const XRange x = word(args[0], Top::Word), y = word(args[1], top);
            if (op == Op::SMOD && !(x.hi < kTwo255 && y.hi < kTwo255)) return xr_word();
            if (x.hi < y.lo) return x;  // x < y: x % y = x
            // below what it's divided by (0 by 0), at most x
            XInt hi = y.hi.sign() > 0 ? add_hi(y.hi, xi(-1)) : kZero;
            return XRange{kZero, xmin(hi, x.hi)};
        }
        case Op::ADDMOD:
        case Op::MULMOD: {
            const XRange n = word(args[2], Top::Word);
            return XRange{kZero, n.hi.sign() > 0 ? add_hi(n.hi, xi(-1)) : kZero};
        }
        case Op::EXP: {
            const XRange b = word(args[0], Top::Word), e = word(args[1], Top::Word);
            if (b.lo.sign() > 0) {
                const XInt hi = xpow_hi(b.hi, e.hi);
                if (hi.finite() && hi <= kWordMax) return XRange{xpow_lo(b.lo, e.lo), hi};
                return xr_word();
            }
            // 0 ** 0 = 1, 0 ** e = 0
            const XInt hi = xmax(kOne, xpow_hi(b.hi, e.hi));
            if (hi.finite() && hi <= kWordMax) return XRange{kZero, hi};
            return xr_word();
        }
        case Op::AND: {
            XInt hi = kWordMax;
            for (Value a : args) hi = xmin(hi, word(a, Top::Word).hi);
            return XRange{kZero, hi};
        }
        case Op::OR:
        case Op::XOR: {
            XInt lo = kZero, hi = kZero;
            for (Value a : args) {
                const XRange r = word(a, Top::Word);
                if (op == Op::OR) lo = xmax(lo, r.lo);
                hi = xmax(hi, r.hi);
            }
            return XRange{lo, xi_ones(std::min<u32>(256, bitlen(hi)))};
        }
        case Op::NOT: {
            const XRange x = word(args[0], Top::Word);
            XInt lo, hi;
            raw_add(lo, kWordMax, xneg(x.hi));
            raw_add(hi, kWordMax, xneg(x.lo));
            return XRange{lo, hi};
        }
        case Op::SHR:
        case Op::SAR: {
            const XRange s = word(args[0], Top::Word), x = word(args[1], Top::Word);
            if (op == Op::SAR && !(x.hi < kTwo255)) return xr_word();
            static constexpr XInt k256 = xi(256);
            if (!(s.lo < k256)) return xr_point(kZero);
            const XInt lo = !(s.hi < k256) ? kZero : xi_word(shr(to_w(s.hi), to_w(x.lo)));
            return XRange{lo, xi_word(shr(to_w(s.lo), to_w(x.hi)))};
        }
        case Op::SHL: {
            const XRange s = word(args[0], Top::Word), x = word(args[1], Top::Word);
            static constexpr XInt k256 = xi(256);
            if (!(s.hi < k256)) return xr_word();
            const XInt hi = xmul(x.hi, xi_pow2(u32(s.hi.l[0])));
            if (!hi.finite() || kWordMax < hi) return xr_word();
            return XRange{xmul(x.lo, xi_pow2(u32(s.lo.l[0]))), hi};
        }
        case Op::SIGNEXTEND: {
            const XRange b = word(args[0], Top::Word), x = word(args[1], Top::Word);
            static constexpr XInt k31 = xi(31);
            if (!(b.lo < k31)) return x;
            // the sign bit (8b + 7) clear for the smallest b: x itself
            if (x.hi < xi_pow2(u32(8 * b.lo.l[0] + 7))) return x;
            return xr_word();
        }
        case Op::MASK_SHL:
            return mask_range(v);
        case Op::MIN:
        case Op::MAX: {
            XRange r = word(args[0], Top::Word);
            for (usize i = 1; i < args.size(); ++i) {
                const XRange o = word(args[i], Top::Word);
                if (op == Op::MIN)
                    r = XRange{xmin(r.lo, o.lo), xmin(r.hi, o.hi)};
                else
                    r = XRange{xmax(r.lo, o.lo), xmax(r.hi, o.hi)};
            }
            return r;
        }
        case Op::STORAGE:
            if (args[0].is_small() && args[1].is_small() && args[1].small_val() >= 0) {
                i64 bits = std::min<i64>(args[0].small_val(), 256);
                // (of a string's length decoded: below 2^255 - masks.cpp max_bits)
                if (args[2].is(Op::LENGTH, 1)) bits = std::min<i64>(bits, 255 - args[1].small_val());
                return xr_bits(u32(std::max<i64>(0, bits)));
            }
            return xr_word();
        case Op::LENGTH:
            return xr_bits(255);
        case Op::MEM:
            // (no word of memory is assumed anything: mem[64] is what the
            // code wrote there - the floors of mem/floor.hpp bound it where
            // the trace proves it)
            return xr_word();
        case Op::LAND: {
            // python's `and`: a when it's 0, else b
            const XRange a = word(args[0], Top::Word), b = word(args[1], Top::Word);
            if (a.lo.sign() > 0) return b;
            if (a.hi.zero()) return xr_point(kZero);
            return xr_hull(xr_point(kZero), b);
        }
        case Op::LOR: {
            // python's `or`: a when it isn't 0, else b
            const XRange a = word(args[0], Top::Word), b = word(args[1], Top::Word);
            if (a.lo.sign() > 0) return a;
            if (a.hi.zero()) return b;
            return xr_hull(a, b);
        }
        default:
            return xr_word();
    }
}

// ================================================================ the public side

RangeQuery::RangeQuery(const Facts* facts, std::span<const Value> about, bool floored) : impl_(new Impl(facts, about, floored)) {}
RangeQuery::~RangeQuery() { delete impl_; }

namespace {

// an expression too deep for the stack (DepthLimit, never a Timeout): what
// holds without looking - the ranges are a refinement, never needed
template <class F, class R>
R guarded(F&& f, R fallback) {
    try {
        return f();
    } catch (const DepthLimit&) {
        return fallback;
    }
}

const XRange kAnyDiff = XRange{xneg(kWordMax), kWordMax};
const XRange kAnySigned = XRange{xneg(kTwo255), add_hi(kTwo255, xi(-1))};

}  // namespace

Range RangeQuery::range(Value v, Top top) {
    return to_range(guarded([&] { return impl_->word(v, top); }, xr_word()));
}
Range RangeQuery::signed_range(Value v, Top top) {
    return to_range(guarded([&] { return xr_signed(impl_->word(v, top)); }, kAnySigned));
}
Range RangeQuery::word_diff(Value a, Value b, Top top) {
    return to_range(guarded([&] { return impl_->diff(a, b, top); }, kAnyDiff));
}
SignRange RangeQuery::diff_sign(Value a, Value b, Top top) {
    return sign_of(guarded([&] { return impl_->diff(a, b, top); }, kAnyDiff));
}
Range RangeQuery::int_range(Value v, Top top) {
    return to_range(guarded([&] { return impl_->intv(v, top); }, xr_all()));
}
Range RangeQuery::int_range(const Linear& l, Top top) {
    return to_range(guarded([&] { return impl_->int_linear(l, top); }, xr_all()));
}
SignRange RangeQuery::int_diff_sign(Value a, Value b, Top top) {
    return sign_of(guarded([&] { return impl_->int_diff(a, b, top); }, xr_all()));
}
bool RangeQuery::steady(Value v, Top top) { return impl_->steady(v, top); }
std::vector<LooseTerms> RangeQuery::loose_terms(Value a, Value b, Top top) { return impl_->loose_terms(a, b, top); }
u32 RangeQuery::range_bits(Value v, Top top) {
    const XRange r = guarded([&] { return impl_->word(v, top); }, xr_word());
    return std::min<u32>(256, bitlen(r.hi));
}
Tri RangeQuery::lt(Value a, Value b, Top top) {
    return guarded([&] { return impl_->lt(a, b, top); }, Tri::None);
}
Tri RangeQuery::le(Value a, Value b, Top top) {
    return guarded([&] { return impl_->le(a, b, top); }, Tri::None);
}
Tri RangeQuery::eq(Value a, Value b, Top top) {
    return guarded([&] { return impl_->eq(a, b, top); }, Tri::None);
}
Tri RangeQuery::slt(Value a, Value b, Top top) {
    return guarded([&] { return impl_->slt(a, b, top, true); }, Tri::None);
}
Tri RangeQuery::sle(Value a, Value b, Top top) {
    return guarded([&] { return impl_->slt(a, b, top, false); }, Tri::None);
}
Tri RangeQuery::nonzero(Value v, Top top) {
    return guarded([&] { return impl_->nonzero(v, top); }, Tri::None);
}

Range Range::word() { return Range{EvmInt(0), word_max()}; }

Range Range::bits(u32 n) {
    if (n >= 256) return word();
    return Range{EvmInt(0), EvmInt::pow2(n) - EvmInt(1)};
}

bool Range::is_word() const noexcept { return lo.sign() >= 0 && hi <= word_max(); }

std::optional<Range> Range::meet(const Range& o) const {
    const EvmInt& l = lo < o.lo ? o.lo : lo;
    const EvmInt& h = hi < o.hi ? hi : o.hi;
    if (h < l) return std::nullopt;
    return Range{l, h};
}

Range Range::hull(const Range& o) const { return Range{lo < o.lo ? lo : o.lo, hi < o.hi ? o.hi : hi}; }

Range Range::as_word() const {
    if (is_word()) return *this;
    EvmInt j = floordiv(lo, two_256());
    if (floordiv(hi, two_256()) != j) return word();
    EvmInt shift = j * two_256();
    return Range{lo - shift, hi - shift};
}

Range range(Value v, Top top, const Facts* facts) {
    // (docs/alloc-floor.md: a position reads mem[A] as F + d where the facts
    // floor it)
    const bool floors = is_memory(top) && facts && facts->any_floor();
    if (floors) v = floored(v, *facts);
    Range r = RangeQuery(facts, {&v, 1}, floors).range(v, top);
    // (r12: and with the least values of the function, what both say)
    if (is_memory(top) && facts && least_values_on())
        if (const Value w = lowered(v); w != v)
            if (const auto both = r.meet(RangeQuery(nullptr, {&w, 1}).range(w, top))) r = *both;
    return r;
}
Range signed_range(Value v, Top top, const Facts* facts) { return RangeQuery(facts, {&v, 1}).signed_range(v, top); }
Range word_diff(Value a, Value b, Top top, const Facts* facts) {
    const Value ab[2] = {a, b};
    return RangeQuery(facts, ab).word_diff(a, b, top);
}
SignRange diff_sign(Value a, Value b, Top top, const Facts* facts) {
    const Value ab[2] = {a, b};
    return RangeQuery(facts, ab).diff_sign(a, b, top);
}
Range int_range(const Linear& l, Top top, const Facts* facts) {
    SmallVec<Value, 8> about;
    for (const LinTerm& t : l.terms) about.push_back(t.term);
    if (about.empty()) about.push_back(l.constant);
    return RangeQuery(facts, about.span()).int_range(l, top);
}
Range int_range(Value v, Top top, const Facts* facts) { return RangeQuery(facts, {&v, 1}).int_range(v, top); }
SignRange int_diff_sign(Value a, Value b, Top top, const Facts* facts) {
    const Value ab[2] = {a, b};
    return RangeQuery(facts, ab).int_diff_sign(a, b, top);
}
u32 range_bits(Value v, Top top, const Facts* facts) { return RangeQuery(facts, {&v, 1}).range_bits(v, top); }

bool is_word(Value v, Top top, const Facts* facts) { return int_range(v, top, facts).is_word(); }
bool steady(Value v, Top top) {
    if (v.nil() || v.is(Op::MIN) || v.is(Op::MAX)) return false;
    try {
        return RangeQuery().steady(v, top);
    } catch (const DepthLimit&) {
        return false;  // (too deep for the stack)
    }
}
Apart apart(Value a, Value b, Top top) {
    static const EvmInt any = EvmInt(kAnyApart);
    const Range d = RangeQuery().word_diff(a, b, top);
    return Apart{d.lo <= -any ? -kAnyApart : any <= d.lo ? kAnyApart : d.lo.to_i64(),
                 any <= d.hi ? kAnyApart : d.hi <= -any ? -kAnyApart : d.hi.to_i64()};
}
std::vector<LooseTerms> loose_terms(Value a, Value b, Top top) {
    try {
        return RangeQuery().loose_terms(a, b, top);
    } catch (const DepthLimit&) {
        return {};
    }
}

std::optional<int> shift_sign(Value v) {
    if (v.is_int() && int_sign(v) == 0) return 0;
    const Range r = int_range(v);
    if (r.is_word()) return 1;
    if (r.lo >= -word_max() && r.hi.sign() <= 0) return -1;
    return std::nullopt;
}

// ---- the algebra context ----

namespace {

// the variables a value mentions (directly): names that are variables
void mentioned_vars(const RangeState& s, Value v, MemoSet<Value>& seen, SmallVec<Value, 8>& out) {
    check_stack();
    if (v.is_name()) {
        if (s.is_var(v) && seen.add(v)) out.push_back(v);
        return;
    }
    if (!v.is_expr() && !v.is_list()) return;
    if (s.vars_flagged && !v.has_flags(F_VAR)) return;
    if (!seen.add(v)) return;
    for (Value a : v.children()) mentioned_vars(s, a, seen, out);
}

}  // namespace

void set_variables(std::span<const std::pair<Value, Value>> name_values, std::span<const Value> small) {
    RangeState& s = rst();
    s.var_index.clear();
    s.var_values.clear();
    s.cyclic.clear();
    s.small.clear();
    s.stable.clear();
    s.stable_memo.clear();
    s.vars_flagged = true;
    // the values grouped by name (the order of the names: their words - a
    // name is an immediate; nothing depends on the order but the layout)
    std::pmr::vector<std::pair<Value, Value>> pairs(name_values.begin(), name_values.end(), cx().budget.resource());
    std::stable_sort(pairs.begin(), pairs.end(),
                     [](const auto& a, const auto& b) { return a.first.raw() < b.first.raw(); });
    for (usize i = 0; i < pairs.size();) {
        poll();
        usize j = i;
        while (j < pairs.size() && pairs[j].first == pairs[i].first) ++j;
        const u64 start = s.var_values.size();
        for (usize k = i; k < j; ++k) s.var_values.push_back(pairs[k].second);
        s.var_index.put(pairs[i].first, (start << 32) | u64(j - i));
        if (!pairs[i].first.has_flags(F_VAR)) s.vars_flagged = false;
        i = j;
    }
    for (Value v : small) s.small.add(v);
    // the cyclic ones: a value made of the variable itself, directly or
    // through other variables (a loop's counter): python's _CYCLIC
    if (!s.var_index.empty()) {
        std::pmr::vector<Value> names(cx().budget.resource());
        s.var_index.each([&](const Value& k, const u64&) { names.push_back(k); });
        std::sort(names.begin(), names.end(), [](Value a, Value b) { return a.raw() < b.raw(); });
        // each variable's direct successors
        std::pmr::vector<std::pmr::vector<Value>> succ(cx().budget.resource());
        Memo<Value, u32> pos;
        for (usize i = 0; i < names.size(); ++i) pos.put(names[i], u32(i));
        for (Value n : names) {
            poll();
            MemoSet<Value> seen;
            SmallVec<Value, 8> out;
            for (Value v : s.values_of(n)) mentioned_vars(s, v, seen, out);
            succ.emplace_back(out.begin(), out.end());
        }
        // n is cyclic when it reaches itself
        for (usize i = 0; i < names.size(); ++i) {
            poll();
            std::pmr::vector<u32> stack(cx().budget.resource());
            std::pmr::vector<bool> done(names.size(), false, cx().budget.resource());
            for (Value m : succ[i]) stack.push_back(*pos.find(m));
            while (!stack.empty()) {
                const u32 k = stack.back();
                stack.pop_back();
                if (k == i) {
                    s.cyclic.add(names[i]);
                    break;
                }
                if (done[k]) continue;
                done[k] = true;
                for (Value m : succ[k]) stack.push_back(*pos.find(m));
            }
        }
    }
    // the stable ones: one value, not cyclic, that reads no state and whose
    // variables are stable (a loop's variable, a name not given: never)
    if (!s.var_index.empty()) {
        Memo<Value, u8> state;  // 1 being looked at, 2 stable, 3 not
        auto stable_name = [&](auto&& self, Value n) -> bool {
            check_stack();
            u8& at = state[n];
            if (at) return at == 2;
            at = 1;
            std::span<const Value> vals = s.values_of(n);
            bool ok = vals.size() == 1 && !s.cyclic.contains(n) && !vals[0].has_flags(F_VOLATILE);
            if (ok && vals[0].has_flags(F_VAR)) {
                // every name with F_VAR in it: a stable variable
                SmallVec<Value, 16> work{vals[0]};
                MemoSet<Value> seen;
                while (ok && !work.empty()) {
                    Value x = work.back();
                    work.pop_back();
                    if (!x.has_flags(F_VAR) || !seen.add(x)) continue;
                    if (x.is_name()) {
                        ok = s.is_var(x) && x != n && self(self, x);
                    } else {
                        for (Value a : x.children()) work.push_back(a);
                    }
                }
            }
            state[n] = ok ? 2 : 3;  // (the reference may have moved: the table grew)
            return ok;
        };
        s.var_index.each([&](const Value& k, const u64&) {
            if (stable_name(stable_name, k)) s.stable.add(k);
        });
    }
    cx().clear_caches();
}

void clear_variables() { set_variables({}, {}); }

bool holds_hash(Value name) {
    const std::span<const Value> values = rst().values_of(name);
    return !values.empty() && std::ranges::all_of(values, [](Value v) { return v.is(Op::SHA3); });
}

void set_fixed_results(std::span<const std::pair<i64, i64>> sizes) {
    RangeState& s = rst();
    // (a condition's bounds are kept with its cell: those made without the
    // sizes aren't found again)
    if (!s.fixed_results.empty() || !sizes.empty()) forget_fact_cells();
    s.fixed_results.assign(sizes.begin(), sizes.end());
}
i64 fixed_result(i64 id) {
    for (const auto& [k, n] : rst().fixed_results)
        if (k == id) return n;
    return -1;
}

bool exact_memory() noexcept {
    const Context* c = tl_ctx;
    return c && c->shared && c->shared->exact_memory;
}

Top memory_top() noexcept { return exact_memory() ? Top::MemoryState : Top::Memory; }

bool small_word(Value v) noexcept { return cx().state<RangeState>().small.contains(v); }

bool add_small_words(std::span<const Value> words) {
    RangeState& s = rst();
    bool any = false;
    for (Value v : words) any |= s.small.add(v);
    if (any) cx().clear_caches();
    return any;
}
std::vector<Value> small_words() {
    std::vector<Value> r;
    rst().small.each([&](const Value& v) { r.push_back(v); });
    return r;
}
void set_small_words(std::span<const Value> words) {
    rst().small.clear();
    for (Value v : words) rst().small.add(v);
    cx().clear_caches();
}

bool unchecked(Value v, bool state) {
    RangeQuery::Impl impl(nullptr);
    return impl.unchecked_of(v, state);
}

}  // namespace pan::alg
