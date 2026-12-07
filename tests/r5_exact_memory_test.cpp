// Round 5, package 28 (from package 26's study): positions made of a word of the contract's state
// (an array's length in a storage slot) are not below 2^64 as the memory model assumes of the words
// a position is made of: 32 * length + 160 wraps to the place of the array's own length word when
// the length is 2^256 - 1 (a legacy array copy, a length that underflowed). With --exact-memory
// (ContractShared::exact_memory) the memory model's decisions about aliasing take the state words
// as unchecked as the calldata's (alg::Top::MemoryState): a read isn't carried past a write that
// may be at its place - unless a check bounds the word and nothing changes the state. Without it
// the model is the default's (the readable forms), whose text differs where the position wraps.
#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <string>

#include "algebra/compare.hpp"
#include "algebra/construct.hpp"
#include "algebra/ranges.hpp"
#include "core/budget.hpp"
#include "core/context.hpp"
#include "core/contract.hpp"
#include "core/dump.hpp"
#include "exec/machine.hpp"
#include "simplify/simplify.hpp"

using namespace pan;
namespace S = pan::simplify;

namespace {

struct Fixture {
    Budget budget{Budget::Limits{}};
    ContractShared shared;
    std::unique_ptr<Context> ctx;
    std::optional<ContextScope> scope;
    explicit Fixture(bool exact = true) {
        init();
        budget.attach_thread();
        shared.exact_memory = exact;
        ctx = Context::create(budget, &shared);
        scope.emplace(*ctx);
    }
    ~Fixture() {
        scope.reset();
        ctx.reset();
        budget.detach_thread();
    }
};

// storage slot 5 (a length) holds `length`, the other slots 0
struct World final : exec::SimpleHost {
    explicit World(const Word256& length) : length_(length) {
        call_env.caller = Word256::of(0x1234);
        call_env.address = Word256::of(0x5678);
        calldata.resize(4 + 32);
    }
    Word256 initial(const Word256& slot) override { return slot == Word256::of(5) ? length_ : Word256{}; }
    Word256 length_;
};

Word256 all_ones() {
    Word256 w;
    for (auto& l : w.limb) l = ~u64(0);
    return w;
}

// the data returned by t on a world where slot 5 holds `length`
std::vector<u8> returned(Value t, const Word256& length) {
    FunctionInfo fn;
    fn.kind = FunctionInfo::Kind::Selector;
    exec::Program p;
    exec::Machine m(p);
    World w{length};
    const exec::Outcome o = m.run(w, fn, t);
    CHECK(o.status == exec::Status::Return);
    return o.data;
}

std::vector<u8> word_bytes(const Word256& w) {
    std::vector<u8> out(32);
    w.to_be(out.data());
    return out;
}

}  // namespace

TEST_CASE("r5 exact positions: a write at 32 * length + 160 may be at the place of the word at 128")
{
    Fixture f;
    const Value len = V("(storage 256 0 5)");
    const Value pos = V("(add 160 (mul 32 (storage 256 0 5)))");
    // the memory model's decision: whole words at 128 and at `pos` don't overlap (pos >= 160)
    CHECK(alg::le(Value::small(160), pos, alg::Top::Memory, nullptr) == Tri::True);   // (the model's assumption)
    CHECK(alg::le(Value::small(160), pos, alg::Top::MemoryState, nullptr) != Tri::True);
    CHECK(alg::lt(Value::small(128), pos, alg::Top::MemoryState, nullptr) != Tri::True);
    // a word of the calldata is as unchecked in both; a word known small is small in both
    CHECK(alg::le(Value::small(160), V("(add 160 (mul 32 (calldataload 4)))"), alg::Top::Memory, nullptr) != Tri::True);
    alg::set_variables({}, std::span<const Value>(&len, 1));
    CHECK(alg::le(Value::small(160), pos, alg::Top::MemoryState, nullptr) == Tri::True);
    alg::clear_variables();
    CHECK(alg::le(Value::small(160), pos, alg::Top::MemoryState, nullptr) != Tri::True);
}

TEST_CASE("r5 exact positions: the length word is not carried past the write that may overwrite it")
{
    Fixture f;
    // legacy array: the length at 128, the next word after the array - at 32 * length + 160 - written, the
    // length read again. With the length 2^256 - 1 the position is 128: the read is the written word
    const std::string text =
        "{(setmem (range 128 32) (sized 32 (storage 256 0 5))) "
        "(setmem (range (add 160 (mul 32 (storage 256 0 5))) 32) (sized 32 7)) "
        "(return (mem (range 128 32)))}";
    const Value t = V(text);
    const Value u = S::simplify_trace(t);
    for (const Word256& length : {Word256::of(0), Word256::of(3), all_ones()})
        CHECK(returned(u, length) == returned(t, length));
    // (the run is what it should be: 7 where the write is at 128)
    CHECK(returned(t, all_ones()) == word_bytes(Word256::of(7)));
    CHECK(returned(u, Word256::of(3)) == word_bytes(Word256::of(3)));
}

TEST_CASE("r5 exact positions: a bounded length with nothing that changes the state is carried as before")
{
    Fixture f;
    // a check that reverts above 2^32 bounds the length: the read is the length written
    const std::string text =
        "{(if (gt (storage 256 0 5) 4294967296) {(revert (sized 0 0))} {}) "
        "(setmem (range 128 32) (sized 32 (storage 256 0 5))) "
        "(setmem (range (add 160 (mul 32 (storage 256 0 5))) 32) (sized 32 7)) "
        "(return (mem (range 128 32)))}";
    const Value t = V(text);
    const Value u = S::simplify_trace(t);
    CHECK(dump_trace(u).find("mem[128]") == std::string::npos);
    CHECK(returned(u, Word256::of(3)) == returned(t, Word256::of(3)));
}

TEST_CASE("r5 exact memory: the option decides the top, and the default model keeps the readable forwarding")
{
    {
        Fixture f{false};
        CHECK(alg::memory_top() == alg::Top::Memory);
        CHECK_FALSE(alg::exact_memory());
        // the default model's assumption: a state word is below 2^64 in a position, 32 * length + 160 >= 160, so the
        // length written at 128 is read from the write, not from memory - the form of the array copies (the readable
        // texts of the corpora rest on it; --exact-memory is the exact one: the case above)
        const std::string text =
            "{(setmem (range 128 32) (sized 32 (storage 256 0 5))) "
            "(setmem (range (add 160 (mul 32 (storage 256 0 5))) 32) (sized 32 7)) "
            "(return (mem (range 128 32)))}";
        const Value u = S::simplify_trace(V(text));
        CHECK(dump_trace(u).find("mem[128]") == std::string::npos);
        CHECK(returned(u, Word256::of(3)) == word_bytes(Word256::of(3)));
    }
    {
        Fixture f{true};
        CHECK(alg::memory_top() == alg::Top::MemoryState);
        CHECK(alg::exact_memory());
    }
}
