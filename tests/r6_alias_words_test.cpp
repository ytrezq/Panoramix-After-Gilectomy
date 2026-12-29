// Round 6 (package 30): words of memory a name holds, and stores of what a
// place holds - forms the memory pass had lost since round 4 (the strict
// baselines' count regressions raw_revert, raw_log).
//
//  - A read of a part of a word a name holds (MemState::alias: the name was
//    set to the word, nothing changed either since) is that part of the
//    name: the low 3 bytes of the free pointer's word, mem[93 len 3], are
//    uint24(_1) where _1 = mload(0x40). A revert that bubbles a call's
//    failure up (returndatacopy(uint24(mload(0x40)), 0, returndatasize()),
//    revert(...) of the same place - Solady's SafeTransferLib after its
//    mstore(0x34, amount) cut the pointer's word) then reads the call's
//    return data: c00665's and c00974's `revert with memory from
//    uint24(_2184)` (478 such reverts in 13 review texts).
//  - A variable set to the value a word of memory is known to hold is that
//    word's name: a store of the slot the value read leaves the word the
//    variable, not unknown (c00646's borrow logging `mem[288]` after the
//    stores of the loan: `_8 = stor6[s].field_512` holds it).
//  - Where two paths meet, a word both hold in the same name is that name,
//    whichever value each knew (one stored the slot: the word is the name
//    there, the slot's read on the other).
//  - A store of what its place holds (`future_A = future_A`) changes no
//    bit of the storage: the words read from it stay known (Curve3pool's
//    stop_ramp_A logging `mem[320]`).
//  - The storage layout: a field of a word stored back as it is (a member
//    of a struct copied back, the others changed) is a variable written -
//    its name kept where the memory pass now sees the store write back the
//    field's own bits (c00808's `stor20_160 = stor20_160`, declared).
// Each memory pass is checked by running the trace before and after in the
// trace machine on random worlds.
#include <doctest/doctest.h>

#include <algorithm>
#include <functional>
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
#include "core/evmint.hpp"
#include "core/order.hpp"
#include "exec/machine.hpp"
#include "mem/memory.hpp"
#include "simplify/simplify.hpp"
#include "storage/storage.hpp"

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

// a random world: storage words from the slot, calldata of words, call answers
struct World final : exec::SimpleHost {
    explicit World(u64 seed) : seed_(seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        call_answer = exec::CallResult{(seed % 2) == 0, std::vector<u8>(seed % 5 == 0 ? 0 : 64, u8(seed))};
    }
    Word256 initial(const Word256& slot) override {
        u8 b[32];
        slot.to_be(b);
        u64 h = seed_;
        for (u8 x : b) h = mix(h ^ x);
        Word256 w{};
        w.limb[0] = h;
        w.limb[2] = mix(h);
        return w;
    }

private:
    u64 seed_;
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

// t and u (a function's traces) run the same on n worlds: their ends, their effects
bool same_runs(Value t, Value u, int n = 32) {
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

// the memory pass on the trace, checked by execution: what it made
Value mems(const char* text) {
    Value t = V(text);
    Vars vars(t);
    Value u = simplify::cleanup_mems(t);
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

bool mentions(Value e, Value x) {
    if (e == x) return true;
    if (!(e.is_expr() || e.is_list())) return false;
    for (Value a : e.args())
        if (mentions(a, x)) return true;
    return false;
}

// the last line reads, for the word, the value the slot had right before a
// store of it: a variable the line before the store sets to the slot -
// neither the memory nor the slot as the store left it
bool reads_value_before_store(Value t, Value slot) {
    const Value r = last(t);
    if (r.nil() || has_op(r, Op::MEM) || mentions(r, slot)) return false;
    for (u32 i = 0; i + 1 < t.size(); ++i)
        if (t[i].is(Op::SETVAR, 2) && t[i][1] == slot && t[i + 1].is(Op::STORE) && mentions(r, t[i][0])) return true;
    return false;
}

std::string D(std::optional<Value> v) { return v ? dump(*v) : std::string("unknown"); }
Value S(i64 x) { return Value::small(x); }
Value R(i64 at, i64 n) { return mem::make_range(S(at), S(n)); }

}  // namespace

TEST_CASE("r6 alias words: a part of a word a name holds is that part of the name (MemState)") {
    Fixture fx;
    using mem::MemState;
    const Value rds = V("(returndatasize 1)");
    const Value rdata = V("(returndata_bytes 1 0 (returndatasize 1))");
    {
        // mstore(0x34, amount) cuts the pointer's word, then _1 = mload(0x40)
        // and the call's failure copied at uint24 of it - which the memory
        // pass reads as the low 3 bytes of the word, mem[93 len 3]: the copy
        // may overwrite them, they are uint24(_1); the revert's read finds
        // the copy there
        MemState st;
        st.write(R(52, 32), V("tmp2"));
        st.alias(V("tmp1"), V("(mem (range 64 32))"));
        st.write(mem::make_range(V("(mem (range 93 3))"), rds), rdata);
        CHECK(D(st.read(mem::make_range(V("(mask_shl 24 0 0 tmp1)"), rds))) == dump(rdata));
    }
    {
        // a part of the word copied elsewhere, then the word written: the
        // copy is those bytes of the name (bytes, where the copy is bytes)
        MemState st;
        st.alias(V("tmp1"), V("(mem (range 64 32))"));
        st.write(R(200, 8), V("(mem (range 70 8))"));
        st.write(R(64, 32), V("tmp5"));
        CHECK(D(st.read(R(200, 8))) == dump(mem::sized(8, alg::mask(64, 144, -144, V("tmp1")))));
    }
    {
        // not a read past the word the name holds (bytes 94..98 of 64..96),
        // nor one from before it (60..68): the write takes them
        MemState st;
        st.alias(V("tmp1"), V("(mem (range 64 32))"));
        st.write(R(200, 4), V("(mem (range 94 4))"));
        st.write(R(300, 8), V("(mem (range 60 8))"));
        st.write(R(64, 32), V("tmp5"));
        CHECK(!st.read(R(200, 4)));
        CHECK(!st.read(R(300, 8)));
    }
}

TEST_CASE("r6 alias words: a revert of a call's failure copied at a part of the pointer's word reads the call's data") {
    Fixture fx;
    // Solady's safeTransfer: the amount stored over the pointer's word, the
    // call, then on failure returndatacopy(uint24(mload(0x40)), 0, rds) and
    // a revert of it - the copy's place read again (memory pass) as the low
    // bytes of the word, the revert's still as uint24 of the variable
    const Value u = mems(
        "{(setmem (range 52 32) (sized 32 (calldataload 4)))"
        " (call 1 gas 0xdead 0 None None)"
        " (setvar tmp1 (mem (range 64 32)))"
        " (setmem (range (mask_shl 24 0 0 (mem (range 64 32))) (returndatasize 1)) (returndata_bytes 1 0 (returndatasize 1)))"
        " (revert (mem (range (mask_shl 24 0 0 tmp1) (returndatasize 1))))}");
    const Value r = last(u);
    REQUIRE(r.is(Op::REVERT));
    CHECK_MESSAGE(!has_op(r, Op::MEM), dump_trace(u));
    CHECK_MESSAGE(has_op(r, Op::RETURNDATA_BYTES), dump_trace(u));
}

TEST_CASE("r6 alias words: a variable set to the value a word holds is the word past a store of its slot") {
    Fixture fx;
    // mem[288] = stor[k], then _8 = stor[k] (the read resolved by a round
    // before), a store that may be k: the log's word is _8
    Value u = mems(
        "{(setmem (range 288 32) (storage 256 0 (sha3 (sized 32 caller) (sized 32 6))))"
        " (setvar tmp1 (storage 256 0 (sha3 (sized 32 caller) (sized 32 6))))"
        " (store 256 0 (calldataload 4) (calldataload 36))"
        " (return (data (sized 32 tmp1) (mem (range 288 32))))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // ... not where the word is written again, nor where the variable is set again
    u = mems(
        "{(setmem (range 288 32) (storage 256 0 7)) (setvar tmp1 (storage 256 0 7))"
        " (setmem (range 288 32) (sized 32 (calldataload 68))) (store 256 0 (calldataload 4) 1)"
        " (return (data (sized 32 tmp1) (mem (range 288 32))))}");
    CHECK_MESSAGE(has_op(last(u), Op::CALLDATALOAD), dump_trace(u));
    u = mems(
        "{(setmem (range 288 32) (storage 256 0 7)) (setvar tmp1 (storage 256 0 7))"
        " (setvar tmp1 (calldataload 100)) (store 256 0 (calldataload 4) 1)"
        " (return (data (sized 32 tmp1) (mem (range 288 32))))}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r6 alias words: where paths meet, a word both hold in one name is that name") {
    Fixture fx;
    // mem[160] = stor[5] read into tmp1; one branch stores slot 5 (the word
    // is tmp1 there), the other doesn't (still stor[5], which is tmp1): tmp1
    // after the join
    Value u = mems(
        "{(setmem (range 160 32) (storage 256 0 5)) (setvar tmp1 (mem (range 160 32)))"
        " (if (lt (calldataload 4) 100) {(store 256 0 5 (add 1 tmp1))} {(log0 None)})"
        " (return (data (sized 32 tmp1) (mem (range 160 32))))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // ... where a branch writes the word, a variable of its own (r12), set at
    // the end of each: never tmp1 past the join
    u = mems(
        "{(setmem (range 160 32) (storage 256 0 5)) (setvar tmp1 (mem (range 160 32)))"
        " (if (lt (calldataload 4) 100) {(store 256 0 5 (add 1 tmp1))} {(setmem (range 160 32) (sized 32 (calldataload 36)))})"
        " (return (data (sized 32 tmp1) (mem (range 160 32))))}");
    CHECK_MESSAGE(last(u) == V("(return (data (sized 32 tmp1) (sized 32 tmp2)))"), dump_trace(u));
}

TEST_CASE("r6 alias words: a store of what its place holds changes no word read from the storage") {
    Fixture fx;
    // Curve3pool's stop_ramp_A: mem[320] = future_A, future_A = future_A, log mem[320]
    Value u = mems("{(setmem (range 320 32) (storage 256 0 5)) (store 256 0 5 (storage 256 0 5)) (return (mem (range 320 32)))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // a field stored back as it is: the other fields read stay
    u = mems("{(setmem (range 320 32) (storage 32 160 5)) (store 32 160 5 (storage 32 160 5)) (return (mem (range 320 32)))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // ... but a store of another value of the slot, or of the place's value
    // elsewhere, changes it: the word is the slot's value from before the
    // store, a variable set to it right before - not the slot read past it
    u = mems("{(setmem (range 320 32) (storage 256 0 5)) (store 256 0 5 (storage 256 0 6)) (return (mem (range 320 32)))}");
    CHECK_MESSAGE(reads_value_before_store(u, V("(storage 256 0 5)")), dump_trace(u));
    u = mems("{(setmem (range 320 32) (storage 256 0 5)) (store 128 0 5 (storage 128 128 5)) (return (mem (range 320 32)))}");
    CHECK_MESSAGE(reads_value_before_store(u, V("(storage 256 0 5)")), dump_trace(u));
}

TEST_CASE("r6 alias words: a field of a word stored back as it is is a variable of the layout") {
    Fixture fx;
    // struct at slot 20: a uint32 at 96 written with a value, a uint32 at
    // 160 read and stored back as it is (a struct copied back), the word
    // also stored back whole: the field at 160 is a variable; the whole
    // word's store is no write (it would make one uint256 of the slot)
    std::vector<FunctionInfo> fns;
    auto fn = [&](u32 sel, Value trace) {
        FunctionInfo f;
        f.kind = FunctionInfo::Kind::Selector;
        f.selector = sel;
        f.entry.selector = sel;
        f.trace = trace;
        fns.push_back(f);
    };
    fn(0x01010101, mk_trace({mk(Op::STORE, S(256), S(0), S(20), V("(storage 256 0 20)")),
                             mk(Op::STORE, S(32), S(96), S(20), V("(mask_shl 32 0 0 (calldataload 4))")),
                             mk(Op::STORE, S(32), S(160), S(20), V("(storage 32 160 20)")), mk(Op::STOP)}));
    fn(0x02020202, mk_trace({mk(Op::RETURN, mk(Op::DATA, mk(Op::SIZED, S(32), V("(storage 32 96 20)")),
                                               mk(Op::SIZED, S(32), V("(storage 32 160 20)"))))}));
    ContractShared shared;
    std::vector<FunctionInfo> internals;
    const auto layout = storage::analyse(fns, internals, shared);
    REQUIRE(layout);
    const StorageVar* v96 = nullptr;
    const StorageVar* v160 = nullptr;
    for (const StorageVar& v : layout->vars) {
        if (v.slot == Word256::of(20) && v.off == 96) v96 = &v;
        if (v.slot == Word256::of(20) && v.off == 160) v160 = &v;
    }
    REQUIRE(v96);
    REQUIRE(v160);
    CHECK(layout->types[v160->type].width == 32);
}

TEST_CASE("r6 path conditions: a loop's writes decided with the conditions of the path it doesn't change") {
    Fixture fx;
    // UniswapV2Router's amounts: path.length n checked (2 <= n <= 255 here),
    // amounts[0] written at 32 * n + 192; a loop writes at 64 * n + 160 each
    // iteration: past amounts[0] because n >= 2, a condition of the path
    // that no iteration changes - true at every line of the loop
    const char* head =
        "{(if (lt (calldataload 4) 2) {(revert None)} {}) (if (gt (calldataload 4) 255) {(revert None)} {})"
        " (setmem (range (add 192 (mul 32 (calldataload 4))) 32) (sized 32 (calldataload 36)))";
    const char* head0 =
        "{(if (gt (calldataload 4) 255) {(revert None)} {})"
        " (setmem (range (add 192 (mul 32 (calldataload 4))) 32) (sized 32 (calldataload 36)))";
    const char* ret = " (return (mem (range (add 192 (mul 32 (calldataload 4))) 32)))}";
    const std::string loop = " (while (lt loop0 3) {(setmem (range (add 160 (mul 64 (calldataload 4))) 32) (sized 32 loop0))"
                             " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})";
    Value u = mems((head + loop + ret).c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // ... not without the check n >= 2 (n = 0 or 1: the loop's write meets amounts[0])
    u = mems((head0 + loop + ret).c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // ... with one read from memory the loop writes: what the word held at the
    // check is a word of the calldata's (r12), that no iteration changes
    u = mems("{(setmem (range 0 32) (sized 32 (mask_shl 8 0 0 (calldataload 4))))"
             " (if (lt (mem (range 0 32)) 2) {(revert None)} {})"
             " (setmem (range (add 192 (mul 32 (mem (range 0 32)))) 32) (sized 32 (calldataload 36)))"
             " (while (lt loop0 3) {(setmem (range 0 32) (sized 32 loop0))"
             " (setmem (range (add 160 (mul 64 (mask_shl 8 0 0 (calldataload 4)))) 32) (sized 32 loop0))"
             " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
             " (return (mem (range (add 192 (mul 32 (mask_shl 8 0 0 (calldataload 4)))) 32)))}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // ... nor with a condition the loop changes (n read from the storage it writes)
    u = mems("{(if (lt (storage 8 0 1) 2) {(revert None)} {})"
             " (setmem (range (add 192 (mul 32 (storage 8 0 1))) 32) (sized 32 (calldataload 36)))"
             " (while (lt loop0 3) {(store 8 0 1 loop0)"
             " (setmem (range (add 160 (mul 64 (storage 8 0 1))) 32) (sized 32 loop0))"
             " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
             " (return (mem (range (add 192 (mul 32 (storage 8 0 1))) 32)))}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r6 path conditions: a loop's copy of a call's data of a bounded length is not a write anywhere") {
    Fixture fx;
    // each iteration copies min(96, return_data.size) bytes of its call at
    // 1000: at most 96 bytes there, the word at 320 stays
    const char* head = "{(setmem (range 320 32) (sized 32 (calldataload 36)))";
    const char* ret = " (return (mem (range 320 32)))}";
    auto loop = [](const char* len) {
        return std::string(" (while (lt loop0 3) {(call 3 gas 0xdead 0 None None)"
                           " (setmem (range 1000 ") + len + ") (returndata_bytes 3 0 " + len + "))"
                           " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})";
    };
    Value u = mems((head + loop("(min 96 (returndatasize 3))") + ret).c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // ... a copy at 300: it may meet the word
    u = mems((std::string(head) + " (while (lt loop0 3) {(call 3 gas 0xdead 0 None None)"
              " (setmem (range 300 (min 96 (returndatasize 3))) (returndata_bytes 3 0 (min 96 (returndatasize 3))))"
              " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})" + ret).c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
    // ... a length with no bound: anywhere for the loop's summary - but
    // (round 8) the walk of its body verifies that the word at 320 stays
    // (the copy starts at 1000: verified_head)
    u = mems((head + loop("(returndatasize 3)") + ret).c_str());
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // ... and a copy of no bound that starts below the word may meet it
    u = mems((std::string(head) + " (while (lt loop0 3) {(call 3 gas 0xdead 0 None None)"
              " (setmem (range 300 (returndatasize 3)) (returndata_bytes 3 0 (returndatasize 3)))"
              " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})" + ret).c_str());
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}
