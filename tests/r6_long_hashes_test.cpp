// Round 6 (package 38): a long line's byte strings with the hashes inside
// their hashes written as the names that hold them (vars.cpp name_long,
// bytes_hashes) - the cost of the memory pass deciding a piece with the
// condition that changes it (mems.cpp constrained: `return_data.size == 0`
// makes the optional return value's copy no bytes, not a write that may
// reach any word): 1inch's OneInchV5 fillOrderRFQToWithPermit reads its
// order's fields past the permit call's join, and the EIP-712 hash the
// signature check calls with, `sha3(Bytes(2, 0x1901), _11, _28)` while the
// struct's hash read raw memory, printed its struct hash in full in the
// call's data: `args sha3(Bytes(2, 0x1901), _11, sha3(0x74ab..., order.info,
// order.makerAsset, ...)), 64, ...`, 300 characters (long 1 -> 3).
//
// No name is made or put in the bytes the printer decodes (a call's data, a
// log's, a return's, a revert's). Where such a line is long, a hash inside
// one of its hashes that a name holds there (the trace's variable set to
// it, the hashes' names) is written as that name, the widest first, until
// the line fits - never the data's own words, never through arithmetic
// (lot 8's SafeMath reads it alike in a check and in the line), never a
// hash of constants alone or of constant bytes (a string the line shows).
//
// Each case is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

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
        calldata.resize(4 + 32 * 20);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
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
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

// the trace after name_values, run in the trace machine before and after
Value named(const std::string& text) {
    Value t = V(text.c_str());
    Value u = S::name_values(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the times part is in v, each place counted
usize count_of(Value v, Value part) {
    if (v == part) return 1;
    if (!(v.is_expr() || v.is_list())) return 0;
    usize n = 0;
    for (Value a : v.args()) n += count_of(a, part);
    return n;
}

// the line of op in t (the first)
Value line_of(Value t, Op op) {
    if (!t.is_list()) return Value();
    for (Value l : t.args())
        if (l.is(op)) return l;
    return Value();
}

// a struct's hash: a type's hash and n words of calldata
std::string struct_hash(int n) {
    std::string s = "(sha3 (sized 32 0x74ab4f0cde46aaf927859983f7d04002116dd057d4c4941f6dbfb775c3e31f45)";
    for (int i = 0; i < n; ++i) s += " (sized 32 (calldataload " + std::to_string(4 + 32 * i) + "))";
    return s + ")";
}

// the EIP-712 hash of it, as a word of a log's data
std::string digest(const std::string& inner) {
    return "(sha3 (sized 2 0x1901) (sized 32 (calldataload 612)) (sized 32 " + inner + "))";
}

// tmp7 set to the struct's hash, a log of the digest (and a word), tmp7 read again
std::string text(const std::string& inner, const std::string& data_word) {
    return "{(setvar tmp7 " + inner + ") (log1 (data (sized 32 " + data_word + ") (sized 32 (calldataload 580))) 0x1234) " +
           "(return (sized 32 tmp7))}";
}

}  // namespace

TEST_CASE("r6 long hashes: a long line's data with the hash inside its hash as the name that holds it") {
    Fixture fx;
    const std::string inner = struct_hash(16);
    Value u = named(text(inner, digest(inner)));
    const Value log = line_of(u, Op::LOG1);
    REQUIRE_MESSAGE(!log.nil(), dump_trace(u));
    CHECK_MESSAGE(count_of(log, V(inner.c_str())) == 0, dump_trace(u));
    CHECK_MESSAGE(count_of(log, V(digest("tmp7").c_str())) == 1, dump_trace(u));
}

TEST_CASE("r6 long hashes: not a short line, not the data's own word, not a hash of constants") {
    Fixture fx;
    // short: as it is
    const std::string small = struct_hash(2);
    Value u = named(text(small, digest(small)));
    CHECK_MESSAGE(count_of(line_of(u, Op::LOG1), V(small.c_str())) == 1, dump_trace(u));
    // the hash a word of the data itself (no hash around it): the hashes'
    // pass names it - r6 47 (F1): a hash 100 characters wide or more stands
    // as its name in the bytes the printer decodes, a name being a word as
    // the hash is (r6_equal_names_test.cpp) - this pass as it was
    const std::string inner = struct_hash(16);
    const std::string pair = "(sha3 (sized 32 " + inner + ") (sized 32 (calldataload 644)))";
    u = named("{(setvar tmp7 " + inner + ") (log1 (data (sized 32 " + inner + ") (sized 32 " + pair + ")) 0x1234) " +
              "(return (sized 32 tmp7))}");
    const Value log = line_of(u, Op::LOG1);
    REQUIRE_MESSAGE(!log.nil(), dump_trace(u));
    CHECK_MESSAGE(log[0][0] == V("(sized 32 tmp7)"), dump_trace(u));
    CHECK_MESSAGE(count_of(log, V("(sha3 (sized 32 tmp7) (sized 32 (calldataload 644)))")) == 1, dump_trace(u));
    // a hash of constants alone: what it hashes is what the line says
    const std::string consts =
        "(sha3 (sized 32 0x8b73c3c69bb8fe3d512ecc4cf759cc79239f7b179b0ffacaa9a75d522b39400f) "
        "(sized 32 0x5c6cbfb2848b981a8f93044b3530be1fac304ecd5042396ca8729cb8fdd718f3) "
        "(sized 32 0xceebf77a833b30520287ddd9478ff51abbdffa30aa90a8d655dba0e8a79ce0c1) "
        "(sized 32 0xceebf77a833b30520287ddd9478ff51abbdffa30aa90a8d655dba0e8a79ce0c2))";
    u = named(text(consts, digest(consts)));
    CHECK_MESSAGE(count_of(line_of(u, Op::LOG1), V(consts.c_str())) == 1, dump_trace(u));
}
