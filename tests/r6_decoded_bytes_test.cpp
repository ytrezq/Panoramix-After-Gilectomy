// Round 6 (package 42): the word a RETURN ends with read again from the
// writes of its path with the path's conditions - the raw_return count
// regressions of uniswa410's PoolSwapTest, PoolDonateTest,
// PoolModifyLiquidityTest(NoChecks) (`mem[_33 + 1152] = mem[p]`, `return
// memory from _33 + 1152 len 32` in both paths of each, where the old texts
// had one raw return less).
//
// `abi.decode(manager.unlock(...), (BalanceDelta))`: the return data copied
// at q, then the `bytes` decoded from it - its offset o = mem[q] and length
// n = mem[q + o] read and checked (`require o + n + 32 <= return_data.size`,
// the ABI decoder's `require n >=′ 32` - signed, n checked below 2^64
// before), the bytes copied at the free pointer p, `mem[p len n] = mem[q +
// o + 32 len n]`; the function returns the first word of the copy. The
// memory pass decided those reads with the floors alone: the copy's source
// may be past the return data, the word at p past the copy - the return
// raw. Now the word (32 bytes at most) a RETURN reads that the reads leave
// memory is read again: the SETMEMs walked on its path replayed with the
// path's conditions on names, calldata, the context, calls' results - and
// the conditions on reads of memory a name holds read as that name (`n <=
// 2^64 - 1` where `mem[q + o] <= 2^64 - 1` was checked after `n = mem[q +
// o]`), signed comparisons of words below 2^255 also unsigned: the return
// data's word at o + 32. Only the RETURN's word (deciding the copies, the
// words written, a log's or a call's data so loses the decoded words' names
// and the forms read from them: tried, 19 regressions in a full run). Past
// another call too since round 12: the text says which call's bytes it reads
// (output/returned.cpp).
//
// Each memory pass is checked by running the trace before and after in the
// trace machine on worlds whose call answers an ABI `bytes` of 0 to 96
// bytes (or a bad offset).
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

void put_word(std::vector<u8>& d, usize at, u64 v) {
    for (int k = 0; k < 8; ++k) d[at + 31 - k] = u8(v >> (8 * k));
}

// a world whose call answers the ABI encoding of a `bytes` of 0, 16, 32,
// 64 or 96 bytes (random), an offset past the data now and then
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 4);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        static const u64 lens[] = {0, 16, 32, 64, 96};
        const u64 n = lens[seed % 5];
        std::vector<u8> data(64 + (n + 31) / 32 * 32, 0);
        put_word(data, 0, seed % 7 == 3 ? 0x10000 : 32);
        put_word(data, 32, n);
        for (u64 i = 0; i < n; ++i) data[64 + i] = u8(mix(seed * 31 + i));
        call_answer = exec::CallResult{true, data};
    }
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

// t and u (a function's traces) run the same on n worlds: their ends, their
// effects; returned: how many returned
bool same_runs(Value t, Value u, int n = 60, int* returned = nullptr) {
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
        if (returned && a.status == exec::Status::Return) ++*returned;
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

// the memory pass on the trace, checked by execution (and some runs
// returning: the decoding's path walked)
Value mems(const std::string& text) {
    Value t = V(text);
    Vars vars(t);
    Value u = S::cleanup_mems(t);
    int returned = 0;
    CHECK_MESSAGE(same_runs(t, u, 60, &returned), dump_trace(t) << "\n->\n" << dump_trace(u));
    CHECK(returned > 0);
    return u;
}

bool has_op(Value v, Op op) {
    if (!(v.is_expr() || v.is_list())) return false;
    if (v.is_expr() && v.op() == op) return true;
    for (Value a : v.args())
        if (has_op(a, op)) return true;
    return false;
}

// the RETURN lines of a trace, any depth
void returns_of(Value v, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is(Op::RETURN)) out.push_back(v);
    for (Value a : v.args()) returns_of(a, out);
}

// q = 1120 (the return data copied there), p = ceil32(return_data.size) + 1152
// (the bytes' copy), the length word at p - 32
const std::string kRds = "(returndatasize 1)";
const std::string kCeilRds = "(mask_shl 251 5 0 (add 31 (returndatasize 1)))";
const std::string kCeilN = "(mask_shl 251 5 0 (add 31 tmp22))";
const std::string kOff = "(mem (range 1120 32))";
const std::string kLen = "(mem (range (add 1120 (mem (range 1120 32))) 32))";

// the call, its return data copied at 1120, the offset and the length
// decoded and checked (CHECK_N: the check of the length - `require n >=′ 32`
// on the length word the copy's head holds -, BETWEEN: lines between the
// copy and the return's write; BOUND: the length checked below 2^64 - on
// the read tmp22 holds)
std::string decoding(const std::string& check_n, const std::string& between = "", bool bound = true) {
    return "{(call 1 (gas 1) 0xbeef 0 (sized 4 0x48c89491) (sized 32 caller)) "
           "(setmem (range 1120 " + kRds + ") (returndata_bytes 1 0 " + kRds + ")) "
           "(if (slt " + kRds + " 32) {(revert None)} {}) "
           "(setvar tmp21 " + kOff + ") "
           "(if (gt " + kOff + " 0xffffffffffffffff) {(revert None)} {}) "
           "(if (iszero (slt (add 1151 " + kOff + ") (add 1120 " + kRds + "))) {(revert None)} {}) "
           "(setvar tmp22 " + kLen + ") " +
           (bound ? "(if (gt " + kLen + " 0xffffffffffffffff) {(revert None)} {}) " : std::string()) +
           "(setmem (range (add 1120 " + kCeilRds + ") 32) (sized 32 " + kLen + ")) "
           "(if (gt (add 1152 tmp21 tmp22) (add 1120 " + kRds + ")) {(revert None)} {}) "
           "(setmem (range (add 1152 " + kCeilRds + ") tmp22) (mem (range (add 1152 tmp21) tmp22))) "
           "(setmem (range (add 1152 tmp22 " + kCeilRds + ") 32) (sized 32 0)) " +
           check_n + between +
           "(setmem (range (add 1152 " + kCeilRds + " " + kCeilN + ") 32) (sized 32 (mem (range (add 1152 " + kCeilRds +
           ") 32)))) "
           "(return (mem (range (add 1152 " + kCeilRds + " " + kCeilN + ") 32)))}";
}
const std::string kCheckN = "(if (slt (mem (range (add 1120 " + kCeilRds + ") 32)) 32) {(revert None)} {}) ";

}  // namespace

TEST_CASE("r6 decoded bytes: the word returned from bytes decoded from a call's return data") {
    Fixture fx;
    Value u = mems(decoding(kCheckN));
    std::vector<Value> rets;
    returns_of(u, rets);
    REQUIRE(rets.size() == 1);
    // the return reads the call's return data at o + 32, no memory (the
    // copies no read sees any more dropped)
    CHECK_MESSAGE(rets[0] == V("(return (returndata_bytes 1 (add 32 tmp21) 32))"), dump_trace(u));
}

TEST_CASE("r6 decoded bytes: not without the checks; past another call too") {
    Fixture fx;
    // without the length's check (n may be below 32: the word returned is
    // then past the copy - the zero word after it, the next word of memory)
    Value u = mems(decoding(""));
    std::vector<Value> rets;
    returns_of(u, rets);
    REQUIRE(rets.size() == 1);
    CHECK_MESSAGE(has_op(rets[0], Op::MEM), dump_trace(u));
    // a second call between the copy and the return: the word is the first
    // call's return data
    u = mems(decoding(kCheckN, "(call 2 (gas 2) caller 7 None None) (if (iszero (call_success 2)) {(revert None)} {}) "));
    rets.clear();
    returns_of(u, rets);
    REQUIRE(rets.size() == 1);
    CHECK_MESSAGE(rets[0] == V("(return (returndata_bytes 1 (add 32 tmp21) 32))"), dump_trace(u));
    // the length not checked below 2^64 (the check on the read tmp22
    // holds, made a check of tmp22): `n >=′ 32` then says nothing of n as
    // an unsigned word (n may be past 2^255) - raw
    u = mems(decoding(kCheckN, "", false));
    rets.clear();
    returns_of(u, rets);
    REQUIRE(rets.size() == 1);
    CHECK_MESSAGE(has_op(rets[0], Op::MEM), dump_trace(u));
}

TEST_CASE("r6 decoded bytes: only the word a RETURN ends with, only from the writes of its path") {
    Fixture fx;
    // a log of the copied bytes, and of their first word, before the
    // return: the word's read stays memory (r12: the bytes copied are read
    // whole where they are - the copy one write, told from the others)
    const std::string logs = "(log1 (mem (range (add 1152 " + kCeilRds + ") tmp22)) 7) "
                             "(log1 (mem (range (add 1152 " + kCeilRds + ") 32)) 8) ";
    Value u = mems(decoding(kCheckN, logs));
    std::vector<Value> rets;
    returns_of(u, rets);
    REQUIRE(rets.size() == 1);
    CHECK_MESSAGE(rets[0] == V("(return (returndata_bytes 1 (add 32 tmp21) 32))"), dump_trace(u));
    int logged = 0;
    for (Value l : u.args())
        if (l.is(Op::LOG1)) {
            ++logged;
            CHECK_MESSAGE(has_op(l, Op::MEM) == (logged == 2), dump_trace(u));
        }
    CHECK(logged == 2);
    // the offset set again after the copy (a name the writes read): the
    // writes before it aren't replayed - raw
    u = mems(decoding(kCheckN, "(setvar tmp21 (calldataload 4)) "));
    rets.clear();
    returns_of(u, rets);
    REQUIRE(rets.size() == 1);
    CHECK_MESSAGE(has_op(rets[0], Op::MEM), dump_trace(u));
}
