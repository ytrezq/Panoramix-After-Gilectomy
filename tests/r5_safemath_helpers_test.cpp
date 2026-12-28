// Round 5, package 19: the functions of `def SafeMath:` say what they do for
// every a and b (a site whose operands are the same value, or whose checks
// lost a param to a number, calls a function made from a site of free
// operands, or keeps its checks), and a message that one function only
// reverts with stays that function's require (c00602, c00732, c00825,
// c00855 of the review's tranche 2). Every rewrite is run by the trace
// machine against the original on concrete calls.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "algebra/construct.hpp"
#include "algebra/identity.hpp"
#include "analysis/safemath.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
#include "simplify/internal.hpp"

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

FunctionInfo fn_of(Value body, u32 selector)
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
Value cd(i64 off) { return mk(Op::CALLDATALOAD, Value::small(off)); }
Value st(i64 slot) { return mk(Op::STORAGE, Value::small(256), Value::small(0), Value::small(slot)); }
Value store(i64 slot, Value v) { return mk(Op::STORE, Value::small(256), Value::small(0), Value::small(slot), v); }
Value stop() { return V("(stop)"); }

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

// calls of words that overflow and words that don't, in every pair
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
        Word256{{0, 0, 1, 0}},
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

bool mentions(Value v, Op op)
{
    if (v.is(op))
        return true;
    for (const Value c : v.children())
        if (c.is_node() && mentions(c, op))
            return true;
    return false;
}

// the SAFEMATH calls of v: (function, a, b)
void calls_of(Value v, std::vector<Value>& out)
{
    if (v.is(Op::SAFEMATH))
        out.push_back(v);
    for (const Value c : v.children())
        if (c.is_node())
            calls_of(c, out);
}

Value p0() { return Value::name(NameKind::SAFEMATH_PARAM, 0); }
Value p1() { return Value::name(NameKind::SAFEMATH_PARAM, 1); }

// solidity >= 0.8's checked a * b: b != a * b / a where a isn't 0, Panic(0x11)
Value mul_check(Value a, Value b)
{
    const Value prod = alg::mul(a, b);
    return check(alg::band(alg::iszero(alg::cmp(Op::EQ, b, alg::div(prod, a))), alg::to_bool(a)), panic_line(0x11));
}

}  // namespace

TEST_CASE("r5 safemath: x * x calls the function of a product of two values (c00855's mul(rate, rate))")
{
    Fixture fx;
    const Value x = cd(4), y = cd(36), z = st(5);
    const Value sq = alg::mul(z, z);
    REQUIRE(sq.is(Op::MUL));
    const Value free_body = tr({mul_check(x, y), store(1, alg::mul(x, y)), stop()});
    const Value same_body = tr({mul_check(z, z), store(1, sq), stop()});
    SUBCASE("with a function of a free product: that one, its checks a and b's")
    {
        Rewritten r = rewrite({fn_of(free_body, 0x11111111), fn_of(same_body, 0x22222222)});
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        const Table::Fn& f = r.table->fns[0];
        CHECK(f.op == Table::Arith::Mul);
        CHECK(f.params == 2);
        // b != a * b / a and a: the check of a * b for every a and b
        REQUIRE(f.checks.size() == 1);
        CHECK(alg::same_value(f.checks[0].cond, alg::band(alg::iszero(alg::cmp(Op::EQ, p1(), alg::div(alg::mul(p0(), p1()), p0()))), alg::to_bool(p0()))));
        std::vector<Value> cs;
        calls_of(r.after[1].trace, cs);
        REQUIRE(cs.size() == 1);
        CHECK(cs[0][0] == Value::small(0));
        CHECK(cs[0][1] == z);
        CHECK(cs[0][2] == z);
        CHECK_FALSE(mentions(r.after[1].trace, Op::IF));
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("alone: the function of a product, its check the exact one of every a and b (r12)")
    {
        Rewritten r = rewrite({fn_of(same_body, 0x22222222)});
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        const Table::Fn& f = r.table->fns[0];
        CHECK(f.op == Table::Arith::Mul);
        REQUIRE(f.checks.size() == 1);
        // (b != a * b / a and a: what a check of z alone, `z != z * z / z and z`, says of its one word)
        CHECK(alg::same_value(f.checks[0].cond, alg::band(alg::iszero(alg::cmp(Op::EQ, p1(), alg::div(alg::mul(p0(), p1()), p0()))), alg::to_bool(p0()))));
        std::vector<Value> cs;
        calls_of(r.after[0].trace, cs);
        REQUIRE(cs.size() == 1);
        CHECK(cs[0][1] == z);
        CHECK(cs[0][2] == z);
        same_runs(r.before, r.after, r.table.get());
    }
}

TEST_CASE("r5 safemath: a number folded into the checks (x + (2^256 - 1) checked as x > 0)")
{
    Fixture fx;
    const Value x = st(5), y = cd(4), w = cd(36);
    const Value minus1 = Value::small(-1);
    // a + b checked as a > ~b: with b the largest word, a > 0
    const Value vanished = tr({check(alg::cmp(Op::GT, x, alg::bnot(minus1)), panic_line(0x11)), store(1, alg::add(x, minus1)), stop()});
    REQUIRE(vanished[0][0] == alg::cmp(Op::GT, x, Value::small(0)));
    SUBCASE("alone: the function of a sum, its check the exact one of every a and b (r12)")
    {
        // (not `a > 0`, true of this b only: a function whose text says so
        // would fail for every a > 0)
        Rewritten r = rewrite({fn_of(vanished, 0x11111111)});
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        CHECK(r.table->fns[0].op == Table::Arith::Add);
        REQUIRE(r.table->fns[0].checks.size() == 1);
        for (const auto& [a, b] : {std::pair{u64(1), u64(1)}, std::pair{u64(7), u64(0)}}) {
            // (its check passes where a + b is no overflow)
            const Value from[] = {p0(), p1()}, to[] = {Value::small(i64(a)), Value::small(i64(b))};
            CHECK(alg::normalize(simplify::substitute(r.table->fns[0].checks[0].cond, from, to)) == Value::small(0));
        }
        std::vector<Value> cs;
        calls_of(r.after[0].trace, cs);
        REQUIRE(cs.size() == 1);
        CHECK(cs[0][2] == minus1);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("with a free sum's function: that one")
    {
        const Value free_body = tr({check(alg::cmp(Op::GT, y, alg::bnot(w)), panic_line(0x11)), store(1, alg::add(y, w)), stop()});
        Rewritten r = rewrite({fn_of(free_body, 0x11111111), fn_of(vanished, 0x22222222)});
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        CHECK(r.table->fns[0].op == Table::Arith::Add);
        CHECK(alg::same_value(r.table->fns[0].checks[0].cond, alg::cmp(Op::GT, p0(), alg::bnot(p1()))));
        std::vector<Value> cs;
        calls_of(r.after[1].trace, cs);
        REQUIRE(cs.size() == 1);
        CHECK(cs[0][2] == minus1);
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("2^96 * x checked as x == address(x): the check stays")
    {
        const Value k = EvmInt::pow2(96).value();
        const Value prod = alg::mul(k, y);
        const Value q = alg::div(prod, k);
        // (the algebra makes the quotient the low bits of y)
        REQUIRE_FALSE(q.is(Op::DIV));
        const Value body = tr({check(alg::iszero(alg::cmp(Op::EQ, q, y)), revert_line(None)), store(1, prod), stop()});
        Rewritten r = rewrite({fn_of(body, 0x11111111)});
        CHECK_FALSE(r.table);
        CHECK(r.after[0].trace == body);
        same_runs(r.before, r.after, r.table.get());
    }
}

TEST_CASE("r5 safemath: a number's site calls the free function that checks what it checks")
{
    Fixture fx;
    const Value x = cd(4), y = cd(36), k = Value::small(1000000000);
    // 10^9 * y: b != a * b / a, the `and a` true of 10^9 folded away
    const Value prod = alg::mul(k, y);
    const Value cond = alg::iszero(alg::cmp(Op::EQ, y, alg::div(prod, k)));
    const Value constant_body = tr({check(cond, panic_line(0x11)), store(5, prod), stop()});
    Rewritten r = rewrite({fn_of(tr({mul_check(x, y), store(1, alg::mul(x, y)), stop()}), 0x11111111),
                           fn_of(constant_body, 0x22222222)});
    REQUIRE(r.table);
    CHECK(r.table->fns.size() == 1);
    CHECK_FALSE(mentions(r.after[1].trace, Op::IF));
    same_runs(r.before, r.after, r.table.get());
}

TEST_CASE("r5 safemath: a message one function only reverts with stays its require (c00602, c00732, c00825)")
{
    Fixture fx;
    const Value a = st(5), b = cd(4);
    const Value body = tr({check(alg::cmp(Op::GT, b, a), revert_line(error_data("The maximum decimal cannot exceed 18"))),
                           store(5, alg::sub(a, b)), stop()});
    SUBCASE("one function: the check and the difference as they are")
    {
        Rewritten r = rewrite({fn_of(body, 0x11111111)});
        CHECK_FALSE(r.table);
        CHECK(r.after[0].trace == body);
    }
    SUBCASE("one function, two sites: both as they are")
    {
        const Value c = cd(36);
        const Value two = tr({check(alg::cmp(Op::GT, b, a), revert_line(error_data("Invalid slice range"))), store(5, alg::sub(a, b)),
                              check(alg::cmp(Op::GT, c, st(1)), revert_line(error_data("Invalid slice range"))),
                              store(1, alg::sub(st(1), c)), stop()});
        Rewritten r = rewrite({fn_of(two, 0x11111111)});
        CHECK_FALSE(r.table);
        CHECK(r.after[0].trace == two);
    }
    SUBCASE("one function, three sites: a library's - its function, the message in it")
    {
        const Value c = cd(36), d = cd(68);
        const Value three = tr({check(alg::cmp(Op::GT, b, a), revert_line(error_data("SafeMath: subtraction overflow"))), store(5, alg::sub(a, b)),
                                check(alg::cmp(Op::GT, c, st(1)), revert_line(error_data("SafeMath: subtraction overflow"))),
                                store(1, alg::sub(st(1), c)),
                                check(alg::cmp(Op::GT, d, st(2)), revert_line(error_data("SafeMath: subtraction overflow"))),
                                store(2, alg::sub(st(2), d)), stop()});
        Rewritten r = rewrite({fn_of(three, 0x11111111)});
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        CHECK_FALSE(r.table->fns[0].checks[0].message);
        CHECK_FALSE(mentions(r.after[0].trace, Op::IF));
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("two functions: a function of the contract's, the message in it")
    {
        Rewritten r = rewrite({fn_of(body, 0x11111111), fn_of(body, 0x22222222)});
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        CHECK(r.table->fns[0].checks[0].kind == Table::Fail::Error);
        CHECK_FALSE(r.table->fns[0].checks[0].message);
        CHECK_FALSE(mentions(r.after[0].trace, Op::IF));
        same_runs(r.before, r.after, r.table.get());
    }
    SUBCASE("a panic's check of the same function folds without the message")
    {
        const Value c = cd(36);
        const Value both = tr({check(alg::cmp(Op::GT, b, a), revert_line(error_data("Insufficient Balance"))), store(5, alg::sub(a, b)),
                               check(alg::cmp(Op::GT, c, st(1)), panic_line(0x11)), store(1, alg::sub(st(1), c)), stop()});
        Rewritten r = rewrite({fn_of(both, 0x11111111)});
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        CHECK(r.table->fns[0].checks[0].kind == Table::Fail::Panic);
        CHECK(r.after[0].trace[0] == both[0]);
        same_runs(r.before, r.after, r.table.get());
    }
}
