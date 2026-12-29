// The objects a function keeps in memory, as the text's variables (lot 10,
// round 12; internal): the arrays and the structs whose place a variable
// holds, told from the accesses the ast makes through it.
//
// A notation, no more: the same bytes of memory whatever is there, defined
// by the word x that says where the object is -
//
//     x.length    mem[x]
//     x[k]        mem[x + 32 * k + 32]
//     x.field_N   the bits of mem[x + 32 * (N / 256)] from bit N % 256 on
//                 (the storage's own: `stor5[key].field_256`)
//     x[all]      mem[x + 32 len mem[x]] (a param's own: `_data[all]`)
//     x.data[a len n]
//                 mem[x + 32 + a len n]: n of the bytes after its length, from
//                 the one a past them on; x.data[a] the word there (the call's
//                 data's own: `call.data[a len n]`)
//     x[k len n]  mem[x + 32 * k + 32 len 32 * n]: n elements of an array from
//                 the k-th on (the storage's own: `stor5[0 len stor5.length]`)
//
// under uintM( or address( where fewer bits are read than the place has, the
// low ones. x is a variable, a param of an internal function,
// a word of memory - `mem[576]`, or such a place itself: `_5.field_256[idx]`
// -, or, of an array, the constant place it is at: `mem128[idx]`. The text's
// parser reads these forms back as those bytes (validate/text_*), so where
// they print is a matter of what they say to a reader, and what they say is
// told from the function's own accesses only:
//
//  - an array: x's word is its length - an index the function compares with
//    it (or with what it was set to), an element at a number the code goes on
//    below it only (`if 0 >= mem[x]: revert`, mem[x] read for nothing else),
//    a loop's pointer that walks as many words (`s = x + 32`, `s = s + 32`),
//    32 * mem[x] bytes at x + 32 as one range, or as many left before the
//    free memory's place. Or, no such word (its write is gone, where nothing
//    reads it): 32 bytes at x + 32 * i + 32, i a variable, and none at
//    x + 32 * i - of a constant x, i tested against a count and no line that has
//    the word at x. As many words set together as such an i is tested against
//    say that count is its length. Then its words at constant offsets are
//    elements too - up to its end, where it is known: past it is the next
//    object's word. Its words read or set together, a whole number of them, are
//    a range of it where its length is a word the function shows (of an array
//    known by its index alone: the range stays memory).
//  - bytes: a range of mem[x] bytes at x + 32 (or the literal of that length
//    written there), or mem[x] set to a distance from x, or the free memory's
//    place put mem[x] bytes after the first word, or mem[x] a number, that of
//    the bytes up to the next place kept, words written and never read. Or
//    mem[x] compared with the bytes of as many words as are read past it at
//    most: the length of data the function decodes, `require mem[x] >= 96`. Or,
//    of a constant x whose word no line has, as many set or read together as an
//    index of one of them is tested against, a number (`mem128.data[idx len 1]`:
//    those that are no whole word, no more). Its
//    length word, all of them where they are read as mem[x + 32 len mem[x]],
//    and those at a number, or one a loop's variable counts, past its length: up
//    to where they end, where that is known.
//  - a struct: words at constant offsets of x, two or more; one of them read,
//    or x itself kept in memory or in another variable, or exactly their room
//    left before the next place kept. Or one past the first, where x is a word
//    of memory, or was set to one. Not a buffer (its first word a call's
//    selector: no length either), nor what is next to it: from
//    the first place a range, a word across two words, a write of fewer bytes,
//    an access at a computed distance starts at, or the code keeps as another
//    object's (the free memory after an allocation) or checks to be no number
//    too big for a place (before the allocation), there are no members.
//    (Two members read together are a range too: of words, past the first,
//    that the function writes one by one.)
//
// What one name of an object shows holds for its others: a variable set to
// it, one read from the place another was written to. A loop's variable is one
// of its loop's: another loop has the name for something else (LoopNames).
//
// One place holds one thing after another: a call's data in one arm, a struct
// in the other, a string past them. Each is told from the accesses that may see
// it alone (Contents), and a line says an object only where all it may see are
// of its kind: where one arm left a buffer, memory stays memory.
//
// Anything else is mem[...].
#pragma once

#include <algorithm>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/base.hpp"
#include "core/contract.hpp"
#include "core/evmint.hpp"
#include "core/value.hpp"

namespace pan {
struct SafeMathTable;  // analysis/safemath.hpp (lot 8)
}

namespace pan::output::detail {

// A term of an index: k times the product of fs - or, `masked` a
// MASK_SHL(size, off, shl, v), off + shl = 5 + s: k = 2^s times the bits of v
// it takes
struct IndexTerm {
    EvmInt k;
    std::span<const Value> fs;
    Value masked;
};

// t as some bits of a value times a power of two, 2^this: MASK_SHL(size, off,
// shl, v) - `size` bits of v from off on, moved to off + shl - where they move;
// -1 for another value. (Bits left where they are are no index: ceil32(x),
// floor32(x) are x to the next, the last word)
i64 scaled_bits(Value t) noexcept;

// What no length is: a number no memory has room for (a selector and zeroes),
// an address, a hash, a truth value, a list of bytes. Written where a length
// is - the memory was an event's or a call's data before it was the object's -
// it stays memory: `mem[_5] = 0xa9059cbb...`, `mem[_5] = caller`
bool no_length(Value v) noexcept;

// An access of memory as a place of an object
struct MemoryPlace {
    enum class Kind : u8 { length, element, member };
    Kind kind = Kind::length;
    Value base;                    // the word that says where its object is; NIL: `at`
    i64 at = 0;                    // (an array's constant place)
    i64 n = 0;                     // element: the index's constant; member: the bit it starts at
    std::vector<IndexTerm> terms;  // element: the rest of the index
    i64 bits = 256;                // the bits accessed, from the place's lowest
    i64 width = 256;               // those the place has
};

// Some of an array's words, one after the other: from the first one's index on,
// how many
struct MemoryWords {
    Value base;                         // NIL: `at`
    i64 at = 0;                         // (its constant place)
    i64 from = 0, count = 0;            // each a number and the rest of its sum
    std::vector<IndexTerm> from_terms, count_terms;
};

// Some of the bytes of an object that is bytes: from how many after its length
// on - a number, and a loop's variable
struct MemoryBytes {
    Value base;   // NIL: `at`
    i64 from = 0;
    Value index;  // (NIL: none)
    i64 at = 0;   // (its constant place)
};

// Which loop's a loop's variable is, where a walk of an ast's lines is: loops
// share their variables' names, one after the other. In a loop, its own; past
// it, those of the last one that had the name, still - each at its last value:
// a pointer that moved is a place then. The loops by their ids.
class LoopNames {
public:
    void enter(Value loop);  // a WHILE (its starts are read before it)
    void leave();            // the one entered last
    // the loop the name is of: an even number in it, the next one past it, 0
    // for none yet
    u32 of(Value name) const noexcept;
    u32 inside(Value name) const noexcept;  // (0 past it)
    // the same loops, none entered
    LoopNames restarted() const;

private:
    struct Open {
        u32 id;
        std::vector<std::pair<u64, u32>> before;  // its variables, the loops their names were of
    };
    std::unordered_map<u64, u32> ids_;  // the loops', by the word of theirs
    std::unordered_map<u64, u32> now_;  // by the name
    std::vector<Open> open_;
};

struct Contents;  // (objects.cpp)

class MemoryObjects {
public:
    MemoryObjects() = default;
    // of a function's ast (no value made: functions print on threads); math:
    // the contract's checked operations, null for none
    MemoryObjects(Value ast, const FunctionInfo* fn, const SafeMathTable* math = nullptr);

    // The len bytes of memory at `at` + k as a place of an object, nullopt: raw.
    std::optional<MemoryPlace> place(Value at, i64 k, Value len) const;
    // The len bytes of memory at `at` as whole words of an array whose length is
    // the word before its first one, two of them or as many as a sum says;
    // nullopt: raw.
    std::optional<MemoryWords> words(Value at, Value len) const;
    // the word x says where bytes are: their length, then as many bytes
    bool is_bytes(Value x) const;
    // The len bytes of memory at `at` + k as bytes of such an object; nullopt: raw.
    std::optional<MemoryBytes> data(Value at, i64 k, Value len) const;
    // some line may see an object where the word x says
    bool holds(Value x) const
    {
        return std::ranges::any_of(objects_, [&](const auto& o) { return o.first.raw == x.raw(); });
    }
    // the word at `at` is past the end of the array it is told from: another
    // object's (no loop's variable's array)
    bool is_past(Value at) const { return past_.contains(at.raw()); }
    // The line printed from here on, the one before it: what the line may see
    // at a variable's place is its own (an IF's, a WHILE's: what they test, and
    // set; not their lines)
    Value at_line(Value line) const { return std::exchange(line_, line); }
    // The lines printed are a loop's from here on, up to the matching leave
    // (each function has its own: one thread prints it)
    void enter(Value loop) const { now_.enter(loop); }
    void leave() const { now_.leave(); }

    // a word, and which loop's it is where it is said: a loop's variable, a
    // word of memory at a place it holds; 0 for another's. And what is there of
    // what that place holds one after another; 0 where it is one thing, always
    struct Word {
        u64 raw;
        u32 loop;
        u32 content = 0;
        bool operator==(const Word&) const = default;
    };
    struct WordHash {
        usize operator()(const Word& w) const noexcept
        {
            const u64 h = (w.raw ^ (u64(w.loop) << 40)) * 0x9e3779b97f4a7c15u;
            return usize((h ^ (h >> 31) ^ w.content) * 0x9e3779b97f4a7c15u >> 7);
        }
    };

private:
    // (words: an array no line shows the length of; buffer: bytes, likewise)
    enum class Kind : u8 { array, bytes, record, words, buffer };
    struct Object {
        Kind kind;
        i64 limit = 0;  // no member, no element at a number, no byte from this offset on;
                        // of an object at a constant place, its words, its
                        // bytes, where its length is one number (0: not known)
    };
    // the array at a constant place whose element is at `word` with an index 0:
    // its first one, one a few further, or the one before
    std::optional<i64> array_before(i64 word) const;
    // what the line may see at the constant place; null: no object
    const Object* object_at(i64 at, u32& set) const;
    // ... the array there
    const Object* array_at(i64 at, u32& set) const;
    std::optional<MemoryBytes> buffer(Value at, i64 k, i64 n) const;

    std::unordered_map<Word, Object, WordHash> objects_;  // by the base
    std::unordered_set<Word, WordHash> raw_;              // the addresses past an array's end
    std::unordered_set<u64> past_;                        // ... of no loop's variable's array
    std::shared_ptr<const Contents> contents_;            // null: each place holds one thing
    mutable Value line_;                                  // the line the printer is at
    std::vector<i64> constants_;                          // the constant places where an array is (sorted)
    std::vector<i64> constant_bytes_;                     // ... where bytes are
    std::vector<i64> buffers_;                            // ... whose length no line shows
    std::unordered_set<Word, WordHash> by_index_;         // the addresses of one of these by an index
    mutable LoopNames now_;                               // where the printer is
    bool internal_ = false;                               // an internal function: its params are words
};

}  // namespace pan::output::detail
