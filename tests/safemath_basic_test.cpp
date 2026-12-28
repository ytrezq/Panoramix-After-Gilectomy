// Lot 8: SafeMath (src/analysis/safemath.hpp) on hand-made asts - the checks
// of OpenZeppelin's SafeMath, ds-math, solidity >= 0.8, their table, the
// lines they don't move past - and every rewrite run by the trace machine
// (SAFEMATH from the table) against the original on concrete calls.
#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "algebra/construct.hpp"
#include "analysis/safemath.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
#include "output/output.hpp"
#include "output/print.hpp"

using namespace pan;
using Table = SafeMathTable;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    Fixture()
    {
        init();
        budget.attach_thread();
        ctx = Context::create(budget);
        scope.emplace(*ctx);
    }
    ~Fixture()
    {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

constexpr u32 SEL = 0x12345678;

FunctionInfo fn_of(Value body, u32 selector = SEL)
{
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = selector;
    f.entry.selector = selector;
    f.entry.checks = mk_list({});
    f.entry.entry_lines = mk_trace({});
    f.trace = body;
    return f;
}

// Error(string) of a message, as the compilers write it: the selector, the
// offset, the length, the text in words
Value error_data(std::string_view msg)
{
    std::vector<Value> parts{mk(Op::SIZED, Value::small(4), Value::small(0x08c379a0)),
                             mk(Op::SIZED, Value::small(32), Value::small(32)),
                             mk(Op::SIZED, Value::small(32), Value::small(i64(msg.size())))};
    for (usize k = 0; k < msg.size(); k += 32) {
        u8 w[32] = {};
        for (usize j = 0; j < 32 && k + j < msg.size(); ++j)
            w[j] = u8(msg[k + j]);
        parts.push_back(mk(Op::SIZED, Value::small(32), Word256::from_be(std::span<const u8>(w, 32)).to_value()));
    }
    return mk(Op::DATA, std::span<const Value>(parts.data(), parts.size()));
}

Value revert_line(Value data) { return mk(Op::REVERT, data); }
Value panic_line(i64 code)
{
    return mk(Op::REVERT, mk(Op::DATA, mk(Op::SIZED, Value::small(4), Value::small(0x4e487b71)),
                             mk(Op::SIZED, Value::small(32), Value::small(code))));
}
Value tr(std::initializer_list<Value> lines) { return mk_trace(lines); }
Value check(Value cond, Value fail) { return mk(Op::IF, cond, tr({fail}), tr({})); }

std::vector<u8> word_bytes(const Word256& w)
{
    std::vector<u8> b(32);
    w.to_be(b.data());
    return b;
}

struct Call {
    std::vector<u8> calldata;
    Word256 slot1, slot5;
};

std::vector<Call> calls(u32 selector)
{
    const std::vector<Word256> words = {
        Word256::of(0),
        Word256::of(1),
        Word256::of(2),
        Word256::of(1000),
        Word256{{~u64(0), ~u64(0), ~u64(0), ~u64(0)}},
        Word256{{0, 0, 0, u64(1) << 63}},
        Word256{{0, 0, u64(1) << 63, 0}},
        Word256{{12345, 0, 0, 0}},
    };
    std::vector<Call> out;
    for (usize i = 0; i < words.size(); ++i)
        for (usize j = 0; j < words.size(); ++j) {
            Call c;
            c.calldata = {u8(selector >> 24), u8(selector >> 16), u8(selector >> 8), u8(selector)};
            for (const usize k : {i, j, (i + j) % words.size()}) {
                const auto b = word_bytes(words[k]);
                c.calldata.insert(c.calldata.end(), b.begin(), b.end());
            }
            c.slot1 = words[(i * 3 + j) % words.size()];
            c.slot5 = words[(j * 5 + i + 1) % words.size()];
            out.push_back(c);
        }
    return out;
}

exec::Outcome run(std::span<const FunctionInfo> fns, const SafeMathTable* table, const Call& c,
                  std::vector<exec::SimpleHost::Effect>& effects)
{
    exec::Program p;
    p.functions = fns;
    p.safemath = table;
    exec::Machine m(p);
    exec::SimpleHost h;
    h.calldata = c.calldata;
    h.call_env.caller = Word256::of(0xca11e7);
    h.storage[Word256::of(1)] = c.slot1;
    h.storage[Word256::of(5)] = c.slot5;
    exec::Outcome o = m.call(h);
    effects = h.effects;
    return o;
}

// the rewritten functions do what the originals did, on every call
void same_runs(const std::vector<FunctionInfo>& orig, const std::vector<FunctionInfo>& done, const SafeMathTable* table)
{
    for (const FunctionInfo& f : orig)
        for (const Call& c : calls(f.selector)) {
            std::vector<exec::SimpleHost::Effect> e1, e2;
            const exec::Outcome a = run(orig, nullptr, c, e1);
            const exec::Outcome b = run(done, table, c, e2);
            INFO(exec::status_name(a.status) << " vs " << exec::status_name(b.status) << " " << b.note);
            CHECK(a.status == b.status);
            CHECK(a.data == b.data);
            CHECK(e1 == e2);
            CHECK(a.halted());
        }
}

struct Rewritten {
    std::vector<FunctionInfo> before, after;
    std::shared_ptr<const SafeMathTable> table;
};

Rewritten rewrite(std::vector<FunctionInfo> fns)
{
    Rewritten r;
    r.before = fns;
    r.after = std::move(fns);
    ContractShared shared;
    r.table = safemath::rewrite(r.after, {}, shared);
    return r;
}

Value cd(i64 off) { return mk(Op::CALLDATALOAD, Value::small(off)); }
Value st(i64 slot) { return mk(Op::STORAGE, Value::small(256), Value::small(0), Value::small(slot)); }
Value store(i64 slot, Value v) { return mk(Op::STORE, Value::small(256), Value::small(0), Value::small(slot), v); }
Value stop() { return V("(stop)"); }

bool mentions(Value v, Value x)
{
    if (v == x)
        return true;
    for (const Value c : v.children())
        if (mentions(c, x))
            return true;
    return false;
}
bool mentions(Value v, Op op)
{
    if (v.is(op))
        return true;
    for (const Value c : v.children())
        if (c.is_node() && mentions(c, op))
            return true;
    return false;
}

}  // namespace

TEST_CASE("safemath: OpenZeppelin's sub and add, with messages")
{
    Fixture fx;
    const Value a = st(5), b = cd(4);
    const Value diff = alg::sub(a, b);
    const Value sum = alg::add(cd(36), st(1));
    const Value body = tr({check(alg::cmp(Op::GT, b, a), revert_line(error_data("SafeMath: subtraction overflow"))),
                           store(5, diff),
                           check(alg::cmp(Op::LT, sum, st(1)), revert_line(error_data("SafeMath: addition overflow"))),
                           store(1, sum), stop()});
    // (two functions: a message one function only reverts with stays its require)
    Rewritten r = rewrite({fn_of(body), fn_of(body, 0x22222222)});
    REQUIRE(r.table);
    REQUIRE(r.table->fns.size() == 2);
    CHECK(r.table->fns[0].op == Table::Arith::Add);
    CHECK(r.table->fns[1].op == Table::Arith::Sub);
    CHECK(r.table->fns[1].checks.size() == 1);
    CHECK(r.table->fns[1].checks[0].kind == Table::Fail::Error);
    CHECK_FALSE(r.table->fns[1].checks[0].message);
    CHECK(r.table->fns[1].result == alg::sub(Value::name(NameKind::SAFEMATH_PARAM, 0), Value::name(NameKind::SAFEMATH_PARAM, 1)));
    CHECK_FALSE(mentions(r.after[0].trace, Op::IF));
    CHECK(mentions(r.after[0].trace, Op::SAFEMATH));
    same_runs(r.before, r.after, r.table.get());
}

TEST_CASE("safemath: the folded forms - REQUIRE, ASSERT, an IF whose other branch goes on")
{
    Fixture fx;
    const Value sum = alg::add(cd(4), st(1));
    SUBCASE("require")
    {
        const Value body = tr({mk(Op::REQUIRE, alg::cmp(Op::GE, sum, st(1))), store(1, sum), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].checks[0].kind == Table::Fail::Revert);
        CHECK_FALSE(mentions(r.after[0].trace, Op::REQUIRE));
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("assert (solidity < 0.5's invalid)")
    {
        const Value body = tr({mk(Op::ASSERT, alg::cmp(Op::GE, sum, cd(4))), store(1, sum), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].checks[0].kind == Table::Fail::Invalid);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("unfolded: the use in the branch that goes on")
    {
        const Value body = tr({mk(Op::IF, alg::cmp(Op::LT, sum, st(1)), tr({revert_line(None)}), tr({store(1, sum), stop()}))});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK_FALSE(mentions(r.after[0].trace, Op::IF));
        same_runs(r.before, r.after, r.table.get());
    }
}

TEST_CASE("safemath: the same check in two places, other messages: a message parameter")
{
    Fixture fx;
    auto fn = [&](u32 sel, i64 slot, std::string_view msg) {
        const Value diff = alg::sub(st(slot), cd(4));
        return fn_of(tr({check(alg::cmp(Op::GT, cd(4), st(slot)), revert_line(error_data(msg))), store(slot, diff), stop()}), sel);
    };
    Rewritten r = rewrite({fn(0x11111111, 1, "ERC20: burn amount exceeds balance"), fn(0x22222222, 5, "SafeMath: subtraction overflow")});
    REQUIRE(r.table);
    REQUIRE(r.table->fns.size() == 1);
    CHECK(r.table->fns[0].messages == 1);
    CHECK(r.table->fns[0].checks[0].message == 0u);
    CHECK(r.table->fns[0].checks[0].fail.nil());
    same_runs(r.before, r.after, r.table.get());
}

TEST_CASE("safemath: mul, div, solidity >= 0.8's panics, inc")
{
    Fixture fx;
    const Value a = cd(4), b = cd(36);
    SUBCASE("OpenZeppelin's mul: a == 0 or a * b / a == b")
    {
        const Value prod = alg::mul(a, b);
        const Value cond = alg::band(a, alg::iszero(alg::cmp(Op::EQ, alg::div(prod, a), b)));
        const Value body = tr({check(cond, revert_line(error_data("SafeMath: multiplication overflow"))), store(1, prod), stop()});
        Rewritten r = rewrite({fn_of(body), fn_of(body, 0x22222222)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Mul);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("solidity >= 0.8's mul: b == a * b / a unless a is 0 - a a product of two")
    {
        const Value a2 = alg::mul(cd(4), cd(68));
        const Value prod = alg::mul(a2, b);
        const Value cond = alg::band(alg::iszero(alg::cmp(Op::EQ, b, alg::div(prod, a2))), alg::to_bool(a2));
        const Value body = tr({check(cond, panic_line(0x11)), store(1, prod), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Mul);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("a product the algebra distributed: (x - y) * 997")
    {
        const Value a2 = alg::sub(st(1), a);
        const Value prod = alg::mul(a2, Value::small(997));
        CHECK(prod.is(Op::ADD));
        const Value cond = alg::band(alg::to_bool(a2), alg::iszero(alg::cmp(Op::EQ, alg::div(prod, a2), Value::small(997))));
        const Value body = tr({check(cond, panic_line(0x11)), store(5, prod), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Mul);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("x - (y - 1) checked against x (the algebra's sum)")
    {
        const Value res = alg::add({Value::small(1), alg::neg(b), a});
        const Value body = tr({check(alg::cmp(Op::GT, res, a), panic_line(0x11)), store(1, res), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Sub);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("an addition of a difference: x + (y - z), the sum checked against x")
    {
        const Value sum = alg::add({st(1), b, alg::neg(cd(68))});
        const Value body = tr({mk(Op::ASSERT, alg::cmp(Op::GE, sum, st(1))), store(1, sum), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Add);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("div by zero, Panic(0x12)")
    {
        const Value q = alg::div(a, b);
        const Value body = tr({check(alg::iszero(b), panic_line(0x12)), store(1, q), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Div);
        CHECK(r.table->fns[0].checks[0].kind == Table::Fail::Panic);
        CHECK(r.table->fns[0].checks[0].panic == 0x12);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("a + 1, Panic(0x11)")
    {
        const Value inc = alg::add(Value::small(1), st(1));
        const Value body = tr({check(alg::cmp(Op::EQ, st(1), alg::bnot(Value::small(0))), panic_line(0x11)), store(1, inc), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Inc);
        CHECK(r.table->fns[0].params == 1);
        same_runs(r.before, r.after, r.table.get());
    }
}

TEST_CASE("safemath: checks that fail alike - a call put past another operation's check")
{
    Fixture fx;
    const Value a = cd(4), b = cd(36), c = cd(68);
    const Value sum = alg::add(a, st(1));
    const Value prod = alg::mul(b, c);
    const Value ck_mul =
        check(alg::band(alg::iszero(alg::cmp(Op::EQ, c, alg::div(prod, b))), alg::to_bool(b)), panic_line(0x11));
    SUBCASE("the same panic: both calls (solidity >= 0.8's add, then mul, used together)")
    {
        const Value ck_add = check(alg::cmp(Op::GT, st(1), sum), panic_line(0x11));
        const Value body = tr({ck_add, ck_mul, mk(Op::LOG2, None, sum, prod), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns.size() == 2);
        CHECK_FALSE(mentions(r.after[0].trace, Op::IF));
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("another failure: the first check stays (the order of the two failures kept)")
    {
        const Value ck_add = check(alg::cmp(Op::GT, st(1), sum), revert_line(error_data("SafeMath: addition overflow")));
        const Value body = tr({ck_add, ck_mul, mk(Op::LOG2, None, sum, prod), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        CHECK(r.table->fns[0].op == Table::Arith::Mul);
        CHECK(mentions(r.after[0].trace, Op::IF));
        same_runs(r.before, r.after, r.table.get());
    }
}

TEST_CASE("safemath: past a loop that ends and can't fail (a copy loop where another build has MCOPY)")
{
    Fixture fx;
    const Value a = st(5), b = cd(4);
    const Value diff = alg::sub(a, b);
    const Value ck = check(alg::cmp(Op::GT, b, a), panic_line(0x11));
    SUBCASE("a loop of four words: the call past it")
    {
        const Value loop = V("(while (lt loop0 4) {(setmem (range (add 64 (mul 32 loop0)) 32) (sized 32 loop0)) (continue "
                             "loopid1 {(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})");
        const Value body = tr({ck, loop, store(5, diff), mk(Op::RETURN, V("(mem (range 64 128))"))});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Sub);
        CHECK_FALSE(mentions(r.after[0].trace, Op::IF));
        CHECK(mentions(r.after[0].trace, Op::WHILE));
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("a loop with a branch of its own and a nested loop, each bounded")
    {
        const Value loop = V("(while (lt loop0 3) {(if (lt loop0 1) {(setmem (range 0 32) (sized 32 7))} {(setmem (range 32 32) (sized 32 9))}) "
                             "(while (lt loop1 2) {(setmem (range (add 64 (mul 32 loop1)) 32) (sized 32 loop0)) (continue "
                             "loopid2 {(setvar loop1 (add 1 loop1))})} loopid2 {(setvar loop1 0)}) (continue loopid1 {(setvar "
                             "loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})");
        const Value body = tr({ck, loop, store(5, diff), mk(Op::RETURN, V("(mem (range 0 128))"))});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        // (the check gone: the loop first)
        CHECK(r.after[0].trace[0] == loop);
        CHECK(mentions(r.after[0].trace, Op::SAFEMATH));
        same_runs(r.before, r.after, r.table.get());
    }
    // (r12: where the call can't be put at the use, the check is its call where
    // it stands, the result in a variable)
    const auto before_loop = [&](const Rewritten& r, Value loop) {
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Sub);
        const Value t = r.after[0].trace;
        REQUIRE(t.size() == 4);
        REQUIRE(t[0].is(Op::SETVAR, 2));
        CHECK(t[0][1].is(Op::SAFEMATH));
        CHECK(t[1] == loop);
        CHECK(t[2] == store(5, t[0][0]));
    };
    SUBCASE("a loop that may not end (its counter may wrap past a bound of any word): the call before it")
    {
        const Value loop = V("(while (lt loop0 (calldataload 36)) {(continue loopid1 {(setvar loop0 (add 32 loop0))})} "
                             "loopid1 {(setvar loop0 0)})");
        const Value body = tr({ck, loop, store(5, diff), stop()});
        Rewritten r = rewrite({fn_of(body)});
        before_loop(r, loop);
    }
    SUBCASE("a loop that may fail: the call before it")
    {
        const Value loop = V("(while (lt loop0 4) {(if (eq loop0 (calldataload 36)) {(revert None)} {}) (continue loopid1 "
                             "{(setvar loop0 (add 1 loop0))})} loopid1 {(setvar loop0 0)})");
        const Value body = tr({ck, loop, store(5, diff), stop()});
        Rewritten r = rewrite({fn_of(body)});
        before_loop(r, loop);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("a loop that changes what the check reads: the check stays before it")
    {
        const Value loop = V("(while (lt loop0 2) {(store 256 0 5 loop0) (continue loopid1 {(setvar loop0 (add 1 loop0))})} "
                             "loopid1 {(setvar loop0 0)})");
        const Value body = tr({ck, loop, store(1, diff), stop()});
        Rewritten r = rewrite({fn_of(body)});
        CHECK_FALSE(r.table);
        CHECK(r.after[0].trace == body);
    }
}

TEST_CASE("safemath: what stays as it is")
{
    Fixture fx;
    const Value sum = alg::add(cd(4), st(1));
    const Value ck = check(alg::cmp(Op::LT, sum, st(1)), revert_line(None));
    SUBCASE("a line that may fail between the check and the use: the call stays before it (r12)")
    {
        // (a call may write slot 1: the sum read past it isn't the one checked)
        const Value call = mk(Op::CALL, {Value::small(1), Value::leaf(Op::GAS, 1), Value::leaf(Op::CALLER), Value::small(0), None, None});
        const Value body = tr({ck, call, store(1, sum), stop()});
        Rewritten r = rewrite({fn_of(body)});
        CHECK_FALSE(r.table);
        CHECK(r.after[0].trace == body);
        // (of words nothing changes, it is)
        const Value words = alg::add(cd(4), cd(36));
        const Value line = check(alg::cmp(Op::LT, words, cd(4)), revert_line(None));
        Rewritten q = rewrite({fn_of(tr({line, call, store(1, words), stop()}))});
        REQUIRE(q.table);
        REQUIRE(q.after[0].trace.size() == 4);
        CHECK(q.after[0].trace[0].is(Op::SETVAR, 2));
        CHECK(q.after[0].trace[1] == call);
        CHECK(q.after[0].trace[2] == store(1, q.after[0].trace[0][0]));
        same_runs(q.before, q.after, q.table.get());
    }
    SUBCASE("a line between that changes what the check reads")
    {
        const Value body = tr({ck, store(1, Value::small(7)), store(2, sum), stop()});
        Rewritten r = rewrite({fn_of(body)});
        CHECK_FALSE(r.table);
        CHECK(r.after[0].trace == body);
    }
    SUBCASE("the result never used")
    {
        const Value body = tr({ck, store(2, cd(36)), stop()});
        Rewritten r = rewrite({fn_of(body)});
        CHECK_FALSE(r.table);
        CHECK(r.after[0].trace == body);
    }
    SUBCASE("two checks, the first's result used after the second: the order kept")
    {
        const Value sum2 = alg::add(cd(36), st(5));
        const Value ck2 = check(alg::cmp(Op::LT, sum2, st(5)), revert_line(error_data("second")));
        const Value body = tr({ck, ck2, mk(Op::LOG2, None, sum, sum2), stop()});
        Rewritten r = rewrite({fn_of(body)});
        same_runs(r.before, r.after, r.table.get());
    }
}

TEST_CASE("safemath: a use evaluated on some paths only keeps its check where it is")
{
    // lot 7's short_circuits makes `if not x: v = 0 else: v = y` v = x and y:
    // y is evaluated only where x isn't 0 - a check put in it would be run
    // only there (ListaStakeManager's skipDelegateOrNot: `stor203 - _param1`
    // checked before `maxBufferSize != 0 && ...`, Panic(0x11) whatever
    // maxBufferSize is)
    Fixture fx;
    const Value a = st(5), b = cd(4);
    const Value diff = alg::sub(a, b);
    const Value ck = check(alg::cmp(Op::LT, a, b), panic_line(0x11));
    const Value v1 = Value::name(NameKind::TMP, 1);
    const Value ret = mk(Op::RETURN, mk(Op::DATA, mk(Op::SIZED, Value::small(32), v1)));
    // (r12: the check is its call where it stands, evaluated in every run, and
    // y reads its result)
    const auto call_first = [&](const Rewritten& r) {
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        CHECK(r.table->fns[0].op == Table::Arith::Sub);
        const Value first = r.after[0].trace[0];
        REQUIRE(first.is(Op::SETVAR, 2));
        CHECK(first[1].is(Op::SAFEMATH));
        CHECK_FALSE(mentions(r.after[0].trace, diff));
        CHECK_FALSE(first[0] == v1);
    };
    SUBCASE("x and y: the use in y")
    {
        const Value body = tr({ck, mk(Op::SETVAR, v1, mk(Op::LAND, st(1), alg::cmp(Op::LE, diff, st(1)))), ret});
        Rewritten r = rewrite({fn_of(body)});
        call_first(r);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("x or y: the use in y")
    {
        const Value body = tr({ck, mk(Op::SETVAR, v1, mk(Op::LOR, st(1), alg::cmp(Op::GT, diff, st(1)))), ret});
        Rewritten r = rewrite({fn_of(body)});
        call_first(r);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("an if's condition x and y, a require's not x or y: the use in y")
    {
        const Value body = tr({ck, mk(Op::IF, mk(Op::LAND, st(1), alg::cmp(Op::LT, diff, Value::small(7))), tr({store(1, Value::small(1))}), tr({})),
                               mk(Op::REQUIRE, mk(Op::LOR, alg::iszero(st(1)), alg::cmp(Op::LT, diff, Value::small(9)))), stop()});
        Rewritten r = rewrite({fn_of(body)});
        call_first(r);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("the use in x, evaluated at once: the call")
    {
        const Value body = tr({ck, mk(Op::SETVAR, v1, mk(Op::LAND, alg::cmp(Op::LE, diff, st(1)), st(1))), ret});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Sub);
        CHECK_FALSE(mentions(r.after[0].trace, Op::IF));
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("a later use evaluated at once: the call there, the line before it raw")
    {
        const Value lazy = mk(Op::SETVAR, v1, mk(Op::LAND, st(1), alg::cmp(Op::LE, diff, st(1))));
        const Value body = tr({ck, lazy, store(2, diff), ret});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        REQUIRE(r.after[0].trace.size() == 3);
        CHECK(r.after[0].trace[0] == lazy);
        CHECK(mentions(r.after[0].trace[1], Op::SAFEMATH));
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("the other checks still fold: an add used at once, then the sub used in y")
    {
        // (the add's check put past the sub's: both Panic(0x11))
        const Value sum = alg::add(st(5), st(1));
        const Value ck_add = check(alg::cmp(Op::GT, st(5), alg::bnot(st(1))), panic_line(0x11));
        const Value x = alg::div(sum, Value::small(10));
        const Value body = tr({ck_add, ck, mk(Op::SETVAR, v1, mk(Op::LAND, x, alg::cmp(Op::LE, diff, x))), ret});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        // (r12: the sub's check its call too, before it)
        REQUIRE(r.table->fns.size() == 2);
        CHECK(r.table->fns[0].op == Table::Arith::Add);
        CHECK(r.table->fns[1].op == Table::Arith::Sub);
        REQUIRE(r.after[0].trace.size() == 3);
        CHECK_FALSE(mentions(r.after[0].trace, Op::IF));
        same_runs(r.before, r.after, r.table.get());
    }
}

TEST_CASE("safemath: a select of two checked sums, read again past the line that evaluated them")
{
    // min(a + b, c + d), branchless: the first line after the checks has both
    // calls where they revert with one data (else the one checked last is a
    // call, the other's check stays); a line past it one at most - each
    // prints the min it is
    Fixture fx;
    const Value x = alg::add(cd(4), st(1)), y = alg::add(cd(36), st(5));
    const Value ckx = check(alg::cmp(Op::LT, x, st(1)), panic_line(0x11));
    const Value cky = check(alg::cmp(Op::LT, y, st(5)), panic_line(0x11));
    const Value other = check(alg::cmp(Op::LT, y, st(5)), revert_line(error_data("y")));
    const Value least = mk(Op::XOR, y, mk(Op::MUL, mk(Op::LT, x, y), mk(Op::XOR, x, y)));
    const auto calls_in = [](Value v) {
        std::vector<Value> out;
        const auto walk = [&](auto&& self, Value e) -> void {
            if (!e.is_expr() && !e.is_list())
                return;
            if (e.is(Op::SAFEMATH) && std::find(out.begin(), out.end(), e) == out.end())
                out.push_back(e);
            for (const Value a : e.args())
                self(self, a);
        };
        walk(walk, v);
        return out.size();
    };
    const auto text = [](Value v, const Table* t) {
        return output::print_exp(v, output::TraceContext{nullptr, nullptr, false, nullptr, t}).substr(0, 4);
    };
    for (const bool alike : {true, false}) {
        const Value body = tr({alike ? cky : other, ckx, store(2, least), store(3, least), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        const Value t = r.after[0].trace;
        INFO(dump_trace(t));
        const u32 first = alike ? 0 : 1;
        REQUIRE(t.size() == first + 3);
        CHECK(calls_in(t[first]) == (alike ? 2 : 1));
        CHECK(calls_in(t[first + 1]) == 1);
        CHECK(text(t[first][3], r.table.get()) == "min(");
        CHECK(text(t[first + 1][3], r.table.get()) == "min(");
        same_runs(r.before, r.after, r.table.get());
    }
    {
        // in the branches of the if that evaluated them
        const Value body = tr({ckx, cky, mk(Op::IF, mk(Op::LT, cd(68), least), tr({store(2, least)}), tr({store(3, least)})), stop()});
        Rewritten r = rewrite({fn_of(body)});
        REQUIRE(r.table);
        const Value l = r.after[0].trace[0];
        REQUIRE(l.is(Op::IF, 3));
        CHECK(calls_in(l[0]) == 2);
        CHECK(text(l[1][0][3], r.table.get()) == "min(");
        CHECK(text(l[2][0][3], r.table.get()) == "min(");
        same_runs(r.before, r.after, r.table.get());
    }
}

TEST_CASE("safemath: a site's abstraction is proven, never sampled")
{
    Fixture fx;
    const Value a = cd(4), b = cd(36);
    SUBCASE("a * b + (a == 12345) checked as a product: random points can't tell it from a * b - it stays")
    {
        const Value res = alg::add(alg::mul(a, b), alg::cmp(Op::EQ, a, Value::small(12345)));
        const Value cond = alg::iszero(alg::cmp(Op::EQ, alg::div(res, a), b));
        const Value body = tr({check(cond, panic_line(0x11)), store(1, res), stop()});
        Rewritten r = rewrite({fn_of(body)});
        CHECK_FALSE(r.table);
        CHECK(r.after[0].trace == body);
        // a = 12345, b = 2: 24691 stored, where SafeMath.mul(a, b) would store 24690
        Call c{};
        c.calldata = {u8(SEL >> 24), u8(SEL >> 16), u8(SEL >> 8), u8(SEL)};
        for (const u64 w : {u64(12345), u64(2), u64(0)}) {
            const auto bytes = word_bytes(Word256::of(w));
            c.calldata.insert(c.calldata.end(), bytes.begin(), bytes.end());
        }
        std::vector<exec::SimpleHost::Effect> e1, e2;
        const exec::Outcome o1 = run(r.before, nullptr, c, e1);
        const exec::Outcome o2 = run(r.after, r.table.get(), c, e2);
        CHECK(o1.status == o2.status);
        CHECK(e1 == e2);
    }
    SUBCASE("the check and the use as a pass rebuilt them, terms out of the normal order: proven")
    {
        // (the normal form is a + st(1): a storage form or a SafeMath call put
        // in a sum by mk_like keeps its old place)
        const Value sum = mk(Op::ADD, st(1), a);
        REQUIRE(sum != alg::add(a, st(1)));
        const Value body = tr({check(mk(Op::LT, sum, st(1)), revert_line(error_data("SafeMath: addition overflow"))),
                               store(1, sum), stop()});
        Rewritten r = rewrite({fn_of(body), fn_of(body, 0x22222222)});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == Table::Arith::Add);
        CHECK_FALSE(mentions(r.after[0].trace, Op::IF));
        same_runs(r.before, r.after, r.table.get());
    }
}

// Error(string) of a message whose last word's bytes past the string are what
// memory held there (a revert that copies the string alone): stale
Value stale_error_data(std::string_view msg, Value stale)
{
    std::vector<Value> parts{mk(Op::SIZED, Value::small(4), Value::small(0x08c379a0)),
                             mk(Op::SIZED, Value::small(32), Value::small(32)),
                             mk(Op::SIZED, Value::small(32), Value::small(i64(msg.size())))};
    usize k = 0;
    for (; k + 32 <= msg.size(); k += 32) {
        u8 w[32];
        for (usize j = 0; j < 32; ++j)
            w[j] = u8(msg[k + j]);
        parts.push_back(mk(Op::SIZED, Value::small(32), Word256::from_be(std::span<const u8>(w, 32)).to_value()));
    }
    const usize rest = msg.size() - k;
    REQUIRE(rest > 0);
    parts.push_back(mk(Op::SIZED, Value::small(i64(rest)), mk_bytes(std::span<const u8>(
                                                                  reinterpret_cast<const u8*>(msg.data() + k), rest))));
    parts.push_back(mk(Op::SIZED, Value::small(i64(32 - rest)), stale));
    return mk(Op::DATA, std::span<const Value>(parts.data(), parts.size()));
}

TEST_CASE("safemath: revert data past the message that memory held - each call's, said where it is")
{
    // (c00034, gmx's Vault: SafeMath.mul's revert copies the 33 bytes of its
    // message, the 31 after them a word written before - the call's
    // arguments - where the text said `'SafeMath: multiplication overflow'`,
    // zeroes)
    Fixture fx;
    const std::string_view msg = "SafeMath: multiplication overflow";
    const Value stale = stale_error_data(msg, st(5));
    CHECK_FALSE(output::detail::error_message_text(stale));
    CHECK(output::detail::error_message_text(error_data(msg)) == std::string("'") + std::string(msg) + "'");
    auto fn = [&](u32 sel, i64 slot, Value data) {
        const Value a = cd(4), b = cd(36), prod = alg::mul(a, b);
        const Value cond = alg::band(a, alg::iszero(alg::cmp(Op::EQ, alg::div(prod, a), b)));
        return fn_of(tr({check(cond, revert_line(data)), store(slot, prod), stop()}), sel);
    };
    SUBCASE("the same stale data at every site: still each call's data")
    {
        Rewritten r = rewrite({fn(0x11111111, 1, stale), fn(0x22222222, 1, stale)});
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        CHECK(r.table->fns[0].messages == 1);
        CHECK(r.table->fns[0].checks[0].message == 0u);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("the exact encoding: the message is the function's")
    {
        Rewritten r = rewrite({fn(0x11111111, 1, error_data(msg)), fn(0x22222222, 1, error_data(msg))});
        REQUIRE(r.table);
        CHECK(r.table->fns[0].messages == 0);
        CHECK_FALSE(r.table->fns[0].checks[0].message);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("a line between the check and the use changes what the data reads: the check stays")
    {
        const Value a = cd(4), b = cd(36), prod = alg::mul(a, b);
        const Value cond = alg::band(a, alg::iszero(alg::cmp(Op::EQ, alg::div(prod, a), b)));
        const Value body = tr({check(cond, revert_line(stale)), store(5, cd(68)), store(1, prod), stop()});
        Rewritten r = rewrite({fn_of(body)});
        CHECK(r.after[0].trace == body);
        same_runs(r.before, r.after, r.table.get());
    }
}

TEST_CASE("safemath: calls that may fail otherwise keep the order of their checks")
{
    // (c00582, harvest's AaveFoldStrategy: min(supplied.sub(collateral.div(n)),
    // amount.add(toRepay)) - the checks div, sub, add in the code, the text
    // min(SafeMath.add(..), SafeMath.sub(.., SafeMath.div(..))) evaluated the
    // add first: Panic(0x11) where the code fails with Panic(0x12))
    Fixture fx;
    const Value a = cd(4), x = cd(36), z = cd(68), w = st(1), v = st(5);
    const Value quo = alg::div(w, z), diff = alg::sub(v, quo), sum = alg::add(a, x);
    const Value body = tr({check(alg::iszero(z), panic_line(0x12)), check(alg::cmp(Op::GT, quo, v), panic_line(0x11)),
                           check(alg::cmp(Op::LT, sum, a), panic_line(0x11)),
                           store(1, mk(Op::MIN, sum, diff)),  // (the sum first, as the algebra may sort them)
                           stop()});
    Rewritten r = rewrite({fn_of(body)});
    REQUIRE(r.table);
    CHECK(mentions(r.after[0].trace, Op::SAFEMATH));
    // the calldata of call (max, max, 0): z is 0 and a + x wraps - both fail
    same_runs(r.before, r.after, r.table.get());
}
