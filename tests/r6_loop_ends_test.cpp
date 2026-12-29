// Round 6, package 33: a loop's variables at its exit, related to the word
// they started from. An ABI encoding of two arrays (c00745's
// setAssetSources(assets, sources)) writes the first array from `p + 100`
// on, p the free pointer, then the second one's length at the first's end
// and its words from there + 32 on: the call's data ends at `t + 32 + 32 *
// n2`, t the first loop's variable, and its length is that less the
// pointer. The induction gives t's value at the exit, `mem[64] + 100 + 32 *
// n1`, which reads memory the loop writes (endvars_mem): the memory pass
// takes it for a relation where the floors prove the loop leaves the word,
// and uses it where it takes memory reads out of an expression (the two
// reads of the pointer cancel): the call's data is `mem[mem[64] len 132 +
// 32 * n1 + 32 * n2]`, which the printer decodes. Each pass is checked by
// running the trace before and after in the trace machine.
#include <doctest/doctest.h>

#include <optional>
#include <string>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "algebra/construct.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
#include "loops/loops.hpp"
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

u64 mix(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

// calldata of random words (small ones often)
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 28 && (seed & 1)) ? 0 : u8(r);
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

bool same_runs(Value t, Value u, int n = 48) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        exec::Outcome a = m.run(w1, fn, t);
        exec::Outcome b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

Value check_pass(const std::string& text, Value (*pass)(Value)) {
    Value t = V(text);
    Value u = pass(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

bool has_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is_expr() && v.op() == op) return true;
    for (Value a : v.args())
        if (has_op(a, op)) return true;
    return false;
}

bool mentions(Value v, Value n) {
    if (v == n) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (mentions(a, n)) return true;
    return false;
}

// the first line of op in a trace, its nested lists searched (NIL: none)
Value find_line(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return Value();
    if (v.is_expr() && v.op() == op) return v;
    for (Value a : v.args())
        if (Value r = find_line(a, op); !r.nil()) return r;
    return Value();
}

// the call's data
Value call_data(Value u) {
    const Value call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    return call[4];
}
// it still reads the first loop's variable or the pointer twice (raw)
bool unrelated(Value data) { return mentions(data, V("loop2")) || mentions(data, V("(mul -1 (mem (range 64 32)))")); }

Value whole(Value t) { return S::simplify_trace(t); }

// the lengths of the two arrays (small: their encodings can't wrap)
const char* kN1 = "(mask_shl 4 0 0 (calldataload 36))";
const char* kN2 = "(mask_shl 4 0 0 (calldataload 68))";

// The pointer (at least 160, its value unknown: one of two), the selector
// and the head words at it, the first array from p + 100 on (loop2), the
// second one's length at its end and its words from there + 32 on (loop4);
// `between`: lines after the first loop, `in1`: a line of the first loop's
// body
std::string encoding(const std::string& between = "", const std::string& in1 = "") {
    return std::string("{(setmem (range 64 32) (sized 32 160)) ") +
           "(if (calldataload 100) {(setmem (range 64 32) (sized 32 (add 192 (mask_shl 7 5 0 (calldataload 132)))))} {}) "
           "(setmem (range (mem (range 64 32)) 32) (sized 32 "
           "0xabfd531000000000000000000000000000000000000000000000000000000000)) "
           "(setmem (range (add 4 (mem (range 64 32))) 32) (sized 32 64)) "
           "(setmem (range (add 68 (mem (range 64 32))) 32) (sized 32 " + kN1 + ")) "
           "(while (lt loop1 " + kN1 + ") {(setmem (range loop2 32) (sized 32 loop1)) " + in1 +
           "(continue loopid1 [(setvar loop1 (add 1 loop1)) (setvar loop2 (add 32 loop2))])} "
           "loopid1 [(setvar loop1 0) (setvar loop2 (add 100 (mem (range 64 32))))]) " +
           between + "(setmem (range loop2 32) (sized 32 " + kN2 + ")) "
           "(while (lt loop3 " + kN2 + ") {(setmem (range loop4 32) (sized 32 loop3)) "
           "(continue loopid2 [(setvar loop3 (add 1 loop3)) (setvar loop4 (add 32 loop4))])} "
           "loopid2 [(setvar loop3 0) (setvar loop4 (add 32 loop2))]) ";
}
// the call, its data from the pointer to the end of the second array
// (written with the first loop's variable, as the variables pass leaves it)
const char* kCall =
    "(call 1 gas 0xdead 0 (mem (range (mem (range 64 32)) "
    "(add 32 loop2 (mul 32 (mask_shl 4 0 0 (calldataload 68))) (mul -1 (mem (range 64 32)))))) None) (stop)}";
// the same with the second loop's variable (the whole simplifier's input)
const char* kCall4 =
    "(call 1 gas 0xdead 0 (mem (range (mem (range 64 32)) (add loop4 (mul -1 (mem (range 64 32)))))) None) (stop)}";

}  // namespace

TEST_CASE("r6 loop ends: the induction gives the value at the exit of a variable that reads memory the loop writes") {
    Fixture fx;
    const Value t = V(encoding() + kCall);
    const auto ind = loops::induction(t[5]);
    REQUIRE(ind);
    // (not among endvars: the loop writes memory, the start reads it)
    CHECK(!mentions(ind->endvars, V("loop2")));
    REQUIRE(ind->endvars_mem.is_list());
    REQUIRE(ind->endvars_mem.size() == 1);
    const Value e = ind->endvars_mem[0];
    CHECK(e[0] == V("loop2"));
    CHECK(e[1] == alg::add(V("(add 100 (mem (range 64 32)))"), alg::mul(V("32"), V(kN1))));
    // (the counter's end reads no memory: endvars)
    CHECK(mentions(ind->endvars, V("loop1")));
}

TEST_CASE("r6 loop ends: a call's data that ends past an earlier loop's end is read relative to the pointer") {
    Fixture fx;
    const Value u = check_pass(encoding() + kCall, S::cleanup_mems);
    // (the data's length `132 + 32 * n1 + 32 * n2`: the pieces at the
    // pointer read as they were written - the selector, 64, n1...)
    // (r12: the pointer is a variable, set in both arms where it was allocated
    // in one: how far it is from the first array's end is said by that)
    const Value d = call_data(u);
    CHECK_MESSAGE(!mentions(d, V("(mul -1 (mem (range 64 32)))")), dump_trace(u));
    CHECK_MESSAGE(mentions(d, V("(sized 4 2885505808)")), dump_trace(u));
    CHECK_MESSAGE(mentions(d, V((std::string("(sized 32 ") + kN2 + ")").c_str())), dump_trace(u));
    // (the loop's variable stays what it is: nothing else changes)
    CHECK(mentions(find_line(u, Op::WHILE), V("loop2")));
}

TEST_CASE("r6 loop ends: the whole simplifier decodes the two arrays' call data") {
    Fixture fx;
    const Value u = check_pass(encoding() + kCall4, whole);
    // (no difference of two reads of the pointer left in its data)
    CHECK_MESSAGE(!mentions(call_data(u), V("(mul -1 (mem (range 64 32)))")), dump_trace(u));
}

TEST_CASE("r6 loop ends: no relation where the loop moves the word, a write may reach it, or the variable is set again") {
    Fixture fx;
    // the first loop allocates: the word at its exit isn't the one its
    // variable started from
    Value u = check_pass(encoding("", "(setmem (range 64 32) (sized 32 (add 32 (mem (range 64 32))))) ") + kCall,
                         S::cleanup_mems);
    CHECK_MESSAGE(unrelated(call_data(u)), dump_trace(u));
    // a write between the loops that may meet the word
    u = check_pass(encoding("(setmem (range (calldataload 100) 32) (sized 32 7)) ") + kCall, S::cleanup_mems);
    CHECK_MESSAGE(unrelated(call_data(u)), dump_trace(u));
    // the variable set again after the loop
    u = check_pass(encoding("(setvar loop2 (add 1000 (mask_shl 7 5 0 (calldataload 164)))) ") + kCall, S::cleanup_mems);
    CHECK_MESSAGE(unrelated(call_data(u)), dump_trace(u));
}

