// Round 5, package 12: the free-memory pointer - its differences unfolded,
// errors at the pointer. Each trace is run before and after in the trace
// machine (exec/machine.hpp) on worlds whose memory holds other bytes where
// a rule masks them off: the same outcome, the same effects.
#include <doctest/doctest.h>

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

// calldata of random words (in odd worlds small ones: their high bytes zero)
struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.resize(4 + 32 * 8);
        for (usize i = 0; i < calldata.size(); ++i) {
            const u64 r = mix(seed * 1315423911u + i);
            calldata[i] = (i >= 4 && (i - 4) % 32 < 30 && (seed & 1)) ? 0 : u8(r);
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

// t and u run the same on `n` worlds (those that reach no limit: at least
// half of them)
bool same_runs(Value t, Value u, int n = 48) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    int ran = 0;
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        exec::Outcome a = m.run(w1, fn, t);
        exec::Outcome b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) {
            MESSAGE("bug: " << show(a) << " / " << show(b));
            return false;
        }
        if (a.status == exec::Status::Exhausted || b.status == exec::Status::Exhausted) continue;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) {
            MESSAGE("world " << s << ": " << show(a) << " vs " << show(b));
            return false;
        }
        ++ran;
    }
    if (ran < n / 2) MESSAGE("only " << ran << " worlds of " << n << " ran");
    return ran >= n / 2;
}

Value check_trace(const std::string& text, Value (*pass)(Value)) {
    Value t = V(text);
    Value u = pass(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

Value whole(Value t) { return S::simplify_trace(t); }

// the word at 256 from the calldata: the bytes before 268 that a rule masks
// off hold something
const std::string kWord256 = "(setmem (range 256 32) (calldataload 4)) ";

}  // namespace

TEST_CASE("r5 pointer: a constant that ends with the zeroes of a word, then memory that ends the word") {
    Fixture f;
    // a custom error with an address read from memory: the selector's 4
    // bytes and the 12 zero bytes of the address's word joined in one
    // constant, then the 20 bytes of memory the address was masked from -
    // `revert with Bytes(16, 0xd0103ae5000...), mem[268 len 20]`, the
    // selector hidden. The same 36 bytes: the constant without its last 12
    // bytes, then the word at 256 masked to its low 20 (256 >= 0: no wrap;
    // its top 12 bytes are masked off - the world's word there has them set)
    Value u = check_trace("{" + kWord256 +
                              "(revert (data (sized 16 0xd0103ae5000000000000000000000000) (mem (range 268 20))))}",
                          S::simplify_exps);
    CHECK(u[1][0] == V("(data (sized 4 0xd0103ae5) (sized 32 (mask_shl 160 0 0 (mem (range 256 32)))))"));
    // more memory after the word's bytes: the rest of it as it is (whole
    // words: its bytes end where a word does)
    u = check_trace("{(setmem (range 256 64) (calldata_bytes 4 64)) (revert (data (sized 16 "
                    "0xd0103ae5000000000000000000000000) (mem (range 268 52))))}",
                    S::simplify_exps);
    CHECK(u[1][0] ==
          V("(data (sized 4 0xd0103ae5) (sized 32 (mask_shl 160 0 0 (mem (range 256 32)))) (mem (range 288 32)))"));
    // on the bytes, whatever their number: 4 bytes of memory after a
    // constant of 32 that ends with 28 zeroes
    u = check_trace("{" + kWord256 +
                        "(return (data (sized 32 0xd0103ae500000000000000000000000000000000000000000000000000000000) "
                        "(mem (range 284 4)) (sized 32 caller)))}",
                    S::simplify_exps);
    CHECK(u[1][0] == V("(data (sized 4 0xd0103ae5) (sized 32 (mask_shl 32 0 0 (mem (range 256 32)))) (sized 32 caller))"));
}

TEST_CASE("r5 pointer: memory at an address that may be below the zeroes is its own bytes as a number") {
    Fixture f;
    // the bytes at q, q a word of the calldata plus 44 (the sum may wrap:
    // q - 12 may be past the end of memory): not the word at q - 12 but the
    // 20 bytes at q as a number, the mask a no-op on it - the word whose
    // low 20 bytes they are, whatever q is
    const std::string q = "(add 44 (calldataload 36))";
    Value u = check_trace("{(setmem (range " + q + " 32) (calldataload 4)) (revert (data (sized 16 "
                              "0xd0103ae5000000000000000000000000) (mem (range " + q + " 20))))}",
                          S::simplify_exps);
    CHECK(u[1][0] == V("(data (sized 4 0xd0103ae5) (sized 32 (mask_shl 160 0 0 (mem (range " + q + " 20)))))"));
    // the whole pipeline: a custom error's selector written at 0, the
    // address's word - read from memory, masked - at 4, the revert of the
    // 36 bytes at 0. The memory pass gives the bytes, the masked memory
    // word narrowed to its 20 bytes and their 12 zeroes joined to the
    // selector; the rule gives the selector and the word back, the passes
    // after it leave them so
    const std::string p = "(add 32 (mask_shl 8 0 0 (calldataload 36)))";
    u = check_trace("{(setmem (range " + p + " 32) (calldataload 4)) "
                        "(setmem (range 0 32) 0xd0103ae500000000000000000000000000000000000000000000000000000000) "
                        "(setmem (range 4 32) (mask_shl 160 0 0 (mem (range " + p + " 32)))) "
                        "(revert (mem (range 0 36)))}",
                    whole);
    REQUIRE(u.size() >= 1);
    const Value r = u[u.size() - 1];
    REQUIRE_MESSAGE(r.is(Op::REVERT, 1), dump_trace(u));
    REQUIRE_MESSAGE(r[0].is(Op::DATA, 2), dump_trace(u));
    CHECK_MESSAGE(r[0][0] == V("(sized 4 0xd0103ae5)"), dump_trace(u));
    CHECK_MESSAGE(r[0][1].is(Op::SIZED, 2), dump_trace(u));
}

TEST_CASE("r5 pointer: what isn't a constant's zeroes then memory that ends a word stays as it is") {
    Fixture f;
    // memory of whole words (no word ends with its bytes), a constant whose
    // last bytes aren't zeroes, a constant of zeroes alone, too few zeroes
    // for the bytes (19 bytes need 13)
    for (const char* d : {"(data (sized 16 0xd0103ae5000000000000000000000000) (mem (range 268 32)))",
                          "(data (sized 16 0xd0103ae5000000000000000000000001) (mem (range 268 20)))",
                          "(data (sized 16 0) (mem (range 268 20)))",
                          "(data (sized 16 0xd0103ae5000000000000000000000000) (mem (range 268 19)))"}) {
        Value u = check_trace("{" + kWord256 + "(revert " + d + ")}", S::simplify_exps);
        CHECK_MESSAGE(u[1][0] == V(d), dump_trace(u));
    }
    // (r12) memory, or a word's low bytes, that ends within a word of the data:
    // a text's word whole, then 28 bytes and the 4 the word goes on with (a
    // revert of 132 bytes whose text is 23 and the word after it left as
    // memory was: Multicall3's `Multicall3: call failed`)
    const std::string text = "(sized 32 0x4d756c746963616c6c333a2063616c6c206661696c6564000000000000000000)";
    for (const char* part : {"(mem (range 260 28))", "(sized 28 (mask_shl 224 0 0 (calldataload 36)))"})
        for (const auto& [rest, whole_word] : {std::pair{"(sized 4 0x01020304)", false}, {"(sized 36 7)", false}, {"(sized 32 7)", true}}) {
            const std::string d = "(data " + text + " " + part + " " + rest + ")";
            Value u = check_trace("{" + kWord256 + "(revert " + d + ")}", S::simplify_exps);
            CHECK_MESSAGE((u[1][0][0] == V(text)) == !whole_word, dump_trace(u));
        }
}
