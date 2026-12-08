// Round 6, package 36: a copy in words of a few known bytes cut to its
// length whatever the order the rounds learn things in. A copy loop of L
// bytes (solc's copy_memory_to_memory_with_cleanup: the words copied, then
// `if i > L: mstore(dst + L, 0)`) becomes one SETMEM of ceil32(L) bytes;
// loops_to_setmems cuts it to L bytes where the next line writes over its
// tail (cut_tail) - the copy of a constant string then shows as the string
// (`mem[p len 10] = 'MIG-DGF-20'`), not as a hex word. Where the length was
// known when the loop was rewritten, the next line was still the IF on the
// counter (the conditions' pass had not yet decided it): the copy stayed a
// word, which the memory pass then printed as a hex word - c00673's
// migration validator showed some of its MIG-* messages and not others,
// depending on which round knew the length first. cut_tail now reads that
// IF: its condition, with the loop's variables as the loop ends them,
// decided true, its branch's first line covering the tail. Each pass checked
// by running the trace before and after it in the trace machine.
#include <doctest/doctest.h>

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "core/order.hpp"
#include "exec/machine.hpp"
#include "loops/loops.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
namespace L = pan::loops;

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

struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 1024);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
    }
};

// the trace's variables installed in the algebra (as simplify_trace does)
struct Vars {
    explicit Vars(Value trace) {
        std::vector<std::pair<Value, Value>> pairs;
        std::vector<Value> todo{trace};
        while (!todo.empty()) {
            Value v = todo.back();
            todo.pop_back();
            if (!(v.is_list() || v.is_expr())) continue;
            if (v.is(Op::SETVAR, 2)) {
                std::pair<Value, Value> p{v[0], v[1]};
                if (std::find(pairs.begin(), pairs.end(), p) == pairs.end()) pairs.push_back(p);
                continue;
            }
            if (v.is_expr() && !has(v.op(), LINE)) continue;
            for (Value x : v.children()) todo.push_back(x);
        }
        std::sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& b) {
            int c = compare(a.first, b.first);
            return c != 0 ? c < 0 : compare(a.second, b.second) < 0;
        });
        alg::set_variables(pairs, {});
    }
    ~Vars() { alg::clear_variables(); }
    Vars(const Vars&) = delete;
    Vars& operator=(const Vars&) = delete;
};

// t and u run the same in n worlds: their ends, their data, their effects
bool same_runs(Value t, Value u, int n = 32) {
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

bool has_node(Value v, Value x) {
    if (v == x) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.children())
        if (has_node(a, x)) return true;
    return false;
}

bool has_while(Value v) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is(Op::WHILE)) return true;
    for (Value a : v.children())
        if (has_while(a)) return true;
    return false;
}

// a copy of 11 bytes from 64 to 512 (one word: the counter ends at 32), then
// `after` - the cleanup of its tail, as the IF on the counter or not
std::string copy11(const std::string& after) {
    return "{(setmem (range 0 1024) (calldata_bytes 4 1024))"
           " (while (lt loop0 11) {(setmem (range (add 512 loop0) 32) (mem (range (add 64 loop0) 32))) (continue loopid1 "
           "{(setvar loop0 (add 32 loop0))})} loopid1 {(setvar loop0 0)})"
           " " + after + " (return (mem (range 0 1024)))}";
}

// loops_to_setmems on the trace (checked by execution); the trace it made
Value rewritten(const std::string& text) {
    const Value t = V(text);
    Vars vars(t);
    const Value u = L::loops_to_setmems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(!has_while(u), dump_trace(u));
    return u;
}

}  // namespace

TEST_CASE("r6 cut tail: the cleanup behind the counter's test cuts the copy as the cleanup itself does") {
    Fixture fx;
    const Value cut = V("(setmem (range 512 11) (mem (range 64 11)))");
    const Value whole = V("(setmem (range 512 32) (mem (range 64 32)))");
    // the conditions' pass has made the IF its branch: cut (cut_tail as it was)
    const Value a = rewritten(copy11("(setmem (range 523 32) (sized 32 0))"));
    CHECK_MESSAGE(has_node(a, cut), dump_trace(a));
    // the IF on the counter still there, true once the loop ends (32 > 11):
    // the same cut - fails without the IF's case in cut_tail (the word whole)
    const Value b = rewritten(copy11("(if (gt loop0 11) {(setmem (range 523 32) (sized 32 0))} {})"));
    CHECK_MESSAGE(has_node(b, cut), dump_trace(b));
    CHECK(!has_node(b, whole));
}

TEST_CASE("r6 cut tail: not where the IF may not run, reads memory, or leaves bytes of the tail") {
    Fixture fx;
    const Value cut = V("(setmem (range 512 11) (mem (range 64 11)))");
    // a condition false where the loop ends (32 > 40): the tail stays as copied
    const Value a = rewritten(copy11("(if (gt loop0 40) {(setmem (range 523 32) (sized 32 0))} {})"));
    CHECK(!has_node(a, cut));
    // a condition reading memory (read between the copy and the cleanup)
    const Value b = rewritten(copy11("(if (gt loop0 (mem (range 0 32))) {(setmem (range 523 32) (sized 32 0))} {})"));
    CHECK(!has_node(b, cut));
    // a branch whose first line writes one byte of the tail
    const Value c = rewritten(copy11("(if (gt loop0 11) {(setmem (range 523 1) (sized 1 0))} {})"));
    CHECK(!has_node(c, cut));
    // a branch writing elsewhere first
    const Value d = rewritten(copy11("(if (gt loop0 11) {(setmem (range 600 32) (sized 32 0)) (setmem (range 523 32) (sized 32 0))} {})"));
    CHECK(!has_node(d, cut));
}

TEST_CASE("r6 cut tail: a length the loop's bound leaves unknown keeps the copy whole") {
    Fixture fx;
    // `if i > n` past a copy of n bytes: ceil32(n) > n is no fact (n a
    // multiple of 32 makes it false) - the copy stays as it is
    const std::string text =
        "{(setmem (range 0 1024) (calldata_bytes 4 1024))"
        " (setvar tmp4 (mask_shl 8 0 0 (calldataload 4)))"
        " (while (lt loop0 tmp4) {(setmem (range (add 512 loop0) 32) (mem (range (add 64 loop0) 32))) (continue loopid1 "
        "{(setvar loop0 (add 32 loop0))})} loopid1 {(setvar loop0 0)})"
        " (if (gt loop0 tmp4) {(setmem (range (add 512 tmp4) 32) (sized 32 0))} {})"
        " (return (mem (range 0 1024)))}";
    const Value u = rewritten(text);
    CHECK(!has_node(u, V("(setmem (range 512 tmp4) (mem (range 64 tmp4)))")));
}

TEST_CASE("r6 cut tail: a constant string copied shows its bytes through the whole simplifier") {
    Fixture fx;
    // 'MIG-DGF-20' (10 bytes) written as a word with its length, copied by a
    // loop of 10 bytes behind the length's read, the tail cleaned behind the
    // counter's test: the simplifier's rounds and final passes - exact, the
    // loop gone
    const std::string text =
        "{(setmem (range 128 32) (sized 32 10))"
        " (setmem (range 160 32) (sized 32 0x4d49472d4447462d323000000000000000000000000000000000000000000000))"
        " (setvar tmp1 (mem (range 128 32)))"
        " (while (lt loop0 tmp1) {(setmem (range (add 512 loop0) 32) (mem (range (add 160 loop0) 32))) (continue loopid1 "
        "{(setvar loop0 (add 32 loop0))})} loopid1 {(setvar loop0 0)})"
        " (if (gt loop0 tmp1) {(setmem (range (add 512 tmp1) 32) (sized 32 0))} {})"
        " (log1 (mem (range 512 tmp1)) 7)"
        " (stop)}";
    const Value t = V(text);
    const Value u = simplify::simplify_trace(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(!has_while(u), dump_trace(u));
}
