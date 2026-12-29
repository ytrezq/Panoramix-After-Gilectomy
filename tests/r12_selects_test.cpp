// Round 12, package 9 (T25): a sum steered by a flag, a comparison or a
// variable only set to truth values, is the choice it is (output/selects.cpp)
// - each shape evaluated on edge values and run by the trace machine, and
// the shapes that stay arithmetic.
#include "r8_support.hpp"

#include <string>

#include "algebra/eval.hpp"
#include "analysis/safemath.hpp"
#include "output/output.hpp"
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"
#include "validate/world.hpp"

#include "validate_test_util.hpp"

using namespace pan;
using namespace r8;

namespace {

// a world of small and edge words: a and b meet, cross, wrap
struct Edges final : exec::SimpleHost {
    explicit Edges(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize k = 0; k < 6; ++k) {
            const u64 r = mix(seed * 97 + k) % 8;
            u8* w = calldata.data() + 4 + 32 * k;
            for (usize i = 0; i < 32; ++i) w[i] = r < 2 ? 0xff : r == 2 ? u8(mix(seed + i + k)) : 0;
            if (r == 1) w[31] = 0xfe;
            if (r == 3) w[31] = 1;
            if (r == 4) w[0] = 0x80;
            if (r > 5) w[31] = u8(mix(seed + 7 * k) % 5);
        }
    }
};
bool same_edges(Value t, Value u) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (u64 s = 0; s < 400; ++s) {
        Edges w1{s}, w2{s};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug || a.status != b.status || a.data != b.data ||
            w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}
Value selects(Value t) {
    const Value u = output::read_selects(t, output::TraceContext{});
    CHECK_MESSAGE(same_edges(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
Value selects(const std::string& text) { return selects(V(text)); }
// what `store 0 e` prints for e, as it is and in the algebra's normal form
std::string shown(const std::string& e) {
    const auto of = [](Value v) {
        const Value u = selects(mk_trace({mk(Op::STORE, Value::small(256), Value::small(0), Value::small(0), v), V("(stop)")}));
        return output::print_exp(u[0][3], output::TraceContext{});
    };
    const std::string s = of(V(e));
    CHECK(of(alg::normalize(V(e))) == s);
    return s;
}

// the text of t, parsed and run on edge words, ends as t does
bool text_runs(Value t) {
    const auto program = validate::text::parse("def f(uint256 a, uint256 b, uint256 c, uint256 d, uint256 e, uint256 g): # not payable\n" + output::print_trace(t));
    for (const auto& e : program.errors) MESSAGE(e);
    if (!program.errors.empty()) return false;
    validate::SeededWorld world{validate::WorldConfig{.random = false}};
    validate::text::Interpreter interp(program);
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    const auto sel = validate::text::selector_of("f(uint256,uint256,uint256,uint256,uint256,uint256)");
    for (u64 s = 0; s < 400; ++s) {
        Edges w{s};
        validate::State state{world, world.contract_address(), validate::Bytes{0x00}};
        validate::CallContext c;
        c.caller = world.actors().front();
        c.origin = c.caller;
        for (int i = 3; i >= 0; --i) c.calldata.push_back(std::uint8_t(sel >> (8 * i)));
        c.calldata.insert(c.calldata.end(), w.calldata.begin() + 4, w.calldata.end());
        const validate::Effects e = interp.run(state, c);
        const exec::Outcome o = m.run(w, fn, t);
        const std::vector<u8> got(e.end.data.begin(), e.end.data.end());
        if (e.end.inconclusive() || !e.end.success() || got != o.data) {
            MESSAGE("world " << s << ": " << show(o));
            return false;
        }
    }
    return true;
}

const std::string kA = "(calldataload 4)", kB = "(calldataload 36)", kC = "(calldataload 68)", kD = "(calldataload 100)";

}  // namespace

TEST_CASE("r12 selects: a sum a flag steers is a choice, a minimum, a maximum") {
    Fixture fx;
    // b + (a < b) * (a - b); a * (1 - (a < b)) + b * (a < b), spread
    CHECK(shown("(add " + kB + " (mul (lt " + kA + " " + kB + ") (add " + kA + " (mul -1 " + kB + "))))") == "min(cd[4], cd[36])");
    CHECK(shown("(add " + kA + " (mul -1 " + kA + " (lt " + kA + " " + kB + ")) (mul " + kB + " (lt " + kA + " " + kB + ")))") == "max(cd[36], cd[4])");
    // two values and a test of another: a if c else b
    CHECK(shown("(add (mul " + kA + " (gt " + kC + " " + kD + ")) (mul " + kB + " (add 1 (mul -1 (gt " + kC + " " + kD + ")))))") ==
          "cd[4] if cd[68] > cd[100] else cd[36]");
    // (1 - c) * (a - b), spread: 0 if c else a - b
    CHECK(shown("(add " + kA + " (mul -1 " + kB + ") (mul -1 " + kA + " (gt " + kB + " " + kA + ")) (mul " + kB + " (gt " + kB + " " + kA + ")))") ==
          "0 if cd[36] > cd[4] else cd[4] - cd[36]");
    // the maximum moved left, the shift spread over its terms (c00027's packed slot)
    CHECK(shown("(mul 18446744073709551616 (add " + kA + " (mul -1 " + kA + " (lt " + kA + " " + kB + ")) (mul " + kB + " (lt " + kA + " " + kB + "))))") ==
          "max(cd[36], cd[4]) << 64");
}

TEST_CASE("r12 selects: a variable is a flag where every line sets it to a truth value") {
    Fixture fx;
    const std::string sum = "(add (calldataload 4) (mul -1 (calldataload 4) tmp1) (mul (calldataload 36) tmp1))";
    {
        const Value u = selects("{(setvar tmp1 (gt (calldataload 68) (calldataload 100))) (store 256 0 0 " + sum + ") (stop)}");
        CHECK(output::print_exp(u[1][3], output::TraceContext{}) == "cd[36] if _1 else cd[4]");
    }
    {
        // (set to a word on one path: the sum it is)
        const Value t = V("{(if (calldataload 132) {(setvar tmp1 (gt (calldataload 68) (calldataload 100)))} {(setvar tmp1 (calldataload 68))}) "
                          "(store 256 0 0 " + sum + ") (stop)}");
        CHECK(output::read_selects(t, output::TraceContext{}) == t);
    }
}

TEST_CASE("r12 selects: a choice made in two lines") {
    Fixture fx;
    // (c00527's max(saturatingSub(a, b), limit): `_2 = 0 if c else x`, `_3 = _2 + c * y`)
    const std::string c = "(gt " + kB + " " + kA + ")";
    const std::string rest = "(setvar tmp2 (add " + kA + " (mul -1 " + kA + " " + c + "))) (setvar tmp3 (add tmp2 (mul " + kB + " " + c + ")))";
    {
        const Value u = selects("{" + rest + " (store 256 0 0 tmp3) (stop)}");
        REQUIRE(u.size() == 3);
        REQUIRE(u[0].is(Op::SETVAR, 2));
        CHECK(u[0][0] == V("tmp3"));
        const std::string s = output::print_exp(u[0][1], output::TraceContext{});
        CHECK((s == "max(cd[4], cd[36])" || s == "max(cd[36], cd[4])"));
    }
    {
        // (the first read elsewhere too: a line of its own)
        const Value u = selects("{" + rest + " (store 256 0 0 tmp3) (store 256 0 1 tmp2) (stop)}");
        CHECK(u.size() == 5);
    }
    {
        // (a line between that isn't one of the two)
        const Value u = selects("{(setvar tmp2 (add " + kA + " (mul -1 " + kA + " " + c + "))) (store 256 0 1 7) (setvar tmp3 (add tmp2 (mul " + kB + " " + c +
                                "))) (store 256 0 0 tmp3) (stop)}");
        CHECK(u.size() == 5);
    }
}

TEST_CASE("r12 selects: a choice whose product a variable holds") {
    Fixture fx;
    // (c00536's `_544 = (x > _127) * (x ^ _127)`, read as `_544 ^ _127`)
    const std::string set = "(setvar tmp2 " + kB + ") (setvar tmp1 (mul (gt " + kA + " tmp2) (xor " + kA + " tmp2))) ";
    const std::string one = "(store 256 0 0 (mul " + kC + " (xor tmp1 tmp2))) ", two = "(store 256 0 1 (add 7 (xor tmp2 tmp1))) ";
    const auto text = [](Value v) { return output::print_trace(v); };
    {
        const Value u = selects("{" + set + one + "(if " + kD + " {" + two + "} {}) (stop)}");
        const std::string s = text(u);
        CHECK_MESSAGE(s.find("_1 = max(cd[4], _2)\n") != std::string::npos, s);
        CHECK_MESSAGE(s.find("= cd[68] * _1\n") != std::string::npos, s);
        CHECK_MESSAGE(s.find("= _1 + 7\n") != std::string::npos, s);
    }
    {
        // (its other side read: the other choice)
        const Value u = selects("{(setvar tmp2 " + kB + ") (setvar tmp3 " + kA + ") (setvar tmp1 (mul (gt tmp3 tmp2) (xor tmp3 tmp2))) (store 256 0 0 (xor tmp1 tmp3)) (stop)}");
        CHECK_MESSAGE(text(u).find("_1 = min(") != std::string::npos, text(u));
    }
    const auto same = [](const std::string& t) { return output::read_selects(V(t), output::TraceContext{}) == V(t); };
    // read by itself too; its side another word by then; two lines that set it
    CHECK(same("{" + set + one + two + "(store 256 0 2 tmp1) (stop)}"));
    CHECK(same("{" + set + one + "(setvar tmp2 " + kC + ") " + two + "(stop)}"));
    CHECK(same("{" + set + one + "(if " + kD + " {(setvar tmp1 5)} {}) " + two + "(stop)}"));
    CHECK(same("{(if " + kD + " {" + set + one + "} {(setvar tmp2 7)}) " + two + "(stop)}"));
    // (a loop's: read by a round before the next sets it, or after alone)
    const auto loop = [](const std::string& lines) { return "{(setvar tmp1 0) (while (lt loop1 3) {" + lines + " (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)}) (stop)}"; };
    const std::string product = "(setvar tmp2 (calldataload (add 4 (mul 32 loop1)))) (setvar tmp4 (mul (gt " + kA + " tmp2) (xor " + kA + " tmp2))) ", round = "(store 256 0 loop1 (xor tmp4 tmp2)) ";
    CHECK(same(loop(round + product)));
    CHECK(!same(loop(product + round)));
    selects(loop(product + round));
    // (a word of memory for a side, written between or not)
    const std::string word = "(mem (range 64 32))", held = "(setvar tmp1 (mul (gt " + kA + " " + word + ") (xor " + kA + " " + word + "))) ", read = "(store 256 0 0 (xor tmp1 " + word + ")) ";
    CHECK(same("{(setmem (range 64 32) " + kB + ") " + held + "(setmem (range 64 32) " + kC + ") " + read + "(stop)}"));
    CHECK(!same("{(setmem (range 64 32) " + kB + ") " + held + "(setmem (range 96 32) " + kC + ") " + read + "(stop)}"));
    // (what is multiplied no truth value)
    CHECK(same("{(setvar tmp2 " + kB + ") (setvar tmp1 (mul " + kC + " (xor " + kA + " tmp2))) " + one + two + "(stop)}"));
}

TEST_CASE("r12 selects: a select's zero test, written as a difference or an equality") {
    Fixture fx;
    // (c00843's `if min(_4, cap):`: `(_4 < cap) * (_4 ^ cap) - cap`)
    const std::string m = "(mul (lt " + kA + " " + kB + ") (xor " + kA + " " + kB + "))";
    const auto cond = [](const std::string& c) {
        const Value u = selects("{(if " + c + " {(store 256 0 0 1)} {}) (stop)}");
        return output::print_exp(u[0][0], output::TraceContext{});
    };
    CHECK(cond("(add " + m + " (mul -1 " + kB + "))") == "min(cd[4], cd[36])");
    CHECK(cond("(add " + kB + " (mul -1 (lt " + kA + " " + kB + ") (xor " + kA + " " + kB + ")))") == "min(cd[4], cd[36])");
    CHECK(cond("(iszero (add " + m + " (mul -1 " + kB + ")))") == "min(cd[4], cd[36]) == 0");
    CHECK(cond("(eq " + kB + " " + m + ")") == "min(cd[4], cd[36]) == 0");
    // (c00027's complement tested: `(1000 - a) * (a < 1000)`, spread or not, is
    // 0 where a >= 1000 alone)
    const std::string less = "(lt " + kA + " 1000)", spread = "(add (mul 1000 " + less + ") (mul -1 " + kA + " " + less + "))";
    CHECK(cond("(iszero " + spread + ")") == "cd[4] >= 1000");
    CHECK(cond(spread) == "cd[4] < 1000");
    CHECK(cond("(iszero (mul (add 1000 (mul -1 " + kA + ")) " + less + "))") == "cd[4] >= 1000");
    CHECK(cond("(iszero (mul (add 1001 (mul -1 " + kA + ")) " + less + "))").find("1001") != std::string::npos);
    // a difference that isn't: `(a < b) * (a ^ c) - b`
    CHECK(cond("(add (mul (lt " + kA + " " + kB + ") (xor " + kA + " " + kC + ")) (mul -1 " + kB + "))").find("min") == std::string::npos);
    // x by its own test: x
    CHECK(shown("(mul " + kA + " (gt " + kA + " 0))") == "cd[4]");
    CHECK(shown("(mul (bool " + kA + ") " + kA + " " + kB + ")") == "cd[4] * cd[36]");
}

TEST_CASE("r12 selects: a word that is a flag, or the test holds without it") {
    Fixture fx;
    // (c00803's `(_5 ^ (_param2 ^ _param3 * (1 ^ _param2))) << 96 or (not _6) != _param3 or not _param2`)
    const std::string one = "(xor " + kB + " (mul " + kC + " (xor 1 " + kB + ")))", x = "(mask_shl 160 0 96 (xor " + kA + " " + one + "))";
    const std::string is = "(iszero (eq (iszero " + kD + ") " + kC + "))", none = "(iszero " + kB + ")";
    const auto cond = [](const std::string& c) {
        const Value u = selects("{(if " + c + " {(store 256 0 0 1)} {}) (stop)}");
        return output::print_exp(u[0][0], output::TraceContext{});
    };
    const std::string choice = "1 if cd[68] else cd[36]";
    for (const std::string& c : {"(or " + x + " " + is + ")", "(or " + is + " (or " + none + " " + x + "))", "(lor (lor " + x + " " + is + ") " + none + ")", "(or " + x + " (xor (iszero " + kD + ") " + kC + "))"})
        CHECK_MESSAGE(cond(c).find(choice) != std::string::npos, cond(c));
    // (another word's, both of them, a value: as they were)
    for (const std::string& c : {"(or " + x + " (iszero (eq (iszero " + kD + ") " + kA + ")))", "(or " + x + " (iszero (eq " + kD + " " + kC + ")))", "(and " + x + " " + is + ")", x})
        CHECK_MESSAGE(cond(c).find(" if ") == std::string::npos, cond(c));
}

TEST_CASE("r12 selects: a word or 0 by the word's own test is it, or 0") {
    Fixture fx;
    // (c00762's slice from 0: start = min(0, end) is `0 if end > 0 else end`, and the bytes `end - start`)
    const std::string end = "(xor " + kB + " (mul (lt " + kA + " " + kB + ") (xor " + kA + " " + kB + ")))";
    const std::string eq = "(eq " + kB + " (mul (lt " + kA + " " + kB + ") (xor " + kA + " " + kB + ")))";
    for (const std::string& x : {kA, end})
        for (const std::string& test : {"(bool " + x + ")", "(gt " + x + " 0)", "(iszero (iszero " + x + "))"}) {
            CHECK(shown("(xor " + x + " (mul " + test + " " + x + "))") == "0");
            CHECK(shown("(add 31 " + kC + " (mul -1 (xor " + x + " (mul " + test + " " + x + "))))") == "cd[68] + 31");
        }
    // (its test as the algebra has it: the select's two sides differ)
    CHECK(shown("(xor " + end + " (mul (iszero " + eq + ") " + end + "))") == "0");
    CHECK(shown("(add " + end + " (mul -1 (xor " + end + " (mul (iszero " + eq + ") " + end + "))))") == "min(cd[4], cd[36])");
    // (one that may fail is still evaluated)
    const std::string call = "(safemath 0 " + kA + " " + kB + ")";
    for (const std::string& e : {"(xor " + call + " (mul (bool " + call + ") " + call + "))", "(mul " + call + " (xor " + kC + " (mul (bool " + kC + ") " + kC + ")))"}) {
        const Value u = output::read_selects(V("{(store 256 0 0 " + e + ") (stop)}"), output::TraceContext{});
        CHECK_MESSAGE(dump_trace(u).find("safemath") != std::string::npos, dump_trace(u));
    }
    // (another word's test: a choice)
    CHECK(shown("(xor " + kA + " (mul (bool " + kB + ") " + kA + "))") == "0 if cd[36] else cd[4]");
}

TEST_CASE("r12 selects: two products by one flag compared") {
    Fixture fx;
    // (c00041's shares rounded up, `((a - 1) / s + 1) * bool(a)`, tested: `-((a - 1) / s) * bool(a) == bool(a)`)
    const auto cond = [](const std::string& c) {
        const Value t = V("{(if " + c + " {(return (sized 32 1))} {(return (sized 32 2))})}"), u = selects(t);
        CHECK_MESSAGE(text_runs(u), output::print_trace(u));
        const std::string text = output::print_trace(u);
        return text.substr(5, text.find(":\n") - 5);
    };
    const std::string up = "(div (add -1 " + kA + ") " + kB + ")", test = "(bool " + kA + ")";
    CHECK(cond("(eq " + test + " (mul -1 " + up + " " + test + "))") == "not (cd[4] - 1) / cd[36] + 1 or not cd[4]");
    CHECK(cond("(eq (mul -1 " + up + " " + test + ") " + test + ")") == "not (cd[4] - 1) / cd[36] + 1 or not cd[4]");
    CHECK(cond("(iszero (eq (mul -1 " + up + " " + test + ") " + test + "))") == "(cd[4] - 1) / cd[36] + 1 and cd[4]");
    CHECK(cond("(eq (mul " + kB + " " + test + ") (mul " + kC + " " + test + "))").find("cd[4]") != std::string::npos);
    // (no flag of both: `amount == bool(amount)`, a parameter's check)
    const Value same = V("{(if (eq " + kA + " " + test + ") {(stop)} {(revert None)})}");
    CHECK(output::read_selects(same, output::TraceContext{}) == same);
}

TEST_CASE("r12 selects: what stays arithmetic") {
    Fixture fx;
    const auto same = [](const std::string& e) {
        const Value t = V("{(store 256 0 0 " + e + ") (stop)}");
        return output::read_selects(t, output::TraceContext{}) == t;
    };
    // a carry; a product by a flag; a factor that isn't 0 or 1
    CHECK(same("(add " + kA + " (lt " + kA + " " + kB + "))"));
    CHECK(same("(add " + kC + " (mul " + kA + " (lt " + kC + " " + kB + ")))"));
    CHECK(same("(add " + kA + " (mul -1 " + kA + " " + kC + ") (mul " + kB + " " + kC + "))"));
    // an arm that may fail: a checked sum the bytecode makes in both cases
    CHECK(same("(add " + kA + " (mul -1 " + kA + " (gt " + kC + " " + kD + ")) (mul (safemath 0 " + kA + " " + kB + ") (gt " + kC + " " + kD + ")))"));
}

TEST_CASE("r12 selects: a value by a test is the value or 0") {
    Fixture fx;
    const auto text = [](const std::string& e) { return output::print_exp(V(e), output::TraceContext{}); };
    // (c00024's a * b / c rounded up: ((p - 1) / c + 1) * bool(p))
    CHECK(text("(mul (add 1 (div (add -1 " + kA + ") " + kB + ")) (bool " + kA + "))") == "(cd[4] - 1) / cd[36] + 1 if cd[4] else 0");
    CHECK(text("(mul " + kA + " (lt " + kC + " " + kD + "))") == "cd[4] if cd[68] < cd[100] else 0");
    // (c00027's complement, spread over the difference: as a value, a divisor)
    const std::string less = "(add (mul 1000 (lt " + kA + " 1000)) (mul -1 " + kA + " (lt " + kA + " 1000)))";
    CHECK(text(less) == "1000 - cd[4] if cd[4] < 1000 else 0");
    CHECK(text("(div " + kB + " " + less + ")") == "cd[36] / (1000 - cd[4] if cd[4] < 1000 else 0)");
    CHECK(text("(div " + kB + " (mul " + kA + " (lt " + kC + " " + kD + ")))") == "cd[36] / (cd[4] if cd[68] < cd[100] else 0)");
    // (more words than one, a number among them: c00051's `-1 * _438 * (_438 >′ 0)`)
    CHECK(text("(mul -1 " + kA + " (sgt " + kA + " 0))") == "-cd[4] if cd[4] >\u2032 0 else 0");
    CHECK(text("(mul 7 " + kA + " " + kB + " (lt " + kC + " " + kD + "))") == "7 * cd[4] * cd[36] if cd[68] < cd[100] else 0");
    CHECK(text("(div " + kB + " (mul " + kA + " " + kD + " (lt " + kC + " 9)))") == "cd[36] / (cd[4] * cd[100] if cd[68] < 9 else 0)");
    const std::string fee = "(add (mul 7000 (lt " + kA + " 1000)) (mul -7 " + kA + " (lt " + kA + " 1000)))";
    CHECK(text("(div " + kB + " " + fee + ")") == "cd[36] / (7000 - 7 * cd[4] if cd[4] < 1000 else 0)");
    for (const std::string& e : {fee, "(div " + kB + " " + fee + ")", "(mul 7 " + kA + " " + kB + " (lt " + kC + " " + kD + "))", "(div " + kB + " (mul -3 " + kA + " (slt " + kC + " " + kD + ")))"})
        CHECK(text_runs(V("{(return (sized 32 " + e + "))}")));
    CHECK(text("(mul 3 (safemath 0 " + kA + " " + kB + ") (bool " + kA + "))").find(" else ") == std::string::npos);
    CHECK(text("(mul 3 " + kA + " (lt " + kC + " 5) (gt " + kD + " 6))").find(" else ") == std::string::npos);
    // a size, a product within a sum, a value that may fail: as they were
    CHECK(text("(mul 32 (bool " + kA + "))") == "32 * bool(cd[4])");
    CHECK(text("(add " + kB + " (mul " + kA + " (bool " + kC + ")))") == "cd[36] + cd[4] * bool(cd[68])");
    CHECK(text("(mul (safemath 0 " + kA + " " + kB + ") (bool " + kA + "))").find(" else ") == std::string::npos);
    // two tests: both of them; where one is 0, the product is
    CHECK(text("(mul (lt " + kA + " " + kB + ") (gt " + kC + " 5))") == "cd[4] < cd[36] and cd[68] > 5");
    CHECK(text("(iszero (mul (lt " + kA + " " + kB + ") (gt " + kC + " 5)))") == "not (cd[4] < cd[36] and cd[68] > 5)");
}

TEST_CASE("r12 selects: a word where a condition holds is the word or 0") {
    Fixture fx;
    const auto shown = [](const std::string& set, const std::string& uses) {
        const Value u = selects("{" + set + " " + uses + " (stop)}");
        return output::print_exp(u[0][1], output::TraceContext{});
    };
    const std::string use = "(store 256 0 1 (add 7 tmp1))";
    // (c01075's `isSupported ? address(pool) : receiver`, `_93 = not _92 and receiver`)
    CHECK(shown("(setvar tmp1 (land (iszero " + kA + ") " + kB + "))", use) == "cd[36] if not cd[4] else 0");
    CHECK(shown("(setvar tmp1 (land (ge " + kA + " " + kB + ") (add " + kA + " (mul -1 " + kB + "))))", use) == "cd[4] - cd[36] if cd[4] >= cd[36] else 0");
    // (the condition a word itself, solidity's data of no length: `_109 = len and cd[p]`)
    CHECK(shown("(setvar tmp1 (land " + kA + " " + kB + "))", use) == "cd[36] if cd[4] else 0");
    CHECK(shown("(setvar tmp1 (land (land (gt " + kC + " 1) (lt " + kD + " 9)) " + kB + "))", use) == "cd[36] if cd[68] > 1 and cd[100] < 9 else 0");
    // only tested, a flag, a number, one that may fail: the conjunction it is
    CHECK(shown("(setvar tmp1 (land (iszero " + kA + ") " + kB + "))", "(if tmp1 {(store 256 0 1 5)} {})") == "not cd[4] and cd[36]");
    CHECK(shown("(setvar tmp1 (land (iszero " + kA + ") (gt " + kB + " 5)))", use) == "not cd[4] and cd[36] > 5");
    CHECK(output::print_exp(selects("{(setvar tmp2 (gt " + kB + " 5)) (setvar tmp1 (land (iszero " + kA + ") tmp2)) " + use + " (stop)}")[1][1], output::TraceContext{}).find(" else ") == std::string::npos);
    CHECK(shown("(setvar tmp1 (land (iszero " + kA + ") 5))", use).find(" else ") == std::string::npos);
    const Value fails = V("{(setvar tmp1 (land (iszero " + kA + ") (safemath 0 " + kA + " " + kB + "))) " + use + " (stop)}");
    CHECK(output::read_selects(fails, output::TraceContext{}) == fails);
}

TEST_CASE("r12 selects: an if that only chooses a word is a line") {
    Fixture fx;
    // (an old compiler's library: mul tests its operand first, its text's `a *
    // b / a != b and a`; div fails for a 0)
    SafeMathTable table;
    {
        const Value a = Value::name(NameKind::SAFEMATH_PARAM, 0), b = Value::name(NameKind::SAFEMATH_PARAM, 1);
        SafeMathTable::Fn mul, div;
        const Value back = alg::apply(Op::DIV, {alg::mul(a, b), a}), fail = mk(Op::REVERT, Value::none());
        mul.op = SafeMathTable::Arith::Mul;
        mul.result = alg::mul(a, b);
        mul.checks.push_back(SafeMathTable::Check{mk(Op::LAND, alg::iszero(alg::apply(Op::EQ, {b, back})), a), SafeMathTable::Fail::Revert, 0, fail, {}});
        div.op = SafeMathTable::Arith::Div;
        div.result = alg::apply(Op::DIV, {a, b});
        div.checks.push_back(SafeMathTable::Check{alg::iszero(b), SafeMathTable::Fail::Revert, 0, fail, {}});
        table.fns = {mul, div};
    }
    output::TraceContext ctx;
    ctx.safemath = &table;
    const auto lines = [&](const std::string& text) {
        const Value t = V(text), u = output::read_ifs(t, ctx);
        FunctionInfo fn;
        fn.kind = FunctionInfo::Kind::Selector;
        exec::Program p;
        p.safemath = &table;
        exec::Machine m(p);
        for (u64 s = 0; s < 300; ++s) {
            Edges w1{s}, w2{s};
            const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
            const bool same = a.status != exec::Status::Bug && a.status == b.status && a.data == b.data && w1.effects == w2.effects;
            REQUIRE_MESSAGE(same, "world " << s << ": " << show(a) << " / " << show(b) << " of " << output::print_trace(u, ctx));
        }
        return output::print_trace(u, ctx);
    };
    // the line the if is, or "if": it stays one
    const auto shown = [&](const std::string& c, const std::string& x, const std::string& y) -> std::string {
        const std::string t = lines("{(if " + c + " {(setvar tmp1 " + x + ")} {(setvar tmp1 " + y + ")}) (store 256 0 1 tmp1) (stop)}");
        const std::string first = t.substr(2, t.find('\n') - 2);
        return first.starts_with("if ") ? "if" : first;
    };
    CHECK(shown(kA, "28", "27") == "_1 = 28 if cd[4] else 27");
    CHECK(shown("(iszero (mask_shl 1 0 0 " + kA + "))", "27", "28") == "_1 = 28 if cd[4] % 2 else 27");
    CHECK(shown("(eq " + kA + " " + kB + ")", kC, kD) == "_1 = cd[68] if cd[4] == cd[36] else cd[100]");
    CHECK(shown("(land " + kA + " (gt " + kB + " 5))", kC, "(add 1 " + kD + ")") == "_1 = cd[68] if cd[4] and cd[36] > 5 else cd[100] + 1");
    CHECK(shown("(gt " + kA + " 5)", kB, "0") == "_1 = cd[36] if cd[4] > 5 else 0");
    CHECK(shown("(iszero " + kA + ")", kB, "0") == "_1 = cd[36] if not cd[4] else 0");
    // the greater, the less
    CHECK(shown("(lt " + kA + " " + kB + ")", kA, kB) == "_1 = min(cd[4], cd[36])");
    CHECK(shown("(gt " + kA + " " + kB + ")", kA, kB) == "_1 = max(cd[4], cd[36])");
    // a condition: the second operand run where the if ran it
    CHECK(shown("(gt " + kA + " " + kB + ")", "1", "(lt " + kB + " 7)") == "_1 = cd[4] > cd[36] or cd[36] < 7");
    CHECK(shown("(gt " + kA + " " + kB + ")", "0", "(lt " + kB + " 7)") == "_1 = cd[4] <= cd[36] and cd[36] < 7");
    CHECK(shown("(gt " + kA + " " + kB + ")", "(lt " + kB + " 7)", "0") == "_1 = cd[4] > cd[36] and cd[36] < 7");
    CHECK(shown("(gt " + kA + " " + kB + ")", "1", "(gt (safemath 1 " + kC + " " + kD + ") 5)") == "if");
    // the library's test of its operand
    CHECK(shown(kA, "(safemath 0 " + kA + " " + kB + ")", "0") == "_1 = SafeMath.mul(cd[4], cd[36])");
    CHECK(shown("(iszero " + kA + ")", "0", "(safemath 0 " + kA + " " + kB + ")") == "_1 = SafeMath.mul(cd[4], cd[36])");
    CHECK(shown("(gt " + kB + " 0)", "(div (safemath 0 " + kA + " " + kB + ") 1000)", "0") == "_1 = SafeMath.mul(cd[4], cd[36]) / 1000");
    CHECK(shown(kA, "(add " + kC + " (safemath 0 " + kA + " " + kB + "))", kC) != "if");
    // what stays an if: a call that fails for that 0, one of another word, a
    // division by it, two that may fail
    CHECK(shown(kA, "(safemath 1 " + kC + " " + kA + ")", "0") == "if");
    CHECK(shown(kC, "(safemath 0 " + kA + " " + kB + ")", "0") == "if");
    CHECK(shown(kA, "(div (safemath 0 " + kB + " " + kA + ") " + kA + ")", "0") == "if");
    CHECK(shown(kA, "(safemath 0 " + kA + " (safemath 1 " + kB + " " + kC + "))", "0") == "if");
    CHECK(shown(kA, "(safemath 1 " + kC + " " + kD + ")", kB) == "if");
    // a choice within a choice; two lines in an arm, two variables; a long line
    const std::string inner = "(if " + kB + " {(setvar tmp1 1000)} {(setvar tmp1 2000)})";
    const std::string nested = lines("{(if " + kA + " {" + inner + "} {(setvar tmp1 3000)}) (store 256 0 1 tmp1) (stop)}");
    CHECK_MESSAGE(nested == "  if cd[4]:\n      _1 = 1000 if cd[36] else 2000\n  else:\n      _1 = 3000\n  stor[1] = _1\n", nested);
    CHECK(lines("{(if " + kA + " {(setvar tmp1 5) (store 256 0 2 5)} {(setvar tmp1 6)}) (store 256 0 1 tmp1) (stop)}").starts_with("  if "));
    CHECK(lines("{(setvar tmp1 1) (setvar tmp2 2) (if " + kA + " {(setvar tmp1 5)} {(setvar tmp2 6)}) (store 256 0 1 (add tmp1 tmp2)) (stop)}").find("  if ") != std::string::npos);
    std::string deep = kA;
    for (int k = 0; k < 6; ++k) deep = "(add " + deep + " (mul " + std::to_string(1000007 + k) + " (calldataload " + std::to_string(36 + 32 * (k % 5)) + ")))";
    CHECK(shown(kA, deep, kB) == "if");
}

TEST_CASE("r12 selects: a difference only tested is its two sides compared") {
    Fixture fx;
    // the condition as it prints, its text run beside the trace
    const auto cond = [](const std::string& c) {
        const Value t = V("{(if " + c + " {(return (sized 32 1))} {(return (sized 32 2))})}");
        CHECK_MESSAGE(text_runs(t), output::print_trace(t));
        const std::string text = output::print_trace(t);
        return text.substr(5, text.find(":\n") - 5);
    };
    const std::string minus = "(mul -1 " + kA + ")", d = "(add 5 " + minus + ")", more = "(gt " + kB + " 1)";
    // (c01035's guard, `x <= max / (10**18 - f) or not -f + 10**18`)
    CHECK(cond("(lor " + more + " (iszero " + d + "))") == "cd[36] > 1 or cd[4] == 5");
    CHECK(cond("(land " + d + " " + more + ")") == "cd[4] != 5 and cd[36] > 1");
    // (c00516's `18 if not -_71 + s + 1 else 17`; a number taken away goes with the first)
    CHECK(cond("(lor " + more + " (iszero (add 1 " + minus + " " + kC + ")))") == "cd[36] > 1 or cd[4] == cd[68] + 1");
    CHECK(cond("(lor " + more + " (iszero (add -1 " + minus + " " + kC + ")))") == "cd[36] > 1 or cd[4] + 1 == cd[68]");
    CHECK(cond("(lor " + more + " (iszero (add " + minus + " (mul -3 " + kD + ") " + kC + ")))") == "cd[36] > 1 or cd[4] + 3 * cd[100] == cd[68]");
    // (c00030's: the least signed word is no number to take away)
    const std::string top = "0x8000000000000000000000000000000000000000000000000000000000000000";
    CHECK(cond("(iszero (add " + top + " " + minus + " " + kC + "))") == "cd[4] == cd[68] + " + top);
    const Value one_of = V("(xor 17 (mul 3 (iszero (add 1 " + minus + " " + kC + "))))");
    CHECK(output::print_exp(one_of, output::TraceContext{}) == "18 if cd[4] == cd[68] + 1 else 17");
    CHECK(text_runs(mk_trace({mk(Op::RETURN, mk(Op::SIZED, Value::small(32), one_of))})));
    // a statement's own test, one that starts with what is added: the side of
    // the sum's first term is the first
    CHECK(cond("(iszero (add " + minus + " " + kC + "))") == "cd[4] == cd[68]");
    CHECK(cond("(lor " + more + " (iszero (add " + kC + " " + minus + ")))") == "cd[36] > 1 or cd[68] == cd[4]");
    // as they were: a sum of nothing but such terms, a value
    CHECK(cond("(lor " + more + " (iszero (add " + minus + " (mul -1 " + kC + "))))") == "cd[36] > 1 or not -cd[4] - cd[68]");
    CHECK(output::print_exp(V("(add " + minus + " " + kC + ")"), output::TraceContext{}) == "cd[68] - cd[4]");
}
