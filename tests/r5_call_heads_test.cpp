// Round 5, package 13: a call's selector and arguments read back where they
// were written (P2's call form: `call token.mem[_182 len 4] with:`, `args
// mem[...]`). Each rule of the memory model and of the forward memory pass
// that resolves the call's input, checked on the trace (the passes' results
// run in the trace machine against the trace they were given, on random
// worlds) and, where it is the point, on what the call reads.
#include <doctest/doctest.h>

#include <optional>
#include <string>

#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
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

// calldata of random words (small ones often), of a random size from 0 to
// 196 bytes (a call shorter than a selector too)
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(seed % 3 == 2 ? mix(seed) % 8 : 4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 28 && (seed & 1)) ? 0 : u8(r);
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

[[maybe_unused]] bool same_runs(Value t, Value u, int n = 48) {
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

[[maybe_unused]] Value check_pass(const char* text, Value (*pass)(Value)) {
    Value t = V(text);
    Value u = pass(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

[[maybe_unused]] Value whole(Value t) { return S::simplify_trace(t); }

[[maybe_unused]] bool has_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is_expr() && v.op() == op) return true;
    for (Value a : v.args())
        if (has_op(a, op)) return true;
    return false;
}

// the first line of op in a trace, its nested lists searched (NIL: none)
[[maybe_unused]] Value find_line(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return Value();
    if (v.is_expr() && v.op() == op) return v;
    for (Value a : v.args())
        if (Value r = find_line(a, op); !r.nil()) return r;
    return Value();
}

[[maybe_unused]] Value last(Value trace) { return trace[trace.size() - 1]; }

const char* const kSel = "(sized 32 0xa035b1fe00000000000000000000000000000000000000000000000000000000)";

[[maybe_unused]] std::string with_sel(const char* a, const char* b) { return std::string(a) + kSel + b; }

}  // namespace

TEST_CASE("r5 call heads: the free word written by itself keeps its floor") {
    Fixture fx;
    // mstore(0x40, mload(0x40)) where the word is known: the value the read
    // gives is the word's bytes, SIZED(32, x) in a SIZED(32, ...) - one word,
    // the floor x: a pointer taken from the word is above it after
    const Value u = check_pass(
        "{(setmem (range 64 32) (add 160 (and 4064 (calldataload 4)))) (setmem (range 64 32) (sized 32 (mem (range 64 32)))) "
        "(setmem (range 0 32) (sized 32 (calldataload 36))) (setvar tmp1 (mem (range 64 32))) "
        "(setmem (range 64 32) (add 32 tmp1)) (setmem (range tmp1 32) (sized 32 7)) (return (mem (range 64 32)))}",
        S::cleanup_mems);
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r5 call heads: a word copied over the bytes it is read from keeps the constants that read none of them") {
    Fixture fx;
    // abi.encodeWithSignature's 4 bytes copied one word ahead into the call's
    // buffer: mem[p + 36] = mem[p + 32] (the selector, then the 28 bytes at p
    // + 36 the write overwrites) - the selector's 4 bytes are known after it
    mem::MemState st;
    st.write(V("(range (add 36 tmp1) 32)"), V("(data (sized 4 0x313ce567) (mem (range (add 36 tmp1) 28)))"));
    const auto r = st.read(V("(range (add 36 tmp1) 4)"));
    REQUIRE(r.has_value());
    CHECK(*r == V("(sized 4 0x313ce567)"));
    // what was read where the write is: not known
    CHECK(!st.read(V("(range (add 40 tmp1) 28)")).has_value());
    // zeroes kept would cut the read of the word they are in (12 zero bytes,
    // then the 20 bytes of an address read over them): only bytes not zero
    mem::MemState s2;
    s2.write(V("(range (add 36 tmp1) 32)"), V("(data (sized 12 0) (mem (range (add 36 tmp1) 20)))"));
    CHECK(!s2.read(V("(range (add 36 tmp1) 12)")).has_value());
    // a constant's bytes from its first not zero to its last
    mem::MemState s3;
    s3.write(V("(range (add 36 tmp1) 32)"), V("(data (sized 16 0xa9059cbb000000000000000000000000) (mem (range (add 36 tmp1) 16)))"));
    const auto r3 = s3.read(V("(range (add 36 tmp1) 4)"));
    REQUIRE(r3.has_value());
    CHECK(*r3 == V("(sized 4 0xa9059cbb)"));
    CHECK(!s3.read(V("(range (add 40 tmp1) 12)")).has_value());
    // in a trace: the call's function read back, the run the same
    const Value u = check_pass(
        "{(setvar tmp1 (and 4064 (calldataload 4))) (setmem (range (add 32 tmp1) 4) (sized 4 0x313ce567)) "
        "(setmem (range (add 36 tmp1) 32) (mem (range (add 32 tmp1) 32))) (setmem (range (add 40 tmp1) 32) (sized 32 0)) "
        "(staticcall 1 gas 0xdead (mem (range (add 36 tmp1) 4)) None) (return (mem (range (add 36 tmp1) 4)))}",
        S::cleanup_mems);
    const Value call = find_line(u, Op::STATICCALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(!has_op(call, Op::MEM), dump(call));
}

TEST_CASE("r5 call heads: where two paths meet, the bytes both wrote at the same place from a word stay known") {
    Fixture fx;
    // each branch allocates differently and writes the selector where the
    // free word points: after the join the word differs, the bytes where it
    // points don't
    const std::string text = with_sel(
        "{(if (calldataload 4) "
        "{(setmem (range 64 32) (add 160 (and 4064 (calldataload 36)))) (setmem (range (mem (range 64 32)) 32) ",
        with_sel(") (setmem (range (add 4 (mem (range 64 32))) 32) (sized 32 32))} "
                 "{(setmem (range 64 32) (add 192 (and 4064 (calldataload 68)))) (setmem (range (mem (range 64 32)) 32) ",
                 ") (setmem (range (add 4 (mem (range 64 32))) 32) (sized 32 32))}) "
                 "(call 1 gas 0xdead 0 (mem (range (mem (range 64 32)) 4)) (mem (range (add 4 (mem (range 64 32))) 32))) "
                 "(stop)}")
            .c_str());
    const Value t = V(text);
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    const Value call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(!has_op(call, Op::MEM), dump(call));
    // different bytes at the same place: neither's - those of a variable each
    // arm sets (r12)
    const Value v = S::cleanup_mems(V(with_sel(
        "{(if (calldataload 4) "
        "{(setmem (range 64 32) (add 160 (and 4064 (calldataload 36)))) (setmem (range (mem (range 64 32)) 32) ",
        ")} {(setmem (range 64 32) (add 192 (and 4064 (calldataload 68)))) "
        "(setmem (range (mem (range 64 32)) 32) (sized 32 7))}) "
        "(call 1 gas 0xdead 0 (mem (range (mem (range 64 32)) 4)) None) (stop)}")));
    const Value c2 = find_line(v, Op::CALL);
    REQUIRE(!c2.nil());
    CHECK_MESSAGE(!has_op(c2, Op::MEM), dump_trace(v));
    CHECK_MESSAGE(c2.has_flags(F_VAR), dump_trace(v));
}

TEST_CASE("r5 call heads: a call's input read with the conditions of its path") {
    Fixture fx;
    // a proxy's fallback: calldata copied to memory and sent on, the branch
    // of 4 bytes or more - the function and the arguments are calldata's
    const Value t = V(
        "{(if (lt calldatasize 4) {(stop)} {}) (setmem (range 0 calldatasize) (calldata_bytes 0 calldatasize)) "
        "(delegatecall 1 gas 0xdead (mem (range 0 4)) (mem (range 4 (add -4 calldatasize)))) (stop)}");
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    const Value call = find_line(u, Op::DELEGATECALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(!has_op(call, Op::MEM), dump(call));
    // and simplified: one part, the calldata whole
    const Value w = whole(t);
    const Value c2 = find_line(w, Op::DELEGATECALL);
    REQUIRE(!c2.nil());
    CHECK_MESSAGE(c2[3].is_none(), dump(c2));
    CHECK_MESSAGE(c2[4] == V("(calldata_bytes 0 calldatasize)"), dump(c2));
    // without the condition: what memory holds past calldata's end is read
    const Value v = S::cleanup_mems(
        V("{(setmem (range 0 calldatasize) (calldata_bytes 0 calldatasize)) "
          "(delegatecall 1 gas 0xdead (mem (range 0 4)) (mem (range 4 (add -4 calldatasize)))) (stop)}"));
    const Value c3 = find_line(v, Op::DELEGATECALL);
    REQUIRE(!c3.nil());
    CHECK(has_op(c3, Op::MEM));
}

TEST_CASE("r5 call heads: a call reads its input where another name for its pointer wrote it") {
    Fixture fx;
    // p = mload(0x40); two words written above the word (its floor, 160,
    // places them); q = mload(0x40) again: the same value - the selector
    // written at p + 84 is where the call reads it (q + 84)
    const std::string head =
        "{(if (calldataload 4) {(setmem (range 64 32) (sized 32 160))} {(setmem (range 64 32) (sized 32 192))}) "
        "(setvar tmp1 (mem (range 64 32))) ";
    const std::string sel = std::string(" (setvar tmp2 (mem (range 64 32))) (setmem (range 64 32) (add 84 tmp2)) "
                                        "(setmem (range (add 84 tmp1) 32) ") + kSel + ") ";
    const std::string tail = " (return (mem (range (add 32 tmp2) 52)))}";
    const Value t = V(head +
                      "(setmem (range (add 32 (mem (range 64 32))) 32) (sized 32 (calldataload 36))) "
                      "(setmem (range (add 52 (mem (range 64 32))) 32) (sized 32 (calldataload 68)))" +
                      sel +
                      "(staticcall 1 gas 0xdead None (mem (range (mem (range 64 32)) (add 88 tmp1 (mul -1 (mem (range 64 "
                      "32)))))))" +
                      tail);
    const Value u = whole(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    const Value call = find_line(u, Op::STATICCALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(!has_op(call, Op::MEM), dump(call));
    CHECK(call[3] == V("(sized 4 0xa035b1fe)"));
    // q stays q (no line sets it to p); the other lines read q and p as one
    // name too (r6 47, RN5: the memory pass's lines after q, not a call's
    // input alone) - the return's words found where they were written
    const Value m = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, m), dump_trace(t) << "\n->\n" << dump_trace(m));
    CHECK(dump(m).find("(setvar tmp2 tmp1)") == std::string::npos);
    CHECK_MESSAGE(!has_op(last(m), Op::MEM), dump_trace(m));
    // p set again between, or the word written between: q isn't p
    for (const char* mid : {"(setvar tmp1 (and 255 (calldataload 36)))", "(setmem (range 64 32) (add 32 tmp1))"}) {
        const Value n = V(head + mid + sel + "(staticcall 1 gas 0xdead None (mem (range (mem (range 64 32)) 4)))" + tail);
        const Value nu = whole(n);
        CHECK_MESSAGE(same_runs(n, nu), dump_trace(n) << "\n->\n" << dump_trace(nu));
        const Value c = find_line(nu, Op::STATICCALL);
        REQUIRE(!c.nil());
        CHECK_MESSAGE(c[3] != V("(sized 4 0xa035b1fe)"), dump(c));
    }
}

TEST_CASE("r5 call heads: a call's arguments cut where the callee reads its words") {
    Fixture fx;
    // transferFrom's data built by stores that overlap: 12 zero bytes, a word
    // moved up 96 bits, the low 20 bytes of the next - read as the words
    // caller, address, amount
    const Value u = check_pass(
        "{(call 1 gas 0xdead 0 (sized 4 0x23b872dd) (data (sized 12 0) (sized 32 (mul 0x1000000000000000000000000 caller)) "
        "(sized 20 address) (sized 32 (calldataload 4)))) (stop)}",
        whole);
    const Value call = find_line(u, Op::CALL);
    REQUIRE(!call.nil());
    CHECK_MESSAGE(call[5] == V("(data (sized 32 caller) (sized 32 address) (sized 32 (calldataload 4)))"), dump(call));
    // bytes of memory across a word aren't cut
    const Value v = whole(V("{(call 1 gas 0xdead 0 (sized 4 0x23b872dd) (data (sized 12 0) "
                            "(mem (range (calldataload 36) 32)) (sized 20 address))) (stop)}"));
    const Value c2 = find_line(v, Op::CALL);
    REQUIRE(!c2.nil());
    CHECK(has_op(c2[5], Op::MEM));
}
