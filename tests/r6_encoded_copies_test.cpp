// Round 6, package 47: a copy written flat where its source holds an ABI
// encoding the final passes read into its arrays (simplify/mems.cpp,
// copies_from_sources: Forward::encoded_alike). The memory pass resolves a
// copy's reads into the bytes it copies; copies_from_sources writes a long
// one back as the copy of the range that holds those very bytes - but where
// the source is a prefix and an ABI encoding (c00951's `0x01 ++
// abi.encode(...)`, the encoding written by a line postprocess_exps decoded,
// `mem[p + 1 len n] = s, Array(...), ...`), the bytes it holds have the
// arrays as ARR parts and the copy's are flat: the same bytes - the rest of
// the copy read as postprocess_exps reads it is the source's encoding -, a
// line of 300 characters and four rounded lengths where its source was one.
//
// copies_from_sources is run before and after in the trace machine.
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

struct World final : exec::SimpleHost {
    explicit World(u64 seed) {
        calldata.assign(4 + 32 * 12, 0);
        calldata[4 + 31] = u8(seed % 5);
        for (usize i = 36; i < calldata.size(); ++i) calldata[i] = u8(seed * 29 + i * 7 + 3);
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

// (S::abi_arrays of the flat encoding below: what postprocess_exps writes)
const char* const ENC =
    "(data (sized 32 (storage 256 0 (sha3 (sized 32 caller) (sized 32 (calldataload 36))))) (sized 32 "
    "(storage 256 0 (sha3 (sized 32 caller) (sized 32 (calldataload 68))))) (sized 32 (storage 256 0 "
    "(sha3 (sized 32 caller) (sized 32 (calldataload 100))))) (sized 32 (storage 256 0 (sha3 (sized 32 "
    "caller) (sized 32 (calldataload 132))))) (sized 32 (storage 256 0 (sha3 (sized 32 caller) (sized 32 "
    "(calldataload 164))))) (sized 32 (storage 256 0 (sha3 (sized 32 caller) (sized 32 (calldataload "
    "196))))) (sized 32 (storage 256 0 (sha3 (sized 32 caller) (sized 32 (calldataload 228))))) (sized 32 "
    "(storage 256 0 (sha3 (sized 32 caller) (sized 32 (calldataload 260))))) (arr 64 (sized 32 "
    "(calldataload 300)) (sized 32 (calldataload 332))))";

}  // namespace

TEST_CASE("r6 encoded copies: a copy of a prefix and an ABI encoding is the copy of its source") {
    Fixture fx;
    // the encoding of (w1..w8, bytes of two words): the head's words, the
    // offset, the length 64, the two words - flat, and as the final passes
    // read it (postprocess_exps: its array an ARR - ENC)
    std::string words;
    for (int i = 0; i < 8; ++i)
        words += " (sized 32 (storage 256 0 (sha3 (sized 32 caller) (sized 32 (calldataload " + std::to_string(36 + 32 * i) +
                 ")))))";
    const std::string tail = " (sized 32 (calldataload 300)) (sized 32 (calldataload 332))";
    const std::string flat = words + " (sized 32 288) (sized 32 64)" + tail;
    const Value enc = V(ENC);
    // the prefix byte at 1000, the encoding after it (one write of its 384
    // bytes, as the memory pass writes a copy it resolved), then the whole
    // buffer written again flat at 2000 - the copy of 1000's
    const std::string text = "{(setmem (range 1000 1) (sized 1 1)) (setmem (range 1001 384) (sized 384 " + dump(enc) +
                             ")) (setmem (range 2000 385) (data (sized 1 1)" + flat + ")) (return (mem (range 2000 385)))}";
    const Value t = V(text.c_str());
    const Value u = S::copies_from_sources(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    REQUIRE(u.size() == 4);
    CHECK_MESSAGE(u[2] == V("(setmem (range 2000 385) (mem (range 1000 385)))"), dump_trace(u));
    // other bytes (a word changed) are no copy
    const std::string other = "{(setmem (range 1000 1) (sized 1 1)) (setmem (range 1001 384) (sized 384 " + dump(enc) +
                              ")) (setmem (range 2000 385) (data (sized 1 1)" + words +
                              " (sized 32 288) (sized 32 64) (sized 32 (calldataload 300)) (sized 32 (calldataload 364))))"
                              " (return (mem (range 2000 385)))}";
    const Value t2 = V(other.c_str());
    const Value u2 = S::copies_from_sources(t2);
    CHECK_MESSAGE(same_runs(t2, u2), dump_trace(t2) << "\n->\n" << dump_trace(u2));
    CHECK_MESSAGE(u2 == t2, dump_trace(u2));
}
