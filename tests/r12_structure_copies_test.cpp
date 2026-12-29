// Round 12, package 7: one variable for the two a copy joins (src/output/
// one_name.cpp) - `x = a; if c: x = b` as the source has it, where the VM's
// merges made `if c: _12 = b`, `else: _12 = _3`. Each ast runs before and
// after in the trace machine; what is kept apart; random asts.
#include "r8_support.hpp"

#include "output/output.hpp"

#include <random>
#include <string>

using namespace pan;
using namespace r8;

namespace {

// the ast with its copies' variables joined, checked by execution
Value joined(const std::string& text) {
    const Value t = V(text.c_str());
    const Value u = output::one_name(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the lines `x = y` of an ast, both variables
u32 copies(Value v) {
    if (!(v.is_expr() || v.is_list())) return 0;
    u32 n = v.is(Op::SETVAR, 2) && v[1].is_name(NameKind::TMP) ? 1 : 0;
    for (Value a : v.args()) n += copies(a);
    return n;
}

}  // namespace

TEST_CASE("r12 copies: a value set again under a test") {
    Fixture fx;
    // _3 = cd[4]; if cd[36]: _12 = cd[68] else: _12 = _3; return _12
    const Value u = joined(
        "{(setvar tmp3 (calldataload 4)) (if (calldataload 36) {(setvar tmp12 (calldataload 68))} {(setvar tmp12 tmp3)}) "
        "(return tmp12)}");
    CHECK(copies(u) == 0);
    CHECK(count_op(u, Op::SETVAR) == 2);
    CHECK(output::print_trace(u) == "  _3 = cd[4]\n  if cd[36]:\n      _3 = cd[68]\n  return _3\n");
    // ... in the other arm: the test turned around, no arm without a line
    const Value w = joined(
        "{(setvar tmp3 (calldataload 4)) (if (calldataload 36) {(setvar tmp12 tmp3)} {(setvar tmp12 (calldataload 68))}) "
        "(return tmp12)}");
    CHECK(output::print_trace(w) == "  _3 = cd[4]\n  if not cd[36]:\n      _3 = cd[68]\n  return _3\n");
    // the copy the arm's only line in both: the if goes
    const Value b = joined(
        "{(setvar tmp3 (calldataload 4)) (if (calldataload 36) {(setvar tmp12 tmp3)} {(setvar tmp12 tmp3)}) "
        "(return tmp12)}");
    CHECK(count_op(b, Op::IF) == 0);
    CHECK(count_op(b, Op::SETVAR) == 1);
}

TEST_CASE("r12 copies: a result the arms compute, set again past them") {
    Fixture fx;
    const Value u = joined(
        "{(if (calldataload 4) {(if (calldataload 36) {(setvar tmp5 (calldataload 68))} {(if (calldataload 100) "
        "{(setvar tmp5 (storage 256 0 1))} {(setvar tmp5 7)})}) (setvar tmp9 tmp5)} {(setvar tmp9 (storage 256 0 2))}) "
        "(store 256 0 3 tmp9) (return tmp9)}");
    CHECK(copies(u) == 0);
    CHECK(count_op(u, Op::SETVAR) == 4);
}

TEST_CASE("r12 copies: two variables needed both stay two") {
    Fixture fx;
    // x read after the join where y may hold another value
    CHECK(copies(joined("{(setvar tmp3 (calldataload 4)) (if (calldataload 36) {(setvar tmp12 (calldataload 68))} "
                        "{(setvar tmp12 tmp3)}) (store 256 0 1 tmp3) (return tmp12)}")) == 1);
    // y's old value read after x is set
    CHECK(copies(joined("{(setvar tmp12 (calldataload 4)) (setvar tmp3 (calldataload 36)) (store 256 0 1 tmp12) "
                        "(setvar tmp12 tmp3) (return tmp12)}")) == 1);
    // both read after the copy, neither set again: one value, one variable
    CHECK(copies(joined("{(setvar tmp3 (calldataload 4)) (setvar tmp12 tmp3) (store 256 0 1 tmp3) (return tmp12)}")) == 0);
    // ... x set again, y read after it
    CHECK(copies(joined("{(setvar tmp3 (calldataload 4)) (setvar tmp12 tmp3) (setvar tmp3 (calldataload 36)) "
                        "(store 256 0 1 tmp3) (return tmp12)}")) == 1);
    // three: _1 and _2 both live, the third is one of them only
    const Value u = joined(
        "{(setvar tmp1 (calldataload 4)) (setvar tmp2 (calldataload 36)) (if (lt tmp1 tmp2) {(setvar tmp3 tmp1)} "
        "{(setvar tmp3 tmp2)}) (return tmp3)}");
    CHECK(copies(u) == 1);
}

TEST_CASE("r12 copies: what a loop needs in its next round") {
    Fixture fx;
    // y = x at the end of a round, x set in the next one, y read before it:
    // the last round's value - one variable would hold this round's
    const auto loop = [](const std::string& body) {
        return "{(setvar tmp3 0) (setvar tmp12 (calldataload 36)) (while (lt loop1 3) {" + body +
               " (continue loopid1 {(setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop1 0)}) (return tmp12)}";
    };
    CHECK(copies(joined(loop("(setvar tmp3 (storage 256 0 loop1)) (store 256 0 loop1 tmp12) (setvar tmp12 tmp3)"))) == 1);
    // ... read after the copy only: one
    CHECK(copies(joined(loop("(setvar tmp3 (storage 256 0 loop1)) (setvar tmp12 tmp3) (store 256 0 loop1 tmp12)"))) == 0);
    // x read by the next round's first line, y set in between
    CHECK(copies(joined(loop("(store 256 0 loop1 tmp3) (setvar tmp3 (add 1 tmp3)) (setvar tmp12 tmp3) (setvar tmp12 (add 5 tmp12))"))) == 1);
}

TEST_CASE("r12 copies: the variables of a loop that is none any more") {
    Fixture fx;
    const auto text = [](const std::string& t) { return output::print_trace(joined(t)); };
    // given a value the code named: that name
    CHECK(text("{(setvar tmp3 (storage 256 0 1)) (setvar loop7 tmp3) (store 256 0 1 5) (return loop7)}") ==
          "  _3 = stor[1]\n  stor[1] = 5\n  return _3\n");
    // ... or a value of its own: a name as the others
    CHECK(text("{(setvar loop7 (storage 256 0 1)) (store 256 0 1 5) (return loop7)}") ==
          "  _1 = stor[1]\n  stor[1] = 5\n  return _1\n");
    // still a loop's: the loop sets it too
    CHECK(text("{(setvar loop7 (storage 256 0 1)) (while (lt loop7 3) {(store 256 0 loop7 5) (continue loopid1 {(setvar loop7 (add 1 loop7))})} "
               "loopid1 {(setvar loop7 0)}) (return loop7)}").find("_1") == std::string::npos);
}

TEST_CASE("r12 copies: random asts run as before") {
    Fixture fx;
    // as the VM makes them: most values in a variable of their own, the arms of
    // a test each setting the variables of what they meet with; some set again,
    // in loops too
    u32 before = 0, after = 0;
    for (u32 seed = 0; seed < 400; ++seed) {
        std::mt19937 rng(seed);
        const auto pick = [&](usize n) { return u32(rng() % n); };
        u32 names = 0, loops = 0;
        using Names = std::vector<std::string>;
        const auto fresh = [&] { return "tmp" + std::to_string(++names); };
        const auto word = [&] { return "(calldataload " + std::to_string(4 + 32 * pick(6)) + ")"; };
        const auto one_of = [&](const Names& in) { return in[pick(in.size())]; };
        const auto value = [&](const Names& in) -> std::string {
            switch (pick(5)) {
                case 0: return word();
                case 1: return "(storage 256 0 " + std::to_string(pick(4)) + ")";
                case 2: return "(add 1 " + one_of(in) + ")";
                default: return one_of(in);
            }
        };
        const auto test = [&](const Names& in) { return pick(2) ? "(lt " + one_of(in) + " " + one_of(in) + ")" : word(); };
        // (in: the variables set where the lines start; then: where they end)
        auto lines = [&](auto&& self, u32 depth, Names& in) -> std::string {
            std::string s;
            const u32 n = 1 + pick(4);
            for (u32 i = 0; i < n; ++i) {
                const u32 k = pick(12);
                if (k < 4 || !depth) {
                    const std::string v = value(in), to = pick(3) ? fresh() : one_of(in);
                    s += "(setvar " + to + " " + v + ") ";
                    in.push_back(to);
                } else if (k < 6) {
                    s += "(store 256 0 " + std::to_string(pick(4)) + " " + one_of(in) + ") ";
                } else if (k < 10) {
                    Names meet;
                    for (u32 m = 1 + pick(3); m; --m) meet.push_back(fresh());
                    std::string arms[2];
                    const std::string c = test(in);
                    for (std::string& arm : arms) {
                        Names own = in;
                        if (pick(3)) arm = self(self, depth - 1, own);
                        for (const std::string& m : meet) arm += "(setvar " + m + " " + (pick(4) ? one_of(own) : value(own)) + ") ";
                    }
                    s += "(if " + c + " {" + arms[0] + "} {" + arms[1] + "}) ";
                    // (mostly what they met with is read past them)
                    if (pick(4)) in.assign(meet.begin(), meet.end());
                    else in.insert(in.end(), meet.begin(), meet.end());
                } else {
                    const std::string id = std::to_string(++loops);
                    Names own = in;
                    std::string body = self(self, depth - 1, own);
                    if (pick(2)) body += "(setvar " + one_of(in) + " " + one_of(own) + ") ";
                    if (!pick(4)) body += "(if " + test(own) + " {(break loopid" + id + ")} {}) ";
                    s += "(while (lt loop" + id + " 3) {" + body + "(continue loopid" + id + " {(setvar loop" + id + " (add 1 loop" + id +
                         "))})} loopid" + id + " {(setvar loop" + id + " 0)}) ";
                }
            }
            return s;
        };
        Names in;
        std::string t = "{";
        for (u32 v = 0; v < 3; ++v) {
            in.push_back(fresh());
            t += "(setvar " + in.back() + " " + word() + ") ";
        }
        t += lines(lines, 4, in);
        t += "(store 256 0 9 " + one_of(in) + ") (return " + one_of(in) + ")}";
        INFO(t);
        const Value was = V(t.c_str());
        const Value now = joined(t);
        before += copies(was);
        after += copies(now);
        CHECK(copies(now) <= copies(was));
    }
    CHECK(after < before / 2);
}
