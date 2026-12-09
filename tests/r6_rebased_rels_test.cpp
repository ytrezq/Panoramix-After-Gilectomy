// Round 6, package 49: a join's relation to the free pointer kept past the
// pointer's next write (simplify/mems.cpp, Forward: Rel::base, rebase,
// as_base, drop_loop_rels' rest of memory).
//
// uniswa314_NFTDescriptor's string.concat: both arms of an IF allocate a
// string at the free pointer and set `_1788` to mem[64] + 90 (join_rels:
// the variable is the word plus 90 on both paths); copy loops follow, whose
// bound is a string's length read before them; then `_1852 = mem[64]` reads
// the word again, the encoding writes its length there and moves the
// pointer - and its words are written through `_1788`, its hash read
// through `_1852`. The relation went with the word's write (and, before
// that, at the first copy loop: the probe of what a loop writes cleared
// everything where the loop's length is a word the loop may write), so the
// hash read `sha3(mem[_1856 + 32 len mem[_1856]])`. Now the relation is
// kept as `_1788 = _1852 + 90` (the name that held the word where it was
// written) and the lines read `_1788` as that: the hash is the words written.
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

// the calldata: a string's length at 4 (its low 6 bits), an arm's bit at 36,
// the string's place at 68 (its low 16 bits, past 4096), a word at 100
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.assign(4 + 32 * 4, 0);
        calldata[4 + 31] = u8(seed * 7 + 3);
        calldata[36 + 31] = u8(seed % 2);
        calldata[68 + 30] = u8(seed % 5);
        calldata[68 + 31] = u8(seed * 3);
        for (int i = 0; i < 32; ++i) calldata[100 + i] = u8(seed * 13 + u64(i) * 5 + 1);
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

// a string's length at tmp10 (a place no floor relates to the free pointer's,
// written before it is set), then the free pointer at 512 read into tmp1;
// an IF whose arms allocate 64 or 96 bytes, tmp2 the word plus 32 on both
const std::string HEAD =
    "(setvar tmp10 (add 4096 (mask_shl 16 0 0 (calldataload 68))))"
    " (setmem (range tmp10 32) (sized 32 (mask_shl 6 0 0 (calldataload 4))))"
    " (setmem (range 64 32) (sized 32 512)) (setvar tmp1 (mem (range 64 32)))"
    " (if (mask_shl 1 0 0 (calldataload 36)) {(setmem (range 64 32) (sized 32 (add 64 tmp1))) (setvar tmp2 (add 96 tmp1))}"
    " {(setmem (range 64 32) (sized 32 (add 96 tmp1))) (setvar tmp2 (add 128 tmp1))})";

// the string copied past the free pointer, word by word, its length read
// before the loop
const std::string COPY =
    " (while (ge loop3 32) {(setmem (range loop2 32) (sized 32 (mem (range loop1 32))))"
    " (continue loopid1 {(setvar loop1 (add 32 loop1)) (setvar loop2 (add 32 loop2)) (setvar loop3 (add -32 loop3))})}"
    " loopid1 {(setvar loop1 (add 32 tmp10)) (setvar loop2 (add 90 (mem (range 64 32)))) (setvar loop3 (mem (range tmp10 32)))})";

// the word read again into tmp3, an encoding's length at it, the pointer
// moved; a word written through tmp2 (tmp3 + 32), the hash read through
// tmp3
const std::string TAIL =
    " (setvar tmp3 (mem (range 64 32))) (setmem (range tmp3 32) (sized 32 32))"
    " (setmem (range 64 32) (sized 32 (add 160 tmp3)))"
    " (setmem (range (add 32 tmp2) 32) (sized 32 (calldataload 100)))"
    " (setvar tmp4 (sha3 (mem (range (add 64 tmp3) 32)))) (return (sized 32 tmp4))";

}  // namespace

TEST_CASE("r6 rebased rels: a join's variable is the free pointer read again plus its constant past the word's write") {
    Fixture fx;
    const Value t = V(("{" + HEAD + TAIL + "}").c_str());
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    // the hash is the word written through tmp2: no memory read
    const Value r = last(u);
    REQUIRE(r.is(Op::RETURN));
    CHECK_MESSAGE(!has_op(u[u.size() - 2], Op::MEM), dump_trace(u));
    // ... not where tmp2 is set again between: another value
    const std::string again =
        " (setvar tmp3 (mem (range 64 32))) (setmem (range tmp3 32) (sized 32 32))"
        " (setmem (range 64 32) (sized 32 (add 160 tmp3))) (setvar tmp2 (add 8 (calldataload 132)))"
        " (setmem (range (add 32 tmp2) 32) (sized 32 (calldataload 100)))"
        " (setvar tmp4 (sha3 (mem (range (add 64 tmp3) 32)))) (return (sized 32 tmp4))";
    const Value t2 = V(("{" + HEAD + again + "}").c_str());
    const Value u2 = S::cleanup_mems(t2);
    CHECK_MESSAGE(same_runs(t2, u2), dump_trace(t2) << "\n->\n" << dump_trace(u2));
    CHECK_MESSAGE(has_op(u2[u2.size() - 2], Op::MEM), dump_trace(u2));
    // ... nor where no name holds the word when it is written: the
    // relation goes with it
    const std::string unnamed =
        " (setmem (range (mem (range 64 32)) 32) (sized 32 32))"
        " (setmem (range 64 32) (sized 32 (add 160 (mem (range 64 32)))))"
        " (setmem (range (add 32 tmp2) 32) (sized 32 (calldataload 100)))"
        " (setvar tmp4 (sha3 (mem (range (add 64 tmp1) 32)))) (return (sized 32 tmp4))";
    const Value t3 = V(("{" + HEAD + unnamed + "}").c_str());
    const Value u3 = S::cleanup_mems(t3);
    CHECK_MESSAGE(same_runs(t3, u3), dump_trace(t3) << "\n->\n" << dump_trace(u3));
}

TEST_CASE("r6 rebased rels: a copy loop whose bound is a length word it may write leaves the word below its start") {
    Fixture fx;
    // the loop writes from mem[64] + 90 on, its bound the string's length
    // (a word no floor places apart from those writes): the free pointer's
    // word, below them, and tmp2's relation to it stay
    const Value t = V(("{" + HEAD + COPY + TAIL + "}").c_str());
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(!has_op(u[u.size() - 2], Op::MEM), dump_trace(u));
}
