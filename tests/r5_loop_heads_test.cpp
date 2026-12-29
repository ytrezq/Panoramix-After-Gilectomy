// Round 5, package 17: loops whose exit test is at their head printed with
// it there, not as `while True` with the test inside (review t02: 73
// contracts). make_whiles on hand-made raw traces (LABEL / GOTO, as lot 5's
// VM makes them), each checked by running the trace before and after in lot
// 11's trace machine on random worlds - the same outcome, the same effects -
// and by the shape of the result.
#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
#include "loops/loops.hpp"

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

// a random world: storage words from the slot (small), calldata of words
// (small ones often), call answers
struct World final : exec::SimpleHost {
    explicit World(u64 seed) : seed_(seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 30 && (seed & 1)) ? 0 : u8(r);
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        call_answer = exec::CallResult{(seed % 2) == 0, std::vector<u8>(seed % 5 == 0 ? 0 : 64, u8(seed))};
    }
    Word256 initial(const Word256& slot) override {
        u8 b[32];
        slot.to_be(b);
        u64 h = seed_;
        for (u8 x : b) h = mix(h ^ x);
        return Word256::of(h % 8);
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

// t and u run the same on n worlds (neither a bug)
bool same_runs(Value t, Value u, int n = 48) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t);
        const exec::Outcome b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("bug: " << show(a) << " / " << show(b));
            return false;
        }
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b) << " effects " << w1.effects.size()
                             << " vs " << w2.effects.size());
            return false;
        }
    }
    return true;
}

bool has_label_or_goto(Value v) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is(Op::LABEL) || v.is(Op::GOTO)) return true;
    for (Value a : v.children())
        if (has_label_or_goto(a)) return true;
    return false;
}

// make_whiles of the trace, checked by execution (and idempotent)
Value whiles(const char* text, const L::WhilesOptions& opts = {}) {
    const Value t = V(text);
    std::vector<LoopInfo> loops;
    for (u32 k = 1; k <= 3; ++k) loops.push_back({k, 0});
    const Value u = L::make_whiles(t, loops, opts);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(!has_label_or_goto(u), dump_trace(u));
    std::vector<LoopInfo> again;
    CHECK(L::make_whiles(u, again, opts) == u);
    return u;
}

// head_tests of a simplified trace, checked by execution (and idempotent)
Value heads(const char* text) {
    const Value t = V(text);
    const Value u = L::head_tests(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK(L::head_tests(u) == u);
    return u;
}

// the WHILE of the loop `id` in v (any depth), NIL when none
Value loop_of(Value v, const char* id) {
    if (!(v.is_expr() || v.is_list())) return Value();
    if (v.is(Op::WHILE, 4) && v[2] == V(id)) return v;
    for (Value a : v.children()) {
        const Value w = loop_of(a, id);
        if (!w.nil()) return w;
    }
    return Value();
}

bool is_true_cond(Value c) { return c.is(Op::BOOL, 1) && c[0] == Value::small(1); }

// a line of v (any depth) is x
bool has_line(Value v, Value x) {
    if (v == x) return true;
    if (!(v.is_expr() || v.is_list())) return false;
    for (Value a : v.children())
        if (has_line(a, x)) return true;
    return false;
}

}  // namespace

// ---- the exit test before a nested loop ---------------------------------------------------

TEST_CASE("r5 loop heads: the outer loop of a nested pair, its counter's test at the head (c00601, c00799)") {
    Fixture f;
    // `for i < n: for j < m: ...` then the function's end: the outer loop's
    // check `if i >= n: stop` at its head, the inner loop after it - the
    // check is the exit (`while i < n`, the stop after the loop), not a
    // check inside `while True`
    const char* nested =
        "{(label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (mask_shl 2 0 0 (calldataload 4)))"
        "   {(stop)}"
        "   {(label loopid2 {(setvar loop2 0)})"
        "    (if (lt loop2 (mask_shl 2 0 0 (calldataload 36)))"
        "      {(store 256 0 (add loop2 (mul 4 loop1)) (add 1 loop2)) (goto loopid2 {(setvar loop2 (add 1 loop2))})}"
        "      {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})}";
    Value u = whiles(nested);
    Value w = loop_of(u, "loopid1");
    REQUIRE(!w.nil());
    CHECK(w[0] == V("(lt loop1 (mask_shl 2 0 0 (calldataload 4)))"));
    CHECK(u[u.size() - 1].is(Op::STOP));
    Value inner = loop_of(w[1], "loopid2");
    REQUIRE(!inner.nil());
    CHECK(!is_true_cond(inner[0]));
    // (the plain form: while True)
    L::WhilesOptions plain;
    plain.exit_test = false;
    CHECK(is_true_cond(loop_of(whiles(nested, plain), "loopid1")[0]));
    // the exit a return of what the loops wrote (an ABI encoding's loop: c00652, c00799's getters)
    u = whiles(
        "{(label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (mask_shl 2 0 0 (calldataload 4)))"
        "   {(return (mem (range 0 128)))}"
        "   {(label loopid2 {(setvar loop2 0)})"
        "    (if (lt loop2 3)"
        "      {(setmem (range (mul 32 loop1) 32) (add loop2 (mem (range (mul 32 loop1) 32))))"
        "       (goto loopid2 {(setvar loop2 (add 1 loop2))})}"
        "      {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})}");
    w = loop_of(u, "loopid1");
    REQUIRE(!w.nil());
    CHECK(!is_true_cond(w[0]));
    CHECK(u[u.size() - 1].is(Op::RETURN));
}

TEST_CASE("r5 loop heads: a nested pair whose outer loop has another way out keeps its failing check inside") {
    Fixture f;
    // the middle loop is left by a jump to the loop around it: its check
    // that only fails (a Panic's data in memory) is no exit - `while True`
    const char* t =
        "{(label loopid3 {(setvar loop3 0)})"
        " (if (lt loop3 2)"
        "   {(label loopid1 {(setvar loop1 0)})"
        "    (if (ge loop1 (mask_shl 2 0 0 (calldataload 4))) {(setmem (range 0 32) 50) (revert (mem (range 0 32)))} {})"
        "    (label loopid2 {(setvar loop2 0)})"
        "    (if (lt loop2 2)"
        "      {(store 256 0 (add loop2 (mul 4 loop1)) 1) (goto loopid2 {(setvar loop2 (add 1 loop2))})}"
        "      {(if (eq loop1 (mask_shl 1 0 0 (calldataload 36))) {(goto loopid3 {(setvar loop3 (add 1 loop3))})}"
        "        {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})}"
        "   {})"
        " (stop)}";
    Value u = whiles(t);
    Value w = loop_of(u, "loopid1");
    REQUIRE(!w.nil());
    CHECK(is_true_cond(w[0]));
    // (its exit a stop: the exit, whatever the other way out)
    u = whiles(
        "{(label loopid3 {(setvar loop3 0)})"
        " (if (lt loop3 2)"
        "   {(label loopid1 {(setvar loop1 0)})"
        "    (if (ge loop1 (mask_shl 2 0 0 (calldataload 4))) {(stop)} {})"
        "    (label loopid2 {(setvar loop2 0)})"
        "    (if (lt loop2 2)"
        "      {(store 256 0 (add loop2 (mul 4 loop1)) 1) (goto loopid2 {(setvar loop2 (add 1 loop2))})}"
        "      {(if (eq loop1 (mask_shl 1 0 0 (calldataload 36))) {(goto loopid3 {(setvar loop3 (add 1 loop3))})}"
        "        {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})}"
        "   {})"
        " (stop)}");
    w = loop_of(u, "loopid1");
    REQUIRE(!w.nil());
    CHECK(w[0] == V("(lt loop1 (mask_shl 2 0 0 (calldataload 4)))"));
    // a nested loop that may fall off (a break out of both): the exit can't
    // be after the loop - while True
    u = whiles(
        "{(if (calldataload 68)"
        "   {(label loopid1 {(setvar loop1 0)})"
        "    (if (ge loop1 (mask_shl 2 0 0 (calldataload 4))) {(stop)} {})"
        "    (label loopid2 {(setvar loop2 0)})"
        "    (if (lt loop2 2)"
        "      {(if (eq loop2 (mask_shl 1 0 0 (calldataload 36))) {(store 256 0 9 loop1)}"
        "        {(goto loopid2 {(setvar loop2 (add 1 loop2))})})}"
        "      {(goto loopid1 {(setvar loop1 (add 1 loop1))})})}"
        "   {})"
        " (return (sized 32 (storage 256 0 9)))}");
    w = loop_of(u, "loopid1");
    REQUIRE(!w.nil());
    CHECK(is_true_cond(w[0]));
}

TEST_CASE("r5 loop heads: a check that only fails or a cut path before a nested loop is no exit") {
    Fixture f;
    // a bound's check (a Panic's data in memory) at the head, the nested
    // loop after it: a check (python's), not the exit - while True
    Value u = whiles(
        "{(label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (mask_shl 2 0 0 (calldataload 4))) {(setmem (range 0 32) 50) (revert (mem (range 0 32)))} {})"
        " (label loopid2 {(setvar loop2 0)})"
        " (if (lt loop2 2)"
        "   {(store 256 0 (add loop2 (mul 4 loop1)) 1) (goto loopid2 {(setvar loop2 (add 1 loop2))})}"
        "   {(if (eq loop1 (mask_shl 1 0 0 (calldataload 36))) {(return (sized 32 loop1))}"
        "     {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})}");
    CHECK(is_true_cond(loop_of(u, "loopid1")[0]));
    // the exit's branch a path the decompiler cut: kept where it was
    u = whiles(
        "{(label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (mask_shl 2 0 0 (calldataload 4))) {(store 256 0 7 1) (undefined 1 99)} {})"
        " (label loopid2 {(setvar loop2 0)})"
        " (if (lt loop2 2)"
        "   {(store 256 0 (add loop2 (mul 4 loop1)) 1) (goto loopid2 {(setvar loop2 (add 1 loop2))})}"
        "   {(goto loopid1 {(setvar loop1 (add 1 loop1))})})}");
    CHECK(is_true_cond(loop_of(u, "loopid1")[0]));
}

// ---- a search: the exit's values set before the loop -----------------------------------------

TEST_CASE("r5 loop heads: a search's result set before the loop, its break setting it (c00758, c00799, c00747)") {
    Fixture f;
    // `idx = len; for i < len: if a[i] == x: idx = i; break` - the exit
    // branch's value (the length, which the loop doesn't change) set before
    // the loop, the break setting it too: `while loop1 < len`
    const char* search =
        "{(label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (storage 256 0 7))"
        "   {(setvar tmp4 (storage 256 0 7))}"
        "   {(if (eq (storage 256 0 (add 100 loop1)) (mask_shl 3 0 0 (calldataload 4))) {(setvar tmp4 loop1)}"
        "     {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})"
        " (return (sized 32 tmp4))}";
    Value u = whiles(search);
    REQUIRE(u.size() == 3);
    CHECK(u[0] == V("(setvar tmp4 (storage 256 0 7))"));
    REQUIRE(u[1].is(Op::WHILE, 4));
    CHECK(u[1][0] == V("(lt loop1 (storage 256 0 7))"));
    CHECK(has_line(u[1][1], V("(setvar tmp4 loop1)")));
    CHECK(u[2] == V("(return (sized 32 tmp4))"));
    L::WhilesOptions no;
    no.hoist = false;
    CHECK(is_true_cond(loop_of(whiles(search, no), "loopid1")[0]));
    // two values, a flag among them (c00799's `_117 = len; _118 = 0`)
    u = whiles(
        "{(label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (storage 256 0 7))"
        "   {(setvar tmp4 (storage 256 0 7)) (setvar tmp5 0)}"
        "   {(if (eq (storage 256 0 (add 100 loop1)) (mask_shl 3 0 0 (calldataload 4))) {(setvar tmp4 loop1) (setvar tmp5 1)}"
        "     {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})"
        " (return (data (sized 32 tmp4) (sized 32 tmp5)))}");
    REQUIRE(u.size() == 4);
    CHECK(u[0] == V("(setvar tmp4 (storage 256 0 7))"));
    CHECK(u[1] == V("(setvar tmp5 0)"));
    REQUIRE(u[2].is(Op::WHILE, 4));
    CHECK(!is_true_cond(u[2][0]));
    // one value a loop variable (renamed, python's exit_values), the other set before the loop
    u = whiles(
        "{(label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (mask_shl 3 0 0 (calldataload 4)))"
        "   {(setvar tmp4 loop1) (setvar tmp5 0)}"
        "   {(if (eq (storage 256 0 (add 100 loop1)) 3) {(setvar tmp4 (add 100 loop1)) (setvar tmp5 1)}"
        "     {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})"
        " (return (data (sized 32 tmp4) (sized 32 tmp5)))}");
    REQUIRE(u.size() == 3);
    CHECK(u[0] == V("(setvar tmp5 0)"));
    REQUIRE(u[1].is(Op::WHILE, 4));
    CHECK(!is_true_cond(u[1][0]));
    CHECK(u[2] == V("(return (data (sized 32 loop1) (sized 32 tmp5)))"));
    // the exit the IF's last line (the loop the last thing of a branch; the
    // value read after the branch): the same
    u = whiles(
        "{(if (calldataload 68)"
        "   {(label loopid1 {(setvar loop1 0)})"
        "    (if (ge loop1 (storage 256 0 7))"
        "      {(setvar tmp4 (storage 256 0 7))}"
        "      {(if (eq (storage 256 0 (add 100 loop1)) 3) {(setvar tmp4 loop1)}"
        "        {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})}"
        "   {(setvar tmp4 99)})"
        " (return (sized 32 tmp4))}");
    Value w = loop_of(u, "loopid1");
    REQUIRE(!w.nil());
    CHECK(w[0] == V("(lt loop1 (storage 256 0 7))"));
}

TEST_CASE("r5 loop heads: a search's result kept at the exit where setting it before the loop isn't the same") {
    Fixture f;
    // the loop writes what the exit's value reads: while True
    Value u = whiles(
        "{(label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (mask_shl 3 0 0 (calldataload 4)))"
        "   {(setvar tmp4 (storage 256 0 8))}"
        "   {(if (eq (storage 256 0 (add 100 loop1)) 3) {(setvar tmp4 loop1)}"
        "     {(store 256 0 8 loop1) (goto loopid1 {(setvar loop1 (add 1 loop1))})})})"
        " (return (sized 32 tmp4))}");
    CHECK(is_true_cond(loop_of(u, "loopid1")[0]));
    // a break that doesn't set it (it keeps the value before the loop): while True
    u = whiles(
        "{(setvar tmp4 9)"
        " (label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (mask_shl 3 0 0 (calldataload 4)))"
        "   {(setvar tmp4 (storage 256 0 7))}"
        "   {(if (eq (storage 256 0 (add 100 loop1)) 3) {}"
        "     {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})"
        " (return (sized 32 tmp4))}");
    CHECK(is_true_cond(loop_of(u, "loopid1")[0]));
    // the loop reads it: while True
    u = whiles(
        "{(setvar tmp4 9)"
        " (label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (mask_shl 3 0 0 (calldataload 4)))"
        "   {(setvar tmp4 (storage 256 0 7))}"
        "   {(if (eq (storage 256 0 (add 100 loop1)) 3) {(setvar tmp4 loop1)}"
        "     {(store 256 0 (add 200 loop1) tmp4) (goto loopid1 {(setvar loop1 (add 1 loop1))})})})"
        " (return (sized 32 tmp4))}");
    CHECK(is_true_cond(loop_of(u, "loopid1")[0]));
    // set on a path that goes on (not at a break's end): while True
    u = whiles(
        "{(label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (mask_shl 3 0 0 (calldataload 4)))"
        "   {(setvar tmp4 (storage 256 0 7))}"
        "   {(if (eq (storage 256 0 (add 100 loop1)) 3) {(setvar tmp4 loop1)}"
        "     {(setvar tmp4 5) (goto loopid1 {(setvar loop1 (add 1 loop1))})})})"
        " (return (sized 32 tmp4))}");
    CHECK(is_true_cond(loop_of(u, "loopid1")[0]));
    // its value reads a variable the loop sets: while True
    u = whiles(
        "{(setvar tmp6 1)"
        " (label loopid1 {(setvar loop1 0)})"
        " (if (ge loop1 (mask_shl 3 0 0 (calldataload 4)))"
        "   {(setvar tmp4 (add 1 tmp6))}"
        "   {(if (eq (storage 256 0 (add 100 loop1)) 3) {(setvar tmp4 loop1)}"
        "     {(setvar tmp6 (storage 256 0 (add 100 loop1))) (goto loopid1 {(setvar loop1 (add 1 loop1))})})})"
        " (return (sized 32 tmp4))}");
    CHECK(is_true_cond(loop_of(u, "loopid1")[0]));
    // a jump to a loop around it: while True
    u = whiles(
        "{(label loopid3 {(setvar loop3 0)})"
        " (if (lt loop3 2)"
        "   {(label loopid1 {(setvar loop1 0)})"
        "    (if (ge loop1 (mask_shl 3 0 0 (calldataload 4)))"
        "      {(setvar tmp4 (storage 256 0 7))}"
        "      {(if (eq (storage 256 0 (add 100 loop1)) 3) {(setvar tmp4 loop1)}"
        "        {(if (eq loop1 5) {(goto loopid3 {(setvar loop3 (add 1 loop3))})}"
        "          {(goto loopid1 {(setvar loop1 (add 1 loop1))})})})})"
        "    (store 256 0 (add 300 loop3) tmp4)"
        "    (goto loopid3 {(setvar loop3 (add 1 loop3))})}"
        "   {})"
        " (stop)}");
    CHECK(is_true_cond(loop_of(u, "loopid1")[0]));
}

TEST_CASE("r5 loop heads: two of the exit's names the same value everywhere: one, renamed (c00732)") {
    Fixture f;
    // a Newton loop's result merged twice at each exit (`_43 = y; _44 = y`):
    // the second read as the first, then renamed the loop's variable -
    // `while loop1 < 5`, its break `loop2 = ...`
    Value u = whiles(
        "{(label loopid1 {(setvar loop1 0) (setvar loop2 (mask_shl 4 0 0 (calldataload 4)))})"
        " (if (ge loop1 5)"
        "   {(setvar tmp4 loop2) (setvar tmp5 loop2)}"
        "   {(if (eq (storage 256 0 (add 100 loop1)) 3) {(setvar tmp4 (add 7 loop2)) (setvar tmp5 (add 7 loop2))}"
        "     {(goto loopid1 {(setvar loop1 (add 1 loop1)) (setvar loop2 (add 3 loop2))})})})"
        " (return (data (sized 32 tmp4) (sized 32 (add 1 tmp5))))}");
    REQUIRE(u.size() == 2);
    REQUIRE(u[0].is(Op::WHILE, 4));
    CHECK(u[0][0] == V("(lt loop1 5)"));
    CHECK(u[1] == V("(return (data (sized 32 loop2) (sized 32 (add 1 loop2))))"));
    // (a break that sets them apart: two words - while True)
    u = whiles(
        "{(label loopid1 {(setvar loop1 0) (setvar loop2 (mask_shl 4 0 0 (calldataload 4)))})"
        " (if (ge loop1 5)"
        "   {(setvar tmp4 loop2) (setvar tmp5 loop2)}"
        "   {(if (eq (storage 256 0 (add 100 loop1)) 3) {(setvar tmp4 (add 7 loop2)) (setvar tmp5 (add 8 loop2))}"
        "     {(goto loopid1 {(setvar loop1 (add 1 loop1)) (setvar loop2 (add 3 loop2))})})})"
        " (return (data (sized 32 tmp4) (sized 32 (add 1 tmp5))))}");
    CHECK(is_true_cond(loop_of(u, "loopid1")[0]));
}

// ---- after lot 7: head_tests ------------------------------------------------------------------

TEST_CASE("r5 loop heads: a while True whose first line became its exit test once simplified (head_tests)") {
    Fixture f;
    // the IF the body's first line, its branch ending the run: after the loop
    Value u = heads(
        "{(while (bool 1) {(if (ge loop1 (mask_shl 3 0 0 (calldataload 4))) {(return (sized 32 loop1))}"
        "   {(store 256 0 loop1 1) (continue loopid1 {(setvar loop1 (add 1 loop1))})})} loopid1 {(setvar loop1 0)})}");
    REQUIRE(u.size() == 2);
    REQUIRE(u[0].is(Op::WHILE, 4));
    CHECK(u[0][0] == V("(lt loop1 (mask_shl 3 0 0 (calldataload 4)))"));
    CHECK(u[1] == V("(return (sized 32 loop1))"));
    // the IF the body's only line, its exit branch going on after the loop
    u = heads(
        "{(while (bool 1) {(if (ge loop1 (mask_shl 3 0 0 (calldataload 4))) {(store 256 0 9 loop1)}"
        "   {(store 256 0 loop1 1) (continue loopid1 {(setvar loop1 (add 1 loop1))})})} loopid1 {(setvar loop1 0)})"
        " (return (sized 32 (storage 256 0 9)))}");
    REQUIRE(u.size() == 3);
    CHECK(!is_true_cond(u[0][0]));
    CHECK(u[1].is(Op::STORE));
    // (r12) a branch that only fails, where the test is the end of the counter's
    // run: a search that found nothing, `for (i = 0; i < n; i++) if (...) return i;
    // revert();`
    u = heads(
        "{(while (bool 1) {(if (ge loop1 (mask_shl 3 0 0 (calldataload 4))) {(revert None)}"
        "   {(if (eq loop1 3) {(return (sized 32 loop1))} {(continue loopid1 {(setvar loop1 (add 1 loop1))})})})}"
        "  loopid1 {(setvar loop1 0)})}");
    REQUIRE(u.size() == 2);
    REQUIRE(u[0].is(Op::WHILE, 4));
    CHECK(u[0][0] == V("(lt loop1 (mask_shl 3 0 0 (calldataload 4)))"));
    CHECK(u[1] == V("(revert None)"));
    // not where the body may fall off (a break); nor for a branch that only
    // fails where the test is another (a require: a check of what the iteration
    // reads), a path the decompiler cut, a branch that continues the loop
    for (const char* t :
         {"{(while (bool 1) {(if (ge loop1 (mask_shl 3 0 0 (calldataload 4))) {(return (sized 32 loop1))}"
          "   {(if (eq loop1 3) {} {(continue loopid1 {(setvar loop1 (add 1 loop1))})})})} loopid1 {(setvar loop1 0)})"
          " (return (sized 32 99))}",
          "{(while (bool 1) {(if (ge (storage 256 0 loop1) 5) {(revert None)}"
          "   {(if (eq loop1 3) {(return (sized 32 loop1))} {(continue loopid1 {(setvar loop1 (add 1 loop1))})})})}"
          "  loopid1 {(setvar loop1 0)})}",
          "{(while (bool 1) {(if (ge loop1 (mask_shl 3 0 0 (calldataload 4))) {(undefined 1 7)}"
          "   {(store 256 0 loop1 1) (continue loopid1 {(setvar loop1 (add 1 loop1))})})} loopid1 {(setvar loop1 0)})}"}) {
        const Value t0 = V(t);
        CHECK(heads(t) == t0);
    }
}

TEST_CASE("r5 loop heads: two tests at the head that end alike made one (c00753)") {
    Fixture f;
    // `if not a: stop; b = ...; if not b: stop` (the short circuits made b a
    // SETVAR): `while a and b`, the SETVAR only the test read gone
    const Value b = V("(setvar tmp5 (lt loop1 (mask_shl 3 0 0 (calldataload 4))))");
    Value u = heads(
        "{(while (bool 1) {(if (iszero (storage 256 0 (add 100 loop1))) {(stop)}"
        "   {(setvar tmp5 (lt loop1 (mask_shl 3 0 0 (calldataload 4))))"
        "    (if (iszero tmp5) {(stop)} {(store 256 0 (add 100 loop1) 0) (continue loopid1 {(setvar loop1 (add 1 loop1))})})})}"
        "  loopid1 {(setvar loop1 0)})}");
    REQUIRE(u.size() == 2);
    REQUIRE(u[0].is(Op::WHILE, 4));
    CHECK(!is_true_cond(u[0][0]));
    CHECK(!has_line(u, b));
    CHECK(u[1].is(Op::STOP));
    // the second test's value an IF of one name in each branch (the short
    // circuit `b = not p or s < p` lot 7 leaves an IF): the same
    u = heads(
        "{(while (bool 1) {(if (iszero (storage 256 0 (add 100 loop1))) {(stop)}"
        "   {(if (iszero (mask_shl 3 0 0 (calldataload 4))) {(setvar tmp5 1)}"
        "      {(setvar tmp5 (lt loop1 (mask_shl 3 0 0 (calldataload 4))))})"
        "    (if (iszero tmp5) {(stop)} {(store 256 0 (add 100 loop1) 0) (continue loopid1 {(setvar loop1 (add 1 loop1))})})})}"
        "  loopid1 {(setvar loop1 0)})}");
    REQUIRE(u.size() == 2);
    REQUIRE(u[0].is(Op::WHILE, 4));
    CHECK(!is_true_cond(u[0][0]));
    CHECK(u[0][1].size() == 2);  // (the store, the continue: tmp5 gone)
    // the tests flat in the body (lot 7 puts the lines after an IF whose
    // branch ends after it): the same
    u = heads(
        "{(while (bool 1) {(if (iszero (storage 256 0 (add 100 loop1))) {(stop)} {})"
        "   (setvar tmp5 (lt loop1 (mask_shl 3 0 0 (calldataload 4))))"
        "   (if (iszero tmp5) {(stop)} {})"
        "   (store 256 0 (add 100 loop1) 0) (continue loopid1 {(setvar loop1 (add 1 loop1))})}"
        "  loopid1 {(setvar loop1 0)})}");
    REQUIRE(u.size() == 2);
    REQUIRE(u[0].is(Op::WHILE, 4));
    CHECK(!is_true_cond(u[0][0]));
    CHECK(u[0][1].size() == 2);
    // (X reading what's set between them: not merged - the first test the
    // loop's alone, the second in its body)
    const char* t =
        "{(while (bool 1) {(if (iszero (storage 256 0 (add 100 loop1))) {(return (sized 32 tmp5))}"
        "   {(setvar tmp5 (lt loop1 (mask_shl 3 0 0 (calldataload 4))))"
        "    (if (iszero tmp5) {(return (sized 32 tmp5))} {(store 256 0 (add 100 loop1) 0) (continue loopid1 {(setvar loop1 "
        "(add 1 loop1))})})})}"
        "  loopid1 {(setvar tmp5 7) (setvar loop1 0)})}";
    u = heads(t);
    Value w = loop_of(u, "loopid1");
    REQUIRE(!w.nil());
    CHECK(!is_true_cond(w[0]));
    CHECK(has_line(w[1], b));
}
