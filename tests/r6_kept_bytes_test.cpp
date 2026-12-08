// Round 6, package 40: a write that keeps some of the bytes it overwrites,
// the bytes it changes one run of one value (simplify/mems.cpp, narrowed).
// The selector stored over the word whose low bytes are the first
// argument's top ones, mem[p] = uint224(mem[p]) | sel: split, the kept
// bytes are a copy of memory onto itself, dropped - the write is that of
// the selector's 4 bytes. A selector whose first byte is 0 splits into two
// writes (its zero byte, its other three), and the narrowing gave up on two
// writes left: the forward pass then resolved the kept bytes into what it
// knew of them - zeroes, the argument's top bytes - and the split wrote them
// again, `mem[_345 + 36 len 28] = 0`, a store of the 28 bytes after a
// selector (accoun070_EntryPointSimulations unknown97b2dcb9's 0x0042dc53:
// partial_store 0 -> 1 against the build before round 2's fixes, which left
// the kept bytes to the line rules). Now the two writes, one run of one
// value, are one: `mem[p len 4] = 0x42dc53`.
//
// Each case is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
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

// the memory pass on the trace, checked by execution
Value mems(const std::string& text) {
    Value t = V(text.c_str());
    Value u = simplify::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the whole simplification of the trace, checked by execution
Value whole(const std::string& text) {
    Value t = V(text.c_str());
    Value u = simplify::simplify_trace(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the writes of v (any depth) at the place p + off (p: an expression) of n bytes
int writes_at(Value v, Value at, i64 n) {
    if (!(v.is_expr() || v.is_list())) return 0;
    if (v.is(Op::SETMEM, 2)) return v[0].is(Op::RANGE, 2) && v[0][0] == at && v[0][1] == Value::small(n);
    int k = 0;
    for (Value a : v.args()) k += writes_at(a, at, n);
    return k;
}
// the writes of v of n bytes
int writes_of(Value v, i64 n) {
    if (!(v.is_expr() || v.is_list())) return 0;
    if (v.is(Op::SETMEM, 2)) return v[0].is(Op::RANGE, 2) && v[0][1] == Value::small(n);
    int k = 0;
    for (Value a : v.args()) k += writes_of(a, n);
    return k;
}

// the selector 0x0042dc53 stored over the word at `at` keeping its low 28 bytes
std::string selector_over(const std::string& at) {
    return "(setmem (range " + at + " 32) (sized 32 (or (mask_shl 224 0 0 (mem (range " + at +
           " 32))) 0x0042dc5300000000000000000000000000000000000000000000000000000000)))";
}

}  // namespace

TEST_CASE("r6 kept bytes: a selector whose first byte is 0, stored over the argument's top bytes, is one write") {
    Fixture fx;
    // the argument's word at 132 (512: its top 28 bytes zeroes, which the
    // memory pass knows), then the selector over the word at 128; the
    // buffer read where the pass can't place it (the writes stay)
    Value u = mems("{(setmem (range 132 32) (sized 32 512)) " + selector_over("128") +
                   " (return (mem (range (mask_shl 5 0 0 (calldataload 4)) 100)))}");
    CHECK_MESSAGE(writes_at(u, V("128"), 4) == 1, dump_trace(u));
    CHECK_MESSAGE(writes_of(u, 28) == 0, dump_trace(u));
    CHECK_MESSAGE(writes_of(u, 1) == 0, dump_trace(u));
    // at a place that isn't a constant: the free pointer's buffer (c00876's,
    // EntryPointSimulations' _345), read where the pass can't place it
    const std::string p = "(add 512 (mask_shl 8 0 0 (calldataload 36)))";
    u = mems("{(setmem (range (add 36 " + p + ") 32) (sized 32 512)) " + selector_over("(add 32 " + p + ")") +
             " (return (mem (range (mask_shl 10 0 0 (calldataload 100)) 32)))}");
    CHECK_MESSAGE(writes_of(u, 4) == 1, dump_trace(u));
    CHECK_MESSAGE(writes_of(u, 28) == 0, dump_trace(u));
    // the whole simplification: no store of the 28 bytes after the
    // selector, nor its zero byte apart (the split of the rounds)
    u = whole("{(setmem (range (add 36 " + p + ") 32) (sized 32 512)) " + selector_over("(add 32 " + p + ")") +
              " (return (mem (range (mask_shl 10 0 0 (calldataload 100)) 32)))}");
    CHECK_MESSAGE(writes_of(u, 28) == 0, dump_trace(u));
    CHECK_MESSAGE(writes_of(u, 1) == 0, dump_trace(u));
    CHECK_MESSAGE(writes_of(u, 4) == 1, dump_trace(u));
}

TEST_CASE("r6 kept bytes: a selector of four non-zero bytes, as before; nothing kept, the line as it is") {
    Fixture fx;
    Value u = mems("{(setmem (range 132 32) (sized 32 512))"
                   " (setmem (range 128 32) (sized 32 (or (mask_shl 224 0 0 (mem (range 128 32)))"
                   " 0xa9059cbb00000000000000000000000000000000000000000000000000000000)))"
                   " (return (mem (range (mask_shl 5 0 0 (calldataload 4)) 100)))}");
    CHECK_MESSAGE(writes_at(u, V("128"), 4) == 1, dump_trace(u));
    CHECK_MESSAGE(writes_of(u, 28) == 0, dump_trace(u));
    // a word of fields none of which the memory holds: written whole
    u = mems("{(setmem (range 128 32) (sized 32 (or (mask_shl 224 0 0 (calldataload 4))"
             " 0x0042dc5300000000000000000000000000000000000000000000000000000000)))"
             " (return (mem (range (mask_shl 5 0 0 (calldataload 4)) 100)))}");
    CHECK_MESSAGE(writes_of(u, 28) == 0, dump_trace(u));
    CHECK_MESSAGE(writes_of(u, 4) == 0, dump_trace(u));
}
