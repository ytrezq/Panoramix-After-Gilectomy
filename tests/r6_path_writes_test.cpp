// Round 6 (package 35): a write of memory decided with the conditions of
// the path - the raw_args count regressions the strict baselines list for
// UniswapV2Router's swapExactTokensForTokens (the amount's word printed as
// two slices of raw memory, `mem[32 * path.length + 192 len 28], Bytes(4,
// uint32(mem[32 * path.length + 220 len 4]))`, where the old texts printed
// `amountIn`).
//
// A write misses a word of a buffer (a piece at a place that isn't a
// constant) where the conditions of the path that bound a word the contract
// is given from below say so: the free pointer, past 64 * n + 192 after the
// loop of the pairs' reserves, misses amounts[0] at 32 * n + 192 because n
// = path.length >= 2 was checked. Not the other conditions (a length checked
// from above: its words below 2^64 are the small words' where it is checked
// before any position reads it - used past that, the free pointer read as
// the long sum of the lengths allocated, a call's output kept where the
// read of the data written past it can't place it), not the cuts of what a
// write may meet, not the words at constant places read as places (the free
// pointer's: its floors; the others too, round 12).
// Each memory pass is checked by running the trace before and after in the
// trace machine on random worlds.
#include <doctest/doctest.h>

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
#include "mem/memory.hpp"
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

// a random world: calldata of words (small ones often: lengths that pass
// the checks), a call's answer of 0, 32 or 64 bytes
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 31 && (seed % 3) != 0) ? 0 : u8(r);
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        call_answer = exec::CallResult{(seed % 2) == 0, std::vector<u8>(32 * (seed % 3), u8(seed))};
    }
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

// t and u (a function's traces) run the same on n worlds: their ends, their effects
bool same_runs(Value t, Value u, int n = 48) {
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
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}

// the trace's variables installed in the algebra, as simplify_trace does
// (and the small words its spine's checks bound below 2^64: path.length)
struct Vars {
    explicit Vars(Value trace, std::vector<Value> small = {}) {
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
        alg::set_variables(pairs, small);
    }
    ~Vars() { alg::clear_variables(); }
    Vars(const Vars&) = delete;
    Vars& operator=(const Vars&) = delete;
};

// the memory pass on the trace, checked by execution: what it made (the
// length at calldata 4 a small word: checked below 256 before any position
// reads it)
Value mems(const std::string& text) {
    Value t = V(text);
    Vars vars(t, {V("(calldataload 4)")});
    Value u = S::cleanup_mems(t);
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

// the last line of a trace
Value last(Value t) { return t.is_list() && t.size() > 0 ? t[t.size() - 1] : Value(); }

}  // namespace

TEST_CASE("r6 path writes: a write misses a buffer's word where the path's conditions say so") {
    Fixture fx;
    // UniswapV2Router's swapExactTokensForTokens: n = path.length checked
    // (2 <= n <= 255 here), the free pointer at 64 * n + 192, amounts[0]
    // written at 32 * n + 192; the next allocation writes at the pointer:
    // past amounts[0] because n >= 2 - what the call's data then reads there
    // is the amount written
    const std::string check2 = "(if (lt (calldataload 4) 2) {(revert None)} {}) ";
    const std::string rest =
        "(if (gt (calldataload 4) 255) {(revert None)} {}) "
        "(setmem (range 64 32) (sized 32 (add 192 (mul 64 (calldataload 4))))) "
        "(setmem (range (add 192 (mul 32 (calldataload 4))) 32) (sized 32 (calldataload 36))) "
        "(setvar tmp1 (mem (range 64 32))) "
        "(setmem (range tmp1 32) (sized 32 40)) "
        "(setmem (range (add 32 tmp1) 32) (sized 32 caller)) "
        "(setmem (range 64 32) (sized 32 (add 64 tmp1))) "
        "(return (mem (range (add 192 (mul 32 (calldataload 4))) 32)))";
    Value u = mems("{" + check2 + rest + "}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 (calldataload 36)))"), dump_trace(u));
    // ... not without the check n >= 2 (n = 0: the pointer's word at 192 is amounts[0]'s)
    u = mems("{" + rest + "}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // ... with a word read from memory that a write changed after its check:
    // the check was of what it held (r12: the calldata's, read by its name)
    u = mems("{(setmem (range 0 32) (sized 32 (mask_shl 8 0 0 (calldataload 4)))) "
             "(if (lt (mem (range 0 32)) 2) {(revert None)} {}) "
             "(setmem (range 64 32) (sized 32 (add 192 (mul 64 (mem (range 0 32)))))) "
             "(setmem (range (add 192 (mul 32 (mem (range 0 32)))) 32) (sized 32 (calldataload 36))) "
             "(setmem (range 0 32) (sized 32 0)) "
             "(setvar tmp1 (mem (range 64 32))) "
             "(setmem (range tmp1 32) (sized 32 40)) "
             "(return (mem (range (add 192 (mul 32 (mask_shl 8 0 0 (calldataload 4)))) 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 (calldataload 36)))"), dump_trace(u));
    // ... nor where the condition no longer holds: a word of the storage
    // written after its check
    u = mems("{(if (lt (storage 8 0 1) 2) {(revert None)} {}) "
             "(store 8 0 1 (calldataload 100)) "
             "(setmem (range 64 32) (sized 32 (add 192 (mul 64 (storage 8 0 1))))) "
             "(setmem (range (add 192 (mul 32 (storage 8 0 1))) 32) (sized 32 (calldataload 36))) "
             "(setvar tmp1 (mem (range 64 32))) "
             "(setmem (range tmp1 32) (sized 32 40)) "
             "(return (mem (range (add 192 (mul 32 (storage 8 0 1))) 32)))}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r6 path writes: only a bound from below of a given word, only for a buffer's word") {
    Fixture fx;
    // a length checked below 2^64 after a position read it (no small word):
    // the copy of that length right past a buffer's word misses it only by
    // that check (else it may wrap around onto it) - not used: the word is
    // unknown past the copy
    Value u = mems(
        "{(setmem (range (add 2000 (mul 32 (mask_shl 4 0 0 (calldataload 100)))) 32) (sized 32 (calldataload 36))) "
        "(setmem (range (add 1032 (calldataload 132)) 32) (sized 32 0)) "
        "(if (gt (calldataload 132) 0xffffffffffffffff) {(revert None)} {}) "
        "(setmem (range (add 2032 (mul 32 (mask_shl 4 0 0 (calldataload 100)))) (calldataload 132)) "
        "(calldata_bytes 68 (calldataload 132))) "
        "(return (mem (range (add 2000 (mul 32 (mask_shl 4 0 0 (calldataload 100)))) 32)))}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // the word at a constant place - the free pointer's, read as a place too - a
    // write misses by a bound from below (k >= 3: the write at 32 * k is past
    // it): known past it (r12: a local kept in memory is read by what its path
    // says)
    const std::string word =
        "{(if (lt (calldataload 4) 3) {(revert None)} {}) (if (gt (calldataload 4) 255) {(revert None)} {}) "
        "(setmem (range 64 32) (sized 32 7)) (setmem (range (mul 32 (calldataload 4)) 32) (sized 32 1)) ";
    u = mems((word + "(setvar tmp1 (mem (range (mem (range 64 32)) 32))) (return (data (sized 32 tmp1) (mem (range 64 32))))}").c_str());
    CHECK_MESSAGE(last(u) == V("(return (data (sized 32 tmp1) (sized 32 7)))"), dump_trace(u));
    // ... not where it may be the one written (k >= 2)
    u = mems(
        "{(if (lt (calldataload 4) 2) {(revert None)} {}) (if (gt (calldataload 4) 255) {(revert None)} {}) "
        "(setmem (range 64 32) (sized 32 7)) "
        "(setmem (range (mul 32 (calldataload 4)) 32) (sized 32 1)) "
        "(return (mem (range 64 32)))}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // (r12) one that isn't: known past it
    u = mems((word + "(return (mem (range 64 32)))}").c_str());
    CHECK_MESSAGE(last(u) == V("(return (sized 32 7))"), dump_trace(u));
    // ... a buffer's word there (at 64 + 32 * k): known past it
    u = mems(
        "{(if (lt (calldataload 4) 3) {(revert None)} {}) (if (gt (calldataload 4) 255) {(revert None)} {}) "
        "(setmem (range (add 64 (mul 32 (calldataload 4))) 32) (sized 32 7)) "
        "(setmem (range (mul 64 (calldataload 4)) 32) (sized 32 1)) "
        "(return (mem (range (add 64 (mul 32 (calldataload 4))) 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (sized 32 7))"), dump_trace(u));
}
