// Round 6, package 39: a hash's operands made of zero bytes, then the low
// bytes of a word, read as that word. The memory pass gives the bytes of a
// narrow value's word through its bytes where it read the word so (`mem[0]
// = Bytes(31, 0), mem[p len 1]`, the read of mem[p] resolved later); the
// SHA3 of them kept the two pieces, and the storage keys printed as
// `stor[k][concat(Bytes(31, 0), Bytes(1, x))]`, `sha3(Bytes(12, 0),
// Bytes(20, address(x)), 11)` - 30 texts of the corpora. simplify_exp makes
// them the word (`stor[k][uint8(x)]`, `orderEpoch[address(x)][...]`): the
// same 32 bytes. Each case checked by running the trace before and after in
// the trace machine (the storage written at the hash).
#include <doctest/doctest.h>

#include <optional>
#include <string>

#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
#include "simplify/simplify.hpp"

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
        calldata.resize(4 + 256);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
    }
};

// t and u run the same in n worlds: their ends, their data, their effects
bool same_runs(Value t, Value u, int n = 32) {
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

// a store of 1 at the hash h, then stop: the trace and the hash simplified
// (checked by execution)
Value hashed(const std::string& h) {
    const Value t = V("{(store 256 0 " + h + " 1) (stop)}");
    const Value s = simplify::simplify_exp(V(h));
    const Value u = V("{(store 256 0 " + dump(s) + " 1) (stop)}");
    CHECK_MESSAGE(same_runs(t, u), dump(t) << "\n->\n" << dump(u));
    return s;
}

}  // namespace

TEST_CASE("r6 zero words: zero bytes then a word's low bytes hash as that word") {
    Fixture fx;
    // a byte of calldata after 31 zero bytes: the word masked to its low
    // byte (fails without the rule: the two pieces stay)
    const Value a = hashed("(sha3 (sized 31 0) (sized 1 (calldataload 4)) (sized 32 5))");
    CHECK_MESSAGE(a == V("(sha3 (sized 32 (mask_shl 8 0 0 (calldataload 4))) (sized 32 5))"), dump(a));
    // an address after 12 zero bytes: the address itself, no mask more
    const Value b = hashed("(sha3 (sized 12 0) (sized 20 (mask_shl 160 0 0 (calldataload 4))) (sized 32 11))");
    CHECK_MESSAGE(b == V("(sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 11))"), dump(b));
    // the key second (the slot first): the same
    const Value c = hashed("(sha3 (sized 32 3) (sized 24 0) (sized 8 (calldataload 36)))");
    CHECK_MESSAGE(c == V("(sha3 (sized 32 3) (sized 32 (mask_shl 64 0 0 (calldataload 36))))"), dump(c));
    // the last 20 bytes of a word of calldata after 12 zero bytes: that
    // word's address (`concat(Bytes(12, 0), ext_call.return_data[12 len
    // 20])` the same with return data)
    const Value d = hashed("(sha3 (sized 12 0) (calldata_bytes 16 20) (sized 32 3))");
    CHECK_MESSAGE(d == V("(sha3 (sized 32 (mask_shl 160 0 0 (calldataload 4))) (sized 32 3))"), dump(d));
}

TEST_CASE("r12 zero words: words of zeroes, then a word's low bytes") {
    Fixture fx;
    // (a struct hashed with its first words empty: 88 zero bytes, 8 of a count)
    const Value a = hashed("(sha3 (sized 88 0) (sized 8 (calldataload 4)) (sized 32 5))");
    CHECK_MESSAGE(a == V("(sha3 (sized 64 0) (sized 32 (mask_shl 64 0 0 (calldataload 4))) (sized 32 5))"), dump(a));
    // the key 0 of the mapping at a slot an address gives
    const Value b = hashed("(sha3 (sized 44 0) (sized 20 (mask_shl 160 0 0 (calldataload 4))))");
    CHECK_MESSAGE(b == V("(sha3 (sized 32 0) (sized 32 (mask_shl 160 0 0 (calldataload 4))))"), dump(b));
    // not from inside a word (4 bytes first: a selector), nor where what
    // comes before has no known length
    const std::string c = "(sha3 (sized 4 7) (sized 44 0) (sized 20 (calldataload 4)))";
    CHECK(hashed(c) == V(c));
    const std::string d = "(sha3 (calldata_bytes 4 (mask_shl 5 0 0 (calldataload 36))) (sized 44 0) (sized 20 (calldataload 4)))";
    CHECK_MESSAGE(hashed(d) == V(d), dump(hashed(d)));
}

TEST_CASE("r12 zero words: zero bytes then a variable's low bytes, in the data a line gives") {
    Fixture fx;
    // (an event's data: the words of a struct the code read into variables)
    const Value t = V("{(setvar tmp5 (calldataload 4)) (return (data (sized 32 7) (sized 28 0) (sized 4 tmp5) (sized 12 0) (sized 20 tmp5)))}");
    const Value u = simplify::simplify_exps(t);
    CHECK_MESSAGE(same_runs(t, u), dump(u));
    CHECK_MESSAGE(u == V("{(setvar tmp5 (calldataload 4)) (return (data (sized 32 7) (sized 32 (mask_shl 32 0 0 tmp5))"
                         " (sized 32 (mask_shl 160 0 0 tmp5))))}"),
                  dump(u));
    // (in an array of the data as well, beside its length)
    const Value w = simplify::simplify_exps(V("{(setvar tmp5 (calldataload 4)) (return (data (sized 32 7) (sized 12 0) (sized 20 tmp5)"
                                              " (arr 64 (sized 28 0) (sized 4 tmp5) (sized 32 tmp5))))}"));
    CHECK_MESSAGE(w[1][0] == V("(data (sized 32 7) (sized 32 (mask_shl 160 0 0 tmp5)) (arr 64 (sized 32 (mask_shl 32 0 0 tmp5)) (sized 32 tmp5)))"),
                  dump(w));
}

TEST_CASE("r6 zero words: not where the pieces aren't one word") {
    Fixture fx;
    // 30 zero bytes and one of a word: 31 bytes, no word - as they are
    const std::string d = "(sha3 (sized 30 0) (sized 1 (calldataload 4)) (sized 32 5))";
    CHECK_MESSAGE(hashed(d) == V(d), dump(hashed(d)));
    // zeroes then bytes of memory (a read, not a word's bytes): as they are
    const std::string e = "(sha3 (sized 31 0) (mem (range 64 1)) (sized 32 5))";
    CHECK(hashed(e) == V(e));
    // a word's bytes then zeroes: as they are
    const std::string f = "(sha3 (sized 1 (calldataload 4)) (sized 31 0) (sized 32 5))";
    CHECK(hashed(f) == V(f));
}
