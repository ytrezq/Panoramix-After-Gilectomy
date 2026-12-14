// Round 6, package 40: a write whose whole value is the word a variable of
// the trace holds - written as that variable (simplify/vars.cpp, name_values'
// naming walk: held_word). The rounds put a variable's value where the floors
// show the word it read unchanged; a variable set to a word at a place that
// isn't a constant stays as it is in the naming, so the code's store of the
// value it read printed as a copy of memory: aave's AaveProtocolDataProvider
// getAllReservesTokens, `_111 = mem[_97 + mem[_97 + 64] + 64]`, the free
// pointer written, then `mem[_97 + ceil32(return_data.size) + 64] =
// mem[_97 + mem[_97 + 64] + 64]` - the element loop that holds it read as a
// copy loop (copy_loops 4 -> 5 against the build before round 2's fixes,
// which printed `= _111`); 0x013_LibTransactionDecoder's bytes[] decoding
// likewise (74 -> 78). Now `mem[...] = _111` where _111 still holds the word.
//
// Each case is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/order.hpp"
#include "exec/machine.hpp"
#include "simplify/simplify.hpp"

using namespace pan;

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
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

// t and u run the same on n worlds: their ends, their effects
bool same_runs(Value t, Value u, int n = 32) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

// the trace's variables installed in the algebra, as simplify_trace does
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

// name_values on the trace, checked by execution
Value named(const std::string& text) {
    Value t = V(text.c_str());
    Vars vars(t);
    Value u = simplify::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the write of the trace at `at` (a constant place)
Value write_at(Value t, i64 at) {
    for (Value l : t.args())
        if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[0][0] == Value::small(at)) return l;
    return Value();
}

// a word at a place that isn't a constant: 512 past a byte of the calldata
const std::string W = "(mem (range (add 512 (mask_shl 8 0 0 (calldataload 4))) 32))";
const std::string SETW = "(setmem (range (add 512 (mask_shl 8 0 0 (calldataload 4))) 32) ";

}  // namespace

TEST_CASE("r6 held words: a write of the word a variable holds writes the variable") {
    Fixture fx;
    // the word read into tmp1, the free pointer written (a word the read
    // misses), the word written at 2048 - read again where tmp1 holds it -,
    // the word written over, tmp1 read past that (the variable stays)
    Value u = named("{" + SETW + "(sized 32 (calldataload 36))) (setvar tmp1 " + W + ")"
                    " (setmem (range 64 32) (sized 32 1024)) (setmem (range 2048 32) " + W + ")"
                    " " + SETW + "(sized 32 7)) (return (data (sized 32 tmp1) (mem (range 2048 32))))}");
    Value w = write_at(u, 2048);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[1] == V("tmp1"), dump_trace(u));
}

TEST_CASE("r6 held words: not where the word changed; a read in an expression too (round 8)") {
    Fixture fx;
    // the word written between the variable and the write: the write reads
    // the new word
    Value u = named("{" + SETW + "(sized 32 (calldataload 36))) (setvar tmp1 " + W + ")"
                    " " + SETW + "(sized 32 7)) (setmem (range 2048 32) " + W + ")"
                    " (return (data (sized 32 tmp1) (mem (range 2048 32))))}");
    Value w = write_at(u, 2048);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[1] == V(W.c_str()), dump_trace(u));
    // the variable set again: the write's word isn't its value
    u = named("{" + SETW + "(sized 32 (calldataload 36))) (setvar tmp1 " + W + ")"
              " (setvar tmp1 (calldataload 68)) (setmem (range 2048 32) " + W + ")"
              " " + SETW + "(sized 32 7)) (return (data (sized 32 tmp1) (mem (range 2048 32))))}");
    w = write_at(u, 2048);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[1] == V(W.c_str()), dump_trace(u));
    // the word in an expression: the variable too (round 8 - a word of a
    // buffer read where a value stands is read by the name that holds it:
    // r8_memory_refs_test.cpp; round 6 left it the read it was)
    u = named("{" + SETW + "(sized 32 (calldataload 36))) (setvar tmp1 " + W + ")"
              " (setmem (range 2048 32) (add 1 " + W + "))"
              " " + SETW + "(sized 32 7)) (return (data (sized 32 tmp1) (mem (range 2048 32))))}");
    w = write_at(u, 2048);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[1] == V("(add 1 tmp1)"), dump_trace(u));
}

TEST_CASE("r6 held words: in a loop, the word an iteration read (LibTransactionDecoder's bytes[])") {
    Fixture fx;
    // each element: its length read into tmp1, the free pointer moved, the
    // length stored at the element's new place, the words copied after it
    // by a loop bounded by tmp1 - the element loop's store of the length
    // is the variable, not a copy of memory
    const std::string len = "(mem (range (add 1024 (mask_shl 5 5 0 loop0)) 32))";
    Value u = named(
        "{(while (lt loop0 4) {(setvar tmp1 " + len + ")"
        " (setmem (range 64 32) (sized 32 (add 4096 (mask_shl 5 5 0 loop0))))"
        " (setmem (range (add 2048 (mask_shl 5 5 0 loop0)) 32) " + len + ")"
        " (setmem (range (add 1024 (mask_shl 5 5 0 loop0)) 32) (sized 32 tmp1))"
        " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
        " (return (mem (range 2048 128)))}");
    REQUIRE(u.is_list());
    Value loop;
    for (Value l : u.args())
        if (l.is(Op::WHILE)) loop = l;
    REQUIRE(!loop.nil());
    bool held = false;
    const Value body = loop[1];
    for (Value l : body.args())
        held = held || (l.is(Op::SETMEM, 2) && l[1] == V("tmp1") && l[0].is(Op::RANGE, 2) && !l[0][0].is_small() &&
                        l[0][0] == V("(add 2048 (mask_shl 5 5 0 loop0))"));
    CHECK_MESSAGE(held, dump_trace(u));
}
