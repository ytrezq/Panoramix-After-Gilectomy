// Round 12, package 9 (T26): a condition on a field of a word, `if L >> 64:`,
// decides the field's test wherever a mask moves it - `not Mask(192, 64, L)`,
// the factor of a length made 0 past 2^64 - in a line's words and in the
// lengths of the memory it writes and reads (simplify/conds.cpp). Each pass
// run by the trace machine before and after, on random worlds.
#include "r8_support.hpp"

#include <string>

#include "simplify/simplify.hpp"

using namespace pan;
using namespace r8;

namespace {

// a world whose calldata's second word, L + 4, is 4 to 67 in half of the
// seeds: L is below 2^64 there, past it (the most often) in the others
struct Lengths final : exec::SimpleHost {
    explicit Lengths(u64 seed) : seed_(seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        if (seed % 2) {
            for (usize i = 36; i < 67; ++i) calldata[i] = 0;
            calldata[67] = u8(4 + mix(seed) % 64);
        } else if (seed % 4 == 0) {
            // (one bit past 2^64, or right at it)
            for (usize i = 36; i < 68; ++i) calldata[i] = 0;
            calldata[36 + 23 - seed / 4 % 24] = 1;
            calldata[67] = 4;
        }
    }
    Word256 initial(const Word256& slot) override {
        u8 b[32];
        slot.to_be(b);
        u64 h = seed_;
        for (u8 x : b) h = mix(h ^ x);
        Word256 w{};
        w.limb[0] = h;
        w.limb[2] = seed_ % 3 ? 0 : mix(h);
        return w;
    }

private:
    u64 seed_;
};
bool same_lengths(Value t, Value u) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    u32 low = 0, high = 0;
    for (u64 s = 0; s < 96; ++s) {
        Lengths w1{s}, w2{s};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug || a.status != b.status || a.data != b.data ||
            w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
        ++(s % 2 ? low : high);
    }
    return low > 20 && high > 20;
}

// L, a word of the calldata less 4
const std::string kL = "(add -4 (calldataload 36))";
const std::string kHigh = "(mask_shl 192 64 -64 " + kL + ")";              // L >> 64
const std::string kNone = "(iszero (mask_shl 192 64 0 " + kL + "))";       // not Mask(192, 64, L)
const std::string kLen = "(mul " + kL + " " + kNone + ")";                 // (not Mask(192, 64, L)) * L

Value conds(const std::string& text) {
    const Value t = V(text);
    const Value u = simplify::cleanup_conds(t);
    CHECK_MESSAGE(same_lengths(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}
bool holds(Value v, Value x) {
    if (v == x) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (const Value c : v.args())
        if (holds(c, x)) return true;
    return false;
}

}  // namespace

TEST_CASE("r12 field facts: the test of a field decided by the same field elsewhere in the word") {
    Fixture fx;
    const Value none = V(kNone), l = V(kL);
    {
        // within the if the factor is 0, past it (the if reverts) 1
        const Value u = conds("{(if " + kHigh + " {(setmem (range 128 32) " + kLen + ") (revert (mem (range 128 32)))} {}) "
                              "(store 256 0 1 " + kLen + ") (stop)}");
        CHECK(!holds(u, none));
        REQUIRE(u.size() == 3);
        CHECK(u[0][1][0][1] == Value::small(0));
        CHECK(u[1][3] == l);
    }
    {
        // the other way round: the test of the field in its place, a value of
        // it at bit 0
        const Value u = conds("{(if (mask_shl 192 64 0 " + kL + ") {} {(revert (data))}) (store 256 0 1 (bool " + kHigh + ")) (stop)}");
        CHECK(u[1][3] == Value::small(1));
    }
    {
        // another field, or the same bits of another word: undecided
        const std::string others[] = {"(iszero (mask_shl 191 65 0 " + kL + "))", "(iszero (mask_shl 192 64 0 (calldataload 36)))"};
        for (const std::string& other : others) {
            const Value u = conds("{(if " + kHigh + " {(store 256 0 2 " + other + ") (stop)} {}) (store 256 0 1 (add 7 " + other + ")) (stop)}");
            CHECK(holds(u[0][1], V(other)));
        }
        // (the low bit of the field 0 says nothing of the rest: past the if
        // only a field within it is decided)
        const Value u = conds("{(if (mask_shl 1 64 -64 " + kL + ") {(revert (data))} {}) (store 256 0 1 " + kNone + ") (stop)}");
        CHECK(u[1][3] == none);
    }
    {
        // the word changed between: the facts of the old one go
        const std::string s = "(storage 256 0 3)";
        const Value u = conds("{(if (mask_shl 192 64 -64 " + s + ") {(revert (data))} {}) (store 256 0 3 (calldataload 4)) "
                              "(store 256 0 1 (iszero (mask_shl 192 64 0 " + s + "))) (stop)}");
        CHECK(holds(u[2], V("(mask_shl 192 64 0 " + s + ")")));
    }
}

TEST_CASE("r12 field facts: the length of memory decided at every line that has it, or at none") {
    Fixture fx;
    const Value none = V(kNone), l = V(kL);
    const std::string copy = "(setmem (range 160 " + kLen + ") (calldata_bytes 68 " + kLen + "))";
    {
        // `mem[160 len n] = call.data[68 len n]; revert with memory from 128
        // len n + 32`: n is 0 in the if, L past it
        const Value u = conds("{(if " + kHigh + " {(setmem (range 128 32) 5) " + copy + " (revert (mem (range 128 (add 32 " + kLen + "))))} {}) "
                              "(setmem (range 128 32) 7) " + copy + " (return (mem (range 128 (add 32 " + kLen + "))))}");
        CHECK(!holds(u, none));
        const Value then = u[0][1];
        CHECK(then[then.size() - 1] == V("(revert (mem (range 128 32)))"));
        CHECK(u[u.size() - 1] == V("(return (mem (range 128 (add 28 (calldataload 36)))))"));  // (32 + L)
        CHECK(u[2][0] == V("(range 160 " + kL + ")"));
    }
    {
        // written where the field isn't known yet, read where it is: both
        // keep the length they share
        const Value u = conds("{(setmem (range 128 32) 7) " + copy + " (if " + kHigh + " {(revert (data))} {}) (store 256 0 1 " + kLen + ") "
                              "(return (mem (range 128 (add 32 " + kLen + "))))}");
        CHECK(u[1] == V(copy));
        CHECK(u[u.size() - 1] == V("(return (mem (range 128 (add 32 " + kLen + "))))"));
        // (its words are decided all the same)
        CHECK(u[u.size() - 2][3] == l);
    }
}

TEST_CASE("r12 field facts: a condition's numbers too, not its truth values") {
    Fixture fx;
    const Value none = V(kNone);
    {
        // `if L >> 64: revert`, then `require n >= 32` of n = (not Mask(192, 64, L)) * L
        const Value u = conds("{(if " + kHigh + " {(revert (data))} {}) (if (lt " + kLen + " 32) {(revert None)} {}) (store 256 0 1 5) (stop)}");
        CHECK(!holds(u, none));
        CHECK(u[1][0] == V("(lt " + kL + " 32)"));
    }
    {
        // (what an operation's check is made of stays: `a != 0` known, the check
        // `b != a * b / a and a` whole)
        const std::string a = "(calldataload 36)", b = "(calldataload 68)";
        const std::string wraps = "(and (iszero (eq " + b + " (div (mul " + a + " " + b + ") " + a + "))) (bool " + a + "))";
        const Value u = conds("{(if (iszero " + a + ") {(revert (data))} {}) (if " + wraps + " {(revert None)} {}) (store 256 0 1 (mul " + a + " " + b + ")) (stop)}");
        CHECK(u[1][0] == V(wraps));
    }
}
