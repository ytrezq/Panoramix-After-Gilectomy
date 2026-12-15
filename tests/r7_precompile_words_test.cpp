// Round 7: a long line of a precompile names the widest words of its input
// before it - the arguments the printer shows, `ecrecover(h, v, r, s)`
// (vars.cpp name_long, name_precompile_words).
//
// The words a precompile reads were written to its input's buffer and read
// there: the digest a signature check hashes was a variable of the trace,
// read twice (`_24 = sha3(...)`, `ecrecover(_24, ...)`), its v, r and s
// words of memory. Once the memory pass reads the precompile's output word
// over the zeroes the code wrote (mems.cpp over_zeroes) the buffer is dead,
// and what its words held printed in full in the precompile's line: the
// digest, 253 characters in c00875's unknown888e2685 (long 0 -> 2); v, r and
// s read from the calldata where the signature's bytes were copied, each
// its offset in full, 274 characters in c00771's unknownd851cbda. The long
// lines' pass names them as it names a storage key (kept though read once),
// the widest first, until the line no longer prints long; not a hash of
// constants alone or holding constant bytes, not a word of memory the trace
// doesn't know, not on a short line.
//
// Round 11: a hash that holds a word of memory the trace doesn't know is
// named as any other - c00771's digest hashes a field of a struct in memory
// and was a variable read twice while the buffer's write stood; once the
// bytes a call returned are read where they were copied (mems.cpp
// join_bases) the write is dead and the digest printed in the line, 430
// characters. A word of memory alone, or arithmetic on some, stays the
// memory pass's to read.
//
// Each case is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <memory>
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

// a signed message's digest: its prefix and n words of calldata
std::string digest(int n) {
    std::string s = "(sha3 (sized 29 0x19457468657265756d205369676e6564204d6573736167653a0a313830)";
    for (int i = 0; i < n; ++i) s += " (sized 32 (calldataload " + std::to_string(4 + 32 * i) + "))";
    return s + ")";
}

// ecrecover of the digest and three words, its result returned
std::string text(const std::string& hash) {
    return "{(precompiled 1 prec_1_0 1 (data (sized 32 " + hash +
           ") (sized 32 (mask_shl 8 0 0 (calldataload 516))) (sized 32 (calldataload 548)) (sized 32 (calldataload 580))))"
           " (return (sized 32 prec_1_0))}";
}

}  // namespace

TEST_CASE("r7 precompile words: a long precompile line's wide hash named before it") {
    Fixture fx;
    const std::string hash = digest(14);
    Value u = named(text(hash));
    const Value p = line_of(u, Op::PRECOMPILED);
    REQUIRE_MESSAGE(!p.nil(), dump_trace(u));
    CHECK_MESSAGE(count_of(p, V(hash.c_str())) == 0, dump_trace(u));
    const Value sv = line_of(u, Op::SETVAR);
    REQUIRE_MESSAGE(!sv.nil(), dump_trace(u));
    CHECK_MESSAGE(sv[1] == V(hash.c_str()), dump_trace(u));
    CHECK_MESSAGE(p[3][0] == V(("(sized 32 " + dump(sv[0]) + ")").c_str()), dump_trace(u));
}

TEST_CASE("r7 precompile words: not on a short line, not a hash of constants") {
    Fixture fx;
    // short: as it is
    const std::string small = digest(2);
    Value u = named(text(small));
    CHECK_MESSAGE(count_of(line_of(u, Op::PRECOMPILED), V(small.c_str())) == 1, dump_trace(u));
    CHECK_MESSAGE(line_of(u, Op::SETVAR).nil(), dump_trace(u));
    // a hash of constants alone: what it hashes is what the line says
    std::string consts = "(sha3";
    for (int i = 0; i < 6; ++i) consts += " (sized 32 0x8b73c3c69bb8fe3d512ecc4cf759cc79239f7b179b0ffacaa9a75d522b3940" +
                                          std::to_string(10 + i) + ")";
    consts += ")";
    u = named(text(consts));
    CHECK_MESSAGE(count_of(line_of(u, Op::PRECOMPILED), V(consts.c_str())) == 1, dump_trace(u));
}

TEST_CASE("r7 precompile words: v, r, s read at a long offset, the widest named until the line fits") {
    Fixture fx;
    // the signature's bytes at o = cd[164] + cd[cd[164] + 4] + cd[cd[164] +
    // cd[cd[164] + 4] + 228] (a struct's bytes in a struct), its s checked
    // before the call as the library does
    const std::string inner = "(calldataload (add 4 (calldataload 164)))";
    const std::string at = "(calldataload (add 228 (calldataload 164) " + inner + "))";
    auto word = [&](int k) {
        return "(calldataload (add " + std::to_string(k) + " (calldataload 164) " + inner + " " + at + "))";
    };
    const std::string t = "{(if (gt " + word(68) +
                          " 0x7fffffffffffffffffffffffffffffff5d576e7357a4501ddfe92f46681b20a0) {(revert None)} {})"
                          " (precompiled 1 prec_1_0 1 (data (sized 32 (calldataload 4)) (sized 32 (mask_shl 8 0 0 " +
                          word(69) + ")) (sized 32 " + word(36) + ") (sized 32 " + word(68) +
                          "))) (return (sized 32 prec_1_0))}";
    Value u = named(t);
    const Value p = line_of(u, Op::PRECOMPILED);
    REQUIRE_MESSAGE(!p.nil(), dump_trace(u));
    // (some of v, r, s named before the line: the line shorter)
    usize words = 0;
    for (int k : {69, 36, 68}) words += count_of(p, V(word(k).c_str()));
    CHECK_MESSAGE(words < 3, dump_trace(u));
    CHECK_MESSAGE(!line_of(u, Op::SETVAR).nil(), dump_trace(u));
}

TEST_CASE("r11 precompile words: a wide hash holding a word of memory is named, words of memory are not") {
    Fixture fx;
    // (a field of a struct in memory, its place a byte of the calldata: the
    // trace doesn't know what it holds)
    const std::string word = "(mem (range (mask_shl 8 0 0 (calldataload 36)) 32))";
    std::string hash = digest(13);
    hash.pop_back();
    hash += " (sized 32 " + word + "))";
    Value u = named(text(hash));
    const Value p = line_of(u, Op::PRECOMPILED);
    REQUIRE_MESSAGE(!p.nil(), dump_trace(u));
    CHECK_MESSAGE(count_of(p, V(hash.c_str())) == 0, dump_trace(u));
    // (the hash set before the line, the line reading its name)
    Value name;
    REQUIRE(u.is_list());
    for (Value l : u.args())
        if (l.is(Op::SETVAR, 2) && l[1].is(Op::SHA3)) name = l[0];
    REQUIRE_MESSAGE(!name.nil(), dump_trace(u));
    CHECK_MESSAGE(p[3][0] == V(("(sized 32 " + dump(name) + ")").c_str()), dump_trace(u));
    // arithmetic on words of memory, as wide: not named (the memory pass's
    // to read) - the line as it was
    std::string sum = "(add";
    for (int i = 0; i < 9; ++i)
        sum += " (mem (range (add " + std::to_string(64 * i + 512) + " (mask_shl 8 0 0 (calldataload 36))) 32))";
    sum += ")";
    u = named(text(sum));
    CHECK_MESSAGE(count_of(line_of(u, Op::PRECOMPILED), V(sum.c_str())) == 1, dump_trace(u));
    REQUIRE(u.is_list());
    for (Value l : u.args()) CHECK_MESSAGE(!(l.is(Op::SETVAR, 2) && l[1] == V(sum.c_str())), dump_trace(u));
}
