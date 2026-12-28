// Round 12, T36: validate/abi_world.hpp, the world whose calls answer what
// the contract decodes and whose calls of the contract pass its decoder - on
// hand-assembled code: no signature known, nothing of a compiler.
#include "validate/abi_world.hpp"
#include "validate/evm_runner.hpp"

#include "validate_test_util.hpp"

#include <initializer_list>
#include <map>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace validate;

namespace
{
Bytes word_bytes(const Word& w)
{
    Bytes out;
    append_word(out, w);
    return out;
}

/// Code written op by op; PUSH2 of a label where it is needed.
struct Code
{
    Bytes bytes;
    std::map<std::string, std::size_t> labels;
    std::vector<std::pair<std::size_t, std::string>> uses;

    Code& op(std::initializer_list<unsigned> ops)
    {
        for (const auto o : ops)
            bytes.push_back(static_cast<std::uint8_t>(o));
        return *this;
    }
    Code& push(const Word& v)
    {
        const auto b = to_bytes(v);
        std::size_t i = 0;
        while (i < 31 && b[i] == 0)
            ++i;
        bytes.push_back(static_cast<std::uint8_t>(0x60 + 31 - i));
        bytes.insert(bytes.end(), b.begin() + static_cast<std::ptrdiff_t>(i), b.end());
        return *this;
    }
    Code& at(const std::string& label)
    {
        labels[label] = bytes.size();
        return op({0x5b});
    }
    /// the address of a label, then JUMPI (its condition below) or JUMP
    Code& jumpi(const std::string& label) { return target(label).op({0x57}); }
    Code& jump(const std::string& label) { return target(label).op({0x56}); }
    Code& target(const std::string& label)
    {
        op({0x61, 0, 0});
        uses.emplace_back(bytes.size() - 2, label);
        return *this;
    }
    Bytes done()
    {
        for (const auto& [at, label] : uses)
        {
            bytes[at] = static_cast<std::uint8_t>(labels.at(label) >> 8);
            bytes[at + 1] = static_cast<std::uint8_t>(labels.at(label));
        }
        return bytes;
    }
};

/// A function 0x12345678(account a, bytes b), its signature in no database:
/// checks that a is an address with code, that b's place and its length are
/// in the calldata and that b isn't short; calls a's 0x54fd4d50, whose answer
/// must be a string's encoding; logs its length; calls a's 0x0a0b0c0d, which
/// must answer something but 0; logs; stops. It reverts anywhere else.
Bytes decoder()
{
    Code c;
    c.push(0).op({0x35}).push(224).op({0x1c}).push(0x12345678).op({0x14}).jumpi("f");
    c.at("no").push(0).op({0x80, 0xfd});
    c.at("f");
    // calldatasize < 68; a >> 160; extcodesize(a) == 0
    c.push(68).op({0x36, 0x10}).jumpi("no");
    c.push(4).op({0x35}).push(160).op({0x1c}).jumpi("no");
    c.push(4).op({0x35, 0x3b, 0x15}).jumpi("no");
    // b's offset > 2^64; its length's place past the end; its length <= 32; its end past the end
    c.push(Word{1} << 64).push(36).op({0x35, 0x11}).jumpi("no");
    c.op({0x36}).push(36).push(36).op({0x35, 0x01, 0x11}).jumpi("no");
    c.push(33).push(4).push(36).op({0x35, 0x01, 0x35, 0x10}).jumpi("no");
    c.op({0x36}).push(36).push(36).op({0x35, 0x01}).push(4).push(36).op({0x35, 0x01, 0x35, 0x01, 0x11}).jumpi("no");
    // a.0x54fd4d50(): a string
    c.push(Word{0x54fd4d50} << 224).push(0).op({0x52});
    c.push(0).push(0).push(4).push(0).push(4).op({0x35, 0x5a, 0xfa, 0x15}).jumpi("no");
    c.push(96).op({0x3d, 0x10}).jumpi("no");
    c.op({0x3d}).push(0).push(0).op({0x3e});
    c.push(32).push(0).op({0x51, 0x14, 0x15}).jumpi("no");
    c.op({0x3d}).push(64).push(32).op({0x51, 0x01, 0x11}).jumpi("no");
    c.push(32).push(32).op({0xa0});
    // a.0x0a0b0c0d(): not 0
    c.push(Word{0x0a0b0c0d} << 224).push(0).op({0x52});
    c.push(32).push(0).push(4).push(0).push(4).op({0x35, 0x5a, 0xfa, 0x15}).jumpi("no");
    c.push(32).op({0x3d, 0x10}).jumpi("no");
    c.push(0).op({0x51, 0x15}).jumpi("no");
    c.push(7).push(0).push(0).op({0xa1, 0x00});
    return c.done();
}

struct Found
{
    unsigned stopped = 0;
    std::vector<PlannedCall> calls;
};

/// The calls of the validation, each alone: how many end by the STOP
Found run(const Bytes& code, bool abi, std::uint64_t seed)
{
    WorldConfig config;
    config.seed = seed;
    AbiWorld world{config};
    const CallGenerator gen{world.seeded(), code};
    Found f;
    f.calls = gen.calls();
    if (abi)
        world.learn(code, f.calls);
    const World& w = abi ? static_cast<const World&>(world) : world.seeded();
    EvmRunner runner{code};
    for (const auto& c : f.calls)
    {
        State state{w, world.seeded().contract_address(), code};
        const auto e = runner.run(state, c.context);
        unsigned logs = 0;
        for (const auto& x : e.events)
            logs += std::holds_alternative<Log>(x) ? 1 : 0;
        if (e.end.status == Status::stop && logs == 2)
            ++f.stopped;
    }
    return f;
}
}  // namespace

TEST_CASE("r12 abi world: the answers and the arguments a contract decodes are learned")
{
    const auto code = decoder();
    unsigned random = 0, abi = 0;
    for (std::uint64_t seed = 0; seed < 8; ++seed)
    {
        random += run(code, false, seed).stopped;
        const auto a = run(code, true, seed);
        abi += a.stopped != 0 ? 1 : 0;
        // the same calls each time; as many as were planned, the one without arguments first
        const auto b = run(code, true, seed), plain = run(code, false, seed);
        REQUIRE(a.calls.size() == b.calls.size());
        CHECK(a.calls.size() == plain.calls.size());
        for (std::size_t i = 0; i < a.calls.size(); ++i)
        {
            CHECK(a.calls[i].context.calldata == b.calls[i].context.calldata);
            CHECK(a.calls[i].selector == plain.calls[i].selector);
        }
        CHECK(a.calls[0].context.calldata == plain.calls[0].context.calldata);
    }
    // (none of the random world's calls gets past the decoder of the bytes)
    CHECK(random == 0);
    // (one answer in twenty is a failure: a seed's may stop the call)
    CHECK(abi >= 6);
}

TEST_CASE("r12 abi world: the shapes of the answers")
{
    AbiWorld world;
    const Word target = 0x1234567;
    const auto answer = [&](std::uint32_t selector, AnswerShape shape, const Word& to = 0x1234567) {
        world.answer(selector, shape);
        Bytes input;
        append_word(input, Word{selector} << 224);
        input.resize(4);
        // (a target whose calls don't fail: one in twenty does)
        for (Word t = to;; t = t + 1)
            if (const auto r = world.call(CallKind::staticcall, t, 0, input); r.success)
                return r.output;
    };
    using S = AnswerShape;
    CHECK(answer(1, {S::words, 0}).empty());
    CHECK(answer(1, {S::words, 1, AbiWord::one}) == word_bytes(1));
    CHECK(answer(0x150b7a02, {S::words, 1, AbiWord::selector}) == word_bytes(Word{0x150b7a02} << 224));
    const auto array = answer(2, {S::array, 2, AbiWord::small});
    REQUIRE(array.size() == 128);
    CHECK(load_word(array, 0) == 32);
    CHECK(load_word(array, 32) == 2);
    CHECK(load_word(array, 64) >= 2);
    CHECK(load_word(array, 64) < 64);
    // two strings: their offsets, each one's length, its bytes and the zeroes after them
    const auto two = answer(3, {S::strings, 2});
    const auto first = static_cast<std::size_t>(load_word(two, 0)), second = static_cast<std::size_t>(load_word(two, 32));
    CHECK(first == 64);
    const auto n = static_cast<std::size_t>(load_word(two, first));
    CHECK(second == 96 + (n + 31) / 32 * 32);
    for (std::size_t i = first + 32; i < second; ++i)
        CHECK((two[i] != 0) == (i < first + 32 + n));
    // the answer is the call's: another target's differs, the same call's
    // doesn't - in its bytes, not in its length, which is the function's (a
    // text that takes one for the other says they are the same)
    CHECK(answer(3, {S::strings, 2}, target) == two);
    const auto other = answer(3, {S::strings, 2}, target + 1000);
    CHECK(other != two);
    CHECK(other.size() == two.size());
    CHECK(load_word(other, first) == n);
    // the contract's own address: a word, a string's bytes
    const auto self = world.seeded().contract_address();
    CHECK(answer(4, {S::words, 1, AbiWord::self}) == word_bytes(self));
    const auto wrapped = answer(5, {S::strings, 1, AbiWord::self});
    REQUIRE(wrapped.size() == 96);
    CHECK(load_word(wrapped, 32) == 32);
    CHECK(load_word(wrapped, 64) == self);
    // the storage: the seeded world's, or zero
    const AbiWorld fresh{WorldConfig{}, true};
    CHECK(fresh.storage(self, 7) == 0);
    unsigned set = 0;
    for (unsigned i = 0; i < 16; ++i)
        set += world.storage(self, i) != 0 ? 1 : 0;
    CHECK(set > 0);
}

TEST_CASE("r12 abi world: arguments encoded as the ABI does")
{
    const AbiWorld world;
    using A = Argument;
    const std::vector<A> list = {
        {A::word, AbiWord::one},
        {A::bytes, AbiWord::one, 40},
        {A::array, AbiWord::one, 2, {{A::word, AbiWord::one}, {A::word, AbiWord::zero}}},
        {A::tuple, AbiWord::one, 0, {{A::word, AbiWord::caller}, {A::bytes, AbiWord::one, 0}}},
    };
    const auto data = world.encode(0xabcdef01, 0x77, list);
    REQUIRE(data.size() == 4 + 4 * 32 + 96 + 96 + 96);
    CHECK(Bytes(data.begin(), data.begin() + 4) == Bytes{0xab, 0xcd, 0xef, 0x01});
    const auto at = [&](std::size_t i) { return load_word(data, 4 + i); };
    CHECK(at(0) == 1);
    CHECK(at(32) == 128);
    CHECK(at(64) == 224);
    CHECK(at(96) == 320);
    CHECK(at(128) == 40);
    CHECK(at(192) % (Word{1} << 192) == 0);
    CHECK(at(224) == 2);
    CHECK(at(256) == 1);
    CHECK(at(288) == 0);
    CHECK(at(320) == 0x77);
    CHECK(at(352) == 64);
    CHECK(at(384) == 0);
}
