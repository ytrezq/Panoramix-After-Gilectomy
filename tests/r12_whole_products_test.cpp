// Round 12, package 9 (T21): the product of two words whole, 512 bits, and
// its quotient, computed by hand - mulmod(x, y, 2^256 - 1) for the high
// word, the inverse of the divisor's odd part by Newton's rounds - are
// mulhi(x, y) and muldiv(x, y, d) (simplify/products.cpp). The code of
// several libraries, built as the VM builds it, run by the trace machine
// before and after on edge words; and code that is nearly that, which stays.
#include "r8_support.hpp"

#include <string>
#include <tuple>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/eval.hpp"
#include "output/output.hpp"
#include "simplify/internal.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"
#include "validate/world.hpp"

#include "validate_test_util.hpp"

using namespace pan;
using namespace r8;

namespace {

// x, y, d: words of few bits, of many, next to 0 and to 2^256, and d around
// the high word of x y
struct Wide final : exec::SimpleHost {
    explicit Wide(u64 seed) {
        calldata.resize(4 + 32 * 4);
        Word256 w[3];
        for (u32 k = 0; k < 3; ++k) {
            const u64 r = mix(seed * 31 + k);
            EvmInt v;
            for (u32 i = 0; i < 4; ++i) v = (v << 64) + EvmInt::from_u64(mix(r + i));
            v = v >> (r % 5 == 0 ? r / 7 % 256 : r % 5 == 1 ? 0 : r / 11 % 64);
            if (r % 11 == 0) v = EvmInt(i64(r % 4));
            if (r % 13 == 0) v = word_max() - EvmInt(i64(r % 4));
            if (r % 17 == 0) v = EvmInt::pow2(r / 17 % 256);
            w[k] = Word256::from_int(v);
        }
        // (half the seeds: a divisor near the high word)
        if (seed % 2) w[2] = pan::add(pan::mulhi(w[0], w[1]), Word256::of(mix(seed) % 3));
        if (seed % 4 == 2) w[2] = pan::shl(Word256::of(mix(seed) % 100), w[2]);
        for (u32 k = 0; k < 3; ++k) w[k].to_be(calldata.data() + 4 + 32 * k);
    }
};
bool same_wide(Value t, Value u) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    u32 ends[2] = {0, 0};
    for (u64 s = 0; s < 1500; ++s) {
        Wide w1{s}, w2{s};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug || a.status != b.status || a.data != b.data ||
            w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
        ++ends[a.status == exec::Status::Revert];
    }
    return ends[0] > 100;
}

Value num(i64 x) { return Value::small(x); }
Value cd(i64 at) { return mk(Op::CALLDATALOAD, num(at)); }
Value tmp(u32 n) { return Value::name(NameKind::TMP, n); }
Value lines(std::vector<Value> v) { return mk_trace(std::span<const Value>(v)); }
Value set(u32 n, Value v) { return mk(Op::SETVAR, tmp(n), v); }
Value fails(Value c, i64 code) {
    return mk(Op::IF, c, lines({mk(Op::REVERT, mk(Op::DATA, mk(Op::SIZED, num(32), num(code))))}), lines({}));
}
Value ret(Value v) { return mk(Op::RETURN, mk(Op::DATA, mk(Op::SIZED, num(32), v))); }

struct Shape {
    int rounds = 6;          // Newton's
    i64 times = 3, flip = 2;  // the first guess (times * o) ^ flip
    bool check = true;       // d <= hi fails
    bool complement = false;  // the power of two d & (~d + 1), else d & -d
    bool other_way = false;  // (-t / t + 1) and h, the factors the other way round, negated
};
// j, an expression of numbers alone, as the word it is - or the inverse of the
// odd number it is
Value word_of(Value j, bool inverse = false) {
    const Word256 w = Word256::from_value(alg::normalize(j));
    if (!inverse) return w.to_value();
    Word256 r = w;
    for (int k = 0; k < 8; ++k) r = pan::mul(r, pan::sub(Word256::of(2), pan::mul(w, r)));
    return r.to_value();
}
Value high(Value x, Value y) {
    const Value mm = alg::mulmod(x, y, num(-1)), lo = alg::mul(x, y);
    return alg::sub(alg::sub(mm, lo), alg::cmp(Op::LT, mm, lo));
}
Value by_hand(Value x, Value y, Value d, const Shape& s) {
    const Value lo = alg::mul(x, y), rem = alg::mulmod(x, y, d);
    const Value h = alg::sub(high(x, y), alg::cmp(Op::GT, rem, lo)), l = alg::sub(lo, rem);
    const Value t = s.complement ? alg::band(d, alg::add(alg::bnot(d), num(1))) : alg::band(d, alg::neg(d));
    const Value o = alg::div(d, t), w = alg::add(alg::div(alg::neg(t), t), num(1));
    Value j = alg::bxor(alg::mul(num(s.times), o), num(s.flip));
    for (int k = 0; k < s.rounds; ++k) j = alg::mul(j, alg::sub(num(2), alg::mul(o, j)));
    const Value upper = s.other_way ? alg::mul(alg::neg(h), alg::neg(w)) : alg::mul(h, w);
    return alg::mul(alg::bor(alg::div(l, t), upper), j);
}
Value function(Value x, Value y, Value d, const Shape& s) {
    std::vector<Value> top;
    if (s.check) top.push_back(fails(alg::cmp(Op::LE, d, high(x, y)), 1));
    top.push_back(set(1, by_hand(x, y, d, s)));
    std::vector<Value> low;
    if (!d.is_int()) low.push_back(fails(alg::iszero(d), 2));
    low.push_back(set(1, alg::div(alg::mul(x, y), d)));
    return lines({mk(Op::IF, high(x, y), lines(top), lines(low)),
                  mk(Op::STORE, num(256), num(0), num(1), tmp(1)), ret(tmp(1))});
}

Value products(Value t) {
    const Value u = simplify::whole_products(t);
    CHECK_MESSAGE(same_wide(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
bool holds_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is_expr() && v.op() == op) return true;
    for (const Value c : v.args())
        if (holds_op(c, op)) return true;
    return false;
}

const std::vector<Value>& words() {
    static thread_local std::vector<Value> w;
    w = {cd(4), cd(36), cd(68)};
    return w;
}

}  // namespace

TEST_CASE("r12 whole products: the words") {
    Fixture fx;
    for (u64 s = 0; s < 3000; ++s) {
        Word256 w[3];
        for (u32 k = 0; k < 3; ++k) {
            EvmInt v;
            const u64 r = mix(s * 7 + k);
            for (u32 i = 0; i < 4; ++i) v = (v << 64) + EvmInt::from_u64(mix(r + i));
            w[k] = Word256::from_int(r % 7 == 0 ? EvmInt(i64(r % 3)) : r % 7 == 1 ? word_max() - EvmInt(i64(r % 3)) : v >> (r % 3 ? 0 : r / 3 % 256));
        }
        const EvmInt p = w[0].to_int() * w[1].to_int(), d = w[2].to_int();
        CHECK(pan::mulhi(w[0], w[1]).to_int() == (p >> 256));
        CHECK(pan::muldiv(w[0], w[1], w[2]) == (d.is_zero() ? Word256{} : Word256::from_int(floordiv(p, d))));
    }
    const Value x = cd(4);
    CHECK(alg::mulhi(x, num(0)) == num(0));
    CHECK(alg::mulhi(num(1), x).is(Op::MULHI, 2));  // (0; it stays, with what it is checked for)
    CHECK(alg::mulhi(x, EvmInt::pow2(96).value()) == alg::shr(num(160), x));
    CHECK(alg::muldiv(x, num(7), num(7)) == x);
    CHECK(alg::muldiv(x, num(7), num(0)) == num(0));
    CHECK(output::print_exp(alg::muldiv(x, cd(36), cd(68))) == "muldiv(cd[4], cd[36], cd[68])");
    CHECK(output::print_exp(alg::mulhi(x, cd(36))) == "mulhi(cd[4], cd[36])");
}

TEST_CASE("r12 whole products: a quotient divided by hand is muldiv, its two arms one") {
    Fixture fx;
    const auto& w = words();
    const Value q = alg::muldiv(w[0], w[1], w[2]), hi = alg::mulhi(w[0], w[1]);
    for (const Shape& s : {Shape{}, Shape{.complement = true}, Shape{.other_way = true}, Shape{.rounds = 7}}) {
        const Value u = products(function(w[0], w[1], w[2], s));
        CHECK(!holds_op(u, Op::MULMOD));
        CHECK(!holds_op(u, Op::XOR));
        REQUIRE(u.size() == 4);
        CHECK(u[0] == mk(Op::IF, hi, lines({fails(alg::cmp(Op::LE, w[2], hi), 1)}), lines({fails(alg::iszero(w[2]), 2)})));
        CHECK(u[1] == set(1, q));
    }
}

TEST_CASE("r12 whole products: a number to divide by, a factor that is a sum") {
    Fixture fx;
    const auto& w = words();
    // 10^18 = 2^18 * 5^18: its inverse is a number too
    const Value e18 = num(1000000000000000000);
    {
        const Value u = products(function(w[0], w[1], e18, Shape{}));
        CHECK(!holds_op(u, Op::MULMOD));
        CHECK(u[0] == fails(alg::cmp(Op::LE, e18, alg::mulhi(w[0], w[1])), 1));
        CHECK(u[1] == set(1, alg::muldiv(w[0], w[1], e18)));
    }
    {
        // 2^96: no inverse, the bits moved
        const Value q96 = EvmInt::pow2(96).value();
        const Value u = products(function(w[0], w[1], q96, Shape{}));
        CHECK(u[1] == set(1, alg::muldiv(w[0], w[1], q96)));
    }
    {
        // (a - b) * c: the product distributed over the difference
        const Value a = alg::sub(w[0], w[2]);
        const Value u = products(function(a, w[1], alg::add(w[2], num(1)), Shape{}));
        CHECK(!holds_op(u, Op::MULMOD));
        CHECK(u[1] == set(1, alg::muldiv(a, w[1], alg::add(w[2], num(1)))));
    }
}

TEST_CASE("r12 whole products: a quotient taken away from a word, or many times it") {
    Fixture fx;
    // (c00448's `_18 - q`)
    const auto& w = words();
    for (const Value d : {w[2], num(1000000)}) {
        const Value q = alg::muldiv(w[0], w[1], d), by = by_hand(w[0], w[1], d, Shape{});
        const Value u = products(lines({fails(alg::cmp(Op::LE, d, high(w[0], w[1])), 1), set(1, alg::sub(cd(100), by)), ret(tmp(1))}));
        CHECK(u[1] == set(1, alg::sub(cd(100), q)));
        if (!d.is_int()) {
            const Value v = products(lines({fails(alg::cmp(Op::LE, d, high(w[0], w[1])), 1), set(1, alg::mul(num(3), by)), ret(tmp(1))}));
            CHECK(v[1] == set(1, alg::mul(num(3), q)));
        }
    }
}

TEST_CASE("r12 whole products: the steps in variables of their own") {
    Fixture fx;
    const auto& w = words();
    const Value x = w[0], y = w[1], d = w[2], hi = high(x, y);
    const Value lo = alg::mul(x, y), rem = alg::mulmod(x, y, d), t = alg::band(d, alg::neg(d));
    const Value o = tmp(11), j = tmp(13), upper = tmp(14);
    Value first = alg::bxor(alg::mul(num(3), o), num(2));
    for (int k = 0; k < 5; ++k) first = alg::mul(first, alg::sub(num(2), alg::mul(o, first)));
    const Value u = products(lines({
        set(12, alg::mulmod(x, y, num(-1))),
        fails(alg::cmp(Op::LE, d, alg::sub(alg::sub(tmp(12), lo), alg::cmp(Op::LT, tmp(12), lo))), 1),
        set(10, rem), set(11, alg::div(d, t)), set(13, first),
        set(14, alg::mul(alg::add(alg::div(alg::neg(t), t), num(1)), alg::sub(hi, alg::cmp(Op::GT, tmp(10), lo)))),
        set(1, alg::mul({alg::bor(alg::div(alg::sub(lo, tmp(10)), t), upper), j, alg::sub(num(2), alg::mul(o, j))})),
        ret(tmp(1)),
    }));
    CHECK(u[6] == set(1, alg::muldiv(x, y, d)));
}

TEST_CASE("r12 whole products: the quotient of a product tested by dividing it back") {
    Fixture fx;
    // (c00778's `if d * (y == 0 or x * y / y == x): q = x * y / d; else: if d <=
    // hi: revert; q = <by hand>`)
    const auto& w = words();
    const Value x = w[0], y = w[1], lo = alg::mul(x, y);
    const Value back = alg::bor(alg::iszero(y), alg::cmp(Op::EQ, alg::div(lo, y), x));
    const auto body = [&](Value c, Value d) {
        const Value high_arm = lines({fails(alg::cmp(Op::LE, d, high(x, y)), 1), set(1, by_hand(x, y, d, Shape{}))});
        const Value low_arm = lines({set(1, alg::div(lo, d))});
        return lines({mk(Op::IF, c, low_arm, high_arm), mk(Op::STORE, num(256), num(0), num(1), tmp(1)), ret(tmp(1))});
    };
    const Value d = w[2], hi = alg::mulhi(x, y), q = alg::muldiv(x, y, d);
    for (const Value c : {alg::mul(d, back), alg::band(alg::to_bool(d), back)}) {
        const Value u = products(body(c, d));
        REQUIRE(u.size() == 4);
        CHECK(u[0] == fails(alg::cmp(Op::LE, d, hi), 1));
        CHECK(u[1] == set(1, q));
        CHECK(!holds_op(u, Op::MULMOD));
    }
    {
        // d may be 0 where the product is one word: 0 there, no failure
        const Value u = products(body(back, d));
        REQUIRE(u.size() == 4);
        CHECK(u[0][0] == alg::band(alg::iszero(back), alg::cmp(Op::LE, d, hi)));
        CHECK(u[1] == set(1, q));
    }
    {
        // a number to divide by; the test without y == 0 says as much
        const Value e4 = num(10000);
        const Value u = products(body(alg::cmp(Op::EQ, alg::div(lo, y), x), e4));
        REQUIRE(u.size() == 4);
        CHECK(u[0] == fails(alg::cmp(Op::LE, e4, hi), 1));
        CHECK(u[1] == set(1, alg::muldiv(x, y, e4)));
    }
    {
        // a factor that is a sum: its zero test with a term across, `w == -10000`
        const Value a = alg::add(x, num(10000)), p = alg::mul(a, y);
        const Value c = alg::bor(alg::cmp(Op::EQ, x, alg::neg(num(10000))), alg::cmp(Op::EQ, alg::div(p, a), y));
        const Value high_arm = lines({fails(alg::cmp(Op::LE, d, high(a, y)), 1), set(1, by_hand(a, y, d, Shape{}))});
        const Value u = products(lines({mk(Op::IF, c, lines({set(1, alg::div(p, d))}), high_arm), mk(Op::STORE, num(256), num(0), num(1), tmp(1)), ret(tmp(1))}));
        REQUIRE(u.size() == 4);
        CHECK(!holds_op(u, Op::MULMOD));
        CHECK(u[1][1].is(Op::MULDIV, 3));
    }
    {
        // a test that says nothing of the product: both arms as they are
        const Value u = products(body(alg::cmp(Op::EQ, alg::div(lo, y), d), d));
        CHECK(u[0].is(Op::IF, 3));
        CHECK(u[0][1] == lines({set(1, alg::div(lo, d))}));
    }
}

namespace {

bool has_line(Value t, Value l) { return std::find(t.begin(), t.end(), l) != t.end(); }

// The product divided as an older library writes it (c00526, c00608, c00639):
// each borrow taken off in an arm of an if of its own, the parts added, the
// inverse's rounds started from 1; a quotient in each arm of the last if.
//   mm = tmp12, hi = tmp20, rem = tmp13, h = tmp21, q = tmp1
struct Old {
    int rounds = 8;
    bool turned = false;   // the ifs the other way round
    bool spread = false;   // the quotient's parts each times the inverse
    bool check = true;     // d <= h fails
};
std::vector<Value> old_library(Value x, Value y, Value d, const Old& s) {
    const Value lo = alg::mul(x, y), mm = tmp(12), hi = tmp(20), rem = tmp(13), h = tmp(21);
    const Value whole = alg::sub(mm, lo), less = alg::sub(whole, num(1));
    const Value l = alg::sub(lo, rem), t = alg::band(d, alg::neg(d)), o = alg::div(d, t);
    const Value w = alg::add(alg::div(alg::neg(t), t), num(1));
    Value j = num(1);
    for (int k = 0; k < s.rounds; ++k) j = alg::mul(j, alg::sub(num(2), alg::mul(o, j)));
    if (o.is_int()) j = word_of(j);
    const Value low = alg::div(l, t), up = alg::mul(h, w);
    const Value q = s.spread ? alg::add(alg::mul(low, j), alg::mul(up, j)) : alg::mul(alg::add(low, up), j);
    std::vector<Value> high_arm{set(1, q)};
    if (s.check) high_arm.insert(high_arm.begin(), fails(alg::cmp(Op::GE, h, d), 1));
    const Value low_arm = lines({set(1, alg::div(l, d))});
    std::vector<Value> t0{set(12, alg::mulmod(x, y, num(-1)))};
    if (s.turned) {
        t0.push_back(mk(Op::IF, alg::cmp(Op::LT, mm, lo), lines({set(20, less)}), lines({set(20, whole)})));
        t0.push_back(set(13, alg::mulmod(x, y, d)));
        t0.push_back(mk(Op::IF, alg::cmp(Op::GT, rem, lo), lines({set(21, alg::sub(hi, num(1)))}), lines({set(21, hi)})));
        t0.push_back(mk(Op::IF, alg::iszero(h), low_arm, lines(high_arm)));
    } else {
        t0.push_back(mk(Op::IF, alg::cmp(Op::GE, mm, lo), lines({set(20, whole)}), lines({set(20, less)})));
        t0.push_back(set(13, alg::mulmod(x, y, d)));
        t0.push_back(mk(Op::IF, alg::cmp(Op::LE, rem, lo), lines({set(21, hi)}), lines({set(21, alg::sub(hi, num(1)))})));
        t0.push_back(mk(Op::IF, h, lines(high_arm), low_arm));
    }
    return t0;
}
std::vector<Value> with_end(std::vector<Value> t) {
    t.push_back(mk(Op::STORE, num(256), num(0), num(1), tmp(1)));
    t.push_back(ret(tmp(1)));
    return t;
}

}  // namespace

TEST_CASE("r12 whole products: an older library's, a borrow in each if, the parts added") {
    Fixture fx;
    const auto& w = words();
    const Value x = w[0], y = w[1];
    for (const bool turned : {false, true})
        for (const bool spread : {false, true}) {
            for (const Value d : {num(1000000000000000000), num(10000), num(1000000), w[2]}) {
                std::vector<Value> t;
                if (!d.is_int()) t.push_back(fails(alg::iszero(d), 2));
                const std::vector<Value> body = old_library(x, y, d, Old{.turned = turned, .spread = spread});
                t.insert(t.end(), body.begin(), body.end());
                const Value u = products(lines(with_end(t)));
                CHECK(has_line(u, set(20, alg::mulhi(x, y))));
                CHECK(has_line(u, set(1, alg::muldiv(x, y, d))));
                CHECK(has_line(u, fails(alg::cmp(Op::GE, tmp(20), d), 1)));
            }
        }
    {
        // (c00608's 2^192 / 10^18: the high word a shift)
        const Value q192 = EvmInt::pow2(192).value(), d = num(1000000000000000000);
        const Value u = products(lines(with_end(old_library(x, q192, d, Old{.turned = true, .spread = true}))));
        CHECK(has_line(u, set(20, alg::shr(num(64), x))));
        CHECK(has_line(u, set(1, alg::muldiv(x, q192, d))));
        CHECK(has_line(u, fails(alg::cmp(Op::GE, tmp(20), d), 1)));
    }
    // no check: the quotient's low word; d not known to be other than 0 then
    // (past the check it is), or too few rounds for 5^6 (3 bits doubled): as it is
    const Value d = num(1000000);
    CHECK(has_line(products(lines(with_end(old_library(x, y, d, Old{.check = false})))), set(1, alg::muldiv(x, y, d))));
    CHECK(has_line(products(lines(with_end(old_library(x, y, w[2], Old{})))), set(1, alg::muldiv(x, y, w[2]))));
    CHECK(!has_line(products(lines(with_end(old_library(x, y, w[2], Old{.check = false})))), set(1, alg::muldiv(x, y, w[2]))));
    CHECK(!has_line(products(lines(with_end(old_library(x, y, d, Old{.rounds = 6})))), set(1, alg::muldiv(x, y, d))));
}

TEST_CASE("r12 whole products: the borrow known in each arm, the same lines both ways") {
    Fixture fx;
    // (c00639: `if rem > lo: if hi == 1: q = (lo - rem) / d else: ...hi - 1... else: ...hi...`)
    const auto& w = words();
    const Value x = w[0], y = w[1], d = w[2], lo = alg::mul(x, y), rem = alg::mulmod(x, y, d), l = alg::sub(lo, rem);
    const Value t = alg::band(d, alg::add(alg::bnot(d), num(1))), o = alg::div(d, t);
    const Value scale = alg::add(alg::div(alg::add(alg::bnot(t), num(1)), t), num(1));
    Value j = num(1);
    for (int k = 0; k < 8; ++k) j = alg::mul(j, alg::sub(num(2), alg::mul(o, j)));
    // (each division by t checked, the machine's: t isn't 0 where d isn't)
    const auto arm = [&](Value h, Value none) {
        return lines({mk(Op::IF, none, lines({set(1, alg::div(l, d))}),
                         lines({fails(alg::cmp(Op::GE, h, d), 1), fails(alg::iszero(t), 2), set(1, alg::mul(alg::add(alg::div(l, t), alg::mul(h, scale)), j))}))});
    };
    const Value mm = alg::mulmod(x, y, num(-1)), whole = alg::sub(mm, lo), hi = tmp(20);
    const Value u = products(lines(with_end({fails(alg::iszero(d), 2),
                                             mk(Op::IF, alg::cmp(Op::LT, mm, lo), lines({set(20, alg::sub(whole, num(1)))}), lines({set(20, whole)})),
                                             mk(Op::IF, alg::cmp(Op::GT, rem, lo), arm(alg::sub(hi, num(1)), alg::cmp(Op::EQ, hi, num(1))),
                                                arm(hi, alg::iszero(hi)))})));
    REQUIRE(u.size() == 6);
    CHECK(u[1] == set(20, alg::mulhi(x, y)));
    CHECK(u[2] == fails(alg::cmp(Op::GE, hi, d), 1));
    CHECK(u[3] == set(1, alg::muldiv(x, y, d)));
}

TEST_CASE("r12 whole products: a remainder made of the product's two words, a quotient known to be one word") {
    Fixture fx;
    // (c00992: `_254 = addmod(lo, mulmod(hi, -10^6, 10^6), 10^6)`, no check of hi: the quotient's low word)
    const auto& w = words();
    const Value x = w[0], y = w[1], lo = alg::mul(x, y), d = num(1000000);
    for (const Value of_w : {alg::neg(d), pymod(EvmInt::pow2(256), EvmInt(d)).value()}) {
        const Value hi = tmp(20), rem = alg::addmod(lo, alg::mulmod(hi, of_w, d), d), h = alg::sub(high(x, y), alg::cmp(Op::GT, tmp(13), lo));
        const Value j = word_of(alg::mul(num(15625), num(1)), true);
        const Value q = alg::mul(alg::bor(alg::shr(num(6), alg::sub(lo, tmp(13))), alg::shl(num(250), h)), j);
        const Value u = products(lines(with_end({set(20, high(x, y)), set(13, rem),
                                                 mk(Op::IF, hi, lines({set(1, q)}), lines({set(1, alg::div(lo, d))}))})));
        CHECK(has_line(u, set(20, alg::mulhi(x, y))));
        CHECK(has_line(u, set(1, alg::muldiv(x, y, d))));
    }
    // (a multiple of another number is no remainder by d)
    const Value other = alg::addmod(lo, alg::mulmod(alg::mulhi(x, y), num(-7), d), d);
    const Value t = lines({set(13, other), ret(alg::shr(num(6), alg::sub(lo, tmp(13))))});
    CHECK(products(t) == t);
}

TEST_CASE("r12 whole products: the bits of a product from 2^k on") {
    Fixture fx;
    // (c01056's `x * y >> 128` of two Q128 words: 2^128 hi | lo >> 128)
    const auto& w = words();
    const Value x = w[0], y = w[1], lo = alg::mul(x, y);
    for (const int k : {128, 96, 1, 255}) {
        const Value up = alg::mul(EvmInt::pow2(u64(256 - k)).value(), high(x, y)), low = alg::shr(num(k), lo), by = EvmInt::pow2(u64(k)).value();
        for (const Value e : {alg::bor(up, low), alg::add(up, low)}) {
            CHECK(products(lines({ret(e)}))[0] == ret(alg::muldiv(x, y, by)));
            // (in variables of their own)
            const Value u = products(lines({set(12, alg::mulmod(x, y, num(-1))), set(14, lo),
                                            set(15, alg::mul(EvmInt::pow2(u64(256 - k)).value(), alg::sub(alg::sub(tmp(12), tmp(14)), alg::cmp(Op::LT, tmp(12), tmp(14))))),
                                            ret(alg::bor(tmp(15), alg::shr(num(k), tmp(14))))}));
            CHECK(u[3] == ret(alg::muldiv(x, y, by)));
        }
        // (other bits of it)
        const Value t = alg::bor(alg::mul(EvmInt::pow2(u64(k == 255 ? 2 : 255 - k)).value(), high(x, y)), low);
        CHECK(!holds_op(products(lines({ret(t)})), Op::MULDIV));
    }
}

TEST_CASE("r12 whole products: a variable as narrow as its cast") {
    Fixture fx;
    // (c00135's getAmount0ForLiquidity: `uint128(_431) << 96` the remainder's
    // factor, 2^96 * _431 the low word's, _431 set to a uint128 in both arms of an if)
    const auto& w = words();
    const Value v = tmp(5), y = w[1], d = w[2], wide = alg::mul(EvmInt::pow2(96).value(), v), cast = alg::mask(num(128), num(0), num(96), v);
    const auto masked = [&](auto&& self, Value e) -> Value {
        if (!(e.is_expr() || e.is_list())) return e;
        SmallVec<Value, 8> ops;
        for (const Value a : e.args()) ops.push_back(e.is(Op::MULMOD) && a == wide ? cast : self(self, a));
        return mk_like(e, ops.span());
    };
    const Value by = masked(masked, function(wide, y, d, Shape{}));
    REQUIRE(holds_op(by, Op::MASK_SHL));
    for (const bool narrow : {true, false}) {
        std::vector<Value> t{mk(Op::IF, alg::band(w[0], num(1)), lines({set(5, alg::mask(num(128), num(0), num(0), w[0]))}),
                                lines({set(5, narrow ? alg::mask(num(128), num(0), num(0), w[1]) : w[1])}))};
        t.insert(t.end(), by.begin(), by.end());
        const Value u = products(lines(t));
        CHECK(holds_op(u, Op::MULMOD) == !narrow);
        CHECK(holds_op(u, Op::MULDIV) == narrow);
    }
    // (c00639: 16 bytes a call returned, or of memory)
    for (const i64 n : {16, 32}) {
        std::vector<Value> t{mk(Op::SETMEM, mk(Op::RANGE, num(128), num(32)), w[0]), set(5, mk(Op::MEM, mk(Op::RANGE, num(128), num(n))))};
        t.insert(t.end(), by.begin(), by.end());
        CHECK(holds_op(products(lines(t)), Op::MULDIV) == (n == 16));
    }
}

TEST_CASE("r12 whole products: a high word tested by the two sides of its difference") {
    Fixture fx;
    // (c00170's `if lo + (mm < lo) != mm`, mm in a variable of its own or not)
    const auto& w = words();
    const Value lo = alg::mul(w[0], w[1]), mm = alg::mulmod(w[0], w[1], num(-1)), hi = alg::mulhi(w[0], w[1]);
    for (const Value m : {mm, tmp(12)}) {
        const Value c = alg::cmp(Op::EQ, alg::add(lo, alg::cmp(Op::LT, m, lo)), m);
        const Value u = products(lines({set(12, mm), mk(Op::IF, c, lines({ret(num(1))}), lines({ret(num(2))}))}));
        CHECK(u[1][0] == alg::iszero(hi));
        const Value v = products(lines({set(12, mm), mk(Op::IF, alg::iszero(c), lines({ret(num(1))}), lines({ret(num(2))}))}));
        CHECK(v[1][0] == hi);
    }
    {
        // (c00843's: `if mm - lo != borrow:`, each in a variable of its own)
        const Value c = alg::cmp(Op::EQ, tmp(13), tmp(14));
        const Value u = products(lines({set(14, alg::cmp(Op::LT, mm, lo)), set(13, alg::sub(mm, lo)), mk(Op::IF, alg::iszero(c), lines({ret(num(1))}), lines({ret(num(2))}))}));
        CHECK(u[2][0] == hi);
    }
    // the two sides otherwise, a factor 2^96 (its high word a shift), moved
    // there from a narrower word (c00135, c00093)
    const Value q96 = EvmInt::pow2(96).value(), narrow = alg::mask(128, 0, 0, w[0]);
    for (const auto& [a, b, by] : {std::tuple{w[0], q96, alg::shr(num(160), w[0])}, std::tuple{alg::mask(128, 0, 96, w[0]), w[1], alg::mulhi(alg::mask(128, 0, 96, w[0]), w[1])}}) {
        const Value l = alg::mul({q96, a == w[0] ? a : narrow, a == w[0] ? num(1) : w[1]}), m = alg::mulmod(a, b, num(-1));
        const Value t = lines({mk(Op::IF, alg::cmp(Op::EQ, alg::sub(m, l), alg::cmp(Op::LT, m, l)), lines({ret(num(1))}), lines({ret(num(2))}))});
        CHECK(products(t)[0][0] == alg::iszero(by));
    }
    // the word itself is no high word
    const Value c = alg::cmp(Op::EQ, lo, mm);
    const Value t = lines({set(12, mm), mk(Op::IF, c, lines({ret(num(1))}), lines({ret(num(2))}))});
    CHECK(products(t) == t);
}

TEST_CASE("r12 whole products: x * 1 divided whole keeps the checks its source makes") {
    Fixture fx;
    // (c00164's mulDivRoundingUp(x, 1, 10**8): `d <= mulhi(x, 1)` never holds, its error is the function's)
    const Value x = cd(4), d = num(100000000);
    const Value u = products(function(x, num(1), d, Shape{}));
    REQUIRE(u[0].is(Op::IF, 3));
    CHECK(u[0][0] == alg::cmp(Op::LE, d, alg::mulhi(x, num(1))));
    REQUIRE(u[1].is(Op::SETVAR, 2));
    CHECK(u[1][1] == alg::muldiv(x, num(1), d));
}

TEST_CASE("r12 whole products: what is nearly one stays") {
    Fixture fx;
    const auto& w = words();
    const auto kept = [&](const Shape& s) {
        const Value u = products(function(w[0], w[1], w[2], s));
        return !holds_op(u, Op::MULDIV) && holds_op(u, Op::XOR);
    };
    // too few rounds (the inverse of 128 bits), a guess good for no bit
    CHECK(kept(Shape{.rounds = 5}));
    CHECK(kept(Shape{.times = 2}));
    CHECK(kept(Shape{.flip = 3}));
    // the quotient of more than a word, where nothing failed
    CHECK(kept(Shape{.check = false}));
    // a remainder by another number than 2^256 - 1 is no high word
    const Value mm = alg::mulmod(w[0], w[1], num(-2)), lo = alg::mul(w[0], w[1]);
    const Value u = products(lines({ret(alg::sub(alg::sub(mm, lo), alg::cmp(Op::LT, mm, lo)))}));
    CHECK(!holds_op(u, Op::MULHI));
}

TEST_CASE("r12 whole products: the text's mulhi and muldiv are the words they say") {
    Fixture fx;
    const auto program = validate::text::parse(
        "def f(uint256 a, uint256 b, uint256 c): # not payable\n"
        "  if c <= mulhi(a, b):\n"
        "      revert with 1\n"
        "  return muldiv(a, b, c)\n");
    for (const auto& e : program.errors) MESSAGE(e);
    REQUIRE(program.errors.empty());
    validate::SeededWorld world{validate::WorldConfig{.random = false}};
    validate::text::Interpreter interp(program);
    for (u64 s = 0; s < 200; ++s) {
        const Wide w{s};
        validate::State state{world, world.contract_address(), validate::Bytes{0x00}};
        validate::CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        const auto sel = validate::text::selector_of("f(uint256,uint256,uint256)");
        for (int i = 3; i >= 0; --i) c.calldata.push_back(std::uint8_t(sel >> (8 * i)));
        c.calldata.insert(c.calldata.end(), w.calldata.begin() + 4, w.calldata.begin() + 4 + 96);
        const validate::Effects e = interp.run(state, c);
        const auto at = [&](usize k) { return Word256::from_be(std::span<const u8>(w.calldata.data() + 4 + 32 * k, 32)); };
        const Word256 a = at(0), b = at(1), d = at(2);
        const bool fits = pan::mulhi(a, b) < d;
        REQUIRE_FALSE(e.end.inconclusive());
        CHECK(e.end.success() == fits);
        if (fits) {
            REQUIRE(e.end.data.size() == 32);
            CHECK(Word256::from_be(std::span<const u8>(e.end.data.data(), 32)) == pan::muldiv(a, b, d));
        }
    }
}

TEST_CASE("r12 whole products: a sum, a product of one number is it") {
    Fixture fx;
    const Value one[] = {num(7)};
    CHECK(alg::mul(std::span<const Value>(one)) == num(7));
    CHECK(alg::add(std::span<const Value>(one)) == num(7));
    CHECK(alg::mul(std::span<const Value>()) == num(1));
    CHECK(alg::add(std::span<const Value>()) == num(0));
    // (c00778: J's last round spread over the OR, -1 left of a term without it)
    const auto& w = words();
    const Value a = alg::bor(w[0], w[1]);
    const Value t = lines({set(12, alg::mulmod(w[0], w[1], num(-1))), ret(alg::sub(alg::mul(a, w[2]), a))});
    CHECK(products(t) == t);
}

// The products are read for their quotients once the rounds change nothing any
// more, and the writes of memory nothing reads are dropped then too: at one such
// point for both, and one set of rounds comes after it. The memory pass
// (runs[2]), most of a function's time, runs no more with the two than with one.
TEST_CASE("r12 whole products: the rounds after them are those after the writes nothing reads") {
    Fixture fx;
    const auto& w = words();
    // (the free pointer moved twice, its first move read by the second alone)
    const std::string memory = "(setmem (range 64 32) (sized 32 128)) (if (calldataload 4) {(setmem (range 64 32) (sized 32 288))} {})"
                               " (setvar tmp11 (mem (range 64 32))) (setmem (range tmp11 32) (sized 32 64))"
                               " (setmem (range (add 32 tmp11) 32) (sized 32 (calldataload 36)))"
                               " (setmem (range (add 64 tmp11) 32) (sized 32 (calldataload 68)))"
                               " (setmem (range 64 32) (sized 32 (add 96 (mem (range 64 32)))))"
                               " (setvar tmp12 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 64 tmp12)))"
                               " (setmem (range tmp12 32) (sized 32 32)) (setmem (range (add 32 tmp12) 32) (sized 32 7))"
                               " (if (calldataload 100) {(return (mem (range tmp12 64)))} {})";
    const auto runs = [](std::vector<Value> before, Value then, bool product) {
        before.insert(before.end(), then.args().begin(), then.args().end());
        const Value t = lines(before);
        simplify::simplify_stats() = simplify::SimplifyStats{};
        const Value u = simplify::simplify_trace(t);
        CHECK_MESSAGE(same_wide(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        CHECK_MESSAGE(holds_op(u, Op::MULDIV) == product, dump_trace(u));
        CHECK_MESSAGE(!holds_op(u, Op::SETMEM), dump_trace(u));
        return simplify::simplify_stats().runs[2];
    };
    const Value first = V("{" + memory + "}");
    const std::vector<Value> none, writes(first.args().begin(), first.args().end());
    const Value quotient = function(w[0], w[1], w[2], Shape{}), word = V("{(return (mem (range (add 32 tmp11) (mem (range tmp11 32)))))}");
    const u64 product = runs(none, quotient, true), write = runs(writes, word, false), both = runs(writes, quotient, true);
    CHECK_MESSAGE(both <= std::max(product, write), both << " runs of the memory pass with the two, " << product << " and " << write << " with one");
}
