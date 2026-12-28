// Round 12, T23: a loop that computes a power by squaring, with a check of
// the overflow at each step, is the power with the bound its checks are
// (loops/powers.cpp); the arms and the tests around it (simplify/arms.cpp,
// exp.cpp one_bound). Each rewrite run in the trace machine beside the
// original for every exponent around the bounds - no iteration, one, two,
// many, the edge of the overflow - and bases around the roots of 2^256; and
// the shapes that must stay loops.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/facts.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
#include "loops/loops.hpp"
#include "simplify/internal.hpp"
#include "simplify/simplify.hpp"

using namespace pan;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture() {
        init();
        budget.attach_thread();
        ctx = Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture() {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

// a call of three words
struct World final : exec::SimpleHost {
    World(const Word256& e, const Word256& b, const Word256& x) {
        calldata.resize(4 + 96);
        e.to_be(calldata.data() + 4);
        b.to_be(calldata.data() + 36);
        x.to_be(calldata.data() + 68);
    }
    Word256 initial(const Word256& slot) override { return Word256::of(slot.limb[0] * 77 + 5); }
};

Word256 word(const EvmInt& x) { return Word256::from_int(x); }

// the traces do the same for every exponent from 0 to 300 and a few large
// ones (cd 4), the bases given (cd 36)
bool same(Value t, Value u, const std::vector<EvmInt>& bases = {EvmInt(10)}) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    std::vector<EvmInt> es;
    for (i64 e = 0; e <= 300; ++e) es.push_back(EvmInt(e));
    es.push_back(EvmInt::pow2(64) + EvmInt(3));
    es.push_back(EvmInt::pow2(255) + EvmInt(77));
    es.push_back(EvmInt::pow2(256) - EvmInt(1));
    for (const EvmInt& b : bases)
        for (const EvmInt& e : es) {
            World w1{word(e), word(b), Word256::of(9)}, w2{word(e), word(b), Word256::of(9)};
            const exec::Outcome a = m.run(w1, fn, t), c = m.run(w2, fn, u);
            if (a.status == exec::Status::Bug || c.status == exec::Status::Bug || a.status != c.status ||
                a.data != c.data || w1.effects != w2.effects) {
                MESSAGE("e = " << dump(e.value()) << ", b = " << dump(b.value()) << ": " << exec::status_name(a.status)
                               << " / " << exec::status_name(c.status) << " " << a.note << c.note);
                return false;
            }
        }
    return true;
}

bool has_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is(op)) return true;
    for (Value a : v.children())
        if (has_op(a, op)) return true;
    return false;
}

const char* kPanic = "{(revert (data (sized 4 0x4e487b71) 17))}";
const std::string kMax = "0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";

// `b, a, n = B, A, E; while <cond>: (if <check>: panic); a' = a b where n is odd;
// b = b b; a = a'; n = n / 2` then `after`, the solc shape (the merge in a variable)
std::string loop(const std::string& B, const std::string& A, const std::string& E, const std::string& cond = "(gt loop3 1)",
                 const std::string& check = "(gt loop1 (div MAX loop1))", const std::string& gathered = "(mul loop1 loop2)") {
    std::string s = "(while " + cond + " {";
    if (!check.empty()) s += "(if " + check + " " + kPanic + " {})";
    s += "(if (iszero (mask_shl 1 0 0 loop3)) {(setvar tmp29 loop2)} {(setvar tmp29 " + gathered + ")})"
         "(continue loopid1 {(setvar loop1 (mul loop1 loop1)) (setvar loop2 tmp29) (setvar loop3 (mask_shl 255 1 -1 "
         "loop3))})} loopid1 {(setvar loop1 " + B + ") (setvar loop2 " + A + ") (setvar loop3 " + E + ")})";
    for (usize i; (i = s.find("MAX")) != std::string::npos;) s.replace(i, 3, kMax);
    return s;
}
std::string checked(const std::string& check = "(gt loop2 (div MAX loop1))") {
    std::string s = "(if " + check + " " + kPanic + " {(setvar tmp30 (mul loop1 loop2))})";
    for (usize i; (i = s.find("MAX")) != std::string::npos;) s.replace(i, 3, kMax);
    return s;
}
const std::string kReturn = "(return (data (sized 32 tmp30)))";

Value closed(const std::string& text, bool to, const std::vector<EvmInt>& bases = {EvmInt(10)}) {
    const Value t = V(text.c_str());
    const Value u = loops::powers(t);
    INFO(text << "\n->\n" << dump_trace(u));
    CHECK(has_op(u, Op::WHILE) == !to);
    if (!to) CHECK(u == t);
    CHECK(same(t, u, bases));
    return u;
}

}  // namespace

TEST_CASE("r12 powers: 10 ** e checked at each square is `e >= 78`, then the power") {
    Fixture f;
    // (E = 0 left out by the path, as every such code does: 10 ** 0 is 1, the loop's 10 * 1)
    const Value u = closed("{(if (calldataload 4) {" + loop("10", "1", "(calldataload 4)") + checked() + kReturn + "} {(stop)})}", true);
    CHECK(has_op(u, Op::EXP));
    // one bound: the test after the loop is the loop's too
    const std::string s = dump_trace(u);
    CHECK(s.find("(ge loop3 78)") != std::string::npos);
    CHECK(s.find("128") == std::string::npos);
    // where the path knows e >= 78: it only fails
    const Value v = closed("{(if (and (ge (calldataload 4) 78) (ge (calldataload 4) 32)) {" + loop("10", "1", "(calldataload 4)") +
                               checked() + kReturn + "} {(return (data (sized 32 (exp 10 (calldataload 4)))))})}",
                           true);
    CHECK(v[0][1] == V(kPanic));
    CHECK(!has_op(v[0][1], Op::EXP));
}

TEST_CASE("r12 powers: whatever the base, what it starts to gather, the bound and the loop's test") {
    Fixture f;
    auto at = [&](const std::string& l, const std::string& after, bool to = true) {
        return closed("{(if (calldataload 4) {" + l + after + kReturn + "} {(stop)})}", to);
    };
    at(loop("1000", "1", "(calldataload 4)"), checked());
    at(loop("2", "1", "(calldataload 4)"), checked());
    at(loop("256", "1", "(calldataload 4)"), checked());
    at(loop("1", "1", "(calldataload 4)"), "(setvar tmp30 (mul 3 loop1 loop2))");
    at(loop("0", "1", "(calldataload 4)", "(gt loop3 1)", ""), "(setvar tmp30 (mul loop1 loop2))");
    // what it gathers starts at 3; at more than the base
    at(loop("10", "3", "(calldataload 4)"), checked());
    at(loop("10", "1000000007", "(calldataload 4)"), checked());
    // a type narrower than a word: its largest number for the bound
    const std::string m128 = "0xffffffffffffffffffffffffffffffff";
    at(loop("10", "1", "(calldataload 4)", "(gt loop3 1)", "(gt loop1 (div " + m128 + " loop1))"),
       checked("(gt loop2 (div " + m128 + " loop1))"));
    // other forms of the same checks, and of the loop's test
    at(loop("10", "1", "(calldataload 4)", "(ge loop3 2)", "(iszero (eq (div (mul loop1 loop1) loop1) loop1))"),
       checked("(iszero (eq (div (mul loop1 loop2) loop1) loop2))"));
    at(loop("10", "1", "(calldataload 4)", "(bool (mask_shl 255 1 -1 loop3))", "(gt loop1 " + m128 + ")"), checked("(lt (div MAX loop2) loop1)"));
    // no check: the power mod 2^256, times what is around it
    at(loop("7", "5", "(calldataload 4)", "(gt loop3 1)", ""), "(setvar tmp30 (add 1 (mul 3 loop1 loop2 (calldataload 36))))");
    // `while n`: what it gathers is the power (0's too: 1)
    closed("{" + loop("10", "1", "(calldataload 4)", "(gt loop3 0)") + "(return (data (sized 32 loop2)))}", true);
    closed("{" + loop("7", "1", "(calldataload 4)", "loop3", "") + "(return (data (sized 32 (add 2 loop2))))}", true);
    // ... of any base, where nothing is checked
    closed("{" + loop("(calldataload 36)", "1", "(calldataload 4)", "loop3", "") + "(return (data (sized 32 loop2)))}", true,
           {EvmInt(0), EvmInt(1), EvmInt(2), EvmInt(7), EvmInt::pow2(255) + EvmInt(3)});
}

TEST_CASE("r12 powers: a number's power of any base, checked, is a bound of the base") {
    Fixture f;
    std::vector<EvmInt> bases{EvmInt(1), EvmInt(2), EvmInt(3)};
    // (around the roots of 2^256: the 2nd, 3rd, 4th, 5th, 7th)
    for (u32 k : {2u, 3u, 4u, 5u, 7u}) {
        EvmInt lo(1), hi = EvmInt::pow2(129);
        while (hi - lo > EvmInt(1)) {
            const EvmInt mid = (lo + hi) >> 1;
            (mid.pow(k) < two_256() ? lo : hi) = mid;
        }
        for (i64 d = -2; d <= 2; ++d) bases.push_back(lo + EvmInt(d));
    }
    bases.push_back(EvmInt::pow2(128));
    bases.push_back(EvmInt::pow2(255));
    bases.push_back(EvmInt::pow2(256) - EvmInt(1));
    for (const char* e : {"1", "2", "3", "4", "5", "7"}) {
        const Value u = closed("{(if (calldataload 36) {" + loop("(calldataload 36)", "1", e) + checked() + kReturn + "} {(stop)})}", true, bases);
        INFO(dump_trace(u));
        CHECK((e[0] == '1' || has_op(u, Op::EXP)));
    }
    // the base may be 0: the loop as it is (it multiplies by M / 0 = 0's test)
    closed("{" + loop("(calldataload 36)", "1", "4") + checked() + kReturn + "}", false, {EvmInt(0), EvmInt(5)});
}

TEST_CASE("r12 powers: what is no power, or is read otherwise, stays a loop") {
    Fixture f;
    const std::string E = "(calldataload 4)";
    auto stays = [&](const std::string& body) { closed("{(if (calldataload 4) {" + body + "} {(stop)})}", false); };
    // the exponent may be 0: a b is then A B, not A
    closed("{" + loop("10", "1", E) + checked() + kReturn + "}", false);
    // the base read alone after the loop; what it gathers; a test that is no bound
    stays(loop("10", "1", E) + "(return (data (sized 32 loop1)))");
    stays(loop("10", "1", E) + "(return (data (sized 32 (add loop2 (mul loop1 loop2)))))");
    stays(loop("10", "1", E) + "(if (eq loop2 1000) {(stop)} {})" + checked() + kReturn);
    // the last value of the body's own variable
    stays("(setvar tmp29 5) " + loop("10", "1", E) + "(return (data (sized 32 tmp29)))");
    // another product: a b + 1, a fixed point's (a rounding at each step)
    stays(loop("10", "1", E, "(gt loop3 1)", "(gt loop1 (div MAX loop1))", "(add 1 (mul loop1 loop2))") + checked() + kReturn);
    stays(loop("10", "1", E, "(gt loop3 1)", "(gt loop1 (div MAX loop1))", "(div (mul loop1 loop2) 3)") + checked() + kReturn);
    // a check that reads what it gathers, one whose failure reads the loop's variables
    stays(loop("10", "1", E, "(gt loop3 1)", "(gt loop2 1000)") + checked() + kReturn);
    {
        std::string s = loop("10", "1", E);
        s.replace(s.find("71) 17"), 6, "71) loop1");
        stays(s + checked() + kReturn);
    }
    // a base and an exponent not known, checked
    closed("{(if (calldataload 4) {(if (calldataload 36) {" + loop("(calldataload 36)", "1", E) + checked() + kReturn +
               "} {})} {(stop)})}",
           false, {EvmInt(1), EvmInt(2), EvmInt(10), EvmInt::pow2(128)});
    // the loop's test at 2 (n = 2 leaves b b to gather)
    stays(loop("10", "1", E, "(gt loop3 2)") + checked() + kReturn);
    // within a loop whose next iteration reads what this one left
    closed("{(setvar loop2 4) (while (lt loop9 3) {(setvar tmp31 (add tmp31 loop2)) " + loop("10", "1", "(add 1 loop9)") + checked() +
               "(continue loopid2 {(setvar loop9 (add 1 loop9))})} loopid2 {(setvar loop9 0) (setvar tmp31 0)}) (return "
               "(data (sized 32 tmp31)))}",
           false);
}

TEST_CASE("r12 powers: the exponent read where the loop starts, whatever the lines after it write") {
    Fixture f;
    // (the slot of the exponent set before the product is read)
    closed("{(store 256 0 3 (calldataload 4)) (if (storage 256 0 3) {" + loop("10", "1", "(storage 256 0 3)") +
               "(store 256 0 3 7) " + checked() + kReturn + "} {(stop)})}",
           true);
    // two of them, the second in the first's arm
    const std::string two = loop("10", "1", "(calldataload 4)") + "(if (gt loop2 (div " + kMax + " loop1)) " + kPanic +
                            " {(setvar tmp31 (mul loop1 loop2)) " +
                            "(while (gt loop13 1) {(if (iszero (mask_shl 1 0 0 loop13)) {(continue loopid3 {(setvar loop11 "
                            "(mul loop11 loop11)) (setvar loop13 (mask_shl 255 1 -1 loop13))})} {(continue loopid3 {(setvar "
                            "loop11 (mul loop11 loop11)) (setvar loop12 (mul loop11 loop12)) (setvar loop13 (mask_shl 255 1 -1 "
                            "loop13))})})} loopid3 {(setvar loop11 3) (setvar loop12 1) (setvar loop13 (calldataload 4))}) "
                            "(return (data (sized 32 tmp31) (sized 32 (mul loop11 loop12))))})";
    closed("{(if (calldataload 4) {" + two + "} {(stop)})}", true);
}

TEST_CASE("r12 arms: a value computed apart where the general form gives it is the general form") {
    Fixture f;
    auto both = [&](const char* cond, const char* t, const char* e) {
        const Value T = V(t), E = V(e), C = V(cond);
        const Value r = simplify::agreeing_arms(C, T, E);
        if (!r.nil()) {
            // (the if and the arm, run alike)
            const Value ret = V("(return (data (sized 32 tmp1)))");
            SmallVec<Value, 8> a{mk(Op::IF, C, T, E), ret}, b(r.args());
            b.push_back(ret);
            CHECK(same(mk_trace(a.span()), mk_trace(b.span()), {EvmInt(0), EvmInt(1), EvmInt(5), EvmInt(306), EvmInt(307), EvmInt::pow2(128)}));
        }
        return r;
    };
    // 10 ** 0 is 1, its check of the bound false
    const char* power = "{(if (ge (calldataload 4) 78) {(revert None)} {(setvar tmp1 (exp 10 (calldataload 4)))})}";
    CHECK(both("(calldataload 4)", power, "{(setvar tmp1 1)}") == V(power));
    CHECK(both("(iszero (calldataload 4))", "{(setvar tmp1 1)}", power) == V(power));
    CHECK(both("(calldataload 4)", power, "{(setvar tmp1 2)}").nil());
    // a number of the word, and a bound of it
    const char* square = "{(if (gt (calldataload 36) 0xffffffffffffffffffffffffffffffff) {(revert None)} {}) (setvar tmp1 (exp (calldataload 36) 2))}";
    CHECK(both("(eq (calldataload 36) 5)", "{(setvar tmp1 25)}", square) == V(square));
    CHECK(both("(eq (calldataload 36) 5)", "{(setvar tmp1 26)}", square).nil());
    CHECK(both("(lt (calldataload 36) 307)", "{(setvar tmp1 (exp (calldataload 36) 2))}", square) == V(square));
    // (the arm with the check where it can't fail: the one without)
    CHECK(both("(gt (calldataload 36) 306)", "{(setvar tmp1 (exp (calldataload 36) 2))}", square) == V("{(setvar tmp1 (exp (calldataload 36) 2))}"));
    // (a bound that lets the check fail)
    CHECK(both("(lt (calldataload 36) 0x200000000000000000000000000000000)", "{(setvar tmp1 (exp (calldataload 36) 2))}", square).nil());
    // the test of a divisor stays: `y / 0` is 0 for the EVM alone
    CHECK(both("(iszero (calldataload 4))", "{(setvar tmp1 0)}", "{(setvar tmp1 (div 7 (calldataload 4)))}").nil());
    // the low byte of a word of the call's data, read alone in the test
    CHECK(both("(calldata_bytes 35 1)", "{(setvar tmp1 (exp 10 (mask_shl 8 0 0 (calldataload 4))))}", "{(setvar tmp1 1)}") ==
          V("{(setvar tmp1 (exp 10 (mask_shl 8 0 0 (calldataload 4))))}"));
    // arms that write memory: the code's own two ways
    CHECK(both("(calldataload 4)", "{(setmem (range 0 32) (calldataload 4)) (setvar tmp1 (calldataload 4))}", "{(setmem (range 0 32) 0) (setvar tmp1 0)}").nil());
    // not where an arm's line changes what the condition reads
    CHECK(both("(storage 256 0 3)", "{(store 256 0 3 0) (setvar tmp1 (storage 256 0 3))}", "{(setvar tmp1 0)}").nil());
}

TEST_CASE("r12 arms: of two bounds of one word, the one that says both") {
    Fixture f;
    auto s = [](const char* e) { return simplify::simplify_exp(V(e)); };
    CHECK(s("(and (ge (calldataload 4) 78) (ge (calldataload 4) 32))") == V("(ge (calldataload 4) 78)"));
    CHECK(s("(or (lt (calldataload 4) 78) (lt (calldataload 4) 32))") == V("(lt (calldataload 4) 78)"));
    CHECK(s("(or (lt (calldataload 4) 11) (lt (calldataload 4) 307))") == V("(lt (calldataload 4) 307)"));
    CHECK(s("(and (gt (calldataload 4) 78) (ge (calldataload 4) 79))") == V("(gt (calldataload 4) 78)"));
    // both sides of a word, two words, a signed and an unsigned bound: both
    for (const char* e : {"(and (ge (calldataload 4) 78) (lt (calldataload 4) 132))", "(and (ge (calldataload 4) 78) (ge (calldataload 36) 32))",
                          "(and (sge (calldataload 4) 78) (ge (calldataload 4) 32))"})
        CHECK(s(e).is(Op::AND));
}
