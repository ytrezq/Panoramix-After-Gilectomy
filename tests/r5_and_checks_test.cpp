// Round 5, package 01 - tranche 2's bug 2: a check that reverts is made a
// SafeMath call (lot 8) only where the printed text evaluates it in every
// run that reaches it. The text prints a bitwise AND or OR as `and`, `or`
// where only its truth counts, and its interpreter runs them as python does:
// the second operand only where the first lets it. Maple's
// convertToExitAssets (c00902, c00903), solidity's checked shares * (a - b),
// printed `if shares and SafeMath.sub2(a, b) != (shares * a - shares * b) /
// shares: revert`, returned 0 where the code fails with Panic(0x11), shares
// being 0 - round 2's c00158, c00160 (Aave's getReserveNormalizedIncome:
// `rate and SafeMath.sub(block.timestamp, t) > -1 / rate`) the same. Nor is
// a call's gas such a place: the text never evaluates it. Where the next
// check's call holds the result as an operand (the product's call, made
// first: SafeMath.mul(x, a - b)), the check is put there:
// SafeMath.mul(x, SafeMath.sub(a, b)); else, the operand of the bitwise
// `and`, `or` that holds it is turned first (`if SafeMath.sub(a, b) > -1 /
// rate and rate`); else the check stays a line.
//
// Each case is rewritten, then its text - def SafeMath and the function, as
// pancxx prints them - is run by the text's interpreter (text_check's)
// against the trace machine on the original, on calls that reach every
// check; and the rewritten trace runs as the original in the trace machine.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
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
#include "validate/text_interp.hpp"
#include "validate/text_parser.hpp"
#include "validate/world.hpp"

using namespace pan;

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

// the function: its signature in the text, its selector in both
constexpr std::string_view SIG = "f(uint256,uint256,uint256,uint256)";
constexpr std::string_view HEAD =
    "def f(uint256 _param1, uint256 _param2, uint256 _param3, uint256 _param4): # not payable\n";

FunctionInfo fn_of(Value body)
{
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = validate::text::selector_of(SIG);
    f.entry.selector = f.selector;
    f.entry.checks = mk_list({});
    f.entry.entry_lines = mk_trace({});
    f.trace = body;
    return f;
}

Value cd(i64 off) { return mk(Op::CALLDATALOAD, Value::small(off)); }
Value tr(std::initializer_list<Value> lines) { return mk_trace(lines); }
Value check(Value cond, Value fail) { return mk(Op::IF, cond, tr({fail}), tr({})); }
Value panic_line(i64 code)
{
    return mk(Op::REVERT, mk(Op::DATA, mk(Op::SIZED, Value::small(4), Value::small(0x4e487b71)),
                             mk(Op::SIZED, Value::small(32), Value::small(code))));
}
Value ret(Value v) { return mk(Op::RETURN, mk(Op::DATA, mk(Op::SIZED, Value::small(32), v))); }
Value max_word() { return alg::bnot(Value::small(0)); }

bool mentions(Value v, Op op)
{
    if (v.is(op))
        return true;
    for (const Value c : v.children())
        if (c.is_node() && mentions(c, op))
            return true;
    return false;
}

// a SafeMath call in an operand the text may skip: after the first of an
// `and`, an `or` (LAND, LOR, and AND, OR printed so)
bool lazy_call(Value v)
{
    const std::span<const Value> ops = v.children();
    const bool lazy = v.is(Op::LAND) || v.is(Op::LOR) || v.is(Op::AND) || v.is(Op::OR);
    for (usize k = 0; k < ops.size(); ++k)
        if (ops[k].is_node() && ((lazy && k > 0 && mentions(ops[k], Op::SAFEMATH)) || lazy_call(ops[k])))
            return true;
    return false;
}

struct Rewritten {
    std::vector<FunctionInfo> before, after;
    std::shared_ptr<const SafeMathTable> table;
};

Rewritten rewrite(Value body)
{
    Rewritten r;
    r.before = {fn_of(body)};
    r.after = r.before;
    ContractShared shared;
    r.table = safemath::rewrite(r.after, {}, shared);
    return r;
}

// the text pancxx prints: def SafeMath (when there's one), the function
std::string text_of(const Rewritten& r)
{
    std::string s;
    if (r.table) {
        output::detail::Out o(false);
        output::detail::safemath_block(o, output::detail::contract_names(nullptr, r.table.get(), nullptr), nullptr);
        s = o.s;
    }
    s += HEAD;
    s += output::print_trace(r.after[0].trace, output::TraceContext{nullptr, nullptr, false, nullptr, r.table.get()});
    return s;
}

// the calls: the four params, each one of 0, 1, 2^128, the largest word
std::vector<std::vector<u8>> calls()
{
    const std::vector<Word256> words = {Word256::of(0), Word256::of(1), Word256{{0, 0, 1, 0}},
                                        Word256{{~u64(0), ~u64(0), ~u64(0), ~u64(0)}}};
    const u32 sel = validate::text::selector_of(SIG);
    std::vector<std::vector<u8>> out;
    for (usize n = 0; n < 256; ++n) {
        std::vector<u8> c = {u8(sel >> 24), u8(sel >> 16), u8(sel >> 8), u8(sel)};
        for (usize k = 0; k < 4; ++k) {
            u8 w[32];
            words[(n >> (2 * k)) & 3].to_be(w);
            c.insert(c.end(), w, w + 32);
        }
        out.push_back(std::move(c));
    }
    return out;
}

// how a run ended: its status, its data
struct End {
    std::string status;
    std::vector<u8> data;
    bool operator==(const End&) const = default;
};
std::ostream& operator<<(std::ostream& os, const End& e)
{
    os << e.status << ' ';
    for (const u8 b : e.data)
        os << "0123456789abcdef"[b >> 4] << "0123456789abcdef"[b & 15];
    return os;
}

End trace_end(std::span<const FunctionInfo> fns, const SafeMathTable* table, const std::vector<u8>& calldata)
{
    exec::Program p;
    p.functions = fns;
    p.safemath = table;
    exec::Machine m(p);
    exec::SimpleHost h;
    h.calldata = calldata;
    h.call_env.caller = Word256::of(0xca11e7);
    const exec::Outcome o = m.call(h);
    switch (o.status) {
        case exec::Status::Stop: return {"stop", {}};
        case exec::Status::Return: return {"return", o.data};
        case exec::Status::Revert: return {"revert", o.data};
        case exec::Status::Invalid: return {"invalid", {}};
        default: return {std::string("inconclusive: ") + exec::status_name(o.status) + " " + o.note, {}};
    }
}

End text_end(const validate::text::Program& program, const std::vector<u8>& calldata)
{
    validate::SeededWorld world{validate::WorldConfig{.random = false}};
    validate::State state{world, world.contract_address(), validate::Bytes{0x00}};
    validate::CallContext c;
    c.caller = world.actors().front();
    c.origin = c.caller;
    c.calldata = calldata;
    validate::text::Interpreter interp(program);
    const validate::Effects e = interp.run(state, c);
    switch (e.end.status) {
        case validate::Status::stop: return {"stop", {}};
        case validate::Status::return_: return {"return", e.end.data};
        case validate::Status::revert: return {"revert", e.end.data};
        case validate::Status::invalid: return {"invalid", {}};
        default: return {"inconclusive: " + e.end.note, {}};
    }
}

// the rewritten trace and its text run as the original on every call
void same_runs(const Rewritten& r)
{
    const std::string text = text_of(r);
    INFO(text);
    const validate::text::Program program = validate::text::parse(text);
    for (const std::string& e : program.errors)
        MESSAGE(e);
    REQUIRE(program.errors.empty());
    usize failures = 0;
    for (const std::vector<u8>& c : calls()) {
        const End want = trace_end(r.before, nullptr, c);
        REQUIRE(want.status.find("inconclusive") == std::string::npos);
        failures += want.status == "revert";
        CHECK(trace_end(r.after, r.table.get(), c) == want);
        CHECK(text_end(program, c) == want);
    }
    // (the calls reach the checks: some fail)
    CHECK(failures > 0);
}

}  // namespace

TEST_CASE("r5 01: a checked a - b used where the printed `and` or `or` may skip it: the call where it runs in every run")
{
    Fixture fx;
    const Value x = cd(4), a = cd(36), b = cd(68), c = cd(100);
    const Value diff = alg::sub(a, b);
    const Value prod = alg::mul(x, diff);  // (the algebra distributes it: x * a - x * b)
    SUBCASE("solidity's mul check `iszero(or(iszero(x), eq(y, div(mul(x, y), x))))`: `x and y != x * y / x` (c00902)")
    {
        const Value ck_sub = check(alg::cmp(Op::GT, diff, a), panic_line(0x11));
        const Value cond = mk(Op::AND, alg::to_bool(x), alg::iszero(alg::cmp(Op::EQ, diff, alg::div(prod, x))));
        const Value body = tr({ck_sub, check(cond, panic_line(0x11)), ret(alg::div(prod, c))});
        const Rewritten r = rewrite(body);
        // the product's call made first, the subtraction's its operand -
        // SafeMath.mul(x, SafeMath.sub(a, b)) / c, both evaluated in every
        // run, the subtraction's checks first: no line of checks left
        REQUIRE(r.table);
        CHECK(r.table->fns.size() == 2);
        REQUIRE(r.after[0].trace.size() == 1);
        const Value v = r.after[0].trace[0][0][0][1];  // RETURN(DATA(SIZED(32, DIV(mul, c))))
        REQUIRE(v.is(Op::DIV, 2));
        REQUIRE(v[0].is(Op::SAFEMATH));
        CHECK(r.table->fns[usize(v[0][0].small_val())].op == SafeMathTable::Arith::Mul);
        CHECK(v[0][2].is(Op::SAFEMATH));
        same_runs(r);
    }
    SUBCASE("the same, the subtraction's check failing otherwise: its call the product's operand, each failing as it did")
    {
        // (r12, the checks left calls where they stand: SafeMath.mul(x,
        // SafeMath.sub(a, b)) / c - the operand's call runs first, its failure
        // without data before the product's Panic(0x11))
        const Value ck_sub = check(alg::cmp(Op::GT, diff, a), mk(Op::REVERT, None));
        const Value cond = mk(Op::AND, alg::to_bool(x), alg::iszero(alg::cmp(Op::EQ, diff, alg::div(prod, x))));
        const Value body = tr({ck_sub, check(cond, panic_line(0x11)), ret(alg::div(prod, c))});
        const Rewritten r = rewrite(body);
        REQUIRE(r.table);
        CHECK(r.table->fns.size() == 2);
        REQUIRE(r.after[0].trace.size() == 1);
        const Value v = r.after[0].trace[0][0][0][1];
        REQUIRE(v.is(Op::DIV, 2));
        REQUIRE(v[0].is(Op::SAFEMATH));
        CHECK(r.table->fns[usize(v[0][0].small_val())].op == SafeMathTable::Arith::Mul);
        CHECK(v[0][2].is(Op::SAFEMATH));
        CHECK_FALSE(lazy_call(r.after[0].trace));
        same_runs(r);
    }
    SUBCASE("solidity 0.8.10's mul check `and(iszero(iszero(x)), gt(y, div(max, x)))`: `x and y > -1 / x` (c00158)")
    {
        // (r12: the product, distributed, is recognized in this form too: one line,
        // the calls its operands)
        const Value ck_sub = check(alg::cmp(Op::LT, a, b), panic_line(0x11));
        const Value cond = mk(Op::AND, alg::to_bool(x), alg::cmp(Op::GT, diff, alg::div(max_word(), x)));
        const Value body = tr({ck_sub, check(cond, panic_line(0x11)), ret(alg::div(prod, c))});
        const Rewritten r = rewrite(body);
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == SafeMathTable::Arith::Sub);
        REQUIRE(r.after[0].trace.size() == 1);
        CHECK(mentions(r.after[0].trace[0], Op::SAFEMATH));
        CHECK_FALSE(lazy_call(r.after[0].trace));
        same_runs(r);
    }
    SUBCASE("an if's `not x or y > c` (a bitwise or of truth values): `y > c or not x`")
    {
        const Value ck_sub = check(alg::cmp(Op::LT, a, b), panic_line(0x11));
        const Value cond = mk(Op::OR, alg::iszero(x), alg::cmp(Op::GT, diff, c));
        const Value body = tr({ck_sub, mk(Op::IF, cond, tr({ret(Value::small(1))}), tr({ret(Value::small(2))}))});
        const Rewritten r = rewrite(body);
        REQUIRE(r.table);
        REQUIRE(r.after[0].trace.size() == 1);
        CHECK(mentions(r.after[0].trace[0][0][0], Op::SAFEMATH));
        CHECK_FALSE(lazy_call(r.after[0].trace));
        same_runs(r);
    }
    SUBCASE("an if's `not x and y <= c` (the zero test of a bitwise or): `y <= c and not x`")
    {
        const Value ck_sub = check(alg::cmp(Op::LT, a, b), panic_line(0x11));
        const Value cond = mk(Op::ISZERO, mk(Op::OR, x, alg::cmp(Op::GT, diff, c)));
        const Value body = tr({ck_sub, mk(Op::IF, cond, tr({ret(Value::small(1))}), tr({ret(Value::small(2))}))});
        const Rewritten r = rewrite(body);
        REQUIRE(r.table);
        REQUIRE(r.after[0].trace.size() == 1);
        CHECK(mentions(r.after[0].trace[0][0][0][0], Op::SAFEMATH));
        CHECK_FALSE(lazy_call(r.after[0].trace));
        same_runs(r);
    }
    SUBCASE("the use in the first operand, evaluated in every run: the call there")
    {
        const Value ck_sub = check(alg::cmp(Op::LT, a, b), panic_line(0x11));
        const Value cond = mk(Op::AND, alg::cmp(Op::GT, diff, c), alg::to_bool(x));
        const Value body = tr({ck_sub, mk(Op::IF, cond, tr({ret(Value::small(1))}), tr({ret(Value::small(2))}))});
        const Rewritten r = rewrite(body);
        REQUIRE(r.table);
        CHECK(r.table->fns[0].op == SafeMathTable::Arith::Sub);
        CHECK(r.after[0].trace.size() == 1);
        CHECK(mentions(r.after[0].trace[0][0][0], Op::SAFEMATH));
        same_runs(r);
    }
    SUBCASE("an operand before it holds another call: not turned past it, the call where the check stood")
    {
        // (the add's call, made first, in the first operand: the
        // subtraction's operand put first would leave it to the `and`)
        const Value sum = alg::add(x, a);
        const Value ck_add = check(alg::cmp(Op::LT, sum, x), panic_line(0x11));
        const Value ck_sub = check(alg::cmp(Op::LT, a, b), panic_line(0x11));
        const Value cond = mk(Op::AND, alg::cmp(Op::GT, sum, c), alg::cmp(Op::GT, diff, c));
        const Value body =
            tr({ck_add, ck_sub, mk(Op::IF, cond, tr({ret(Value::small(1))}), tr({ret(Value::small(2))}))});
        const Rewritten r = rewrite(body);
        REQUIRE(r.table);
        CHECK(r.table->fns.size() == 2);
        // (r12: a line of its own, run in every run the check was, `_2 =
        // SafeMath.sub(a, b)`; the `and` reads its name)
        REQUIRE(r.after[0].trace.size() == 2);
        REQUIRE(r.after[0].trace[0].is(Op::SETVAR, 2));
        CHECK(r.after[0].trace[0][1].is(Op::SAFEMATH));
        CHECK_FALSE(mentions(r.after[0].trace[0][1], Op::ADD));
        CHECK_FALSE(lazy_call(r.after[0].trace));
        same_runs(r);
    }
    SUBCASE("x and y of a lazy `and` (LAND): never turned, the call where the check stood")
    {
        const Value ck_sub = check(alg::cmp(Op::LT, a, b), panic_line(0x11));
        const Value cond = mk(Op::LAND, x, alg::cmp(Op::GT, diff, c));
        const Value body = tr({ck_sub, mk(Op::IF, cond, tr({ret(Value::small(1))}), tr({ret(Value::small(2))}))});
        const Rewritten r = rewrite(body);
        REQUIRE(r.table);
        CHECK(r.table->fns.size() == 1);
        REQUIRE(r.after[0].trace.size() == 2);
        REQUIRE(r.after[0].trace[0].is(Op::SETVAR, 2));
        CHECK(r.after[0].trace[0][1].is(Op::SAFEMATH));
        CHECK(r.after[0].trace[1][0].is(Op::LAND, 2));
        CHECK_FALSE(lazy_call(r.after[0].trace));
        same_runs(r);
    }
}

TEST_CASE("r5 01: a checked result used only in a call's gas keeps its check (the text never evaluates the gas)")
{
    Fixture fx;
    const Value a = cd(36), b = cd(68);
    const Value diff = alg::sub(a, b);
    const Value ck_sub = check(alg::cmp(Op::LT, a, b), panic_line(0x11));
    SUBCASE("in the gas only: the check stays, its operation's call where it stood")
    {
        const Value call = mk(Op::CALL, {Value::small(1), diff, Value::leaf(Op::CALLER), Value::small(0), None, None});
        const Value body = tr({ck_sub, call, V("(stop)")});
        const Rewritten r = rewrite(body);
        // (r12: a line that evaluates it, before the call - never in the gas)
        REQUIRE(r.table);
        const Value t = r.after[0].trace;
        REQUIRE(t.size() == 3);
        CHECK(mentions(t[0], Op::SAFEMATH));
        REQUIRE(t[1].is(Op::CALL));
        CHECK_FALSE(mentions(t[1], Op::SAFEMATH));
    }
    SUBCASE("in the value too (Gnosis Safe's refund: value x wei, gas 2300 * (not x)): the call, evaluated there")
    {
        const Value gas = mk(Op::MUL, Value::small(2300), mk(Op::ISZERO, diff));
        const Value call = mk(Op::CALL, {Value::small(1), gas, Value::leaf(Op::CALLER), diff, None, None});
        const Value body = tr({ck_sub, call, V("(stop)")});
        const Rewritten r = rewrite(body);
        REQUIRE(r.table);
        REQUIRE(r.after[0].trace.size() == 2);
        CHECK(r.after[0].trace[0][3].is(Op::SAFEMATH));
        CHECK(mentions(r.after[0].trace[0][1], Op::SAFEMATH));
    }
}
