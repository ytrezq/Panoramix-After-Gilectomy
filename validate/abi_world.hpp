// A world whose calls answer what their caller decodes, and calls whose
// arguments the contract decodes (round 12, T36).
//
// SeededWorld draws the shape of every answer - no data, a word, a few words,
// a string - from the whole call: a function of the contract that decodes
// three strings one after the other needs three draws of one in ten, and the
// comparison of two versions' strings, the encoding a call returned and the
// next one is given, a try/catch's decoded struct are never run (tranche 3's
// T1: the text printed an earlier call's bytes as the last call's on paths no
// world of the validation took). Nor is any of it where the function's
// signature isn't known: random words pass no decoder of an array.
//
// Here each function called - the selector of the call's input - answers in
// one shape, whatever its target and its arguments, and each function of the
// contract gets arguments of the shapes it takes: those that took the
// contract the furthest when they were learned - tried in evmone, one after
// the other, the code each run executes counted. The answers' values are the
// call's own (a function of its kind, target, value and input, as
// SeededWorld's), the lengths of its strings the function's: two contracts
// asked for their version answer two strings of one length - a text that takes
// one for the other says they are the same.
//
// The storage: SeededWorld's, or zero (`fresh`) - a contract no one has set
// up, whose initializers run.
//
// Only the inputs of the comparison are chosen so, for both sides alike:
// nothing of the decompiler is asked, and any calldata and any answer is a
// right one. Deterministic: a function of the code, the calls and the seed.
#pragma once

#include "calls.hpp"
#include "world.hpp"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace validate
{
/// The worlds the tools run the calls against.
enum class Worlds : std::uint8_t
{
    empty,   ///< SeededWorld's: storage zero, no other contract
    random,  ///< SeededWorld's: every value pseudo-random
    abi,     ///< AbiWorld's: random, the answers and the arguments what is decoded
    fresh,   ///< AbiWorld's, the storage zero: a contract no one has set up
};
const char* world_name(Worlds w) noexcept;

/// What a word the ABI encodes is.
enum class AbiWord : std::uint8_t
{
    one,       ///< 1: true, a valid value of every type but the left-aligned ones
    zero,
    small,     ///< 2..63, each its own
    amount,    ///< about 10^18 to 10^21
    caller,    ///< the account the call comes from (of an answer: the first actor)
    account,   ///< an account with code
    time,      ///< the block's time, a little before
    selector,  ///< the selector called, left-aligned (what onERC721Received, isValidSignature return)
    self,      ///< the contract itself (what it checks another one points back to)
};

/// The shape of the data a call returns.
struct AnswerShape
{
    enum Kind : std::uint8_t
    {
        words,    ///< count words (0: no data)
        strings,  ///< count strings (or bytes): their offsets, then each one's length and
                  ///< bytes - any but zero, or (a value but one) those of the word it is
        array,    ///< an array of count words: its offset, its length, its elements
        seeded,   ///< SeededWorld's answer
    };
    Kind kind = seeded;
    std::uint8_t count = 0;
    AbiWord value = AbiWord::one;
    friend bool operator==(const AnswerShape&, const AnswerShape&) = default;
};

/// The shape of an argument of a function.
struct Argument
{
    enum Kind : std::uint8_t
    {
        word,   ///< value
        bytes,  ///< (its offset) count bytes: their length, the bytes, any but zero
        array,  ///< (its offset) its length, count, then the members (as a tuple's)
        tuple,  ///< (its offset) the members, encoded as arguments are
    };
    Kind kind = word;
    AbiWord value = AbiWord::one;
    std::uint8_t count = 0;
    std::vector<Argument> members{};
};

class AbiWorld final : public World
{
public:
    explicit AbiWorld(const WorldConfig& config = {}, bool fresh = false);

    /// Learns the shape of the answers of the functions the contract calls,
    /// and of the arguments of its own: for each, the one after which a call
    /// alone, from the world's state, goes the furthest (the code it
    /// executes, its events, its gas). The calls of a function but the one
    /// without arguments become those of the calls tried that execute the
    /// most of its code between them.
    void learn(BytesView code, std::vector<PlannedCall>& calls);
    /// The shape of a function's answers, given.
    void answer(std::uint32_t selector, AnswerShape shape) { shapes_[selector] = shape; }
    const std::unordered_map<std::uint32_t, AnswerShape>& shapes() const noexcept { return shapes_; }

    /// The calldata of a function's call: its selector, the arguments.
    Bytes encode(std::uint32_t selector, const Word& caller, const std::vector<Argument>& arguments) const;

    /// The world of everything but the calls' answers (the calls' generator's).
    const SeededWorld& seeded() const noexcept { return seeded_; }

    Word storage(const Word& account, const Word& slot) const override
    {
        return fresh_ ? Word{0} : seeded_.storage(account, slot);
    }
    Word balance(const Word& account) const override { return seeded_.balance(account); }
    std::uint64_t nonce(const Word& account) const override { return seeded_.nonce(account); }
    Bytes code(const Word& account) const override { return seeded_.code(account); }
    Word block_hash(const Word& number) const override { return seeded_.block_hash(number); }
    BlockContext block() const override { return seeded_.block(); }
    CallResult call(CallKind kind, const Word& target, const Word& value, BytesView input) const override;
    CallResult create(CreateKind kind, const Word& address, const Word& value, BytesView init_code) const override
    {
        return seeded_.create(kind, address, value, init_code);
    }

private:
    class Learner;

    /// The i-th word of a value drawn from r, for the function `selector`.
    Word word(AbiWord value, const Word& r, unsigned i, std::uint32_t selector) const;
    void append_bytes(Bytes& out, unsigned count, const Word& r, unsigned i) const;

    SeededWorld seeded_;
    bool fresh_;
    std::unordered_map<std::uint32_t, AnswerShape> shapes_;
    unsigned failing_ = 20;  // one call in so many fails (0: none does)
};
}  // namespace validate
