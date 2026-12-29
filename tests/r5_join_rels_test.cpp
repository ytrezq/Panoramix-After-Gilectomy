// Round 5, package 27: what the two branches of an IF agree on about a
// merge variable and a word of memory survives the join, as a relation the
// memory pass uses and does not print. The VM ends each branch with the
// SETVARs of the variables it merges (the end of a call's arguments, `_272 =
// p + 4` here and `_272 = q + 4` there); where the branches also hold the
// free pointer (`mem[64] = p` / `mem[64] = q`), that variable is `mem[64] +
// 4` after the join whichever branch ran, and a call's data `mem[mem[64] len
// _272 - mem[64]]` is `mem[mem[64] len 4]`: the selector written in each
// branch at the pointer there is found where the call reads it. The relation
// is used only where it takes terms out of an expression (the two reads of
// the pointer cancel), so nothing that was a variable becomes a memory read;
// it is dropped where the variable is set again or a write may change the
// word. Each pass is checked by running the trace before and after in the
// trace machine on random worlds.
#include <doctest/doctest.h>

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

// the first line of op in a trace, its nested lists searched (NIL: none)
Value find_line(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return Value();
    if (v.is_expr() && v.op() == op) return v;
    for (Value a : v.args())
        if (Value r = find_line(a, op); !r.nil()) return r;
    return Value();
}


// the call's length still reads memory or the merge variable
bool unrelated(Value call) {
    const bool kept = dump(call[4]).find("tmp7") != std::string::npos;
    return kept || has_op(call[4][0][1], Op::MEM);
}

Value whole(Value t) { return S::simplify_trace(t); }

const char* kSel = "0x9c884fd100000000000000000000000000000000000000000000000000000000";
// the amount the first branch moves the pointer by (a length, bounded by its
// mask), the second by a constant
const char* kX = "(mask_shl 251 5 0 (add 31 (and 255 (calldataload 36))))";

// (the pointer set before, then an IF whose branches each move it, write the
// selector where it points and end with tmp7 = the pointer's value + k)
std::string join(const std::string& k1, const std::string& k2) {
    const std::string v1 = std::string("(add 128 ") + kX + ")", v2 = "160";
    return "{(setmem (range 64 32) (sized 32 128)) (if (calldataload 4) {(setmem (range 64 32) (sized 32 " + v1 +
           ")) (setmem (range " + v1 + " 32) (sized 32 " + kSel + ")) (setvar tmp7 (add " + k1 + " " + v1 +
           "))} {(setmem (range 64 32) (sized 32 " + v2 + ")) (setmem (range " + v2 + " 32) (sized 32 " + kSel +
           ")) (setvar tmp7 (add " + k2 + " " + v2 + "))}) ";
}
// (the call: its data from the pointer, tmp7 - mem[64] bytes)
const char* kCall =
    "(call 1 gas 0xdead 0 (mem (range (mem (range 64 32)) (add (mul -1 (mem (range 64 32))) tmp7))) None) (stop)}";
// (the same with a length of its own after it: 32 * n bytes more)
const char* kCallN =
    "(call 1 gas 0xdead 0 (mem (range (mem (range 64 32)) (add (mul -1 (mem (range 64 32))) tmp7 (mul 32 (and 7 (calldataload 68)))))) None) (stop)}";

}  // namespace

TEST_CASE("r5 join rels: a merge variable the branches set past the pointer's value is read relative to it") {
    Fixture fx;
    // tmp7 = mem[64] + 4 + n on either path: the call's length is 4 + n, with
    // no read of the pointer in it
    const Value u = check_pass(join("4", "4") + kCallN, S::cleanup_mems);
    const Value call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(!has_op(call[4][0][1], Op::MEM), dump_trace(u));
    // (the variable stays what it is in the branches)
    const Value ifl = find_line(u, Op::IF);
    REQUIRE(!ifl.nil());
    CHECK(has_op(ifl[1], Op::SETVAR));
}

TEST_CASE("r5 join rels: the whole simplifier reads the call's data once the pointer is related") {
    Fixture fx;
    const Value u = check_pass(join("4", "4") + kCallN, whole);
    const Value call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(!has_op(call[4][0][1], Op::MEM), dump_trace(u));
}

TEST_CASE("r5 join rels: a few bytes at the pointer are the selector each branch wrote there") {
    Fixture fx;
    // tmp7 = mem[64] + 4: the length is the constant 4, at a pointer that is a
    // variable of both branches (r12): what each wrote at its own is known at
    // it (before: a slice of the memory at mem[64], left as it was)
    const Value u = check_pass(join("4", "4") + kCall, whole);
    const Value call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(!has_op(call, Op::MEM), dump_trace(u));
}

TEST_CASE("r5 join rels: no relation where the branches don't agree, the variable is set again or the word is written") {
    Fixture fx;
    // different offsets from the pointer: nothing
    Value u = check_pass(join("4", "36") + kCallN, S::cleanup_mems);
    Value call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(unrelated(call), dump_trace(u));
    // the variable set again before the call
    u = check_pass(join("4", "4") + "(setvar tmp7 (calldataload 100)) " + kCallN, S::cleanup_mems);
    call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(unrelated(call), dump_trace(u));
    // the word written between: the relation is about its old value
    u = check_pass(join("4", "4") + "(setmem (range 64 32) (sized 32 (calldataload 68))) " + kCallN, S::cleanup_mems);
    call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    // (r12: tmp7 is 4 past the variable the pointer was, not past the word now)
    CHECK_MESSAGE((unrelated(call) || has_op(call[4][0][1], Op::CALLDATALOAD)), dump_trace(u));
}
