// Path facts: what is known on a path of the VM (python vm.py's `known`:
// is_known, decided, forget, write_memory, read_memory, known_zeroes,
// upper_bound, known_bounds, bound, write_range; memloc.max_value_bits;
// asm vm.s, vmmem.s) - the conditions that hold there (one per JUMPI taken,
// with its polarity), what the path wrote in memory at known places,
// whether the memory is still of zeroes elsewhere (memory_fresh), whether no
// call was made yet (returndatasize_zero), the bit lengths of a few
// variables (var_bits: a snapshot of a small read).
//
// Persistent and cheap to copy: lists of cells in the context's arena, the
// newest first; a child path adds a fact in O(1) and shares the rest with
// its parent; a rewrite (forget, a memory write over known facts) rebuilds
// what is newer than the first fact it changes. Two lists: the floors
// (FactKind::Floor) apart from the rest - a walk of a trace takes the
// conditions a line leaves and the floors after it from two lists, at each
// line (simplify/floor.hpp floors_from): for nothing, so. The cells are
// hash-consed per context (a fact on a given list is
// one cell): two lists of the same facts in the same order made on it are
// the same cells - the memos keyed by the facts' identity see a list rebuilt
// the same as the same facts. Each condition is read once when added: its
// negation and the bound it puts on what it compares with a constant (x <
// 10: x in [0, 9]) are kept beside it, for is_known and the ranges
// (ranges.hpp: a Facts* narrows the range of every expression a fact
// bounds).
//
// (The API of lot 5's first src/vm/facts.hpp, which this replaces, kept.)
#pragma once

#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "algebra/ranges.hpp"
#include "core/base.hpp"
#include "core/evmint.hpp"
#include "core/smallvec.hpp"  // Tri
#include "core/value.hpp"

namespace pan::alg {

enum class FactKind : u8 {
    Cond,     // a: a condition known to hold (an expression, != 0); c: its negation (a cache)
    Mem,      // a: start, b: size (small ints), c: the value of those bytes (NIL: not known)
    Fresh,    // memory_fresh: the memory is of zeroes where no Mem fact says otherwise
    RdZero,   // returndatasize_zero: no call was made yet in this run
    VarBits,  // a: a variable, b: the bit length of its value (small int)
    // a: a constant address A (small int), b: an expression F of values
    // available here (never mem[A] itself) with word(mem[A]) >= word(F),
    // unsigned, F not wrapping: the free-memory floor of docs/alloc-floor.md
    // (simplify/floor.hpp keeps them; the comparisons under Top::Memory read
    // MEM(RANGE(A, 32)) as F + d, d >= 0). Or a: a variable (a TMP name,
    // var_floor_key), b: an F with word(a) >= word(F) - the floor of a
    // variable set to the word at A plus what it adds (_12 = mem[64]: the
    // pointer the code took before it moved the word on), read as F + d_a.
    // Or a: the read of a word at a place that isn't a constant
    // (place_floor_key: MEM(RANGE(P, 32)), P made of values that no write of
    // memory changes), b: an F with word(mem[P]) >= word(F), P and F read
    // here - a field of a struct that holds a pointer (mem[_61 + 128] = _68,
    // _68 an allocation's start), read as F + d_P
    Floor,
};

struct Fact {
    FactKind kind = FactKind::Cond;
    Value a, b, c;
    bool operator==(const Fact&) const = default;
};

// the reads a state change may change (python forget's names)
enum class Forget : u8 {
    Storage,   // an SSTORE: the facts mentioning storage reads (F_STORAGE)
    Tload,     // a TSTORE: those mentioning TLOAD
    Volatile,  // a call, a create, a loop's head: those mentioning any volatile read (F_VOLATILE)
};

// (r12) the index of the context's cells forgotten: the facts made from here
// on are new cells, their bounds computed anew (what a condition says
// depends on ranges.hpp's set_fixed_results). The lists already made stay.
void forget_fact_cells();

// what a memory fact keeps of a SETMEM's value: the word of a SIZED(n, v)
// (its low n bytes are what was written), anything else as it is
inline Value fact_value(Value v) { return v.is(Op::SIZED, 2) ? v[1] : v; }

// python vm.mask_value: alg::mask, the whole word left as it is
Value mask_value(Value v, i64 size, i64 off = 0, i64 shl = 0);

class Facts;

// v with every read of the word at a constant address A that the facts
// floor (FactKind::Floor: word(mem[A]) >= F) read as F + d_A, d_A >= 0 an
// atom of its own (a LOOP name no trace has): the question "for every value
// mem[A] may have" made "for every d_A >= 0" (docs/alloc-floor.md, Uses).
// For the decisions about positions only (Top::Memory: d_A is then a word of
// an address, below 2^64 as mem[A] is). v itself when nothing is floored.
Value floored(Value v, const Facts& facts);
// (r12) whether a floor is made of one other variable that has a floor and of
// what no floor says anything of: a link of a chain of allocations, which
// floored follows without counting it in its depth (kFreeHops of them at most)
bool link_floor(Value fl, const Facts& f);
inline constexpr int kFreeHops = 32;
// the atom d_A
Value floor_atom(u64 addr);
// a variable that may have a floor (FactKind::Floor keyed by it): a TMP, a
// loop variable or an internal function's parameter, of an id below 2^24 (its
// atom d_x: a LOOP name of its own)
bool var_floor_key(Value name) noexcept;
// the atom d_x of a variable's floor
Value var_floor_atom(Value name);
// the read of a word that may have a floor keyed by it (FactKind::Floor):
// MEM(RANGE(P, 32)) with P no small int and reading neither memory nor
// msize - a place no write of memory moves (a line that sets what P reads
// does: the floor goes there)
bool place_floor_key(Value read) noexcept;
// the atom d_P of a word at a place's floor (one per key, numbered by the
// context in the order it first floors them; NIL past 2^24 of them: the
// word read as it is)
Value place_floor_atom(Value read);
// the atoms floored() puts in: d_A, d_x, d_P
bool is_floor_atom(Value v) noexcept;
// (r12) The least values of the function a pass runs on (simplify/bounds.hpp):
// (key, least) - a variable (var_floor_key) or the read of a word of memory,
// and an expression of words nothing changes that its word is at least
// wherever the trace reads it. While they are installed (a pass' FloorScope,
// simplify/floor.hpp), the decisions about positions (Top::Memory) that are
// given facts - even none - and that those leave open are asked again with
// each such key read as its least value plus an atom of its own, some e >= 0
// (lowered): no line has to have made it a fact of the path. The list lives
// as long as it is installed (its caller's); nullptr: none.
// near: the same keys and others, by one another - what a pointer is at least
// by the ones taken before it, `_15 >= _12 + 256` -, each after those its value
// reads (least_le).
// exact: by its place in near, the key is that very sum (mod 2^256), not only
// at least it: read so on either side of a comparison - two places written by
// different variables compare by the words those are made of.
// turn: by its place in near, that is by variables a loop's body sets anew at
// each turn: it holds of words of one turn (WithoutTurns: the words are of two).
struct LeastTable {
    std::vector<std::pair<Value, Value>> values, near;
    std::vector<bool> exact, turn;
    u32 id = 0;  // (its number: two tables of one number hold the same)
};
const LeastTable* set_least_values(const LeastTable* table);  // (the one before)
bool least_values_on();
// (while one lives none is read: what is decided then is by the facts alone)
class WithoutLeastValues {
public:
    WithoutLeastValues();
    ~WithoutLeastValues();
    WithoutLeastValues(const WithoutLeastValues&) = delete;
    WithoutLeastValues& operator=(const WithoutLeastValues&) = delete;
};
// (while one lives a key that its table says by the variables of a loop's turn is
// said by the constants and the words given alone: for what compares the lines of
// two turns, a loop's reads with its writes of the turns before)
class WithoutTurns {
public:
    WithoutTurns();
    ~WithoutTurns();
    WithoutTurns(const WithoutTurns&) = delete;
    WithoutTurns& operator=(const WithoutTurns&) = delete;
};
u32 least_values_id();  // (0: none installed) - for what is remembered with them
// what the key is at least, by the ones set before it where one is said (else
// by the constants and the words given alone); NIL when nothing is said
Value near_value(Value key);
// by the constants and the words given alone (NIL: nothing is said)
Value least_value(Value key);
// v (a position) with the keys it reads as their least values plus their atoms
Value lowered(Value v);
// a <= b (strict: a < b), positions, by what the keys b reads are at least by
// one another: b with them read so is a and more
bool least_le(Value a, Value b, bool strict = false);
// the decisions about positions given these facts have floors or least
// values to read
bool floors_on(const Facts* facts);

// the bit length v's value has at most (python memloc.max_value_bits, by
// the ranges: the BOUNDED leaves below 2^64, the facts' bounds and var_bits)
u32 max_value_bits(Value v, const Facts* facts = nullptr);

class Facts {
public:
    Facts() = default;

    bool empty() const noexcept { return !head_ && !floors_; }
    u32 size() const noexcept;
    // the identity of the facts (the numbers of the newest cells of the two
    // lists; 0: none): the same identity, the same facts, the floors in the
    // same order and the others too (and the cells being hash-consed, a list
    // rebuilt with the facts it had has its identity) - a memo's key, until
    // the context compacts
    u64 identity() const noexcept { return (head_ ? u64(head_->id) << 32 : 0) | (floors_ ? floors_->id : 0); }

    // --- adding ---
    Facts with(const Fact& f) const;
    // cond holds (holds = true) or not (its negation: alg::iszero(cond))
    Facts with(Value cond, bool holds) const;
    Facts with_cond(Value cond) const { return with(Fact{FactKind::Cond, cond, {}, {}}); }
    Facts with_fresh() const { return with(Fact{FactKind::Fresh, {}, {}, {}}); }
    Facts with_rdzero() const { return with(Fact{FactKind::RdZero, {}, {}, {}}); }
    Facts with_var_bits(Value var, u32 bits) const {
        return with(Fact{FactKind::VarBits, var, Value::small(i64(bits)), {}});
    }
    // the floor of the word at the constant address A (any earlier floor of
    // A replaced); NIL floor: none
    Facts with_floor(u64 addr, Value floor) const;
    // the same keyed by a Value: a small int A, or a variable (var_floor_key)
    Facts with_floor(Value key, Value floor) const;
    // the floor of the word at A; NIL when none
    Value floor_of(u64 addr) const noexcept;
    Value floor_of(Value key) const noexcept;
    bool any_floor() const noexcept { return floors_ != nullptr; }
    // a floor of a word (at a constant address or at a place) / of a
    // variable among them
    bool any_word_floor() const noexcept;
    bool any_var_floor() const noexcept;
    // every fact a floor (and at least one)
    bool floors_only() const noexcept { return floors_ && !head_; }
    // the facts but the floors (those of A only, when given)
    Facts without_floors() const noexcept { return with_floors_of(Facts()); }
    Facts without_floor(u64 addr) const;
    Facts without_floor(Value key) const;
    // these facts, their floors those of o
    Facts with_floors_of(const Facts& o) const noexcept {
        Facts r = *this;
        r.floors_ = o.floors_;
        return r;
    }

    // --- reading ---
    bool contains(const Fact& f) const noexcept;
    bool has(FactKind k) const noexcept;
    bool fresh() const noexcept { return has(FactKind::Fresh); }
    bool rdzero() const noexcept { return has(FactKind::RdZero); }
    // f(const Fact&) newest first (python's reversed(known)), the floors
    // first; f returns false to stop
    template <class F>
    void each_newest_first(F&& f) const {
        for (const Cell* c : {floors_, head_})
            for (; c; c = c->next)
                if (!f(c->f)) return;
    }
    // the facts, oldest first (python's order), the floors last
    void to_vector(SmallVec<Fact, 32>& out) const;
    // (r12) The facts that may say something of the values `of`: those that
    // read a word one of them reads - a variable, a word of the calldata, of
    // memory... -, or a word such a fact reads, and so on. What the others say
    // is of other words: a comparison of these values finds with this list what
    // it finds with all of them - a shorter one, and the same one again
    // (identity) where the path learnt of other words only. The sizes of the
    // calldata and of the return data, which a check of any length reads, link
    // no two facts: only what `of` compares with one is read for it.
    Facts relevant_to(std::span<const Value> of) const;
    static Facts from(std::span<const Fact> oldest_first);

    // whether cond holds where the facts do: eval_bool(cond, this)
    // (compare.hpp) - the conditions, and the ranges they bound
    Tri is_known(Value cond) const;
    // the conditions alone, one at a time (python is_known: eval_bool(exp,
    // fact, symbolic=False) per fact, the newest first): cond or its
    // negation known, through BOOL / ISZERO / OR / AND, x < a known deciding
    // x < b (eval_bool's first step)
    Tri match(Value cond) const;
    // python decided: 0 where the facts say exp is false, 1 where true and
    // exp is a truth value (is_bool), else exp
    Value decided(Value exp) const;
    // what the conditions say of x's word (x compared with constants,
    // var_bits): the intersection of their bounds; nullopt when none
    std::optional<Range> bounds(Value x) const;
    // f(Value x, Value lo, Value hi) for every bound a condition puts on an
    // expression (compare.hpp cond_bounds) or var_bits on a variable ([0,
    // 2^bits - 1]); lo, hi: int Values; newest first
    template <class F>
    void each_bound(F&& f) const {
        if (!nbounds_) return;
        for (const Cell* c = head_; c; c = c->next)
            for (u32 i = 0; i < c->nb; ++i) f(c->b[i].x, c->b[i].lo, c->b[i].hi);
    }
    bool any_bound() const noexcept { return nbounds_ != 0; }

    // --- state changes ---
    // python forget: the conditions mentioning what changed dropped, the
    // memory facts whose value mentions it made unknown
    Facts forget(Forget what) const;
    // the same, for the facts mentioning any of these content flags
    // (F_STORAGE, F_STATE...: core/ops_gen.hpp)
    Facts forget_flags(u8 content_flags) const;
    // the facts but the memory's (Mem and Fresh)
    Facts without_memory() const;

    // --- memory (python write_memory, read_memory, known_zeroes) ---
    // what's known once value is written at [start, start + size); start,
    // size: expressions (a write that may go anywhere drops the memory facts)
    Facts write_memory(Value start, Value size, Value value) const;
    // the word at addr when what's there is known, NIL otherwise
    Value read_memory(Value addr) const;
    // the memory [start, start + size) is known to be zeroes (at most
    // MAX_ZEROES_SIZE bytes)
    bool known_zeroes(Value start, Value size) const;

    // --- bounds (python upper_bound, bound, write_range) ---
    // the highest value v can have by the known conditions
    std::optional<EvmInt> upper_bound(Value v) const;
    // the highest value v can have, below 2^128: by the conditions, a MIN's
    // operands, the bits of what it's made of
    std::optional<EvmInt> bound(Value v) const;
    // the bytes a write at start of size may touch: [lo, hi)
    struct Span {
        EvmInt lo, hi;
    };
    std::optional<Span> write_range(Value start, Value size) const;
    // var_bits of a variable (0 when none)
    u32 var_bits(Value var) const noexcept;

    // --- rewrites ---
    // the facts that f(const Fact&) says to keep
    template <class F>
    Facts kept_if(F&& f) const {
        Facts r = *this;
        r.rewrite(r.head_, f);
        r.rewrite(r.floors_, f);
        return r;
    }
    // every Mem fact's value rewritten by f (NIL kept), the rest as it is
    template <class F>
    Facts map_mem_values(F&& f) const {
        SmallVec<Fact, 32> v;
        to_vector(v);
        bool changed = false;
        for (Fact& x : v)
            if (x.kind == FactKind::Mem && !x.c.nil()) {
                Value n = f(x.c);
                if (n != x.c) {
                    x.c = n;
                    changed = true;
                }
            }
        return changed ? from(std::span<const Fact>(v.data(), v.size())) : *this;
    }

    bool operator==(const Facts& o) const noexcept;

private:
    struct Cell {
        const Cell* next;
        Fact f;
        // a condition's bounds (cond_bounds), in the arena
        const CondBound* b;
        u32 nb;
        u32 id;  // its number in the context, from 1
        // the context's other cells of the same intern key (cons)
        const Cell* alt;
    };
    // (resolve: an OR fact's operand known where its others are 0 - one level)
    Tri match_all(Value cond, bool resolve = true) const;
    // the cell of f on the list next: the context's one when it has it
    // (hash-consed), else a new one - its bounds computed, or taken from a
    // cell of the same fact (a rebuild)
    static const Cell* cons(const Fact& f, const Cell* next, const Cell* same = nullptr);
    // the list of head with f of its facts - f(Fact&): false, not that one -,
    // the cells older than the first that changes as they are
    template <class F>
    void rewrite(const Cell*& head, F&& f);
    const Cell* head_ = nullptr;    // the facts but the floors
    const Cell* floors_ = nullptr;
    u32 n_ = 0;        // the cells of head_
    u32 nbounds_ = 0;  // their bounds (a floor has none)
};

template <class F>
void Facts::rewrite(const Cell*& head, F&& f) {
    // (up to the oldest one that changes)
    SmallVec<const Cell*, 32> cs;
    usize changed = 0;
    for (const Cell* c = head; c; c = c->next) {
        cs.push_back(c);
        Fact x = c->f;
        if (!f(x) || !(x == c->f)) changed = cs.size();
    }
    if (!changed) return;
    const bool counted = &head == &head_;
    const Cell* r = cs[changed - 1]->next;
    for (usize i = changed; i-- > 0;) {
        const Cell* c = cs[i];
        Fact x = c->f;
        if (counted) {
            --n_;
            nbounds_ -= c->nb;
        }
        if (!f(x)) continue;
        r = cons(x, r, c);
        if (counted) {
            ++n_;
            nbounds_ += r->nb;
        }
    }
    head = r;
}

}  // namespace pan::alg
