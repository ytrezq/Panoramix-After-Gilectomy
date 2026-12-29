// The memory model (lot 4; python core/memloc.py, asm memloc.s and
// widths.s; ir.md 4.2): the widths of bytes expressions, memory ranges and
// how they meet, the slices of what a write wrote, a read assembled from
// the writes before it, and the splits of a write of fields (a SETMEM of
// several fields, a STORE of a slot's packed fields).
//
// Bytes expressions (ir.md 4.2; exec/machine.hpp is the definition): None
// (no bytes), a BYTES node (its bytes), SIZED(n, v) (v's low n bytes
// big-endian - a word -, or v's bytes resized to n: zeroes before them, or
// their last n), DATA(e...) (the concatenation; an ARR element is
// ABI-encoded), MEM(RANGE(p, n)), CALLDATA_BYTES(p, n), CODE_BYTES(p, n),
// RETURNDATA_BYTES(id, p, n), EXTCODE_BYTES(a, RANGE(p, n)) (zero padded
// past their source's end), ARR, SBYTES, SALL. Every byte element carries
// its width: a word is never a byte element without its SIZED (a width is
// never guessed from a mask's shape - the algebra's normal forms keep only
// the word's value). A SETMEM(RANGE(p, n), v) writes v's low n bytes when v
// is a word, v's bytes when it is bytes (exactly n of them).
//
// Ranges: RANGE(start, len), in bytes, of memory. Two ranges are compared
// as integers: the bytes [start, start + len). The comparisons of addresses
// and sizes are lot 3's with alg::Top::Memory (python MEMORY_TOP: the words
// an address or a size is made of are below 2^64 - no execution pays the
// gas for more memory - but what the contract is given unchecked), under
// the path facts when given. A range of length 0 has no bytes: it meets
// nothing, whatever its start. Every answer is a Tri: True / False only
// when it holds for every value of what the ranges are made of; Tri::None
// otherwise - a "may": what may be written is never read as known.
//
// Validity of a value at another point: a write's value (and its range) is
// evaluated where the write is; read later, it stands for the bytes
// written only if nothing between changed what it reads. MemState and fill
// check the memory (the writes they are given: none may change the memory
// a kept value or range reads, msize never kept); the rest of the state
// (storage, calls, variables set again: lot 7's effect summaries) is the
// caller's: forget_flags / forget_name / clear where the trace changes it.
// A read replaced by what it reads no longer touches that memory: where the
// trace reads msize (MSIZE, the _msize variable), what a run touches is
// observable - don't replace reads there (the corpus check skips them).
//
// Caps: constant byte strings made here (slices of BYTES nodes, of long
// constants) at most 2^24 bytes (MemoryLimit past it, the asm's); zeroes of
// fresh memory known at most limits::MAX_ZEROES_SIZE bytes at once.
#pragma once

#include <algorithm>
#include <functional>
#include <memory_resource>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "core/base.hpp"
#include "core/ops.hpp"
#include "core/smallvec.hpp"  // SmallVec, Tri
#include "core/value.hpp"
#include "mem/why.hpp"

namespace pan::alg {
class Facts;  // algebra/facts.hpp
}

namespace pan::mem {

// (temporary) the strings of the storage known in memory
// (r12) a string of the storage copied to memory is known as its bytes
// (MemState::string_bytes). Off: its texts are still to be read.
inline constexpr bool kStorageStrings = false;

// ---- bytes expressions and their widths ------------------------------------------

// v is a bytes expression: an op of Sort::Bytes (SIZED DATA ARR MEM
// CALLDATA_BYTES CODE_BYTES EXTCODE_BYTES RETURNDATA_BYTES WORDS WORDWISE SBYTES
// SALL), a
// BYTES node, None. (A word - anything else - is not: it needs a SIZED.)
bool is_bytes(Value v) noexcept;

// The bytes b is (python width_of, in bytes): SIZED(n, _) n, DATA the sum of
// its elements', MEM / ..._BYTES their length, a BYTES node its size, None 0,
// an int past 2^256 its minimal big-endian bytes (a long constant); an int
// Value or an expression (alg::add of the parts). nullopt when not known:
// ARR (its ABI encoding goes in two places of a DATA), SBYTES, SALL, a DATA
// of one of them, and a word (not bytes: its width is where it's written).
std::optional<Value> width_of(Value b);
// width_of when it is a small int >= 0
std::optional<u64> width_u64(Value b);

// v as n bytes (n an int or an expression >= 0), what a SETMEM of n bytes
// writes and what SIZED(n, v) is (python with_width / resize_bytes): v
// itself when it is bytes of n bytes for sure; nested SIZED folded
// (SIZED(n, SIZED(m, x)) is SIZED(n, x) when that's the same bytes: n <= m,
// or m >= 32 for a word x; else x's low m bytes masked); a DATA of known
// widths resized by its parts (zeroes before, or its last n bytes, cut
// where they fall: slice); else SIZED(n, v).
Value sized(Value n, Value v);
inline Value sized(i64 n, Value v) { return sized(Value::small(n), v); }
// (the brief's name, python's argument order)
inline Value with_width(Value v, Value n) { return sized(n, v); }
// b (bytes) as n bytes without a SIZED of bytes of another width (python
// resize_bytes): b when it is n bytes, zeroes then b, or b's last n bytes
// cut where they fall; nullopt when they can't be cut there (b's width or n
// not known ints, a cut that isn't decided)
std::optional<Value> resize_bytes(Value b, Value n);

// new_elem, worth what old_elem is (a rewrite of a byte element), as wide
// as old_elem is (python keep_width): new_elem when it is bytes (it says its
// width); a word new_elem as SIZED(width of old_elem, new_elem) - or, where
// old_elem is a word itself, which has the width of the place it is in, in
// that place as it was. old_elem itself when new_elem can't be made that wide
// (bytes of no known width, and new_elem a word).
Value keep_width(Value old_elem, Value new_elem);
// new_exp, old_exp with its operands rewritten (the same op and operand
// count), its byte operands as wide as they were (python keep_widths:
// keep_width on each byte_operands position that changed) and a SETMEM's
// value as many bytes as its range (sized when it is bytes of another
// width); new_exp itself when nothing needs it
Value keep_widths(Value old_exp, Value new_exp);

// The width a word element would be printed with if its SIZED were left
// out (python sizeof, for the printer's fix_widths - lot 10 - and the
// reparsed text's interpreter): MASK_SHL(size, off, shl, _) with concrete
// fields (size + off + shl) / 8, STORAGE(size, ...) / ST(size, ...) size / 8,
// an int past 2^256 its bytes, any other word 32. nullopt when that isn't a
// whole number of bytes in (0, 32] (a bytes expression: nullopt too).
// Display only: never a width for the IR.
std::optional<u32> implicit_width(Value word) noexcept;
// An element as python printed it (prettify's fix_widths, inverted): a
// SIZED(n, v) of a word whose implicit_width is n is v; anything else as it
// is. Display only.
Value bare_element(Value elem) noexcept;

// The concatenation of parts as one bytes expression (python data_elements
// and simplify's data rules): nested DATA flattened, parts of no bytes
// dropped (SIZED(0, _), MEM of length 0, None...), contiguous parts merged
// (MEM(RANGE(a, n)) MEM(RANGE(a + n, m)) is MEM(RANGE(a, n + m)), the same
// for CALLDATA_BYTES CODE_BYTES RETURNDATA_BYTES EXTCODE_BYTES; adjacent
// bytes of one word, SIZED(k, mask(8k, 8j, -8j, x)) SIZED(j, mask(8j, 0, 0,
// x)), are SIZED(k + j, mask(8(k + j), 0, 0, x)); adjacent constants of 32
// bytes at most together one SIZED constant, zeroes of any length one
// SIZED(n, 0), BYTES nodes one). A DATA with an ARR in it stays one part (its
// ABI offsets count from its own start). One part: that part; none: DATA().
Value concat(std::span<const Value> parts);

// A bytes expression of 32 bytes at most as the word it is read as (its
// big-endian number; python's reads of mem as words): SIZED(n, x) of a
// word x: x's low n bytes (alg::mask; x when n >= 32); DATA of known
// widths: the OR of its parts moved to their places; MEM / RETURNDATA_BYTES
// / CODE_BYTES / EXTCODE_BYTES of 32 bytes at most: itself (a word read);
// CALLDATA_BYTES(p, n): CALLDATALOAD(p) masked to its first n bytes; a
// BYTES node: its int. nullopt when its width isn't a known int <= 32 or a
// part can't be a word (ARR, SALL...).
std::optional<Value> as_word(Value b);

// (r12) How many characters a word of text has - a constant whose bytes are
// printable ASCII, `least` of them or more, then zeroes to its end or none -:
// what a message padded to its word is, not a number. 0: it is no such word.
// (Eight: fewer are a number's bytes as often, unless its length says so.)
u32 text_word(Value b, u32 least = 8) noexcept;

// A mask of whole bytes of a memory read as the read of those bytes (python
// simplify's mask of mem, apply_mask_to_range): MASK_SHL(8k, 8j, shl,
// MEM(RANGE(p, n))) (n a known int <= 32, j + k <= n) is MEM(RANGE(p + n -
// j - k, k)) as a word, moved left by 8j + shl (alg::mask); nullopt when the
// word isn't that.
std::optional<Value> narrow_mem_mask(Value word);

// The bytes [lo, hi) of the bytes expression b (0 <= lo <= hi <= width:
// the caller's; lo, hi ints or expressions) as a bytes expression of hi - lo
// bytes (python slice_exp): SIZED(n, x) of a word x: its bytes there as
// SIZED(hi - lo, alg::mask(...)) (n, lo, hi known ints); MEM / CALLDATA_BYTES
// / CODE_BYTES / RETURNDATA_BYTES / EXTCODE_BYTES: the same source moved
// (any lo, hi); DATA: the parts there (cut where decided); a BYTES node or a
// long constant: the bytes (known lo, hi). b itself for all of it (lo = 0,
// hi = its width). nullopt when it can't be said (ARR, SALL, SBYTES but all
// of them; a cut that isn't decided).
std::optional<Value> slice(Value b, Value lo, Value hi, const alg::Facts* facts = nullptr);

// ---- the words of a byte string, each read as a value (r12) ----
//
// WORDS(kind, n, b): the words of b - a whole number of them: its width a
// multiple of 32 bytes - each read as a value of n bits (WordKind, a small
// int): what an array of a type narrower than a word is once each of its
// elements is cleaned, `address[](mem[p len 32 * n])`. A loop that copies words
// through such a read is a write of it (loops/rewrite.cpp).
enum class WordKind : u8 {
    Low = 0,     // its low n bits: MASK_SHL(n, 0, 0, w) (an address, a uintN)
    Signed = 1,  // the same, sign-extended (an intN)
    High = 2,    // its high n bits where they are: MASK_SHL(n, 256 - n, 0, w) (a bytesN)
    Truth = 3,   // whether it isn't 0: BOOL(w) (n is 1)
    Same = 4,    // the number n, whatever w: b zeroes, as many words as they say
    // not one word's: as many numbers of n bits as b has words, packed in the
    // first of them - 256 / n in each, the low bits first, as a contract keeps
    // an array of a type narrower than half a word -: the value i is the n bits
    // of the word i / (256 / n) from n (i % (256 / n)) on
    Packed = 5,
};
// the word w so read
Value clean_word(WordKind kind, i64 bits, Value w);
// A word as another word so read: MASK_SHL(n, 0, 0, w)... (n whole bytes,
// below a word); a field STORAGE(n, 0, slot) of a slot's word; the m < 32
// bytes at p as the number they are, the low bytes of the word that ends
// with them, where that word doesn't start below 0 (facts: p at least 32 -
// m), or - where more memory may be read than v does (wider: nothing reads
// msize) - moved to the top of a word, the high bytes of the word at p.
// nullopt: none.
struct CleanWord {
    WordKind kind;
    i64 bits;
    Value word;
};
std::optional<CleanWord> as_clean_word(Value v, const alg::Facts* facts = nullptr, bool wider = false);
// WORDS(kind, bits, b) in its normal form: a DATA's parts of whole words
// each so read, one word that word cleaned, zeroes zeroes, the words of a
// WORDS of the same kind once.
Value words(WordKind kind, i64 bits, Value b);

// WORDWISE(b, d, way) (r12): b a range of memory, its words maybe each read as
// a value (a MEM, WORDS around it): what a copy of b to d word by word leaves
// at d, each word read once those before it are written (way 1: the first word
// first; -1: the last) - b's bytes, but where the two ranges meet the wrong way
// (then words the copy wrote). The value of a SETMEM at d alone, in the final
// text: a copy loop whose ranges nothing tells apart (loops/rewrite.cpp),
// `mem[d len n] = mem[s len n]  # word by word`. Or b the words of the calldata or
// of a call's return data (CALLDATA_BYTES, RETURNDATA_BYTES) that lines read each
// at its own offset, q + 32 k mod 2^256: b's bytes unless one of these sums wraps
// (output/fold.cpp joined_writes).

// The operands of a line or an expression that are byte elements (python
// byte_elements): SHA3 and DATA all of them, ARR all but the first (its
// length), RETURN REVERT LOG0..4 the first (the data; None for none), CALL
// CALLCODE 4 and 5 (selector, params), DELEGATECALL STATICCALL 3 and 4,
// CREATE CREATE2 2 (the code), PRECOMPILED 3 (its input), REQUIRE 1 (the
// revert data). Not a SETMEM's value: it is as wide as its range. Empty for
// anything else; positions within v's operands only.
std::span<const u8> byte_operands(Value v) noexcept;

// ---- ranges ------------------------------------------------------------------------

// RANGE(start, len)
Value make_range(Value start, Value len);
// a RANGE(start, len) node
inline bool is_range(Value r) noexcept { return r.is(Op::RANGE, 2); }
// start + len (alg::add)
Value range_end(Value r);

// The ranges share a byte: True for sure, False never (one of them empty,
// or one ends before the other starts), None when it depends (python
// range_overlaps' "may overlap" is `!= Tri::False`).
Tri overlaps(Value r1, Value r2, const alg::Facts* facts = nullptr);
// a <= b, positions in memory: what these comparisons are made of (with the
// facts' floors, Top::Memory) - words that may be no place of a line's bytes, a
// floor, a bound: two that are a number apart may wrap between them
Tri at_most(Value a, Value b, const alg::Facts* facts = nullptr);
// A place v as a base and a number of bytes past it, 0 to 2^40: v itself the base
// where it has no such number. NIL base: it isn't steady (alg::steady).
struct Place {
    Value v, base;
    i64 at = 0;
};
Place place(Value v);
// What conditions say that may order two places: the variables, the leaves
// and the reads of what they bound below 2^62; the sides of the comparisons
// of two words; (r12) those of each sum, or multiple, they bound otherwise - the
// places made of them have its bounds (ranges.cpp fold_sums). (LISTs, by their raw
// words, the last one of LISTs; NIL: none.)
struct Known {
    Value capped, sides, sums;
};
Known known_of(const alg::Facts& conditions);
// Nothing orders a and b, where conditions hold that say no more than known:
// pos_le knows neither a <= b nor b <= a, nor that one of them is not. The
// words of two buffers, whatever the numbers of bytes: there is a word up to
// 2^64 in the one and one in the other that nothing bounds (alg::loose_terms).
bool unordered(const Place& a, const Place& b, std::span<const Known> known = {});
// Every byte of inner is a byte of outer (python range_contains): True for
// sure (inner empty, or within outer), False when a byte of inner is outside
// outer for sure, None when it depends.
Tri contains(Value outer, Value inner, const alg::Facts* facts = nullptr);
// What a write over `write` does to a read of `read`: True when it writes
// every byte of the read (it covers it), False when it writes none of them
// (disjoint; a read of no bytes), None when some or when it depends.
Tri overwrites(Value write, Value read, const alg::Facts* facts = nullptr);
// The parts of read the write may leave as they were (python
// memloc_overwrite): ranges whose bytes hold every byte of read the write
// doesn't overwrite for sure - the read itself when that isn't decided,
// nothing when it's covered, the part before and the part after the write
// when they're decided (those of no bytes left out).
SmallVec<Value, 2> survivors(Value read, Value write, const alg::Facts* facts = nullptr);

// ---- reads from the writes before them -------------------------------------------

// A write of memory: SETMEM(range, value) (value: a word, its low len bytes;
// bytes, len of them). range NIL: it may write anywhere; value NIL: what it
// writes there isn't known (a loop's writes, a summary's ranges).
struct MemWrite {
    Value range;
    Value value;
};
// a SETMEM line as a MemWrite; anything else {NIL, NIL}
MemWrite as_write(Value setmem_line);

// (r12) the index of the rows of a fact of MemState::place: an atom, in no trace
Value row_index();
bool reads_row_index(Value v);
// c * t as a number of rows of `by` bytes: NIL where it isn't one whatever t is
// (a field moved up, `32 * (x & 7)` as one mask: its low zero bits count)
Value in_rows(i64 c, Value t, i64 by);
// no byte of the first len of each row of `by` bytes from start on is one of
// [at, at + n): at is start plus a number of rows and r bytes, r at or past
// len and r + n at most by
bool beside_rows(Value start, i64 by, i64 len, Value at, i64 n, const alg::Facts* facts);

// What's known of the memory at a point of a trace, going forward (python
// replace_mem / splits_mem / _mem_use, as a state): pieces (range, value),
// each range's bytes being its value's - value a bytes expression of its
// range's length, evaluated at this point -, provably disjoint. A write cuts
// or drops the pieces it may change, drops those whose range or value
// reads memory it may change, then adds itself when its value and range
// can stand for its bytes later (no memory it changes read, no msize). A
// read (MEM(range) here) is assembled from the pieces it meets for sure
// (their slices) and MEM parts for the rest - MEM read where the read is is
// always right: an undecided piece only makes the answer less precise.
// fresh: the memory is zeroes where nothing was written (a call's start):
// what no write may have touched reads as zeroes (MAX_ZEROES_SIZE at once).
// Its containers are on the current context's budget.
class MemState {
public:
    struct Piece {
        Value range;  // RANGE(start, len)
        Value value;  // bytes, len of them (width_of): as sized(len, written value)
        // (r10) a read left in the trace may have read these bytes since
        // they were written (note_read): the write that made them stays for
        // it - one that writes them again is the one to go (holds)
        bool read = false;
        // (r12, a fact of place's) every byte of range is below this
        // position (NIL: none said): a write at or past it isn't there
        Value below = Value();
        // (r12, a fact of place's) not 0: range is rows of this many bytes,
        // value the first bytes of the row i, made of the index i
        // (row_index()), whatever row it is
        i64 stride = 0;
    };

    explicit MemState(bool fresh = false, const alg::Facts* facts = nullptr);
    // (copies on the same memory resource: the budget's)
    MemState(const MemState& o);
    MemState& operator=(const MemState& o) = default;
    MemState(MemState&& o) noexcept = default;
    MemState& operator=(MemState&& o) = default;

    // the path facts the comparisons use (may be null)
    void set_facts(const alg::Facts* facts) noexcept { facts_ = facts; }
    const alg::Facts* facts() const noexcept { return facts_; }
    // more facts that hold where the next writes are (null: none): a write
    // misses a piece at a place that isn't a constant - a word of a buffer -
    // where these say so (the conditions of the path: a length checked at
    // least 2 keeps the free pointer, past 64 * len + 192, off the word at
    // 32 * len + 192); the cuts of what it may meet, and the pieces at
    // constant places like the others (r12: a local kept in memory, the free
    // pointer's word) - decided with facts() alone
    void set_miss_facts(const alg::Facts* facts) noexcept { miss_facts_ = facts; }
    // (r12) What else holds of two places, a piece's and the next writes' -
    // asked for a pair those facts leave open (null: nothing): the tests of
    // the path, and that both accesses ran. The write misses the piece, or
    // leaves a part of it, where these say so.
    using PairFacts = std::function<alg::Facts(Value piece, Value write)>;
    void set_pair_facts(const PairFacts* facts) noexcept { pair_facts_ = facts; }

    // a SETMEM's write; range NIL: anywhere (everything forgotten, fresh
    // off); value NIL: unknown bytes there. A copy of memory (a MEM value,
    // a DATA's MEM parts) is first read from what's known (as the line
    // reads it, before it writes).
    void write(Value range, Value value);
    // (r10) A piece of that very range holds those very bytes: the write
    // `range := value` would change nothing - the range was written before
    // (a piece is what a write left), with what its value still reads the
    // same here (a piece whose value a line may have changed isn't kept).
    // read: whether a read left in the trace may have read them since
    // (note_read).
    bool holds(Value range, Value value, bool* read = nullptr) const;
    // (r10) A line left in the trace reads `range` here (NIL: it may read
    // anywhere): the pieces it may read are noted read.
    void note_read(Value range);
    void write(const MemWrite& w) { write(w.range, w.value); }
    // nothing known (fresh off)
    void clear() noexcept;
    // the pieces whose range or value has one of these content flags
    // (F_STORAGE before a store, F_STATE before a call...) forgotten
    void forget_flags(u8 content_flags);
    // the pieces whose range or value mentions this name (a variable set
    // again) forgotten
    void forget_name(Value name);
    // the word at the constant place a forgotten where `gone` says so of its value
    template <class F>
    void forget_word(u64 a, F&& gone) {
        std::erase_if(pieces_, [&](const Piece& p) {
            if (!p.range[0].is_small() || p.range[0].small_val() != i64(a) || p.range[1] != Value::small(32) || !gone(p.value))
                return false;
            if (why_on()) lost_.add(p.range, p.value, Value(), Loss::State);
            return true;
        });
    }
    // the pieces whose range or value `changed(x)` says may read what
    // changed forgotten (and fresh memory, if a range written may) - but a
    // piece whose range stays and whose bytes a name holds (an alias of a
    // read of that very range, no write since: the variable set to it) is
    // that name instead (mem[352] = stor63, `_81 = mem[352]`, stor63 written:
    // mem[352] still holds what _81 holds)
    template <class F>
    void forget_if(F&& changed) {
        forget_pieces(pieces_, changed);
        forget_pieces(placed_, changed);
        std::erase_if(aliases_, [&](const Alias& a) { return changed(a.value); });
        std::erase_if(slots_, [&](const Alias& a) { return changed(a.name) || changed(a.value); });
        std::erase_if(sums_, [&](const Alias& a) { return changed(a.name) || changed(a.value); });
        std::erase_if(same_, [&](const Same& x) { return changed(x.older) || changed(x.newer); });
        place_unknown([&](Value w) { return changed(w); });
    }

    // name holds here what value - a read of memory, MEM(range) - reads (a
    // SETVAR's: the variable was set to it, and nothing changed it since).
    // When a later write may change what a piece's range or value, or the
    // write's own, reads there, the read is taken as the name instead - the
    // same bytes, the write evaluating its range and value before it writes:
    // the free memory pointer read into _1 and written at (mem[mem[64]] =
    // x, which may overwrite mem[64]) is a piece at _1, which a read at _1
    // finds. Forgotten as a piece reading value would be (a write that may
    // change what it reads, the name or one value reads set again), at
    // most kMaxAliases at once (the oldest dropped). One name per read: a
    // second variable set to a read a name holds takes its place - and the
    // two are noted as names of one value (same_, r10).
    void alias(Value name, Value value);
    // (r12) name holds here what `read` reads - a slot, a field of one:
    // STORAGE(size, offset, slot); a SETVAR's, nothing stored there since. A
    // line that may store the slot anew leaves the memory made of it before
    // as it was: those pieces with the read as the variable (forget_pieces)
    // - `_6 = token` over a call, `approve`'s data encoded from `token` on
    // the way to it. At most kMaxSlots at once (the oldest dropped).
    void hold_slot(Value name, Value read);
    // e with the reads of the slots variables hold here, and of the fields
    // of what one holds, as those variables
    Value slots_held(Value e) const;
    // (r12) name is this sum here (a SETVAR's; memory no part of it), while
    // neither changes: the base of a buffer that prints too long to be written
    // out in each line that reads it stays in its variable, and what was
    // written at the free pointer before - the sum itself - lies where the
    // lines after read through the name: `mem[_5 + 36]` and `mem[ceil32(a) +
    // ceil32(b) + ceil32(c) + 676]`, one place. Two ranges undecided as they
    // are compare with such names as their sums. A sum with a word of memory at a
    // constant place is one too, while no write reaches the word: a merge variable
    // a number away from the free pointer on both paths - what is written at the one
    // leaves what lies past the other. At most kMaxSums at once (the oldest
    // dropped).
    void hold_sum(Value name, Value sum);
    // e with those names as their sums
    Value as_sums(Value e) const;
    // e with the reads the aliases name read as their names, the names of
    // one value (same_) as the newest of them
    Value as_names(Value e) const;
    // the name that holds here what `read` (a MEM(range)) reads, by an
    // alias: the same value; NIL when none
    Value name_of(Value read) const;
    // the read (a MEM(range)) a name holds here by an alias, the inverse of
    // name_of; NIL when none
    Value read_held(Value name) const;
    // f(name, read) for each of them
    template <class F>
    void each_alias(F&& f) const {
        for (const Alias& a : aliases_) f(a.name, a.value);
    }

    // MEM(range) here, from what's known: a bytes expression of range's
    // length (concat of slices of pieces, zeroes of fresh memory, MEM parts);
    // nullopt when nothing is known of it (it stays MEM(range))
    // (undecided: set when a piece that may meet the read couldn't be placed
    // in it; facts: the comparisons' facts instead of facts(), where they
    // hold - a read again with what the path says)
    // (r8) A range that reads a word a name holds here (an alias), or that
    // is made of such a name, is the same place written either way: where
    // the range as it is finds no piece, or leaves memory in what it reads,
    // it is read again with the words as their names, then with the names
    // as their words - `_575 = mem[64]`, then `mem[mem[64] len n] = x` kept
    // at mem[64] (the word has a floor: the write doesn't change it), read
    // at _575.
    std::optional<Value> read(Value range, bool* undecided = nullptr, const alg::Facts* facts = nullptr) const;
    // the same as a word (as_word; 32 bytes at most); nullopt when unknown
    // or not a word
    std::optional<Value> read_word(Value range, bool* undecided = nullptr, const alg::Facts* facts = nullptr) const;

    // (r12) The first n bytes of what the piece p holds as those of the string
    // at a slot k, n its length here - LENGTH(k), or a variable that holds it
    // (hold_slot) -: SALL(SR(k)), where p is the slot's word but its low byte
    // and n is below 32, the short form's bytes, or the words at keccak(k), n
    // of their bytes at least, and n is past 31, the long form's. That is what
    // SALL reads whatever word the slot has: the form it takes is by the length
    // decoded, not by the word's low bit (exec/machine.cpp, getter_bytes).
    // NIL: none of the two, or nothing says which.
    Value string_bytes(const Piece& p, Value n, const alg::Facts* f) const;

    // where two paths meet: the pieces both have (the same range and value),
    // and the constant bytes at constant places that pieces of both hold
    // alike (a piece one path cut: what's left of it); fresh when both are,
    // the written ranges of both
    // (path, r12: what holds where each path ends - this one's, or the
    // other's -, the tests it is past with the floors; asked only where they
    // may decide something: ended_by)
    void meet(const MemState& other, const std::function<const alg::Facts&(bool ours)>& path = {});

    // (r8) Where two paths meet, before meet: the words - 32 bytes at one
    // range, the same on both - each path holds with a value of its own,
    // neither reading memory (ours, theirs: the words) but (r12) words at
    // constant places. After meet nothing is known of them; a name each path
    // sets to its word holds them (put). (r12) Also those at a place a number past
    // where a word at a constant place points, `mem[64] - 96`, each path having
    // moved it its own way: the range past the join, whichever path came to it.
    // And those one path holds in parts.
    struct JoinWord {
        Value range, ours, theirs;
    };
    static constexpr usize kMaxJoinWords = 24;
    void join_words(const MemState& other, SmallVec<JoinWord, 8>& out) const;
    // After meet: the word at range (a join_words' range) is `name`'s here
    // - a piece as it is: each path's pieces were apart from the word's
    // own. Nothing when a piece holds that range already.
    void put(Value range, Value name);
    // (r12) what was known at p's place, known again: the bytes there are
    // those still (Forward::pointers_kept)
    void keep(const Piece& p);
    // (r12) The pieces said otherwise: here(x) is what x is here, by a test of
    // the path - min(32, return_data.size) is 32 where 32 or more were returned.
    // The same bytes at the same places: nothing is written, no other piece is
    // asked whether it meets them.
    template <class F>
    void restate(F&& here) {
        for (Piece& p : pieces_)
            if (const Value r = here(p.range), v = here(p.value); is_range(r)) {
                p.range = r;
                p.value = v;
            }
    }
    // (r12) After meet, a word at a constant place: the word at range is
    // `name`'s here, and what is known at a place the word gives - the
    // pieces both paths hold where it points plus the same constant (meet's
    // `moved`), a value that reads it - is written with the name.
    void name_word(Value range, Value name);

    // (r12) Memory holds `bytes` at `range` here, range placed by a variable
    // two paths gave places of their own (a buffer each path made, `p` set to
    // it; or 96, the empty bytes' word, on one of them): a fact beside the
    // pieces. True by itself, and no more: two such facts may be of the same
    // bytes of memory (both variables may be 96), and a fact's bytes those of
    // a piece - so what a read finds in the pieces is never asked of the
    // facts, nor left undecided by them; what they leave of a read is
    // (read_placed). What a line changes - a write that may be there, a
    // variable set, the storage... - drops or cuts a fact as it does a piece,
    // and where two paths meet a fact stays that both know, as a fact or by
    // their pieces.
    // below (NIL: none): a position every byte of range is below, as it is
    // here - the free pointer past a buffer each path allocated: what the
    // lines after write at it, or further, isn't there, though the variable
    // alone doesn't say how far past it that is.
    // stride (0: bytes as they are): bytes at the start of every row of
    // stride bytes of range, made of the row's index (row_index()) - what a
    // loop leaves of an array it fills (simplify/rows.hpp). A write beside
    // them in the rows (beside_rows) leaves them; any other that may be in
    // range ends them.
    void place(Value range, Value bytes, Value below = Value(), i64 stride = 0);
    std::span<const Piece> placed() const noexcept { return {placed_.data(), placed_.size()}; }
    // e with the reads that a name holds here (alias) as that name: one form
    // for one place (`mem[64] + 32` is `_1 + 32` where `_1 = mem[64]`)
    Value named(Value e) const { return as_names(e); }
    // (r12) e with each read of memory a name holds here (alias), each read of
    // a part of such a word, as that name - no other of its value's names
    // (word: e is read as a word)
    Value held_reads(Value e, bool word) const;
    // the bytes of range as the facts say (facts: the comparisons', facts()
    // when null): within one of them, or - more than a word's - one after the
    // other from its start; nullopt when they don't say all of them
    std::optional<Value> read_placed(Value range, const alg::Facts* facts = nullptr) const;

    std::span<const Piece> pieces() const noexcept { return {pieces_.data(), pieces_.size()}; }
    bool fresh() const noexcept { return fresh_; }

    // (r12) The low memory nothing wrote - the bytes at constant places below
    // `low` outside `spans`: zeroes (fresh) -, for a loop's head: what of it
    // holds at every iteration is a hypothesis a walk of the body checks
    // (simplify/mems.cpp verified_head). `spans`: sorted, disjoint, [lo, hi)
    struct LowZeroes {
        u64 low = 0;
        std::vector<std::pair<u64, u64>> spans;
        bool operator==(const LowZeroes&) const = default;
    };
    // what this state knows of it (low 0: nothing)
    LowZeroes low_zeroes() const;
    // this state knows it too (one that knows nothing fresh)
    void set_low_zeroes(const LowZeroes& z);
    // what the state knows, as words (a memo's key): the pieces, and what is
    // fresh
    void key(std::vector<u64>& out) const;

    // (why.hpp) what this state lost, while the report is on
    const LossLog& lost() const noexcept { return lost_; }
    // two paths that meet hold these bytes at range each its own way (other:
    // the other's; NIL: it knows nothing of them)
    void note_loss(Value range, Value value, Value other) {
        if (why_on()) lost_.add(range, value, other, other.nil() ? Loss::JoinPath : Loss::JoinValues);
    }

private:
    // fresh: what was written since the start - known places as sorted
    // disjoint spans, the others' ranges, each with a constant its start is
    // at least (`lo`, 0: none) as the facts where it was written say (at most
    // kMaxSymbolicWritten). A range that no longer says where that write was
    // - a variable it reads set again, memory it reads written over - or past
    // those leaves its constant: every such write started at or past low_
    // (r12). So the bytes at constant places below it that no span holds are
    // zeroes still, whatever became of the variables the buffers were placed
    // through: nothing writes the 32 bytes at 96 of a contract that allocates
    // from 128 on. (A write whose start nothing bounds: low_ is 0, nothing is
    // known fresh.)
    struct Span {
        u64 lo, hi;
    };
    struct Written {
        Value range;
        u64 lo;
    };
    static constexpr usize kMaxSymbolicWritten = 256;
    static constexpr u64 kNoLow = ~u64(0);
    void unfresh() noexcept;
    void note_written(Value range);
    void note_low(u64 lo) noexcept;
    u64 least_start(Value range) const;
    // the writes whose range `gone` says is no longer its place: their constants
    template <class F>
    void place_unknown(F&& gone) {
        if (written_.empty()) return;
        u64 lo = kNoLow;
        std::erase_if(written_, [&](const Written& w) {
            if (!gone(w.range)) return false;
            lo = std::min(lo, w.lo);
            return true;
        });
        note_low(lo);
    }
    bool untouched_since_start(Value gap) const;

    struct Alias {
        Value name, value;
    };
    static constexpr usize kMaxAliases = 16;
    static constexpr usize kMaxSlots = 8;
    static constexpr usize kMaxSums = 16;
    // (r8) the names alias was given (set to a read of memory nothing knew),
    // the newest kMaxReadNames of them - what read_as reads with the bytes
    // not known around it
    static constexpr usize kMaxReadNames = 32;
    // the name of an alias of the read of that very range (NIL: none)
    Value alias_of(Value range) const noexcept;
    // the bytes of range a name holds (as many as range has)
    static Value held(Value range, Value name);
    // (meet: the pairs of pieces at constant places compared at most)
    static constexpr usize kMaxMeetPairs = 4096;
    // (r12, meet: the pieces of a length that is no number asked of the
    // other path's state at most)
    static constexpr u32 kMaxAlike = 32;
    // (r10) Two names of one value: `newer` was set to a read `older` held
    // (alias: nothing had changed it since) - `_1 = mem[64]` ... `_2 =
    // mem[64]`. One value until either is set again, whatever is written at
    // the word meanwhile: what was placed through one and what is placed
    // through the other are compared as the newest (as_names), so that a
    // write through the word itself - `mem[mem[64]] = n`, compared as `_2` -
    // leaves the piece at `_1 + 68`, and a read at `_2 + 32` finds it. The
    // pieces stay as they were placed (where paths meet, both have them).
    struct Same {
        Value older, newer;
    };
    static constexpr usize kMaxSame = 8;
    // what mentions `from` mentions `to` (forget_name: a name of the same value)
    void replace(Value from, Value to);
    // e with the aliases' names read as the reads they hold
    Value as_reads(Value e) const;
    // read, of the range as it is
    std::optional<Value> read_as(Value range, bool* undecided, const alg::Facts* facts) const;

    // a piece past a write of range (what a piece or a value reads there
    // read as its name where an alias says one), appended to out: whole, what
    // is left of it for sure, nothing
    // (off: the piece is known apart from range; changes(e): whether the write may
    // change what e reads of the memory)
    template <class Changes>
    void survive(Piece p, Value range, Value also, Value value, bool names, bool off, const Changes& changes,
                 std::pmr::vector<Piece>& out);
    // the pieces of v whose range or value `changed` says may read what
    // changed gone, but one whose bytes a name holds: that name (r12: or
    // whose slots names hold: made of those)
    template <class F>
    void forget_pieces(std::pmr::vector<Piece>& v, F&& changed) {
        for (Piece& p : v)
            if (!changed(p.range) && changed(p.value)) {
                if (const Value n = alias_of(p.range); !n.nil() && !changed(n))
                    p.value = held(p.range, n);
                else if (const Value h = slots_held(p.value); h != p.value && !changed(h))
                    p.value = h;
            }
        if (why_on())
            for (const Piece& p : v)
                if (changed(p.range) || changed(p.value))
                    lost_.add(p.range, p.value, Value(), changed(p.range) ? Loss::Place : Loss::State);
        std::erase_if(v, [&](const Piece& p) { return changed(p.range) || changed(p.value); });
        for (Piece& p : v)
            if (!p.below.nil() && changed(p.below)) p.below = Value();
    }
    static constexpr usize kMaxPlaced = 48;  // (the facts at once: the oldest dropped)

    const alg::Facts* facts_ = nullptr;
    const alg::Facts* miss_facts_ = nullptr;
    const PairFacts* pair_facts_ = nullptr;
    bool fresh_ = false;
    // (r12) out[k]: piece k is apart from range as its buffer is - the pieces
    // at one base plus constants, a struct's fields, the words of a call's data:
    // the bytes from the first of them to the end of the last, asked at once
    // (asks: whether such a range is). A function that keeps what it wrote in
    // twenty buffers compares each write with twenty places, not two hundred.
    template <class Asks>
    void apart_buffers(const Asks& asks, SmallVec<u8, 64>& out) const;
    std::pmr::vector<Piece> pieces_;
    std::pmr::vector<Piece> placed_;
    std::pmr::vector<Span> spans_;
    std::pmr::vector<Written> written_;
    u64 low_ = kNoLow;
    std::pmr::vector<Alias> aliases_;
    std::pmr::vector<Alias> slots_;  // (hold_slot)
    std::pmr::vector<Alias> sums_;   // (hold_sum)
    std::pmr::vector<Same> same_;
    std::vector<Value> read_names_;
    LossLog lost_;
};

// MEM(read_range) after the writes, in order (the oldest first; nothing
// else writes memory between them and the read): MemState's read after
// them. nullopt: none of them is known to write any byte of it.
std::optional<Value> fill(Value read_range, std::span<const MemWrite> writes, const alg::Facts* facts = nullptr);

// ---- splits of a write of fields ---------------------------------------------------

// A field of a word: its bits [off, off + size), value the field moved to
// bit 0 (a word below 2^size); zeroes are fields of value 0.
struct Field {
    u32 size, off;
    Value value;
};
// The word as its fields, disjoint, by offset, covering [0, 256) (python
// split_or): the terms of an OR (or one term) that are masks (MASK_SHL with
// concrete fields; x * 2^k: x's bits moved up), constants (their
// byte-rounded span), anything else at bit 0 as many bits as it may have
// (a truth value 1, STORAGE(size, off >= 0, _) size, an address 160 by the
// ranges, a read of k bytes 8k), a sum (or a product) of multiples of 2^z, z a
// whole byte - its bits [z, 256), the terms moved down (that field's value is
// not below 2^size: a STORE keeps its low bits, a SETMEM's bytes are masked);
// zeroes between them. nullopt when it isn't such an OR (a term that may have
// any bit, terms whose bits overlap).
// A slot's word (slot: split_store's) also has as fields a constant's bytes
// over the bits of a mask, or-ed into them there (that field cut where the
// constant's bytes start and end); a word masked by a constant of several runs
// of ones, a field per run (the fields a write keeps around those it sets); no
// field wider than the bits its value may have - by the facts too: the tests of
// the path before the write (an enum below 3 moved to its byte).
std::optional<SmallVec<Field, 8>> split_word(Value word, bool slot = false, const alg::Facts* facts = nullptr);

// A SETMEM(RANGE(p, n), SIZED(n, v)) (n a known int <= 32) of an OR v made
// of fields (split_word; no msize read) as the SETMEMs of its whole bytes,
// one per run of bytes a field (or fields sharing a byte) is in, zeroes
// included, the lowest bytes first (python split_setmem): in an order where
// none reads memory one before it wrote (python in_order), else not split.
// {line} when it isn't split. (r12) fields: also a word of one field, the rest
// of it zeroes - `mem[p] = mem[p len 4] << 224`.
SmallVec<Value, 4> split_setmem(Value line, bool fields = false);

// A STORE(256, 0, slot, v) of a whole slot as the STOREs of its fields
// (python split_store): the field of a byte computed at runtime
// (byte_field_store); a mask of the slot itself (the bits outside it
// zeroed); an OR of fields, the bits the slot keeps not written, zeroes
// merged up to whole bytes (merge_zeros); in an order where none reads
// what one before it wrote. {line} when it isn't split: also (r12) the word of
// a short array of bytes, n of them at its top and 2 * n in its last byte.
// facts: what holds before the line (split_word's). apart: whether the first
// slot, read, can't be the second, written, though no number is between them (a
// mapping's element and a constant slot: simplify::storage_may_alias).
SmallVec<Value, 4> split_store(Value line, const alg::Facts* facts = nullptr, bool (*apart)(Value, Value) = nullptr);
// The compiler's store of a field at a byte computed at runtime (an element
// of a packed array: stor[idx] = v * 256^k | ~(mask * 256^k) & stor[idx]):
// STORE(size, 8 * k, idx, v) - and its clear (a pop, a delete: stor[idx] =
// ~(mask * 256^k) & stor[idx]) STORE(size, 8 * k, idx, 0); nullopt when the
// line isn't that.
std::optional<Value> byte_field_store(Value line);

}  // namespace pan::mem
