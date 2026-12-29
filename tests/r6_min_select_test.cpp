// Round 6 (package 46, package 44's item 4): the raw_args count regression of
// uniswa410_ProtocolFeesTest's setUp (0 -> 1: `args address(mem[256]), ...`).
//
// An ABI decoder's check of a call's return data: the data copied at the free
// pointer, `mem[256 len min(32, return_data.size)] = ext_call.return_data[0
// len min(32, return_data.size)]`, then the length's min-select as two
// variables - `if 32 > return_data.size: _3 = return_data.size; _4 =
// return_data.size else: _3 = 32; _4 = 32` (min_ifs folds a select of one
// variable only) - and `require _3 >=′ 32`. The memory pass knew past the
// join what both arms agree on: the copy's word lost, read raw. The first arm
// (fewer than 32 bytes) always fails the check: package 38's arm decision
// (mems.cpp arm_decision) now also takes a join whose arm sets a value of the
// call's state (return_data.size) beside the other arm's constant - walked in
// the shadow walk of that arm only -, where the arm that goes on sets
// constants, the select sets two variables or more, and past the check it
// brings the bytes it copied from the return data at a constant place, not
// its values (the lines as they are): `require _1 == address(_1)`,
// `args address(_1), ...`.
//
// Each memory pass is checked by running the trace before and after in the
// trace machine on random worlds.
#include <doctest/doctest.h>

#include <algorithm>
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

// a world whose call answers 0, 16, 31, 32 or 64 bytes (random): the check
// taken both ways
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 4);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        static const u64 lens[] = {0, 16, 31, 32, 64};
        std::vector<u8> data(lens[seed % 5]);
        for (usize i = 0; i < data.size(); ++i) data[i] = u8(mix(seed * 31 + i));
        call_answer = exec::CallResult{true, data};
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
// some RETURN of t reads memory
bool returns_raw(Value t) {
    std::vector<Value> rs;
    returns_of(t, rs);
    for (Value r : rs)
        if (has_op(r, Op::MEM)) return true;
    return false;
}
// every RETURN of t reads the call's return data, no memory
bool returns_data(Value t) {
    std::vector<Value> rs;
    returns_of(t, rs);
    if (rs.empty()) return false;
    for (Value r : rs)
        if (has_op(r, Op::MEM) || !has_op(r, Op::RETURNDATA_BYTES)) return false;
    return true;
}

const std::string kRds = "(returndatasize 1)";
const std::string kMin = "(min 32 (returndatasize 1))";
// the call and its return data copied at 256 (CALL: its selector written
// there first)
const std::string kCall = "(setmem (range 256 32) (sized 32 0xffa1864900000000000000000000000000000000000000000000000000000000)) "
                          "(call 1 (gas 1) 0xbeef 0 (sized 4 0xffa18649) (sized 32 caller)) "
                          "(setmem (range 256 " + kMin + ") (returndata_bytes 1 0 " + kMin + ")) "
                          "(if (iszero (call_success 1)) {(revert None)} {}) ";
// the length's min-select, of two variables (the decoder's check reads the
// first, the free pointer's sums the second)
const std::string kSelect2 = "(if (lt " + kRds + " 32) {(setvar tmp3 " + kRds + ") (setvar tmp4 " + kRds + ")} "
                             "{(setvar tmp3 32) (setvar tmp4 32)}) ";
// the free pointer past the copy: a line between the join and the check
const std::string kAlloc = "(setmem (range 64 32) (sized 32 (add 256 (mask_shl 251 5 0 (add 31 tmp4))))) ";

}  // namespace

TEST_CASE("r6 min select: the decoder's check of a call's return data decides the copy's word (ProtocolFeesTest setUp)") {
    Fixture fx;
    // `require _3 >=′ 32` as an IF whose branch reverts
    Value u = mems("{" + kCall + kSelect2 + kAlloc + "(if (slt tmp3 32) {(revert None)} {}) "
                   "(return (mem (range 256 32)))}");
    CHECK_MESSAGE(returns_data(u), dump_trace(u));
    // ... as a REQUIRE
    u = mems("{" + kCall + kSelect2 + kAlloc + "(require (iszero (slt tmp3 32))) (return (mem (range 256 32)))}");
    CHECK_MESSAGE(returns_data(u), dump_trace(u));
    // the arm's values aren't put in the lines past the check: the free
    // pointer's sum reads the second variable as it did
    u = mems("{" + kCall + kSelect2 + kAlloc + "(if (slt tmp3 32) {(revert None)} {}) "
             "(return (mem (range 64 32)))}");
    // (r12: or the first, the two hold one value)
    CHECK_MESSAGE((returns(u, "(return (sized 32 (add 256 (mask_shl 251 5 0 (add 31 tmp4)))))") ||
                   returns(u, "(return (sized 32 (add 256 (mask_shl 251 5 0 (add 31 tmp3)))))")),
                  dump_trace(u));
}

TEST_CASE("r6 min select: not for a select of one variable, a check that decides no arm, nor an arm that goes on with a state's value") {
    Fixture fx;
    // one variable: min_ifs folds it into the minimum the check then reads
    Value u = mems("{" + kCall + "(if (lt " + kRds + " 32) {(setvar tmp3 " + kRds + ")} {(setvar tmp3 32)}) " +
                   "(if (slt tmp3 32) {(revert None)} {}) (return (mem (range 256 32)))}");
    CHECK_MESSAGE(returns_raw(u), dump_trace(u));
    // a check the first arm may get past too (fewer than 32 bytes, at
    // least 16): both arms go on
    u = mems("{" + kCall + kSelect2 + kAlloc + "(if (slt tmp3 16) {(revert None)} {}) (return (mem (range 256 32)))}");
    CHECK_MESSAGE(returns_raw(u), dump_trace(u));
    // the arm that goes on sets a value of the calldata, not a constant
    u = mems("{" + kCall + "(if (lt " + kRds + " 32) {(setvar tmp3 " + kRds + ") (setvar tmp4 " + kRds + ")} "
             "{(setvar tmp3 (calldataload 4)) (setvar tmp4 32)}) " + kAlloc +
             "(if (slt tmp3 32) {(revert None)} {}) (return (mem (range 256 32)))}");
    CHECK_MESSAGE(returns_raw(u), dump_trace(u));
    // the data copied at a place that isn't a constant: the arm brings no
    // bytes there (the walk's places, not the arm's) - but (round 7) the
    // copy over the fresh memory's zeroes is the 32 bytes of the zero-padded
    // return data whichever arm (mems.cpp over_zeroes): the call's data
    u = mems("{(setmem (range 64 32) (sized 32 (add 256 (mul 32 (iszero (calldataload 4)))))) "
             "(call 1 (gas 1) 0xbeef 0 (sized 4 0xffa18649) (sized 32 caller)) "
             "(setmem (range (mem (range 64 32)) " + kMin + ") (returndata_bytes 1 0 " + kMin + ")) " + kSelect2 +
             "(if (slt tmp3 32) {(revert None)} {}) (return (mem (range (mem (range 64 32)) 32)))}");
    CHECK_MESSAGE(returns_data(u), dump_trace(u));
}
