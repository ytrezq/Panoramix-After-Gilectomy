// Round 12, package 9: the functions of `def SafeMath:` true on their own
// (T4: c00024's and c00469's mul3, c00166's mul - `b != a * b / a` failing for
// a = 0 - made of sites whose a isn't 0), and the checks no call reached (T22)
// made calls where they stand: the result of a checked operation named, read
// by its name past the check. Every rewrite is run by the trace machine
// against the original on concrete calls.
#include <doctest/doctest.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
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

FunctionInfo fn_of(Value body, u32 selector = 0x11111111)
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

Value panic_line(i64 code)
{
    return mk(Op::REVERT, mk(Op::DATA, mk(Op::SIZED, Value::small(4), Value::small(0x4e487b71)),
                             mk(Op::SIZED, Value::small(32), Value::small(code))));
}
Value revert_line() { return mk(Op::REVERT, None); }
// Error(string) of a text of 33 bytes whose last word memory fills, from at on
// (a revert that copies the string alone: c00938's multiplication overflow)
Value stale_line(Value at)
{
    const std::string_view msg = "SafeMath: multiplication overflow";
    const auto part = [&](usize from, usize n) { return mk_bytes(std::span<const u8>(reinterpret_cast<const u8*>(msg.data() + from), n)); };
    return mk(Op::REVERT, mk(Op::DATA, mk(Op::SIZED, Value::small(4), Value::small(0x08c379a0)), mk(Op::SIZED, Value::small(32), Value::small(32)),
                             mk(Op::SIZED, Value::small(32), Value::small(33)), mk(Op::SIZED, Value::small(32), part(0, 32)),
                             mk(Op::SIZED, Value::small(1), part(32, 1)), mk(Op::MEM, mk(Op::RANGE, at, Value::small(31)))));
}
// a place in memory a word says, below 256
Value low(Value v) { return alg::band(v, Value::small(255)); }
Value setmem(Value at, Value v) { return mk(Op::SETMEM, mk(Op::RANGE, at, Value::small(32)), v); }
Value tr(std::initializer_list<Value> lines) { return mk_trace(lines); }
Value check(Value cond, Value fail) { return mk(Op::IF, cond, tr({fail}), tr({})); }
Value cd(i64 off) { return mk(Op::CALLDATALOAD, Value::small(off)); }
Value st(i64 slot) { return mk(Op::STORAGE, Value::small(256), Value::small(0), Value::small(slot)); }
Value store(i64 slot, Value v) { return mk(Op::STORE, Value::small(256), Value::small(0), Value::small(slot), v); }
Value tmp(u32 n) { return Value::name(NameKind::TMP, n); }
Value set(u32 n, Value v) { return mk(Op::SETVAR, tmp(n), v); }
Value stop() { return V("(stop)"); }
Value ret(Value v) { return mk(Op::RETURN, mk(Op::SIZED, Value::small(32), v)); }
// a call of an account, nothing sent
Value call(i64 id) { return V("(call " + std::to_string(id) + " gas 0xdead 0 None None)"); }

Value ne(Value x, Value y) { return alg::iszero(alg::cmp(Op::EQ, x, y)); }
// a * b wrapped: b != a * b / a and a - solidity's check since 0.8
Value wraps(Value a, Value b) { return alg::band(ne(b, alg::div(alg::mul(a, b), a)), alg::to_bool(a)); }
Value mul_check(Value a, Value b) { return check(wraps(a, b), panic_line(0x11)); }
Value add_check(Value a, Value b) { return check(alg::cmp(Op::GT, a, alg::add(a, b)), panic_line(0x11)); }
Value sub_check(Value a, Value b) { return check(alg::cmp(Op::GT, alg::sub(a, b), a), panic_line(0x11)); }
Value div_check(Value b) { return check(alg::iszero(b), panic_line(0x12)); }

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
        for (usize j = 0; j < words.size(); ++j)
            for (usize k = 0; k < words.size(); k += 2) {
                Call c;
                c.calldata = {u8(selector >> 24), u8(selector >> 16), u8(selector >> 8), u8(selector)};
                for (const usize w : {i, j, k}) {
                    u8 b[32];
                    words[w].to_be(b);
                    c.calldata.insert(c.calldata.end(), b, b + 32);
                }
                c.slot1 = words[(i * 3 + j + k) % words.size()];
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
    h.call_answer = exec::CallResult{true, std::vector<u8>(32, 7)};
    exec::Outcome o = m.call(h);
    effects = h.effects;
    return o;
}

struct Rewritten {
    std::vector<FunctionInfo> before, after;
    std::shared_ptr<const SafeMathTable> table;
    Value trace() const { return after[0].trace; }
};

// the functions rewritten, run against the originals on every call
Rewritten rewrite(std::vector<FunctionInfo> fns)
{
    Rewritten r;
    r.before = fns;
    r.after = std::move(fns);
    ContractShared shared;
    r.table = safemath::rewrite(r.after, {}, shared);
    for (const FunctionInfo& f : r.before)
        for (const Call& c : calls(f.selector)) {
            std::vector<exec::SimpleHost::Effect> e1, e2;
            const exec::Outcome a = run(r.before, nullptr, c, e1);
            const exec::Outcome b = run(r.after, r.table.get(), c, e2);
            INFO(exec::status_name(a.status) << " vs " << exec::status_name(b.status) << " " << b.note << "\n" << dump_trace(r.after[0].trace));
            REQUIRE(a.halted());
            REQUIRE(a.status == b.status);
            REQUIRE(a.data == b.data);
            // (what a run that fails did before it is undone: a check put past
            // a store fails after it)
            if (a.status != exec::Status::Revert && a.status != exec::Status::Invalid)
                REQUIRE(e1 == e2);
        }
    return r;
}
Rewritten rewrite(Value body) { return rewrite(std::vector<FunctionInfo>{fn_of(body)}); }

bool mentions(Value v, Value x)
{
    if (v == x)
        return true;
    for (const Value c : v.children())
        if (mentions(c, x))
            return true;
    return false;
}
u32 count(Value v, Op op)
{
    u32 n = v.is(op);
    for (const Value c : v.children())
        n += count(c, op);
    return n;
}

Value p0() { return Value::name(NameKind::SAFEMATH_PARAM, 0); }
Value p1() { return Value::name(NameKind::SAFEMATH_PARAM, 1); }
// the function printed says when a product wraps, for a = 0 too
bool guarded(const Table::Fn& f)
{
    return f.op == Table::Arith::Mul && f.checks.size() == 1 &&
           (alg::same_value(f.checks[0].cond, wraps(p0(), p1())) ||
            alg::same_value(f.checks[0].cond, alg::band(alg::to_bool(p0()), ne(p1(), alg::div(alg::mul(p0(), p1()), p0())))));
}

}  // namespace

TEST_CASE("r12 checked ops: a product by a number - the helper keeps the a != 0 the number made true (c00024's mul3)")
{
    Fixture fx;
    const Value x = cd(4), k = Value::small(2419200);
    // (solidity's `b != a * b / a and a`, the 2419200 != 0 folded away)
    const Value cond = ne(x, alg::div(alg::mul(k, x), k));
    REQUIRE(count(cond, Op::AND) == 0);
    const Rewritten r = rewrite(tr({check(cond, panic_line(0x11)), store(5, alg::mul(k, x)), stop()}));
    REQUIRE(r.table);
    REQUIRE(r.table->fns.size() == 1);
    CHECK(guarded(r.table->fns[0]));
    CHECK(count(r.trace(), Op::IF) == 0);
}

TEST_CASE("r12 checked ops: a product by a word a check before proved not 0 (c00166's rate)")
{
    Fixture fx;
    const Value x = cd(4), rate = cd(36), w = cd(68);
    const Value bare = check(ne(x, alg::div(alg::mul(rate, x), rate)), panic_line(0x11));
    SUBCASE("a division by it: SafeMath.div(.., rate) passed")
    {
        const Rewritten r = rewrite(tr({div_check(rate), store(1, alg::div(w, rate)), bare, store(5, alg::mul(rate, x)), stop()}));
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 2);
        CHECK(guarded(r.table->fns[0]));
    }
    SUBCASE("a test of it: the branch where it isn't 0")
    {
        const Rewritten r = rewrite(tr({mk(Op::IF, alg::iszero(rate), tr({ret(Value::small(0))}),
                                           tr({bare, store(5, alg::mul(rate, x)), stop()}))}));
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        CHECK(guarded(r.table->fns[0]));
    }
    SUBCASE("a variable set to a checked sum, read as the sum's own past it (c00987's total)")
    {
        const Value t = Value::name(NameKind::TMP, 1);
        const Value b = check(ne(x, alg::div(alg::mul(t, x), t)), panic_line(0x11));
        const Rewritten r = rewrite(tr({mk(Op::SETVAR, t, alg::add(rate, w)), check(alg::cmp(Op::LT, t, rate), panic_line(0x11)), store(1, t),
                                        mk(Op::IF, t, tr({b, store(5, alg::mul(t, x)), stop()}), tr({store(5, Value::small(0)), stop()}))}));
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 2);
        const Table::Fn& f = r.table->fns[r.table->fns[0].op == Table::Arith::Mul ? 0 : 1];
        CHECK(guarded(f));
    }
    SUBCASE("a slot tested, then stored: what was tested isn't what is read - the helper says what the bytecode checks")
    {
        const Value s = st(5);
        const Value b = check(ne(x, alg::div(alg::mul(s, x), s)), panic_line(0x11));
        const Rewritten r = rewrite(tr({mk(Op::REQUIRE, alg::to_bool(s)), store(5, w), b, store(1, alg::mul(s, x)), stop()}));
        REQUIRE(r.table);
        REQUIRE(r.table->fns.size() == 1);
        CHECK_FALSE(guarded(r.table->fns[0]));
    }
    SUBCASE("nothing proves it: the check as the bytecode has it")
    {
        const Rewritten r = rewrite(tr({bare, store(5, alg::mul(rate, x)), stop()}));
        REQUIRE(r.table);
        CHECK_FALSE(guarded(r.table->fns[0]));
    }
    SUBCASE("proven at one of two calls of one site only")
    {
        const Value body = tr({bare, store(5, alg::mul(rate, x)), stop()});
        const Rewritten r = rewrite(tr({mk(Op::IF, alg::to_bool(rate), body, body)}));
        REQUIRE(r.table);
        CHECK_FALSE(guarded(r.table->fns[0]));
    }
}

TEST_CASE("r12 checked ops: two ways of writing one check are one function")
{
    Fixture fx;
    const Value x = cd(4), y = cd(36), z = cd(68);
    // a > a + b and a > ~b; and a library's check followed by the compiler's
    const Rewritten r = rewrite(tr({add_check(x, y), store(1, alg::add(x, y)),
                                    check(alg::cmp(Op::GT, x, alg::bnot(z)), panic_line(0x11)), store(5, alg::add(x, z)), stop()}));
    REQUIRE(r.table);
    CHECK(r.table->fns.size() == 1);
    CHECK(count(r.trace(), Op::IF) == 0);
}

TEST_CASE("r12 checked ops: a check whose result is read past a call is made its call where it stands")
{
    Fixture fx;
    const Value x = cd(4), y = cd(36);
    const Value p = alg::mul(x, y);
    const Rewritten r = rewrite(tr({mul_check(x, y), call(1), store(5, alg::div(p, Value::small(1000))), store(1, p), stop()}));
    REQUIRE(r.table);
    const Value t = r.trace();
    CHECK(count(t, Op::IF) == 0);
    REQUIRE(t[0].is(Op::SETVAR, 2));
    CHECK(t[0][1].is(Op::SAFEMATH));
    CHECK(t[1].is(Op::CALL));
    // read by its name after: the product is written nowhere else
    CHECK_FALSE(mentions(t, p));
    CHECK(mentions(t[2], t[0][0]));
    CHECK(mentions(t[3], t[0][0]));
}

TEST_CASE("r12 checked ops: a result read in one branch, in a loop's body")
{
    Fixture fx;
    const Value x = cd(4), y = cd(36), z = cd(68);
    const Value s = alg::add(x, y);
    {
        const Rewritten r = rewrite(tr({add_check(x, y), mk(Op::IF, alg::to_bool(z), tr({store(1, s)}), tr({store(5, z)})), stop()}));
        REQUIRE(r.table);
        CHECK(count(r.trace(), Op::IF) == 1);
        CHECK_FALSE(mentions(r.trace(), s));
    }
    {
        // a counter to 3, the sum read in each iteration
        const Value i = Value::name(NameKind::LOOP, 1), id = Value::name(NameKind::LOOP_ID, 1);
        const auto setvars = [&](Value v) { return mk_list({mk(Op::SETVAR, i, v)}); };
        const Value body = tr({mk(Op::STORE, Value::small(256), Value::small(0), alg::add(Value::small(10), i), s),
                               mk(Op::CONTINUE, id, setvars(alg::add(Value::small(1), i)))});
        const Rewritten r = rewrite(tr({add_check(x, y), mk(Op::WHILE, alg::cmp(Op::LT, i, Value::small(3)), body, id, setvars(Value::small(0))), stop()}));
        REQUIRE(r.table);
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK_FALSE(mentions(r.trace(), s));
    }
}

TEST_CASE("r12 checked ops: a product then its quotient - the two checks in the order they failed")
{
    Fixture fx;
    // solidity's a * b / c: Panic(0x11), then Panic(0x12), then the use
    const Value x = cd(4), y = cd(36), z = cd(68);
    const Rewritten r = rewrite(tr({mul_check(x, y), div_check(z), store(5, alg::div(alg::mul(x, y), z)), stop()}));
    REQUIRE(r.table);
    const Value t = r.trace();
    CHECK(count(t, Op::IF) == 0);
    // SafeMath.div(SafeMath.mul(x, y), z), in the one line
    REQUIRE(t.size() == 2);
    REQUIRE(t[0].is(Op::STORE));
    CHECK(t[0][3].is(Op::SAFEMATH));
    CHECK(t[0][3][1].is(Op::SAFEMATH));
}

TEST_CASE("r12 checked ops: the operand of a product is itself a checked difference")
{
    Fixture fx;
    // x * (a - b): the algebra distributes the product, no a - b stands in it
    const Value x = cd(4), a = cd(36), b = cd(68);
    const Value d = alg::sub(a, b), p = alg::mul(d, x);
    REQUIRE(p.is(Op::ADD));
    REQUIRE_FALSE(mentions(p, d));
    // (the test of a - b not 0 as the simplifier writes it)
    const Value cond = alg::band(ne(x, alg::div(p, d)), ne(a, b));
    const Rewritten r = rewrite(tr({sub_check(a, b), check(cond, panic_line(0x11)), store(5, alg::div(p, Value::small(1000))), stop()}));
    REQUIRE(r.table);
    const Value t = r.trace();
    CHECK(count(t, Op::IF) == 0);
    CHECK(count(t, Op::SAFEMATH) == 2);
    CHECK_FALSE(mentions(t, p));
}

TEST_CASE("r12 checked ops: a product spread over a difference, one of its terms a product checked before")
{
    Fixture fx;
    // (c00434: `_22 != (SafeMath.mul(_21, _22) - _22 * _308) / SafeMath.sub(_21, _308) and _21 != _308`)
    const Value a = cd(4), x = cd(36), b = cd(68), rate = st(1);
    const Value d = alg::sub(a, b), p = alg::mul(d, x);
    REQUIRE(p.is(Op::ADD));
    const Value cond = alg::band(ne(x, alg::div(p, d)), ne(a, b));
    const Rewritten r = rewrite(tr({mul_check(a, x), store(7, alg::div(alg::mul(a, x), Value::small(3))), sub_check(a, b), store(8, d), check(cond, panic_line(0x11)),
                                    mul_check(p, rate), store(9, alg::div(alg::mul(p, rate), Value::small(1000))), stop()}));
    REQUIRE(r.table);
    CHECK_MESSAGE(count(r.trace(), Op::IF) == 0, dump_trace(r.trace()));
}

TEST_CASE("r12 checked ops: a sum of three - the second sum's operand the first")
{
    Fixture fx;
    const Value x = cd(4), y = cd(36), z = cd(68);
    const Value s = alg::add(x, y), s2 = alg::add(s, z);
    const Rewritten r = rewrite(tr({add_check(x, y), check(alg::cmp(Op::GT, s, s2), panic_line(0x11)), store(5, s2), store(1, s2), stop()}));
    REQUIRE(r.table);
    const Value t = r.trace();
    CHECK(count(t, Op::IF) == 0);
    CHECK_FALSE(mentions(t, s2));
}

TEST_CASE("r12 checked ops: a difference of more than the first operand")
{
    Fixture fx;
    // (a - b) - c checked against a - b
    const Value a = cd(4), b = cd(36), c = cd(68);
    const Value d = alg::sub(a, b), e = alg::sub(d, c);
    const Rewritten r = rewrite(tr({sub_check(a, b), check(alg::cmp(Op::GT, e, d), panic_line(0x11)), call(1), store(5, e), stop()}));
    REQUIRE(r.table);
    CHECK(count(r.trace(), Op::IF) == 0);
    CHECK_FALSE(mentions(r.trace(), e));
}

TEST_CASE("r12 checked ops: what is taken away, or added, itself a difference")
{
    Fixture fx;
    // one check, `x > y` with y - x a difference, of three operations
    const Value a = cd(4), b = cd(36), c = cd(68), d = alg::mask(8, 0, 0, a), v = alg::mask(128, 0, 0, b);
    const Value left = alg::sub(a, b), fee = alg::sub(c, d);
    const auto calls_of = [](const Rewritten& r, Table::Arith op) {
        std::vector<Value> out;
        const auto look = [&](auto&& self, Value e) -> void {
            if (e.is(Op::SAFEMATH) && r.table->fns[usize(e[0].small_val())].op == op)
                out.push_back(e);
            for (const Value k : e.children())
                self(self, k);
        };
        look(look, r.trace());
        return out;
    };
    SUBCASE("taken away: (a - b) - (c - d), `a - b - (c - d) > a - b` (c00590)")
    {
        const Value less = alg::sub(left, fee);
        const Rewritten r = rewrite(tr({sub_check(a, b), check(alg::cmp(Op::GT, less, left), panic_line(0x11)), call(1), store(7, less), store(8, fee), stop()}));
        REQUIRE(r.table);
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK_FALSE(mentions(r.trace(), less));
        const auto subs = calls_of(r, Table::Arith::Sub);
        REQUIRE(subs.size() == 2);
        CHECK((subs[0][2] == fee || subs[1][2] == fee));
    }
    SUBCASE("added: (v - a) + (c - d), `c - d > v - a + c - d`")
    {
        const Value sum = alg::add(alg::sub(v, a), fee);
        const Rewritten r = rewrite(tr({check(alg::cmp(Op::GT, fee, sum), panic_line(0x11)), call(1), store(7, sum), store(8, alg::sub(v, a)), stop()}));
        REQUIRE(r.table);
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK_FALSE(mentions(r.trace(), sum));
        const auto adds = calls_of(r, Table::Arith::Add);
        REQUIRE(adds.size() == 1);
        CHECK((adds[0][1] == fee && adds[0][2] == alg::sub(v, a)));
    }
    SUBCASE("neither: y - x, both words of their own")
    {
        const Rewritten r = rewrite(tr({check(alg::cmp(Op::GT, left, fee), panic_line(0x11)), call(1), store(7, alg::sub(fee, left)), stop()}));
        REQUIRE(r.table);
        const auto subs = calls_of(r, Table::Arith::Sub);
        REQUIRE(subs.size() == 1);
        CHECK((subs[0][1] == fee && subs[0][2] == left));
    }
    SUBCASE("x a word computed before: what is taken from y")
    {
        // _3 = a - b - (c - d), then SafeMath.sub(a - b, _3)
        const Value less = alg::sub(left, fee);
        const Rewritten r = rewrite(tr({set(3, alg::mul(b, c)), check(alg::cmp(Op::GT, tmp(3), left), panic_line(0x11)), call(1),
                                        store(7, alg::sub(left, tmp(3))), store(8, tmp(3)), store(9, less), stop()}));
        REQUIRE(r.table);
        const auto subs = calls_of(r, Table::Arith::Sub);
        REQUIRE(subs.size() == 1);
        CHECK((subs[0][1] == left && subs[0][2] == tmp(3)));
    }
}

TEST_CASE("r12 checked ops: past a store of what it is made of, the result isn't the one checked")
{
    Fixture fx;
    const Value x = cd(4), s = st(5);
    const Value sum = alg::add(x, s);
    // the slot stored between the check and the second read
    const Rewritten r = rewrite(tr({add_check(s, x), call(1), stop()}));
    CHECK_FALSE(r.table);  // (nothing reads it: the check stays)
    const Rewritten q = rewrite(tr({add_check(x, s), store(1, x), store(5, x), store(1, sum), stop()}));
    // (the only read is past the store: the check stays, the sum is the new one)
    CHECK_FALSE(q.table);
    const Rewritten w = rewrite(tr({add_check(x, s), store(1, x), store(1, sum), store(5, x), store(7, sum), stop()}));
    REQUIRE(w.table);
    CHECK(count(w.trace(), Op::IF) == 0);
    CHECK(mentions(w.trace(), sum));
}

TEST_CASE("r12 checked ops: a division's check whose quotient a branch reads")
{
    Fixture fx;
    const Value x = cd(4), y = cd(36), z = cd(68);
    const Rewritten r = rewrite(tr({div_check(y), call(1), mk(Op::IF, alg::to_bool(z), tr({store(1, alg::div(x, y))}), tr({})), stop()}));
    REQUIRE(r.table);
    CHECK(count(r.trace(), Op::IF) == 1);
    // the numerator set after the check: not the check's to divide
    const Rewritten q = rewrite(tr({div_check(y), set(3, st(5)), call(1), mk(Op::IF, alg::to_bool(z), tr({store(1, alg::div(tmp(3), y))}), tr({})), stop()}));
    CHECK_FALSE(q.table);
    // (in a variable that is one word wherever it is read: that word is there
    // at the check, the variable not yet)
    const Rewritten w = rewrite(tr({set(3, y), div_check(tmp(3)), set(2, z), call(1), store(1, alg::div(alg::mul(tmp(2), x), tmp(3))), store(7, tmp(2)), stop()}));
    REQUIRE(w.table);
    CHECK(count(w.trace(), Op::IF) == 0);
    const Rewritten n = rewrite(tr({set(2, y), div_check(tmp(2)), set(2, z), call(1), store(1, alg::div(alg::mul(tmp(2), x), y)), store(7, tmp(2)), stop()}));
    CHECK(count(n.trace(), Op::IF) == 0);
}

TEST_CASE("r12 checked ops: a check of two operations in one line")
{
    Fixture fx;
    // require (b == a * b / a or not a) and c, the quotient after a call
    const Value a = cd(4), b = cd(36), c = cd(68);
    const Value p = alg::mul(a, b);
    const Value both = mk(Op::REQUIRE, alg::band(alg::iszero(wraps(a, b)), alg::to_bool(c)));
    const Rewritten r = rewrite(tr({both, call(1), store(5, alg::div(p, c)), stop()}));
    REQUIRE(r.table);
    CHECK_FALSE(mentions(r.trace(), p));
}

TEST_CASE("r12 checked ops: a name one line reads is written there, not where another failure would run first")
{
    Fixture fx;
    const Value x = cd(4), y = cd(36), z = cd(68);
    const Value s = alg::add(x, y), d = alg::sub(z, x);
    // the difference's check fails without data, the sum's with a panic: the
    // sum checked first, then the difference, both read by the last line in
    // the other order
    const Value subs = check(alg::cmp(Op::GT, d, z), revert_line());
    (void)rewrite(tr({add_check(x, y), subs, ret(alg::div(d, alg::add(Value::small(1), alg::div(s, Value::small(3))))), stop()}));
}

TEST_CASE("r12 checked ops: what the forms aren't stays as it is")
{
    Fixture fx;
    const Value x = cd(4), y = cd(36), z = cd(68);
    // a product tested against another's operand, a guard of another word
    for (const Value cond : {ne(y, alg::div(alg::mul(x, y), z)), alg::band(ne(y, alg::div(alg::mul(x, y), x)), alg::to_bool(z)),
                             alg::cmp(Op::GT, alg::add(x, y), z)}) {
        const Rewritten r = rewrite(tr({check(cond, panic_line(0x11)), call(1), store(5, alg::mul(x, y)), stop()}));
        CHECK(r.trace()[0][0] == cond);
    }
}

TEST_CASE("r12 checked ops: a check whose condition is a variable of its own, set just before")
{
    Fixture fx;
    // (c00532's `_87 = b == a * b / a or not a`, `if not _87: revert`: a long
    // condition named)
    const Value a = cd(4), b = cd(36), c = cd(68), prod = alg::mul(a, b);
    const Value ok = alg::iszero(wraps(a, b));
    SUBCASE("read by the check alone: the operation's call, the variable gone")
    {
        const Rewritten r = rewrite(tr({set(3, ok), check(alg::iszero(tmp(3)), panic_line(0x11)), call(1), store(1, alg::div(prod, c)), stop()}));
        REQUIRE(r.table);
        CHECK(guarded(r.table->fns[0]));
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK(count(r.trace(), Op::SETVAR) == 1);
        CHECK_FALSE(mentions(r.trace(), prod));
    }
    SUBCASE("read elsewhere too: as it is")
    {
        const Value body = tr({set(3, ok), check(alg::iszero(tmp(3)), panic_line(0x11)), call(1), store(1, alg::div(prod, c)), store(5, tmp(3)), stop()});
        const Rewritten r = rewrite(body);
        CHECK(r.trace() == body);
    }
    SUBCASE("a word of it changed between: as it is")
    {
        const Value s = st(5), okay = alg::iszero(wraps(s, b));
        const Value body = tr({set(3, okay), store(5, c), check(alg::iszero(tmp(3)), panic_line(0x11)), call(1), store(1, alg::mul(s, b)), stop()});
        const Rewritten r = rewrite(body);
        CHECK(r.trace() == body);
    }
}

TEST_CASE("r12 checked ops: what bounds a place in memory is no addition's check")
{
    Fixture fx;
    const Value a = cd(4), n = cd(36), sum = alg::add(a, n), top = V("0xffffffffffffffff");
    // `if a + n > 2^64 - 1 or a + n < a: revert`: one check of the sum
    for (const Value fail : {panic_line(0x41), revert_line()}) {
        const Value body = tr({check(alg::bor(alg::cmp(Op::GT, sum, top), alg::cmp(Op::LT, sum, a)), fail), call(1), store(1, sum), stop()});
        const Rewritten r = rewrite(body);
        CHECK_FALSE(r.table);
        CHECK(r.trace() == body);
    }
    // (a panic that says an index is out of bounds: no difference's)
    const Value body = tr({check(alg::cmp(Op::GE, a, n), panic_line(0x32)), call(1), store(1, alg::sub(n, a)), stop()});
    CHECK(rewrite(body).trace() == body);
}

TEST_CASE("r12 checked ops: a word's width checked before a shift is no product's check")
{
    Fixture fx;
    // `require x == address(x)`, then x << 96
    const Value x = cd(4), k = EvmInt::pow2(96).value();
    const Value wide = ne(x, alg::mask(160, 0, 0, x));
    const Value body = tr({check(wide, revert_line()), store(1, alg::mul(k, x)), stop()});
    CHECK(rewrite(body).trace() == body);
    // (where it fails as an overflow, it is)
    const Rewritten r = rewrite(tr({check(wide, panic_line(0x11)), store(1, alg::mul(k, x)), stop()}));
    REQUIRE(r.table);
    CHECK(count(r.trace(), Op::IF) == 0);
}

TEST_CASE("r12 checked ops: the test of a field in its place, moved up, is the field's")
{
    Fixture fx;
    // (c00434's `uint24(stor0.field_66) << 66` for the rate's `and a`)
    const Value a = alg::mask(24, 0, 0, cd(4)), b = cd(36), p = alg::mul(a, b);
    const auto at = [&](u64 bits) { return alg::band(alg::to_bool(mk(Op::MUL, EvmInt::pow2(bits).value(), a)), ne(b, alg::div(p, a))); };
    const Rewritten r = rewrite(tr({check(at(66), panic_line(0x11)), call(1), store(1, alg::div(p, Value::small(1000))), stop()}));
    REQUIRE(r.table);
    CHECK(guarded(r.table->fns[0]));
    CHECK(count(r.trace(), Op::IF) == 0);
    // moved past the word's end the test is of the low bits only
    const Rewritten w = rewrite(tr({check(at(240), panic_line(0x11)), call(1), store(1, alg::div(p, Value::small(1000))), stop()}));
    CHECK(count(w.trace(), Op::IF) == 1);
    // (c00532's `x >> 128`, its first 16 bytes in memory, tested by the rest of
    // the word: `mem[p] != uint128(mem[p])`)
    const auto low_of = [](Value x) { return alg::mask(128, 0, 0, x); };
    const auto rest_of = [&](Value x) { return alg::iszero(alg::cmp(Op::EQ, x, low_of(x))); };
    const Value d = cd(36), word = mk(Op::MEM, mk(Op::RANGE, Value::small(128), Value::small(32))), top = mk(Op::MEM, mk(Op::RANGE, Value::small(128), Value::small(16)));
    for (const auto& [x, a] : {std::pair{cd(4), alg::shr(Value::small(128), cd(4))}, std::pair{word, top}}) {
        const Value by = alg::mul(a, d);
        const Rewritten q = rewrite(tr({setmem(Value::small(128), cd(4)), check(alg::band(ne(d, alg::div(by, a)), rest_of(x)), panic_line(0x11)), store(1, alg::div(by, cd(68))), stop()}));
        REQUIRE(q.table);
        CHECK(guarded(q.table->fns[0]));
        CHECK(count(q.trace(), Op::IF) == 0);
    }
    {
        // (or moved up to its place: `bool(mem[p len 16] << 128)`)
        const Value by = alg::mul(top, d);
        const Rewritten q = rewrite(tr({setmem(Value::small(128), cd(4)), check(alg::band(ne(d, alg::div(by, top)), mk(Op::BOOL, mk(Op::MUL, EvmInt::pow2(128).value(), top))), panic_line(0x11)),
                                        store(1, alg::div(by, cd(68))), stop()}));
        REQUIRE(q.table);
        CHECK(count(q.trace(), Op::IF) == 0);
    }
    {
        // (a storage field by its name: c00434's `uint24(stor0[_param1].field_66) << 66`)
        const Value field = V("(st 24 (sf (sr 5) 66) 190)"), by = alg::mul(field, d);
        // (not run: a storage form needs the contract's layout)
        std::vector<FunctionInfo> fns{fn_of(tr({check(alg::band(ne(d, alg::div(by, field)), mk(Op::BOOL, mk(Op::MUL, EvmInt::pow2(66).value(), field))), panic_line(0x11)),
                                                store(1, alg::div(by, cd(68))), stop()}))};
        ContractShared shared;
        REQUIRE(safemath::rewrite(fns, {}, shared));
        CHECK(count(fns[0].trace, Op::IF) == 0);
    }
}

TEST_CASE("r12 checked ops: a difference is not 0 where an order of its words is known")
{
    Fixture fx;
    // `if t > s: ... (t - s) * x / (t - s) != x: revert` (c00027's fee)
    const Value t = cd(4), s = cd(36), x = cd(68), d = alg::sub(t, s);
    const Value bare = check(ne(x, alg::div(alg::mul(d, x), d)), panic_line(0x11));
    const Value then = tr({bare, store(5, alg::mul(d, x)), stop()});
    const Rewritten r = rewrite(tr({mk(Op::IF, alg::cmp(Op::GT, t, s), then, tr({stop()}))}));
    REQUIRE(r.table);
    CHECK(guarded(r.table->fns[0]));
    // (an order that may be equal proves nothing)
    const Rewritten q = rewrite(tr({mk(Op::IF, alg::cmp(Op::GE, t, s), then, tr({stop()}))}));
    if (q.table)
        CHECK_FALSE(guarded(q.table->fns[0]));
}

TEST_CASE("r12 checked ops: the bits of a word and of a test are no `and` of two tests")
{
    Fixture fx;
    // (a & (b != a * b / a): 1 where the test holds and a is odd)
    const Value a = cd(4), b = cd(36);
    const Value body = tr({check(alg::band(a, ne(b, alg::div(alg::mul(a, b), a))), revert_line()), call(1), store(1, alg::mul(a, b)), stop()});
    const Rewritten r = rewrite(body);
    CHECK(r.trace() == body);
}

TEST_CASE("r12 checked ops: a check and a use through variables that are one word")
{
    Fixture fx;
    const Value a = cd(4), b = cd(36), c = cd(68);
    SUBCASE("a copy: the check's operands copies of the use's")
    {
        // (c00590's `_144 = _23`, checked as _144 * (_142 / s), read as _23 * (.. / s))
        const Value s1 = st(5);  // (a storage read, held by a variable one line sets)
        const Rewritten r = rewrite(tr({set(1, s1), set(2, tmp(1)), set(3, alg::mul(a, c)), mul_check(alg::div(tmp(3), b), tmp(2)), call(1),
                                        store(1, alg::mul(alg::div(alg::mul(a, c), b), tmp(1))), stop()}));
        REQUIRE(r.table);
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK(guarded(r.table->fns[0]));
    }
    SUBCASE("the product computed before it is checked: its variable's reads the call's result, its line gone")
    {
        // (c00166's `_2 = amt * _1`, `_3 = _2 / _1 == amt`, `if not _3: revert`)
        const Rewritten r = rewrite(tr({mk(Op::IF, alg::iszero(a), tr({stop()}), tr({})), set(1, alg::mul(a, b)), set(2, alg::cmp(Op::EQ, alg::div(tmp(1), a), b)),
                                        set(3, alg::cmp(Op::EQ, alg::div(tmp(1), a), b)), check(alg::iszero(tmp(3)), revert_line()), call(1),
                                        store(1, tmp(1)), store(5, alg::div(tmp(1), c)), store(7, tmp(2)), stop()}));
        REQUIRE(r.table);
        CHECK(count(r.trace(), Op::SAFEMATH) == 1);
        CHECK(count(r.trace(), Op::IF) == 1);
    }
    SUBCASE("a variable set in a loop is no one word: the check stays")
    {
        // tmp1 is another word at each iteration: what is read past the loop
        // is the last one's
        const Value loop = mk(Op::WHILE, alg::cmp(Op::LT, Value::name(NameKind::LOOP, 1), Value::small(3)),
                              tr({set(1, mk(Op::ADD, Value::name(NameKind::LOOP, 1), a)), store(1, tmp(1)),
                                  mk(Op::CONTINUE, Value::name(NameKind::LOOP_ID, 1),
                                     mk_list({mk(Op::SETVAR, Value::name(NameKind::LOOP, 1), alg::add(Value::small(1), Value::name(NameKind::LOOP, 1)))}))}),
                              Value::name(NameKind::LOOP_ID, 1), mk_list({mk(Op::SETVAR, Value::name(NameKind::LOOP, 1), Value::small(0))}));
        (void)rewrite(tr({set(1, a), loop, set(2, tmp(1)), mul_check(tmp(2), b), call(1), store(5, alg::mul(tmp(1), b)), stop()}));
    }
    SUBCASE("a word of storage written between two copies: each its own")
    {
        const Value s1 = st(5);
        (void)rewrite(tr({set(1, s1), store(5, c), set(2, s1), mul_check(tmp(2), b), store(1, alg::mul(tmp(1), b)), store(7, alg::mul(tmp(2), b)), stop()}));
    }
}

TEST_CASE("r12 checked ops: a quotient the check reads from a variable of its own")
{
    Fixture fx;
    // (c00145's `_4 = p * x / p`, `if x != _4 and p: revert`)
    const Value a = cd(4), b = cd(36), prod = alg::mul(a, b);
    const Rewritten r = rewrite(tr({set(4, alg::div(prod, a)), check(alg::band(ne(b, tmp(4)), alg::to_bool(a)), panic_line(0x11)), call(1),
                                    store(1, prod), stop()}));
    REQUIRE(r.table);
    CHECK(guarded(r.table->fns[0]));
    CHECK(count(r.trace(), Op::IF) == 0);
    CHECK_FALSE(mentions(r.trace(), tmp(4)));
}

TEST_CASE("r12 checked ops: the calls a sum's check evaluates in what it adds")
{
    Fixture fx;
    // SafeMath.add(k, a * b) + c / b checked against the sum before: the
    // quotient's own check evaluated by the line, kept in the operand
    const Value a = cd(4), b = cd(36), c = cd(68), k = Value::small(1000);
    const Value p = alg::mul(a, b), first = alg::add(k, p), all = alg::add(first, alg::div(c, b));
    const Rewritten r = rewrite(tr({mul_check(a, b), check(alg::cmp(Op::GT, k, first), panic_line(0x11)), div_check(b),
                                    check(alg::cmp(Op::GT, first, all), panic_line(0x11)), call(1), store(1, all), stop()}));
    REQUIRE(r.table);
    CHECK(count(r.trace(), Op::IF) <= 1);
    // (a difference whose second operand is a call: `v - SafeMath.div(p, c) > v`)
    const Value q = alg::div(p, c), d = alg::sub(k, q);
    const Rewritten s = rewrite(tr({div_check(c), check(alg::cmp(Op::GT, d, k), panic_line(0x11)), call(1), store(1, d), stop()}));
    REQUIRE(s.table);
    CHECK(count(s.trace(), Op::IF) == 0);
}

TEST_CASE("r12 checked ops: one of a line's two tests, its operand a call that fails otherwise")
{
    Fixture fx;
    // (c00024's `require (10^18 == 10^18 * (s + t) / SafeMath.add(s, t) or
    // not SafeMath.add(s, t)) and d`: the sum's panic comes first still)
    const Value x = cd(4), y = cd(36), d = cd(68), k = Value::small(1000000007);
    const Value sum = alg::add(x, y), p = alg::mul(k, sum);
    const Value line = mk(Op::REQUIRE, alg::band(alg::iszero(wraps(sum, k)), alg::to_bool(d)));
    const Rewritten r = rewrite(tr({add_check(x, y), line, call(1), store(5, alg::div(p, d)), stop()}));
    REQUIRE(r.table);
    CHECK(r.table->fns.size() == 2);
    CHECK_FALSE(mentions(r.trace(), p));
    CHECK(count(r.trace(), Op::REQUIRE) == 1);
    // the other test evaluates a call that fails otherwise: which fails first
    // would change
    const Value z = alg::sub(d, x);
    (void)rewrite(tr({add_check(x, y), sub_check(d, x), mk(Op::REQUIRE, alg::band(alg::iszero(wraps(sum, k)), alg::to_bool(z))), call(1),
                      store(5, p), store(1, z), stop()}));
}

TEST_CASE("r12 checked ops: a result written with the name of another one")
{
    Fixture fx;
    // (c00532's maxBorrow: `rate * (cash - out)` checked, then `rate * cash`,
    // and the first read as the second less `rate * out`)
    const Value rate = cd(4), cash = cd(36), out = cd(68);
    const Value all = alg::mul(rate, cash), taken = alg::mul(rate, out);
    const Rewritten r = rewrite(tr({sub_check(cash, out), mul_check(rate, alg::sub(cash, out)), mul_check(rate, cash), call(1), set(3, all), store(7, tmp(3)),
                                    store(1, alg::div(alg::sub(tmp(3), taken), Value::small(1000))), store(5, alg::sub(all, taken)), stop()}));
    REQUIRE(r.table);
    CHECK(count(r.trace(), Op::IF) == 0);
    CHECK_FALSE(mentions(r.trace(), taken));
}

TEST_CASE("r12 checked ops: a product over a denominator checked another way")
{
    Fixture fx;
    // (c00616's `require SafeMath.mul(10^18, d) and (x == x * y / y or not y)`,
    // then `x * y / SafeMath.mul(10^18, d)`: the denominator's Panic runs first)
    const Value x = cd(4), y = cd(36), d = cd(68), wad = Value::small(1000000), low = alg::mul(wad, d), p = alg::mul(x, y);
    const Value fails = alg::bor(alg::iszero(low), wraps(y, x));
    const Rewritten r = rewrite(tr({mul_check(wad, d), check(fails, revert_line()), store(5, alg::div(p, low)), stop()}));
    REQUIRE(r.table);
    const Value t = r.trace();
    CHECK(r.table->fns.size() == 2);  // (a panic's, a plain revert's)
    CHECK(count(t, Op::IF) == 1);     // (the denominator isn't 0)
    CHECK_FALSE(mentions(t, p));
    CHECK_FALSE(mentions(t, low));
    // no operation's in the parts left: the line as it was
    const Value other = alg::bor(alg::iszero(low), alg::cmp(Op::GT, x, Value::small(1000)));
    const Rewritten q = rewrite(tr({mul_check(wad, d), check(other, revert_line()), store(5, alg::div(x, low)), stop()}));
    REQUIRE(q.table);
    CHECK(count(q.trace(), Op::SETVAR) == 0);
}

TEST_CASE("r12 checked ops: a word of storage no line writes is one word")
{
    Fixture fx;
    // (c00024's views: `_19 = stor * r / 1000`, checked as _19 * x, read as
    // `stor * r / 1000 * x`)
    const Value a = cd(4), b = cd(36), c = cd(68), t = alg::div(alg::mul(st(5), a), Value::small(1000)), use = alg::div(alg::mul(t, b), c);
    const Rewritten r = rewrite(tr({set(1, t), mul_check(tmp(1), b), ret(use)}));
    REQUIRE(r.table);
    CHECK(guarded(r.table->fns[0]));
    CHECK(count(r.trace(), Op::IF) == 0);
    // another slot written before: the same word still; this one after the
    // check: what reads it past the store is another word
    const Rewritten o = rewrite(tr({set(1, t), store(7, c), mul_check(tmp(1), b), ret(use)}));
    CHECK(count(o.trace(), Op::IF) == 0);
    const Rewritten q = rewrite(tr({set(1, t), mul_check(tmp(1), b), store(5, c), ret(use)}));
    CHECK(count(q.trace(), Op::IF) == 1);
    // the slot read before its store is the word checked, after it another
    const Value v = alg::mul(tmp(1), b), sb = alg::mul(st(5), b);
    const Rewritten w = rewrite(tr({set(1, st(5)), mul_check(tmp(1), b), store(1, sb), store(5, c), store(7, sb), stop()}));
    REQUIRE(w.table);
    CHECK(count(w.trace(), Op::IF) == 0);
    CHECK(count(w.trace(), Op::MUL) == 1);
    // (written between the variable's line and the check: the variable alone
    // is what is checked)
    const Rewritten x = rewrite(tr({set(1, st(5)), store(5, c), mul_check(tmp(1), b), store(1, sb), store(7, v), stop()}));
    REQUIRE(x.table);
    CHECK(count(x.trace(), Op::IF) == 0);
    CHECK_FALSE(mentions(x.trace(), v));
    CHECK(mentions(x.trace(), sb));
}

TEST_CASE("r12 checked ops: a call that ran before the check stands in what reads its result")
{
    Fixture fx;
    // (c00590's fees: `q = SafeMath.div(x * y, z)` tested against 100 first, then
    // q * n checked for each of two shares, the shares read as `q * n / d` in a
    // line that evaluates q again)
    const Value x = cd(4), y = cd(36), z = cd(68), q = alg::div(alg::mul(x, y), z), n = st(1), m = st(5);
    const auto lines = [&](std::initializer_list<Value> shares) {
        std::vector<Value> out = {mul_check(x, y), div_check(z), mk(Op::IF, alg::cmp(Op::LE, q, Value::small(100)), tr({store(7, q), stop()}), tr({}))};
        out.insert(out.end(), shares.begin(), shares.end());
        return mk_trace(std::span<const Value>(out));
    };
    const auto share = [&](Value w) { return alg::div(alg::mul(q, w), Value::small(1000)); };
    const Rewritten r = rewrite(lines({mul_check(q, n), mul_check(q, m), store(8, q), store(9, share(n)), store(10, share(m)), stop()}));
    REQUIRE(r.table);
    CHECK_MESSAGE(count(r.trace(), Op::IF) == 1, dump_trace(r.trace()));
    CHECK_MESSAGE(!mentions(r.trace(), alg::mul(q, n)), dump_trace(r.trace()));
    CHECK_MESSAGE(!mentions(r.trace(), alg::mul(q, m)), dump_trace(r.trace()));
    // (the check's own operand is the call that ran too)
    CHECK_MESSAGE(!mentions(r.trace(), q), dump_trace(r.trace()));
    // a call that ran in one arm only: where the read evaluates it, it may fail
    const Rewritten o = rewrite(tr({mul_check(x, y), mk(Op::IF, n, tr({div_check(z), store(7, q)}), tr({store(7, x)})), mul_check(q, m),
                                    div_check(z), store(8, q), store(9, share(m)), stop()}));
    REQUIRE(o.table);
}

TEST_CASE("r12 checked ops: a word read from memory, by two variables or none")
{
    Fixture fx;
    const auto mload = [](Value at) { return mk(Op::MEM, mk(Op::RANGE, at, Value::small(32))); };
    const Value a = cd(4), b = cd(36), at = alg::add(Value::small(96), low(cd(68))), w = mload(at), big = Value::small(10000);
    // (Seaport's amounts: read into a variable, checked through another)
    {
        const Value t = rewrite(tr({setmem(at, a), set(1, w), store(7, tmp(1)), set(2, w), mul_check(tmp(2), b), setmem(at, b),
                                    store(5, alg::div(alg::mul(tmp(1), b), big)), store(8, w), stop()})).trace();
        CHECK_MESSAGE(count(t, Op::IF) == 0, dump_trace(t));
        CHECK_MESSAGE(!mentions(t, alg::mul(tmp(1), b)), dump_trace(t));
        // (the second variable, read by the check alone, is gone with it: tmp1's
        // word and the last store's are read, once each)
        CHECK_MESSAGE(count(t, Op::MEM) == 2, dump_trace(t));
    }
    // (c00559's: the first set in both arms of an if before)
    {
        const Value t = rewrite(tr({setmem(at, a), mk(Op::IF, b, tr({store(7, a), set(1, w)}), tr({set(1, w)})), set(2, w), mul_check(tmp(2), b), setmem(at, b),
                                    store(5, alg::div(alg::mul(tmp(1), b), big)), store(8, w), stop()})).trace();
        CHECK_MESSAGE(count(t, Op::SAFEMATH) == 1, dump_trace(t));
        CHECK_MESSAGE(!mentions(t, alg::mul(tmp(1), b)), dump_trace(t));
    }
    // (c00468's: checked in both arms, each by a variable of its own, read past the if)
    {
        const auto arm = [&](u32 n, i64 slot) { return tr({store(slot, a), set(n, w), mul_check(tmp(n), b)}); };
        const Value t = rewrite(tr({setmem(at, a), mk(Op::IF, b, arm(1, 7), arm(2, 8)), store(5, alg::div(alg::mul(w, b), big)), stop()})).trace();
        CHECK_MESSAGE(count(t, Op::IF) == 1, dump_trace(t));
        CHECK_MESSAGE(!mentions(t, alg::mul(w, b)), dump_trace(t));
    }
    // written between the two: two words, the check stays one
    for (const Value between : {setmem(at, b), setmem(alg::add(at, Value::small(31)), b), setmem(alg::add(Value::small(96), low(a)), b)}) {
        const Value t = rewrite(tr({setmem(at, a), set(1, w), store(7, tmp(1)), between, set(2, w), mul_check(tmp(2), b), setmem(at, b),
                                    store(5, alg::div(alg::mul(tmp(1), b), big)), store(8, w), stop()})).trace();
        CHECK_MESSAGE(count(t, Op::IF) == 1, dump_trace(t));
        CHECK_MESSAGE(mentions(t, alg::mul(tmp(1), b)), dump_trace(t));
    }
    // read past a write, by the place: another word
    {
        const Value t = rewrite(tr({setmem(at, a), set(1, w), mul_check(tmp(1), b), setmem(at, b), store(5, alg::div(alg::mul(w, b), big)), stop()})).trace();
        CHECK_MESSAGE(count(t, Op::IF) == 1, dump_trace(t));
    }
    // (c00024's: a word of storage changed later, the two variables what it was)
    {
        const Value s = alg::add(st(5), a);
        const Value t = rewrite(tr({set(1, mk(Op::MIN, s, a)), store(7, tmp(1)), set(2, mk(Op::MIN, s, a)), mul_check(tmp(2), b), store(5, b),
                                    store(1, alg::div(alg::mul(tmp(1), b), big)), stop()})).trace();
        CHECK_MESSAGE(count(t, Op::IF) == 0, dump_trace(t));
        const Value u = rewrite(tr({set(1, mk(Op::MIN, s, a)), store(7, tmp(1)), store(5, b), set(2, mk(Op::MIN, s, a)), mul_check(tmp(2), b), store(5, a),
                                    store(1, alg::div(alg::mul(tmp(1), b), big)), stop()})).trace();
        CHECK_MESSAGE(count(u, Op::IF) == 1, dump_trace(u));
    }
    // in a loop: the first variable from before it, the word written at the end of an iteration
    {
        const Value i = Value::name(NameKind::LOOP, 1), id = Value::name(NameKind::LOOP_ID, 1);
        const auto loop = [&](std::initializer_list<Value> body) {
            std::vector<Value> ls(body);
            ls.push_back(mk(Op::CONTINUE, id, mk_list({mk(Op::SETVAR, i, alg::add(Value::small(1), i))})));
            return mk(Op::WHILE, alg::cmp(Op::LT, i, Value::small(3)), mk_trace(std::span<const Value>(ls)), id, mk_list({mk(Op::SETVAR, i, Value::small(0))}));
        };
        const Value use = store(5, alg::div(alg::mul(tmp(1), b), big));
        const Value t = rewrite(tr({setmem(at, a), set(1, w), loop({set(2, w), mul_check(tmp(2), b), use, setmem(at, i)}), store(7, tmp(1)), stop()})).trace();
        CHECK_MESSAGE(count(t, Op::IF) == 1, dump_trace(t));
        // (both in the iteration)
        const Value u = rewrite(tr({setmem(at, a), loop({set(1, w), store(7, tmp(1)), set(2, w), mul_check(tmp(2), b), setmem(at, i), use}), stop()})).trace();
        CHECK_MESSAGE(count(u, Op::IF) == 0, dump_trace(u));
    }
}

TEST_CASE("r12 checked ops: a product's result by a flag, spread over a sum's terms")
{
    Fixture fx;
    // (c00005's fee: 10**18 - r where r < 10**18, by the test, r = 10**11 * f)
    const Value f = cd(4), y = cd(36), k = Value::small(100000000000), one = V("1000000000000000000"), r = alg::mul(k, f), c = alg::cmp(Op::LT, r, one);
    const Value left = alg::mul(alg::sub(one, r), c), spread = alg::mul(r, c);
    REQUIRE(mentions(left, alg::neg(spread)));
    const Rewritten t = rewrite(tr({mul_check(k, f), store(5, alg::div(y, left)), store(7, alg::add(y, spread)), stop()}));
    REQUIRE(t.table);
    CHECK_MESSAGE(count(t.trace(), Op::IF) == 0, dump_trace(t.trace()));
    CHECK_MESSAGE(!mentions(t.trace(), alg::neg(spread)), dump_trace(t.trace()));
    CHECK_MESSAGE(!mentions(t.trace(), spread), dump_trace(t.trace()));
    // (another number: no result of it)
    const Value less = alg::mul(Value::small(1000), f);
    const Rewritten o = rewrite(tr({mul_check(Value::small(1000), f), store(8, less), store(5, alg::div(y, left)), stop()}));
    CHECK_MESSAGE(mentions(o.trace(), alg::neg(spread)), dump_trace(o.trace()));
}

TEST_CASE("r12 checked ops: a name given to several words, each its own")
{
    Fixture fx;
    // (c00024's `_6 = stor218`: read before the slot's store, read again after)
    const Value a = cd(4), b = cd(36), c = cd(68), s = st(5), v = alg::mul(tmp(6), a);
    SUBCASE("one after the other")
    {
        const Rewritten r = rewrite(tr({mul_check(s, a), set(6, s), store(1, v), store(5, c), set(6, s), mul_check(tmp(6), a), call(1), store(7, v), store(9, tmp(6)), stop()}));
        REQUIRE(r.table);
        CHECK(r.table->fns.size() == 1);
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK_FALSE(mentions(r.trace(), v));
        // (its names back)
        CHECK(mentions(r.trace(), tmp(6)));
    }
    SUBCASE("one in each arm, one of both read after")
    {
        const Value arms = mk(Op::IF, alg::to_bool(c), tr({set(6, s), mul_check(s, a), store(1, v)}), tr({set(6, b), mul_check(b, a), store(1, v)}));
        const Rewritten r = rewrite(tr({arms, mul_check(tmp(6), b), call(1), store(7, alg::mul(tmp(6), b)), stop()}));
        REQUIRE(r.table);
        // (what is read after both is one name for the two: no one word, in
        // the arms either - their checks stay)
        CHECK(count(r.trace(), Op::IF) == 3);
    }
    SUBCASE("a check's variable, another value of its operand's name set between them")
    {
        // tmp3 = b == tmp6 * b / tmp6 or not tmp6 of the first tmp6; then the
        // second: the condition can't move past it
        const Value ok = alg::iszero(wraps(tmp(6), b));
        (void)rewrite(tr({set(6, a), set(3, ok), set(6, c), check(alg::iszero(tmp(3)), panic_line(0x11)), call(1), store(1, alg::mul(a, b)), store(5, tmp(6)), stop()}));
    }
    SUBCASE("set twice in each iteration, read after each: its own there too (c00024's lock)")
    {
        const Value i = Value::name(NameKind::LOOP, 1), id = Value::name(NameKind::LOOP_ID, 1);
        const auto at = [&](i64 k, Value e) { return mk(Op::STORE, Value::small(256), Value::small(0), alg::add(Value::small(k), i), e); };
        const auto loop = [&](std::initializer_list<Value> lines) {
            std::vector<Value> body(lines);
            body.push_back(mk(Op::CONTINUE, id, mk_list({mk(Op::SETVAR, i, alg::add(Value::small(1), i))})));
            return mk(Op::WHILE, alg::cmp(Op::LT, i, Value::small(3)), mk_trace(std::span<const Value>(body)), id, mk_list({mk(Op::SETVAR, i, Value::small(0))}));
        };
        const Rewritten r = rewrite(tr({set(6, c), store(1, tmp(6)), loop({mul_check(s, a), set(6, s), at(10, v), mul_check(b, a), set(6, b), at(20, v)}), stop()}));
        REQUIRE(r.table);
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK_FALSE(mentions(r.trace(), v));
        // read before it is set, or past the loop: the value may be another
        // iteration's, one with the others
        (void)rewrite(tr({set(6, c), loop({at(30, v), mul_check(s, a), set(6, s), at(10, v), mul_check(b, a), set(6, b), at(20, v)}), stop()}));
        (void)rewrite(tr({set(6, c), loop({mul_check(s, a), set(6, s), at(10, v), mul_check(b, a), set(6, b), at(20, v)}), store(7, v), stop()}));
    }
    SUBCASE("set again in a loop")
    {
        const Value i = Value::name(NameKind::LOOP, 1), id = Value::name(NameKind::LOOP_ID, 1);
        const Value loop = mk(Op::WHILE, alg::cmp(Op::LT, i, Value::small(3)),
                              tr({mul_check(tmp(6), a), mk(Op::STORE, Value::small(256), Value::small(0), alg::add(Value::small(10), i), v), set(6, alg::div(tmp(6), Value::small(2))),
                                  mk(Op::CONTINUE, id, mk_list({mk(Op::SETVAR, i, alg::add(Value::small(1), i))}))}),
                              id, mk_list({mk(Op::SETVAR, i, Value::small(0))}));
        (void)rewrite(tr({set(6, s), mul_check(s, a), store(1, v), set(6, b), loop, store(7, tmp(6)), set(6, c), mul_check(tmp(6), a), store(9, v), stop()}));
    }
}

TEST_CASE("r12 checked ops: what a check fails with reads its variables where the check stood")
{
    Fixture fx;
    // (c00938's withdrawAllToVault: `_153 = mem[64]` set again and again, a
    // product's check failing with a text, then `mem[_153 + 101 len 31]` - the
    // call placed was given a name nothing sets)
    const Value a = cd(4), b = cd(36), c = cd(68), prod = alg::mul(a, b);
    const auto past = [&](u32 n) { return alg::add(Value::small(101), tmp(n)); };
    SUBCASE("a name given to several words")
    {
        const Rewritten r = rewrite(tr({setmem(Value::small(101), a), setmem(Value::small(160), b), setmem(Value::small(300), c), set(6, low(c)),
                                        check(wraps(a, b), stale_line(past(6))), call(1), store(1, prod), set(6, low(b)),
                                        check(wraps(c, b), stale_line(past(6))), call(2), store(7, alg::mul(c, b)), store(9, tmp(6)), stop()}));
        REQUIRE(r.table);
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK(count(r.trace(), Op::SETVAR) == 4);
    }
    SUBCASE("a variable the next check reads alone, but for what the call before fails with")
    {
        const Value ok = alg::iszero(wraps(a, b)), next = alg::add(Value::small(1), c);
        (void)rewrite(tr({setmem(Value::small(101), a), set(3, ok), check(alg::cmp(Op::GT, c, next), stale_line(alg::add(Value::small(101), alg::mul(Value::small(32), tmp(3))))),
                          set(4, next), check(alg::iszero(tmp(3)), panic_line(0x11)), call(1), store(1, prod), store(7, tmp(4)), stop()}));
    }
    SUBCASE("the product computed before its check, read by what another fails with")
    {
        const Value next = alg::add(Value::small(1), c);
        (void)rewrite(tr({setmem(Value::small(101), a), set(3, prod), check(alg::cmp(Op::GT, c, next), stale_line(low(tmp(3)))), set(4, next),
                          mul_check(a, b), call(1), store(1, tmp(3)), store(7, tmp(4)), stop()}));
    }
}

TEST_CASE("r12 checked ops: a word of the result saved in a variable before a call changes it")
{
    Fixture fx;
    // (c00809's `if exchangeRate != amount * exchangeRate / amount and amount:
    // revert`, `_105 = exchangeRate`, the call, then `amount * _105 / 10^18`)
    const Value a = cd(4), b = cd(36), s = st(5), held = alg::mul(a, tmp(3));
    SUBCASE("read past the call through the variable: the operation's result")
    {
        const Rewritten r = rewrite(tr({mul_check(a, s), set(3, s), call(1), store(5, b), store(7, alg::div(held, Value::small(1000))), store(9, tmp(3)), stop()}));
        REQUIRE(r.table);
        CHECK(guarded(r.table->fns[0]));
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK_FALSE(mentions(r.trace(), held));
    }
    SUBCASE("in a branch of an if, the slot written in the other")
    {
        const Value arms = mk(Op::IF, alg::to_bool(b), tr({store(5, b), store(7, held)}), tr({store(8, held)}));
        const Rewritten r = rewrite(tr({mul_check(a, s), set(3, s), call(1), arms, store(9, held), stop()}));
        REQUIRE(r.table);
        CHECK_FALSE(mentions(r.trace(), held));
    }
    SUBCASE("saved past the change, or the variable set again: another word")
    {
        const Value body = tr({mul_check(a, s), store(5, b), set(3, s), call(1), store(7, held), store(9, tmp(3)), stop()});
        CHECK(rewrite(body).trace() == body);
        const Value again = tr({mul_check(a, s), set(3, s), store(9, tmp(3)), store(5, b), set(3, st(1)), store(7, held), store(8, tmp(3)), stop()});
        CHECK(rewrite(again).trace() == again);
        (void)rewrite(tr({mul_check(a, s), set(3, s), store(5, b), store(7, held), set(3, st(1)), store(8, held), store(9, tmp(3)), stop()}));
    }
    SUBCASE("a counter: the difference written back")
    {
        const Rewritten r = rewrite(tr({sub_check(s, Value::small(1)), set(3, s), call(1), store(5, alg::sub(tmp(3), Value::small(1))), store(9, tmp(3)), stop()}));
        REQUIRE(r.table);
        CHECK(count(r.trace(), Op::IF) == 0);
    }
}

TEST_CASE("r12 checked ops: a product by a power of two divided back by a shift, a number more added to it")
{
    Fixture fx;
    // (c00765's `new bytes(2 * n + 2)` of n = _20 + 1: `if _20 + 1 != (2 * _20 +
    // 2) / 2: revert`, then `2 * _20 + 4`)
    for (const int k : {1, 5, 96}) {
        CAPTURE(k);
        const Value two = EvmInt::pow2(u64(k)).value(), n = alg::add(cd(4), Value::small(1)), p = alg::mul(two, n);
        const Value c = ne(n, alg::div(p, two)), more = alg::add(p, two);
        // (the algebra writes the quotient as the bits of n that are left in it)
        REQUIRE(count(c, Op::DIV) == 0);
        REQUIRE(mentions(c, alg::mask(256 - k, 0, 0, n)));
        {
            const Rewritten r = rewrite(tr({check(c, panic_line(0x11)), call(1), store(5, more), store(7, p), stop()}));
            REQUIRE(r.table);
            CHECK(guarded(r.table->fns[0]));
            CHECK(count(r.trace(), Op::IF) == 0);
            CHECK_FALSE(mentions(r.trace(), more));
            CHECK_FALSE(mentions(r.trace(), p));
        }
        {
            // less than it: the sum it is
            const Value less = alg::mul(two, cd(4));
            const Rewritten r = rewrite(tr({check(c, panic_line(0x11)), call(1), store(5, less), store(7, p), stop()}));
            CHECK(mentions(r.trace(), less));
        }
        {
            // the bits of another word: no product's check
            const Value other = ne(n, alg::mask(256 - k, 0, 0, cd(36)));
            const Rewritten r = rewrite(tr({check(other, panic_line(0x11)), call(1), store(5, more), store(7, p), stop()}));
            CHECK(count(r.trace(), Op::IF) == 1);
        }
        // (failing otherwise: a field's width)
        const Value body = tr({check(c, revert_line()), call(1), store(5, more), store(7, p), stop()});
        CHECK(rewrite(body).trace() == body);
    }
}

TEST_CASE("r12 checked ops: a product by one never fails")
{
    Fixture fx;
    // (c00608's `if x / x != 1 and x: revert`)
    const Value x = cd(4), one = Value::small(1), q = mk(Op::DIV, x, x);
    const Rewritten r = rewrite(tr({check(alg::band(ne(one, q), alg::to_bool(x)), panic_line(0x11)), store(1, x), stop()}));
    CHECK(count(r.trace(), Op::IF) == 0);
    CHECK_FALSE(r.table);
    // (without the test of x it fails for x = 0)
    const Value body = tr({check(ne(one, q), panic_line(0x11)), store(1, x), stop()});
    CHECK(rewrite(body).trace() == body);
}

TEST_CASE("r12 checked ops: a check both arms of an if end with is one, past it")
{
    Fixture fx;
    const Value a = cd(4), b = cd(36), c = cd(68), p = alg::mul(a, b);
    const Value use = store(5, alg::div(p, Value::small(1000)));
    const auto fork = [](Value cond, std::initializer_list<Value> x, std::initializer_list<Value> y) { return mk(Op::IF, cond, tr(x), tr(y)); };
    const auto one = [&](Value body) {
        const Rewritten r = rewrite(body);
        CHECK_MESSAGE(count(r.trace(), Op::SAFEMATH) == 1, dump_trace(r.trace()));
        return r.trace();
    };
    // (c00030: one arm has nothing else; c00067: words of each arm set after it)
    CHECK(count(one(tr({fork(c, {store(7, c), mul_check(a, b)}, {mul_check(a, b)}), use, stop()})), Op::IF) == 1);
    CHECK(count(one(tr({fork(c, {mul_check(a, b)}, {store(7, c), mul_check(a, b)}), use, stop()})), Op::IF) == 1);
    CHECK(count(one(tr({fork(c, {mul_check(a, b), set(1, a)}, {store(7, c), mul_check(a, b), set(1, b), set(2, a)}), use, store(8, tmp(1)), stop()})), Op::IF) == 1);
    // (c00048: an if in each arm)
    const auto inner = [&](i64 slot) { return fork(alg::cmp(Op::GT, c, Value::small(slot)), {store(slot, a), mul_check(a, b)}, {mul_check(a, b)}); };
    CHECK(count(one(tr({fork(c, {inner(3)}, {inner(4)}), use, stop()})), Op::IF) == 3);
    // (nothing else in either: no if)
    CHECK(count(one(tr({fork(c, {mul_check(a, b)}, {mul_check(a, b)}), use, stop()})), Op::IF) == 0);
    // a word it reads set after it, by its name or one it is made of; another
    // failure, a store, between: two
    const Value x = tmp(3), held = mul_check(x, b);
    for (const Value body : {tr({set(3, a), fork(c, {held, set(3, c)}, {held, set(3, b)}), store(5, x), stop()}),
                             tr({fork(c, {mul_check(a, b), check(alg::cmp(Op::GT, a, c), revert_line())}, {mul_check(a, b), check(alg::cmp(Op::GT, b, c), revert_line())}), stop()}),
                             tr({fork(c, {mul_check(a, b), call(1)}, {mul_check(a, b), call(2)}), stop()})})
        CHECK(rewrite(body).trace() == body);
}

TEST_CASE("r12 checked ops: a result every arm of an if checked, read past it")
{
    Fixture fx;
    // (c00127's interest, exp = a - b: exp * (exp - 1) in its second term, computed in an
    // arm, and in the third, past the if; the other arm checks it for nothing)
    const Value a = cd(4), b = cd(36), c = cd(68), rate = st(1), d = alg::sub(a, b), e = alg::sub(d, Value::small(1)), p = alg::mul(d, e);
    REQUIRE(p.is(Op::ADD));
    const auto fork = [](Value cond, std::initializer_list<Value> x, std::initializer_list<Value> y) { return mk(Op::IF, cond, tr(x), tr(y)); };
    const Value half = alg::div(alg::mul(p, rate), Value::small(2)), sixth = alg::div(alg::mul(p, c), Value::small(6));
    const Value second = fork(alg::to_bool(p), {mul_check(p, rate), set(1, half)}, {set(1, Value::small(0))});
    const Value third = fork(alg::to_bool(p), {mul_check(p, c), set(3, sixth)}, {set(3, Value::small(0))});
    const Value end = store(5, alg::add(alg::add(tmp(1), tmp(2)), tmp(3)));
    const auto body = [&](Value one, Value other, Value past = NIL) {
        return tr({sub_check(a, b), sub_check(d, Value::small(1)), mk(Op::IF, c, one, other), past.nil() ? third : past, end, stop()});
    };
    const Value none = tr({mul_check(d, e), set(1, Value::small(0)), set(2, Value::small(7))});
    {
        const Value t = rewrite(body(tr({mul_check(d, e), second, set(2, Value::small(5))}), none)).trace();
        CHECK_MESSAGE(!mentions(t, p), dump_trace(t));
        CHECK_MESSAGE(count(t, Op::DIV) == 1, dump_trace(t));  // (the sixth: no check's quotient)
        CHECK_MESSAGE(count(t, Op::IF) == 3, dump_trace(t));
        // (a product of three of them, spread over the terms of exp * (exp - 1): its
        // check's operands read by the name)
        const Value three = alg::mul(alg::mul(p, c), rate);
        const Value more = fork(alg::to_bool(p), {mul_check(p, c), mul_check(alg::mul(p, c), rate), set(3, alg::div(three, Value::small(6)))}, {set(3, Value::small(0))});
        const Value u = rewrite(body(tr({mul_check(d, e), second, set(2, Value::small(5))}), none, more)).trace();
        CHECK_MESSAGE(!mentions(u, three), dump_trace(u));
        CHECK_MESSAGE(count(u, Op::IF) == 3, dump_trace(u));
    }
    {
        // (the arm in two of its own, one that stops)
        const Value deep = tr({fork(alg::cmp(Op::GT, c, Value::small(9)), {store(7, c), mul_check(d, e), second}, {mul_check(d, e), set(1, rate)}),
                               mk(Op::IF, alg::cmp(Op::EQ, c, Value::small(2)), tr({stop()}), tr({})), set(2, Value::small(5))});
        const Value t = rewrite(body(deep, none)).trace();
        CHECK_MESSAGE(!mentions(t, p), dump_trace(t));
    }
    {
        // (an arm that ends has nothing to check)
        const Value t = rewrite(body(none, tr({store(7, a), stop()}))).trace();
        CHECK_MESSAGE(!mentions(t, p), dump_trace(t));
    }
    {
        // an arm that doesn't check it: the product past the if is its own
        const Value t = rewrite(body(tr({mul_check(d, e), second, set(2, Value::small(5))}), tr({set(1, a), set(2, b)}))).trace();
        CHECK_MESSAGE(mentions(t, p), dump_trace(t));
    }
    // what it is made of changed in an arm since: another word past the if
    const Value x = st(1), q = alg::mul(x, c), use = store(5, alg::div(q, Value::small(1000)));
    for (const Value change : {store(1, a), call(1)}) {
        const Value t = rewrite(tr({fork(b, {mul_check(x, c), change}, {store(7, a), mul_check(x, c), store(8, b)}), use, stop()})).trace();
        CHECK_MESSAGE(mentions(t, q), dump_trace(t));
    }
    CHECK(count(rewrite(tr({fork(b, {mul_check(x, c), store(8, a)}, {store(7, a), mul_check(x, c), store(8, b)}), use, stop()})).trace(), Op::SAFEMATH) == 2);
}

TEST_CASE("r12 checked ops: a product no operands of it take past the word is checked for nothing")
{
    Fixture fx;
    // (c00848's 10^18 times 16 bytes of an answer, c00762's `2 * bool(_20)`, c00645's `x / 604800 * 604800`)
    const Value k = V("1000000000000000000"), week = Value::small(604800);
    const Value field = V("(mask_shl 128 0 0 (calldataload 4))"), flag = alg::to_bool(cd(4)), down = alg::div(cd(4), week);
    const auto checked = [&](Value a, Value b, Value fail, bool turned = false) {
        return tr({set(1, b), check(turned ? wraps(tmp(1), a) : wraps(a, tmp(1)), fail), store(1, tmp(1)), store(5, alg::add(tmp(1), cd(36))), stop()});
    };
    for (const auto& [a, b] : {std::pair{k, field}, std::pair{Value::small(2), flag}, std::pair{week, down}}) {
        for (const Value fail : {panic_line(0x11), revert_line()})
            for (const bool turned : {false, true}) {
                if (a == Value::small(2) && !turned)
                    continue;  // (`x != 2 * x / 2`: a test of a bit)
                const Rewritten r = rewrite(checked(a, b, fail, turned));
                CHECK_MESSAGE(count(r.trace(), Op::IF) == 0, dump_trace(r.trace()));
                CHECK_FALSE(r.table);
            }
        // (one of an or's two)
        const Value two = alg::bor(wraps(b, a), alg::iszero(cd(36)));
        const Rewritten r = rewrite(tr({check(two, panic_line(0x11)), store(1, cd(4)), stop()}));
        CHECK_MESSAGE(count(r.trace(), Op::DIV) == 0, dump_trace(r.trace()));
        CHECK(count(r.trace(), Op::IF) == 1);
    }
    // read: the call it was; a message, a product that may wrap: as they were
    const Rewritten r = rewrite(tr({check(wraps(k, field), panic_line(0x11)), store(1, alg::mul(k, field)), stop()}));
    CHECK(count(r.trace(), Op::SAFEMATH) == 1);
    const Value wide = V("(mask_shl 197 0 0 (calldataload 4))");
    for (const Value body : {checked(k, field, stale_line(low(cd(36)))), checked(k, wide, panic_line(0x11))})
        CHECK(rewrite(body).trace() == body);
}

TEST_CASE("r12 checked ops: a variable of an iteration is one word in it")
{
    Fixture fx;
    // while i < 3: tmp1 = cd[4] * i; tmp1 * b checked, `cd[4] * i * b` stored
    const Value a = cd(4), b = cd(36), i = Value::name(NameKind::LOOP, 1), id = Value::name(NameKind::LOOP_ID, 1);
    const auto setvars = [&](Value v) { return mk_list({mk(Op::SETVAR, i, v)}); };
    const auto loop = [&](std::vector<Value> body) {
        body.push_back(mk(Op::CONTINUE, id, setvars(alg::add(Value::small(1), i))));
        return mk(Op::WHILE, alg::cmp(Op::LT, i, Value::small(3)), mk_trace(std::span<const Value>(body)), id, setvars(Value::small(0)));
    };
    const auto at = [&](i64 k, Value v) { return mk(Op::STORE, Value::small(256), Value::small(0), alg::add(Value::small(k), i), v); };
    const Value t = alg::mul(a, i), use = alg::mul(t, b);
    const Rewritten r = rewrite(tr({loop({set(1, t), mul_check(tmp(1), b), at(10, use), at(20, alg::div(use, Value::small(3)))}), stop()}));
    REQUIRE(r.table);
    CHECK(count(r.trace(), Op::IF) == 0);
    CHECK_FALSE(mentions(r.trace(), use));
    // read past the loop, it is the last iteration's, i another number
    (void)rewrite(tr({set(1, a), loop({set(1, t), at(10, tmp(1))}), mul_check(tmp(1), b), store(5, alg::mul(tmp(1), b)), store(7, use), stop()}));
    // read before it is set again: the iteration before's
    (void)rewrite(tr({set(1, a), loop({mul_check(tmp(1), b), at(10, alg::mul(tmp(1), b)), at(20, use), set(1, t)}), stop()}));
}

TEST_CASE("r12 checked ops: a result that is a part of a longer sum")
{
    Fixture fx;
    // (c00024's `-int256((t - s) * x)`: Panic where the product is the least word)
    const Value t = cd(4), s = cd(36), x = cd(68), d = alg::sub(t, s), p = alg::mul(d, x);
    const Value least = EvmInt::pow2(255).value();
    REQUIRE(p.is(Op::ADD));
    const Rewritten r = rewrite(tr({sub_check(t, s), mul_check(d, x), check(alg::iszero(alg::add(p, least)), panic_line(0x11)), call(1),
                                    store(1, alg::sub(Value::small(5), p)), store(5, alg::add(p, t)), stop()}));
    REQUIRE(r.table);
    CHECK(r.table->fns.size() == 2);
    // (the product's own terms nowhere left)
    CHECK_FALSE(mentions(r.trace(), alg::mul(t, x)));
    CHECK_FALSE(mentions(r.trace(), alg::mul(s, x)));
}

TEST_CASE("r12 checked ops: a product's zero test, a term of it across the comparison")
{
    Fixture fx;
    // (c00127's exp * (exp - 1), exp = t - s: `s * (s - 2 * t + 1) + t * t != t`)
    const Value t = cd(4), s = cd(36), rate = cd(68), d = alg::sub(t, s), less = alg::sub(d, Value::small(1)), p = alg::mul(d, less);
    REQUIRE(p.is(Op::ADD));
    const Value moved = alg::cmp(Op::EQ, alg::add(p, t), t), back = alg::cmp(Op::EQ, s, alg::add(s, p));
    REQUIRE(moved.is(Op::EQ));
    for (const Value zero : {moved, back}) {
        const Value use = mk(Op::IF, alg::iszero(zero), tr({mul_check(p, rate), store(5, alg::div(alg::mul(p, rate), Value::small(2)))}), tr({store(5, Value::small(0))}));
        const Rewritten r = rewrite(tr({sub_check(t, s), sub_check(d, Value::small(1)), mul_check(d, less), use, stop()}));
        REQUIRE(r.table);
        CHECK_FALSE(mentions(r.trace(), zero));
        CHECK_FALSE(mentions(r.trace(), p));
    }
    // a difference's: left as it is, `t == s` says it
    const Value same = alg::cmp(Op::EQ, alg::add(t, rate), s);
    const Rewritten q = rewrite(tr({sub_check(alg::add(t, rate), s), call(1), mk(Op::IF, same, tr({store(5, t)}), tr({})),
                                    store(1, alg::sub(alg::add(t, rate), s)), stop()}));
    REQUIRE(q.table);
    CHECK(mentions(q.trace(), same));
}

TEST_CASE("r12 checked ops: a variable the check alone reads, twice")
{
    Fixture fx;
    // (c00024's `_4 = _2 + _3`, `require _6 == (t - s) * (_2 + _3) * r / _4 or not _4`)
    const Value x = cd(4), y = cd(36), z = cd(68), sum = alg::add(x, y), p = alg::mul(sum, z);
    const Value cond = alg::band(ne(z, alg::div(p, tmp(4))), alg::to_bool(tmp(4)));
    const Rewritten r = rewrite(tr({set(4, sum), check(cond, revert_line()), call(1), store(1, alg::div(p, Value::small(1000))), stop()}));
    REQUIRE(r.table);
    CHECK(guarded(r.table->fns[0]));
    CHECK(count(r.trace(), Op::IF) == 0);
    CHECK_FALSE(mentions(r.trace(), tmp(4)));
}

TEST_CASE("r12 checked ops: a variable each path sets once is one word of the run")
{
    Fixture fx;
    // (c00532: `_5` set in the arms of an if, `_11 = -1 * _5 * _10`, then
    // `_7 - _10 != (_11 + _5 * _7) / _5 and _5`)
    const Value a = cd(4), b = cd(36), c = cd(68), v = tmp(5);
    const Value arms = mk(Op::IF, alg::to_bool(c), tr({set(5, a)}), tr({set(5, st(5))}));
    const Value low = alg::mul({Value::small(-1), v, b}), d = alg::sub(c, b), p = alg::add(tmp(11), alg::mul(v, c));
    const Value cond = alg::band(ne(d, alg::div(p, v)), alg::to_bool(v));
    const Rewritten r = rewrite(tr({arms, set(11, low), sub_check(c, b), check(cond, panic_line(0x11)), call(1),
                                    store(1, alg::add(tmp(11), alg::mul(v, c))), store(7, tmp(11)), stop()}));
    REQUIRE(r.table);
    CHECK(r.table->fns.size() == 2);
    CHECK(count(r.trace(), Op::IF) == 1);
    // set again on the way: another word, the check stays
    const Rewritten q = rewrite(tr({arms, set(11, low), set(5, c), check(cond, panic_line(0x11)), call(1),
                                    store(1, alg::add(tmp(11), alg::mul(v, c))), stop()}));
    CHECK(count(q.trace(), Op::IF) == 2);
}

TEST_CASE("r12 checked ops: a product's check without its a != 0, where the path says it")
{
    Fixture fx;
    // (c00027's `if s - x - y <= 0: revert with 'BAL#206'`, then `v * (s - x -
    // y) / (s - x - y) != v`)
    const Value s = cd(4), x = cd(36), v = cd(68), d = alg::sub(s, x), p = alg::mul(d, v);
    const Value bare = check(ne(v, alg::div(p, d)), revert_line());
    for (const Value said : {alg::cmp(Op::GT, d, Value::small(0)), ne(s, x), alg::cmp(Op::LT, x, s),
                             alg::band(alg::to_bool(v), alg::cmp(Op::GT, d, Value::small(5)))}) {
        const Rewritten r = rewrite(tr({mk(Op::IF, said, tr({bare, call(1), store(1, p), stop()}), tr({stop()}))}));
        REQUIRE(r.table);
        CHECK(guarded(r.table->fns[0]));
        CHECK(count(r.trace(), Op::IF) == 1);
        CHECK_FALSE(mentions(r.trace(), p));
    }
    // nothing says so: the check says more than that the product wraps
    const Value body = tr({bare, call(1), store(1, p), stop()});
    CHECK(rewrite(body).trace() == body);
}

TEST_CASE("r12 checked ops: a field times a power of two is the field moved up")
{
    Fixture fx;
    // (c00461's `(states[n / 128] >> 2 * (n % 128)) % 4`, its amount checked)
    const Value n = cd(4), m = alg::band(n, Value::small(127)), p = alg::mul(Value::small(2), m);
    REQUIRE(p.is(Op::MASK_SHL));
    const Value two = alg::band(alg::shr(p, st(5)), Value::small(3));
    for (const Value body : {tr({mul_check(m, Value::small(2)), store(1, two), stop()}),
                             tr({mul_check(m, Value::small(2)), call(1), store(1, cd(36)), call(2), store(1, two), stop()})}) {
        const Rewritten r = rewrite(body);
        REQUIRE(r.table);
        CHECK(guarded(r.table->fns[0]));
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK_FALSE(mentions(r.trace(), p));
    }
}

TEST_CASE("r12 checked ops: a product's check without its a != 0, past a division by a")
{
    Fixture fx;
    // (a router's quote: `SafeMath.div(amountA * reserveB, reserveA)`, then
    // `reserveA * y / reserveA != y`, no test of reserveA of its own left)
    const Value a = cd(4), b = cd(36), y = cd(68), q = alg::div(b, a), p = alg::mul(a, y);
    const Value bare = check(ne(y, alg::div(p, a)), revert_line());
    const Value after = tr({div_check(a), store(1, q), call(1), bare, call(2), store(5, p), stop()});
    const Value within = tr({div_check(a), mk(Op::IF, alg::cmp(Op::GT, q, Value::small(5)), tr({bare, call(2), store(5, p), stop()}), tr({stop()}))});
    for (const Value body : {after, within}) {
        const Rewritten r = rewrite(body);
        REQUIRE(r.table);
        CHECK_FALSE(mentions(r.trace(), p));
        CHECK_FALSE(mentions(r.trace(), bare));
    }
    // (the divisor another word since: nothing says that this one isn't 0)
    const Value w = st(5), pw = alg::mul(w, y), bare_w = check(ne(y, alg::div(pw, w)), revert_line());
    CHECK(mentions(rewrite(tr({div_check(w), store(1, alg::div(b, w)), store(5, b), bare_w, call(2), store(1, pw), stop()})).trace(), bare_w));
}

namespace {

const Value kZero = Value::small(0);
Value least() { return EvmInt::pow2(255).value(); }
Value most() { return (EvmInt::pow2(255) - EvmInt(1)).value(); }
Value both(Value x, Value y) { return alg::band(x, y); }
Value over(Value c) { return check(c, panic_line(0x11)); }
Value scmp(Op op, Value x, Value y) { return alg::cmp(op, x, y); }
bool one_call(const Rewritten& r, Table::Arith op)
{
    return r.table && r.table->fns.size() == 1 && r.table->fns[0].op == op && count(r.trace(), Op::SAFEMATH) == 1 && count(r.trace(), Op::IF) == 0;
}

}  // namespace

TEST_CASE("r12 checked ops: the signed sum and difference, their cases in lines or in one")
{
    Fixture fx;
    const Value a = cd(4), b = cd(36), sum = alg::add(a, b), diff = alg::sub(a, b);
    const Value up = scmp(Op::SGE, b, kZero), down = scmp(Op::SLT, b, kZero);
    // (c00042's two lines, by what is left to the largest word)
    CHECK(one_call(rewrite(tr({over(both(scmp(Op::SGT, a, alg::sub(most(), b)), up)), over(both(down, scmp(Op::SLT, a, alg::sub(least(), b)))),
                               store(1, sum), stop()})), Table::Arith::SAdd));
    CHECK(one_call(rewrite(tr({over(both(scmp(Op::SLT, a, alg::add(least(), b)), up)), over(both(down, scmp(Op::SGT, a, alg::add(most(), b)))),
                               store(1, diff), stop()})), Table::Arith::SSub));
    // (c00994's one line, by the word itself)
    CHECK(one_call(rewrite(tr({over(alg::bor(both(up, scmp(Op::SLT, sum, a)), both(down, scmp(Op::SGE, sum, a)))), store(1, sum), stop()})), Table::Arith::SAdd));
    CHECK(one_call(rewrite(tr({over(alg::bor(both(up, scmp(Op::SGT, diff, a)), both(down, scmp(Op::SLT, diff, a)))), store(1, diff), stop()})), Table::Arith::SSub));
    // (c00843's: 0 first)
    CHECK(one_call(rewrite(tr({over(alg::bor(both(mk(Op::SLE, kZero, b), scmp(Op::SGT, diff, a)), both(mk(Op::SGT, kZero, b), scmp(Op::SLT, diff, a)))), store(1, diff), stop()})), Table::Arith::SSub));
    // a number: one case left, without its sign's test (c00978's x + 1 <' x)
    const Value k = Value::small(1);
    CHECK(one_call(rewrite(tr({over(scmp(Op::SLT, alg::add(a, k), a)), store(1, alg::add(a, k)), stop()})), Table::Arith::SAdd));
    CHECK(one_call(rewrite(tr({over(scmp(Op::SGT, alg::sub(a, k), a)), store(1, alg::sub(a, k)), stop()})), Table::Arith::SSub));
    CHECK(one_call(rewrite(tr({over(scmp(Op::SGT, a, alg::sub(most(), Value::small(1000)))), store(1, alg::add(a, Value::small(1000))), stop()})), Table::Arith::SAdd));
}

TEST_CASE("r12 checked ops: the signed product, by cases or by its quotient")
{
    Fixture fx;
    const Value a = cd(4), b = cd(36), prod = alg::mul(a, b);
    const Value ap = scmp(Op::SGT, a, kZero), an = scmp(Op::SLT, a, kZero), bp = scmp(Op::SGT, b, kZero), bn = scmp(Op::SLT, b, kZero);
    const Value c1 = both(both(alg::cmp(Op::GT, a, alg::div(most(), b)), bp), ap), c2 = both(both(scmp(Op::SLT, b, alg::sdiv(least(), a)), bn), ap);
    const Value c3 = both(both(scmp(Op::SLT, a, alg::sdiv(least(), b)), bp), an), c4 = both(both(scmp(Op::SLT, a, alg::sdiv(most(), b)), bn), an);
    CHECK(one_call(rewrite(tr({over(c1), over(c2), over(c3), over(c4), store(1, prod), stop()})), Table::Arith::SMul));
    const Value q1 = both(alg::to_bool(a), ne(b, alg::sdiv(prod, a))), q2 = both(alg::cmp(Op::EQ, b, least()), an);
    CHECK(one_call(rewrite(tr({over(q2), over(q1), store(1, prod), stop()})), Table::Arith::SMul));
    CHECK(one_call(rewrite(tr({over(alg::bor(q1, q2)), store(1, prod), stop()})), Table::Arith::SMul));
    // the cases of a <' 0 gone where a >' 0 is known (c00042's fee of a gain)
    const Rewritten r = rewrite(tr({mk(Op::IF, ap, tr({over(c1), over(c2), store(1, prod), stop()}), tr({stop()}))}));
    REQUIRE(r.table);
    CHECK(r.table->fns[0].op == Table::Arith::SMul);
    CHECK(count(r.trace(), Op::IF) == 1);
    // (nothing says so: the two lines say less than the product's overflow)
    const Value body = tr({over(c1), over(c2), store(1, prod), stop()});
    CHECK(rewrite(body).trace() == body);
    const Value half = tr({over(q1), store(1, prod), stop()});  // (a = -1, b = the least word passes)
    CHECK(rewrite(half).trace() == half);
}

TEST_CASE("r12 checked ops: a signed product's checks around its lines, by variables of their own")
{
    Fixture fx;
    // (c00710's `if _43 == MIN and k <' 0: revert`, `_44 = _43 * k`, `_26 = _43 ==
    // _44 /' k`, `if k and not _26: revert`)
    const Value a = cd(4), b = cd(36), prod = alg::mul(a, b), an = scmp(Op::SLT, a, kZero);
    const Value first = over(both(alg::cmp(Op::EQ, b, least()), an)), back = alg::cmp(Op::EQ, b, alg::sdiv(tmp(44), a));
    const Value second = over(both(alg::to_bool(a), alg::iszero(tmp(26))));
    CHECK(one_call(rewrite(tr({first, set(44, prod), set(26, back), second, store(1, tmp(44)), store(5, alg::sdiv(tmp(44), Value::small(1000))), stop()})),
                   Table::Arith::SMul));
    // a line between that changes what the first reads: another a
    const Value body = tr({set(9, a), over(both(alg::cmp(Op::EQ, b, least()), scmp(Op::SLT, tmp(9), kZero))), set(9, cd(68)), set(44, alg::mul(tmp(9), b)),
                           over(both(alg::to_bool(tmp(9)), ne(b, alg::sdiv(tmp(44), tmp(9))))), store(1, tmp(44)), stop()});
    CHECK(count(rewrite(body).trace(), Op::IF) == 2);
}

TEST_CASE("r12 checked ops: a square's check without its x != 0, where the path says it")
{
    Fixture fx;
    // (c00938's getPrice: `if x: require(x * x / x == x)`, a library's mul(x, x)
    // that returns 0 for 0 before it multiplies: `if a * b / a != a` of a and b)
    const Value x = cd(4), y = cd(36), p = alg::mul(x, x), q = alg::mul(x, y);
    const auto bare = [](Value a, Value b, Value prod) { return check(ne(b, alg::div(prod, a)), revert_line()); };
    const Rewritten r = rewrite(tr({mk(Op::IF, alg::to_bool(x), tr({bare(x, x, p), store(1, p), bare(x, y, q), store(5, q)}), tr({})), stop()}));
    REQUIRE(r.table);
    CHECK(r.table->fns.size() == 1);
    CHECK(guarded(r.table->fns[0]));
    // nothing says it: what the bytecode checks, of a and b
    const Rewritten w = rewrite(tr({bare(x, x, p), store(1, p), stop()}));
    if (w.table)
        for (const Table::Fn& f : w.table->fns)
            CHECK(mentions(f.checks[0].cond, p1()));
}

TEST_CASE("r12 checked ops: a sum checked for each of its terms is checked once")
{
    Fixture fx;
    // (c00710's totalAssets + 1: `x > x + 1`, then `1 > x + 1`)
    const Value x = cd(4), y = cd(36), one = Value::small(1), s = alg::add(x, one);
    for (const Value then : {alg::cmp(Op::GT, one, s), alg::cmp(Op::GT, x, s), alg::cmp(Op::LT, s, x)}) {
        const Rewritten r = rewrite(tr({add_check(x, one), check(then, panic_line(0x11)), call(1), store(1, alg::mul(y, y)), store(5, s), stop()}));
        REQUIRE(r.table);
        CHECK(r.table->fns.size() == 1);
        CHECK(count(r.trace(), Op::IF) == 0);
        CHECK(count(r.trace(), Op::SAFEMATH) == 1);
    }
    // failing another way - `require(a + b >= b, 'overflow balance')` after the
    // compiler's check of a + b -: in no run, but a line of the code
    const Rewritten w = rewrite(tr({add_check(x, one), check(alg::cmp(Op::GT, one, s), revert_line()), call(1), store(5, s), stop()}));
    CHECK(count(w.trace(), Op::IF) == 1);
    // another sum's check: two of them
    const Rewritten r = rewrite(tr({add_check(x, one), check(alg::cmp(Op::GT, y, alg::add(s, y)), panic_line(0x11)), call(1), store(5, alg::add(s, y)), stop()}));
    CHECK(count(r.trace(), Op::SAFEMATH) + count(r.trace(), Op::IF) == 2);
}

TEST_CASE("r12 checked ops: a loop's start value, read before the loop changes what it is made of")
{
    Fixture fx;
    // i = 0, j = st5 + cd4 while i < 3: stor5 = i ...
    const Value a = cd(4), i = Value::name(NameKind::LOOP, 1), j = Value::name(NameKind::LOOP, 2), id = Value::name(NameKind::LOOP_ID, 1);
    const Value sum = alg::add(st(5), a);
    const Value body = tr({store(5, i), mk(Op::STORE, Value::small(256), Value::small(0), alg::add(Value::small(10), i), j),
                           mk(Op::CONTINUE, id, mk_list({mk(Op::SETVAR, i, alg::add(Value::small(1), i)), mk(Op::SETVAR, j, alg::add(st(5), j))}))});
    const Value loop = mk(Op::WHILE, alg::cmp(Op::LT, i, Value::small(3)), body, id,
                          mk_list({mk(Op::SETVAR, i, Value::small(0)), mk(Op::SETVAR, j, sum)}));
    const Rewritten r = rewrite(tr({add_check(st(5), a), loop, stop()}));
    REQUIRE(r.table);
    CHECK(count(r.trace(), Op::IF) == 0);
    CHECK_FALSE(mentions(r.trace(), sum));
}

TEST_CASE("r12 checked ops: signed checks that can't fail, or are no operation's")
{
    Fixture fx;
    const Value a = cd(4), b = cd(36);
    const Value up = scmp(Op::SGE, b, kZero), down = scmp(Op::SLT, b, kZero);
    // 0 + b: no case holds (c00754's `lastNAVBB = lastNAVBB` after them)
    const Rewritten r = rewrite(tr({over(both(scmp(Op::SGT, kZero, alg::sub(most(), b)), up)), over(both(down, scmp(Op::SLT, kZero, alg::sub(least(), b)))), store(1, b), stop()}));
    CHECK(count(r.trace(), Op::IF) == 0);
    CHECK_FALSE(r.table);
    // one of the two cases, another bound: as they are
    for (const Value c : {both(scmp(Op::SGT, a, alg::sub(most(), b)), up), both(scmp(Op::SGT, a, alg::sub(alg::sub(most(), Value::small(1)), b)), up),
                          alg::bor(both(up, scmp(Op::SLT, alg::add(a, b), a)), both(down, scmp(Op::SGT, alg::add(a, b), a)))}) {
        const Value body = tr({over(c), store(1, alg::add(a, b)), stop()});
        CHECK(rewrite(body).trace() == body);
    }
}

namespace {

// Programs of a few names, slots and checks, at random: names set again, in
// one arm of an if or in both, in a loop; checks of sums, differences,
// products of what the names hold, their results read as names or written out
struct Programs {
    explicit Programs(u64 seed) : x_(seed * 0x9e3779b97f4a7c15ull + 1) {}
    u32 pick(u32 n)
    {
        x_ ^= x_ << 13;
        x_ ^= x_ >> 7;
        x_ ^= x_ << 17;
        return u32((x_ >> 11) % n);
    }
    Value word(int depth = 0)
    {
        switch (pick(depth > 1 ? 5 : 8)) {
            case 0:
            case 1:
            case 2:
                if (!set_.empty())
                    return tmp(set_[pick(u32(set_.size()))]);
                [[fallthrough]];
            case 3: return cd(4 + 32 * pick(3));
            case 4:
                if (pick(3) == 0)
                    return mk(Op::MEM, mk(Op::RANGE, Value::small(96 + 32 * pick(4)), Value::small(32)));
                return pick(4) ? st(pick(2) ? 5 : 1) : in_loop_ ? Value::name(NameKind::LOOP, in_loop_) : Value::small(1000);
            case 5: return alg::add(word(depth + 1), word(depth + 1));
            case 6: return alg::mul(word(depth + 1), word(depth + 1));
            default: return pick(2) ? alg::sub(word(depth + 1), word(depth + 1)) : alg::div(word(depth + 1), word(depth + 1));
        }
    }
    void checked(std::vector<Value>& out)
    {
        const Value a = word(1), b = word(1);
        const u32 op = pick(4);
        const Value r = op == 0 ? alg::add(a, b) : op == 1 ? alg::sub(a, b) : op == 2 ? alg::mul(a, b) : alg::div(a, b);
        const Value fail = pick(3) ? panic_line(op == 3 ? 0x12 : 0x11) : pick(3) ? revert_line() : stale_line(alg::add(Value::small(101), low(word())));
        const Value c = op == 0 ? alg::cmp(Op::GT, a, r) : op == 1 ? alg::cmp(Op::GT, b, a) : op == 2 ? wraps(a, b) : alg::iszero(b);
        if (pick(4) == 0) {
            // (its condition in a name)
            const u32 n = 20 + pick(2);
            out.push_back(set(n, alg::iszero(c)));
            if (pick(3) == 0)
                line(out, 9);
            out.push_back(check(alg::iszero(tmp(n)), fail));
        } else {
            out.push_back(check(c, fail));
        }
        if (pick(3) == 0)
            line(out, 9);
        for (u32 k = pick(3); k < 3; ++k)
            pick(3) ? out.push_back(store(7 + pick(3), pick(3) ? r : alg::div(r, Value::small(1000)))) : name(out, r);
    }
    void name(std::vector<Value>& out, Value v)
    {
        const u32 n = 1 + pick(4);
        out.push_back(set(n, v));
        if (std::find(set_.begin(), set_.end(), n) == set_.end())
            set_.push_back(n);
    }
    void line(std::vector<Value>& out, u32 depth)
    {
        switch (pick(depth > 2 ? 4 : 9)) {
            case 0:
            case 1: return name(out, word());
            case 2:
                return out.push_back(pick(2)   ? store(pick(2) ? 5 : 1, word())
                                     : pick(2) ? setmem(Value::small(96 + 32 * pick(4)), word())
                                               : setmem(alg::add(Value::small(96), low(word())), word()));
            case 3: return pick(3) ? name(out, word()) : out.push_back(call(++calls_));
            case 4: {
                const std::vector<u32> was = set_;
                const Value c = pick(2) ? alg::to_bool(word()) : alg::cmp(Op::LT, word(), word());
                const Value t = block(depth + 1, pick(5) == 0);
                std::vector<u32> both = std::exchange(set_, was);
                const Value f = pick(3) ? block(depth + 1, false) : tr({});
                std::erase_if(both, [&](u32 n) { return std::find(set_.begin(), set_.end(), n) == set_.end(); });
                if (!t[t.size() - 1].is(Op::STOP))
                    set_ = both;
                return out.push_back(mk(Op::IF, c, t, f));
            }
            case 5: {
                const std::vector<u32> was = set_;
                const u32 outer = std::exchange(in_loop_, ++loops_);
                const Value i = Value::name(NameKind::LOOP, in_loop_), id = Value::name(NameKind::LOOP_ID, in_loop_);
                const Value next = mk(Op::CONTINUE, id, mk_list({mk(Op::SETVAR, i, alg::add(Value::small(1), i))}));
                std::vector<Value> body;
                for (u32 k = 1 + pick(3); k--;) {
                    pick(2) ? checked(body) : line(body, depth + 1);
                    if (pick(3) == 0) {
                        // (an arm that leaves the iteration, or the loop)
                        const std::vector<u32> here = set_;
                        std::vector<Value> arm;
                        if (pick(2))
                            line(arm, depth + 1);
                        arm.push_back(pick(2) ? next : mk(Op::BREAK, id));
                        set_ = here;
                        body.push_back(mk(Op::IF, alg::cmp(Op::LT, word(), word()), mk_trace(std::span<const Value>(arm)), tr({})));
                    }
                }
                body.push_back(next);
                in_loop_ = outer;
                set_ = was;
                return out.push_back(mk(Op::WHILE, alg::cmp(Op::LT, i, Value::small(2)), mk_trace(std::span<const Value>(body)), id,
                                        mk_list({mk(Op::SETVAR, i, Value::small(0))})));
            }
            default: return checked(out);
        }
    }
    Value block(u32 depth, bool stops)
    {
        std::vector<Value> out;
        for (u32 k = 1 + pick(depth ? 3 : 7); k--;)
            line(out, depth);
        if (stops)
            out.push_back(stop());
        return mk_trace(std::span<const Value>(out));
    }
    Value program()
    {
        std::vector<Value> out;
        const Value first = block(0, false);
        out.assign(first.begin(), first.end());
        for (const u32 n : set_)
            out.push_back(store(20 + n, tmp(n)));
        out.push_back(ret(word()));
        return mk_trace(std::span<const Value>(out));
    }

private:
    u64 x_;
    std::vector<u32> set_;
    u32 loops_ = 0, in_loop_ = 0, calls_ = 0;
};

}  // namespace

TEST_CASE("r12 checked ops: programs at random run as they did")
{
    u32 made = 0, named = 0;
    for (u64 seed = 1; seed <= 1500; ++seed) {
        Fixture fx;
        const Value body = Programs(seed).program();
        std::vector<FunctionInfo> before{fn_of(body)}, after = before;
        ContractShared shared;
        const auto table = safemath::rewrite(after, {}, shared);
        made += after[0].trace != body;
        named += count(after[0].trace, Op::SETVAR) > count(body, Op::SETVAR);
        const std::vector<Call> cs = calls(0x11111111);
        for (usize k = seed % 29; k < cs.size(); k += 29) {
            std::vector<exec::SimpleHost::Effect> e1, e2;
            const exec::Outcome a = run(before, nullptr, cs[k], e1), b = run(after, table.get(), cs[k], e2);
            const bool same = a.status == b.status && a.data == b.data &&
                              (a.status == exec::Status::Revert || a.status == exec::Status::Invalid || e1 == e2);
            if (!same) {
                CHECK_MESSAGE(same, "seed " << seed << " call " << k << ": " << exec::status_name(a.status) << " vs " << exec::status_name(b.status) << " "
                                            << b.note << "\n" << dump_trace(body) << "\n->\n" << dump_trace(after[0].trace));
                return;
            }
        }
    }
    // (the calls are made, some of them where the check stood)
    CHECK(made > 500);
    CHECK(named > 100);
}
