// Round 6 (package 38): a join's arm decided by a check past it - the
// raw_return count regressions the strict baselines list for Uniswap's
// QuoterV2 quoteExactInputSingle / quoteExactOutputSingle (`return mem[_14 +
// 32], address(mem[_14 + 64]), ...`).
//
// QuoterV2 decodes the quote from the swap's revert data: `reason` is the
// empty bytes at 96 (no return data) or the data copied at the free
// pointer, joined into one variable (`if not return_data.size: _14 = 96
// else: ... _14 = 800`) before `if mem[_14] != 96: revert` - which every
// path of the first arm takes (mem[96] is 0). The memory pass knew past the
// join only what both arms agree on: the data copied lost. Now the lines
// from the join to such a check (one that reads a merge variable) are
// walked once more for each arm with the arm's values; where the check
// surely ends one arm and not the other, the walk goes on past it with what
// it knew there and the other arm's data (the bytes it copied, constants)
// and values. Only for arms that set the merge variables to constants
// (where the bytes lie): a value read from the state is a select the later
// passes fold (min_ifs), and an arm's state brought in earlier changes the
// forms the later passes print (c00603's `address(ext_call.return_data[0])`
// for `ext_call.return_data[12 len 20]`).
//
// Each memory pass is checked by running the trace before and after in the
// trace machine on random worlds.
#include <doctest/doctest.h>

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
#include "core/order.hpp"
#include "exec/machine.hpp"
#include "simplify/effects.hpp"
#include "simplify/internal.hpp"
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
        S::run_flags().fresh = true;  // (a call's start: memory is zeroes)
    }
    ~Fixture() {
        S::run_flags() = S::RunFlags{};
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

// a random world: calldata of words (zero, small or 96 often: the checks
// taken both ways)
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            const u64 kind = (seed + i / 32) % 4;
            calldata[i] = (i >= 4 && (i - 4) % 32 < 31 && kind != 0) ? 0 : u8(r);
            if (i >= 4 && (i - 4) % 32 == 31 && kind == 1) calldata[i] = 96;
            if (i >= 4 && (i - 4) % 32 == 31 && kind == 2) calldata[i] = 0;
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

bool same_runs(Value t, Value u, int n = 64) {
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
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
    }
    return true;
}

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

Value mems(const std::string& text) {
    Value t = V(text);
    Vars vars(t);
    Value u = S::cleanup_mems(t);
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

// the RETURN lines of t (its nested lists searched)
void returns_of(Value v, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is(Op::RETURN)) {
        out.push_back(v);
        return;
    }
    for (Value a : v.args()) returns_of(a, out);
}
// t returns r (some RETURN of it is r)
bool returns(Value t, const char* r) {
    std::vector<Value> rs;
    returns_of(t, rs);
    return std::find(rs.begin(), rs.end(), V(r)) != rs.end();
}
// the SETVARs of name to value in t
u32 sets(Value t, Value name, Value value) {
    if (!(t.is_expr() || t.is_list())) return 0;
    u32 n = t.is(Op::SETVAR, 2) && t[0] == name && t[1] == value ? 1 : 0;
    for (Value a : t.args()) n += sets(a, name, value);
    return n;
}
// t's one RETURN is a variable's word: 0 on the path of the empty bytes, w on
// the other (r12: what each path holds at tmp14 + 32 - no decision made)
bool returns_either(Value t, const char* w) {
    std::vector<Value> rs;
    returns_of(t, rs);
    if (rs.size() != 1 || !rs[0][0].is(Op::SIZED, 2)) return false;
    const Value n = rs[0][0][1];
    return n.is_name(NameKind::TMP) && sets(t, n, V("0")) == 1 && sets(t, n, V(w)) == 1;
}

// the join: no data (cd[4] == 0) - the empty bytes at 96 - or the data at 800
const std::string kJoin =
    "(if (iszero (calldataload 4)) {(setvar tmp14 96)} "
    "{(setmem (range 800 32) (sized 32 (calldataload 36))) (setmem (range 832 32) (sized 32 (calldataload 68))) "
    "(setvar tmp14 800)}) ";
// lines between the join and the check that touch neither
const std::string kBetween = "(setmem (range 0 32) (sized 32 caller)) (setmem (range 64 32) (sized 32 960)) ";

}  // namespace

TEST_CASE("r6 join arms: a check past a join that ends one arm - the walk goes on with the other's state (QuoterV2)") {
    Fixture fx;
    // `if mem[_14] != 96: revert`: 0 != 96 where _14 = 96 - the data's word
    // known past it
    Value u = mems("{" + kJoin + kBetween +
                   "(if (iszero (eq (mem (range tmp14 32)) 96)) {(revert None)} {}) "
                   "(return (mem (range (add 32 tmp14) 32)))}");
    CHECK_MESSAGE(returns(u, "(return (sized 32 (calldataload 68)))"), dump_trace(u));
    // the check ending its list, the rest in its branch that goes on
    u = mems("{" + kJoin + kBetween +
             "(if (eq (mem (range tmp14 32)) 96) {(return (mem (range (add 32 tmp14) 32)))} {(revert None)})}");
    CHECK_MESSAGE(returns(u, "(return (sized 32 (calldataload 68)))"), dump_trace(u));
    // past another check first (one that reads no merge variable)
    u = mems("{" + kJoin + "(if (gt (calldataload 100) 7) {(revert None)} "
             "{(if (eq (mem (range tmp14 32)) 96) {(return (mem (range (add 32 tmp14) 32)))} {(revert None)})})}");
    CHECK_MESSAGE(returns(u, "(return (sized 32 (calldataload 68)))"), dump_trace(u));
}

TEST_CASE("r6 join arms: not where the check decides neither arm, or both") {
    Fixture fx;
    // `if mem[_14] > 1000: revert`: 0 > 1000 decides the first arm goes on
    // too - both get past: each its own word
    Value u = mems("{" + kJoin + "(if (gt (mem (range tmp14 32)) 1000) {(revert None)} {}) "
                   "(return (mem (range (add 32 tmp14) 32)))}");
    CHECK_MESSAGE(returns_either(u, "(calldataload 68)"), dump_trace(u));
    // the arms' values not constants (a value read from the state - the
    // later passes fold its select): no decision
    u = mems("{(if (iszero (calldataload 4)) {(setvar tmp14 (calldataload 100))} "
             "{(setmem (range 800 32) (sized 32 (calldataload 36))) (setmem (range 832 32) (sized 32 (calldataload 68))) "
             "(setvar tmp14 800)}) (if (iszero (eq (mem (range tmp14 32)) 96)) {(revert None)} {}) "
             "(return (mem (range (add 32 tmp14) 32)))}");
    CHECK_MESSAGE(returns_either(u, "(calldataload 68)"), dump_trace(u));
    // a check that reads no merge variable
    u = mems("{" + kJoin + "(if (iszero (eq (calldataload 132) 96)) {(revert None)} {}) "
             "(return (mem (range (add 32 tmp14) 32)))}");
    CHECK_MESSAGE(returns_either(u, "(calldataload 68)"), dump_trace(u));
    // a merge variable read past a line that writes the arm's word: the
    // word as that line left it (the arm's state, walked)
    u = mems("{" + kJoin + "(setmem (range 832 32) (sized 32 5)) "
             "(if (iszero (eq (mem (range tmp14 32)) 96)) {(revert None)} {}) "
             "(return (mem (range (add 32 tmp14) 32)))}");
    CHECK_MESSAGE(returns(u, "(return (sized 32 5))"), dump_trace(u));
}
