// Round 6, package 50: a loop's head floors made jointly with the words at
// places its body reads pointers from (simplify/floor.cpp: the floors keyed
// by a word at a place, alg::place_floor_key; the body walks' pointer reads
// at least their word's floor as it is).
//
// aave311_FlashLoanLogic's executeFlashLoan: a struct allocated at `_61`, its
// field at `_61 + 128` given the pointer `_61 + 224` (an array) before a
// loop; the loop writes the array through the field - `mem[mem[_61 + 128] +
// 32 * i + 32]` - and a call's buffer at the free pointer. The walk of the
// body couldn't place the first write (the field's word could hold
// anything: below 96 it reaches the free pointer's word), so mem[64]'s floor
// was lost at the head and for the rest of the function: SafeCast's reverts
// and the calls' data printed as raw memory.
//
// Now, where the walk of the body loses a word's floor and the facts before
// the loop hold words at places, the induction is made over both (the joint
// walk): HYPOTHESIS the field holds at least what was written there (a floor
// keyed by the word at its place) and the free pointer's floor at the head
// is the floor before the loop; CHECK, by a walk of the body under that
// hypothesis, that no write of it may reach the field nor the free
// pointer's word (a pointer read in the body is at least its word's floor
// as that floor is: `_196 = mem[64]` at least `_61 + 288`, above the
// field); the candidates that a line may change are dropped and the body
// walked again - a loop that writes the field, or below the floor, keeps
// neither. A chain of such pointers is read to its first link (no level of
// floored()'s depth for a link), and a variable's floor dropped at the cap
// leaves its floor in those that read it.
//
// Each pass is checked by running the trace before and after in the trace
// machine.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>

#include "algebra/compare.hpp"
#include "algebra/facts.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
#include "simplify/floor.hpp"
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

// the calldata: the loop's count at 4 (its low 2 bits), the decoder's at 68
// (its low 3 bits), small words at 36 and 132 (a field given 0, 32 or 64, a
// write at 0, 32, 64 or 96), a word at 100
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.assign(4 + 32 * 5, 0);
        calldata[4 + 31] = u8(seed % 4);
        calldata[36 + 31] = u8((seed / 4) % 3 * 32);
        calldata[68 + 31] = u8(seed * 13 + 1);
        for (int i = 0; i < 32; ++i) calldata[100 + i] = u8(seed * 7 + u64(i) * 3 + 2);
        calldata[132 + 31] = u8((seed / 2) % 4 * 32);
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
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

Value last(Value trace) { return trace[trace.size() - 1]; }

bool has(Value v, Value w) {
    if (v == w) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.args())
        if (has(a, w)) return true;
    return false;
}

// the line reads the free pointer's word (the revert's data at mem[64], its
// length tmp3 - mem[64] + 36: the floor lost)
bool reads_free_word(Value line) { return has(line, V("(mem (range 64 32))")); }

// the line reverts with the n bytes at a variable (whatever its name: the
// passes put a value in the place of a variable and name it again)
// (r12: - or with the bytes themselves, a selector and its word)
bool reverts_with(Value line, i64 n) {
    if (!line.is(Op::REVERT, 1)) return false;
    if (line[0] == V("(data (sized 4 147028384) (sized 32 (calldataload 100)))")) return n == 36;
    return line[0].is(Op::MEM, 1) && line[0][0].is(Op::RANGE, 2) && line[0][0][0].is_name() && line[0][0][1] == Value::small(n);
}

// words allocated one by one from 256 (a decoder's loop: the free pointer
// past it no value the memory pass knows, at least 256); a struct at tmp1:
// 224 bytes, then an array of one word; its field at tmp1 + 128 given the
// array's place
const std::string HEAD =
    "(setmem (range 64 32) (sized 32 256))"
    " (while (lt loop2 (mask_shl 3 0 0 (calldataload 68)))"
    " {(setvar tmp9 (mem (range 64 32))) (setmem (range 64 32) (sized 32 (add 32 tmp9)))"
    " (setmem (range tmp9 32) (sized 32 loop2)) (continue loopid2 [(setvar loop2 (add 1 loop2))])}"
    " loopid2 [(setvar loop2 0)])"
    " (setvar tmp1 (mem (range 64 32)))"
    " (setmem (range 64 32) (sized 32 (add 288 tmp1)))"
    " (setmem (range (add 224 tmp1) 32) (sized 32 1))"
    " (setmem (range (add 128 tmp1) 32) (sized 32 (add 224 tmp1)))";

// the loop: the array's word written through the field, a buffer at the free
// pointer (a selector and a word: no allocation) that a log reads; `extra`
// more lines of the body
std::string loop(const std::string& extra) {
    return " (while (lt loop1 (mask_shl 2 0 0 (calldataload 4)))"
           " {(setmem (range (add 32 (mem (range (add 128 tmp1) 32))) 32) (sized 32 (calldataload 68)))"
           " (setvar tmp2 (mem (range 64 32)))"
           " (setmem (range tmp2 32) (sized 32 0x4efecaa500000000000000000000000000000000000000000000000000000000))"
           " (setmem (range (add 4 tmp2) 32) (sized 32 (calldataload 100)))"
           " (log1 (mem (range tmp2 36)) 7)" +
           extra + " (continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)])";
}

// past the loop: an error's data at the free pointer, the revert reading
// from the word again (mem[mem[64] len tmp3 - mem[64] + 36])
const std::string TAIL =
    " (setvar tmp3 (mem (range 64 32)))"
    " (setmem (range tmp3 32) (sized 32 0x08c379a000000000000000000000000000000000000000000000000000000000))"
    " (setmem (range (add 4 tmp3) 32) (sized 32 (calldataload 100)))"
    " (revert (mem (range (mem (range 64 32)) (add 36 tmp3 (mul -1 (mem (range 64 32)))))))";

// the facts at the loop's head as the walks have them: the free pointer at
// least tmp1 + 288, tmp1 at least 256, the field at least tmp1 + 224
alg::Facts head_facts(bool field) {
    alg::Facts f = alg::Facts().with_floor(V("tmp1"), Value::small(256)).with_floor(u64(64), V("(add 288 tmp1)"));
    if (field) f = f.with_floor(V("(mem (range (add 128 tmp1) 32))"), V("(add 224 tmp1)"));
    return f;
}

}  // namespace

TEST_CASE("r6 place floors: a word at a place is floored by what was written there, until a write may reach it") {
    Fixture fx;
    const Value field = V("(mem (range (add 128 tmp1) 32))");
    CHECK(alg::place_floor_key(field));
    CHECK(!alg::place_floor_key(V("(mem (range 64 32))")));                       // (a constant address: a word's own floor)
    CHECK(!alg::place_floor_key(V("(mem (range (mem (range 64 32)) 32))")));      // (a place reading memory)
    CHECK(!alg::place_floor_key(V("(mem (range (add 128 tmp1) 4))")));            // (not a word)
    const alg::Facts f0 = alg::Facts().with_floor(V("tmp1"), Value::small(256)).with_floor(u64(64), V("(add 288 tmp1)"));
    // a pointer written there (a value floored: at least an allocation's
    // start): its floor, read where the word is read
    const alg::Facts f1 = S::floor_transfer(f0, V("(setmem (range (add 128 tmp1) 32) (sized 32 (add 224 tmp1)))"));
    CHECK(f1.floor_of(field) == V("(add 224 tmp1)"));
    CHECK(alg::floored(field, f1) != field);
    // a value of no provenance: none
    CHECK(S::floor_transfer(f0, V("(setmem (range (add 128 tmp1) 32) (sized 32 (calldataload 36)))")).floor_of(field).nil());
    // a write the floors place apart keeps it; one that may reach it, or a
    // line that sets the place's variable, drops it
    CHECK(S::floor_transfer(f1, V("(setmem (range (add 96 tmp1) 32) (sized 32 7))")).floor_of(field) == V("(add 224 tmp1)"));
    CHECK(S::floor_transfer(f1, V("(setmem (range (add 144 tmp1) 32) (sized 32 7))")).floor_of(field).nil());
    CHECK(S::floor_transfer(f1, V("(setmem (range (calldataload 36) 32) (sized 32 7))")).floor_of(field).nil());
    CHECK(S::floor_transfer(f1, V("(setvar tmp1 (calldataload 36))")).floor_of(field).nil());
    // a write the field's floor says is above it: kept
    CHECK(S::floor_transfer(f1, V("(setmem (range (add 32 (mem (range (add 128 tmp1) 32))) 32) (sized 32 7))"))
              .floor_of(field) == V("(add 224 tmp1)"));
}

TEST_CASE("r6 place floors: a loop writing through a field keeps the free pointer's floor - jointly with the field's") {
    Fixture fx;
    const Value l = V(loop(""));
    // the head: both hold at every iteration (the writes through the field
    // land past tmp1 + 256, the buffer at the free pointer past tmp1 + 288)
    const alg::Facts h = S::floor_loop(head_facts(true), l);
    CHECK(h.floor_of(u64(64)) == V("(add 288 tmp1)"));
    CHECK(h.floor_of(V("(mem (range (add 128 tmp1) 32))")) == V("(add 224 tmp1)"));
    // without the field's floor the first write may be anywhere: none
    CHECK(S::floor_loop(head_facts(false), l).floor_of(u64(64)).nil());
    // the whole trace: the error's data read where it was written (the free
    // pointer's floor kept through the loop - without it the revert reads
    // mem[64]: the raw revert), its selector and its word (r12: the pointer read
    // before the loop is the variable the word at 64 still holds past it)
    const Value t = V("{" + HEAD + loop("") + TAIL + "}");
    const Value u = S::simplify_trace(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(!reads_free_word(last(u)), dump_trace(u));
    CHECK_MESSAGE(reverts_with(last(u), 36), dump_trace(u));
}

TEST_CASE("r6 place floors: a loop that writes the field, below the floor or moves the place keeps neither") {
    Fixture fx;
    // (each: the body walked under the hypothesis finds a line that may
    // change it - the candidates dropped, the first write then anywhere)
    const char* breaks[] = {
        // the field given a small value (0, 32 or 64): the next iteration
        // writes at 32, 64 or 96 - the free pointer's word at 64
        " (setmem (range (add 128 tmp1) 32) (sized 32 (calldataload 36)))",
        // a write over part of the field
        " (setmem (range (add 144 tmp1) 32) (sized 32 (calldataload 36)))",
        // a write at 0, 32, 64 or 96: the free pointer's word
        " (setmem (range (calldataload 132) 32) (sized 32 (calldataload 36)))",
    };
    for (const char* b : breaks) {
        const Value l = V(loop(b));
        const alg::Facts h = S::floor_loop(head_facts(true), l);
        CHECK_MESSAGE(h.floor_of(u64(64)).nil(), b);
        CHECK_MESSAGE(h.floor_of(V("(mem (range (add 128 tmp1) 32))")).nil(), b);
        const Value t = V("{" + HEAD + loop(b) + TAIL + "}");
        const Value u = S::simplify_trace(t);
        CHECK_MESSAGE(same_runs(t, u), b << "\n" << dump_trace(t) << "\n->\n" << dump_trace(u));
        CHECK_MESSAGE(reads_free_word(last(u)), b << "\n" << dump_trace(u));
    }
    // the place's variable set again in the body: the field's floor is no
    // more the word at the place it names
    const Value l = V(loop(" (setvar tmp1 (add 64 (calldataload 132)))"));
    CHECK(S::floor_loop(head_facts(true), l).floor_of(V("(mem (range (add 128 tmp1) 32))")).nil());
    CHECK(S::floor_loop(head_facts(true), l).floor_of(u64(64)).nil());
}

TEST_CASE("r6 place floors: a chain of pointers read to its first link; a floor dropped at the cap left in its readers") {
    Fixture fx;
    // tmp1 at least 256, each next pointer 32 past the one before (the
    // floors a joint walk gives the pointers it reads): six links, more than
    // floored()'s four levels - the first link's constant is read through
    alg::Facts f = alg::Facts().with_floor(V("tmp1"), Value::small(256));
    for (int i = 2; i <= 7; ++i)
        f = f.with_floor(V(("tmp" + std::to_string(i)).c_str()), V(("(add 32 tmp" + std::to_string(i - 1) + ")").c_str()));
    CHECK(alg::le(Value::small(448), V("tmp7"), alg::Top::Memory, &f) == Tri::True);
    CHECK(alg::le(Value::small(449), V("tmp7"), alg::Top::Memory, &f) != Tri::True);
    // the relation of two links kept: tmp7 at least tmp3 + 128
    CHECK(alg::le(V("(add 128 tmp3)"), V("tmp7"), alg::Top::Memory, &f) == Tri::True);
    // 64 floors of variables (the cap, 24 before r12), tmp1 the oldest, read
    // by tmp2's: a new one drops tmp1's - and tmp2's reads its floor instead
    alg::Facts g = alg::Facts().with_floor(V("tmp1"), Value::small(256)).with_floor(V("tmp2"), V("(add 32 tmp1)"));
    for (int i = 3; i <= 64; ++i) g = g.with_floor(V(("tmp" + std::to_string(i)).c_str()), Value::small(96));
    g = g.with_floor(u64(64), Value::small(1024));
    const alg::Facts h = S::floor_transfer(g, V("(setvar tmp70 (mem (range 64 32)))"));
    CHECK(h.floor_of(V("tmp70")) == Value::small(1024));
    CHECK(h.floor_of(V("tmp1")).nil());
    CHECK(h.floor_of(V("tmp2")) == Value::small(288));
}
