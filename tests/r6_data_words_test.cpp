// Round 6, package 47: a pointer a call's arguments read, kept once the free
// pointer's equalities (r6_equal_names_test.cpp) found the call's buffer
// writes dead (simplify/vars.cpp, cleanup_vars: Forward::data_word, Env's
// data entries). A variable set to a read of a word at a constant place that
// the bytes the printer decodes read twice or more, once at least as a
// position past it (`x + c`), stands as itself there - c00971's zkSync
// system call passes the free pointer it read as arguments, `_87 + 388`,
// `uint32(_87 + 160)`: with the buffer's writes found dead the rounds wrote
// `mem[64]` in each (a free pointer difference, and the gas read put in the
// call); its value elsewhere as before. Not a word a raw buffer reads in its
// place and length alone (`revert(mem[p len q - p])`, as it was), nor a count
// (`32 * n + 96`, `n`: uniswa410_ActionsRouter's array length).
//
// The pass is run before and after in the trace machine.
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

struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.assign(4 + 32 * 12, 0);
        calldata[4 + 31] = u8(seed % 5);
        for (usize i = 36; i < calldata.size(); ++i) calldata[i] = u8(seed * 29 + i * 7 + 3);
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

bool same_runs(Value t, Value u, int n = 16) {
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

bool sets(Value t, Value name) {
    for (Value l : t.args())
        if (l.is(Op::SETVAR, 2) && l[0] == name) return true;
    return false;
}

// the free pointer at 160, moved by a loop (unknown past it)
const std::string HEAD =
    "(setmem (range 64 32) (sized 32 160)) (while (lt loop1 (mask_shl 8 0 0 (calldataload 4))) {(setmem (range 64 32) "
    "(sized 32 (add 32 (mem (range 64 32))))) (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])";

}  // namespace

TEST_CASE("r6 data words: a pointer a call's arguments read as values keeps its name") {
    Fixture fx;
    // tmp1 = mload(0x40), passed as two arguments and the place of the raw
    // part: tmp1 stays
    const Value t = V(("{" + HEAD +
                       " (setvar tmp1 (mem (range 64 32))) (call 1 (gas 1) 0xbeef 0 (sized 4 0x12345678) (data (sized 32 "
                       "(add 388 tmp1)) (sized 32 (add 160 tmp1)) (mem (range (add 420 tmp1) 32)))) (return (sized 32 "
                       "(call_success 1)))}")
                          .c_str());
    const Value u = S::cleanup_vars(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(sets(u, V("tmp1")), dump_trace(u));
    // ... not one a raw buffer reads in its place and length alone (the
    // free pointer of a revert's data): written as the word
    const Value t2 = V(("{" + HEAD +
                        " (setvar tmp1 (mem (range 64 32))) (setmem (range tmp1 32) (sized 32 (calldataload 36))) (revert "
                        "(mem (range tmp1 (add 36 (mul -1 tmp1) (mem (range 64 32))))))}")
                           .c_str());
    const Value u2 = S::cleanup_vars(t2);
    CHECK_MESSAGE(same_runs(t2, u2), dump_trace(t2) << "\n->\n" << dump_trace(u2));
    CHECK_MESSAGE(!sets(u2, V("tmp1")), dump_trace(u2));
}
