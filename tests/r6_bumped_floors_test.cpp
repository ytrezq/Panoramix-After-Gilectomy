// Round 6, package 49: the backward walk's floor of a free pointer moved
// from what a name read (simplify/mems.cpp, FloorsAt: names_, bumped_,
// alt_at; Backward's SETMEM decided again with it).
//
// ensdom122_ETHRegistrarController's registerWithConfig: `_58 = mem[64]`,
// `mem[64] = mem[64] + 96`, then the resolver path's four calls, their data
// written at `_58 + 96`.. `_58 + 196` and decoded by the calls; past the
// join the NameRegistered log's buffer at the pointer, a word of it read
// whose place the walk can't cut (the string's last word, masked). Those
// call buffers are dead - but the backward walk's floors had the pointer
// past the move at least the old floor plus 96, not `_58 + 96`, and the
// buffers stayed (13 writes). Past the move the word is `_58 + 96`: a
// write no live range meets where the word's floor is that (another lower
// bound of it, used for that decision only - as the floors the walk
// carries, made of a chain of names, it placed less in other texts) is
// dead.
//
// The memory pass is checked by running the trace before and after in the
// trace machine.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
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

// the calldata: a count at 4 (a byte), an arm's bit at 36, words after them
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.assign(4 + 32 * 5, 0);
        calldata[4 + 31] = u8(seed % 7);
        calldata[36 + 31] = u8(seed % 2);
        for (int i = 0; i < 64; ++i) calldata[100 + i] = u8(seed * 13 + u64(i) * 5 + 1);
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

// a SETMEM whose range starts at `start` anywhere in v
bool writes_at(Value v, Value start) {
    if (v.is(Op::SETMEM, 2) && v[0].is(Op::RANGE, 2) && v[0][0] == start) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (writes_at(a, start)) return true;
    return false;
}

// the free pointer at 160, moved by a loop (its value unknown past it, its
// floor 160 kept)
const std::string HEAD =
    "(setmem (range 64 32) (sized 32 160)) (while (lt loop1 (mask_shl 8 0 0 (calldataload 4))) {(setmem (range 64 32) "
    "(sized 32 (add 32 (mem (range 64 32))))) (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])";

// tmp1 = mem[64], a word at it; on one path the pointer moved by 96 and a
// call's data written past tmp1 + 96 (dead: nothing reads it); past the
// join a word at the pointer + 32 and 128 bytes from there returned (the
// bytes from the pointer + 64 on: past what tmp1 + 96 and tmp1 + 128 hold
// where the pointer moved, the bytes tmp1 + 32 on where it didn't)
const std::string BODY =
    " (setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 64))"
    " (if (mask_shl 1 0 0 (calldataload 36)) {(setmem (range 64 32) (sized 32 (add 96 (mem (range 64 32)))))"
    " (setmem (range (add 96 tmp1) 32) (sized 32 (calldataload 100)))"
    " (setmem (range (add 128 tmp1) 32) (sized 32 (calldataload 132)))} {})"
    " (setmem (range (add 32 (mem (range 64 32))) 32) (sized 32 7))"
    " (return (mem (range (add 32 (mem (range 64 32))) 128)))";

}  // namespace

TEST_CASE("r6 bumped floors: a call's data written past a pointer the free pointer moved from is dead past the move") {
    Fixture fx;
    const Value t = V(("{" + HEAD + BODY + "}").c_str());
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(!writes_at(u, V("(add 96 tmp1)")), dump_trace(u));
    CHECK_MESSAGE(!writes_at(u, V("(add 128 tmp1)")), dump_trace(u));
    // ... not where the name was set again between: the move is from
    // another value, the words may be read
    const std::string again =
        " (setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 64))"
        " (if (mask_shl 1 0 0 (calldataload 36)) {(setvar tmp1 (add 4096 (mask_shl 8 0 0 (calldataload 68))))"
        " (setmem (range 64 32) (sized 32 (add 96 (mem (range 64 32)))))"
        " (setmem (range (add 96 tmp1) 32) (sized 32 (calldataload 100)))"
        " (setmem (range (add 128 tmp1) 32) (sized 32 (calldataload 132)))} {})"
        " (setmem (range (add 32 (mem (range 64 32))) 32) (sized 32 7))"
        " (return (mem (range (add 32 (mem (range 64 32))) 128)))";
    const Value t2 = V(("{" + HEAD + again + "}").c_str());
    const Value u2 = S::cleanup_mems(t2);
    CHECK_MESSAGE(same_runs(t2, u2), dump_trace(t2) << "\n->\n" << dump_trace(u2));
}
