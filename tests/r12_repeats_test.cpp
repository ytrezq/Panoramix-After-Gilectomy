// Round 12, package 9: the values an ast still writes out again and again,
// named by the last of its passes (output/repeats.cpp; T24's long
// expressions, T27's members of a tuple in the calldata) - each case run by
// the trace machine before and after, on random worlds.
#include "r8_support.hpp"

#include <string>

#include "analysis/safemath.hpp"
#include "output/output.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
using namespace r8;

namespace {

Value repeats(const std::string& text) {
    const Value t = V(text);
    const Value u = output::name_repeats(t, output::TraceContext{});
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
u32 count(Value v, Value x) {
    u32 n = v == x;
    for (const Value c : v.children()) n += count(c, x);
    return n;
}
u32 sets(Value v) {
    u32 n = v.is(Op::SETVAR);
    for (const Value c : v.children()) n += sets(c);
    return n;
}
std::string store(int slot, const std::string& v) { return " (store 256 0 " + std::to_string(slot) + " " + v + ")"; }

}  // namespace

TEST_CASE("r12 repeats: the base of a tuple's members in the calldata is one name") {
    Fixture fx;
    // cd[4] + cd[36] + k, a member at each k
    std::string text = "{";
    for (int k = 0; k < 12; ++k)
        text += store(k, "(calldataload (add " + std::to_string(36 + 32 * k) + " (calldataload 4) (calldataload 36)))");
    text += " (stop)}";
    const Value u = repeats(text);
    CHECK(sets(u) == 1);
    const Value base = V("(add (calldataload 4) (calldataload 36))");
    REQUIRE(u[0].is(Op::SETVAR, 2));
    CHECK(u[0][1] == base);
    CHECK(count(u, V("(calldataload 36)")) == 1);
    CHECK(u[1][3] == mk(Op::CALLDATALOAD, mk(Op::ADD, Value::small(36), u[0][0])));
}

TEST_CASE("r12 repeats: a long expression of two lines and more, once in its name's line") {
    Fixture fx;
    const std::string e = "(div (mul (calldataload 4) (add timestamp (mul -1 (storage 256 0 5)) (mul (calldataload 36) (calldataload 68)))) 1000000007)";
    const Value ev = V(e);
    {
        const Value u = repeats("{" + store(1, e) + store(2, "(add 1 " + e + ")") + store(3, "(mul " + e + " (calldataload 100))") + " (stop)}");
        CHECK(count(u, ev) == 1);
        CHECK(sets(u) == 1);
    }
    {
        // (a store of the slot it reads between: the value read after is another)
        const Value u = repeats("{" + store(1, e) + store(5, "7") + store(2, "(add 1 " + e + ")") + " (stop)}");
        CHECK(count(u, ev) == 2);
    }
    {
        // (short, or read once more only: no line for it)
        const std::string s = "(add (calldataload 4) (calldataload 36))";
        const Value u = repeats("{" + store(1, s) + store(2, s) + " (stop)}");
        CHECK(sets(u) == 0);
    }
}

TEST_CASE("r12 repeats: what both branches of an if read, what a loop reads at every iteration") {
    Fixture fx;
    const std::string e = "(div (mul (calldataload 4) (add timestamp (mul -1 (storage 256 0 5)) (mul (calldataload 36) (calldataload 68)))) 1000000007)";
    const Value ev = V(e);
    {
        const Value u = repeats("{(if (calldataload 100) {" + store(1, e) + "} {" + store(2, "(add 1 " + e + ")") + "})" + store(3, "(mul 3 " + e + ")") + " (stop)}");
        CHECK(count(u, ev) == 1);
        CHECK(u[0].is(Op::SETVAR));
    }
    {
        // (nothing an iteration stores may be read in it: the calldata's words)
        const std::string f = "(div (mul (calldataload 4) (add timestamp (mul (calldataload 36) (calldataload 68)) (mul (calldataload 100) (calldataload 132)))) 1000000007)";
        const Value u = repeats("{(while (lt loop1 3) {(store 256 0 (add 10 loop1) " + f + ") (store 256 0 (add 20 loop1) (add 1 " + f +
                                ")) (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)}) (stop)}");
        CHECK(count(u, V(f)) == 1);
        CHECK(u[0].is(Op::SETVAR));
        // the slot e reads may be one the loop stores: each iteration its own
        const Value w = repeats("{(while (lt loop1 3) {(store 256 0 (add 10 loop1) " + e + ") (store 256 0 (add 20 loop1) (add 1 " + e +
                                ")) (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)}) (stop)}");
        CHECK(count(w, ev) == 2);
    }
}

TEST_CASE("r12 repeats: not before a line where a variable it reads may not be set") {
    Fixture fx;
    // tmp5 set in one branch only, read where the same test holds
    const std::string e = "(div (mul (calldataload 4) (add tmp5 timestamp (mul (calldataload 36) (calldataload 68)))) 1000000007)";
    const std::string text = "{(if (calldataload 100) {(setvar tmp5 (calldataload 68))} {})"
                             " (if (calldataload 100) {" + store(1, e) + store(2, "(add 1 " + e + ")") + store(3, "(add 2 " + e + ")") + "} {})"
                             " (if (calldataload 100) {" + store(4, "(add 3 " + e + ")") + "} {}) (stop)}";
    // (same_runs: a variable read before it is set is a bug of the machine's)
    (void)repeats(text);
}

TEST_CASE("r12 repeats: a value one of the ast's own variables holds is read as it") {
    Fixture fx;
    const std::string e = "(mul (calldataload 4) (add (calldataload 36) timestamp))";
    const Value ev = V(e);
    {
        const Value u = repeats("{(setvar tmp5 " + e + ")" + store(1, "(add 7 " + e + ")") + store(2, "tmp5") + " (stop)}");
        CHECK(count(u, ev) == 1);
        CHECK(sets(u) == 1);
    }
    {
        // (the variable set again: it holds the value no more)
        const Value u = repeats("{(setvar tmp5 " + e + ")" + store(2, "tmp5") + " (setvar tmp5 (calldataload 68))" + store(1, "(add 7 " + e + ")") +
                                store(3, "tmp5") + " (stop)}");
        CHECK(count(u, ev) == 2);
    }
}

TEST_CASE("r12 repeats: the factor of several products is one name, whichever way round (c00411's expWad)") {
    Fixture fx;
    // x = u - k * c, the argument of each step of a polynomial: every step
    // is the sum of its products with u and with k in the normal form,
    // printed (u - k * c) * (..)
    const Value u = V("(calldataload 4)"), k = V("(sar 96 (calldataload 36))"), t = V("(sar 96 (calldataload 68))");
    const Value c = (EvmInt::pow2(95) + EvmInt(i64(12345))).value();
    const auto big = [](int bits, i64 d) { return (EvmInt::pow2(u64(bits)) + EvmInt(d)).value(); };
    const Value x = alg::sub(u, alg::mul(c, k));
    const Value steps[] = {
        alg::mul(x, alg::add(x, big(101, 7))),                                   // x * (x + a)
        alg::mul(x, alg::add(t, big(110, 9))),                                   // x * (t + b)
        alg::mul(alg::neg(x), alg::sub(big(112, 5), t)),                         // x * (t - d), as -x * (d - t)
        alg::mul(alg::neg(x), alg::add(t, big(99, 3))),                          // -x * (t + e)
        alg::add(alg::mul(x, V("(calldataload 100)")), V("(calldataload 132)")),  // x * z + w
    };
    std::vector<Value> lines;
    for (usize i = 0; i < std::size(steps); ++i) {
        REQUIRE(steps[i].is(Op::ADD));
        lines.push_back(mk(Op::STORE, Value::small(256), Value::small(0), Value::small(i64(i) + 1), steps[i]));
    }
    lines.push_back(V("(stop)"));
    const Value before = mk_trace(std::span<const Value>(lines));
    const Value after = output::name_repeats(before, output::TraceContext{});
    CHECK_MESSAGE(same_runs(before, after), dump_trace(before) << "\n->\n" << dump_trace(after));
    CHECK(sets(after) == 1);
    REQUIRE(after[0].is(Op::SETVAR, 2));
    CHECK(after[0][1] == x);  // (the way round most of them have it)
    CHECK(count(after, u) == 1);
    CHECK(count(after, k) == 1);
    // the ast's own variable that holds it, or its opposite
    for (const Value held : {x, alg::neg(x)}) {
        lines.insert(lines.begin(), mk(Op::SETVAR, V("tmp5"), held));
        const Value b = mk_trace(std::span<const Value>(lines)), a = output::name_repeats(b, output::TraceContext{});
        CHECK_MESSAGE(same_runs(b, a), dump_trace(b) << "\n->\n" << dump_trace(a));
        CHECK(sets(a) == 1);
        CHECK(count(a, u) == 1);
        lines.erase(lines.begin());
    }
}

TEST_CASE("r12 repeats: a term of a sum that prints as a product is no word of the text") {
    Fixture fx;
    // two steps with c^2 * k * k and -2c * u * k among their terms: a name for
    // one would be read by neither, the products it is part of written out as
    // the sums they were
    const Value u = V("(calldataload 4)"), k = V("(sar 96 (calldataload 36))");
    const Value c = (EvmInt::pow2(95) + EvmInt(i64(12345))).value();
    const Value x = alg::sub(u, alg::mul(c, k));
    const Value y = alg::mul(x, alg::add(x, (EvmInt::pow2(101) + EvmInt(i64(7))).value()));
    const Value z = alg::mul(x, alg::sub(x, (EvmInt::pow2(103) + EvmInt(i64(9))).value()));
    const auto store = [](i64 at, Value v) { return mk(Op::STORE, Value::small(256), Value::small(0), Value::small(at), v); };
    for (const Value before : {mk_trace({store(1, y), V("(stop)")}), mk_trace({store(1, y), store(2, z), V("(stop)")})}) {
        const Value after = output::name_repeats(before, output::TraceContext{});
        CHECK_MESSAGE(same_runs(before, after), dump_trace(before) << "\n->\n" << dump_trace(after));
        CHECK(sets(after) <= 1);
        for (const Value l : after.args())
            if (l.is(Op::SETVAR, 2)) CHECK(l[1] == x);
    }
}

TEST_CASE("r12 repeats: nothing worth a name, the ast as it was - its sums too") {
    Fixture fx;
    // x * (a - b), spread by the normal form: printed (a - b) * x, one line
    const Value v = alg::mul(V("(calldataload 4)"), alg::sub(V("(calldataload 36)"), V("(calldataload 68)")));
    const Value before = mk_trace({mk(Op::STORE, Value::small(256), Value::small(0), Value::small(1), v), V("(stop)")});
    CHECK(output::name_repeats(before, output::TraceContext{}) == before);
}

TEST_CASE("r12 repeats: one operation of words that have names says more than a number") {
    Fixture fx;
    const auto sets_of = [](const std::string& e) {
        std::string text = "{(setvar tmp7 (calldataload 4)) (setvar tmp8 (calldataload 36))";
        for (int k = 0; k < 10; ++k) text += store(k, "(div " + std::to_string(k + 2) + " " + e + ")");
        return sets(repeats(text + " (stop)}")) - 2;
    };
    // block.timestamp - _7; ceil32(_7); min(_7, _8); address(cd[_7 + 68]): as they are, ten times
    CHECK(sets_of("(add timestamp (mul -1 tmp7))") == 0);
    CHECK(sets_of("(mask_shl 251 5 5 (add 31 tmp7))") == 0);
    CHECK(sets_of("(min tmp7 tmp8)") == 0);
    CHECK(sets_of("(mask_shl 160 0 0 (calldataload (add 68 tmp7)))") == 0);
    // one more operation: a name
    CHECK(sets_of("(add timestamp (mul -1 tmp7 tmp8))") == 1);
    CHECK(sets_of("(add tmp8 (mask_shl 251 5 5 (add 31 tmp7)))") == 1);
}

TEST_CASE("r12 repeats: a place is named without its number of bytes") {
    Fixture fx;
    // a length and the bytes after it, 32 further on: what both are past, named
    const std::string base = "(add (mask_shl 251 5 5 (add 31 tmp7)) (mask_shl 251 5 5 (add 31 tmp8)))";
    const auto at = [&](int k) { return "(add " + std::to_string(k) + " " + base.substr(5); };
    std::string text = "{(setvar tmp7 (calldataload 4)) (setvar tmp8 (calldataload 36))";
    for (int k = 0; k < 6; ++k) text += " (setmem (range " + at(128 + 32 * k) + " 32) (sized 32 " + std::to_string(k + 1) + "))";
    const Value u = repeats(text + " (return (mem (range " + at(128) + " 192)))}");
    CHECK(sets(u) == 3);
    CHECK(count(u, V(base)) == 1);
    for (const Value l : u.args())
        if (l.is(Op::SETVAR, 2)) CHECK_FALSE((l[1].is(Op::ADD) && l[1][0].is_int()));
}

TEST_CASE("r12 repeats: bytes put together are the word they make, no name for a piece") {
    Fixture fx;
    // (c00825's `if mem[164 len 4] != 1:`, `!= 2:`..., the four bytes one by one)
    const auto byte = [](int at, int up) {
        return "(mask_shl 8 0 " + std::to_string(up) + " (mem (range (add " + std::to_string(at) + " (mask_shl 251 5 0 (calldataload 36))) 1)))";
    };
    const std::string four = "(or " + byte(164, 24) + " " + byte(165, 16) + " " + byte(166, 8) + " " + byte(167, 0) + ")";
    const std::string text = "{(setmem (range 0 32) (sized 32 (calldataload 4)))" + store(1, "(eq 1 " + four + ")") + store(2, "(eq 2 " + four + ")") +
                             store(3, "(eq 3 " + four + ")") + " (stop)}";
    const Value u = repeats(text);
    CHECK(count(u, V("(mem (range (add 164 (mask_shl 251 5 0 (calldataload 36))) 1))")) + count(u, V("(mem (range (add 164 tmp1) 1))")) == 3);
    // (c00032's approve: a selector over the top of an address, the rest after)
    const std::string head = "(or 0x095ea7b300000000000000000000000000000000000000000000000000000000 (mask_shl 128 32 -32 (calldataload 36)))";
    const std::string out = "(setmem (range 160 36) (data (sized 32 " + head + ") (sized 4 (mask_shl 32 0 0 (calldataload 36)))))";
    CHECK(sets(repeats("{" + out + " (setmem (range 256 36) (data (sized 32 " + head + ") (sized 4 (mask_shl 32 0 0 (calldataload 36))))) (return (mem (range 160 132)))}")) == 0);
}

TEST_CASE("r12 repeats: the length of a slice that is a difference stays as it is, a sum in it too") {
    Fixture fx;
    // (c01075's `mem[a + b + 608 len _39 - a - b - 608]`)
    const std::string a = "(mask_shl 251 5 0 (add 31 (calldataload 4)))", b = "(mask_shl 251 5 0 (add 31 (calldataload 36)))";
    const std::string place = "(add 608 " + a + " " + b + ")", length = "(add -608 (add tmp5 (mul -1 " + a + ") (mul -1 " + b + ")))";
    const Value u = repeats("{(setvar tmp5 (add 640 " + a + " " + b + ")) (setmem (range " + place + " 32) (sized 32 7)) (setmem (range (add 32 " + place + ") 32) (sized 32 8))"
                            " (return (mem (range " + place + " " + length + ")))}");
    CHECK(count(u, V(length)) == 1);
    // (rounded, c00016's `len floor32(cd[b] - cd[a] + 31)`; the bounds read elsewhere, named there)
    const std::string base = " (calldataload 4) (calldataload 68) (mask_shl 251 5 0 (calldataload 132))";
    const std::string from = "(calldataload (add 36" + base + "))", to = "(calldataload (add 68" + base + "))";
    const std::string rounded = "(mask_shl 251 5 0 (add 31 " + to + " (mul -1 " + from + ")))";
    const std::string uses = store(1, "(mul " + from + " (calldataload 100))") + store(2, "(add 7 " + from + ")") + store(3, "(div " + to + " 7)") + store(4, "(add 9 " + to + ")") +
                             store(5, "(add 11 " + to + " (calldataload 132))") + store(6, "(add 12 " + from + " (calldataload 132))");
    const Value w = repeats("{(setmem (range 128 64) (calldata_bytes 4 64))" + uses + " (return (mem (range 128 " + rounded + ")))}");
    CHECK(count(w, V(rounded)) == 1);
    CHECK(sets(w) >= 1);
}

TEST_CASE("r12 repeats: the number a computation is modulo has a name") {
    Fixture fx;
    // (c00719's `mulmod(x, y, 0x30644e72...)`, the 66 characters at every step)
    const std::string m = "0x30644e72e131a029b85045b68181585d2833e84879b9709143e1f593f0000001";
    const auto steps = [&](int n, const std::string& by) {
        std::string s = "{(setvar tmp1 (calldataload 4))";
        for (int k = 0; k < n; ++k)
            s += " (setvar tmp1 (" + std::string(k % 2 ? "addmod" : "mulmod") + " tmp1 (calldataload " + std::to_string(36 + 32 * (k % 4)) + ") " + by + "))";
        return s + store(1, "tmp1") + store(2, m) + " (stop)}";
    };
    const Value u = repeats(steps(9, m));
    // (in its name's line; stored as a number, it is one)
    CHECK(count(u, V(m)) == 2);
    CHECK(sets(u) == sets(V(steps(9, m))) + 1);
    // (its name where a sum, a comparison has it: the opposite of a point's ordinate, a scalar's range)
    std::string text = steps(9, m);
    text = text.substr(0, text.rfind(" (stop)}")) + store(3, "(add " + m + " (mul -1 (calldataload 36)))") + store(4, "(lt (calldataload 68) " + m + ")") + " (stop)}";
    const Value w = repeats(text);
    CHECK(count(w, V(m)) == 2);
    for (const auto& [n, by] : {std::pair<int, std::string>{5, m}, std::pair<int, std::string>{9, "1000000007"}}) {
        const Value t = V(steps(n, by));
        CHECK(output::name_repeats(t, output::TraceContext{}) == t);
    }
}

TEST_CASE("r12 repeats: a name lasts past an if, a loop that sets many variables") {
    Fixture fx;
    // (ensdom's P-256: the curve's prime named before a loop of a thousand
    // lines, 354 times in full after it; a summary lists 32 variables)
    const std::string p = "0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff";
    const std::string e = "(div (mul (calldataload 4) (add tmp5 timestamp (mul (calldataload 36) (calldataload 68)))) 1000000007)";
    std::string many, last;
    for (int k = 0; k < 40; ++k) many += " (setvar tmp" + std::to_string(100 + k) + " (add " + std::to_string(k + 1) + " (calldataload 100)))";
    for (int k = 0; k < 4; ++k) last += store(20 + k, "(mulmod (calldataload " + std::to_string(4 + 32 * k) + ") tmp1 " + p + ")");
    const auto text = [&](const std::string& line) {
        return "{(setvar tmp5 (calldataload 100)) (setvar tmp1 (calldataload 4))" + store(1, "(mulmod tmp1 tmp1 " + p + ")") + store(2, "(addmod tmp1 7 " + p + ")") + store(3, e) +
               store(4, "(add 1 " + e + ")") + line + last + store(5, "(add 2 " + e + ")") + store(6, "(add 3 " + e + ")") + " (stop)}";
    };
    const std::string branch = " (if (calldataload 132) {" + many + store(30, "tmp139") + "} {})";
    const std::string loop = " (while (lt loop1 3) {" + many + " (store 256 0 (add 40 loop1) tmp139) (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)})";
    for (const std::string& line : {branch, loop}) {
        const Value u = repeats(text(line));
        CHECK(count(u, V(p)) == 1);
        CHECK(count(u, V(e)) == 1);
        CHECK(sets(u) == sets(V(text(line))) + 2);
    }
    // (one of the many is what e reads: the part of it that isn't has the name)
    const std::string other = " (if (calldataload 132) {" + many + " (setvar tmp5 7)" + store(30, "tmp139") + "} {})";
    const Value w = repeats(text(other));
    CHECK(count(w, V("(mul (calldataload 36) (calldataload 68))")) == 1);
    CHECK(count(w, V(e)) == 0);
    CHECK(count(w, V("1000000007")) == 4);
}

TEST_CASE("r12 repeats: a value by a test is a value like another") {
    Fixture fx;
    // (c00843's saturatingSub(a, b): `a - b if a - b <= a else 0`, the factor of a whole product)
    const std::string d = "(add (calldataload 4) (mul -1 (storage 256 0 5)))", x = "(mul " + d + " (le " + d + " (calldataload 4)))";
    const Value u = repeats("{" + store(1, "(mulhi " + x + " (calldataload 36))") + store(2, "(muldiv " + x + " (calldataload 36) 1000)") +
                            store(3, "(muldiv " + x + " (calldataload 68) 1000)") + " (stop)}");
    // (once, as the choice it prints; the flag spread over the difference, or not)
    const std::string shown = output::print_trace(u, output::TraceContext{});
    CHECK_MESSAGE(shown.starts_with("  _1 = cd[4] - stor[5] if cd[4] - stor[5] <= cd[4] else 0\n"), shown);
    CHECK(shown.find(" else 0", shown.find(" else 0") + 1) == std::string::npos);
    CHECK(sets(u) == 1);
    // (a number by a test: a size)
    const std::string size = "(mul 32 (gt (div (calldataload 4) (add 7 (calldataload 36))) (calldataload 68)))";
    CHECK(sets(repeats("{" + store(1, "(add 1 " + size + ")") + store(2, "(add (calldataload 100) " + size + ")") + " (stop)}")) == 0);
}

TEST_CASE("r12 repeats: a sum read as the opposite of a name, in a longer one") {
    Fixture fx;
    // x = a / 7 - b * c: x * d three times, and e - x
    const std::string x = "(add (div (calldataload 4) 7000007) (mul -1 (calldataload 36) (calldataload 68)))";
    const Value xv = V(x), e = V("(calldataload 100)");
    std::vector<Value> lines;
    for (int k = 0; k < 3; ++k)
        lines.push_back(mk(Op::STORE, Value::small(256), Value::small(0), Value::small(k + 1), alg::mul(xv, V("(calldataload " + std::to_string(132 + 32 * k) + ")"))));
    lines.push_back(mk(Op::STORE, Value::small(256), Value::small(0), Value::small(9), alg::sub(e, xv)));
    lines.push_back(V("(stop)"));
    const Value t = mk_trace(std::span<const Value>(lines)), u = output::name_repeats(t, output::TraceContext{});
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK(sets(u) == 1);
    CHECK(count(u, V("(div (calldataload 4) 7000007)")) == 1);
}

TEST_CASE("r12 repeats: a choice reads each of its words once, as it prints") {
    Fixture fx;
    // min(a, b), the node b ^ ((a < b) * (a ^ b)): a three times in it, once in the text
    const std::string a = "(div (mul timestamp (calldataload 4)) (add 7 (storage 256 0 5) (calldataload 68)))", b = "(calldataload 36)";
    const std::string least = "(xor " + b + " (mul (lt " + a + " " + b + ") (xor " + a + " " + b + ")))";
    CHECK(sets(repeats("{" + store(1, least) + " (stop)}")) == 0);
    // two more lines read it: its name, the choice still one
    const Value u = repeats("{" + store(1, least) + store(2, "(add 1 " + a + ")") + store(3, "(mul 3 " + a + ")") + " (stop)}");
    CHECK(count(u, V(a)) == 1);
    CHECK(output::print_exp(u[1][3], output::TraceContext{}) == "min(_1, cd[36])");
    // `x if c else 0`, x a product: one factor of the node's product, still
    const std::string x = "(mul " + a + " (calldataload 100))", some = "(xor " + x + " (mul (lt " + b + " 9) " + x + "))";
    const Value w = repeats("{(setvar tmp5 " + x + ")" + store(1, some.substr(0, 5) + "tmp5 (mul (lt " + b + " 9) tmp5))") + " (stop)}");
    CHECK(output::print_exp(w[w.size() - 2][3], output::TraceContext{}).starts_with("0 if cd[36] < 9 else "));
}

TEST_CASE("r12 repeats: an absolute value keeps its form, whichever way round a name has its word") {
    Fixture fx;
    // (the pool manager's `_98 = _32 - _113`, then the arithmetic of |_113 - _32| with _98 in half of it)
    const Value x = V("(add (calldataload 4) (mul -1 (calldataload 36) (calldataload 68)))");
    const auto store = [](i64 at, Value v) { return mk(Op::STORE, Value::small(256), Value::small(0), Value::small(at), v); };
    const auto abs = [](Value v) {
        const Value sign = mk(Op::SAR, Value::small(255), v);
        return mk(Op::XOR, alg::add(v, sign), sign);
    };
    for (const Value v : {x, alg::neg(x)}) {
        std::vector<Value> lines{store(9, abs(v))};
        for (int k = 0; k < 3; ++k) lines.push_back(store(k + 1, alg::div(x, Value::small(7 + k))));
        lines.push_back(V("(stop)"));
        const Value t = mk_trace(std::span<const Value>(lines)), u = output::name_repeats(t, output::TraceContext{});
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        CHECK(sets(u) == 1);
        REQUIRE(u[0].is(Op::SETVAR, 2));
        CHECK(output::print_exp(u[1][3], output::TraceContext{}) == "abs(" + output::print_exp(u[0][0], output::TraceContext{}) + ")");
    }
}

TEST_CASE("r12 repeats: a copy nothing read before the names stays") {
    Fixture fx;
    // (c00713: `if c: _347 = _317 else: _347 = ..`, what follows cut: an arm of its own)
    const std::string e = "(mul (calldataload 4) (add (calldataload 36) timestamp))";
    const Value u = repeats("{(setvar tmp5 " + e + ") (if (calldataload 100) {(setvar tmp6 tmp5)} {(setvar tmp6 (add 1 tmp5))})" + store(1, "(add 7 " + e + ")") +
                            store(2, "tmp5") + " (stop)}");
    REQUIRE(u[1].is(Op::IF, 3));
    CHECK(u[1][1].size() == 1);
    CHECK(u[1][2].size() == 1);
}

TEST_CASE("r12 repeats: two slices compared stay so") {
    Fixture fx;
    // (c01064: `mem[a len 4] == mem[b len 4]`, for the algebra 2^224 one - 2^224 other
    // is 0, which as a product is (one - other) << 224)
    const std::string k = "0x100000000000000000000000000000000000000000000000000000000";
    const std::string d = "(add (mul " + k + " (mem (range 64 4))) (mul -" + k + " (mem (range 96 4))))";
    const std::string e = "(div (mul (calldataload 4) (add timestamp (mul -1 (storage 256 0 5)) (mul (calldataload 36) (calldataload 68)))) 1000000007)";
    const std::string text = "{(setmem (range 64 64) (data (sized 32 (calldataload 4)) (sized 32 (calldataload 36)))) (if (iszero " + d + ") {" + store(1, e) + "} {}) (if " + d +
                             " {" + store(2, e) + "} {})" + store(3, "(add 1 " + e + ")") + " (stop)}";
    const Value u = repeats(text);
    CHECK(sets(u) == 1);
    const std::string shown = output::print_trace(u);
    CHECK_MESSAGE(shown.find("if mem[64 len 4] == mem[96 len 4]:") != std::string::npos, shown);
    CHECK_MESSAGE(shown.find("if mem[64 len 4] != mem[96 len 4]:") != std::string::npos, shown);
    // (c01035's guard, a difference by a flag: the product, its two tests, is the shorter form)
    const std::string flag = "(gt (calldataload 36) (div -1 (add 7 (calldataload 100))))";
    const Value w = repeats("{(if (iszero (add (mul " + flag + " (calldataload 4)) (mul -1000 " + flag + "))) {" + store(1, "1") + "} {}) (stop)}");
    const std::string guard = output::print_trace(w);
    CHECK_MESSAGE(guard.find("if cd[4] == 1000 or cd[36] <= -1 / (cd[100] + 7):") != std::string::npos, guard);
}

TEST_CASE("r12 repeats: one operation of named words keeps them, but in a line no reader sees whole") {
    Fixture fx;
    // (c00440's `uint128(uint128(claimData[_param1].field_1024) + 1)`, six times in one line)
    const std::string e = "(mask_shl 128 0 0 (add 1 (mask_shl 128 0 0 (mul (calldataload 4) (calldataload 100)))))";
    const auto line = [&](int n) {
        std::string s = "(calldataload 36)";
        for (int k = 0; k < n; ++k) s = "(xor (div (calldataload " + std::to_string(132 + 32 * k) + ") " + (k % 2 ? e : "(add " + std::to_string(k + 3) + " " + e + ")") + ") " + s + ")";
        return store(1, s);
    };
    const Value v = V(e);
    REQUIRE(output::print_exp(v, output::TraceContext{}).size() < 60);
    // (two of them in a short line; in a page's, one name)
    const Value a = repeats("{" + line(2) + " (stop)}"), b = repeats("{" + line(8) + " (stop)}");
    CHECK_MESSAGE(output::print_trace(b).find("\n") < 80, output::print_trace(b));
    CHECK(sets(b) == 1);
    CHECK(count(b, v) == 1);
    CHECK(sets(a) <= 1);
}

TEST_CASE("r12 repeats: a word of memory read at many places has a name") {
    Fixture fx;
    // (the pool's `mem[752 len 16]`, its liquidity, at 36: where it is, not what)
    const auto lines = [](int n) {
        std::string s = "{(setmem (range 736 32) (sized 32 (calldataload 4)))";
        for (int k = 0; k < n; ++k) s += store(k, "(div (calldataload " + std::to_string(4 + 32 * (k % 6)) + ") (mem (range 752 16)))");
        return s + " (stop)}";
    };
    const Value word = V("(mem (range 752 16))"), u = repeats(lines(5));
    CHECK(count(u, word) == 1);
    CHECK(sets(u) == 1);
    CHECK(sets(repeats(lines(3))) == 0);
}

TEST_CASE("r12 repeats: a SafeMath call a name made is its arithmetic where a line may not evaluate it") {
    Fixture fx;
    // (c00101: `not stor[sha3(SafeMath.sub(_1, 1), ..) + 3] and x < SafeMath.sub(_1,
    // 1)`: the first operand's call evaluated for the name before the line)
    SafeMathTable table;
    SafeMathTable::Fn sub;
    const Value a = Value::name(NameKind::SAFEMATH_PARAM, 0), b = Value::name(NameKind::SAFEMATH_PARAM, 1);
    sub.op = SafeMathTable::Arith::Sub;
    sub.result = alg::sub(a, b);
    sub.checks.push_back(SafeMathTable::Check{alg::cmp(Op::GT, b, a), SafeMathTable::Fail::Revert, 0, mk(Op::REVERT, Value::none()), {}});
    table.fns.push_back(sub);
    output::TraceContext ctx;
    ctx.safemath = &table;
    const auto named = [&](Value t) {
        const Value u = output::name_repeats(t, ctx);
        FunctionInfo fn;
        fn.kind = FunctionInfo::Kind::Selector;
        exec::Program p;
        p.safemath = &table;
        exec::Machine m(p);
        for (u64 s = 0; s < 32; ++s) {
            World w1{s}, w2{s};
            if (s < 4) std::fill_n(w1.calldata.begin() + 4, 32, u8(0)), std::fill_n(w2.calldata.begin() + 4, 32, u8(0));  // (0 - 1: it fails)
            const exec::Outcome x = m.run(w1, fn, t), y = m.run(w2, fn, u);
            CHECK(x.status != exec::Status::Bug);
            CHECK(x.status == y.status);
            CHECK(x.data == y.data);
            CHECK(w1.effects == w2.effects);
        }
        return u;
    };
    const std::string call = "(safemath 0 (calldataload 4) 1)";
    const std::string slot = "(sha3 (sized 32 " + call + ") (sized 32 (storage 256 0 5)) (sized 32 (calldataload 68)))";
    const auto line = [&](int k) {
        return " (setvar tmp" + std::to_string(20 + k) + " (land (iszero (storage 256 0 (add " + std::to_string(k) + " " + slot + "))) (lt (calldataload 36) " + call + ")))";
    };
    // (a word made of it named - its call is run by the name's line -, read past an `and`)
    const std::string word = "(div (mul " + call + " (add timestamp (calldataload 68))) 1000000007)";
    const auto of_word = [&](int k) { return " (setvar tmp" + std::to_string(20 + k) + " (land (iszero (add " + std::to_string(k) + " " + word + ")) (lt (calldataload 36) " + call + ")))"; };
    const Value u = named(V("{" + of_word(3) + of_word(4) + store(1, "(add tmp23 tmp24)") + store(2, "(add 7 " + word + ")") + " (stop)}"));
    CHECK(count(u, V(call)) == 1);
    CHECK_MESSAGE(count(u, V("(add -1 (calldataload 4))")) == 2, dump_trace(u));
    // (the key of a slot, c00671's: the key has the name, the slot's hash stays in its place)
    const Value key = named(V("{" + line(3) + line(4) + store(1, "(add tmp23 tmp24)") + store(2, "(storage 256 0 (add 7 " + slot + "))") + " (stop)}"));
    CHECK_MESSAGE(count(key, V(call)) == 1, dump_trace(key));
    CHECK(count(key, V("(add -1 (calldataload 4))")) == 0);
    CHECK(sets(key) == 3);
    // (a line that evaluates it at once itself keeps it in both)
    CHECK(count(named(V("{" + line(3) + " (stop)}")), V(call)) == 2);
    // (one with another in it, c00671's `SafeMath.mul(_param6, SafeMath.div(_86, _param8))`: both)
    const std::string outer = "(safemath 0 " + call + " (calldataload 100))", e = "(add (calldataload 164) (mul (calldataload 196) (calldataload 228)) (mul -1 (div " + outer + " 1000)))";
    std::vector<Value> lines;
    for (int k = 1; k < 7; ++k) lines.push_back(mk(Op::STORE, Value::small(256), Value::small(0), Value::small(k), alg::add(Value::small(k), alg::normalize(V(e)))));
    const Value last = V("{(setvar tmp30 (land (calldataload 132) (lt (calldataload 36) (div " + outer + " 1000)))) " + store(8, "tmp30") + " (stop)}");
    for (const Value l : last.args()) lines.push_back(l);
    const Value w = named(mk_trace(std::span<const Value>(lines)));
    // (whatever got the name, no call stands where a line may skip it)
    const auto skipped = [](auto&& self, Value v, bool lazy) -> u32 {
        u32 n = lazy && v.is(Op::SAFEMATH);
        for (u32 k = 0; v.is_expr() || v.is_list() ? k < v.size() : false; ++k) n += self(self, v[k], lazy || (k > 0 && (v.is(Op::LAND) || v.is(Op::LOR))));
        return n;
    };
    CHECK_MESSAGE(skipped(skipped, w, false) == 0, dump_trace(w));
    CHECK_MESSAGE(count(w, V(outer)) == 1, dump_trace(w));
    // (an arm of a branchless select, c00778's `10**18 ^ (10**18 ^ muldiv(SafeMath.add(10000,
    // stor4), 10**18, 10000)) * (n % 2)`: its name makes it the choice, few characters as it saves)
    const std::string one = "1000000000000000000", m = "(muldiv " + call + " " + one + " 10000)";
    const std::string select = "(xor " + one + " (mul (mask_shl 1 0 0 (calldataload 36)) (xor " + one + " " + m + ")))";
    // (twenty ifs deep too: there the line's indentation is more than the characters the name saves)
    for (const int deep : {0, 20}) {
        std::string arm = "(if (iszero " + m + ") {" + store(3, "9") + "} {}) " + store(1, select) + store(2, "(add 1 " + m + ")") + " (stop)";
        for (int k = 0; k < deep; ++k) arm = "(if (lt " + std::to_string(k) + " (calldataload 132)) {" + arm + "} {(stop)})";
        const Value x = named(V("{" + arm + "}"));
        const std::string shown = output::print_trace(x, ctx);
        CHECK_MESSAGE(shown.find("_1 if cd[36] % 2 else 10**18") != std::string::npos, shown);
        CHECK(count(x, V(m)) == 1);
    }
    // (c00005's `_132 * bool(SafeMath.mul(_130, _1866))`, in a product by a flag that a
    // call in it keeps from being a choice: the call's name, as deep)
    for (const int deep : {0, 10}) {
        const std::string flag = "(gt (calldataload 68) 7)", other = "(mul (calldataload 100) (bool " + call + "))";
        std::string arm = store(3, "(mul (div (calldataload 132) (add 7 " + other + ")) " + flag + ")") + store(1, "(mul (add 1 " + other + ") " + flag + ")") + " (stop)";
        for (int k = 0; k < deep; ++k) arm = "(if (lt " + std::to_string(k) + " (calldataload 132)) {" + arm + "} {(stop)})";
        const Value x = named(V("{" + arm + "}"));
        const std::string shown = output::print_trace(x, ctx);
        CHECK_MESSAGE(count(x, V(call)) == 1, shown);
        CHECK_MESSAGE(shown.find(" = cd[132] / (cd[100] * bool(_1) + 7) if cd[68] > 7 else 0") != std::string::npos, shown);
        CHECK_MESSAGE(shown.find(" = cd[100] * bool(_1) + 1 if cd[68] > 7 else 0") != std::string::npos, shown);
    }
}

TEST_CASE("r12 repeats: a word by a flag in a sum or a length has a name - the choice it is") {
    Fixture fx;
    const auto shown = [](Value v) { return output::print_exp(v, output::TraceContext{}); };
    // (c00998's `len (_48 - 4) * (not Mask(192, 64, _48 - 4))`, the flag spread
    // over the sum's terms: read twice, few characters as its name saves)
    const auto normal = [](const std::string& e) { return dump(alg::normalize(V(e))); };
    const std::string c = "(lt (calldataload 36) (calldataload 68))", x = "(mask_shl 5 0 0 (calldataload 4))", p = normal("(add (mul 32 " + c + ") (mul " + c + " " + x + "))");
    REQUIRE(V(p).is(Op::ADD, 2));
    REQUIRE(shown(V("(add tmp7 " + p + ")")).find("(cd[36] < cd[68]) * ") != std::string::npos);
    {
        const Value u = repeats("{(setmem (range 128 96) (calldata_bytes 0 96)) (setmem (range 160 " + p + ") (calldata_bytes 68 " + p + ")) (return (mem (range 128 128)))}");
        REQUIRE(sets(u) == 1);
        CHECK(shown(u[1][1]) == "cd[4] % 32 + 32 if cd[36] < cd[68] else 0");
        CHECK(u[2][0][1] == u[1][0]);
    }
    {
        // (the product as it is, `c * (32 + x)`, in a sum: the same word)
        const std::string whole = "(mul " + c + " (add 32 " + x + "))";
        REQUIRE(V(whole).is(Op::MUL));
        REQUIRE(alg::normalize(V(whole)) == V(p));
        const Value u = repeats("{(setmem (range 128 96) (calldata_bytes 0 96)) (setmem (range 160 " + p + ") (calldata_bytes 68 " + p + ")) (return (mem (range 128 (add 32 " + whole + "))))}");
        REQUIRE_MESSAGE(sets(u) == 1, dump_trace(u));
        CHECK_MESSAGE(count(u, V(c)) == 1 + (V(p)[0].is(Op::MUL) && V(p)[1].is(Op::MUL)), dump_trace(u));
        CHECK_MESSAGE(shown(u[3][0][0][1]) == "_1 + 32", dump_trace(u));
    }
    {
        // (in a length that is a difference, which stays as it is else: `-_49 + x * c - 32`)
        const std::string length = normal("(add 32 (mul -1 tmp5) (mul 32 " + c + ") (mul " + c + " " + x + "))");
        const Value u = repeats("{(setvar tmp5 (mask_shl 5 0 0 (calldataload 100))) (setmem (range 128 96) (calldata_bytes 0 96)) (setmem (range 160 " + length +
                                ") (calldata_bytes 68 " + length + ")) (return (mem (range 128 128)))}");
        REQUIRE_MESSAGE(sets(u) == 2, dump_trace(u));
        CHECK(shown(u[2][1]) == "cd[4] % 32 + 32 if cd[36] < cd[68] else 0");
        CHECK_MESSAGE(shown(u[3][0][1]) == "_1 - _5 + 32", shown(u[3][0][1]));
        CHECK(u[3][1][1] == u[3][0][1]);
    }
    {
        // a product of more than one word, a number among them
        const std::string q = normal("(mul -7 (calldataload 4) (calldataload 132) " + c + ")");
        const Value u = repeats("{" + store(1, "(add (calldataload 100) " + q + ")") + store(2, "(add (calldataload 164) " + q + ")") + " (stop)}");
        REQUIRE_MESSAGE(sets(u) == 1, dump_trace(u));
        CHECK(shown(u[0][1]) == "-7 * cd[4] * cd[132] if cd[36] < cd[68] else 0");
    }
    // a size, a bit by a flag: as they were
    CHECK(sets(repeats("{" + store(1, "(add (calldataload 100) (mul 32 " + c + "))") + store(2, "(add (calldataload 164) (mul 32 " + c + "))") + " (stop)}")) == 0);
}

TEST_CASE("r12 repeats: a write's place is no read, its keys are") {
    Fixture fx;
    const std::string key = "(div (mul (calldataload 4) (add timestamp (mul (calldataload 36) (calldataload 68)))) 1000000007)";
    std::string text = "{";
    for (int k = 0; k < 3; ++k) text += " (setmem (range (add " + std::to_string(128 + 32 * k) + " (mask_shl 16 0 0 " + key + ")) 32) (sized 32 " + key + "))";
    const Value u = repeats(text + " (return (sized 32 1))}");
    CHECK(count(u, V(key)) == 1);
}

TEST_CASE("r12 repeats: what prints as a name keeps it") {
    Fixture fx;
    // address(stor5), read at ten places: no number for it
    const std::string owner = "(mask_shl 160 0 0 (storage 256 0 5))";
    std::string text = "{(setvar tmp3 " + owner + ")";
    for (int k = 0; k < 10; ++k) text += store(10 + k, "(add " + std::to_string(k + 1) + " " + owner + ")");
    const Value u = repeats(text + store(30, "tmp3") + " (stop)}");
    CHECK(sets(u) == 1);
    CHECK(count(u, V(owner)) == 11);
}

TEST_CASE("r12 repeats: a variable set to another, or to what it holds") {
    Fixture fx;
    const std::string e = "(mul (calldataload 4) (add (calldataload 36) timestamp))";
    {
        // tmp6 = tmp5's value: read as tmp5, its line gone
        const Value u = repeats("{(setvar tmp5 " + e + ")" + store(1, "tmp5") + " (setvar tmp6 " + e + ")" + store(2, "(add 1 tmp6)") + store(3, "tmp6") + " (stop)}");
        CHECK(sets(u) == 1);
        CHECK(count(u, V("tmp6")) == 0);
        CHECK(count(u, V("tmp5")) == 4);
    }
    {
        // (tmp5 set again: tmp6 is what it was)
        const Value u = repeats("{(setvar tmp5 " + e + ")" + store(1, "tmp5") + " (setvar tmp6 " + e + ")" + store(2, "tmp6") +
                                " (setvar tmp5 (calldataload 68))" + store(3, "(add tmp5 tmp6)") + " (stop)}");
        CHECK(count(u, V("tmp6")) == 2);
    }
    {
        // set again to the value it holds: no line, and no arm without one
        const Value u = repeats("{(setvar tmp5 " + e + ")" + store(1, "tmp5") + " (if (calldataload 68) {(setvar tmp5 " + e + ")} {(setvar tmp5 (calldataload 100))})" +
                                store(2, "tmp5") + " (stop)}");
        CHECK(sets(u) == 2);
        REQUIRE(u[2].is(Op::IF, 3));
        CHECK(u[2] == V("(if (iszero (calldataload 68)) {(setvar tmp5 (calldataload 100))} {})"));
    }
}

TEST_CASE("r12 repeats: what says a storage slot's region stays written in its place") {
    Fixture fx;
    const auto line = [](int k, const std::string& slot) {
        return " (setmem (range " + std::to_string(128 + 32 * k) + " 32) (sized 32 (storage 256 0 " + slot + ")))";
    };
    const std::string end = " (return (mem (range 128 320)))}";
    // the slots read in u that are sums without a term that x holds in
    const auto without = [](auto&& self, Value u, Value x) -> u32 {
        u32 n = u.is(Op::STORAGE, 3) && u[2].is(Op::ADD) && std::find(u[2].begin(), u[2].end(), x) == u[2].end();
        for (const Value c : u.children()) n += self(self, c, x);
        return n;
    };
    {
        // c00964's reserves, `stor[(_param1 << 96) + (idx - 1) / 2 + 32 * Mask(..) + 64]`:
        // the index has a name, not the sum of the two
        const std::string at = "(mul 79228162514264337593543950336 (calldataload 4))";
        const std::string index = "(mul 32 (mask_shl 250 1 0 (add -1 (storage 8 248 " + at + "))))";
        std::string t = "{";
        for (int k = 0; k < 10; ++k) t += line(k, "(add " + std::to_string(64 + k) + " " + at + " " + index + ")");
        const Value u = repeats(t + end);
        CHECK(sets(u) == 1);
        CHECK(count(u, V(index)) == 1);
        CHECK_MESSAGE(without(without, u, V(at)) == 0, dump_trace(u));
    }
    {
        // c00114's `stor[t + sha3(_45 + 1)]`, the string there, its data: an array's element
        const std::string data = "(sha3 (sized 32 (add 1 (calldataload 68))))", at = "(add (calldataload 36) " + data + ")";
        std::string t = "{";
        for (int k = 0; k < 10; ++k) t += line(k, k < 5 ? at : k < 7 ? "(sha3 (sized 32 " + at + "))" : "(add (calldataload 100) (sha3 (sized 32 " + at + ")))");
        const Value u = repeats(t + end);
        CHECK_MESSAGE(sets(u) == 0, dump_trace(u));
        // (a long key in it has its name)
        const std::string key = "(div (mul (calldataload 4) (add timestamp (calldataload 36))) 1000000007)";
        const std::string of = "(sha3 (sized 32 " + key + ") (sized 32 9))";
        t = "{";
        for (int k = 0; k < 10; ++k) t += line(k, "(add (calldataload " + std::to_string(4 + 32 * k) + ") " + of + ")");
        const Value v = repeats(t + end);
        CHECK(sets(v) == 1);
        CHECK(count(v, V(key)) == 1);
        CHECK(count(v, V("(sized 32 9)")) == 10);
        // (the number of a slot that is a hash alone, read again and again: its
        // name - not in the sum it is a term of)
        t = "{";
        for (int k = 0; k < 10; ++k) t += line(k, k < 9 ? of : "(add (calldataload 36) " + of + ")");
        const Value w = repeats(t + end);
        CHECK(count(w, V("(sized 32 9)")) == 2);
    }
}

TEST_CASE("r12 repeats: a variable every arm sets to the word named before it is that word") {
    Fixture fx;
    // 0x032's fillOrder: `_585 = _5` in three arms
    const std::string e = "(div (mul (calldataload 4) (add timestamp (mul (calldataload 36) (calldataload 68)))) 1000000007)";
    const Value u = repeats("{" + store(1, e) + store(2, "(add 1 " + e + ")") + " (if (calldataload 100) {(setvar tmp5 " + e + ")} {(if (lt 7 (calldataload 132)) {(setvar tmp5 " + e + ")} {(setvar tmp5 " +
                            e + ")" + store(3, "9") + "})})" + store(4, "tmp5") + store(5, "(add 1 tmp5)") + " (stop)}");
    CHECK_MESSAGE(sets(u) == 1, dump_trace(u));
    CHECK(count(u, V("tmp5")) == 0);
    CHECK(count(u, V(e)) == 1);
    // (one arm with another word: a variable of its own)
    const Value v = repeats("{" + store(1, e) + store(2, "(add 1 " + e + ")") + " (if (calldataload 100) {(setvar tmp5 " + e + ")} {(setvar tmp5 7)})" + store(4, "tmp5") + store(5, "(add 1 tmp5)") + " (stop)}");
    CHECK(count(v, V("tmp5")) == 4);
    // (an arm where an internal call, a precompile sets it: no copy of that word)
    for (const char* line : {"(internal 100 [3 4] [tmp5])", "(precompiled 1 tmp5 2 (sized 3 0x616263))"}) {
        const Value w = V("{(setvar tmp1 (calldataload 4)) (if (calldataload 36) {(setvar tmp5 tmp1)} {(if (calldataload 68) {(setvar tmp5 tmp1)} {" + std::string(line) + "})}) (return (sized 32 tmp5))}");
        CHECK(simplify::merge_copies(w) == w);
    }
}

TEST_CASE("r12 repeats: an expression repeated in as many scopes as there are, a name in each") {
    Fixture fx;
    // (c00778: an exponentiation's base in forty arms of one function; a write
    // between two of them makes each another word)
    const std::string e = "(div (mul (calldataload 4) (add timestamp (mul (storage 256 0 5) (calldataload 68)))) 1000000007)";
    std::string t = "{";
    for (int k = 0; k < 30; ++k)
        t += " (if (lt " + std::to_string(k) + " (calldataload 36)) {" + store(100 + k, e) + store(200 + k, "(add 1 " + e + ")") + store(300 + k, "(add 2 " + e + ")") + store(5, std::to_string(k)) + "} {" + store(5, "7") + "})";
    const Value u = repeats(t + " (stop)}");
    CHECK(sets(u) == 30);
    CHECK(count(u, V(e)) == 30);
}

TEST_CASE("r12 repeats: the word of an absolute value has one name, its terms in any order") {
    Fixture fx;
    // c00788's rounding of a price's move: two long lines read |s - p| - x + (x
    // >>' 255) ^ x >>' 255 -, the first names s in it, the second x: x's terms
    // stand there in two orders, one name for both
    const std::string hash = "(sha3 (sized 32 (sha3 (sized 32 (calldataload 4)) (sized 32 (calldataload 36)) (sized 32 (calldataload 68)) (sized 32 (calldataload 100)) (sized 32 (calldataload 132)) "
                             "(sized 32 (calldataload 164)))) (sized 32 4))";
    const std::string s = "(storage 160 0 " + hash + ")", l = "(storage 128 0 (add 3 " + hash + "))", two96 = "79228162514264337593543950336";
    const std::string x = "(add (mul -1 tmp856) " + s + ")", a = "(xor (add (mul -1 tmp856) " + s + " (sar 255 " + x + ")) (sar 255 " + x + "))";
    for (const int deep : {0, 8, 12, 16, 20}) {
        std::string t = "(if (calldataload 260) {(setvar tmp856 (calldataload 196))} {(setvar tmp856 (calldataload 292))}) (if (lt " + s + " (calldataload 228)) {(setvar tmp882 (mulhi " + l + " " + a +
                        ")) (require (lt tmp882 " + two96 + ")) (setvar tmp893 (iszero (mulhi " + l + " " + a + "))) (if tmp893 {(setvar tmp924 (mask_shl 160 96 -96 (mul " + a + " " + l +
                        ")))} {(setvar tmp924 (muldiv " + l + " " + a + " " + two96 + "))}) (setvar tmp1007 (add tmp924 (bool (mulmod " + l + " " + a + " " + two96 + "))))} {(setvar tmp1007 tmp856)})" + store(1, "tmp1007") + " (stop)";
        for (int k = 0; k < deep; ++k) t = "(if (lt " + std::to_string(k + 7) + " (calldataload " + std::to_string(324 + 32 * k) + ")) {" + t + "} {(stop)})";
        const Value v = V("{" + t + "}"), u = simplify::name_values(v);
        CHECK(same_runs(v, u));
        const std::string shown = output::print_trace(u, output::TraceContext{});
        CHECK_MESSAGE(shown.find("\xe2\x80\xb2 255) ^") == std::string::npos, shown);
        CHECK(shown.find("abs(") != std::string::npos);
    }
}

TEST_CASE("r12 repeats: no name past a label left in the lines, which run again") {
    Fixture fx;
    // (a loop that is no while: the slot the word reads changes at its end)
    const std::string e = "(div (mul (calldataload 4) (add timestamp (mul (storage 256 0 5) (calldataload 68)))) 1000000007)";
    const std::string t = "{" + store(1, e) + store(2, "(add 1 " + e + ")") + " (label loopid1 {(setvar loop1 0)})" + store(3, e) + store(4, "(add 2 " + e + ")") +
                          store(5, "(add 1 (storage 256 0 5))") + " (if (lt loop1 3) {(goto loopid1 {(setvar loop1 (add 1 loop1))})} {(stop)})}";
    CHECK(repeats(t) == V(t));
}

TEST_CASE("r12 repeats: a chain of variables computed again is the first one's, to its end") {
    Fixture fx;
    // AccessManager's flags, `_4 = _3 or 0xa64d95ce.. == _1`, each function's
    // checks written out again: a step of the chain is known once the one before is
    const auto is = [](int k) { return "(eq " + std::to_string(u64(1000000007) * u64(k + 1)) + "000000000000000000000000000000000000000000000000 tmp1)"; };
    const auto chain = [&](int first) {
        std::string t = " (setvar tmp" + std::to_string(first) + " (lor " + is(0) + " " + is(1) + "))";
        for (int k = 1; k < 7; ++k) t += " (setvar tmp" + std::to_string(first + k) + " (lor tmp" + std::to_string(first + k - 1) + " " + is(k + 1) + "))";
        return t;
    };
    const Value u = repeats("{(setvar tmp1 (calldataload 4))" + chain(10) + store(1, "tmp16") + chain(20) + store(2, "tmp26") + chain(30) + store(3, "tmp36") + " (stop)}");
    CHECK_MESSAGE(sets(u) == 8, dump_trace(u));
    for (int k = 20; k < 40; ++k) CHECK(count(u, V("tmp" + std::to_string(k))) == 0);
}

TEST_CASE("r12 repeats: a sum that waits for a name in it keeps its parts") {
    Fixture fx;
    // c00638's arrays of tuples: a member's place is p + cd[idx] + cd[p + 36] +
    // cd[p + cd[p + 36] + 36] + k; its last term has a name first, then the sum
    // of the four - not two of them
    const std::string p = "(calldataload 68)", at = "(calldataload (add 36 " + p + "))", list = "(calldataload (add 36 " + p + " " + at + "))", i = "(calldataload (mul 32 (calldataload 100)))";
    std::string t = "{" + store(100, list) + store(101, "(add 1 " + list + ")") + store(102, "(add 2 " + list + ")") + store(103, "(add " + p + " " + at + ")");
    for (int k = 0; k < 12; ++k) t += store(k, "(calldataload (add " + std::to_string(36 + 32 * k) + " " + p + " " + i + " " + at + " " + list + "))");
    const Value u = repeats(t + " (stop)}");
    const auto wide = [](auto&& self, Value v) -> u32 {
        u32 n = v.is(Op::CALLDATALOAD) && v[0].is(Op::ADD) && v[0].size() > 2;
        for (const Value c : v.children()) n += self(self, c);
        return n;
    };
    CHECK_MESSAGE(wide(wide, u) == 1, dump_trace(u));  // (cd[p + 36]'s own term: the list's line)
}

TEST_CASE("r12 repeats: a variable that is one number wherever it is set is that number") {
    Fixture fx;
    // (c01001's updateModule: `_43 = 0`, then `_22 = _43 + (n + 31) / 32`, `_22 = _43`)
    const Value u = repeats("{(setvar tmp1 0) (if (calldataload 4) {(setvar tmp2 (add tmp1 (storage 256 0 1)))} {(setvar tmp2 tmp1)})" +
                            store(5, "tmp2") + store(6, "(add tmp2 7)") + " (stop)}");
    CHECK(count(u, V("tmp1")) == 0);
    CHECK(count(u, V("(setvar tmp2 (storage 256 0 1))")) == 1);
    CHECK(count(u, V("(setvar tmp2 0)")) == 1);
    // each arm the same one
    const Value v = repeats("{(if (calldataload 4) {(store 256 0 1 7) (setvar tmp1 3)} {(store 256 0 2 7) (setvar tmp1 3)})" + store(5, "tmp1") + " (stop)}");
    CHECK(count(v, V("(store 256 0 5 3)")) == 1);
    CHECK(sets(v) == 0);
    // two numbers: a variable
    const Value w = repeats("{(if (calldataload 4) {(setvar tmp1 3)} {(setvar tmp1 4)})" + store(5, "tmp1") + " (stop)}");
    CHECK(count(w, V("tmp1")) == 3);
}
