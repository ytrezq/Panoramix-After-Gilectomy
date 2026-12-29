// Round 6 (package 42): a loop that copies words of the storage into memory
// is a copy - the raw_stor count regression of c00760's unknownf87d29ac
// (`stor31[_param1][concat(mem[ceil32(return_data.size) + 128])]`, where
// the old texts printed `stor31[_param1][stor32[_param1].field_0]`).
//
// The function copies a struct of three slots, `mem[idx] = stor[s]` for idx
// from p by 32 and s from sha3(...) by 1, then reads the words back. Package
// 38's last write (mems.cpp last_write_line) named the word the loop's last
// iteration writes (`_14 = stor32[_param1][s]`, `mem[idx] = _14`) for a
// read past the loop: the loop then holds a name the function reads, and
// lot 6's loop_to_setmem (one write of the storage's words, a
// STORAGE_RANGE) no longer applies - every read of the copied words stays
// raw. A copy is left to lot 6: a whole storage word at a slot made of a
// variable the loop steps (not only its counter: the slot moves by one as
// the counter by 32) is a copy, as a read of memory, calldata, code or
// return data is.
//
// Each pass is checked by running the trace before and after in the trace
// machine on random worlds (random storage).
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
#include "loops/loops.hpp"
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

// a random world: calldata of words (small ones often), random storage
struct World final : exec::SimpleHost {
    u64 seed;
    explicit World(u64 s) : seed(s) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 31 && (seed % 3) != 0) ? 0 : u8(r);
        }
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
    Word256 initial(const Word256& slot) override {
        const u64 v = mix(seed * 7919u + slot.limb[0] + 3 * slot.limb[1]);
        return Word256::of((seed % 2) ? v % 1000 : v);
    }
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

// t and u (a function's traces) run the same on n worlds: their ends, their effects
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

// the trace's variables installed in the algebra, as simplify_trace does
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

// the nodes of op in v, its nested lists searched
void nodes_of(Value v, Op op, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is_expr() && v.op() == op) out.push_back(v);
    for (Value a : v.args()) nodes_of(a, op, out);
}

bool has_op(Value v, Op op) {
    std::vector<Value> n;
    nodes_of(v, op, n);
    return !n.empty();
}

// the last line of a trace
Value last(Value t) { return t.is_list() && t.size() > 0 ? t[t.size() - 1] : Value(); }

// the SETVAR lines of a list and of its IFs' branches (not a CONTINUE's)
usize setvar_lines(Value list) {
    usize n = 0;
    if (!list.is_list()) return 0;
    for (Value l : list.args()) {
        if (l.is(Op::SETVAR, 2)) ++n;
        if (l.is(Op::IF, 3)) n += setvar_lines(l[1]) + setvar_lines(l[2]);
    }
    return n;
}

// the SETVAR lines in the bodies of the trace's loops
usize loop_setvars(Value t) {
    std::vector<Value> loops;
    nodes_of(t, Op::WHILE, loops);
    usize n = 0;
    for (Value w : loops) n += setvar_lines(w[1]);
    return n;
}

// c00760's shape: three words of the storage from slot 5 on copied at 128
// (idx by 32, s by 1), the last one (at 192) compared past the loop, the
// first one returned; BODY_TAIL: lines after the write in the body
std::string copy_trace(const std::string& value, const std::string& body_tail = "") {
    return "{(while (lt loop1 224) {(setmem (range loop1 32) (sized 32 " + value + ")) " + body_tail +
           "(continue loopid1 [(setvar loop1 (add 32 loop1)) (setvar loop2 (add 1 loop2))])} "
           "loopid1 [(setvar loop1 128) (setvar loop2 5)]) "
           "(if (lt (calldataload 4) (mem (range 192 32))) {(revert None)} {}) "
           "(return (mem (range 128 32)))}";
}

}  // namespace

TEST_CASE("r6 storage copies: a loop copying storage words is lot 6's - its last word not named") {
    Fixture fx;
    Value t = V(copy_trace("(storage 256 0 loop2)"));
    Vars vars(t);
    // the memory pass: no name set in the loop's body for the word its last
    // iteration writes (the read past the loop left as it is)
    const Value u = S::cleanup_mems(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK_MESSAGE(loop_setvars(u) == 0, dump_trace(u));
    // ... so that lot 6 makes the loop one write of the storage's words, and
    // the reads past it the words of the slots 5 and 7
    const Value w = loops::loops_to_setmems(u);
    CHECK_MESSAGE(same_runs(u, w), dump_trace(u) << "\n->\n" << dump_trace(w));
    CHECK_MESSAGE(!has_op(w, Op::WHILE), dump_trace(w));
    const Value x = S::cleanup_mems(w);
    CHECK_MESSAGE(same_runs(w, x), dump_trace(w) << "\n->\n" << dump_trace(x));
    // (r12: a word of a row - simplify/rows.hpp - is the slot's word)
    CHECK_MESSAGE(last(x) == V("(return (sized 32 (storage 256 0 5)))"), dump_trace(x));
    std::vector<Value> ifs;
    nodes_of(x, Op::IF, ifs);
    REQUIRE(ifs.size() == 1);
    CHECK_MESSAGE(ifs[0][0] == V("(lt (calldataload 4) (storage 256 0 7))"), dump_trace(x));
}

TEST_CASE("r6 storage copies: not a copy - a value of the storage the loop's variables don't place, a word's field") {
    Fixture fx;
    // the slot no variable of the loop moves (every iteration writes stor[9]):
    // the value itself past the loop (it reads nothing the loop changes)
    Value t = V(copy_trace("(storage 256 0 9)"));
    {
        Vars vars(t);
        const Value u = S::cleanup_mems(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        std::vector<Value> ifs;
        nodes_of(u, Op::IF, ifs);
        REQUIRE(ifs.size() == 1);
        CHECK_MESSAGE(ifs[0][0] == V("(lt (calldataload 4) (storage 256 0 9))"), dump_trace(u));
    }
    // a field of the slot (not a whole word: no STORAGE_RANGE copies it) is
    // no copy: the last iteration's word named past the loop, as package 38
    // names a value its loop changes
    t = V(copy_trace("(storage 160 0 loop2)"));
    {
        Vars vars(t);
        const Value u = S::cleanup_mems(t);
        CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
        CHECK_MESSAGE(loop_setvars(u) == 1, dump_trace(u));
        std::vector<Value> ifs;
        nodes_of(u, Op::IF, ifs);
        REQUIRE(ifs.size() == 1);
        CHECK_MESSAGE(!has_op(ifs[0][0], Op::MEM), dump_trace(u));
    }
}
