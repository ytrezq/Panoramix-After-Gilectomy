// Round 5, package 05: small memory forms the review of tranche 2 found
// (corpus/review/t02), each checked by execution in lot 11's trace machine.
//
//  - Of the ABI readings of a data with heads of several sizes, the one
//    whose offsets are all the others' (c00627's flashLoan arguments, its
//    token an address word: a head of 4 words and 3 tails, not of 6 or 8).
//  - A word of memory written with a value that reads storage stays known
//    past a store of another slot (cleanup_mems forgot every such word at any
//    store): c00627's and c00632's flash loan token `mem[p + 44 len 20]` two
//    lines after `mem[p + 32] = address(storA170)`, c00700's one SHA3
//    printed as two (its third word written from stor14, read back after the
//    stores of the struct at stor7[id]); and a word read into a variable is
//    that variable past a store of its value's slot (StableDebtToken's
//    `_81 = mem[352]`).
//  - A word of a call's return data that got a variable (read after another
//    call) is that variable wherever it is read after its call (c00971:
//    `_1 = ext_call.return_data[0]` then `mem[p] = ext_call.return_data[0]`).
//  - A loop the induction proves runs a few times and whose body only
//    copies elements of memory the lines before it wrote is unrolled
//    (c00826's literal arrays copied to the storage element by element,
//    c00626's two addresses copied into a call's arguments, a cleanup mask
//    on each element).
//  - Where two paths meet, the constant bytes at constant places that both
//    know alike though one cut their word (c00705's zeroes after Solady's
//    address).
//  - The variables live at a loop's head: those an iteration reads before it
//    sets them (c00753's inner copy counter set after the inner loop, dead).
//  - A loop condition's hashes no iteration changes named before the loop
//    (c00938's tail clear, its slot a mapping's: the hash no longer a
//    variable of the code's once the copy before it is unrolled).
#include <doctest/doctest.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "core/order.hpp"
#include "algebra/ranges.hpp"
#include "exec/machine.hpp"
#include "loops/loops.hpp"
#include "output/output.hpp"
#include "simplify/effects.hpp"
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
bool same_runs(Value t, Value u, FunctionInfo::Kind kind = FunctionInfo::Kind::Selector, int n = 32) {
    FunctionInfo fn;
    fn.kind = kind;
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

// the trace's variables installed in the algebra, as lot 7's simplify_trace
// does (the loop rewrites' inductions read them)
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

// the pass on the trace, checked by execution: what it made
[[maybe_unused]] Value checked(const char* text, Value (*pass)(Value)) {
    Value t = V(text);
    Vars vars(t);
    Value u = pass(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

[[maybe_unused]] bool has_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is_expr() && v.op() == op) return true;
    for (Value a : v.args())
        if (has_op(a, op)) return true;
    return false;
}

// the last line of a trace (its RETURN here) reads memory
[[maybe_unused]] bool last_reads_memory(Value t) { return t.is_list() && t.size() > 0 && has_op(t[t.size() - 1], Op::MEM); }

// e is x or holds it
[[maybe_unused]] bool mentions_value(Value e, Value x) {
    if (e == x) return true;
    if (!(e.is_expr() || e.is_list())) return false;
    for (Value a : e.args())
        if (mentions_value(a, x)) return true;
    return false;
}

// the last line reads, for the word, the value the slot had right before a
// store of it: a variable (not `but`) the line before that store sets to
// the slot - neither the memory nor the slot as the store left it
// (line: the op of that line - a STORE, or a line that may write the slot,
// a call, a range of slots)
[[maybe_unused]] bool reads_value_before_store(Value t, Value slot, Value but = Value(), Op line = Op::STORE) {
    if (!t.is_list() || t.size() < 2) return false;
    const Value r = t[t.size() - 1];
    if (has_op(r, Op::MEM) || mentions_value(r, slot)) return false;
    for (u32 i = 0; i + 1 < t.size(); ++i)
        if (t[i].is(Op::SETVAR, 2) && t[i][1] == slot && t[i + 1].is(line) && t[i][0] != but &&
            mentions_value(r, t[i][0]))
            return true;
    return false;
}

[[maybe_unused]] Value mems(Value t) { return simplify::cleanup_mems(t); }
[[maybe_unused]] Value setmems(Value t) { return loops::loops_to_setmems(t); }
[[maybe_unused]] Value whole(Value t) { return simplify::simplify_trace(t); }

}  // namespace

TEST_CASE("r5 memory: a store keeps the memory words that read other slots") {
    Fixture f;
    // the word written from slot 5 read back past a store of slot 3: what was written
    Value u = checked("{(setmem (range 256 32) (storage 256 0 5)) (store 256 0 3 1) (return (mem (range 256 32)))}", mems);
    CHECK_FALSE(last_reads_memory(u));
    // a 20-byte read of it (an address's cleanup), past a store of a mapping's slot
    u = checked("{(setmem (range 256 32) (mask_shl 160 0 0 (storage 256 0 5))) (store 256 0 (sha3 (sized 32 caller) (sized 32 2)) 1)"
                " (return (data (sized 12 0) (mem (range 268 20))))}",
                mems);
    CHECK_FALSE(last_reads_memory(u));
    // a field of the slot the word didn't read
    u = checked("{(setmem (range 256 32) (storage 8 8 5)) (store 8 0 5 1) (return (mem (range 256 32)))}", mems);
    CHECK_FALSE(last_reads_memory(u));
    // ... but not past a store of what the word read: the slot, a field of
    // its bits (surely written: the word is the slot's value from before
    // the store, a variable set to it right before - never the slot read
    // past the store), a slot computed (it may be any: unknown)
    u = checked("{(setmem (range 256 32) (storage 256 0 5)) (store 256 0 5 1) (return (mem (range 256 32)))}", mems);
    CHECK(reads_value_before_store(u, V("(storage 256 0 5)")));
    u = checked("{(setmem (range 256 32) (storage 256 0 5)) (store 8 16 5 1) (return (mem (range 256 32)))}", mems);
    CHECK(reads_value_before_store(u, V("(storage 256 0 5)")));
    u = checked("{(setmem (range 256 32) (storage 256 0 5)) (store 256 0 (calldataload 4) 1) (return (mem (range 256 32)))}",
                mems);
    CHECK(last_reads_memory(u));
    // (a call writes the storage anywhere: the word is the slot's value from
    // before it - r6 44, a line that may write any slot gets the snapshot a
    // store of the slot gets, a variable set right before it)
    u = checked("{(setmem (range 256 32) (storage 256 0 5)) (call 1 (gas 1) caller 0 None None) (return (mem (range 256 32)))}",
                mems);
    CHECK(reads_value_before_store(u, V("(storage 256 0 5)"), Value(), Op::CALL));
    // a loop's stores: the slots it writes, any iteration's
    u = checked("{(setmem (range 256 32) (storage 256 0 5))"
                " (while (lt loop0 3) {(store 256 0 (add (sha3 (sized 32 7)) loop0) loop0) (log0 None)"
                " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
                " (return (mem (range 256 32)))}",
                mems);
    CHECK_FALSE(last_reads_memory(u));
    u = checked("{(setmem (range 256 32) (storage 256 0 5))"
                " (while (lt loop0 3) {(store 256 0 (add 4 loop0) loop0) (log0 None)"
                " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
                " (return (mem (range 256 32)))}",
                mems);
    // (r12: the slot's value from before the loop, as past a call)
    CHECK(reads_value_before_store(u, V("(storage 256 0 5)"), Value(), Op::WHILE));
    // the words of a range of slots from a hash's on (a string's): no small
    // slot among them (effects.hpp's storage_may_alias)
    u = checked("{(setmem (range 256 32) (storage 256 0 5)) (store_range (sha3 (sized 32 9)) (mask_shl 4 0 0 (calldataload 4))"
                " 0) (return (mem (range 256 32)))}",
                mems);
    CHECK_FALSE(last_reads_memory(u));
    // ... from a slot not a hash: maybe the one the word read (r6 44: the
    // slot's value from before the line, as past a call)
    u = checked("{(setmem (range 256 32) (storage 256 0 5)) (store_range 3 (mask_shl 4 0 0 (calldataload 4)) 0)"
                " (return (mem (range 256 32)))}",
                mems);
    CHECK(reads_value_before_store(u, V("(storage 256 0 5)"), Value(), Op::STORE_RANGE));
    // (the effect summaries say so to every pass: a range of a hash's slots
    // meets no small slot, but the hash's own and the slots after it may)
    CHECK_FALSE(simplify::affects(V("(store_range (sha3 (sized 32 9)) (calldataload 4) 0)"), V("(storage 256 0 5)")));
    CHECK(simplify::affects(V("(store_range (sha3 (sized 32 9)) (calldataload 4) 0)"),
                            V("(storage 256 0 (add 3 (sha3 (sized 32 9))))")));
    CHECK(simplify::affects(V("(store_range 3 (calldataload 4) 0)"), V("(storage 256 0 5)")));
    // c00700: one hash, its third word written from the storage, read back
    // past the stores of the struct its value keys: the same SHA3 twice
    u = checked("{(setmem (range 212 32) (storage 32 32 14)) (setmem (range 0 32) (sha3 (sized 32 caller) (mem (range 212 4))))"
                " (store 96 0 (sha3 (mem (range 0 32)) (sized 32 7)) 0) (store 256 0 18 (storage 256 0 18))"
                " (return (data (sized 32 (sha3 (sized 32 caller) (mem (range 212 4)))) (mem (range 0 32))))}",
                mems);
    CHECK_FALSE(last_reads_memory(u));
    // a word known read into a variable, then the slot its value read
    // stored: the word is still what the variable holds (StableDebtToken's
    // `_81 = mem[352]`, the word written from stor63, stor63 written, then
    // mem[352] logged)
    u = checked("{(setmem (range 352 32) (storage 256 0 63)) (setvar tmp1 (mem (range 352 32))) (store 256 0 63 (add 1 tmp1))"
                " (return (mem (range 352 32)))}",
                mems);
    CHECK_FALSE(last_reads_memory(u));
    // ... not once the word is written again (a value the variable doesn't
    // hold): past the second store, the word is the slot as the first left
    // it, a variable other than tmp1 set right before the second
    u = checked("{(setmem (range 352 32) (storage 256 0 63)) (setvar tmp1 (mem (range 352 32))) (store 256 0 63 (add 1 tmp1))"
                " (setmem (range 352 32) (storage 256 0 63)) (store 256 0 63 2) (return (data (sized 32 tmp1) (mem (range 352"
                " 32))))}",
                mems);
    CHECK(reads_value_before_store(u, V("(storage 256 0 63)"), V("tmp1")));
}

TEST_CASE("r5 memory: of the ABI readings of several head sizes, the one with every offset of the others") {
    Fixture f;
    // c00627's flashLoan(recipient, tokens, amounts, userData), the token an
    // address word now that its memory is known: a head of 4 words and 3
    // tails - also a head of 6 words (128 a word pointing into it) and 2
    // tails, or of 8 and 1: the reading of 4, whose offsets are all of theirs
    Value u = checked("{(return (data (sized 32 caller) (sized 32 128) (sized 32 192) (sized 32 256) (sized 32 1) (sized 32"
                      " (mask_shl 160 0 0 (calldataload 4))) (sized 32 1) (sized 32 (calldataload 36)) (sized 32 32) (sized 32"
                      " 0)))}",
                      simplify::postprocess_exps);
    REQUIRE(u[0][0].is(Op::DATA));
    CHECK(u[0][0].size() == 4);
    CHECK(u[0][0][1].is(Op::ARR));
    CHECK(u[0][0][2].is(Op::ARR));
    CHECK(u[0][0][3].is(Op::ARR));
    // two readings neither of which has the other's offsets: as it is
    u = checked("{(return (data (sized 32 caller) (sized 32 64) (sized 32 128) (sized 32 1) (sized 32 2) (sized 32 3) (sized"
                " 32 4)))}",
                simplify::postprocess_exps);
    CHECK_FALSE(has_op(u, Op::ARR));
}

TEST_CASE("r5 memory: the bytes both paths know alike, one of them having cut their word") {
    Fixture f;
    // c00705 (Solady's safeTransfer, mstore(0x34, 0)): zeroes written at
    // [52, 84), over the top 20 bytes of the word at 64; one path writes the
    // word at 32 again (a mapping's slot hashed): [64, 84) zero on both, the
    // word at 64 read after the join is what both say
    Value u = checked("{(setmem (range 64 32) (add 160 (mask_shl 8 0 0 (calldataload 4)))) (setmem (range 52 32) 0)"
                      " (if (mask_shl 1 0 0 (calldataload 36)) {(setmem (range 32 32) 1)} {})"
                      " (return (mem (range 64 32)))}",
                      mems);
    CHECK_FALSE(last_reads_memory(u));
    // ... where they differ, a variable each path sets to its own (r12:
    // join_const_names)
    const auto set_twice = [](Value t) { return t[0].is(Op::IF, 3) && has_op(t[0][1], Op::SETVAR) && has_op(t[0][2], Op::SETVAR); };
    u = checked("{(setmem (range 64 32) (add 160 (mask_shl 8 0 0 (calldataload 4)))) (setmem (range 52 32) 0)"
                " (if (mask_shl 1 0 0 (calldataload 36)) {(setmem (range 32 32) 1) (setmem (range 70 1) 9)} {})"
                " (return (mem (range 64 32)))}",
                mems);
    CHECK_FALSE(last_reads_memory(u));
    CHECK(set_twice(u));
    // ... the bytes of a value too, a word known in part
    u = checked("{(setmem (range 64 32) (calldataload 4)) (if (mask_shl 1 0 0 (calldataload 36)) {(setmem (range 50 20) 0)} {})"
                " (return (mem (range 70 26)))}",
                mems);
    CHECK_FALSE(last_reads_memory(u));
    CHECK(set_twice(u));
}

TEST_CASE("r5 memory: a loop of a few iterations that only writes, unrolled") {
    Fixture f;
    // c00826: a literal array of three addresses written word by word, then
    // copied to the storage element by element (each word masked to its 20
    // bytes): three stores of the constants
    const char* literal =
        "{(setmem (range 128 32) 4369) (setmem (range 160 32) 8738) (setmem (range 192 32) 13107)"
        " (while (lt loop0 224) {(store 160 0 (add 7 loop1) (mem (range (add 12 loop0) 20)))"
        " (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 128)"
        " (setvar loop1 0)})"
        " (stop)}";
    Value u = checked(literal, setmems);
    CHECK_FALSE(has_op(u, Op::WHILE));
    u = checked(literal, whole);
    CHECK_FALSE(has_op(u, Op::WHILE));
    CHECK_FALSE(has_op(u, Op::MEM));
    // c00626: two words copied into a call's arguments, each masked
    u = checked("{(setmem (range 128 32) (storage 256 0 3)) (setmem (range 160 32) (storage 256 0 4))"
                " (while (lt loop0 2) {(setmem (range (add 512 (mul 32 loop0)) 32) (mask_shl 160 0 0 (mem (range (add 128"
                " (mul 32 loop0)) 32))))"
                " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
                " (call 1 (gas 1) caller 0 (sized 4 0x12345678) (mem (range 512 64))) (stop)}",
                whole);
    CHECK_FALSE(has_op(u, Op::WHILE));
    CHECK_FALSE(has_op(u, Op::MEM));
    // the iterations of a loop whose trips the induction proves: 2 (from a
    // start of the calldata's), its elements read where the words were written
    const char* two_words = "{(setmem (range 128 32) (calldataload 36)) (setmem (range 160 32) (calldataload 68))";
    u = checked((std::string(two_words) +
                 " (while (lt loop0 (add 2 (mask_shl 8 0 0 (calldataload 4)))) {(setmem (range (add 384 loop1) 32)"
                 " (mask_shl 160 0 0 (mem (range loop1 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0)) (setvar loop1"
                 " (add 32 loop1))})} loopid1 {(setvar loop0 (mask_shl 8 0 0 (calldataload 4))) (setvar loop1 128)})"
                 " (return (mem (range 512 64)))}")
                    .c_str(),
                setmems);
    CHECK_FALSE(has_op(u, Op::WHILE));
    // kept: a body that does more than write, trips the induction doesn't
    // prove a number, a value not an element of memory (a computation)
    // (r12) one line, the words read each as an address (WORDS), where the
    // iterations are more than kMaxUnrolledTrips, or their elements nothing
    // knows (memory not written before the loop)
    std::string nine = "{";
    for (int k = 0; k < 9; ++k) nine += "(setmem (range " + std::to_string(128 + 32 * k) + " 32) " + std::to_string(k + 1) + ") ";
    u = checked((nine + "(while (lt loop0 9) {(setmem (range (add 640 (mul 32 loop0)) 32) (mask_shl 160 0 0 (mem (range"
                        " (add 128 (mul 32 loop0)) 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar"
                        " loop0 0)}) (return (mem (range 640 288)))}")
                    .c_str(),
                setmems);
    CHECK_FALSE(has_op(u, Op::WHILE));
    CHECK(has_op(u, Op::WORDS));
    const char* three_words = "{(setmem (range 128 32) 4369) (setmem (range 160 32) 8738) (setmem (range 192 32) 13107)";
    u = checked((std::string(three_words) +
                 " (while (lt loop0 224) {(store 160 0 (add 7 loop1) (mem (range (add 12 loop0) 20))) (log0 None)"
                 " (continue loopid1 {(setvar loop0 (add 32 loop0)) (setvar loop1 (add 1 loop1))})} loopid1 {(setvar loop0 128)"
                 " (setvar loop1 0)}) (stop)}")
                    .c_str(),
                setmems);
    CHECK(has_op(u, Op::WHILE));
    u = checked((std::string(three_words) +
                 " (while (lt loop0 (mask_shl 8 0 0 (calldataload 4))) {(store 160 0 (add 7 loop0) (mem (range (add 140"
                 " (mul 32 loop0)) 20))) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (stop)}")
                    .c_str(),
                setmems);
    CHECK(has_op(u, Op::WHILE));
    u = checked("{(while (lt loop0 2) {(setmem (range (add 512 (mul 32 loop0)) 32) (sized 32 (add 1 loop0)))"
                " (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (return (mem (range 512 64)))}",
                setmems);
    CHECK(has_op(u, Op::WHILE));
    u = checked("{(while (lt loop0 2) {(setmem (range (add 512 (mul 32 loop0)) 32) (mask_shl 160 0 0 (mem (range (add 128"
                " (mul 32 loop0)) 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
                " (return (mem (range 512 64)))}",
                setmems);
    CHECK_FALSE(has_op(u, Op::WHILE));
    CHECK(has_op(u, Op::WORDS));
}

TEST_CASE("r12 memory: a few bytes of the calldata, of a call's results copied one by one") {
    Fixture f;
    // c00825: the four bytes of a selector, one at a time (a copy the memory
    // pass read where it was made: no element of memory any more)
    const auto loop = [](const std::string& trips, const std::string& value) {
        return "{(while (lt loop0 " + trips + ") {(setmem (range (add 512 loop0) 1) " + value +
               ") (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)}) (return (mem (range 512 4)))}";
    };
    for (const char* value : {"(calldata_bytes (add 36 loop0) 1)", "(sized 1 (mask_shl 8 248 -248 (calldataload (add 36 loop0))))"}) {
        const Value u = checked(loop("4", value).c_str(), setmems);
        CHECK_MESSAGE(!has_op(u, Op::WHILE), value);
    }
    // kept: more bytes than kMaxUnrolledTrips, a computed one
    CHECK(has_op(checked(loop("9", "(sized 1 (mask_shl 8 248 -248 (calldataload (add 36 loop0))))").c_str(), setmems), Op::WHILE));
    CHECK(has_op(checked(loop("4", "(sized 1 (add 7 loop0))").c_str(), setmems), Op::WHILE));
}

TEST_CASE("r5 memory: a few-iterations copy reads what the lines before its branch wrote, and what the dispatcher wrote") {
    Fixture f;
    // c00626 (claimAllRewards' arguments): the constants are written before a test (`if not ext_call.success: revert`)
    // whose other side holds the copy loop - the writes before the test are the writes where the loop starts
    const char* branch =
        "{(setmem (range 128 32) (storage 256 0 3)) (setmem (range 160 32) (storage 256 0 4))"
        " (if (calldataload 4) {(stop)} {(while (lt loop0 2) {(setmem (range (add 512 (mul 32 loop0)) 32) (mask_shl 160 0 0"
        " (mem (range (add 128 (mul 32 loop0)) 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar"
        " loop0 0)}) (call 1 (gas 1) caller 0 (sized 4 0x12345678) (mem (range 512 64))) (stop)})}";
    Value u = checked(branch, whole);
    CHECK_FALSE(has_op(u, Op::WHILE));
    CHECK_FALSE(has_op(u, Op::MEM));
    // ... not past a line that writes memory it can't place (a call's output):
    // the copy of the words in memory, whatever they are (r12)
    u = checked("{(setmem (range 128 32) (storage 256 0 3)) (setmem (range 160 32) (storage 256 0 4))"
                " (if (calldataload 4) {(stop)} {(call 1 (gas 1) caller 0 None (mem (range 0 4))) (setmem (range (mem (range 0 32)) 32) 7)"
                " (while (lt loop0 2) {(setmem (range (add 512 (mul 32 loop0)) 32) (mask_shl 160 0 0 (mem (range (add 128"
                " (mul 32 loop0)) 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
                " (return (mem (range 512 64)))})}",
                setmems);
    CHECK_FALSE(has_op(u, Op::WHILE));
    CHECK(has_op(u, Op::WORDS));
    // the free pointer's bumps: the elements were written at the pointer read from mem[64], and mem[64] written
    // again after them - they stay what they were only where mem[64] is known to be past them, which the dispatcher's
    // `mem[64] = 128` says (it runs before the function's lines, which don't hold it)
    const char* pointer =
        "{(setvar tmp1 (mem (range 64 32))) (setmem (range 64 32) (add 96 tmp1))"
        " (setmem (range (add 32 tmp1) 32) (storage 256 0 3)) (setmem (range (add 64 tmp1) 32) (storage 256 0 4))"
        " (setmem (range 64 32) (add 160 tmp1))"
        " (while (lt loop0 2) {(setmem (range (add 192 tmp1 (mul 32 loop0)) 32) (mask_shl 160 0 0 (mem (range (add 32 tmp1"
        " (mul 32 loop0)) 32)))) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
        " (call 1 (gas 1) caller 0 (sized 4 0x12345678) (mem (range (add 192 tmp1) 64))) (stop)}";
    const Value entry = V("{(setmem (range 64 32) 128)}");
    Value t = V(pointer);
    Vars vars(t);
    u = loops::loops_to_setmems(t);
    CHECK_FALSE(has_op(u, Op::WHILE));
    CHECK(has_op(u, Op::WORDS));
    loops::RewriteOptions with;
    with.entry_lines = entry;
    u = loops::loops_to_setmems(t, with);
    CHECK_FALSE(has_op(u, Op::WHILE));
    // (r12: the copy is a line whether its words are known or not; the memory pass
    // reads them in it, what was written before - with the dispatcher's lines)
    simplify::SimplifyOptions all;
    all.entry_lines = entry;
    const Value v = simplify::simplify_trace(t, all);
    CHECK_FALSE(has_op(v, Op::WHILE));
    CHECK_MESSAGE(!has_op(v, Op::MEM), dump_trace(v));
    // (the same runs, the dispatcher's lines first)
    FunctionInfo fn;
    fn.entry.entry_lines = entry;
    exec::Program prog;
    exec::Machine m(prog);
    for (const Value made : {u, v})
        for (int s = 0; s < 16; ++s) {
            World w1{u64(s)}, w2{u64(s)};
            const exec::Outcome a = m.run(w1, fn, t, true), b = m.run(w2, fn, made, true);
            CHECK(a.status != exec::Status::Bug);
            CHECK(a.status == b.status);
            CHECK(a.data == b.data);
            CHECK(w1.effects == w2.effects);
        }
}

TEST_CASE("r5 memory: a variable every iteration sets before it reads it is dead at the loop's CONTINUE") {
    Fixture f;
    // c00753: an inner loop's counter set again after it (its exit value,
    // propagate_storage_in_loops' rebasing undone) is read by nothing: the
    // next iteration of the outer loop sets it (the inner loop's setvars)
    // before it reads it
    // (a SETVAR line in the outer loop's body, any depth: not a loop's setvars)
    auto set_in = [](auto&& self, Value t) -> bool {
        if (!t.is_list()) return false;
        for (Value l : t.args()) {
            if (l.is(Op::SETVAR, 2)) return true;
            if ((l.is(Op::IF, 3) && (self(self, l[1]) || self(self, l[2]))) || (l.is(Op::WHILE, 4) && self(self, l[1])))
                return true;
        }
        return false;
    };
    auto inner_set = [&](Value u) {
        if (!u.is_list() || u.size() == 0 || !u[0].is(Op::WHILE, 4)) return true;
        return set_in(set_in, u[0][1]);
    };
    const char* dead =
        "{(while (lt loop0 3) {(while (lt loop1 (mask_shl 8 0 0 (calldataload 4))) {(setmem (range (add 256 (mul 32 (mask_shl"
        " 8 0 0 loop1))) 32) (sized 32 loop1)) (continue loopid2 {(setvar loop1 (add 1 loop1))})} loopid2 {(setvar loop1 0)})"
        " (setvar loop1 (add (sha3 (sized 32 loop0)) loop1)) (log0 None) (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
        " loopid1 {(setvar loop0 0)})"
        " (return (mem (range 256 64)))}";
    CHECK_FALSE(inner_set(checked(dead, simplify::cleanup_vars)));
    // ... the inner loop on one branch (c00753's long string, copied by a
    // loop; the short one in a word): on the other path the value goes
    // round the outer loop unread, the inner loop setting it before any read
    const char* one_branch =
        "{(while (lt loop0 3) {(if (mask_shl 1 0 0 (calldataload 36)) {(log0 None)} {(while (lt loop1 (mask_shl 8 0 0"
        " (calldataload 4))) {(setmem (range (add 256 (mul 32 (mask_shl 8 0 0 loop1))) 32) (sized 32 loop1)) (continue loopid2"
        " {(setvar loop1 (add 1 loop1))})} loopid2 {(setvar loop1 0)}) (setvar loop1 (add (sha3 (sized 32 loop0)) loop1))})"
        " (log0 None) (continue loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})"
        " (return (mem (range 256 64)))}";
    CHECK_FALSE(inner_set(checked(one_branch, simplify::cleanup_vars)));
    // ... read after the outer loop: kept
    const char* read_after =
        "{(while (lt loop0 3) {(while (lt loop1 (mask_shl 8 0 0 (calldataload 4))) {(setmem (range (add 256 (mul 32 (mask_shl"
        " 8 0 0 loop1))) 32) (sized 32 loop1)) (continue loopid2 {(setvar loop1 (add 1 loop1))})} loopid2 {(setvar loop1 0)})"
        " (setvar loop1 (add (sha3 (sized 32 loop0)) loop1)) (log0 None) (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
        " loopid1 {(setvar loop0 0)})"
        " (return (data (mem (range 256 64)) (sized 32 loop1)))}";
    CHECK(inner_set(checked(read_after, simplify::cleanup_vars)));
    // ... read by the next iteration before the inner loop sets it: kept
    const char* read_next =
        "{(while (lt loop0 3) {(log1 None loop1) (while (lt loop1 (mask_shl 8 0 0 (calldataload 4))) {(setmem (range (add 256"
        " (mul 32 (mask_shl 8 0 0 loop1))) 32) (sized 32 loop1)) (continue loopid2 {(setvar loop1 (add 1 loop1))})} loopid2"
        " {(setvar loop1 0)})"
        " (setvar loop1 (add (sha3 (sized 32 loop0)) loop1)) (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
        " loopid1 {(setvar loop0 0) (setvar loop1 9)})"
        " (return (mem (range 256 64)))}";
    CHECK(inner_set(checked(read_next, simplify::cleanup_vars)));
}

TEST_CASE("r5 memory: a word of a call's return data is one name after its call") {
    Fixture f;
    // c00971: call 1's word read before call 2 (written to memory) and after
    // it: its variable in both places, not ext_call.return_data[0] in one
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Fallback;
    fn.trace = V("{(staticcall 1 (gas 1) caller (sized 4 0x0dfe1681) None)"
                 " (setmem (range 0 32) (returndata_bytes 1 0 32))"
                 " (if (eq (returndata_bytes 1 0 32) 7) {(revert None)} {})"
                 " (staticcall 2 (gas 2) caller (sized 4 0xd21220a7) None)"
                 " (return (data (mem (range 0 32)) (sized 32 (returndata_bytes 1 0 32)) (returndata_bytes 2 0 32)))}");
    const Value ast = output::make_ast(fn);
    CHECK(same_runs(fn.trace, ast, FunctionInfo::Kind::Fallback));
    const std::string text = output::print_trace(ast, output::TraceContext{&fn});
    CHECK_MESSAGE(text.find("mem[0] = _1\n") != std::string::npos, text);
    CHECK_MESSAGE((text.find("_1 == 7") != std::string::npos || text.find("_1 != 7") != std::string::npos), text);
    // (the word of call 2, read where no other call came after it: as it is)
    CHECK_MESSAGE(text.find("ext_call.return_data[0]\n") != std::string::npos, text);
    // the variable's own line and call 2's word: the only places it's spelled so
    usize n = 0;
    for (usize at = text.find("ext_call.return_data[0]"); at != std::string::npos;
         at = text.find("ext_call.return_data[0]", at + 1))
        ++n;
    CHECK_MESSAGE(n == 2, text);
}

TEST_CASE("r5 memory: a loop condition's hashes no iteration changes, named before it") {
    Fixture f;
    // c00938's tail clear after its literal array stored element by element
    // (the elements known now, the copy loop unrolled: the hash of the
    // mapping's slot, its keys constants, is no longer a variable the code
    // kept): the array's data start spelled twice in the condition, 266
    // characters - its hash named before the loop, read there as at every
    // iteration
    const char* h = "(sha3 (sized 32 0x2791bca1f2de4661ed88a30c99a7a9449aa84174) (sized 32"
                    " 0xaa9ac64a2ab189f85dbd1eed46ae374d052fd5c4fa2377e9f95b8ab169add047))";
    const std::string start = std::string("(sha3 (sized 32 ") + h + "))";
    const std::string text = "{(while (lt (add loop0 " + start + ") (add (mask_shl 3 0 0 (calldataload 4)) " + start +
                             ")) {(store 256 0 (add loop0 " + start + ") 0) (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
                             " loopid1 {(setvar loop0 0)}) (stop)}";
    Value u = checked(text.c_str(), simplify::name_values);
    const Value hv = V(h);
    REQUIRE(u.is_list());
    usize w = 0;
    while (w < u.size() && !u[w].is(Op::WHILE)) ++w;
    REQUIRE(w < u.size());
    bool named = false;
    for (usize i = 0; i < w; ++i) named = named || (u[i].is(Op::SETVAR, 2) && mentions_value(u[i][1], hv));
    CHECK_MESSAGE(named, dump_trace(u));
    CHECK_MESSAGE(!mentions_value(u[w][0], hv), dump_trace(u));
    // ... not a hash an iteration changes (one of the loop's counter: its
    // value before the loop isn't the one the next iteration tests)
    const char* by_counter = "(sha3 (sized 32 0x2791bca1f2de4661ed88a30c99a7a9449aa84174) (sized 32 loop0))";
    u = checked((std::string("{(while (lt (add loop0 (mask_shl 2 0 0 ") + by_counter + ")) (add 6 (mask_shl 1 0 0 " +
                 by_counter + "))) {(store 256 0 (add 9 loop0) 1) (continue loopid1 {(setvar loop0 (add 1 loop0))})}"
                 " loopid1 {(setvar loop0 0)}) (stop)}")
                    .c_str(),
                simplify::name_values);
    CHECK_MESSAGE(u[0].is(Op::WHILE), dump_trace(u));
}
