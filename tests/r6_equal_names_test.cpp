// Round 6, package 47: the free pointer's equalities (package 45's
// measurements landed).
//
//  - POL2 (simplify/floor.cpp with_var_floor): at the cap of the variables'
//    floors, the oldest that neither the new floor nor a word's floor reads
//    goes first - mem[64]'s floor written with a variable keeps that
//    variable's floor (c00673's free pointer, read past two dozen others);
//  - RN5 (simplify/mems.cpp, Forward::as_newest): after `q = mload(0x40)`
//    where p holds the word, the lines read p and q as one name (the newest)
//    while neither is set again - what was written through one and what is
//    written or read through the other are the same bytes (c00673's
//    `_582 = mem[_558]` read past `mem[_555 + 100] = 32`, `_558 = _555`);
//  - F1 (simplify/vars.cpp, wide_named): a hash kWideHash wide or more
//    stands as its name in the bytes the printer decodes (a log's data).
//
// The memory pass is checked by running the trace before and after in the
// trace machine.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>

#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
#include "simplify/floor.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
namespace S = pan::simplify;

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

// the calldata: a selector, a count at 4 (a byte), words after it
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.assign(4 + 32 * 4, 0);
        calldata[4 + 31] = u8(seed % 7);
        for (int i = 0; i < 32; ++i) calldata[36 + i] = u8(seed * 13 + u64(i) * 5 + 1);
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

bool same_runs(Value t, Value u, int n = 24) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        exec::Outcome a = m.run(w1, fn, t);
        exec::Outcome b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

Value last(Value trace) { return trace[trace.size() - 1]; }

bool has_op(Value v, Op op) {
    if (v.is(op)) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (has_op(a, op)) return true;
    return false;
}

// the free pointer at 160, moved by a loop (its value unknown past it, its
// floor 160 kept: the reads of mem[64] after it are reads)
const std::string HEAD =
    "(setmem (range 64 32) (sized 32 160)) (while (lt loop1 (mask_shl 8 0 0 (calldataload 4))) {(setmem (range 64 32) "
    "(sized 32 (add 32 (mem (range 64 32))))) (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])";

}  // namespace

TEST_CASE("r6 equal names: at the cap of the variables' floors, one a word's floor reads stays") {
    Fixture fx;
    // tmp100 = mem[64] (its floor 160), mem[64] = tmp100 + 64 (the word's
    // floor reads tmp100), then 24 variables more, each with a floor
    alg::Facts f = alg::Facts().with_floor(u64(64), Value::small(160));
    f = S::floor_transfer(f, V("(setvar tmp100 (mem (range 64 32)))"));
    REQUIRE(!f.floor_of(V("tmp100")).nil());
    f = S::floor_transfer(f, V("(setmem (range 64 32) (sized 32 (add 64 tmp100)))"));
    REQUIRE(f.floor_of(u64(64)) == V("(add 64 tmp100)"));
    for (int i = 1; i <= 24; ++i)
        f = S::floor_transfer(f, V(("(setvar tmp" + std::to_string(i) + " (add " + std::to_string(32 * i) +
                                    " (mem (range 64 32))))").c_str()));
    // tmp100 is the oldest: kept all the same, the word's floor reads it
    CHECK(!f.floor_of(V("tmp100")).nil());
    CHECK(f.floor_of(u64(64)) == V("(add 64 tmp100)"));
    // (one that no floor reads goes: tmp1, the oldest of those)
    CHECK(f.floor_of(V("tmp1")).nil());
    CHECK(!f.floor_of(V("tmp24")).nil());
}

TEST_CASE("r6 equal names: two reads of the free pointer between which nothing writes it are one name") {
    Fixture fx;
    // c00673's abi.encode, as the code wrote it: tmp1 = mload(0x40), a word
    // written at mload(0x40) + 36; tmp2 = mload(0x40) (tmp1's value), the
    // length written at mload(0x40), the pointer moved by 100, the selector
    // at tmp2 + 32, the pointer moved past tmp1 + 164, a word at tmp1 + 100 -
    // then the length read back at tmp2: the pieces written through one name,
    // the writes after them through the other, the same bytes
    const std::string body =
        " (setvar tmp1 (mem (range 64 32))) (setmem (range (add 36 (mem (range 64 32))) 32) (sized 32 (calldataload 36)))"
        " (setvar tmp2 (mem (range 64 32))) (setmem (range (mem (range 64 32)) 32) (sized 32 68))"
        " (setmem (range 64 32) (sized 32 (add 100 (mem (range 64 32)))))"
        " (setmem (range (add 32 tmp2) 4) (sized 4 0xa9059cbb))"
        " (setmem (range 64 32) (sized 32 (add 164 tmp1))) (setmem (range (add 100 tmp1) 32) (sized 32 32))"
        " (setvar tmp3 (mem (range tmp2 32))) (return (sized 32 tmp3))";
    const Value t = V(("{" + HEAD + body + "}").c_str());
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    // the write at tmp1 + 100 is past the length at tmp2: tmp3 is 68
    const Value r = last(u);
    REQUIRE(r.is(Op::RETURN));
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    // ... not where something wrote the word between the two reads: tmp2 is
    // another value, the write at tmp1 + 100 may be the length's place
    const std::string moved =
        " (setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 32 tmp1)))"
        " (setvar tmp2 (mem (range 64 32))) (setmem (range tmp2 32) (sized 32 68))"
        " (setmem (range (add 100 tmp1) 32) (sized 32 32))"
        " (setvar tmp3 (mem (range tmp2 32))) (return (sized 32 tmp3))";
    const Value t2 = V(("{" + HEAD + moved + "}").c_str());
    const Value u2 = S::cleanup_mems(t2);
    CHECK_MESSAGE(same_runs(t2, u2), dump_trace(t2) << "\n->\n" << dump_trace(u2));
}

TEST_CASE("r6 equal names: a wide hash stands as its name in the bytes the printer decodes") {
    Fixture fx;
    // a struct's hash (a type's hash and 8 words of calldata) the trace's
    // tmp7 holds, inside the EIP-712 digest a log's data holds: its name
    std::string wide = "(sha3 (sized 32 0x74ab4f0cde46aaf927859983f7d04002116dd057d4c4941f6dbfb775c3e31f45)";
    for (int i = 0; i < 8; ++i) wide += " (sized 32 (calldataload " + std::to_string(4 + 32 * i) + "))";
    wide += ")";
    auto digest = [](const std::string& h) {
        return "(sha3 (sized 2 0x1901) (sized 32 (calldataload 612)) (sized 32 " + h + "))";
    };
    auto log_of = [](Value u) {
        Value log;
        for (Value l : u.args())
            if (l.is(Op::LOG1)) log = l;
        return log;
    };
    const Value t = V(("{(setvar tmp7 " + wide + ") (log1 (data (sized 32 (calldataload 300)) (sized 32 " + digest(wide) +
                       ")) 0x1234) (return (sized 32 tmp7))}")
                          .c_str());
    const Value u = S::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    const Value log = log_of(u);
    REQUIRE_MESSAGE(!log.nil(), dump_trace(u));
    CHECK_MESSAGE(dump(log).find(dump(V(digest("tmp7").c_str()))) != std::string::npos, dump_trace(u));
    // a narrow one as it is (what it hashes is what the line says); the
    // data's own word named too (a name is a word as the hash is)
    const std::string narrow = "(sha3 (sized 32 (calldataload 4)) (sized 32 (calldataload 36)))";
    const Value t2 = V(("{(setvar tmp7 " + narrow + ") (log1 (data (sized 32 (calldataload 300)) (sized 32 " +
                        digest(narrow) + ")) 0x1234) (return (sized 32 tmp7))}")
                           .c_str());
    const Value u2 = S::name_values(t2);
    CHECK_MESSAGE(same_runs(t2, u2), dump_trace(t2) << "\n->\n" << dump_trace(u2));
    const Value log2 = log_of(u2);
    REQUIRE_MESSAGE(!log2.nil(), dump_trace(u2));
    CHECK_MESSAGE(dump(log2).find(dump(V(narrow.c_str()))) != std::string::npos, dump_trace(u2));
    const Value t3 = V(("{(setvar tmp7 " + wide + ") (log1 (data (sized 32 (calldataload 300)) (sized 32 " + wide +
                        ")) 0x1234) (return (sized 32 tmp7))}")
                           .c_str());
    const Value u3 = S::name_values(t3);
    CHECK_MESSAGE(same_runs(t3, u3), dump_trace(t3) << "\n->\n" << dump_trace(u3));
    const Value log3 = log_of(u3);
    REQUIRE_MESSAGE(!log3.nil(), dump_trace(u3));
    CHECK_MESSAGE(dump(log3).find(dump(V(wide.c_str()))) == std::string::npos, dump_trace(u3));
    // a hash of constants alone as it is
    std::string consts = "(sha3 (sized 32 0x8b73c3c69bb8fe3d512ecc4cf759cc79239f7b179b0ffacaa9a75d522b39400f)";
    for (int i = 0; i < 4; ++i) consts += " (sized 32 0x5c6cbfb2848b981a8f93044b3530be1fac304ecd5042396ca8729cb8fdd718f" + std::to_string(i) + ")";
    consts += ")";
    const Value t4 = V(("{(setvar tmp7 " + consts + ") (log1 (data (sized 32 (calldataload 300)) (sized 32 " + digest(consts) +
                        ")) 0x1234) (return (sized 32 tmp7))}")
                           .c_str());
    const Value u4 = S::name_values(t4);
    CHECK_MESSAGE(same_runs(t4, u4), dump_trace(t4) << "\n->\n" << dump_trace(u4));
    const Value log4 = log_of(u4);
    REQUIRE_MESSAGE(!log4.nil(), dump_trace(u4));
    CHECK_MESSAGE(dump(log4).find(dump(V(consts.c_str()))) != std::string::npos, dump_trace(u4));
}
