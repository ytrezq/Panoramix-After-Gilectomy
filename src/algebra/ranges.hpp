// Value ranges (python algebra.value_range and what rests on it: _linear,
// _term_range, _whole_term_range, set_variables, variants'
// FREE_MEMORY_POINTER; asm ranges.s), with the wrap of EVM sums explicit.
//
// range(v) is an interval [lo, hi] holding v's WORD (its EVM value, in
// [0, 2^256)) for every value of what v is made of - within the assumptions
// of `top` and the path facts given. Sound: a concrete evaluation of v
// (eval.hpp) on any values of its leaves allowed by them lies in it.
//
// Sums are where python was unsound: it read ADD as the integer, so x + 1 >
// x was "true" (wrong for x = 2^256 - 1). Here a sum is read as an integer
// E = c + sum(k_i * a_i) over atoms a_i, each in its own range (shared atoms
// counted once: (x + 1) - x is 1), E congruent to the word mod 2^256 - and
// the word is E - j * 2^256 only when E's interval lies within one window
// [j * 2^256, (j + 1) * 2^256): proven, else the word is anything in
// [0, 2^256 - 1]. The comparisons (compare.hpp) are decided on these: never
// x + 1 > x for free, x + 1 > x where x < 10 is known.
//
// Python's mask reading is kept, as a congruence: MASK_SHL(size, off, shl,
// y) with concrete fields, off <= 16, shl >= 0, y below 2^(off + size), is
// 2^shl * (y - d), d in [0, 2^off - 1] an atom of its own (the bits it
// clears, the same d for the same mask): so ceil32(x) - x is in [0, 31].
// Three readings (masks read, only those that clear nothing, none), each
// sound: what they all say.
//
// What the words are (Top):
//  - Top::Word: anything in [0, 2^256 - 1], less for the BOUNDED leaves
//    (calldatasize, returndatasize, codesize, msize, gas: below 2^64 in any
//    execution - gas pays for them), addresses (ADDRESS, CALLER, ORIGIN,
//    COINBASE, a create's address: 160 bits), the variables (set_variables),
//    the path facts. Sound for every execution: the only one the VM's path
//    pruning may use.
//  - Top::Memory (python MEMORY_TOP, memory_range): a word a memory address
//    or size is made of is below 2^64 - no execution pays the gas for more
//    memory - except what may not be one (a mask of -x) or what the contract
//    is given unchecked (calldata, a call's return data: a param added to a
//    pointer can wrap) unless small_words says it's small. An assumption of
//    the memory model (lot 4) for the executions that don't run out of gas.
//
// One question, one point of the trace: the expressions asked about and the
// facts given are read at the same point (a read of memory, storage, the
// balances... is the state there - comparing reads made before and after a
// write is the caller's business: Facts::forget). A variable's values are
// read where it is set (set_variables): its range is the union of theirs
// (without the facts when a value reads state), and a variable set to one
// value is that value in a sum only when the value reads no state
// (F_VOLATILE: tmp8 = mem[64] is no mem[64] once the free memory pointer
// has moved).
//
// Nothing is assumed of the word at 0x40 (python's variants.FREE_MEMORY_POINTER,
// mem[64] >= 0x60, is gone: docs/alloc-floor.md part 3); what the code wrote
// there is known through the path facts' floors (alg::floored).
//
// Ranges without facts are memoized per context and top (cleared with the
// context's caches: set_variables); with facts that
// bound something, a walk of its own (bounded: past a node budget what's
// left is the range without facts, which is sound).
#pragma once

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "algebra/linear.hpp"
#include "core/evmint.hpp"
#include "core/smallvec.hpp"  // Tri
#include "core/value.hpp"

namespace pan::alg {

class Facts;  // algebra/facts.hpp

// what the words an expression is made of may be (see above)
//  - Top::MemoryState: Top::Memory where the words of the contract's state (a
//    storage slot or a transient one, read whole) are no more below 2^64 than
//    the calldata's: a word that holds an array's length may be 2^256 - 1, and
//    32 * length + 160 then wraps to the place of a word of the first array.
//    The decisions of the memory model about aliasing (mem/memory.cpp) are
//    taken with it where the contract is decompiled with --exact-memory
//    (memory_top()), so a read is not carried past a write that may be at its
//    place by a wrapped position - unless the state word is small (a check
//    bounds it, nothing changes the state: simplify's small words). That is
//    the exact model - and the loss of the readable forms of the array copies
//    (`Array(len=stor.length, ...)`, the free pointer's folded
//    differences): the default keeps the assumption.
enum class Top : u8 { Word = 0, Memory = 1, MemoryState = 2 };

// the tops of the positions of memory
inline constexpr bool is_memory(Top t) noexcept { return t != Top::Word; }

// the top the memory model decides its positions with (mem/memory.cpp): Top::Memory, or
// Top::MemoryState where the contract is decompiled with --exact-memory
// (ContractShared::exact_memory of the thread's context)
Top memory_top() noexcept;
// whether the thread's context asks for the exact memory (memory_top() is MemoryState)
bool exact_memory() noexcept;

// an integer interval, lo <= hi (unbounded integers: a sum's may be past a
// word, or negative). An int_range's side past +-2^320 says nothing more:
// it is reported as +-2^600 (beyond any integer of a linear form).
struct Range {
    EvmInt lo, hi;

    static Range word();                                // [0, 2^256 - 1]
    static Range point(const EvmInt& x) { return Range{x, x}; }
    static Range bits(u32 n);                           // [0, 2^n - 1] (n <= 256)
    static Range of(EvmInt lo, EvmInt hi) { return Range{std::move(lo), std::move(hi)}; }

    bool is_point() const noexcept { return lo == hi; }
    // 0 <= lo and hi <= 2^256 - 1: a word's range
    bool is_word() const noexcept;
    bool contains(const EvmInt& x) const noexcept { return lo <= x && x <= hi; }
    bool contains(const Range& r) const noexcept { return lo <= r.lo && r.hi <= hi; }
    bool excludes_zero() const noexcept { return lo.sign() > 0 || hi.sign() < 0; }
    // the intersection; nullopt when they don't meet
    std::optional<Range> meet(const Range& o) const;
    // the smallest interval holding both
    Range hull(const Range& o) const;
    // the word an integer in this range is, when they're all in one window
    // [j * 2^256, (j + 1) * 2^256): the range moved by -j * 2^256; else
    // [0, 2^256 - 1]
    Range as_word() const;
    bool operator==(const Range&) const = default;
};

// the signs (-1, 0, 1) of the ends of an integer's range: what's sure of
// its sign (lo > 0: positive for every value; hi <= 0: never positive...)
struct SignRange {
    i8 lo, hi;
    bool pos() const noexcept { return lo > 0; }
    bool nonneg() const noexcept { return lo >= 0; }
    bool neg() const noexcept { return hi < 0; }
    bool nonpos() const noexcept { return hi <= 0; }
    bool zero() const noexcept { return lo == 0 && hi == 0; }
    bool nonzero() const noexcept { return lo > 0 || hi < 0; }
};

// a bound on an expression's word: x in [lo, hi] (lo, hi: int Values, words)
// - what a condition says (compare.hpp cond_bounds), what the facts keep
struct CondBound {
    Value x;
    Value lo, hi;
    Range range() const { return Range{EvmInt(lo), EvmInt(hi)}; }
};
using CondBounds = SmallVec<CondBound, 4>;

// the range of v's WORD for every value of what it's made of, within top's
// assumptions and what the facts say (python value_range, its sums made
// words). v: any word expression (an int, True/False, a leaf, a name, an
// EXPR); a non-word (a LIST, bytes) is [0, 2^256 - 1].
Range range(Value v, Top top = Top::Word, const Facts* facts = nullptr);
// python memory_range: range(v, Top::Memory)
inline Range memory_range(Value v, const Facts* facts = nullptr) { return range(v, Top::Memory, facts); }
// v's word read as a signed number (two's complement): its range, in
// [-2^255, 2^255 - 1]
Range signed_range(Value v, Top top = Top::Word, const Facts* facts = nullptr);
// the integer word(b) - word(a), in [-(2^256 - 1), 2^256 - 1]: its range,
// the atoms a and b share counted once (python value_range(sub_op(b, a)),
// the wrap explicit)
Range word_diff(Value a, Value b, Top top = Top::Word, const Facts* facts = nullptr);
SignRange diff_sign(Value a, Value b, Top top = Top::Word, const Facts* facts = nullptr);

// the INTEGER interval of a linear form's I = constant + sum(coeff_i *
// word(term_i)) (linear.hpp: not the word, which is I mod 2^256 - see
// Range::as_word): python's value_range of a sum, its masks read where the
// reading is that integer exactly
Range int_range(const Linear& l, Top top = Top::Word, const Facts* facts = nullptr);
// the integer of v's linear form (python value_range(v) as it was: a sum's
// integer, any other expression's word)
Range int_range(Value v, Top top = Top::Word, const Facts* facts = nullptr);
// the sign of I(b) - I(a), the integers of b's and a's linear forms (python
// lt_op's and le_op's difference)
SignRange int_diff_sign(Value a, Value b, Top top = Top::Word, const Facts* facts = nullptr);

// v < 2^n for every value: the n of range(v)'s top (python
// memloc.max_value_bits, with the ranges): 0 for 0, 256 when unknown
u32 range_bits(Value v, Top top = Top::Word, const Facts* facts = nullptr);
// python is_word: v's linear form, as an integer, is a word (its integer is
// its value: no wrap)
bool is_word(Value v, Top top = Top::Word, const Facts* facts = nullptr);
// python shift_sign: 1 if v's integer is a word (a shift left by it), -1 if
// minus it is (a shift right), 0 if v is 0, nullopt if not known which
std::optional<int> shift_sign(Value v);

// Several range questions under the same facts: the facts' bounds gathered
// once, one memo for all of them (the free functions above make one each).
// `about`: the expressions the questions will be about - only the facts'
// bounds on them and on what they're made of are gathered (the others say
// nothing there; a long path's facts cost nothing then); empty: all of them.
// On the thread's context; not to be kept past a change of the context's
// variables.
struct LooseTerms;  // (below)
class RangeQuery {
public:
    // (floored: the values asked about are read with the facts' floors in
    // place, facts.hpp floored() - each bound of the facts is one of what it
    // reads with them in place too: a variable below 2^64 is its floor plus
    // d_x, that sum below 2^64)
    explicit RangeQuery(const Facts* facts = nullptr, std::span<const Value> about = {}, bool floored = false);
    ~RangeQuery();
    RangeQuery(const RangeQuery&) = delete;
    RangeQuery& operator=(const RangeQuery&) = delete;

    Range range(Value v, Top top = Top::Word);
    Range signed_range(Value v, Top top = Top::Word);
    Range word_diff(Value a, Value b, Top top = Top::Word);
    SignRange diff_sign(Value a, Value b, Top top = Top::Word);
    Range int_range(Value v, Top top = Top::Word);
    Range int_range(const Linear& l, Top top = Top::Word);
    SignRange int_diff_sign(Value a, Value b, Top top = Top::Word);
    u32 range_bits(Value v, Top top = Top::Word);

    // decided by the ranges alone (compare.hpp adds the facts' conditions):
    // the EVM's comparisons of words
    Tri lt(Value a, Value b, Top top = Top::Word);
    Tri le(Value a, Value b, Top top = Top::Word);
    Tri eq(Value a, Value b, Top top = Top::Word);
    Tri slt(Value a, Value b, Top top = Top::Word);
    Tri sle(Value a, Value b, Top top = Top::Word);
    // v's word is not 0 (True), is 0 (False)
    Tri nonzero(Value v, Top top = Top::Word);
    // steady (below), of a sum or a term; loose_terms
    bool steady(Value v, Top top);
    std::vector<LooseTerms> loose_terms(Value a, Value b, Top top);

    struct Impl;

private:
    Impl* impl_;
};

// v and v plus any constant from 0 to 2^254 are integers below 2^256 whatever
// its variables are, in each way the ranges read v (its masks taken apart or
// not). Not a MIN or a MAX, which compares by its operands where it stands
// alone.
bool steady(Value v, Top top);

// How far b is from a, a and b steady (or 0): the integer b - a is at least lo and at
// most hi whatever their variables are, as the ranges read them (kAnyApart and past
// it: they say nothing). Neither a + k nor b + m wraps, k and m from 0 to 2^40: the
// second is that far from the first, m - k more. What le and lt say of two such
// places is this alone: asked once for the bases, not for each pair of places.
struct Apart {
    i64 lo = 0, hi = 0;
};
inline constexpr i64 kAnyApart = i64(1) << 62;
Apart apart(Value a, Value b, Top top);

// Why the ranges order no a + k and b + m, k and m from 0 to 2^40, a and b
// steady: for each way they read them (LooseTerms each), terms of b - a that may
// be anything up to 2^63 and over, some it adds (up), some it takes away
// (down) - words of memory, variables: the places of two buffers. Whatever
// k and m are, b - a may be below 0 and above. None where that isn't so.
//
// Nor do they with facts, as long as one term up and one down, of each
// way, have no bound below 2^62 by them: a comparison known between a
// word and another serves for no other pair of ends (compare.cpp:
// Decider::chain wants one of its sides), and a bound only for what it is of.
// (That no condition says of a place that it is past 2^62 is taken for
// granted: no such memory is ever reached.)
struct LooseTerms {
    SmallVec<Value, 4> up, down;
};
std::vector<LooseTerms> loose_terms(Value a, Value b, Top top);

// ---- what the ranges assume of a trace: the algebra context ------------------

// python set_variables(values, small): what each variable of the trace being
// simplified is set to, anywhere in it - (name, value) pairs, a name once per
// value: its range is the union of its values' (a cyclic one, whose values
// are made of it, a loop's counter, is a word) - and the words below 2^64
// wherever they're in a memory address or size (simplify.small_words). The
// context's caches are cleared (Context::clear_caches: whatever was decided
// under the old ones, every module's). set_variables({}, {}) forgets them.
void set_variables(std::span<const std::pair<Value, Value>> name_values, std::span<const Value> small);
void clear_variables();
// (r12) every value the trace sets the variable to is a hash
bool holds_hash(Value name);
// (r12) v is one of those small words
bool small_word(Value v) noexcept;
// (r12) more of them, found in the trace since (simplify.cpp look_again); and
// all of them, to have them back as they were where the form of the trace they
// were found in is given up (simplify.cpp unrolled). The context's caches are
// cleared, as by set_variables; add_small_words: false, and they aren't, when
// it had them all.
bool add_small_words(std::span<const Value> words);
std::vector<Value> small_words();
void set_small_words(std::span<const Value> words);

// (r12) What some calls return where they succeed: (the call's id, the bytes
// it returns then) - a call to a precompile whose output has one size
// (evm/precompiles.hpp fixed_output). The condition CALL_SUCCESS(id) then
// bounds RETURNDATASIZE(id) to that size (compare.hpp cond_bounds). The
// caller's for its run, before set_variables (which clears what was decided
// without them); an empty list forgets them.
void set_fixed_results(std::span<const std::pair<i64, i64>> sizes);
// the bytes the call id returns where it succeeds; -1 when not given
i64 fixed_result(i64 id);

// python unchecked(exp, values, small): v is made of a word the contract is
// given (CALLDATALOAD, CALLDATA_BYTES, RETURNDATA_BYTES, a PARAM) not in
// small, through computations (ADD ... MIN/MAX, DATA, SIZED) or variables
// set to such (the context's variables)
bool unchecked(Value v, bool state = false);

}  // namespace pan::alg
