// Round 5, package 19: cleanup_conds carries what both branches of an if
// agree on past it (Harvest's nested initializer blocks: `_initializing`
// true on both arms - the condition in one, the write of 257 in the other),
// learns from the lines (a variable set to a value the facts decide, a
// field of a slot written), and decides the comparisons inside a line's
// expressions (c00974: `x > 2` in a revert's data after `if x >= 3:
// revert`). Each pass checked by running the trace before and after in the
// trace machine on random worlds.
#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "core/evmint.hpp"
#include "exec/machine.hpp"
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

// a random world: storage words from the slot (often a few bits only: the
// flags of slot 0 take every value), calldata of words, call answers
struct World final : exec::SimpleHost {
    u64 seed;
    explicit World(u64 s) : seed(s) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 31 && (seed & 1)) ? 0 : u8(r);
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        call_answer = exec::CallResult{(seed % 2) == 0, std::vector<u8>(seed % 5 == 0 ? 0 : 64, u8(seed))};
    }
    Word256 initial(const Word256& slot) override {
        u8 b[32];
        slot.to_be(b);
        u64 h = seed;
        for (u8 x : b) h = mix(h ^ x);
        if (seed % 4 == 1) return Word256::of(h % 4);
        if (seed % 4 == 2) return Word256::of((h % 4) << 8 | (h >> 8) % 4);
        Word256 w{};
        w.limb[0] = h;
        w.limb[1] = mix(h);
        return w;
    }
};

// t and u run the same on n worlds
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
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

Value conds(Value t) {
    Value u = S::cleanup_conds(t);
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

usize count_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = v.is_expr() && v.op() == op ? 1 : 0;
    for (Value a : v.args()) n += count_op(a, op);
    return n;
}

Value tmp(u32 k) { return Value::name(NameKind::TMP, k); }
Value tr(std::initializer_list<Value> lines) { return mk_trace(lines); }
Value setvar(Value v, Value e) { return mk(Op::SETVAR, v, e); }
Value if_(Value c, Value t, Value e) { return mk(Op::IF, c, t, e); }
Value field(i64 size, i64 off, i64 slot) {
    return mk(Op::STORAGE, Value::small(size), Value::small(off), Value::small(slot));
}
Value store(i64 size, i64 off, i64 slot, Value v) {
    return mk(Op::STORE, Value::small(size), Value::small(off), Value::small(slot), v);
}
Value revert_none() { return mk(Op::REVERT, None); }
Value stop() { return V("(stop)"); }

// OpenZeppelin 3's `initializer` modifier, as the VM leaves it once inlined:
// the flags _initialized (bits 0..7) and _initializing (bits 8..15) of slot 0
// - require(_initializing || isConstructor || !_initialized); if
// !_initializing, both set and reset after the body
Value initializer(Value body, u32 base) {
    const Value initializing = field(8, 8, 0), initialized = field(8, 0, 0);
    const Value a = tmp(base), b = tmp(base + 1), c = tmp(base + 2), top = tmp(base + 3);
    return tr({
        if_(initializing, tr({setvar(a, initializing)}), tr({setvar(a, alg::iszero(V("(calldataload 68)")))})),
        if_(a, tr({setvar(b, a)}), tr({setvar(b, alg::iszero(initialized))})),
        if_(alg::iszero(b), tr({revert_none()}), tr({})),
        if_(initializing, tr({setvar(top, Value::small(0))}),
            tr({setvar(c, initializing), store(16, 0, 0, Value::small(257)), setvar(top, alg::iszero(c))})),
        body,
        if_(top, tr({store(8, 8, 0, Value::small(0))}), tr({})),
    });
}

Value flatten(Value t) {
    std::vector<Value> out;
    for (Value l : t.args()) {
        if (l.is_list())
            for (Value x : l.args()) out.push_back(x);
        else
            out.push_back(l);
    }
    return mk_trace(std::span<const Value>(out.data(), out.size()));
}

}  // namespace

TEST_CASE("r5 conds: Harvest's nested initializers - the inner blocks dead past the outer one") {
    Fixture f;
    // three nested: the outer one's checks and flags stay, the inner ones' go
    const Value inner = flatten(initializer(tr({store(256, 0, 7, V("(calldataload 4)"))}), 20));
    const Value middle = flatten(initializer(flatten(tr({store(256, 0, 8, Value::small(1)), inner})), 10));
    const Value t = flatten(tr({flatten(initializer(middle, 1)), stop()}));
    Value u = t;
    // (the passes' rounds: a variable set to a decided value read by the next if)
    for (int k = 0; k < 3; ++k) u = conds(u);
    // one revert left (the outer require), one test of _initializing setting the
    // flags, one reset: the inner blocks' branches gone
    CHECK(count_op(u, Op::REVERT) == 1);
    CHECK(count_op(u, Op::STORE) == 4);
    CHECK(same_runs(t, u));
}

TEST_CASE("r5 conds: a fact both branches make true holds past the if, one only doesn't") {
    Fixture f;
    const Value flag = field(256, 0, 3);
    SUBCASE("the condition in one branch, a write of a non-zero value in the other") {
        const Value t = tr({if_(flag, tr({setvar(tmp(1), Value::small(0))}),
                                tr({store(256, 0, 3, Value::small(5)), setvar(tmp(1), Value::small(1))})),
                            if_(flag, tr({store(256, 0, 4, Value::small(1))}), tr({revert_none()})), stop()});
        Value u = conds(t);
        CHECK_FALSE(has_op(u, Op::REVERT));
    }
    SUBCASE("a write of 0 in the other: undecided") {
        const Value t = tr({if_(flag, tr({setvar(tmp(1), Value::small(0))}),
                                tr({store(256, 0, 3, V("(calldataload 4)")), setvar(tmp(1), Value::small(1))})),
                            if_(flag, tr({store(256, 0, 4, Value::small(1))}), tr({revert_none()})), stop()});
        Value u = conds(t);
        CHECK(has_op(u, Op::REVERT));
    }
    SUBCASE("written in one branch only") {
        const Value t = tr({if_(V("(calldataload 4)"), tr({store(256, 0, 3, Value::small(5))}), tr({})),
                            if_(flag, tr({store(256, 0, 4, Value::small(1))}), tr({revert_none()})), stop()});
        Value u = conds(t);
        CHECK(has_op(u, Op::REVERT));
    }
    SUBCASE("a write of the field's bits forgets it, a write of other bits doesn't") {
        const Value t1 = tr({store(16, 0, 0, Value::small(257)), store(8, 8, 0, Value::small(0)),
                             if_(field(8, 8, 0), tr({revert_none()}), tr({})), stop()});
        Value u1 = conds(t1);
        CHECK_FALSE(has_op(u1, Op::REVERT));  // (the second write's 0 known)
        const Value t2 = tr({store(16, 0, 0, Value::small(257)), store(8, 8, 0, V("(calldataload 4)")),
                             if_(field(8, 8, 0), tr({revert_none()}), tr({})), stop()});
        CHECK(has_op(conds(t2), Op::REVERT));
        const Value t3 = tr({store(16, 0, 0, Value::small(257)), store(8, 16, 0, V("(calldataload 4)")),
                             if_(field(8, 8, 0), tr({stop()}), tr({revert_none()}))});
        CHECK_FALSE(has_op(conds(t3), Op::REVERT));
    }
    SUBCASE("a call between: storage may have changed") {
        const Value t = tr({store(256, 0, 3, Value::small(5)),
                            mk(Op::CALL, {Value::small(1), Value::leaf(Op::GAS, 1), Value::leaf(Op::CALLER), Value::small(0), None, None}),
                            if_(flag, tr({stop()}), tr({revert_none()}))});
        CHECK(has_op(conds(t), Op::REVERT));
    }
    SUBCASE("a write of a value that reads the slot: nothing learned") {
        const Value t = tr({store(256, 0, 3, alg::add(flag, Value::small(1))),
                            if_(alg::cmp(Op::EQ, flag, alg::add(flag, Value::small(1))), tr({stop()}), tr({revert_none()}))});
        Value u = conds(t);
        (void)u;
    }
}

TEST_CASE("r5 conds: a comparison in a line's expression that a dominating check decides (c00974)") {
    Fixture f;
    const Value x = mk(Op::MASK_SHL, Value::small(8), Value::small(248), Value::small(-248), V("(calldataload 4)"));
    const Value gt2 = alg::cmp(Op::GT, x, Value::small(2));
    const Value sel = alg::bxor(Value::small(0xf9ade075), alg::mul(Value::small(0xb7e59b04), gt2));
    const Value val = alg::bxor(alg::mul(gt2, alg::bxor(x, Value::small(0x21))), x);
    const Value data = mk(Op::DATA, mk(Op::SIZED, Value::small(4), sel), mk(Op::SIZED, Value::small(32), val));
    const Value t = tr({if_(alg::cmp(Op::GE, x, Value::small(3)), tr({revert_none()}), tr({})),
                        if_(x, tr({if_(alg::iszero(alg::cmp(Op::EQ, x, Value::small(1))), tr({mk(Op::REVERT, data)}), tr({}))}), tr({})),
                        stop()});
    Value u = conds(t);
    // the error's selector a number, its value x: no comparison left in the data
    bool found = false;
    std::vector<Value> todo{u};
    while (!todo.empty()) {
        Value v = todo.back();
        todo.pop_back();
        if (v.is(Op::REVERT, 1) && v[0].is(Op::DATA)) {
            found = true;
            CHECK(v[0][0] == mk(Op::SIZED, Value::small(4), Value::small(0xf9ade075)));
            CHECK(count_op(v, Op::GT) == 0);
        }
        if (v.is_expr() || v.is_list())
            for (Value a : v.args()) todo.push_back(a);
    }
    CHECK(found);
}

TEST_CASE("r5 conds: a variable set to a value the facts decide") {
    Fixture f;
    const Value c = V("(calldataload 4)");
    // in the branch where c is 0: v = c is 0, `not v` is 1
    const Value t = tr({if_(c, tr({setvar(tmp(1), Value::small(5))}), tr({setvar(tmp(2), c), setvar(tmp(1), alg::iszero(tmp(2)))})),
                        if_(tmp(1), tr({stop()}), tr({revert_none()}))});
    Value u = conds(t);
    CHECK_FALSE(has_op(u, Op::REVERT));
}

TEST_CASE("r5 conds: a checked subtraction's test after the require that decides it (c00829)") {
    Fixture f;
    // require b <= a, 'message'; then the compiler's a - b > a: b > a, false
    const Value a = field(256, 0, 5), b = V("(calldataload 4)");
    const Value panic = mk(Op::REVERT, mk(Op::DATA, mk(Op::SIZED, Value::small(4), Value::small(0x4e487b71)),
                                          mk(Op::SIZED, Value::small(32), Value::small(0x11))));
    const Value diff = alg::sub(a, b);
    const Value t = tr({if_(alg::cmp(Op::GT, b, a), tr({revert_none()}), tr({})),
                        if_(alg::cmp(Op::GT, diff, a), tr({panic}), tr({})), store(256, 0, 5, diff), stop()});
    Value u = conds(t);
    CHECK(count_op(u, Op::REVERT) == 1);
    // without the require: the test stays (a - b wraps where b > a)
    const Value t2 = tr({if_(alg::cmp(Op::GT, diff, a), tr({panic}), tr({})), store(256, 0, 5, diff), stop()});
    CHECK(count_op(conds(t2), Op::REVERT) == 1);
    CHECK(has_op(conds(t2), Op::GT));
}

TEST_CASE("r5 conds: past the cap of facts, the first and the newest stay - the newest decide the lines near them") {
    Fixture f;
    // 70 nested checks of other words, then x < 3 known: x > 5 decided
    const Value x = V("(calldataload 4)");
    Value inner = tr({if_(alg::cmp(Op::GT, x, Value::small(5)), tr({revert_none()}), tr({stop()}))});
    inner = tr({if_(alg::cmp(Op::LT, x, Value::small(3)), inner, tr({stop()}))});
    for (int k = 0; k < 70; ++k) {
        const Value w = alg::add(V("(calldataload 36)"), Value::small(k));
        inner = tr({if_(alg::cmp(Op::LT, w, Value::small(1000000)), inner, tr({stop()}))});
    }
    CHECK_FALSE(has_op(conds(inner), Op::REVERT));
}
