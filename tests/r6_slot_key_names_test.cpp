// Round 6, package 47: storage keys named where the free pointer's
// equalities (r6_equal_names_test.cpp) resolved the hashes the code wrote
// in memory - the trace's variable that held a raw hash is written out, the
// storage's forms read a mapping (simplify/vars.cpp, name_values' hashes
// pass):
//
//  - a key that is bytes of memory at the top of a word (`assetProxy[mem[608
//    len 4] << 224]`, 0x032_Exchange's asset proxy id) is named as a hash
//    is, at the first line that reads it (`mem[0] = ...` before the hash),
//    its name in the slots and the other lines (slot_slices_put);
//  - a hash 100 characters wide or more of more than two parts that keys a
//    mapping (one of the two parts of a hash whose other is a number:
//    `stor23[sha3(typehash, a, b, c)]`, c00760's EIP-712 struct hash) is
//    written as its name in the slots too (wide_keys_put) - not a hash of
//    two parts, which may be an inner mapping's slot.
//
// Each case is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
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

struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 8);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        // (small offsets at 4: cd[cd[4] + k] in the calldata)
        for (int i = 4; i < 35; ++i) calldata[usize(i)] = 0;
        calldata[35] = u8(32 * (seed % 4));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

bool same_runs(Value t, Value u, int n = 16) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        exec::Outcome a = m.run(w1, fn, t);
        exec::Outcome b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

Value named(const std::string& text) {
    const Value t = V(text.c_str());
    const Value u = S::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the times part is in v
usize count_of(Value v, Value part) {
    if (v == part) return 1;
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = 0;
    for (Value a : v.args()) n += count_of(a, part);
    return n;
}

}  // namespace

TEST_CASE("r6 slot key names: a key that is bytes of memory at the top of a word is named") {
    Fixture fx;
    // mem[0] = K, mem[32] = 2, the mapping at 2 read at K twice (a check, a
    // call's address): K is named before `mem[0] = K`, the slots read the name
    const std::string K = "(mask_shl 32 0 224 (mem (range 608 4)))";
    const std::string slot = "(sha3 (sized 32 " + K + ") (sized 32 2))";
    const Value u = named("{(setmem (range 608 32) (sized 32 (calldataload 4))) (setmem (range 0 32) (sized 32 " + K +
                          ")) (setmem (range 32 32) (sized 32 2)) (if (iszero (storage 160 0 " + slot +
                          ")) {(revert None)} {}) (call 1 (gas 1) (storage 160 0 " + slot +
                          ") 0 None None) (return (sized 32 (call_success 1)))}");
    // (K written once: its name's line)
    CHECK_MESSAGE(count_of(u, V(K.c_str())) == 1, dump_trace(u));
    // a key of a mapping no line reads twice: as it is
    const Value u2 = named("{(setmem (range 608 32) (sized 32 (calldataload 4))) (if (iszero (storage 160 0 " + slot +
                           ")) {(revert None)} {}) (return (sized 32 1))}");
    CHECK_MESSAGE(count_of(u2, V(K.c_str())) == 1, dump_trace(u2));
    CHECK_MESSAGE(count_of(u2, V(slot.c_str())) == 1, dump_trace(u2));
}

// (r12) and one that is the first bytes of a word of the calldata at an offset
// that isn't a constant: a bytes16 of an array, read where its copy was
TEST_CASE("r12 slot key names: a key that is the first bytes of a word of the calldata is named") {
    Fixture fx;
    const auto reads = [](const std::string& key) {
        const std::string slot = "(sha3 (sized 32 " + key + ") (sized 32 10))";
        return "{(if (iszero (storage 160 0 " + slot + ")) {(revert None)} {}) (call 1 (gas 1) (storage 160 0 " + slot +
               ") 0 None None) (return (sized 32 (call_success 1)))}";
    };
    const std::string word = "(calldataload (add 36 (calldataload 4) (mul 32 (calldataload 36))))";
    const std::string K = "(mask_shl 128 128 0 " + word + ")";
    Value u = named(reads(K));
    CHECK_MESSAGE(count_of(u, V(K.c_str())) == 1, dump_trace(u));
    // a whole word, a parameter's first bytes: as they are
    u = named(reads(word));
    CHECK_MESSAGE(count_of(u, V(word.c_str())) == 2, dump_trace(u));
    const std::string P = "(mask_shl 128 128 0 (calldataload 4))";
    u = named(reads(P));
    CHECK_MESSAGE(count_of(u, V(P.c_str())) == 2, dump_trace(u));
}

// A word of the calldata at an offset the calldata says is named before the
// lines that print long are looked at: the word, once - not `31 + cd[...]`, what
// each of those lines repeats (name_values, the calldata's words first).
TEST_CASE("r12 slot key names: a length read from the calldata, not what the long lines make of it") {
    Fixture fx;
    const std::string W = "(calldataload (add 68 (calldataload 4) (calldataload (add 36 (calldataload 4) (mul 32 (calldataload 36))))))";
    const std::string up = "(mask_shl 251 5 0 (add 31 " + W + "))", twice = "(mask_shl 250 5 1 (add 31 " + W + "))";
    const std::string test = "(if (or (gt (add 224 (calldataload 100) " + twice + ") 0xffffffffffffffff) (lt (add 224 (calldataload 100) " + twice +
                             ") (add 96 (calldataload 100) " + up + "))) {(revert None)} {})";
    const Value u = named("{" + test + " (setmem (range 128 32) (sized 32 (add 288 " + twice + "))) (setmem (range 160 32) (sized 32 (add 320 " +
                          up + "))) (return (mem (range 128 64)))}");
    CHECK_MESSAGE(count_of(u, V(W.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V(("(add 31 " + W + ")").c_str())) == 0, dump_trace(u));
}

TEST_CASE("r6 slot key names: a wide hash of more than two parts keying a mapping is its name in the slots") {
    Fixture fx;
    // tmp7 = sha3(typehash, cd[cd[4] + 36], cd[cd[4] + 68], cd[cd[4] + 100]):
    // the mappings at 23 and 24 keyed by it
    std::string wide = "(sha3 (sized 32 0x23ad11f0a1505378b82984192ad0461e6a012820fc5bf2e4ba16513f8e430552)";
    for (int k : {36, 68, 100}) wide += " (sized 32 (calldataload (add " + std::to_string(k) + " (calldataload 4))))";
    wide += ")";
    const std::string s23 = "(sha3 (sized 32 " + wide + ") (sized 32 23))", s24 = "(sha3 (sized 32 " + wide + ") (sized 32 24))";
    const Value u = named("{(setvar tmp7 " + wide + ") (if (storage 256 0 " + s23 + ") {(revert None)} {}) (store 256 0 " +
                          s24 + " 1) (log1 (data (sized 32 tmp7)) 0x99) (stop)}");
    CHECK_MESSAGE(count_of(u, V(wide.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(sha3 (sized 32 tmp7) (sized 32 23))")) == 1, dump_trace(u));
    CHECK_MESSAGE(count_of(u, V("(sha3 (sized 32 tmp7) (sized 32 24))")) == 1, dump_trace(u));
    // a wide hash of two parts - the slot of a mapping in a mapping, `x[k][3]`
    // at sha3(3, sha3(k, 5)) - is no key: as it is in the slot
    std::string k = "(add";
    for (int o = 36; o <= 260; o += 32) k += " (calldataload (add " + std::to_string(o) + " (calldataload 4)))";
    k += ")";
    const std::string inner = "(sha3 (sized 32 " + k + ") (sized 32 5))";
    const std::string outer = "(sha3 (sized 32 3) (sized 32 " + inner + "))";
    const Value u2 = named("{(setvar tmp8 " + inner + ") (if (storage 256 0 " + outer + ") {(revert None)} {}) (log1 (data "
                           "(sized 32 tmp8)) 0x99) (stop)}");
    Value cond;
    for (Value l : u2.args())
        if (l.is(Op::IF)) cond = l[0];
    REQUIRE_MESSAGE(!cond.nil(), dump_trace(u2));
    CHECK_MESSAGE(count_of(cond, V("tmp8")) == 0, dump_trace(u2));
    CHECK_MESSAGE(count_of(cond, V("(sized 32 3)")) == 1, dump_trace(u2));
}
