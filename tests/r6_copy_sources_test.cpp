// Round 6, package 40: a write of the bytes a range of memory holds there -
// a copy the rounds resolved into what it copies - printed as the copy of
// that range (simplify/mems.cpp, copies_from_sources: a final pass, display
// only). Review c00876's executeAction makes a call's data at _90 + 672 (a
// line per part), copies it into the buffer of the call that sends it -
// `mem[_121 + 1160 len floor32(_119 + 451)] = Bytes(4, 0x065d30a3), 32, 224,
// ...` - and the call prints it decoded: the bytes written out a second time
// whole by the write (with its rounded lengths and its last part's pointer
// difference: rounded 4 -> 6, ptr_diff 1 -> 2 against the build that kept
// the copy loop) and a third by the call. The write is now `mem[_121 + 1160
// len n] = mem[_90 + 672 len n]`.
//
// Each case is run before and after in the trace machine.
#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "algebra/construct.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "core/order.hpp"
#include "exec/machine.hpp"
#include "mem/memory.hpp"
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
        calldata.resize(4 + 32 * 6);
        for (usize i = 0; i < calldata.size(); ++i) calldata[i] = u8(mix(seed * 1315423911u + i));
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
    }
};

// t and u run the same on n worlds: their ends, their effects
bool same_runs(Value t, Value u, int n = 32) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    for (int s = 0; s < n; ++s) {
        World w1{u64(s)}, w2{u64(s)};
        const exec::Outcome a = m.run(w1, fn, t), b = m.run(w2, fn, u);
        if (a.status == exec::Status::Bug || b.status == exec::Status::Bug) return false;
        if (a.status != b.status || a.data != b.data || w1.effects != w2.effects) return false;
    }
    return true;
}

// the pass on the trace, checked by execution
Value sources(const std::string& text) {
    Value t = V(text.c_str());
    Value u = simplify::copies_from_sources(t);
    CHECK_MESSAGE(same_runs(t, u), dump_trace(t) << "\n->\n" << dump_trace(u));
    return u;
}

// the write of the trace at `at` (a constant place)
Value write_at(Value t, i64 at) {
    for (Value l : t.args())
        if (l.is(Op::SETMEM, 2) && l[0].is(Op::RANGE, 2) && l[0][0] == Value::small(at)) return l;
    return Value();
}

// word k of the bytes copied: a sum of calldata words, so that the bytes
// print long (a call's data of eight such words: past 240 characters)
std::string word(int k) {
    const int a = 4 + 32 * (k % 6);
    return "(sized 32 (add (calldataload " + std::to_string(a) + ") (calldataload " + std::to_string(a + 32) +
           ") (calldataload " + std::to_string(a + 64) + ") " + std::to_string(1000 + k) + "))";
}
// those n words written one by one from `at`
std::string words_at(int at, int n, int first = 0) {
    std::string s;
    for (int k = 0; k < n; ++k)
        s += "(setmem (range " + std::to_string(at + 32 * k) + " 32) " + word(first + k) + ") ";
    return s;
}
// the bytes of those n words (a copy resolved into them)
std::string bytes_of(int n, int first = 0) {
    std::string s = "(data";
    for (int k = 0; k < n; ++k) s += " " + word(first + k);
    return s + ")";
}
std::string copy_at(int at, int n, int first = 0) {
    return "(setmem (range " + std::to_string(at) + " " + std::to_string(32 * n) + ") " + bytes_of(n, first) + ") ";
}

}  // namespace

TEST_CASE("r6 copy sources: a write of the bytes a range holds is the copy of that range") {
    Fixture fx;
    // eight words written at 128, then the copy of them at 1024 (resolved by
    // the rounds into the eight words), the copy returned
    Value u = sources("{" + words_at(128, 8) + copy_at(1024, 8) + "(return (mem (range 1024 256)))}");
    Value w = write_at(u, 1024);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[1] == V("(mem (range 128 256))"), dump_trace(u));
    // a call's data of a selector and words, copied into the call's buffer
    // past its own head (c00876's shape): the copy of the data
    u = sources("{(setmem (range 124 4) (sized 4 0x065d30a3)) " + words_at(128, 8) + "(setmem (range 1024 4) (sized 4 0x48c89491)) " +
                "(setmem (range 1028 260) (data (sized 4 0x065d30a3)" + bytes_of(8).substr(5) + ") " +
                "(return (mem (range 1024 264)))}");
    w = write_at(u, 1028);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[1] == V("(mem (range 124 260))"), dump_trace(u));
}

TEST_CASE("r6 copy sources: the range most recently written, and none where no range holds the bytes") {
    Fixture fx;
    // the same words at 128 and at 512 (the second written last): the copy
    // reads the latest
    Value u = sources("{" + words_at(128, 8) + words_at(512, 8) + copy_at(1024, 8) + "(return (mem (range 128 1152)))}");
    Value w = write_at(u, 1024);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[1] == V("(mem (range 512 256))"), dump_trace(u));
    // values no range holds (the last word another): written as they are
    u = sources("{" + words_at(128, 7) + "(setmem (range 352 32) (sized 32 (calldataload 132))) " + copy_at(1024, 8) +
                "(return (mem (range 128 1152)))}");
    w = write_at(u, 1024);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[1].is(Op::DATA), dump_trace(u));
    // ... nor where the range was written again since (the bytes it holds
    // now aren't the write's)
    u = sources("{" + words_at(128, 8) + "(setmem (range 160 32) (sized 32 (calldataload 100))) " + copy_at(1024, 8) +
                "(return (mem (range 128 1152)))}");
    w = write_at(u, 1024);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[1].is(Op::DATA), dump_trace(u));
    // ... nor bytes that print short - two words, c00825's `mem[p len 68] =
    // Bytes(4, 0xa9059cbb), to, amount` in a loop's body (the copy would
    // read as a copy loop there), nor a write of one part (a value)
    u = sources("{" + words_at(128, 2) + copy_at(1024, 2) + "(return (mem (range 128 1152)))}");
    w = write_at(u, 1024);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(w[1].is(Op::DATA), dump_trace(u));
    u = sources("{" + words_at(128, 1) + "(setmem (range 1024 32) " + word(0) + ") (return (mem (range 128 1152)))}");
    w = write_at(u, 1024);
    REQUIRE(!w.nil());
    CHECK_MESSAGE(!w[1].is(Op::MEM), dump_trace(u));
}

TEST_CASE("r6 copy sources: in an if's branch, from what holds there") {
    Fixture fx;
    // the bytes made before the if, copied in one branch: the copy of them;
    // in the other branch a word of the range written again first: as they are
    Value u = sources("{" + words_at(128, 8) + "(if (lt (calldataload 68) 100) {" + copy_at(1024, 8) +
                      "} {(setmem (range 128 32) (sized 32 7)) " + copy_at(1024, 8) + "}) (return (mem (range 128 1152)))}");
    REQUIRE(u.is_list());
    Value iff;
    for (Value l : u.args())
        if (l.is(Op::IF)) iff = l;
    REQUIRE(!iff.nil());
    Value w1 = write_at(iff[1], 1024), w2 = write_at(iff[2], 1024);
    REQUIRE((!w1.nil() && !w2.nil()));
    CHECK_MESSAGE(w1[1] == V("(mem (range 128 256))"), dump_trace(u));
    CHECK_MESSAGE(w2[1].is(Op::DATA), dump_trace(u));
}
