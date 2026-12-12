// Round 7: the paths a join merged whose own constants decide the tests
// after it into a revert get that revert where they are (thread_failures,
// src/simplify/thread.cpp) - a jump threading.
//
// The user's bytecode (tests/corpus/user_c427b7fe.hex) checks two
// signatures with a library whose `tryRecover` returns an error code from
// five places and whose `_throwError` tests it after the join: the VM merged
// the five paths into variables (`_41 = 0; _42 = 2` ... `_44 = _41; _45 =
// _42`) and the text printed the codes, their copies at each join and the
// tests of the code read for every path (`if _45: if _45 == 1: revert ...`)
// - and, the free memory pointer moved differently on each path, nothing
// of the memory was known past the join: the writes of every buffer stayed.
// Python's original panoramix, which doesn't merge, printed the reverts
// where they happen. Now a path that sets numbers last and whose
// continuation, those numbers given, goes through tests they decide to a
// revert gets that revert at its end; the others keep the continuation.
//
// Not where another path may still get to the revert (it would be printed
// twice: the copy and the line kept for that path), where a test reads a
// variable some path sets to another value (`_x = a > 0 and b > 0`: the
// path of `a > 0` false sets the constant, the other the second operand),
// past a line with another effect than memory (a log, a store, a call),
// past a loop's end, or to a halt that isn't a failure; only at a join whose
// paths get to two different failures at least (an error code's switch:
// one failure several paths share stays where it is), and not in a loop's
// body (the free pointer moves at every iteration: the copies would print
// its raw buffers). Each threading is checked by running the trace before
// and after in the trace machine on random worlds.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
#include "simplify/internal.hpp"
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
        S::run_flags() = S::RunFlags{};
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

// a random world: calldata of small words often (the tests taken both ways)
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 4);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 2654435761u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 31) ? (r % 5 == 0 ? u8(r >> 8) : 0) : u8(r % 16);
        }
    }
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

bool same_runs(Value t, Value u, int n = 96) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("bug: " << show(a) << " / " << show(b));
            return false;
        }
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}

Value threaded(const std::string& text) {
    const Value t = V(text);
    const Value u = S::thread_failures(t, Value());
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the lines of v (any depth) of op
usize count_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = v.is_expr() && v.op() == op ? 1 : 0;
    for (Value a : v.args()) n += count_op(a, op);
    return n;
}

// some IF of v (any depth) tests a condition that reads name
bool tests_name(Value v, Value name) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is(Op::IF, 3)) {
        std::vector<Value> todo{v[0]};
        while (!todo.empty()) {
            const Value x = todo.back();
            todo.pop_back();
            if (x == name) return true;
            if (x.is_expr() || x.is_list())
                for (Value a : x.args()) todo.push_back(a);
        }
    }
    for (Value a : v.args())
        if (tests_name(a, name)) return true;
    return false;
}

// an error code from three places - two errors and none - tested after the
// join: `if _1: if _1 == 1: revert A; if _1 == 2: revert B`
const std::string kCodes =
    "(if (gt (calldataload 4) 10) {(setvar tmp1 1)} "
    "{(if (gt (calldataload 36) 5) {(setvar tmp1 2)} {(setvar tmp1 0)})}) "
    "(if tmp1 {(if (eq tmp1 1) {(revert (sized 32 0xa))} {}) (if (eq tmp1 2) {(revert (sized 32 0xb))} {})} {}) ";

}  // namespace

TEST_CASE("r7 threaded failures: the paths of an error code revert where they are") {
    Fixture fx;
    const Value u = threaded("{" + kCodes + "(return (sized 32 7))}");
    // each failing path reverts in its branch: the trace's reverts are
    // the two of the test, and one copy for each path
    CHECK_MESSAGE(count_op(u, Op::REVERT) == 4, dump_trace(u));
    // the variable no longer set to an error code: the simplifier then
    // decides the test after the join (nothing tests the code)
    const Value s = S::simplify_trace(u);
    CHECK_MESSAGE(!tests_name(s, V("tmp1")), dump_trace(s));
    CHECK_MESSAGE(count_op(s, Op::REVERT) == 2, dump_trace(s));
    CHECK_MESSAGE(same_runs(V("{" + kCodes + "(return (sized 32 7))}"), s), dump_trace(s));
}

TEST_CASE("r7 threaded failures: a code copied at each join, the lines between with it") {
    Fixture fx;
    // the codes copied to another variable at an inner join (`_3 = _2`),
    // the free pointer read and written on the way to the revert: the copy
    // gets names of its own for what the continuation sets otherwise
    const Value u = threaded(
        "{(if (gt (calldataload 4) 10) {(if (gt (calldataload 36) 5) {(setvar tmp2 3)} {(setvar tmp2 0)}) "
        "(setvar tmp3 tmp2)} {(setvar tmp3 4)}) "
        "(setvar tmp9 (mem (range 64 32))) (setmem (range tmp9 32) (sized 32 tmp3)) "
        "(if (eq tmp3 3) {(revert (mem (range tmp9 32)))} {}) "
        "(if (eq tmp3 4) {(revert (sized 32 0x44))} {}) (return (sized 32 1))}");
    CHECK_MESSAGE(count_op(u, Op::REVERT) == 4, dump_trace(u));
    // (the path's own name for the pointer it reads: tmp9 is set once more
    // in the continuation only)
    usize sets9 = 0;
    std::vector<Value> todo{u};
    while (!todo.empty()) {
        const Value x = todo.back();
        todo.pop_back();
        if (x.is(Op::SETVAR, 2) && x[0] == V("tmp9")) ++sets9;
        if (x.is_expr() || x.is_list())
            for (Value a : x.args()) todo.push_back(a);
    }
    CHECK_MESSAGE(sets9 == 1, dump_trace(u));
}

TEST_CASE("r7 threaded failures: not a variable some path sets to another value") {
    Fixture fx;
    // `_1 = a > 10 and b > 5`: the path of `a > 10` false sets 0, the other
    // the second operand - the test of _1 tests more than which path came
    const std::string t =
        "{(if (gt (calldataload 4) 10) {(setvar tmp1 (gt (calldataload 36) 5))} {(setvar tmp1 0)}) "
        "(if (iszero tmp1) {(revert (sized 32 0xa))} {}) (return (sized 32 7))}";
    CHECK(S::thread_failures(V(t), Value()) == V(t));
}

TEST_CASE("r7 threaded failures: not a revert another path may still get to (nothing copied twice)") {
    Fixture fx;
    // the path of `_1 = _7` can't tell `if _1` - it may get to the revert:
    // the path of `_1 = 1` keeps it where it is too
    const std::string t =
        "{(if (gt (calldataload 100) 1) {(setvar tmp7 1)} {(setvar tmp7 0)}) "
        "(if (gt (calldataload 4) 10) {(setvar tmp1 1)} {(setvar tmp1 tmp7)}) "
        "(if tmp1 {(revert (sized 32 0xa))} {}) (return (sized 32 7))}";
    CHECK(S::thread_failures(V(t), Value()) == V(t));
}

TEST_CASE("r7 threaded failures: not past another effect, not to a halt that isn't a failure") {
    Fixture fx;
    // a log on the way to the revert
    const std::string logged =
        "{(if (gt (calldataload 4) 10) {(setvar tmp1 1)} {(setvar tmp1 0)}) "
        "(log0 (sized 32 5)) (if tmp1 {(revert (sized 32 0xa))} {}) (return (sized 32 7))}";
    CHECK(S::thread_failures(V(logged), Value()) == V(logged));
    // a return the code decides: not a failure
    const std::string returned =
        "{(if (gt (calldataload 4) 10) {(setvar tmp1 1)} {(setvar tmp1 0)}) "
        "(if tmp1 {(return (sized 32 0xa))} {}) (return (sized 32 7))}";
    CHECK(S::thread_failures(V(returned), Value()) == V(returned));
    // a revert no test decides on the way: the path goes there whatever it set
    const std::string untested =
        "{(if (gt (calldataload 4) 10) {(setvar tmp1 1)} {(setvar tmp1 0)}) "
        "(if (gt (calldataload 68) 3) {(revert (sized 32 0xa))} {}) (return (sized 32 tmp1))}";
    CHECK(S::thread_failures(V(untested), Value()) == V(untested));
}
