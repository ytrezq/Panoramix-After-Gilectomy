// Round 6, package 47: SafeMath's call repeated past the line that evaluates
// it (analysis/safemath.cpp, Rewriter::uses). The line that uses checked
// arithmetic gets the call where every run evaluates it; the lines after it
// get it too until one changes what it reads - but in an operand the text
// evaluates only on some runs (the second of an `and`, an `or`) the call
// would print as if its checks were skipped there (`require x and
// SafeMath.add(a, b)` - readability's lazy_safemath2, c00616's `if
// SafeMath.add(rd, b):` then `require ... and SafeMath.add(rd, b)` in its
// branch). The checks ran in the using line: there the plain arithmetic, the
// same value.
//
// Every rewrite is run by the trace machine against the original.
#include <doctest/doctest.h>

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

constexpr u32 SEL = 0x12345678;

FunctionInfo fn_of(Value body) {
    FunctionInfo f;
    f.kind = FunctionInfo::Kind::Selector;
    f.selector = SEL;
    f.entry.selector = SEL;
    f.entry.checks = mk_list({});
    f.entry.entry_lines = mk_trace({});
    f.trace = body;
    return f;
}

Value tr(std::initializer_list<Value> lines) { return mk_trace(lines); }
Value check(Value cond, Value fail) { return mk(Op::IF, cond, tr({fail}), tr({})); }
Value panic_line(i64 code) {
    return mk(Op::REVERT, mk(Op::DATA, mk(Op::SIZED, Value::small(4), Value::small(0x4e487b71)),
                             mk(Op::SIZED, Value::small(32), Value::small(code))));
}
Value cd(i64 off) { return mk(Op::CALLDATALOAD, Value::small(off)); }
Value st(i64 slot) { return mk(Op::STORAGE, Value::small(256), Value::small(0), Value::small(slot)); }
Value store(i64 slot, Value v) { return mk(Op::STORE, Value::small(256), Value::small(0), Value::small(slot), v); }

bool mentions(Value v, Op op) {
    if (v.is(op)) return true;
    for (const Value c : v.children())
        if (c.is_node() && mentions(c, op)) return true;
    return false;
}

std::vector<u8> word_bytes(const Word256& w) {
    std::vector<u8> b(32);
    w.to_be(b.data());
    return b;
}

// calls of every pair of a few words (and the slots 1 and 5 alike)
struct Call {
    std::vector<u8> calldata;
    Word256 slot1, slot5;
};
std::vector<Call> calls() {
    const std::vector<Word256> words = {Word256::of(0), Word256::of(1), Word256::of(7), Word256::of(1000),
                                        Word256{{~u64(0), ~u64(0), ~u64(0), ~u64(0)}},
                                        Word256{{0, 0, 0, u64(1) << 63}}};
    std::vector<Call> out;
    for (usize i = 0; i < words.size(); ++i)
        for (usize j = 0; j < words.size(); ++j) {
            Call c;
            c.calldata = {u8(SEL >> 24), u8(SEL >> 16), u8(SEL >> 8), u8(SEL)};
            for (const usize k : {i, j}) {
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
                  std::vector<exec::SimpleHost::Effect>& effects) {
    exec::Program p;
    p.functions = fns;
    p.safemath = table;
    exec::Machine m(p);
    exec::SimpleHost h;
    h.calldata = c.calldata;
    h.storage[Word256::of(1)] = c.slot1;
    h.storage[Word256::of(5)] = c.slot5;
    exec::Outcome o = m.call(h);
    effects = h.effects;
    return o;
}

struct Rewritten {
    std::vector<FunctionInfo> before, after;
    std::shared_ptr<const SafeMathTable> table;
};

Rewritten rewrite(Value body) {
    Rewritten r;
    r.before = {fn_of(body)};
    r.after = r.before;
    ContractShared shared;
    r.table = safemath::rewrite(r.after, {}, shared);
    for (const Call& c : calls()) {
        std::vector<exec::SimpleHost::Effect> e1, e2;
        const exec::Outcome a = run(r.before, nullptr, c, e1);
        const exec::Outcome b = run(r.after, r.table.get(), c, e2);
        INFO(exec::status_name(a.status) << " vs " << exec::status_name(b.status) << " " << b.note);
        CHECK(a.status == b.status);
        CHECK(a.data == b.data);
        CHECK(e1 == e2);
    }
    return r;
}

}  // namespace

TEST_CASE("r6 lazy repeats: past the using line, a lazy operand keeps the plain arithmetic") {
    Fixture fx;
    // stor5 - cd[4], checked (Panic(0x11)), stored (the use: the call), then
    // read again in the second operand of an `and`
    const Value a = st(5), b = cd(4);
    const Value diff = alg::sub(a, b);
    const Value ck = check(alg::cmp(Op::LT, a, b), panic_line(0x11));
    const Value v1 = Value::name(NameKind::TMP, 1);
    const Value lazy = mk(Op::SETVAR, v1, mk(Op::LAND, st(1), alg::cmp(Op::LE, diff, st(1))));
    const Value ret = mk(Op::RETURN, mk(Op::DATA, mk(Op::SIZED, Value::small(32), v1)));
    Rewritten r = rewrite(tr({ck, store(2, diff), lazy, ret}));
    REQUIRE(r.table);
    REQUIRE(r.after[0].trace.size() == 3);
    CHECK_MESSAGE(mentions(r.after[0].trace[0], Op::SAFEMATH), dump_trace(r.after[0].trace));
    // (the line after it: as it was, the arithmetic plain)
    CHECK_MESSAGE(r.after[0].trace[1] == lazy, dump_trace(r.after[0].trace));
    // ... and an operand it evaluates at once gets the call still
    const Value eager = mk(Op::SETVAR, v1, mk(Op::LAND, alg::cmp(Op::LE, diff, st(1)), st(1)));
    r = rewrite(tr({ck, store(2, diff), eager, ret}));
    REQUIRE(r.table);
    REQUIRE(r.after[0].trace.size() == 3);
    CHECK_MESSAGE(mentions(r.after[0].trace[1], Op::SAFEMATH), dump_trace(r.after[0].trace));
}

TEST_CASE("r6 lazy repeats: an if that evaluates the call, its branch's lazy operand plain") {
    Fixture fx;
    // c00616's `if SafeMath.add(rd, b):` then in its branch `require x and
    // SafeMath.add(rd, b)` - here a sub, checked, the if's condition its use
    const Value a = st(5), b = cd(4);
    const Value diff = alg::sub(a, b);
    const Value ck = check(alg::cmp(Op::LT, a, b), panic_line(0x11));
    const Value inner = mk(Op::REQUIRE, mk(Op::LAND, st(1), diff));
    const Value use = mk(Op::IF, alg::cmp(Op::LT, diff, Value::small(7)), tr({inner, store(2, diff)}), tr({}));
    Rewritten r = rewrite(tr({ck, use, V("(stop)")}));
    REQUIRE(r.table);
    const Value t = r.after[0].trace;
    REQUIRE(t.size() == 2);
    REQUIRE(t[0].is(Op::IF));
    CHECK_MESSAGE(mentions(t[0][0], Op::SAFEMATH), dump_trace(t));
    // (the branch: the require's lazy operand plain, the store's value the call)
    REQUIRE(t[0][1].size() == 2);
    CHECK_MESSAGE(t[0][1][0] == inner, dump_trace(t));
    CHECK_MESSAGE(mentions(t[0][1][1], Op::SAFEMATH), dump_trace(t));
}
