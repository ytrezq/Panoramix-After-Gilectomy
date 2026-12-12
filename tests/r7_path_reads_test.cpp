// Round 7: what the memory pass reads that the path's tests decide, and a
// call's output word written over zeroes.
//
// The user's bytecode (tests/corpus/user_c427b7fe.hex) copies a
// signature from the calldata to memory, `mem[p len len] = call.data[q len
// len]`, and reads its words in the branches of `if len == 65` / `if len ==
// 64`: `mem[p + 32]` is the calldata's word at q + 32 there - but only the
// calls' reads were read again with the path's conditions, the others
// stayed raw (`uint255(mem[ceil32(cd[_param3 + 4]) + 224])`), and kept the
// buffers written before them. Every read the floors leave open is now read
// again with the conditions of the path; and where a piece of memory and
// the read end at the same place (the facts make them equal), the read's
// end is the one kept: the word's width stays 32 (the copy's `len - 32`
// bytes at 32 of 64 are that word's).
//
// Its ecrecover output: `mem[x] = 0` then the call, then `mem[x len min(32,
// return_data.size)] = ext_call.return_data[0 len min(32,
// return_data.size)]`, read as `mem[x + 12 len 20]`: the return data reads
// zero padded past its size, so over bytes known to be zeroes the copy is
// `mem[x len 32] = ext_call.return_data[0 len 32]` - the precompile's result
// word, `signer`, its 20 low bytes `address(signer)`.
//
// Each memory pass is checked by running the trace before and after in the
// trace machine on random worlds.
#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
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

// a random world: the first word a length of 64 or 65 often, the others
// random bytes
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 2654435761u + i));
        for (usize i = 4; i < 35; ++i) calldata[i] = 0;
        calldata[35] = seed % 3 == 0 ? 65 : seed % 3 == 1 ? 64 : u8(seed % 100);
    }
};

std::string show(const exec::Outcome& o) {
    std::string s = exec::status_name(o.status);
    s += " data " + std::to_string(o.data.size());
    if (!o.note.empty()) s += " (" + o.note + ")";
    return s;
}

bool same_runs(Value t, Value u, int n = 96) {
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

// the RETURN lines of v (any depth)
void returns_of(Value v, std::vector<Value>& out) {
    if (!(v.is_expr() || v.is_list())) return;
    if (v.is(Op::RETURN)) {
        out.push_back(v);
        return;
    }
    for (Value a : v.args()) returns_of(a, out);
}
bool returns(Value t, const char* r) {
    std::vector<Value> rs;
    returns_of(t, rs);
    return std::find(rs.begin(), rs.end(), V(r)) != rs.end();
}

// the signature's bytes copied to 128, their length the first word
const std::string kCopy = "(setmem (range 128 (calldataload 4)) (calldata_bytes 36 (calldataload 4))) ";

}  // namespace

TEST_CASE("r7 path reads: a word of a copy whose length the branch fixes is the calldata's") {
    Fixture fx;
    // len == 65: the word at 32 of the copy, within its 65 bytes
    Value u = mems("{" + kCopy + "(if (eq (calldataload 4) 65) {(return (mem (range 160 32)))} {(revert None)})}");
    CHECK_MESSAGE(returns(u, "(return (calldata_bytes 68 32))"), dump_trace(u));
    // len == 64: the word at 32 ends where the copy does (the read's end
    // kept: 32 bytes, not len - 32)
    u = mems("{" + kCopy + "(if (eq (calldataload 4) 64) {(return (mem (range 160 32)))} {(revert None)})}");
    CHECK_MESSAGE(returns(u, "(return (calldata_bytes 68 32))"), dump_trace(u));
    // the test's other branch says nothing of the length: raw
    u = mems("{" + kCopy + "(if (eq (calldataload 4) 65) {(revert None)} {(return (mem (range 160 32)))})}");
    CHECK_MESSAGE(!returns(u, "(return (calldata_bytes 68 32))"), dump_trace(u));
    // a length the branch bounds below the word's end: raw
    u = mems("{" + kCopy + "(if (eq (calldataload 4) 40) {(return (mem (range 160 32)))} {(revert None)})}");
    CHECK_MESSAGE(!returns(u, "(return (calldata_bytes 68 32))"), dump_trace(u));
}

TEST_CASE("r7 output over zeroes: a call's output word copied where the code zeroed it") {
    Fixture fx;
    const std::string pre =
        "(setmem (range 0 32) (sized 32 0)) (precompiled 1 prec_1_0 1 (sized 128 (calldataload 4))) "
        "(setmem (range 0 (min 32 (returndatasize 1))) (returndata_bytes 1 0 (min 32 (returndatasize 1)))) ";
    // the word read whole: the return data's first word (zero padded)
    Value u = mems("{" + pre + "(return (mem (range 0 32)))}");
    CHECK_MESSAGE(returns(u, "(return (returndata_bytes 1 0 32))"), dump_trace(u));
    // its 20 low bytes, as the precompile's result names them
    u = mems("{" + pre + "(return (mem (range 12 20)))}");
    const Value named = S::precompiled_results(u);
    std::vector<Value> rs;
    returns_of(named, rs);
    REQUIRE(rs.size() == 1);
    const std::string r = dump(rs[0]);
    CHECK_MESSAGE((r.find("prec_1_0") != std::string::npos && r.find("returndata") == std::string::npos), r);
    // not zeroed first: the bytes past the output are what was there
    u = mems("{(setmem (range 0 32) (sized 32 (calldataload 36))) (precompiled 1 prec_1_0 1 (sized 128 (calldataload 4))) "
             "(setmem (range 0 (min 32 (returndatasize 1))) (returndata_bytes 1 0 (min 32 (returndatasize 1)))) "
             "(return (mem (range 0 32)))}");
    CHECK_MESSAGE(!returns(u, "(return (returndata_bytes 1 0 32))"), dump_trace(u));
}
