// Round 6 (package 38): words of memory holding what the state held, kept
// past the lines that change the state - the raw_args count regressions the
// strict baselines list for c00786 executeSwap (`args address(mem[ceil32(_1)
// + 448])`, the old texts' `args address(_349)`) and for QuoterV2's return
// past its loop of tickBitmap calls (with the join's arm decided:
// r6_join_arms_test.cpp).
//
//  - a word at a place that isn't a constant (a struct copied from storage
//    at the free pointer: `mem[ceil32(rds) + 448] =
//    address(stor5A12[creator].field_1024)`) holding a slot's value that a
//    line surely stores anew is named by a variable set before the line, as
//    the words at constant places are (package 35's snapshots) - a name no
//    line reads goes with cleanup_vars;
//  - the same word with the same value named again - each arm of an IF
//    storing the slot (executeSwap deletes the struct in both) - gets the
//    same name: the arms' words agree where they join;
//  - a loop's calls change their own results only: the words holding an
//    earlier call's return data stay past it (as past a call outside a
//    loop);
//  - a hash's operands, zeroes then the low bytes of a number below them
//    making one word, are that word (as in a DATA): a key known past the
//    struct's copy, `stor79B0[uint32(_45)]`, not `stor79B0[concat(Bytes(28,
//    0), Bytes(4, uint32(_45)))]` (c00670 executeWithdrawal).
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

// a random world: calldata of words (small ones often), storage words, a
// call's answer of 0, 32 or 64 bytes
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 31 && (seed % 3) != 0) ? 0 : u8(r);
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        call_answer = exec::CallResult{(seed % 4) != 0, std::vector<u8>(32 * (1 + seed % 2), u8(seed))};
    }
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

bool same_runs(Value t, Value u, int n = 48) {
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

Value last(Value t) { return t.is_list() && t.size() > 0 ? t[t.size() - 1] : Value(); }

// the SETVAR lines of v (its nested lists searched)
void setvars_of(Value v, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is(Op::SETVAR, 2)) out.push_back(v);
    for (Value a : v.args()) setvars_of(a, out);
}

// the struct's place: past a buffer of a given length, ceil32(cd[4]) + 448
const std::string kPlace = "(add 448 (mask_shl 251 5 0 (add 31 (mask_shl 16 0 0 (calldataload 4)))))";
// its field: a slot of a mapping's element
const std::string kField = "(storage 160 0 (add 4 (sha3 (sized 32 caller) (sized 32 9))))";
const std::string kWrite = "(setmem (range " + kPlace + " 32) (sized 32 " + kField + ")) ";
const std::string kDelete = "(store 160 0 (add 4 (sha3 (sized 32 caller) (sized 32 9))) 0) ";
const std::string kRead = "(log1 (data (sized 32 (mem (range " + kPlace + " 32)))) 7)";

}  // namespace

TEST_CASE("r6 struct words: a word at a place that isn't a constant, holding a slot stored anew, is a variable set before the store") {
    Fixture fx;
    Value u = mems("{" + kWrite + kDelete + kRead + "}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    std::vector<Value> sets;
    setvars_of(u, sets);
    REQUIRE_MESSAGE(sets.size() == 1, dump_trace(u));
    CHECK(sets[0][1] == V(kField));
    CHECK_MESSAGE(last(u) == V(("(log1 (data (sized 32 " + dump(sets[0][0]) + ")) 7)").c_str()), dump_trace(u));
    // a place that reads memory: not the same place past the store - raw
    const std::string place2 = "(add 448 (mem (range 64 32)))";
    u = mems("{(setmem (range " + place2 + " 32) (sized 32 " + kField + ")) " + kDelete +
             "(log1 (data (sized 32 (mem (range " + place2 + " 32)))) 7)}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r6 struct words: the slot stored in both arms of an IF - one name, the word known past the join (c00786)") {
    Fixture fx;
    // (round 7: the snapshot an arm's store calls for is taken before the
    // IF, the word held as the name in both arms - one SETVAR, before it)
    Value u = mems("{" + kWrite + "(if (calldataload 36) {" + kDelete + "} {(setmem (range 0 32) (sized 32 caller)) " +
                   kDelete + "}) " + kRead + "}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    std::vector<Value> sets;
    setvars_of(u, sets);
    REQUIRE_MESSAGE(sets.size() == 1, dump_trace(u));
    {
        // (right before the IF)
        u32 k = 0;
        while (k < u.size() && !u[k].is(Op::IF)) ++k;
        REQUIRE_MESSAGE((k > 0 && k < u.size()), dump_trace(u));
        CHECK_MESSAGE(u[k - 1] == sets[0], dump_trace(u));
    }
    // only one arm stores it: the same - the other arm holds the name too,
    // the word known past the join (round 6 left it raw there)
    u = mems("{" + kWrite + "(if (calldataload 36) {" + kDelete + "} {(setmem (range 0 32) (sized 32 caller))}) " + kRead + "}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
}

// Round 7 (c00989's unknown7df83ee2): a struct's word holding a value
// computed from slots - a fee from totalSupply[id], `mem[ceil32(cd[_param7 +
// 4]) + 584] = 2 * 10**14 * (...)` - read by an event past a loop that adds
// to totalSupply and a payment's branch: the word still holds the value as
// it was (no store writes memory), named before the line that may store the
// slots it reads, surely or not (`mem[...]` printed raw in the event's data
// before: raw_log). Not a scratch word (the words below 128, where the hashes
// are made: a sure store of the slot itself only, as before); round 12: a word
// at a constant place past them, as one at any other.
TEST_CASE("r7 struct words: a word holding a value computed from slots a line may store is a variable set before it") {
    Fixture fx;
    const std::string fee = "(add 7 (mul 3 " + kField + "))";
    const std::string write = "(setmem (range " + kPlace + " 32) (sized 32 " + fee + ")) ";
    // a store that may write the slot (another element of the mapping)
    const std::string may = "(store 160 0 (add 4 (sha3 (sized 32 (calldataload 68)) (sized 32 9))) 0) ";
    Value u = mems("{" + write + may + kRead + "}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    std::vector<Value> sets;
    setvars_of(u, sets);
    REQUIRE_MESSAGE(sets.size() == 1, dump_trace(u));
    CHECK(sets[0][1] == V(fee));
    // in one arm of an IF: named before it, known past the join
    u = mems("{" + write + "(if (calldataload 36) {" + may + "} {(setmem (range 0 32) (sized 32 caller))}) " + kRead + "}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // a store of a slot it doesn't read: the word known as it is, no name
    u = mems("{" + write + "(store 256 0 5 1) " + kRead + "}");
    CHECK_MESSAGE(last(u) == V(("(log1 (data (sized 32 " + fee + ")) 7)").c_str()), dump_trace(u));
    // a word at a constant place past the scratch words: the same (round 12)
    u = mems("{(setmem (range 352 32) (sized 32 " + fee + ")) " + may + "(log1 (data (sized 32 (mem (range 352 32)))) 7)}");
    CHECK_MESSAGE(!has_op(last(u), Op::MEM), dump_trace(u));
    // a scratch word: as before (a sure store of a slot alone)
    u = mems("{(setmem (range 32 32) (sized 32 " + fee + ")) " + may + "(log1 (data (sized 32 (mem (range 32 32)))) 7)}");
    CHECK_MESSAGE(has_op(last(u), Op::MEM), dump_trace(u));
}

TEST_CASE("r6 struct words: a loop's calls leave the words holding an earlier call's return data") {
    Fixture fx;
    const std::string first =
        "(staticcall 1 (gas 1) 0xbeef (sized 4 0x12345678) None) "
        "(setmem (range 832 32) (returndata_bytes 1 0 32)) ";
    const std::string loop =
        "(while (lt loop1 3) {(staticcall 2 (gas 2) 0xbeef (sized 4 0x87654321) (sized 32 loop1)) "
        "(continue loopid1 [(setvar loop1 (add 1 loop1))])} loopid1 [(setvar loop1 0)]) ";
    Value u = mems("{" + first + loop + "(return (mem (range 832 32)))}");
    CHECK_MESSAGE(last(u) == V("(return (returndata_bytes 1 0 32))"), dump_trace(u));
    // the loop's own call's results: another call's past it - the word is the
    // variable set to them before the loop (r12: loop_words)
    const std::string own =
        "(staticcall 2 (gas 2) 0xbeef (sized 4 0x87654321) (sized 32 9)) "
        "(setmem (range 832 32) (returndata_bytes 2 0 32)) ";
    u = mems("{" + own + loop + "(return (mem (range 832 32)))}");
    REQUIRE(u.size() == 4);
    const Value set = u[1];
    REQUIRE(set.is(Op::SETVAR, 2));
    CHECK_MESSAGE(set[1] == V("(returndata_bytes 2 0 32)"), dump_trace(u));
    CHECK_MESSAGE(last(u) == mk(Op::RETURN, mk(Op::SIZED, Value::small(32), set[0])), dump_trace(u));
}

TEST_CASE("r6 struct words: zeroes then a number's low bytes, one word of a hash, are that word (c00670)") {
    Fixture fx;
    // a key of 4 bytes at the end of its word - a struct's field copied to
    // the scratch words, then its slot: `stor3[uint32(cd[4])]`, not
    // `stor3[concat(Bytes(28, 0), Bytes(4, uint32(cd[4])))]`
    const std::string key = "(mask_shl 32 0 0 (calldataload 4))";
    const std::string slot = "(sized 32 3)";
    Value t = V(("{(return (sized 32 (storage 256 0 (sha3 (sized 28 0) (sized 4 " + key + ") " + slot + "))))}").c_str());
    Value u = S::simplify_exps(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(last(u) == V(("(return (sized 32 (storage 256 0 (sha3 (sized 32 " + key + ") " + slot + "))))").c_str()),
                  dump_trace(u));
    // the same in a DATA operand, and an address after 12 zero bytes
    const std::string addr = "(mask_shl 160 0 0 (calldataload 4))";
    t = V(("{(return (sized 32 (storage 256 0 (sha3 (data (sized 12 0) (sized 20 " + addr + ")) " + slot + "))))}").c_str());
    u = S::simplify_exps(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(last(u) == V(("(return (sized 32 (storage 256 0 (sha3 (sized 32 " + addr + ") " + slot + "))))").c_str()),
                  dump_trace(u));
    // bytes packed shorter than a word (a zero byte, 4 bytes): apart
    t = V(("{(return (sized 32 (storage 256 0 (sha3 (sized 1 0) (sized 4 " + key + ") " + slot + "))))}").c_str());
    u = S::simplify_exps(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(u == t, dump_trace(u));
    // a number that doesn't fit its 4 bytes: apart
    const std::string wide = "(mask_shl 40 0 0 (calldataload 4))";
    t = V(("{(return (sized 32 (storage 256 0 (sha3 (sized 28 0) (sized 4 " + wide + ") " + slot + "))))}").c_str());
    u = S::simplify_exps(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
}
